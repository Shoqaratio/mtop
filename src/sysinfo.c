#include "mtop.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <ifaddrs.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <net/if.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

/* ---------------- Previous sampling state ---------------- */

static mach_timebase_info_data_t g_tb = { 1, 1 };
static vm_size_t g_page_size = 16384;

static uint64_t g_prev_cpu_ticks[MAX_CORES][CPU_STATE_MAX];
static int      g_prev_cpu_count = 0;

static uint64_t g_prev_net_rx = 0;
static uint64_t g_prev_net_tx = 0;
static bool     g_net_init    = false;

static uint64_t g_prev_disk_rd = 0;
static uint64_t g_prev_disk_wr = 0;
static bool     g_disk_init    = false;

typedef struct {
    int32_t  pid;
    uint64_t start_sec;
    uint64_t total_ns;
} PrevProcTime;

static PrevProcTime g_prev_procs[MAX_PROCS];
static int          g_prev_proc_count = 0;

typedef struct {
    uint32_t uid;
    char     name[32];
} UidCacheEntry;

#define UID_CACHE_SIZE 128
static UidCacheEntry g_uid_cache[UID_CACHE_SIZE];
static int           g_uid_cache_count = 0;

/* ---------------- Helpers ---------------- */

static void ring_push(RingBuf *rb, double v) {
    if (!rb) return;
    rb->vals[rb->head] = v;
    rb->head = (rb->head + 1) % HIST_LEN;
    if (rb->count < HIST_LEN) rb->count++;
}

static void read_sysctl_str(const char *name, char *buf, size_t sz, const char *fallback) {
    size_t len = sz;
    if (sysctlbyname(name, buf, &len, NULL, 0) == 0 && len > 0) {
        buf[sz - 1] = '\0';
    } else if (fallback) {
        snprintf(buf, sz, "%s", fallback);
    } else {
        buf[0] = '\0';
    }
}

static const char *lookup_username(uint32_t uid) {
    for (int i = 0; i < g_uid_cache_count; i++) {
        if (g_uid_cache[i].uid == uid) return g_uid_cache[i].name;
    }
    struct passwd *pw = getpwuid((uid_t)uid);
    if (g_uid_cache_count < UID_CACHE_SIZE) {
        UidCacheEntry *e = &g_uid_cache[g_uid_cache_count++];
        e->uid = uid;
        if (pw && pw->pw_name) {
            snprintf(e->name, sizeof(e->name), "%s", pw->pw_name);
        } else {
            snprintf(e->name, sizeof(e->name), "%u", uid);
        }
        return e->name;
    }
    return pw && pw->pw_name ? pw->pw_name : "unknown";
}

static void read_net_totals(uint64_t *rx_out, uint64_t *tx_out) {
    *rx_out = 0;
    *tx_out = 0;
    struct ifaddrs *ifap = NULL;
    if (getifaddrs(&ifap) != 0 || !ifap) return;

    for (struct ifaddrs *ifa = ifap; ifa != NULL; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_LINK) continue;
        if (!ifa->ifa_name || strcmp(ifa->ifa_name, "lo0") == 0) continue;
        if (!(ifa->ifa_flags & IFF_UP)) continue;
        if (!ifa->ifa_data) continue;
        struct if_data *ifd = (struct if_data *)ifa->ifa_data;
        *rx_out += (uint64_t)ifd->ifi_ibytes;
        *tx_out += (uint64_t)ifd->ifi_obytes;
    }
    freeifaddrs(ifap);
}

static void read_disk_totals(uint64_t *rd_out, uint64_t *wr_out) {
    *rd_out = 0;
    *wr_out = 0;
    CFMutableDictionaryRef matching = IOServiceMatching("IOBlockStorageDriver");
    if (!matching) return;

    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) != KERN_SUCCESS) {
        return;
    }

    io_registry_entry_t entry;
    while ((entry = IOIteratorNext(iter)) != 0) {
        CFDictionaryRef stats = IORegistryEntryCreateCFProperty(
            entry, CFSTR("Statistics"), kCFAllocatorDefault, 0);
        if (stats && CFGetTypeID(stats) == CFDictionaryGetTypeID()) {
            CFNumberRef rd_num = CFDictionaryGetValue(stats, CFSTR("Bytes (Read)"));
            CFNumberRef wr_num = CFDictionaryGetValue(stats, CFSTR("Bytes (Write)"));
            int64_t v = 0;
            if (rd_num && CFNumberGetValue(rd_num, kCFNumberSInt64Type, &v) && v > 0) {
                *rd_out += (uint64_t)v;
            }
            v = 0;
            if (wr_num && CFNumberGetValue(wr_num, kCFNumberSInt64Type, &v) && v > 0) {
                *wr_out += (uint64_t)v;
            }
        }
        if (stats) CFRelease(stats);
        IOObjectRelease(entry);
    }
    IOObjectRelease(iter);
}

static void sample_mach_cpu(SystemSnapshot *snap, bool update_only) {
    natural_t num_cpus = 0;
    processor_info_array_t cpu_info = NULL;
    mach_msg_type_number_t num_cpu_info = 0;

    kern_return_t kr = host_processor_info(
        mach_host_self(), PROCESSOR_CPU_LOAD_INFO,
        &num_cpus, &cpu_info, &num_cpu_info);
    if (kr != KERN_SUCCESS || !cpu_info) return;

    int count = (int)num_cpus;
    if (count > MAX_CORES) count = MAX_CORES;

    uint64_t sum_user = 0, sum_sys = 0, sum_idle = 0, sum_nice = 0;

    for (int i = 0; i < count; i++) {
        integer_t *base = &cpu_info[i * CPU_STATE_MAX];
        uint64_t u = (uint64_t)(uint32_t)base[CPU_STATE_USER];
        uint64_t s = (uint64_t)(uint32_t)base[CPU_STATE_SYSTEM];
        uint64_t d = (uint64_t)(uint32_t)base[CPU_STATE_IDLE];
        uint64_t n = (uint64_t)(uint32_t)base[CPU_STATE_NICE];

        if (!update_only && i < g_prev_cpu_count) {
            uint64_t du = (u >= g_prev_cpu_ticks[i][CPU_STATE_USER]) ? (u - g_prev_cpu_ticks[i][CPU_STATE_USER]) : 0;
            uint64_t ds = (s >= g_prev_cpu_ticks[i][CPU_STATE_SYSTEM]) ? (s - g_prev_cpu_ticks[i][CPU_STATE_SYSTEM]) : 0;
            uint64_t dd = (d >= g_prev_cpu_ticks[i][CPU_STATE_IDLE]) ? (d - g_prev_cpu_ticks[i][CPU_STATE_IDLE]) : 0;
            uint64_t dn = (n >= g_prev_cpu_ticks[i][CPU_STATE_NICE]) ? (n - g_prev_cpu_ticks[i][CPU_STATE_NICE]) : 0;
            uint64_t dt = du + ds + dd + dn;

            sum_user += du;
            sum_sys  += ds;
            sum_idle += dd;
            sum_nice += dn;

            if (snap) {
                if (dt > 0) {
                    snap->cpu.mach_core_user[i] = 100.0 * (double)(du + dn) / (double)dt;
                    snap->cpu.mach_core_sys[i]  = 100.0 * (double)ds / (double)dt;
                    snap->cpu.mach_core_pct[i]  = 100.0 * (double)(du + dn + ds) / (double)dt;
                } else {
                    snap->cpu.mach_core_user[i] = 0.0;
                    snap->cpu.mach_core_sys[i]  = 0.0;
                    snap->cpu.mach_core_pct[i]  = 0.0;
                }
            }
        }

        g_prev_cpu_ticks[i][CPU_STATE_USER]   = u;
        g_prev_cpu_ticks[i][CPU_STATE_SYSTEM] = s;
        g_prev_cpu_ticks[i][CPU_STATE_IDLE]   = d;
        g_prev_cpu_ticks[i][CPU_STATE_NICE]   = n;
    }
    g_prev_cpu_count = count;

    if (!update_only && snap) {
        snap->cpu.mach_core_count = count;
        uint64_t tot = sum_user + sum_sys + sum_idle + sum_nice;
        if (tot > 0) {
            snap->cpu.user_pct  = 100.0 * (double)(sum_user + sum_nice) / (double)tot;
            snap->cpu.sys_pct   = 100.0 * (double)sum_sys / (double)tot;
            snap->cpu.idle_pct  = 100.0 * (double)sum_idle / (double)tot;
            snap->cpu.total_pct = 100.0 * (double)(sum_user + sum_nice + sum_sys) / (double)tot;
        }
    }

    vm_deallocate(mach_task_self(), (vm_address_t)cpu_info, (vm_size_t)num_cpu_info * sizeof(integer_t));
}

static void sample_memory(SystemSnapshot *snap) {
    uint64_t total_mem = snap->mem.total_bytes;
    memset(&snap->mem, 0, sizeof(snap->mem));
    snap->mem.total_bytes = total_mem;

    vm_statistics64_data_t vm;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &count) == KERN_SUCCESS) {
        uint64_t ps = (uint64_t)g_page_size;
        uint64_t app_pages = (vm.internal_page_count > vm.purgeable_count)
                             ? (vm.internal_page_count - vm.purgeable_count) : 0;
        snap->mem.app_bytes        = app_pages * ps;
        snap->mem.wired_bytes      = (uint64_t)vm.wire_count * ps;
        snap->mem.compressed_bytes = (uint64_t)vm.compressor_page_count * ps;
        snap->mem.used_bytes       = snap->mem.app_bytes + snap->mem.wired_bytes + snap->mem.compressed_bytes;
        snap->mem.cached_bytes     = ((uint64_t)vm.external_page_count + (uint64_t)vm.purgeable_count) * ps;
        snap->mem.free_bytes       = (total_mem > snap->mem.used_bytes) ? (total_mem - snap->mem.used_bytes) : 0;
    }

    struct xsw_usage xsw;
    size_t len = sizeof(xsw);
    if (sysctlbyname("vm.swapusage", &xsw, &len, NULL, 0) == 0) {
        snap->mem.swap_total_bytes = (uint64_t)xsw.xsu_total;
        snap->mem.swap_used_bytes  = (uint64_t)xsw.xsu_used;
    }
}

static int cmp_prev_proc(const void *a, const void *b) {
    const PrevProcTime *pa = (const PrevProcTime *)a;
    const PrevProcTime *pb = (const PrevProcTime *)b;
    if (pa->pid < pb->pid) return -1;
    if (pa->pid > pb->pid) return 1;
    return 0;
}

static const PrevProcTime *find_prev_proc(int32_t pid, uint64_t start_sec) {
    PrevProcTime key = { .pid = pid, .start_sec = 0, .total_ns = 0 };
    const PrevProcTime *found = bsearch(
        &key, g_prev_procs, (size_t)g_prev_proc_count, sizeof(PrevProcTime), cmp_prev_proc);
    if (found && found->start_sec == start_sec) return found;
    return NULL;
}

static char map_proc_state(uint32_t st) {
    switch (st) {
        case SIDL:   return 'I';
        case SRUN:   return 'R';
        case SSLEEP: return 'S';
        case SSTOP:  return 'T';
        case SZOMB:  return 'Z';
        default:     return '?';
    }
}

static void sample_processes(SystemSnapshot *snap, double dt_sec, bool update_only) {
    int pid_buf_bytes = proc_listallpids(NULL, 0);
    if (pid_buf_bytes <= 0) return;

    int cap = (pid_buf_bytes / (int)sizeof(int)) + 128;
    int *pids = malloc((size_t)cap * sizeof(int));
    if (!pids) return;

    int actual_bytes = proc_listallpids(pids, cap * (int)sizeof(int));
    int npids = (actual_bytes > 0) ? (actual_bytes / (int)sizeof(int)) : 0;
    if (npids > MAX_PROCS) npids = MAX_PROCS;

    PrevProcTime *next_prev = malloc((size_t)npids * sizeof(PrevProcTime));
    if (!next_prev) {
        free(pids);
        return;
    }

    int next_prev_cnt = 0;
    int total_procs   = 0;
    int running_procs = 0;
    if (snap && !update_only) snap->proc_count = 0;

    for (int i = 0; i < npids; i++) {
        int32_t pid = pids[i];
        if (pid <= 0) continue;

        struct proc_bsdinfo bsd;
        int r1 = proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &bsd, sizeof(bsd));
        if (r1 <= 0) continue;

        total_procs++;

        struct proc_taskinfo ti;
        int r2 = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &ti, sizeof(ti));

        uint64_t total_ns = 0;
        uint64_t rss_bytes = 0;
        int32_t threads = 0;
        int32_t num_running = 0;
        if (r2 == (int)sizeof(ti)) {
            uint64_t ticks = ti.pti_total_user + ti.pti_total_system;
            total_ns    = (uint64_t)(((__uint128_t)ticks * g_tb.numer) / g_tb.denom);
            rss_bytes   = ti.pti_resident_size;
            threads     = ti.pti_threadnum;
            num_running = ti.pti_numrunning;
        }

        char pstate = map_proc_state(bsd.pbi_status);
        if (bsd.pbi_status == SRUN && num_running <= 0) {
            pstate = 'S';
        }
        if (pstate == 'R') running_procs++;

        next_prev[next_prev_cnt].pid       = pid;
        next_prev[next_prev_cnt].start_sec = bsd.pbi_start_tvsec;
        next_prev[next_prev_cnt].total_ns  = total_ns;
        next_prev_cnt++;

        if (update_only || !snap || snap->proc_count >= MAX_PROCS) continue;

        ProcEntry *pe = &snap->procs[snap->proc_count++];
        memset(pe, 0, sizeof(*pe));
        pe->pid           = pid;
        pe->uid           = bsd.pbi_uid;
        pe->state         = pstate;
        pe->threads       = threads;
        pe->rss_bytes     = rss_bytes;
        pe->total_time_ns = total_ns;
        snprintf(pe->user, sizeof(pe->user), "%s", lookup_username(bsd.pbi_uid));

        if (snap->mem.total_bytes > 0) {
            pe->mem_pct = 100.0 * (double)rss_bytes / (double)snap->mem.total_bytes;
        }

        if (dt_sec > 0.0 && total_ns > 0) {
            const PrevProcTime *prev = find_prev_proc(pid, bsd.pbi_start_tvsec);
            if (prev && total_ns >= prev->total_ns) {
                double delta_ns = (double)(total_ns - prev->total_ns);
                pe->cpu_pct = 100.0 * delta_ns / (dt_sec * 1e9);
            }
        }

        char pname[64];
        pname[0] = '\0';
        if (proc_name(pid, pname, sizeof(pname)) <= 0 || pname[0] == '\0') {
            snprintf(pname, sizeof(pname), "%s", bsd.pbi_comm);
        }
        if (pname[0] == '\0') snprintf(pname, sizeof(pname), "pid-%d", pid);
        snprintf(pe->name, sizeof(pe->name), "%s", pname);

        char pathbuf[PROC_PIDPATHINFO_MAXSIZE];
        pathbuf[0] = '\0';
        if (proc_pidpath(pid, pathbuf, sizeof(pathbuf)) > 0 && pathbuf[0] != '\0') {
            const char *base = strrchr(pathbuf, '/');
            if (base && base[1] != '\0') {
                snprintf(pe->cmd, sizeof(pe->cmd), "%s (%s)", base + 1, pathbuf);
            } else {
                snprintf(pe->cmd, sizeof(pe->cmd), "%s", pathbuf);
            }
        } else {
            snprintf(pe->cmd, sizeof(pe->cmd), "%s", pe->name);
        }
    }

    qsort(next_prev, (size_t)next_prev_cnt, sizeof(PrevProcTime), cmp_prev_proc);
    memcpy(g_prev_procs, next_prev, (size_t)next_prev_cnt * sizeof(PrevProcTime));
    g_prev_proc_count = next_prev_cnt;

    if (snap && !update_only) {
        snap->total_procs   = total_procs;
        snap->running_procs = running_procs;
    }

    free(next_prev);
    free(pids);
}

/* ---------------- Public API ---------------- */

int sysinfo_init(SystemSnapshot *snap) {
    if (!snap) return -1;
    memset(snap, 0, sizeof(*snap));

    mach_timebase_info(&g_tb);
    if (g_tb.denom == 0) {
        g_tb.numer = 1;
        g_tb.denom = 1;
    }

    host_page_size(mach_host_self(), &g_page_size);
    if (g_page_size == 0) g_page_size = 16384;

    if (gethostname(snap->hostname, sizeof(snap->hostname)) != 0) {
        snprintf(snap->hostname, sizeof(snap->hostname), "macOS");
    }
    snap->hostname[sizeof(snap->hostname) - 1] = '\0';

    read_sysctl_str("machdep.cpu.brand_string", snap->chip_name, sizeof(snap->chip_name), "Apple Silicon");
    read_sysctl_str("hw.model", snap->hw_model, sizeof(snap->hw_model), "Mac");
    read_sysctl_str("kern.osproductversion", snap->os_version, sizeof(snap->os_version), "macOS");

    uint64_t memsize = 0;
    size_t len = sizeof(memsize);
    if (sysctlbyname("hw.memsize", &memsize, &len, NULL, 0) == 0) {
        snap->mem.total_bytes = memsize;
    }

    sample_mach_cpu(NULL, true);
    read_net_totals(&g_prev_net_rx, &g_prev_net_tx);
    g_net_init = true;
    read_disk_totals(&g_prev_disk_rd, &g_prev_disk_wr);
    g_disk_init = true;
    sample_processes(NULL, 0.0, true);

    return 0;
}

void sysinfo_sample(SystemSnapshot *snap, double dt_sec) {
    if (!snap) return;

    struct timeval boottime;
    size_t bt_len = sizeof(boottime);
    if (sysctlbyname("kern.boottime", &boottime, &bt_len, NULL, 0) == 0) {
        struct timeval now;
        gettimeofday(&now, NULL);
        if (now.tv_sec >= boottime.tv_sec) {
            snap->uptime_sec = (uint64_t)(now.tv_sec - boottime.tv_sec);
        }
    }

    if (getloadavg(snap->loadavg, 3) < 0) {
        snap->loadavg[0] = snap->loadavg[1] = snap->loadavg[2] = 0.0;
    }

    sample_mach_cpu(snap, false);
    sample_memory(snap);

    uint64_t rx = 0, tx = 0;
    read_net_totals(&rx, &tx);
    if (g_net_init && dt_sec > 0.0) {
        snap->io.net_rx_bps = (rx >= g_prev_net_rx) ? (double)(rx - g_prev_net_rx) / dt_sec : 0.0;
        snap->io.net_tx_bps = (tx >= g_prev_net_tx) ? (double)(tx - g_prev_net_tx) / dt_sec : 0.0;
    }
    g_prev_net_rx = rx;
    g_prev_net_tx = tx;
    g_net_init = true;

    uint64_t rd = 0, wr = 0;
    read_disk_totals(&rd, &wr);
    if (g_disk_init && dt_sec > 0.0) {
        snap->io.disk_read_bps  = (rd >= g_prev_disk_rd) ? (double)(rd - g_prev_disk_rd) / dt_sec : 0.0;
        snap->io.disk_write_bps = (wr >= g_prev_disk_wr) ? (double)(wr - g_prev_disk_wr) / dt_sec : 0.0;
    }
    g_prev_disk_rd = rd;
    g_prev_disk_wr = wr;
    g_disk_init = true;

    sample_processes(snap, dt_sec, false);

    ring_push(&snap->hist_cpu, snap->cpu.total_pct);
    ring_push(&snap->hist_gpu, snap->gpu.available ? snap->gpu.active_pct : 0.0);
    ring_push(&snap->hist_temp, snap->thermal.available ? snap->thermal.soc_max_c : 0.0);
    ring_push(&snap->hist_power, snap->smc.has_power ? snap->smc.sys_power_w : 0.0);
}

void sysinfo_cleanup(void) {
    g_prev_cpu_count  = 0;
    g_prev_proc_count = 0;
    g_uid_cache_count = 0;
}
