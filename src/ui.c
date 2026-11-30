#include "mtop.h"

#include <ctype.h>
#include <locale.h>
#include <math.h>
#include <ncurses.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/* ---------------- Color pairs ---------------- */

enum {
    CP_CYAN = 1,
    CP_GREEN,
    CP_YELLOW,
    CP_RED,
    CP_MAGENTA,
    CP_BLUE,
    CP_TITLE,
    CP_HEADER,
    CP_FOOTER,
    CP_DIM
};

typedef enum {
    SORT_CPU = 0,
    SORT_MEM,
    SORT_PID,
    SORT_TIME,
    SORT_NAME
} SortKey;

typedef struct {
    SortKey sort_key;
    bool    sort_desc;
    bool    paused;
    bool    show_thermal;
    bool    show_fan_panel;
    bool    show_help;
    bool    filtering;
    bool    manual_fan;
    double  manual_target_rpm;
    char    filter_text[64];
    int     selected_idx;
    int     scroll_offset;
    int32_t pending_kill_pid;
    int     pending_kill_sig;
    char    pending_kill_name[64];
    char    status_msg[128];
    double  status_msg_until;
} UiState;

static const double DELAY_STEPS[] = { 0.25, 0.5, 1.0, 2.0, 5.0 };
static const int    NUM_DELAY_STEPS = 5;

/* ---------------- Formatting helpers ---------------- */

static double now_monotonic(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void fmt_bytes_iec(uint64_t b, char *buf, size_t sz) {
    double v = (double)b;
    if (v >= 1073741824.0) {
        snprintf(buf, sz, "%.2f GiB", v / 1073741824.0);
    } else if (v >= 1048576.0) {
        snprintf(buf, sz, "%.1f MiB", v / 1048576.0);
    } else if (v >= 1024.0) {
        snprintf(buf, sz, "%.0f KiB", v / 1024.0);
    } else {
        snprintf(buf, sz, "%llu B", (unsigned long long)b);
    }
}

static void fmt_rate(double bps, char *buf, size_t sz) {
    if (bps < 0.0) bps = 0.0;
    if (bps >= 1073741824.0) {
        snprintf(buf, sz, "%.2f GiB/s", bps / 1073741824.0);
    } else if (bps >= 1048576.0) {
        snprintf(buf, sz, "%.2f MiB/s", bps / 1048576.0);
    } else if (bps >= 1024.0) {
        snprintf(buf, sz, "%.1f KiB/s", bps / 1024.0);
    } else {
        snprintf(buf, sz, "%.0f B/s", bps);
    }
}

static void fmt_uptime(uint64_t sec, char *buf, size_t sz) {
    uint64_t days  = sec / 86400;
    uint64_t hours = (sec % 86400) / 3600;
    uint64_t mins  = (sec % 3600) / 60;
    uint64_t secs  = sec % 60;
    if (days > 0) {
        snprintf(buf, sz, "%llud %02lluh %02llum", (unsigned long long)days, (unsigned long long)hours, (unsigned long long)mins);
    } else if (hours > 0) {
        snprintf(buf, sz, "%lluh %02llum %02llus", (unsigned long long)hours, (unsigned long long)mins, (unsigned long long)secs);
    } else {
        snprintf(buf, sz, "%llum %02llus", (unsigned long long)mins, (unsigned long long)secs);
    }
}

static void fmt_cputime(uint64_t ns, char *buf, size_t sz) {
    double total_sec = (double)ns / 1e9;
    uint64_t mins = (uint64_t)(total_sec / 60.0);
    double rem_sec = total_sec - (double)(mins * 60);
    if (mins >= 60) {
        uint64_t hrs = mins / 60;
        mins %= 60;
        snprintf(buf, sz, "%llu:%02llu:%02.0f", (unsigned long long)hrs, (unsigned long long)mins, rem_sec);
    } else {
        snprintf(buf, sz, "%llu:%05.2f", (unsigned long long)mins, rem_sec);
    }
}

static int temp_color_pair(double temp_c) {
    if (temp_c >= 80.0) return CP_RED;
    if (temp_c >= 60.0) return CP_YELLOW;
    return CP_GREEN;
}

static int pct_color_pair(double pct) {
    if (pct >= 80.0) return CP_RED;
    if (pct >= 50.0) return CP_YELLOW;
    return CP_GREEN;
}

static bool str_contains_ci(const char *haystack, const char *needle) {
    if (!needle || !*needle) return true;
    if (!haystack) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

/* ---------------- Sorting & Filtering ---------------- */

static SortKey g_cmp_key = SORT_CPU;
static bool    g_cmp_desc = true;

static int cmp_proc_entry(const void *a, const void *b) {
    const ProcEntry *pa = *(const ProcEntry *const *)a;
    const ProcEntry *pb = *(const ProcEntry *const *)b;
    int r = 0;

    switch (g_cmp_key) {
        case SORT_CPU:
            if (pa->cpu_pct < pb->cpu_pct) r = -1;
            else if (pa->cpu_pct > pb->cpu_pct) r = 1;
            else if (pa->rss_bytes < pb->rss_bytes) r = -1;
            else if (pa->rss_bytes > pb->rss_bytes) r = 1;
            break;
        case SORT_MEM:
            if (pa->rss_bytes < pb->rss_bytes) r = -1;
            else if (pa->rss_bytes > pb->rss_bytes) r = 1;
            else if (pa->cpu_pct < pb->cpu_pct) r = -1;
            else if (pa->cpu_pct > pb->cpu_pct) r = 1;
            break;
        case SORT_PID:
            r = (pa->pid < pb->pid) ? -1 : (pa->pid > pb->pid ? 1 : 0);
            break;
        case SORT_TIME:
            if (pa->total_time_ns < pb->total_time_ns) r = -1;
            else if (pa->total_time_ns > pb->total_time_ns) r = 1;
            break;
        case SORT_NAME:
            r = strcasecmp(pa->name, pb->name);
            break;
    }
    if (r == 0) r = (pa->pid < pb->pid) ? -1 : (pa->pid > pb->pid ? 1 : 0);
    return g_cmp_desc ? -r : r;
}

static int filter_and_sort_procs(const SystemSnapshot *snap, const UiState *st,
                                 const ProcEntry **out, int max_out) {
    int cnt = 0;
    for (int i = 0; i < snap->proc_count && cnt < max_out; i++) {
        const ProcEntry *p = &snap->procs[i];
        if (st->filter_text[0] != '\0') {
            char pid_str[16];
            snprintf(pid_str, sizeof(pid_str), "%d", p->pid);
            if (!str_contains_ci(p->name, st->filter_text) &&
                !str_contains_ci(p->cmd, st->filter_text) &&
                !str_contains_ci(p->user, st->filter_text) &&
                !str_contains_ci(pid_str, st->filter_text)) {
                continue;
            }
        }
        out[cnt++] = p;
    }
    g_cmp_key  = st->sort_key;
    g_cmp_desc = st->sort_desc;
    if (cnt > 1) {
        qsort(out, (size_t)cnt, sizeof(const ProcEntry *), cmp_proc_entry);
    }
    return cnt;
}

/* ---------------- ncurses Drawing Primitives ---------------- */

static void draw_bar(int y, int x, int width, double pct, int color_pair) {
    if (width < 3) return;
    if (pct < 0.0) pct = 0.0;
    if (pct > 100.0) pct = 100.0;

    int inner = width - 2;
    int fill  = (int)llround((pct / 100.0) * inner);
    if (fill > inner) fill = inner;
    if (fill < 0) fill = 0;

    mvaddch(y, x, '[');
    attron(COLOR_PAIR(color_pair) | A_BOLD);
    for (int i = 0; i < fill; i++) addch('|');
    attroff(COLOR_PAIR(color_pair) | A_BOLD);
    attron(COLOR_PAIR(CP_DIM));
    for (int i = fill; i < inner; i++) addch(' ');
    attroff(COLOR_PAIR(CP_DIM));
    addch(']');
}

static void draw_stacked_mem_bar(int y, int x, int width, const MemMetric *m) {
    if (width < 3 || m->total_bytes == 0) {
        draw_bar(y, x, width, 0.0, CP_GREEN);
        return;
    }
    int inner = width - 2;
    double tot = (double)m->total_bytes;
    int w_app  = (int)llround(((double)m->app_bytes / tot) * inner);
    int w_wire = (int)llround(((double)m->wired_bytes / tot) * inner);
    int w_comp = (int)llround(((double)m->compressed_bytes / tot) * inner);
    if (w_app + w_wire + w_comp > inner) {
        int excess = (w_app + w_wire + w_comp) - inner;
        if (w_comp >= excess) w_comp -= excess;
        else {
            excess -= w_comp;
            w_comp = 0;
            if (w_wire >= excess) w_wire -= excess;
            else w_app = inner - w_wire;
        }
    }

    mvaddch(y, x, '[');
    attron(COLOR_PAIR(CP_GREEN) | A_BOLD);
    for (int i = 0; i < w_app; i++) addch('|');
    attroff(COLOR_PAIR(CP_GREEN) | A_BOLD);

    attron(COLOR_PAIR(CP_BLUE) | A_BOLD);
    for (int i = 0; i < w_wire; i++) addch('|');
    attroff(COLOR_PAIR(CP_BLUE) | A_BOLD);

    attron(COLOR_PAIR(CP_YELLOW) | A_BOLD);
    for (int i = 0; i < w_comp; i++) addch('|');
    attroff(COLOR_PAIR(CP_YELLOW) | A_BOLD);

    int rem = inner - (w_app + w_wire + w_comp);
    for (int i = 0; i < rem; i++) addch(' ');
    addch(']');
}

static void draw_sparkline(int y, int x, int width, const RingBuf *rb, double max_val, int color_pair) {
    static const char *BLOCKS[8] = { "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█" };
    if (width <= 0 || !rb || rb->count == 0) return;

    int show = rb->count < width ? rb->count : width;
    int start = (rb->head - show + HIST_LEN) % HIST_LEN;

    move(y, x);
    attron(COLOR_PAIR(color_pair));
    for (int i = 0; i < width - show; i++) addstr(" ");
    for (int i = 0; i < show; i++) {
        double v = rb->vals[(start + i) % HIST_LEN];
        double ratio = (max_val > 0.0) ? (v / max_val) : 0.0;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        int idx = (int)(ratio * 7.0 + 0.5);
        if (idx < 0) idx = 0;
        if (idx > 7) idx = 7;
        addstr(BLOCKS[idx]);
    }
    attroff(COLOR_PAIR(color_pair));
}

static int draw_header_bar(const SystemSnapshot *snap, const UiState *st, double delay_sec) {
    char up[32];
    fmt_uptime(snap->uptime_sec, up, sizeof(up));

    attron(COLOR_PAIR(CP_TITLE) | A_BOLD);
    mvhline(0, 0, ' ', COLS);
    mvprintw(0, 1, "mtop %s", MTOP_VERSION);
    attroff(A_BOLD);
    printw(" | %s (%s) | macOS %s | Up %s | Load %.2f %.2f %.2f | Tasks %d (%d run) | %.2fs",
           snap->chip_name, snap->hw_model, snap->os_version, up,
           snap->loadavg[0], snap->loadavg[1], snap->loadavg[2],
           snap->total_procs, snap->running_procs, delay_sec);
    if (st->paused) {
        attron(A_BOLD);
        printw(" [PAUSED]");
        attroff(A_BOLD);
    }
    attroff(COLOR_PAIR(CP_TITLE));
    return 1;
}

static int draw_cpu_panel(const SystemSnapshot *snap, int y, int x, int w) {
    if (w < 30) return y;

    attron(COLOR_PAIR(CP_CYAN) | A_BOLD);
    mvprintw(y, x, "CPU & FREQUENCIES");
    attroff(COLOR_PAIR(CP_CYAN) | A_BOLD);
    y++;

    /* Overall CPU line + sparkline */
    int spark_w = (w >= 54) ? 14 : 0;
    int bar_w   = w - 28 - spark_w;
    if (bar_w < 8) bar_w = 8;

    mvprintw(y, x, "Total  ");
    draw_bar(y, x + 7, bar_w, snap->cpu.total_pct, pct_color_pair(snap->cpu.total_pct));
    mvprintw(y, x + 7 + bar_w + 1, "%5.1f%% u:%4.1f s:%4.1f",
             snap->cpu.total_pct, snap->cpu.user_pct, snap->cpu.sys_pct);
    if (spark_w > 0) {
        draw_sparkline(y, x + w - spark_w, spark_w, &snap->hist_cpu, 100.0, CP_GREEN);
    }
    y++;

    /* Cluster rows */
    int cl_bar_w = w - 28;
    if (cl_bar_w < 8) cl_bar_w = 8;
    for (int i = 0; i < snap->cluster_count; i++) {
        const ClusterMetric *cl = &snap->clusters[i];
        int cp = (cl->tier == TIER_SUPER) ? CP_MAGENTA :
                 (cl->tier == TIER_PERF)  ? CP_CYAN :
                 (cl->tier == TIER_EFF)   ? CP_BLUE : CP_GREEN;

        attron(COLOR_PAIR(cp) | A_BOLD);
        mvprintw(y, x, "%-11.11s", cl->name);
        attroff(COLOR_PAIR(cp) | A_BOLD);

        draw_bar(y, x + 12, cl_bar_w, cl->active_pct, cp);
        if (cl->freq_mhz > 0.5) {
            mvprintw(y, x + 12 + cl_bar_w + 1, "%5.1f%% %4.0f MHz", cl->active_pct, cl->freq_mhz);
        } else {
            mvprintw(y, x + 12 + cl_bar_w + 1, "%5.1f%%  idle", cl->active_pct);
        }
        y++;
    }

    /* Per-core compact 2-column grid */
    if (snap->core_count > 0) {
        int cols_grid = (w >= 54) ? 2 : 1;
        int cell_w    = (cols_grid == 2) ? (w / 2) : w;
        int mini_bar  = cell_w - 19;
        if (mini_bar < 5) mini_bar = 5;

        int rows = (snap->core_count + cols_grid - 1) / cols_grid;
        for (int r = 0; r < rows; r++) {
            for (int c = 0; c < cols_grid; c++) {
                int idx = r + c * rows;
                if (idx >= snap->core_count) continue;
                const CoreMetric *cm = &snap->cores[idx];
                int cx = x + c * cell_w;
                int cp = (cm->tier == TIER_SUPER) ? CP_MAGENTA :
                         (cm->tier == TIER_PERF)  ? CP_CYAN :
                         (cm->tier == TIER_EFF)   ? CP_BLUE : CP_GREEN;

                attron(COLOR_PAIR(cp));
                mvprintw(y, cx, "%-3s", cm->label);
                attroff(COLOR_PAIR(cp));
                draw_bar(y, cx + 4, mini_bar, cm->active_pct, pct_color_pair(cm->active_pct));
                if (cm->freq_mhz > 0.5) {
                    mvprintw(y, cx + 4 + mini_bar + 1, "%4.0f%% %4.0fM", cm->active_pct, cm->freq_mhz);
                } else {
                    mvprintw(y, cx + 4 + mini_bar + 1, "%4.0f%% idle ", cm->active_pct);
                }
            }
            y++;
        }
    }

    return y;
}

static int draw_right_panel(const SystemSnapshot *snap, int y, int x, int w) {
    if (w < 30) return y;

    attron(COLOR_PAIR(CP_CYAN) | A_BOLD);
    mvprintw(y, x, "GPU, THERMAL, POWER & MEMORY");
    attroff(COLOR_PAIR(CP_CYAN) | A_BOLD);
    y++;

    int spark_w = (w >= 56) ? 12 : 0;
    int bar_w   = w - 34 - spark_w;
    if (bar_w < 8) bar_w = 8;

    /* GPU */
    attron(COLOR_PAIR(CP_MAGENTA) | A_BOLD);
    mvprintw(y, x, "GPU   ");
    attroff(COLOR_PAIR(CP_MAGENTA) | A_BOLD);
    if (snap->gpu.available) {
        draw_bar(y, x + 6, bar_w, snap->gpu.active_pct, CP_MAGENTA);
        mvprintw(y, x + 6 + bar_w + 1, "%5.1f%% %4.0f MHz %4.1fW",
                 snap->gpu.active_pct, snap->gpu.freq_mhz, snap->gpu.power_w);
        if (spark_w > 0) {
            draw_sparkline(y, x + w - spark_w, spark_w, &snap->hist_gpu, 100.0, CP_MAGENTA);
        }
    } else {
        mvprintw(y, x + 6, "N/A");
    }
    y++;

    /* Thermal */
    mvprintw(y, x, "Temp  ");
    if (snap->thermal.available) {
        double tmax = snap->thermal.soc_max_c;
        double tpct = (tmax / 105.0) * 100.0;
        int tcp = temp_color_pair(tmax);
        draw_bar(y, x + 6, bar_w, tpct, tcp);
        attron(COLOR_PAIR(tcp) | A_BOLD);
        mvprintw(y, x + 6 + bar_w + 1, "SoC %4.1fC", snap->thermal.soc_avg_c);
        attroff(COLOR_PAIR(tcp) | A_BOLD);
        printw(" (max %4.1fC)", tmax);
        if (spark_w > 0) {
            draw_sparkline(y, x + w - spark_w, spark_w, &snap->hist_temp, 105.0, tcp);
        }
    } else {
        mvprintw(y, x + 6, "N/A");
    }
    y++;

    if (snap->thermal.available) {
        mvprintw(y, x + 6, "Board %4.1fC   SSD/NAND %4.1fC   (%d sensors, 't' view)",
                 snap->thermal.board_avg_c, snap->thermal.nand_c, snap->thermal.sensor_count);
        y++;
    }

    /* Power & Fan */
    mvprintw(y, x, "Power ");
    if (snap->smc.has_power || snap->smc.has_fan) {
        if (snap->smc.has_power) {
            attron(COLOR_PAIR(CP_YELLOW) | A_BOLD);
            printw("Sys %5.2f W", snap->smc.sys_power_w);
            attroff(COLOR_PAIR(CP_YELLOW) | A_BOLD);
        } else {
            printw("Sys N/A");
        }
        if (snap->smc.has_fan && snap->smc.fan_count > 0) {
            const FanInfo *f0 = &snap->smc.fans[0];
            if (f0->mode == 1) {
                attron(COLOR_PAIR(CP_MAGENTA) | A_BOLD);
                printw("  Fan %4.0f/%.0f RPM (MAN)", f0->rpm, f0->target_rpm);
                attroff(COLOR_PAIR(CP_MAGENTA) | A_BOLD);
            } else {
                printw("  Fan %4.0f RPM (AUTO)", f0->rpm);
            }
        } else {
            printw("  Fan: passive");
        }
        if (spark_w > 0 && snap->smc.has_power) {
            draw_sparkline(y, x + w - spark_w, spark_w, &snap->hist_power, 60.0, CP_YELLOW);
        }
    } else {
        printw("N/A");
    }
    y++;

    /* Memory */
    char m_used[24], m_tot[24], m_cache[24];
    fmt_bytes_iec(snap->mem.used_bytes, m_used, sizeof(m_used));
    fmt_bytes_iec(snap->mem.total_bytes, m_tot, sizeof(m_tot));
    fmt_bytes_iec(snap->mem.cached_bytes, m_cache, sizeof(m_cache));
    int mem_bar_w = w - 28;
    if (mem_bar_w < 8) mem_bar_w = 8;

    mvprintw(y, x, "Mem   ");
    draw_stacked_mem_bar(y, x + 6, mem_bar_w, &snap->mem);
    mvprintw(y, x + 6 + mem_bar_w + 1, "%s/%s", m_used, m_tot);
    y++;

    /* Swap + Cached summary */
    char sw_used[24], sw_tot[24];
    fmt_bytes_iec(snap->mem.swap_used_bytes, sw_used, sizeof(sw_used));
    fmt_bytes_iec(snap->mem.swap_total_bytes, sw_tot, sizeof(sw_tot));
    double sw_pct = (snap->mem.swap_total_bytes > 0)
                    ? (100.0 * (double)snap->mem.swap_used_bytes / (double)snap->mem.swap_total_bytes)
                    : 0.0;
    mvprintw(y, x, "Swap  ");
    draw_bar(y, x + 6, mem_bar_w, sw_pct, pct_color_pair(sw_pct));
    mvprintw(y, x + 6 + mem_bar_w + 1, "%s/%s", sw_used, sw_tot);
    y++;

    /* Net & Disk I/O */
    char n_rx[24], n_tx[24], d_rd[24], d_wr[24];
    fmt_rate(snap->io.net_rx_bps, n_rx, sizeof(n_rx));
    fmt_rate(snap->io.net_tx_bps, n_tx, sizeof(n_tx));
    fmt_rate(snap->io.disk_read_bps, d_rd, sizeof(d_rd));
    fmt_rate(snap->io.disk_write_bps, d_wr, sizeof(d_wr));

    mvprintw(y, x, "Net   ");
    attron(COLOR_PAIR(CP_GREEN));
    printw("↓ %-11s", n_rx);
    attroff(COLOR_PAIR(CP_GREEN));
    attron(COLOR_PAIR(CP_CYAN));
    printw("↑ %-11s", n_tx);
    attroff(COLOR_PAIR(CP_CYAN));
    y++;

    mvprintw(y, x, "Disk  ");
    printw("R %-11s W %-11s  (Cache %s)", d_rd, d_wr, m_cache);
    y++;

    return y;
}

static int draw_thermal_panel(const SystemSnapshot *snap, int y, int max_y) {
    if (!snap->thermal.available || y >= max_y) return y;

    attron(COLOR_PAIR(CP_CYAN) | A_BOLD);
    mvprintw(y, 1, "THERMAL SENSORS (top %d, sorted descending — press 't' to close)",
             snap->thermal.sensor_count);
    attroff(COLOR_PAIR(CP_CYAN) | A_BOLD);
    y++;

    int cols = (COLS >= 100) ? 3 : (COLS >= 66 ? 2 : 1);
    int col_w = (COLS - 2) / cols;
    int bar_w = col_w - 28;
    if (bar_w < 6) bar_w = 6;

    int avail_rows = max_y - y;
    if (avail_rows > 8) avail_rows = 8;
    if (avail_rows <= 0) return y;

    int shown = snap->thermal.sensor_count;
    if (shown > avail_rows * cols) shown = avail_rows * cols;
    int rows = (shown + cols - 1) / cols;

    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols; c++) {
            int idx = r + c * rows;
            if (idx >= shown) continue;
            const SensorReading *sr = &snap->thermal.sensors[idx];
            int cx = 1 + c * col_w;
            int tcp = temp_color_pair(sr->temp_c);
            mvprintw(y, cx, "%-16.16s ", sr->name);
            draw_bar(y, cx + 17, bar_w, (sr->temp_c / 105.0) * 100.0, tcp);
            attron(COLOR_PAIR(tcp) | A_BOLD);
            mvprintw(y, cx + 17 + bar_w + 1, "%5.1fC", sr->temp_c);
            attroff(COLOR_PAIR(tcp) | A_BOLD);
        }
        y++;
    }
    return y;
}

static int draw_fan_panel(const SystemSnapshot *snap, const UiState *st, int y, int max_y) {
    if (y >= max_y) return y;

    if (!snap->smc.has_fan || snap->smc.fan_count <= 0) {
        attron(COLOR_PAIR(CP_CYAN) | A_BOLD);
        mvprintw(y, 1, "FAN CONTROL — No controllable fans detected ('f' to close)");
        attroff(COLOR_PAIR(CP_CYAN) | A_BOLD);
        return y + 1;
    }

    const FanInfo *f0 = &snap->smc.fans[0];
    attron(COLOR_PAIR(CP_CYAN) | A_BOLD);
    mvprintw(y, 1, "FAN CONTROL (safe min %.0f - max %.0f RPM, no full stop — 'f' to close)",
             f0->safe_min_rpm, f0->max_rpm);
    attroff(COLOR_PAIR(CP_CYAN) | A_BOLD);
    y++;

    int bar_w = COLS - 56;
    if (bar_w < 8) bar_w = 8;
    if (bar_w > 40) bar_w = 40;

    for (int i = 0; i < snap->smc.fan_count && y < max_y; i++) {
        const FanInfo *fi = &snap->smc.fans[i];
        bool is_man = (fi->mode == 1) || st->manual_fan;
        double pct = (fi->max_rpm > 0.0) ? (100.0 * fi->rpm / fi->max_rpm) : 0.0;

        mvprintw(y, 1, "Fan %d ", i);
        if (is_man) {
            attron(COLOR_PAIR(CP_MAGENTA) | A_BOLD);
            printw("[MAN ] ");
            attroff(COLOR_PAIR(CP_MAGENTA) | A_BOLD);
        } else {
            attron(COLOR_PAIR(CP_GREEN) | A_BOLD);
            printw("[AUTO] ");
            attroff(COLOR_PAIR(CP_GREEN) | A_BOLD);
        }
        draw_bar(y, 14, bar_w, pct, is_man ? CP_MAGENTA : CP_GREEN);
        mvprintw(y, 14 + bar_w + 1, "%4.0f / Tgt %4.0f RPM (%.0f..%.0f)",
                 fi->rpm, is_man && st->manual_fan ? st->manual_target_rpm : fi->target_rpm,
                 fi->safe_min_rpm, fi->max_rpm);
        y++;
    }

    if (y < max_y) {
        mvprintw(y, 1, "[/]: -/+200 RPM   {/}: -/+500 RPM   1-5: Presets (Min/25%%/50%%/75%%/Max)   a: Auto");
        y++;
    }
    if (y < max_y) {
        if (geteuid() != 0) {
            attron(COLOR_PAIR(CP_YELLOW) | A_BOLD);
            mvprintw(y, 1, "Read-only mode (not root): run 'sudo mtop' to control fans.");
            attroff(COLOR_PAIR(CP_YELLOW) | A_BOLD);
            y++;
        } else if (st->manual_fan || f0->mode == 1) {
            attron(COLOR_PAIR(CP_MAGENTA));
            mvprintw(y, 1, "Thermal failsafe at 95C | Auto mode restored on exit.");
            attroff(COLOR_PAIR(CP_MAGENTA));
            y++;
        }
    }
    return y;
}

static void ui_set_status(UiState *st, const char *msg, double secs) {
    snprintf(st->status_msg, sizeof(st->status_msg), "%s", msg);
    st->status_msg_until = now_monotonic() + secs;
}

static void ui_apply_fan_target(const SystemSnapshot *snap, UiState *st, double raw_target) {
    if (!snap->smc.has_fan || snap->smc.fan_count <= 0) {
        ui_set_status(st, "No controllable fans detected", 3.0);
        return;
    }
    const FanInfo *f0 = &snap->smc.fans[0];
    double target = (double)llround(raw_target);
    bool clamped_min = false;
    if (target < f0->safe_min_rpm) {
        target = f0->safe_min_rpm;
        clamped_min = true;
    }
    if (f0->max_rpm > 0.0 && target > f0->max_rpm) {
        target = f0->max_rpm;
    }

    double applied = 0.0;
    FanError err = sensors_fan_set_manual(-1, target, &applied);
    if (err == FAN_OK) {
        st->manual_fan = true;
        st->manual_target_rpm = applied;
        char msg[128];
        if (clamped_min) {
            snprintf(msg, sizeof(msg), "Fan clamped to safe minimum %.0f RPM (MAN)", applied);
        } else {
            snprintf(msg, sizeof(msg), "Fan target set to %.0f RPM (MAN)", applied);
        }
        ui_set_status(st, msg, 3.0);
    } else {
        ui_set_status(st, sensors_fan_strerror(err), 4.0);
    }
}

static void ui_step_fan(const SystemSnapshot *snap, UiState *st, double delta_rpm) {
    if (!snap->smc.has_fan || snap->smc.fan_count <= 0) {
        ui_set_status(st, "No controllable fans detected", 3.0);
        return;
    }
    const FanInfo *f0 = &snap->smc.fans[0];
    double base = st->manual_fan ? st->manual_target_rpm
                                 : (f0->target_rpm > 0.0 ? f0->target_rpm : f0->rpm);
    ui_apply_fan_target(snap, st, base + delta_rpm);
}

static void ui_set_fan_preset(const SystemSnapshot *snap, UiState *st, double frac) {
    if (!snap->smc.has_fan || snap->smc.fan_count <= 0) {
        ui_set_status(st, "No controllable fans detected", 3.0);
        return;
    }
    const FanInfo *f0 = &snap->smc.fans[0];
    double target = f0->safe_min_rpm + frac * (f0->max_rpm - f0->safe_min_rpm);
    ui_apply_fan_target(snap, st, target);
}

static void ui_restore_fan_auto(UiState *st) {
    FanError err = sensors_fan_set_auto(-1);
    if (err == FAN_OK) {
        st->manual_fan = false;
        ui_set_status(st, "Fans restored to AUTO control", 3.0);
    } else {
        ui_set_status(st, sensors_fan_strerror(err), 4.0);
    }
}

static void draw_process_table(const ProcEntry *const *list, int count, UiState *st, int start_y, int end_y) {
    if (start_y >= end_y) return;

    const char *arrow = st->sort_desc ? "▼" : "▲";
    attron(COLOR_PAIR(CP_HEADER) | A_BOLD);
    mvhline(start_y, 0, ' ', COLS);
    mvprintw(start_y, 0, "%7s%-1s %-10s %1s %4s %6s%-1s %5s%-1s %9s %9s%-1s %-s",
             "PID",  (st->sort_key == SORT_PID)  ? arrow : "",
             "USER",
             "S",
             "THR",
             "CPU%", (st->sort_key == SORT_CPU)  ? arrow : "",
             "MEM%", (st->sort_key == SORT_MEM)  ? arrow : "",
             "RSS",
             "TIME+",(st->sort_key == SORT_TIME) ? arrow : "",
             (st->sort_key == SORT_NAME) ? (st->sort_desc ? "COMMAND▼" : "COMMAND▲") : "COMMAND");
    attroff(COLOR_PAIR(CP_HEADER) | A_BOLD);

    int vis_rows = end_y - (start_y + 1);
    if (vis_rows <= 0) return;

    if (count == 0) {
        st->selected_idx  = 0;
        st->scroll_offset = 0;
        mvprintw(start_y + 1, 1, "(no matching processes)");
        return;
    }

    if (st->selected_idx >= count) st->selected_idx = count - 1;
    if (st->selected_idx < 0) st->selected_idx = 0;
    if (st->selected_idx < st->scroll_offset) st->scroll_offset = st->selected_idx;
    if (st->selected_idx >= st->scroll_offset + vis_rows) {
        st->scroll_offset = st->selected_idx - vis_rows + 1;
    }
    if (st->scroll_offset < 0) st->scroll_offset = 0;

    for (int r = 0; r < vis_rows; r++) {
        int idx = st->scroll_offset + r;
        if (idx >= count) break;
        const ProcEntry *p = list[idx];
        int row_y = start_y + 1 + r;

        char rss_str[24], time_str[24];
        fmt_bytes_iec(p->rss_bytes, rss_str, sizeof(rss_str));
        fmt_cputime(p->total_time_ns, time_str, sizeof(time_str));

        bool sel = (idx == st->selected_idx);
        if (sel) {
            attron(COLOR_PAIR(CP_HEADER) | A_BOLD);
            mvhline(row_y, 0, ' ', COLS);
        } else if (p->cpu_pct >= 50.0) {
            attron(COLOR_PAIR(CP_RED));
        } else if (p->cpu_pct >= 15.0) {
            attron(COLOR_PAIR(CP_YELLOW));
        }

        int cmd_col = 62;
        int cmd_max = COLS - cmd_col - 1;
        if (cmd_max < 4) cmd_max = 4;

        mvprintw(row_y, 0, "%7d  %-10.10s %c %4d %6.1f  %5.1f  %9s %9s  %.*s",
                 p->pid, p->user, p->state, p->threads,
                 p->cpu_pct, p->mem_pct, rss_str, time_str,
                 cmd_max, p->cmd);

        if (sel) {
            attroff(COLOR_PAIR(CP_HEADER) | A_BOLD);
        } else if (p->cpu_pct >= 50.0) {
            attroff(COLOR_PAIR(CP_RED));
        } else if (p->cpu_pct >= 15.0) {
            attroff(COLOR_PAIR(CP_YELLOW));
        }
    }
}

static void draw_footer(const UiState *st, double now_t) {
    int y = LINES - 1;
    if (y < 0) return;

    if (st->pending_kill_pid > 0) {
        attron(COLOR_PAIR(CP_RED) | A_REVERSE | A_BOLD);
        mvhline(y, 0, ' ', COLS);
        mvprintw(y, 1, "Send %s to PID %d (%s)? [y/N]",
                 (st->pending_kill_sig == SIGKILL) ? "SIGKILL" : "SIGTERM",
                 st->pending_kill_pid, st->pending_kill_name);
        attroff(COLOR_PAIR(CP_RED) | A_REVERSE | A_BOLD);
        return;
    }

    if (st->filtering) {
        attron(COLOR_PAIR(CP_FOOTER) | A_BOLD);
        mvhline(y, 0, ' ', COLS);
        mvprintw(y, 1, "Filter: %s_  (Enter: apply, Esc: clear)", st->filter_text);
        attroff(COLOR_PAIR(CP_FOOTER) | A_BOLD);
        return;
    }

    if (st->status_msg[0] != '\0' && now_t < st->status_msg_until) {
        attron(COLOR_PAIR(CP_TITLE) | A_BOLD);
        mvhline(y, 0, ' ', COLS);
        mvprintw(y, 1, "%s", st->status_msg);
        attroff(COLOR_PAIR(CP_TITLE) | A_BOLD);
        return;
    }

    attron(COLOR_PAIR(CP_FOOTER));
    mvhline(y, 0, ' ', COLS);
    mvprintw(y, 1, "q:Quit  Space:Pause  /:Filter(%s)  c/m/p/i/n:Sort  t:Thermal  f:Fans  x/X:Kill  +/-:Rate  ?:Help",
             st->filter_text[0] ? st->filter_text : "off");
    attroff(COLOR_PAIR(CP_FOOTER));
}

static void draw_help_overlay(void) {
    int bh = 20;
    int bw = 68;
    if (LINES < bh + 2 || COLS < bw + 2) return;

    int sy = (LINES - bh) / 2;
    int sx = (COLS - bw) / 2;

    attron(COLOR_PAIR(CP_TITLE));
    for (int r = 0; r < bh; r++) {
        mvhline(sy + r, sx, ' ', bw);
    }
    box(stdscr, 0, 0);
    mvprintw(sy + 1, sx + 2, "mtop %s — Keyboard Shortcuts", MTOP_VERSION);
    mvprintw(sy + 3, sx + 2, "Up/Down, j/k, PgUp/PgDn, g/G : Navigate process list");
    mvprintw(sy + 4, sx + 2, "/                            : Filter by name/cmd/user/PID");
    mvprintw(sy + 5, sx + 2, "Esc                          : Clear filter");
    mvprintw(sy + 6, sx + 2, "c / m / p / i / n            : Sort CPU%% / MEM%% / PID / TIME / NAME");
    mvprintw(sy + 7, sx + 2, "r                            : Reverse sort order");
    mvprintw(sy + 8, sx + 2, "t                            : Toggle Thermal Sensors panel");
    mvprintw(sy + 9, sx + 2, "f                            : Toggle Fan Control panel");
    mvprintw(sy + 10, sx + 2, "[ / ]  or  { / }             : Fan -/+200 RPM  or  -/+500 RPM");
    mvprintw(sy + 11, sx + 2, "1-5 (in Fan panel) / a       : Fan presets (Min..Max) / Auto mode");
    mvprintw(sy + 12, sx + 2, "x / X                        : Kill process (SIGTERM / SIGKILL)");
    mvprintw(sy + 13, sx + 2, "Space                        : Pause / Resume live updates");
    mvprintw(sy + 14, sx + 2, "+ / -                        : Faster / Slower refresh rate");
    mvprintw(sy + 15, sx + 2, "h / ? / q / F10              : Close help / Quit mtop");
    mvprintw(sy + 17, sx + 2, "Press any key to close...");
    attroff(COLOR_PAIR(CP_TITLE));
}

/* ---------------- Public UI API ---------------- */

int ui_run(SystemSnapshot *snap, double delay_sec) {
    if (!snap) return -1;
    setlocale(LC_ALL, "");
    initscr();
    if (has_colors()) {
        start_color();
        use_default_colors();
        init_pair(CP_CYAN,    COLOR_CYAN,    -1);
        init_pair(CP_GREEN,   COLOR_GREEN,   -1);
        init_pair(CP_YELLOW,  COLOR_YELLOW,  -1);
        init_pair(CP_RED,     COLOR_RED,     -1);
        init_pair(CP_MAGENTA, COLOR_MAGENTA, -1);
        init_pair(CP_BLUE,    COLOR_BLUE,    -1);
        init_pair(CP_TITLE,   COLOR_WHITE,   COLOR_BLUE);
        init_pair(CP_HEADER,  COLOR_BLACK,   COLOR_CYAN);
        init_pair(CP_FOOTER,  COLOR_BLACK,   COLOR_WHITE);
        init_pair(CP_DIM,     COLOR_WHITE,   -1);
    }

    cbreak();
    noecho();
    keypad(stdscr, TRUE);
    curs_set(0);
    timeout(100);

    const ProcEntry **plist = calloc(MAX_PROCS, sizeof(const ProcEntry *));
    if (!plist) {
        endwin();
        return -1;
    }

    UiState st;
    memset(&st, 0, sizeof(st));
    st.sort_key  = SORT_CPU;
    st.sort_desc = true;

    double last_sample = now_monotonic();
    /* Take first full sample immediately (caller already slept >=200ms after init) */
    sensors_sample(snap, 0.25);
    sysinfo_sample(snap, 0.25);

    while (!g_stop) {
        double now_t = now_monotonic();
        double dt    = now_t - last_sample;
        if (!st.paused && dt >= delay_sec) {
            sensors_sample(snap, dt);
            sysinfo_sample(snap, dt);
            last_sample = now_t;

            if (st.manual_fan) {
                if (snap->thermal.available && snap->thermal.soc_max_c >= 95.0) {
                    sensors_fan_set_auto(-1);
                    st.manual_fan = false;
                    ui_set_status(&st, "Thermal failsafe (>=95C): fans restored to AUTO!", 6.0);
                } else if (snap->smc.fan_count > 0 && snap->smc.fans[0].mode != 1) {
                    sensors_fan_set_manual(-1, st.manual_target_rpm, NULL);
                }
            }
        }

        int pcount = filter_and_sort_procs(snap, &st, plist, MAX_PROCS);

        erase();
        int y = draw_header_bar(snap, &st, delay_sec);
        y++;

        if (COLS >= 98) {
            int left_w  = (COLS - 3) / 2;
            int right_x = left_w + 2;
            int right_w = COLS - right_x - 1;
            int y_l = draw_cpu_panel(snap, y, 1, left_w);
            int y_r = draw_right_panel(snap, y, right_x, right_w);
            y = (y_l > y_r ? y_l : y_r) + 1;
        } else {
            y = draw_cpu_panel(snap, y, 1, COLS - 2);
            y++;
            y = draw_right_panel(snap, y, 1, COLS - 2);
            y++;
        }

        if (st.show_fan_panel) {
            y = draw_fan_panel(snap, &st, y, LINES - 5);
            y++;
        }
        if (st.show_thermal) {
            y = draw_thermal_panel(snap, y, LINES - 5);
            y++;
        }

        draw_process_table(plist, pcount, &st, y, LINES - 1);
        draw_footer(&st, now_t);
        if (st.show_help) {
            draw_help_overlay();
        }
        refresh();

        int ch = getch();
        if (ch == ERR) continue;

        if (st.show_help) {
            st.show_help = false;
            continue;
        }

        if (st.pending_kill_pid > 0) {
            if (ch == 'y' || ch == 'Y') {
                if (kill(st.pending_kill_pid, st.pending_kill_sig) == 0) {
                    snprintf(st.status_msg, sizeof(st.status_msg),
                             "Sent %s to PID %d (%s)",
                             (st.pending_kill_sig == SIGKILL) ? "SIGKILL" : "SIGTERM",
                             st.pending_kill_pid, st.pending_kill_name);
                } else {
                    snprintf(st.status_msg, sizeof(st.status_msg),
                             "Failed to signal PID %d (permission denied or exited)",
                             st.pending_kill_pid);
                }
                st.status_msg_until = now_monotonic() + 3.0;
            }
            st.pending_kill_pid = 0;
            continue;
        }

        if (st.filtering) {
            size_t flen = strlen(st.filter_text);
            if (ch == 27) { /* Esc */
                st.filter_text[0] = '\0';
                st.filtering = false;
                st.selected_idx = 0;
                st.scroll_offset = 0;
            } else if (ch == '\n' || ch == '\r' || ch == KEY_ENTER) {
                st.filtering = false;
                st.selected_idx = 0;
                st.scroll_offset = 0;
            } else if (ch == KEY_BACKSPACE || ch == 127 || ch == 8) {
                if (flen > 0) st.filter_text[flen - 1] = '\0';
            } else if (isprint(ch) && flen + 1 < sizeof(st.filter_text)) {
                st.filter_text[flen]     = (char)ch;
                st.filter_text[flen + 1] = '\0';
            }
            continue;
        }

        int table_rows = (LINES - 1) - (y + 1);
        if (table_rows < 1) table_rows = 1;

        switch (ch) {
            case 'q':
            case 'Q':
            case KEY_F(10):
                g_stop = 1;
                break;
            case ' ':
                st.paused = !st.paused;
                if (!st.paused) last_sample = now_monotonic() - delay_sec;
                break;
            case '/':
                st.filtering = true;
                break;
            case 27: /* Esc */
                st.filter_text[0] = '\0';
                break;
            case 'c':
                st.sort_key = SORT_CPU;
                st.sort_desc = true;
                break;
            case 'm':
                st.sort_key = SORT_MEM;
                st.sort_desc = true;
                break;
            case 'p':
                st.sort_key = SORT_PID;
                st.sort_desc = false;
                break;
            case 'i':
                st.sort_key = SORT_TIME;
                st.sort_desc = true;
                break;
            case 'n':
                st.sort_key = SORT_NAME;
                st.sort_desc = false;
                break;
            case 'r':
                st.sort_desc = !st.sort_desc;
                break;
            case 't':
                st.show_thermal = !st.show_thermal;
                break;
            case 'f':
                st.show_fan_panel = !st.show_fan_panel;
                break;
            case '[':
                ui_step_fan(snap, &st, -200.0);
                break;
            case ']':
                ui_step_fan(snap, &st, 200.0);
                break;
            case '{':
                ui_step_fan(snap, &st, -500.0);
                break;
            case '}':
                ui_step_fan(snap, &st, 500.0);
                break;
            case 'a':
                ui_restore_fan_auto(&st);
                break;
            case '1':
                if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 0.0);
                break;
            case '2':
                if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 0.25);
                break;
            case '3':
                if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 0.50);
                break;
            case '4':
                if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 0.75);
                break;
            case '5':
                if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 1.0);
                break;
            case 'h':
            case '?':
                st.show_help = !st.show_help;
                break;
            case '+':
            case '=': {
                for (int i = NUM_DELAY_STEPS - 1; i >= 0; i--) {
                    if (DELAY_STEPS[i] < delay_sec - 0.01) {
                        delay_sec = DELAY_STEPS[i];
                        break;
                    }
                }
                break;
            }
            case '-':
            case '_': {
                for (int i = 0; i < NUM_DELAY_STEPS; i++) {
                    if (DELAY_STEPS[i] > delay_sec + 0.01) {
                        delay_sec = DELAY_STEPS[i];
                        break;
                    }
                }
                break;
            }
            case KEY_UP:
            case 'k':
                if (st.selected_idx > 0) st.selected_idx--;
                break;
            case KEY_DOWN:
            case 'j':
                if (st.selected_idx + 1 < pcount) st.selected_idx++;
                break;
            case KEY_PPAGE:
                st.selected_idx -= table_rows;
                if (st.selected_idx < 0) st.selected_idx = 0;
                break;
            case KEY_NPAGE:
                st.selected_idx += table_rows;
                if (st.selected_idx >= pcount) st.selected_idx = pcount > 0 ? pcount - 1 : 0;
                break;
            case 'g':
            case KEY_HOME:
                st.selected_idx = 0;
                break;
            case 'G':
            case KEY_END:
                st.selected_idx = pcount > 0 ? pcount - 1 : 0;
                break;
            case 'x':
            case 'X':
                if (pcount > 0 && st.selected_idx < pcount) {
                    const ProcEntry *selp = plist[st.selected_idx];
                    st.pending_kill_pid = selp->pid;
                    st.pending_kill_sig = (ch == 'X') ? SIGKILL : SIGTERM;
                    snprintf(st.pending_kill_name, sizeof(st.pending_kill_name), "%s", selp->name);
                }
                break;
            default:
                break;
        }
    }

    if (st.manual_fan) {
        sensors_fan_set_auto(-1);
    }

    endwin();
    free(plist);
    return 0;
}

void ui_print_once(const SystemSnapshot *snap) {
    char up[32];
    fmt_uptime(snap->uptime_sec, up, sizeof(up));
    printf("mtop %s | %s (%s) | macOS %s | Up %s | Load %.2f %.2f %.2f | Tasks %d (%d run)\n",
           MTOP_VERSION, snap->chip_name, snap->hw_model, snap->os_version,
           up, snap->loadavg[0], snap->loadavg[1], snap->loadavg[2],
           snap->total_procs, snap->running_procs);

    printf("\nCPU Overall: %.1f%% (user %.1f%%, sys %.1f%%, idle %.1f%%)\n",
           snap->cpu.total_pct, snap->cpu.user_pct, snap->cpu.sys_pct, snap->cpu.idle_pct);

    for (int i = 0; i < snap->cluster_count; i++) {
        const ClusterMetric *cl = &snap->clusters[i];
        printf("  Cluster %-11s (%2d cores): %5.1f%%  %4.0f MHz (range %.0f-%.0f MHz)\n",
               cl->name, cl->core_count, cl->active_pct, cl->freq_mhz, cl->min_mhz, cl->max_mhz);
    }

    if (snap->core_count > 0) {
        printf("  Per-core:");
        for (int i = 0; i < snap->core_count; i++) {
            const CoreMetric *cm = &snap->cores[i];
            if (i % 4 == 0) printf("\n   ");
            printf(" %-3s %5.1f%% @ %4.0f MHz |", cm->label, cm->active_pct, cm->freq_mhz);
        }
        printf("\n");
    }

    printf("\nGPU: ");
    if (snap->gpu.available) {
        printf("%.1f%%  %4.0f MHz (max %.0f MHz)  %.2f W\n",
               snap->gpu.active_pct, snap->gpu.freq_mhz, snap->gpu.max_mhz, snap->gpu.power_w);
    } else {
        printf("N/A\n");
    }

    printf("Thermal: ");
    if (snap->thermal.available) {
        printf("SoC avg %.1f C (min %.1f C, max %.1f C) | Board %.1f C | SSD/NAND %.1f C (%d sensors)\n",
               snap->thermal.soc_avg_c, snap->thermal.soc_min_c, snap->thermal.soc_max_c,
               snap->thermal.board_avg_c, snap->thermal.nand_c, snap->thermal.sensor_count);
        int top_s = snap->thermal.sensor_count < 8 ? snap->thermal.sensor_count : 8;
        printf("  Top sensors:");
        for (int i = 0; i < top_s; i++) {
            printf(" %s=%.1fC", snap->thermal.sensors[i].name, snap->thermal.sensors[i].temp_c);
        }
        printf("\n");
    } else {
        printf("N/A\n");
    }

    printf("Power & Fan: ");
    if (snap->smc.has_power) printf("System %.2f W", snap->smc.sys_power_w);
    else printf("System N/A");
    if (snap->smc.has_fan && snap->smc.fan_count > 0) {
        printf("\n");
        for (int i = 0; i < snap->smc.fan_count; i++) {
            const FanInfo *fi = &snap->smc.fans[i];
            printf("  Fan %d: %.0f RPM (target %.0f RPM, %s, safe min %.0f - max %.0f RPM)\n",
                   i, fi->rpm, fi->target_rpm,
                   (fi->mode == 1) ? "MANUAL" : "AUTO",
                   fi->safe_min_rpm, fi->max_rpm);
        }
    } else {
        printf(" | Fan N/A\n");
    }

    char m_used[24], m_tot[24], m_app[24], m_wired[24], m_comp[24], m_cache[24];
    char sw_used[24], sw_tot[24];
    fmt_bytes_iec(snap->mem.used_bytes, m_used, sizeof(m_used));
    fmt_bytes_iec(snap->mem.total_bytes, m_tot, sizeof(m_tot));
    fmt_bytes_iec(snap->mem.app_bytes, m_app, sizeof(m_app));
    fmt_bytes_iec(snap->mem.wired_bytes, m_wired, sizeof(m_wired));
    fmt_bytes_iec(snap->mem.compressed_bytes, m_comp, sizeof(m_comp));
    fmt_bytes_iec(snap->mem.cached_bytes, m_cache, sizeof(m_cache));
    fmt_bytes_iec(snap->mem.swap_used_bytes, sw_used, sizeof(sw_used));
    fmt_bytes_iec(snap->mem.swap_total_bytes, sw_tot, sizeof(sw_tot));
    printf("Memory: %s / %s (App %s, Wired %s, Compressed %s, Cached %s) | Swap: %s / %s\n",
           m_used, m_tot, m_app, m_wired, m_comp, m_cache, sw_used, sw_tot);

    char n_rx[24], n_tx[24], d_rd[24], d_wr[24];
    fmt_rate(snap->io.net_rx_bps, n_rx, sizeof(n_rx));
    fmt_rate(snap->io.net_tx_bps, n_tx, sizeof(n_tx));
    fmt_rate(snap->io.disk_read_bps, d_rd, sizeof(d_rd));
    fmt_rate(snap->io.disk_write_bps, d_wr, sizeof(d_wr));
    printf("I/O: Net RX %s TX %s | Disk R %s W %s\n", n_rx, n_tx, d_rd, d_wr);

    const ProcEntry **plist = calloc(MAX_PROCS, sizeof(const ProcEntry *));
    if (plist) {
        UiState st = { .sort_key = SORT_CPU, .sort_desc = true };
        int cnt = filter_and_sort_procs(snap, &st, plist, MAX_PROCS);
        int top = cnt < 15 ? cnt : 15;
        printf("\nTop %d Processes (by CPU%%):\n", top);
        printf("%7s  %-10s %1s %4s %6s  %5s  %9s %9s  %s\n",
               "PID", "USER", "S", "THR", "CPU%", "MEM%", "RSS", "TIME+", "COMMAND");
        for (int i = 0; i < top; i++) {
            const ProcEntry *p = plist[i];
            char rss[24], tm[24];
            fmt_bytes_iec(p->rss_bytes, rss, sizeof(rss));
            fmt_cputime(p->total_time_ns, tm, sizeof(tm));
            printf("%7d  %-10.10s %c %4d %6.1f  %5.1f  %9s %9s  %.80s\n",
                   p->pid, p->user, p->state, p->threads,
                   p->cpu_pct, p->mem_pct, rss, tm, p->cmd);
        }
        free(plist);
    }
}
