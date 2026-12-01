#define WIN32_LEAN_AND_MEAN
#include "mtop.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <pdh.h>
#include <psapi.h>
#include <tlhelp32.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------- ntdll Dynamic APIs ---------------- */

typedef struct {
    LARGE_INTEGER IdleTime;
    LARGE_INTEGER KernelTime;
    LARGE_INTEGER UserTime;
    LARGE_INTEGER DpcTime;
    LARGE_INTEGER InterruptTime;
    ULONG         InterruptCount;
} WIN_SYS_PROC_PERF_INFO;

typedef struct {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
    USHORT wServicePackMajor;
    USHORT wServicePackMinor;
    USHORT wSuiteMask;
    BYTE  wProductType;
    BYTE  wReserved;
} WIN_RTL_OSVERSIONINFOEXW;

typedef LONG (NTAPI *PFN_NtQuerySystemInformation)(
    ULONG SystemInformationClass, PVOID SystemInformation,
    ULONG SystemInformationLength, PULONG ReturnLength);

typedef LONG (NTAPI *PFN_RtlGetVersion)(WIN_RTL_OSVERSIONINFOEXW *lpVersionInformation);

static HMODULE g_ntdll = NULL;
static PFN_NtQuerySystemInformation fn_NtQuerySystemInformation = NULL;
static PFN_RtlGetVersion fn_RtlGetVersion = NULL;

/* ---------------- PDH Disk Counters ---------------- */

static PDH_HQUERY   g_disk_query = NULL;
static PDH_HCOUNTER g_disk_read  = NULL;
static PDH_HCOUNTER g_disk_write = NULL;
static bool         g_disk_ready = false;

/* ---------------- Previous Sample State ---------------- */

static uint64_t g_prev_idle[MAX_CORES];
static uint64_t g_prev_kern[MAX_CORES];
static uint64_t g_prev_user[MAX_CORES];
static int      g_prev_ncpu = 0;

static uint64_t g_prev_net_rx = 0;
static uint64_t g_prev_net_tx = 0;
static bool     g_net_init    = false;

typedef struct {
    uint32_t pid;
    uint64_t start_100ns;
    uint64_t total_ns;
} WinPrevProc;

static WinPrevProc g_prev_procs[MAX_PROCS];
static int         g_prev_proc_count = 0;

typedef struct {
    uint8_t sid_bytes[68];
    DWORD   sid_len;
    char    name[32];
} SidCacheEntry;

#define SID_CACHE_SIZE 64
static SidCacheEntry g_sid_cache[SID_CACHE_SIZE];
static int           g_sid_cache_count = 0;

/* ---------------- Helpers ---------------- */

static void ring_push(RingBuf *rb, double v) {
    if (!rb) return;
    rb->vals[rb->head] = v;
    rb->head = (rb->head + 1) % HIST_LEN;
    if (rb->count < HIST_LEN) rb->count++;
}

static uint64_t ft_to_u64(const FILETIME *ft) {
    return ((uint64_t)ft->dwHighDateTime << 32) | (uint64_t)ft->dwLowDateTime;
}

static void read_reg_str(HKEY root, const char *subkey, const char *valname, char *out, size_t sz, const char *fallback) {
    HKEY hk = NULL;
    if (RegOpenKeyExA(root, subkey, 0, KEY_READ, &hk) == ERROR_SUCCESS) {
        DWORD type = 0;
        DWORD bsz = (DWORD)sz;
        if (RegQueryValueExA(hk, valname, NULL, &type, (LPBYTE)out, &bsz) == ERROR_SUCCESS &&
            (type == REG_SZ || type == REG_EXPAND_SZ) && bsz > 0) {
            out[sz - 1] = '\0';
            /* Trim leading/trailing whitespace */
            char *p = out;
            while (*p == ' ' || *p == '\t') p++;
            if (p != out) memmove(out, p, strlen(p) + 1);
            size_t len = strlen(out);
            while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == '\t')) {
                out[--len] = '\0';
            }
            RegCloseKey(hk);
            if (out[0] != '\0') return;
        }
        RegCloseKey(hk);
    }
    snprintf(out, sz, "%s", fallback ? fallback : "");
}

static void lookup_proc_user(HANDLE hProc, char *out, size_t sz) {
    snprintf(out, sz, "SYSTEM");
    if (!hProc) return;

    HANDLE hTok = NULL;
    if (!OpenProcessToken(hProc, TOKEN_QUERY, &hTok)) return;

    BYTE buf[256];
    DWORD rlen = 0;
    if (GetTokenInformation(hTok, TokenUser, buf, sizeof(buf), &rlen)) {
        TOKEN_USER *tu = (TOKEN_USER *)buf;
        PSID sid = tu->User.Sid;
        DWORD slen = GetLengthSid(sid);

        for (int i = 0; i < g_sid_cache_count; i++) {
            if (g_sid_cache[i].sid_len == slen && memcmp(g_sid_cache[i].sid_bytes, sid, slen) == 0) {
                snprintf(out, sz, "%s", g_sid_cache[i].name);
                CloseHandle(hTok);
                return;
            }
        }

        char uname[64], dname[64];
        DWORD ulen = sizeof(uname), dlen = sizeof(dname);
        SID_NAME_USE use = SidTypeUnknown;
        if (LookupAccountSidA(NULL, sid, uname, &ulen, dname, &dlen, &use)) {
            snprintf(out, sz, "%.31s", uname);
            if (g_sid_cache_count < SID_CACHE_SIZE && slen <= sizeof(g_sid_cache[0].sid_bytes)) {
                SidCacheEntry *e = &g_sid_cache[g_sid_cache_count++];
                memcpy(e->sid_bytes, sid, slen);
                e->sid_len = slen;
                snprintf(e->name, sizeof(e->name), "%.31s", uname);
            }
        }
    }
    CloseHandle(hTok);
}

static void read_net_totals(uint64_t *rx_out, uint64_t *tx_out) {
    *rx_out = 0;
    *tx_out = 0;
    PMIB_IF_TABLE2 tbl = NULL;
    if (GetIfTable2(&tbl) != NO_ERROR || !tbl) return;

    for (ULONG i = 0; i < tbl->NumEntries; i++) {
        const MIB_IF_ROW2 *row = &tbl->Table[i];
        if (row->Type == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        if (row->OperStatus != IfOperStatusUp) continue;
        if (!row->InterfaceAndOperStatusFlags.HardwareInterface) continue;
        *rx_out += (uint64_t)row->InOctets;
        *tx_out += (uint64_t)row->OutOctets;
    }
    FreeMibTable(tbl);
}

static void sample_cpu_load(SystemSnapshot *snap, bool update_only) {
    if (!fn_NtQuerySystemInformation) return;

    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int ncpu = (int)si.dwNumberOfProcessors;
    if (ncpu <= 0) ncpu = 1;
    if (ncpu > MAX_CORES) ncpu = MAX_CORES;

    WIN_SYS_PROC_PERF_INFO info[MAX_CORES];
    memset(info, 0, sizeof(info));
    ULONG ret_len = 0;
    LONG st = fn_NtQuerySystemInformation(
        8 /* SystemProcessorPerformanceInformation */,
        info, (ULONG)(ncpu * sizeof(WIN_SYS_PROC_PERF_INFO)), &ret_len);
    if (st != 0) return;

    int actual = (int)(ret_len / sizeof(WIN_SYS_PROC_PERF_INFO));
    if (actual > ncpu) actual = ncpu;

    uint64_t sum_idle = 0, sum_sys = 0, sum_user = 0;

    for (int i = 0; i < actual; i++) {
        uint64_t idle = (uint64_t)info[i].IdleTime.QuadPart;
        uint64_t kern = (uint64_t)info[i].KernelTime.QuadPart;
        uint64_t user = (uint64_t)info[i].UserTime.QuadPart;

        if (!update_only && i < g_prev_ncpu) {
            uint64_t d_idle = (idle >= g_prev_idle[i]) ? (idle - g_prev_idle[i]) : 0;
            uint64_t d_kern = (kern >= g_prev_kern[i]) ? (kern - g_prev_kern[i]) : 0;
            uint64_t d_user = (user >= g_prev_user[i]) ? (user - g_prev_user[i]) : 0;
            /* Windows KernelTime includes IdleTime */
            uint64_t d_sys  = (d_kern >= d_idle) ? (d_kern - d_idle) : 0;
            uint64_t d_tot  = d_idle + d_sys + d_user;

            sum_idle += d_idle;
            sum_sys  += d_sys;
            sum_user += d_user;

            if (snap) {
                double u_pct = (d_tot > 0) ? (100.0 * (double)d_user / (double)d_tot) : 0.0;
                double s_pct = (d_tot > 0) ? (100.0 * (double)d_sys  / (double)d_tot) : 0.0;
                double a_pct = u_pct + s_pct;
                if (a_pct > 100.0) a_pct = 100.0;
                snap->cpu.mach_core_user[i] = u_pct;
                snap->cpu.mach_core_sys[i]  = s_pct;
                snap->cpu.mach_core_pct[i]  = a_pct;
                if (i < snap->core_count) {
                    snap->cores[i].active_pct = a_pct;
                }
            }
        }

        g_prev_idle[i] = idle;
        g_prev_kern[i] = kern;
        g_prev_user[i] = user;
    }
    g_prev_ncpu = actual;

    if (!update_only && snap) {
        snap->cpu.mach_core_count = actual;
        uint64_t tot = sum_idle + sum_sys + sum_user;
        if (tot > 0) {
            snap->cpu.user_pct  = 100.0 * (double)sum_user / (double)tot;
            snap->cpu.sys_pct   = 100.0 * (double)sum_sys  / (double)tot;
            snap->cpu.idle_pct  = 100.0 * (double)sum_idle / (double)tot;
            snap->cpu.total_pct = snap->cpu.user_pct + snap->cpu.sys_pct;
            if (snap->cpu.total_pct > 100.0) snap->cpu.total_pct = 100.0;
        }
        if (snap->cluster_count > 0) {
            snap->clusters[0].active_pct = snap->cpu.total_pct;
        }
    }
}

static void sample_memory(SystemSnapshot *snap) {
    memset(&snap->mem, 0, sizeof(snap->mem));

    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        snap->mem.total_bytes = (uint64_t)ms.ullTotalPhys;
        snap->mem.free_bytes  = (uint64_t)ms.ullAvailPhys;
        snap->mem.used_bytes  = (ms.ullTotalPhys >= ms.ullAvailPhys)
                              ? (uint64_t)(ms.ullTotalPhys - ms.ullAvailPhys) : 0;

        uint64_t pf_tot = (ms.ullTotalPageFile > ms.ullTotalPhys)
                        ? (uint64_t)(ms.ullTotalPageFile - ms.ullTotalPhys) : 0;
        uint64_t commit_used = (ms.ullTotalPageFile >= ms.ullAvailPageFile)
                             ? (uint64_t)(ms.ullTotalPageFile - ms.ullAvailPageFile) : 0;
        uint64_t pf_used = (commit_used > snap->mem.used_bytes)
                         ? (commit_used - snap->mem.used_bytes) : 0;
        if (pf_used > pf_tot) pf_used = pf_tot;
        snap->mem.swap_total_bytes = pf_tot;
        snap->mem.swap_used_bytes  = pf_used;
    }

    PERFORMANCE_INFORMATION pi;
    pi.cb = sizeof(pi);
    if (GetPerformanceInfo(&pi, sizeof(pi))) {
        uint64_t ps = (uint64_t)pi.PageSize;
        snap->mem.wired_bytes      = ((uint64_t)pi.KernelPaged + (uint64_t)pi.KernelNonpaged) * ps;
        snap->mem.cached_bytes     = (uint64_t)pi.SystemCache * ps;
        snap->mem.compressed_bytes = 0;
        snap->mem.app_bytes        = (snap->mem.used_bytes > snap->mem.wired_bytes)
                                   ? (snap->mem.used_bytes - snap->mem.wired_bytes) : 0;
    } else {
        snap->mem.app_bytes = snap->mem.used_bytes;
    }
}

static int cmp_win_prev_proc(const void *a, const void *b) {
    const WinPrevProc *pa = (const WinPrevProc *)a;
    const WinPrevProc *pb = (const WinPrevProc *)b;
    if (pa->pid < pb->pid) return -1;
    if (pa->pid > pb->pid) return 1;
    return 0;
}

static const WinPrevProc *find_prev_proc(uint32_t pid, uint64_t start_100ns) {
    WinPrevProc key = { .pid = pid, .start_100ns = 0, .total_ns = 0 };
    const WinPrevProc *found = (const WinPrevProc *)bsearch(
        &key, g_prev_procs, (size_t)g_prev_proc_count, sizeof(WinPrevProc), cmp_win_prev_proc);
    if (found && found->start_100ns == start_100ns) return found;
    return NULL;
}

static void sample_processes(SystemSnapshot *snap, double dt_sec, bool update_only) {
    HANDLE hSnap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (hSnap == INVALID_HANDLE_VALUE) return;

    WinPrevProc *next_prev = (WinPrevProc *)malloc((size_t)MAX_PROCS * sizeof(WinPrevProc));
    if (!next_prev) {
        CloseHandle(hSnap);
        return;
    }

    PROCESSENTRY32 pe32;
    pe32.dwSize = sizeof(pe32);

    int next_cnt = 0;
    int total_procs = 0;
    int running_procs = 0;
    if (snap && !update_only) snap->proc_count = 0;

    if (Process32First(hSnap, &pe32)) {
        do {
            uint32_t pid = (uint32_t)pe32.th32ProcessID;
            if (pid == 0) continue;
            total_procs++;

            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, FALSE, pid);
            if (!hProc) {
                hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            }

            uint64_t start_100ns = 0;
            uint64_t total_ns    = 0;
            uint64_t rss_bytes   = 0;
            char     uname[32]   = "SYSTEM";
            char     fullpath[MAX_PATH];
            fullpath[0] = '\0';

            if (hProc) {
                FILETIME ftCreate, ftExit, ftKernel, ftUser;
                if (GetProcessTimes(hProc, &ftCreate, &ftExit, &ftKernel, &ftUser)) {
                    start_100ns = ft_to_u64(&ftCreate);
                    total_ns    = (ft_to_u64(&ftKernel) + ft_to_u64(&ftUser)) * 100ULL;
                }
                PROCESS_MEMORY_COUNTERS pmc;
                pmc.cb = sizeof(pmc);
                if (GetProcessMemoryInfo(hProc, &pmc, sizeof(pmc))) {
                    rss_bytes = (uint64_t)pmc.WorkingSetSize;
                }
                DWORD pLen = sizeof(fullpath);
                if (!QueryFullProcessImageNameA(hProc, 0, fullpath, &pLen)) {
                    fullpath[0] = '\0';
                }
                lookup_proc_user(hProc, uname, sizeof(uname));
                CloseHandle(hProc);
            }

            if (next_cnt < MAX_PROCS) {
                next_prev[next_cnt].pid         = pid;
                next_prev[next_cnt].start_100ns = start_100ns;
                next_prev[next_cnt].total_ns    = total_ns;
                next_cnt++;
            }

            if (update_only || !snap || snap->proc_count >= MAX_PROCS) continue;

            ProcEntry *pe = &snap->procs[snap->proc_count++];
            memset(pe, 0, sizeof(*pe));
            pe->pid           = (int32_t)pid;
            pe->threads       = (int32_t)pe32.cntThreads;
            pe->rss_bytes     = rss_bytes;
            pe->total_time_ns = total_ns;
            snprintf(pe->user, sizeof(pe->user), "%.31s", uname);
            snprintf(pe->name, sizeof(pe->name), "%.63s", pe32.szExeFile);

            if (snap->mem.total_bytes > 0) {
                pe->mem_pct = 100.0 * (double)rss_bytes / (double)snap->mem.total_bytes;
            }

            if (dt_sec > 0.0 && total_ns > 0) {
                const WinPrevProc *prev = find_prev_proc(pid, start_100ns);
                if (prev && total_ns >= prev->total_ns) {
                    double delta_ns = (double)(total_ns - prev->total_ns);
                    pe->cpu_pct = 100.0 * delta_ns / (dt_sec * 1e9);
                }
            }

            if (pe->cpu_pct >= 0.1) {
                pe->state = 'R';
                running_procs++;
            } else {
                pe->state = 'S';
            }

            if (fullpath[0] != '\0') {
                snprintf(pe->cmd, sizeof(pe->cmd), "%.63s (%.185s)", pe32.szExeFile, fullpath);
            } else {
                snprintf(pe->cmd, sizeof(pe->cmd), "%.255s", pe32.szExeFile);
            }
        } while (Process32Next(hSnap, &pe32));
    }

    CloseHandle(hSnap);

    qsort(next_prev, (size_t)next_cnt, sizeof(WinPrevProc), cmp_win_prev_proc);
    memcpy(g_prev_procs, next_prev, (size_t)next_cnt * sizeof(WinPrevProc));
    g_prev_proc_count = next_cnt;

    if (snap && !update_only) {
        snap->total_procs   = total_procs;
        snap->running_procs = running_procs;
    }
    free(next_prev);
}

/* ---------------- Public API ---------------- */

int sysinfo_init(SystemSnapshot *snap) {
    if (!snap) return -1;
    memset(snap, 0, sizeof(*snap));

    g_ntdll = GetModuleHandleA("ntdll.dll");
    if (g_ntdll) {
        fn_NtQuerySystemInformation = (PFN_NtQuerySystemInformation)(void *)GetProcAddress(
            g_ntdll, "NtQuerySystemInformation");
        fn_RtlGetVersion = (PFN_RtlGetVersion)(void *)GetProcAddress(
            g_ntdll, "RtlGetVersion");
    }

    DWORD hlen = sizeof(snap->hostname);
    if (!GetComputerNameA(snap->hostname, &hlen)) {
        snprintf(snap->hostname, sizeof(snap->hostname), "Windows");
    }

    read_reg_str(HKEY_LOCAL_MACHINE,
                 "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                 "ProcessorNameString", snap->chip_name, sizeof(snap->chip_name), "x86_64 CPU");
    read_reg_str(HKEY_LOCAL_MACHINE,
                 "HARDWARE\\DESCRIPTION\\System\\BIOS",
                 "SystemProductName", snap->hw_model, sizeof(snap->hw_model), "PC");

    if (fn_RtlGetVersion) {
        WIN_RTL_OSVERSIONINFOEXW vi;
        memset(&vi, 0, sizeof(vi));
        vi.dwOSVersionInfoSize = sizeof(vi);
        if (fn_RtlGetVersion(&vi) == 0) {
            const char *win_name = (vi.dwMajorVersion >= 10 && vi.dwBuildNumber >= 22000) ? "Windows 11" :
                                   (vi.dwMajorVersion >= 10) ? "Windows 10" : "Windows";
            snprintf(snap->os_version, sizeof(snap->os_version), "%s (%lu)",
                     win_name, (unsigned long)vi.dwBuildNumber);
        }
    }
    if (snap->os_version[0] == '\0') {
        snprintf(snap->os_version, sizeof(snap->os_version), "Windows");
    }

    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        snap->mem.total_bytes = (uint64_t)ms.ullTotalPhys;
    }

    if (PdhOpenQueryA(NULL, 0, &g_disk_query) == ERROR_SUCCESS) {
        if (PdhAddEnglishCounterA(g_disk_query, "\\PhysicalDisk(_Total)\\Disk Read Bytes/sec",
                                  0, &g_disk_read) != ERROR_SUCCESS) {
            g_disk_read = NULL;
        }
        if (PdhAddEnglishCounterA(g_disk_query, "\\PhysicalDisk(_Total)\\Disk Write Bytes/sec",
                                  0, &g_disk_write) != ERROR_SUCCESS) {
            g_disk_write = NULL;
        }
        PdhCollectQueryData(g_disk_query);
        g_disk_ready = true;
    }

    sample_cpu_load(NULL, true);
    read_net_totals(&g_prev_net_rx, &g_prev_net_tx);
    g_net_init = true;
    sample_processes(NULL, 0.0, true);

    return 0;
}

void sysinfo_sample(SystemSnapshot *snap, double dt_sec) {
    if (!snap) return;

    snap->uptime_sec = (uint64_t)(GetTickCount64() / 1000ULL);
    sample_cpu_load(snap, false);
    sample_memory(snap);

    /* Windows does not expose POSIX 1/5/15m load average; show normalized CPU ratio */
    double load_est = (snap->cpu.total_pct / 100.0) * (double)(snap->cpu.mach_core_count > 0 ? snap->cpu.mach_core_count : 1);
    snap->loadavg[0] = load_est;
    snap->loadavg[1] = load_est;
    snap->loadavg[2] = load_est;

    uint64_t rx = 0, tx = 0;
    read_net_totals(&rx, &tx);
    if (g_net_init && dt_sec > 0.0) {
        snap->io.net_rx_bps = (rx >= g_prev_net_rx) ? (double)(rx - g_prev_net_rx) / dt_sec : 0.0;
        snap->io.net_tx_bps = (tx >= g_prev_net_tx) ? (double)(tx - g_prev_net_tx) / dt_sec : 0.0;
    }
    g_prev_net_rx = rx;
    g_prev_net_tx = tx;
    g_net_init = true;

    if (g_disk_ready && g_disk_query) {
        PdhCollectQueryData(g_disk_query);
        PDH_FMT_COUNTERVALUE cv;
        if (g_disk_read && PdhGetFormattedCounterValue(g_disk_read, PDH_FMT_DOUBLE, NULL, &cv) == ERROR_SUCCESS &&
            cv.CStatus == ERROR_SUCCESS) {
            snap->io.disk_read_bps = cv.doubleValue;
        }
        if (g_disk_write && PdhGetFormattedCounterValue(g_disk_write, PDH_FMT_DOUBLE, NULL, &cv) == ERROR_SUCCESS &&
            cv.CStatus == ERROR_SUCCESS) {
            snap->io.disk_write_bps = cv.doubleValue;
        }
    }

    sample_processes(snap, dt_sec, false);

    ring_push(&snap->hist_cpu, snap->cpu.total_pct);
    ring_push(&snap->hist_gpu, snap->gpu.available ? snap->gpu.active_pct : 0.0);
    ring_push(&snap->hist_temp, snap->thermal.available ? snap->thermal.soc_max_c : 0.0);
    ring_push(&snap->hist_power, snap->smc.has_power ? snap->smc.sys_power_w : 0.0);
}

void sysinfo_cleanup(void) {
    if (g_disk_query) {
        PdhCloseQuery(g_disk_query);
        g_disk_query = NULL;
        g_disk_ready = false;
    }
    g_prev_ncpu       = 0;
    g_prev_proc_count = 0;
    g_sid_cache_count = 0;
}
