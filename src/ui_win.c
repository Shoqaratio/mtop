#define WIN32_LEAN_AND_MEAN
#include "mtop.h"

#include <windows.h>
#include <conio.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif

/* ---------------- State & Types ---------------- */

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
} WinUiState;

static const double DELAY_STEPS[] = { 0.25, 0.5, 1.0, 2.0, 5.0 };
static const int    NUM_DELAY_STEPS = 5;

/* ---------------- ANSI Frame Buffer ---------------- */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} FrameBuf;

static void fb_init(FrameBuf *fb) {
    fb->cap  = 65536;
    fb->len  = 0;
    fb->data = (char *)malloc(fb->cap);
}

static void fb_free(FrameBuf *fb) {
    free(fb->data);
    fb->data = NULL;
    fb->len = fb->cap = 0;
}

static void fb_append_n(FrameBuf *fb, const char *s, size_t n) {
    if (!fb->data || n == 0) return;
    if (fb->len + n + 1 > fb->cap) {
        size_t new_cap = (fb->cap * 2 > fb->len + n + 1024) ? fb->cap * 2 : (fb->len + n + 4096);
        char *p = (char *)realloc(fb->data, new_cap);
        if (!p) return;
        fb->data = p;
        fb->cap  = new_cap;
    }
    memcpy(fb->data + fb->len, s, n);
    fb->len += n;
    fb->data[fb->len] = '\0';
}

static void fb_appendf(FrameBuf *fb, const char *fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t w = ((size_t)n < sizeof(tmp)) ? (size_t)n : (sizeof(tmp) - 1);
        fb_append_n(fb, tmp, w);
    }
}

static void fb_goto(FrameBuf *fb, int y, int x) {
    fb_appendf(fb, "\x1b[%d;%dH", y + 1, x + 1);
}

/* ---------------- Formatting Helpers ---------------- */

static double win_now_sec(void) {
    return (double)GetTickCount64() / 1000.0;
}

static void fmt_bytes_iec(uint64_t b, char *buf, size_t sz) {
    double v = (double)b;
    if (v >= 1073741824.0)      snprintf(buf, sz, "%.2f GiB", v / 1073741824.0);
    else if (v >= 1048576.0)    snprintf(buf, sz, "%.1f MiB", v / 1048576.0);
    else if (v >= 1024.0)       snprintf(buf, sz, "%.0f KiB", v / 1024.0);
    else                        snprintf(buf, sz, "%llu B", (unsigned long long)b);
}

static void fmt_rate(double bps, char *buf, size_t sz) {
    if (bps < 0.0) bps = 0.0;
    if (bps >= 1073741824.0)      snprintf(buf, sz, "%.2f GiB/s", bps / 1073741824.0);
    else if (bps >= 1048576.0)    snprintf(buf, sz, "%.2f MiB/s", bps / 1048576.0);
    else if (bps >= 1024.0)       snprintf(buf, sz, "%.1f KiB/s", bps / 1024.0);
    else                          snprintf(buf, sz, "%.0f B/s", bps);
}

static void fmt_uptime(uint64_t sec, char *buf, size_t sz) {
    uint64_t days  = sec / 86400;
    uint64_t hours = (sec % 86400) / 3600;
    uint64_t mins  = (sec % 3600) / 60;
    uint64_t secs  = sec % 60;
    if (days > 0)       snprintf(buf, sz, "%llud %02lluh %02llum", (unsigned long long)days, (unsigned long long)hours, (unsigned long long)mins);
    else if (hours > 0) snprintf(buf, sz, "%lluh %02llum %02llus", (unsigned long long)hours, (unsigned long long)mins, (unsigned long long)secs);
    else                snprintf(buf, sz, "%llum %02llus", (unsigned long long)mins, (unsigned long long)secs);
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

static const char *ansi_pct_color(double pct) {
    if (pct >= 80.0) return "\x1b[1;31m";
    if (pct >= 50.0) return "\x1b[1;33m";
    return "\x1b[1;32m";
}

static const char *ansi_temp_color(double temp_c) {
    if (temp_c >= 80.0) return "\x1b[1;31m";
    if (temp_c >= 60.0) return "\x1b[1;33m";
    return "\x1b[1;32m";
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

static SortKey g_cmp_key  = SORT_CPU;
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

static int filter_and_sort_procs(const SystemSnapshot *snap, const WinUiState *st,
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

/* ---------------- Drawing Primitives ---------------- */

static void draw_bar_vt(FrameBuf *fb, int width, double pct, const char *col) {
    if (width < 3) return;
    if (pct < 0.0) pct = 0.0;
    if (pct > 100.0) pct = 100.0;
    int inner = width - 2;
    int fill  = (int)llround((pct / 100.0) * inner);
    if (fill > inner) fill = inner;
    if (fill < 0) fill = 0;

    fb_appendf(fb, "[%s", col);
    for (int i = 0; i < fill; i++) fb_append_n(fb, "|", 1);
    fb_appendf(fb, "\x1b[0;90m");
    for (int i = fill; i < inner; i++) fb_append_n(fb, " ", 1);
    fb_appendf(fb, "\x1b[0m]");
}

static void draw_stacked_mem_vt(FrameBuf *fb, int width, const MemMetric *m) {
    if (width < 3 || m->total_bytes == 0) {
        draw_bar_vt(fb, width, 0.0, "\x1b[1;32m");
        return;
    }
    int inner = width - 2;
    double tot = (double)m->total_bytes;
    int w_app  = (int)llround(((double)m->app_bytes / tot) * inner);
    int w_wire = (int)llround(((double)m->wired_bytes / tot) * inner);
    int w_comp = (int)llround(((double)m->compressed_bytes / tot) * inner);
    if (w_app + w_wire > inner) w_app = inner - w_wire;
    if (w_app + w_wire + w_comp > inner) w_comp = inner - w_app - w_wire;

    fb_appendf(fb, "[\x1b[1;32m");
    for (int i = 0; i < w_app; i++) fb_append_n(fb, "|", 1);
    fb_appendf(fb, "\x1b[1;34m");
    for (int i = 0; i < w_wire; i++) fb_append_n(fb, "|", 1);
    fb_appendf(fb, "\x1b[1;33m");
    for (int i = 0; i < w_comp; i++) fb_append_n(fb, "|", 1);
    fb_appendf(fb, "\x1b[0m");
    int rem = inner - (w_app + w_wire + w_comp);
    for (int i = 0; i < rem; i++) fb_append_n(fb, " ", 1);
    fb_append_n(fb, "]", 1);
}

static void draw_sparkline_vt(FrameBuf *fb, int width, const RingBuf *rb, double max_val, const char *col) {
    static const char *BLOCKS[8] = { "▁", "▂", "▃", "▄", "▅", "▆", "▇", "█" };
    if (width <= 0 || !rb || rb->count == 0) return;

    int show = rb->count < width ? rb->count : width;
    int start = (rb->head - show + HIST_LEN) % HIST_LEN;

    fb_appendf(fb, "%s", col);
    for (int i = 0; i < width - show; i++) fb_append_n(fb, " ", 1);
    for (int i = 0; i < show; i++) {
        double v = rb->vals[(start + i) % HIST_LEN];
        double ratio = (max_val > 0.0) ? (v / max_val) : 0.0;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        int idx = (int)(ratio * 7.0 + 0.5);
        if (idx < 0) idx = 0;
        if (idx > 7) idx = 7;
        fb_append_n(fb, BLOCKS[idx], strlen(BLOCKS[idx]));
    }
    fb_appendf(fb, "\x1b[0m");
}

/* ---------------- Fan Control Helpers ---------------- */

static void ui_set_status(WinUiState *st, const char *msg, double secs) {
    snprintf(st->status_msg, sizeof(st->status_msg), "%s", msg);
    st->status_msg_until = win_now_sec() + secs;
}

static void ui_apply_fan_target(const SystemSnapshot *snap, WinUiState *st, double raw_target) {
    if (!snap->smc.has_fan || snap->smc.fan_count <= 0) {
        ui_set_status(st, "No controllable fans detected", 3.0);
        return;
    }
    const FanInfo *f0 = &snap->smc.fans[0];
    const char *unit = f0->is_percent ? "%" : " RPM";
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
            snprintf(msg, sizeof(msg), "Fan clamped to safe minimum %.0f%s (MAN)", applied, unit);
        } else {
            snprintf(msg, sizeof(msg), "Fan target set to %.0f%s (MAN)", applied, unit);
        }
        ui_set_status(st, msg, 3.0);
    } else {
        ui_set_status(st, sensors_fan_strerror(err), 4.0);
    }
}

static void ui_step_fan(const SystemSnapshot *snap, WinUiState *st, double frac_step) {
    if (!snap->smc.has_fan || snap->smc.fan_count <= 0) {
        ui_set_status(st, "No controllable fans detected", 3.0);
        return;
    }
    const FanInfo *f0 = &snap->smc.fans[0];
    double step = f0->is_percent ? (frac_step * 100.0) : (frac_step * 2000.0);
    double base = st->manual_fan ? st->manual_target_rpm
                                 : (f0->target_rpm > 0.0 ? f0->target_rpm : f0->rpm);
    ui_apply_fan_target(snap, st, base + step);
}

static void ui_set_fan_preset(const SystemSnapshot *snap, WinUiState *st, double frac) {
    if (!snap->smc.has_fan || snap->smc.fan_count <= 0) {
        ui_set_status(st, "No controllable fans detected", 3.0);
        return;
    }
    const FanInfo *f0 = &snap->smc.fans[0];
    double target = f0->safe_min_rpm + frac * (f0->max_rpm - f0->safe_min_rpm);
    ui_apply_fan_target(snap, st, target);
}

static void ui_restore_fan_auto(WinUiState *st) {
    FanError err = sensors_fan_set_auto(-1);
    if (err == FAN_OK) {
        st->manual_fan = false;
        ui_set_status(st, "Fans restored to AUTO control", 3.0);
    } else {
        ui_set_status(st, sensors_fan_strerror(err), 4.0);
    }
}

/* ---------------- Frame Renderer ---------------- */

static int render_cpu_panel(FrameBuf *fb, const SystemSnapshot *snap, int y, int x, int w) {
    if (w < 30) return y;
    fb_goto(fb, y, x);
    fb_appendf(fb, "\x1b[1;36mCPU & FREQUENCIES\x1b[0m");
    y++;

    int spark_w = (w >= 54) ? 14 : 0;
    int bar_w   = w - 28 - spark_w;
    if (bar_w < 8) bar_w = 8;

    fb_goto(fb, y, x);
    fb_appendf(fb, "Total  ");
    draw_bar_vt(fb, bar_w, snap->cpu.total_pct, ansi_pct_color(snap->cpu.total_pct));
    fb_appendf(fb, " %5.1f%% u:%4.1f s:%4.1f",
               snap->cpu.total_pct, snap->cpu.user_pct, snap->cpu.sys_pct);
    if (spark_w > 0) {
        fb_goto(fb, y, x + w - spark_w);
        draw_sparkline_vt(fb, spark_w, &snap->hist_cpu, 100.0, "\x1b[32m");
    }
    y++;

    int cl_bar_w = w - 28;
    if (cl_bar_w < 8) cl_bar_w = 8;
    for (int i = 0; i < snap->cluster_count; i++) {
        const ClusterMetric *cl = &snap->clusters[i];
        fb_goto(fb, y, x);
        fb_appendf(fb, "\x1b[1;36m%-11.11s\x1b[0m ", cl->name);
        draw_bar_vt(fb, cl_bar_w, cl->active_pct, "\x1b[1;36m");
        if (cl->freq_mhz > 0.5) {
            fb_appendf(fb, " %5.1f%% %4.0f MHz", cl->active_pct, cl->freq_mhz);
        } else {
            fb_appendf(fb, " %5.1f%%  idle", cl->active_pct);
        }
        y++;
    }

    int show_cores = snap->core_count;
    if (show_cores > 16) show_cores = 16; /* keep room for process table */
    if (show_cores > 0) {
        int cols_grid = (w >= 54) ? 2 : 1;
        int cell_w    = (cols_grid == 2) ? (w / 2) : w;
        int mini_bar  = cell_w - 19;
        if (mini_bar < 5) mini_bar = 5;

        int rows = (show_cores + cols_grid - 1) / cols_grid;
        for (int r = 0; r < rows; r++) {
            for (int c = 0; c < cols_grid; c++) {
                int idx = r + c * rows;
                if (idx >= show_cores) continue;
                const CoreMetric *cm = &snap->cores[idx];
                int cx = x + c * cell_w;
                fb_goto(fb, y, cx);
                fb_appendf(fb, "\x1b[36m%-3s\x1b[0m ", cm->label);
                draw_bar_vt(fb, mini_bar, cm->active_pct, ansi_pct_color(cm->active_pct));
                if (cm->freq_mhz > 0.5) {
                    fb_appendf(fb, " %4.0f%% %4.0fM", cm->active_pct, cm->freq_mhz);
                } else {
                    fb_appendf(fb, " %4.0f%% idle ", cm->active_pct);
                }
            }
            y++;
        }
    }
    return y;
}

static int render_right_panel(FrameBuf *fb, const SystemSnapshot *snap, int y, int x, int w) {
    if (w < 30) return y;
    fb_goto(fb, y, x);
    fb_appendf(fb, "\x1b[1;36mGPU, THERMAL, POWER & MEMORY\x1b[0m");
    y++;

    int spark_w = (w >= 56) ? 12 : 0;
    int bar_w   = w - 34 - spark_w;
    if (bar_w < 8) bar_w = 8;

    fb_goto(fb, y, x);
    fb_appendf(fb, "\x1b[1;35mGPU   \x1b[0m");
    if (snap->gpu.available) {
        draw_bar_vt(fb, bar_w, snap->gpu.active_pct, "\x1b[1;35m");
        fb_appendf(fb, " %5.1f%% %4.0f MHz %4.1fW", snap->gpu.active_pct, snap->gpu.freq_mhz, snap->gpu.power_w);
        if (spark_w > 0) {
            fb_goto(fb, y, x + w - spark_w);
            draw_sparkline_vt(fb, spark_w, &snap->hist_gpu, 100.0, "\x1b[35m");
        }
    } else {
        fb_appendf(fb, "N/A");
    }
    y++;

    fb_goto(fb, y, x);
    fb_appendf(fb, "Temp  ");
    if (snap->thermal.available) {
        double tmax = snap->thermal.soc_max_c;
        const char *tc = ansi_temp_color(tmax);
        draw_bar_vt(fb, bar_w, (tmax / 105.0) * 100.0, tc);
        fb_appendf(fb, " %sSoC %4.1fC\x1b[0m (max %4.1fC)", tc, snap->thermal.soc_avg_c, tmax);
        if (spark_w > 0) {
            fb_goto(fb, y, x + w - spark_w);
            draw_sparkline_vt(fb, spark_w, &snap->hist_temp, 105.0, tc);
        }
    } else {
        fb_appendf(fb, "N/A");
    }
    y++;

    if (snap->thermal.available) {
        fb_goto(fb, y, x + 6);
        fb_appendf(fb, "Board %4.1fC   SSD %4.1fC   (%d sensors, 't' view)",
                   snap->thermal.board_avg_c, snap->thermal.nand_c, snap->thermal.sensor_count);
        y++;
    }

    fb_goto(fb, y, x);
    fb_appendf(fb, "Power ");
    if (snap->smc.has_power) {
        fb_appendf(fb, "\x1b[1;33mSys %5.2f W\x1b[0m", snap->smc.sys_power_w);
    } else {
        fb_appendf(fb, "Sys N/A");
    }
    if (snap->smc.has_fan && snap->smc.fan_count > 0) {
        const FanInfo *f0 = &snap->smc.fans[0];
        const char *unit = f0->is_percent ? "%" : " RPM";
        if (f0->mode == 1) {
            fb_appendf(fb, "  \x1b[1;35mFan %4.0f/%.0f%s (MAN)\x1b[0m", f0->rpm, f0->target_rpm, unit);
        } else {
            fb_appendf(fb, "  Fan %4.0f%s (AUTO)", f0->rpm, unit);
        }
    } else {
        fb_appendf(fb, "  Fan: N/A");
    }
    if (spark_w > 0 && snap->smc.has_power) {
        fb_goto(fb, y, x + w - spark_w);
        draw_sparkline_vt(fb, spark_w, &snap->hist_power, 200.0, "\x1b[33m");
    }
    y++;

    char m_used[24], m_tot[24], m_cache[24];
    fmt_bytes_iec(snap->mem.used_bytes, m_used, sizeof(m_used));
    fmt_bytes_iec(snap->mem.total_bytes, m_tot, sizeof(m_tot));
    fmt_bytes_iec(snap->mem.cached_bytes, m_cache, sizeof(m_cache));
    int mem_bar_w = w - 28;
    if (mem_bar_w < 8) mem_bar_w = 8;

    fb_goto(fb, y, x);
    fb_appendf(fb, "Mem   ");
    draw_stacked_mem_vt(fb, mem_bar_w, &snap->mem);
    fb_appendf(fb, " %s/%s", m_used, m_tot);
    y++;

    char sw_used[24], sw_tot[24];
    fmt_bytes_iec(snap->mem.swap_used_bytes, sw_used, sizeof(sw_used));
    fmt_bytes_iec(snap->mem.swap_total_bytes, sw_tot, sizeof(sw_tot));
    double sw_pct = (snap->mem.swap_total_bytes > 0)
                    ? (100.0 * (double)snap->mem.swap_used_bytes / (double)snap->mem.swap_total_bytes) : 0.0;
    fb_goto(fb, y, x);
    fb_appendf(fb, "Swap  ");
    draw_bar_vt(fb, mem_bar_w, sw_pct, ansi_pct_color(sw_pct));
    fb_appendf(fb, " %s/%s", sw_used, sw_tot);
    y++;

    char n_rx[24], n_tx[24], d_rd[24], d_wr[24];
    fmt_rate(snap->io.net_rx_bps, n_rx, sizeof(n_rx));
    fmt_rate(snap->io.net_tx_bps, n_tx, sizeof(n_tx));
    fmt_rate(snap->io.disk_read_bps, d_rd, sizeof(d_rd));
    fmt_rate(snap->io.disk_write_bps, d_wr, sizeof(d_wr));

    fb_goto(fb, y, x);
    fb_appendf(fb, "Net   \x1b[32m↓ %-11s\x1b[0m \x1b[36m↑ %-11s\x1b[0m", n_rx, n_tx);
    y++;
    fb_goto(fb, y, x);
    fb_appendf(fb, "Disk  R %-11s W %-11s  (Cache %s)", d_rd, d_wr, m_cache);
    y++;

    return y;
}

static int render_fan_panel(FrameBuf *fb, const SystemSnapshot *snap, const WinUiState *st, int y, int max_y, int cols) {
    if (y >= max_y) return y;
    if (!snap->smc.has_fan || snap->smc.fan_count <= 0) {
        fb_goto(fb, y, 1);
        fb_appendf(fb, "\x1b[1;36mFAN CONTROL — No controllable fans detected ('f' to close)\x1b[0m");
        return y + 1;
    }

    const FanInfo *f0 = &snap->smc.fans[0];
    const char *unit = f0->is_percent ? "%" : " RPM";
    fb_goto(fb, y, 1);
    fb_appendf(fb, "\x1b[1;36mFAN CONTROL (safe min %.0f - max %.0f%s, no full stop — 'f' to close)\x1b[0m",
               f0->safe_min_rpm, f0->max_rpm, unit);
    y++;

    int bar_w = cols - 56;
    if (bar_w < 8) bar_w = 8;
    if (bar_w > 40) bar_w = 40;

    for (int i = 0; i < snap->smc.fan_count && y < max_y; i++) {
        const FanInfo *fi = &snap->smc.fans[i];
        bool is_man = (fi->mode == 1) || st->manual_fan;
        double pct = (fi->max_rpm > 0.0) ? (100.0 * fi->rpm / fi->max_rpm) : 0.0;
        fb_goto(fb, y, 1);
        fb_appendf(fb, "Fan %d %s ", i, is_man ? "\x1b[1;35m[MAN ]\x1b[0m" : "\x1b[1;32m[AUTO]\x1b[0m");
        draw_bar_vt(fb, bar_w, pct, is_man ? "\x1b[1;35m" : "\x1b[1;32m");
        fb_appendf(fb, " %4.0f / Tgt %4.0f%s (%.0f..%.0f)",
                   fi->rpm, is_man && st->manual_fan ? st->manual_target_rpm : fi->target_rpm,
                   fi->is_percent ? "%" : " RPM", fi->safe_min_rpm, fi->max_rpm);
        y++;
    }
    if (y < max_y) {
        fb_goto(fb, y, 1);
        fb_appendf(fb, "[/]: -/+ step   {/}: -/+ big step   1-5: Presets (Min/25%%/50%%/75%%/Max)   a: Auto");
        y++;
    }
    return y;
}

static int render_thermal_panel(FrameBuf *fb, const SystemSnapshot *snap, int y, int max_y, int cols) {
    if (!snap->thermal.available || y >= max_y) return y;
    fb_goto(fb, y, 1);
    fb_appendf(fb, "\x1b[1;36mTHERMAL SENSORS (top %d, sorted descending — press 't' to close)\x1b[0m",
               snap->thermal.sensor_count);
    y++;

    int gcols = (cols >= 100) ? 3 : (cols >= 66 ? 2 : 1);
    int col_w = (cols - 2) / gcols;
    int bar_w = col_w - 28;
    if (bar_w < 6) bar_w = 6;
    int avail = max_y - y;
    if (avail > 8) avail = 8;
    if (avail <= 0) return y;

    int shown = snap->thermal.sensor_count;
    if (shown > avail * gcols) shown = avail * gcols;
    int rows = (shown + gcols - 1) / gcols;

    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < gcols; c++) {
            int idx = r + c * rows;
            if (idx >= shown) continue;
            const SensorReading *sr = &snap->thermal.sensors[idx];
            int cx = 1 + c * col_w;
            const char *tc = ansi_temp_color(sr->temp_c);
            fb_goto(fb, y, cx);
            fb_appendf(fb, "%-16.16s ", sr->name);
            draw_bar_vt(fb, bar_w, (sr->temp_c / 105.0) * 100.0, tc);
            fb_appendf(fb, " %s%5.1fC\x1b[0m", tc, sr->temp_c);
        }
        y++;
    }
    return y;
}

static void render_frame(const SystemSnapshot *snap, const ProcEntry *const *list, int count,
                         WinUiState *st, double delay_sec, int cols, int rows) {
    FrameBuf fb;
    fb_init(&fb);
    if (!fb.data) return;

    fb_appendf(&fb, "\x1b[2J\x1b[H");

    /* Header */
    char up[32];
    fmt_uptime(snap->uptime_sec, up, sizeof(up));
    fb_goto(&fb, 0, 0);
    fb_appendf(&fb, "\x1b[44;97;1m mtop %s | %s (%s) | %s | Up %s | Tasks %d (%d run) | %.2fs%s\x1b[K\x1b[0m",
               MTOP_VERSION, snap->chip_name, snap->hw_model, snap->os_version, up,
               snap->total_procs, snap->running_procs, delay_sec,
               st->paused ? " [PAUSED]" : "");

    int y = 2;
    if (cols >= 98) {
        int left_w  = (cols - 3) / 2;
        int right_x = left_w + 2;
        int right_w = cols - right_x - 1;
        int y_l = render_cpu_panel(&fb, snap, y, 1, left_w);
        int y_r = render_right_panel(&fb, snap, y, right_x, right_w);
        y = (y_l > y_r ? y_l : y_r) + 1;
    } else {
        y = render_cpu_panel(&fb, snap, y, 1, cols - 2);
        y++;
        y = render_right_panel(&fb, snap, y, 1, cols - 2);
        y++;
    }

    if (st->show_fan_panel) {
        y = render_fan_panel(&fb, snap, st, y, rows - 5, cols);
        y++;
    }
    if (st->show_thermal) {
        y = render_thermal_panel(&fb, snap, y, rows - 5, cols);
        y++;
    }

    /* Process table */
    int end_y = rows - 1;
    if (y < end_y) {
        const char *arrow = st->sort_desc ? "▼" : "▲";
        fb_goto(&fb, y, 0);
        fb_appendf(&fb, "\x1b[46;30;1m%7s%-1s %-10s %1s %4s %6s%-1s %5s%-1s %9s %9s%-1s %-s\x1b[K\x1b[0m",
                   "PID",  (st->sort_key == SORT_PID)  ? arrow : "",
                   "USER", "S", "THR",
                   "CPU%", (st->sort_key == SORT_CPU)  ? arrow : "",
                   "MEM%", (st->sort_key == SORT_MEM)  ? arrow : "",
                   "RSS",
                   "TIME+",(st->sort_key == SORT_TIME) ? arrow : "",
                   (st->sort_key == SORT_NAME) ? (st->sort_desc ? "COMMAND▼" : "COMMAND▲") : "COMMAND");

        int vis_rows = end_y - (y + 1);
        if (vis_rows > 0) {
            if (count == 0) {
                st->selected_idx = 0;
                st->scroll_offset = 0;
                fb_goto(&fb, y + 1, 1);
                fb_appendf(&fb, "(no matching processes)");
            } else {
                if (st->selected_idx >= count) st->selected_idx = count - 1;
                if (st->selected_idx < 0) st->selected_idx = 0;
                if (st->selected_idx < st->scroll_offset) st->scroll_offset = st->selected_idx;
                if (st->selected_idx >= st->scroll_offset + vis_rows) {
                    st->scroll_offset = st->selected_idx - vis_rows + 1;
                }
                if (st->scroll_offset < 0) st->scroll_offset = 0;

                int cmd_max = cols - 63;
                if (cmd_max < 4) cmd_max = 4;

                for (int r = 0; r < vis_rows; r++) {
                    int idx = st->scroll_offset + r;
                    if (idx >= count) break;
                    const ProcEntry *p = list[idx];
                    char rss[24], tm[24];
                    fmt_bytes_iec(p->rss_bytes, rss, sizeof(rss));
                    fmt_cputime(p->total_time_ns, tm, sizeof(tm));

                    bool sel = (idx == st->selected_idx);
                    fb_goto(&fb, y + 1 + r, 0);
                    if (sel) fb_appendf(&fb, "\x1b[46;30;1m");
                    else if (p->cpu_pct >= 50.0) fb_appendf(&fb, "\x1b[31m");
                    else if (p->cpu_pct >= 15.0) fb_appendf(&fb, "\x1b[33m");

                    fb_appendf(&fb, "%7d  %-10.10s %c %4d %6.1f  %5.1f  %9s %9s  %.*s",
                               p->pid, p->user, p->state, p->threads,
                               p->cpu_pct, p->mem_pct, rss, tm, cmd_max, p->cmd);
                    if (sel) fb_appendf(&fb, "\x1b[K\x1b[0m");
                    else fb_appendf(&fb, "\x1b[0m");
                }
            }
        }
    }

    /* Footer */
    double now_t = win_now_sec();
    fb_goto(&fb, rows - 1, 0);
    if (st->pending_kill_pid > 0) {
        fb_appendf(&fb, "\x1b[41;97;1m Terminate PID %d (%s)? [y/N]\x1b[K\x1b[0m",
                   st->pending_kill_pid, st->pending_kill_name);
    } else if (st->filtering) {
        fb_appendf(&fb, "\x1b[47;30;1m Filter: %s_  (Enter: apply, Esc: clear)\x1b[K\x1b[0m",
                   st->filter_text);
    } else if (st->status_msg[0] != '\0' && now_t < st->status_msg_until) {
        fb_appendf(&fb, "\x1b[44;97;1m %s\x1b[K\x1b[0m", st->status_msg);
    } else {
        fb_appendf(&fb, "\x1b[47;30m q:Quit  Space:Pause  /:Filter(%s)  c/m/p/i/n:Sort  t:Thermal  f:Fans  x:Kill  +/-:Rate  ?:Help\x1b[K\x1b[0m",
                   st->filter_text[0] ? st->filter_text : "off");
    }

    if (st->show_help && rows >= 18 && cols >= 66) {
        int sy = (rows - 16) / 2;
        int sx = (cols - 64) / 2;
        const char *lines[] = {
            "mtop Windows CLI — Keyboard Shortcuts",
            "",
            "Up/Down, j/k, PgUp/PgDn, g/G : Navigate process list",
            "/ (Esc to clear)             : Filter processes",
            "c / m / p / i / n  (r: Rev)  : Sort CPU% / MEM% / PID / TIME / NAME",
            "t / f                        : Toggle Thermal / Fan Control panel",
            "[ / ]  or  { / }             : Fan -/+ step",
            "1-5 (in Fan panel) / a       : Fan presets / Auto mode",
            "x                            : Terminate selected process",
            "Space / + / -                : Pause / Faster / Slower refresh",
            "h / ? / q / F10              : Close help / Quit",
            "",
            "Press any key to close..."
        };
        for (int i = 0; i < 13; i++) {
            fb_goto(&fb, sy + i, sx);
            fb_appendf(&fb, "\x1b[44;97m %-62s \x1b[0m", lines[i]);
        }
    }

    fwrite(fb.data, 1, fb.len, stdout);
    fflush(stdout);
    fb_free(&fb);
}

/* ---------------- Public UI API ---------------- */

int ui_run(SystemSnapshot *snap, double delay_sec) {
    if (!snap) return -1;

    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD orig_mode = 0;
    BOOL have_mode = GetConsoleMode(hOut, &orig_mode);
    if (have_mode) {
        SetConsoleMode(hOut, orig_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
    UINT orig_cp = GetConsoleOutputCP();
    SetConsoleOutputCP(CP_UTF8);

    printf("\x1b[?1049h\x1b[?25l");
    fflush(stdout);

    const ProcEntry **plist = (const ProcEntry **)calloc(MAX_PROCS, sizeof(const ProcEntry *));
    if (!plist) {
        printf("\x1b[?25h\x1b[?1049l");
        fflush(stdout);
        if (have_mode) SetConsoleMode(hOut, orig_mode);
        SetConsoleOutputCP(orig_cp);
        return -1;
    }

    WinUiState st;
    memset(&st, 0, sizeof(st));
    st.sort_key  = SORT_CPU;
    st.sort_desc = true;

    double last_sample = win_now_sec();
    sensors_sample(snap, 0.25);
    sysinfo_sample(snap, 0.25);

    while (!g_stop) {
        double now_t = win_now_sec();
        double dt    = now_t - last_sample;
        if (!st.paused && dt >= delay_sec) {
            sensors_sample(snap, dt);
            sysinfo_sample(snap, dt);
            last_sample = now_t;

            if (st.manual_fan && snap->thermal.available && snap->thermal.soc_max_c >= 95.0) {
                sensors_fan_set_auto(-1);
                st.manual_fan = false;
                ui_set_status(&st, "Thermal failsafe (>=95C): fans restored to AUTO!", 6.0);
            }
        }

        int cols = 120, rows = 36;
        CONSOLE_SCREEN_BUFFER_INFO csbi;
        if (GetConsoleScreenBufferInfo(hOut, &csbi)) {
            cols = csbi.srWindow.Right - csbi.srWindow.Left + 1;
            rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
        }
        if (cols < 40) cols = 40;
        if (rows < 15) rows = 15;

        int pcount = filter_and_sort_procs(snap, &st, plist, MAX_PROCS);
        render_frame(snap, plist, pcount, &st, delay_sec, cols, rows);

        /* Poll keyboard in ~100ms slice */
        DWORD deadline = GetTickCount() + 100;
        while (!g_stop && GetTickCount() < deadline) {
            if (!_kbhit()) {
                Sleep(15);
                continue;
            }
            int ch = _getch();
            int ext = 0;
            if (ch == 0 || ch == 0xE0) {
                ext = _getch();
            }

            if (st.show_help) {
                st.show_help = false;
                break;
            }

            if (st.pending_kill_pid > 0) {
                if (ch == 'y' || ch == 'Y') {
                    HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)st.pending_kill_pid);
                    if (hp && TerminateProcess(hp, 1)) {
                        ui_set_status(&st, "Process terminated.", 3.0);
                    } else {
                        ui_set_status(&st, "Failed to terminate process (access denied or exited).", 3.5);
                    }
                    if (hp) CloseHandle(hp);
                }
                st.pending_kill_pid = 0;
                break;
            }

            if (st.filtering) {
                size_t flen = strlen(st.filter_text);
                if (ch == 27) {
                    st.filter_text[0] = '\0';
                    st.filtering = false;
                } else if (ch == '\r' || ch == '\n') {
                    st.filtering = false;
                    st.selected_idx = 0;
                    st.scroll_offset = 0;
                } else if (ch == 8 || ch == 127) {
                    if (flen > 0) st.filter_text[flen - 1] = '\0';
                } else if (ext == 0 && isprint(ch) && flen + 1 < sizeof(st.filter_text)) {
                    st.filter_text[flen]     = (char)ch;
                    st.filter_text[flen + 1] = '\0';
                }
                break;
            }

            if (ext != 0) {
                if (ext == 72) { /* Up */
                    if (st.selected_idx > 0) st.selected_idx--;
                } else if (ext == 80) { /* Down */
                    if (st.selected_idx + 1 < pcount) st.selected_idx++;
                } else if (ext == 73) { /* PgUp */
                    st.selected_idx -= 10;
                    if (st.selected_idx < 0) st.selected_idx = 0;
                } else if (ext == 81) { /* PgDn */
                    st.selected_idx += 10;
                    if (st.selected_idx >= pcount) st.selected_idx = pcount > 0 ? pcount - 1 : 0;
                } else if (ext == 71) { /* Home */
                    st.selected_idx = 0;
                } else if (ext == 79) { /* End */
                    st.selected_idx = pcount > 0 ? pcount - 1 : 0;
                } else if (ext == 0x44) { /* F10 */
                    g_stop = 1;
                }
                break;
            }

            switch (ch) {
                case 'q':
                case 'Q':
                    g_stop = 1;
                    break;
                case ' ':
                    st.paused = !st.paused;
                    if (!st.paused) last_sample = win_now_sec() - delay_sec;
                    break;
                case '/':
                    st.filtering = true;
                    break;
                case 27:
                    st.filter_text[0] = '\0';
                    break;
                case 'c': st.sort_key = SORT_CPU;  st.sort_desc = true;  break;
                case 'm': st.sort_key = SORT_MEM;  st.sort_desc = true;  break;
                case 'p': st.sort_key = SORT_PID;  st.sort_desc = false; break;
                case 'i': st.sort_key = SORT_TIME; st.sort_desc = true;  break;
                case 'n': st.sort_key = SORT_NAME; st.sort_desc = false; break;
                case 'r': st.sort_desc = !st.sort_desc; break;
                case 't': st.show_thermal = !st.show_thermal; break;
                case 'f': st.show_fan_panel = !st.show_fan_panel; break;
                case '[': ui_step_fan(snap, &st, -0.10); break;
                case ']': ui_step_fan(snap, &st,  0.10); break;
                case '{': ui_step_fan(snap, &st, -0.20); break;
                case '}': ui_step_fan(snap, &st,  0.20); break;
                case 'a': ui_restore_fan_auto(&st); break;
                case '1': if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 0.0);  break;
                case '2': if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 0.25); break;
                case '3': if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 0.50); break;
                case '4': if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 0.75); break;
                case '5': if (st.show_fan_panel) ui_set_fan_preset(snap, &st, 1.0);  break;
                case 'h':
                case '?': st.show_help = !st.show_help; break;
                case '+':
                case '=':
                    for (int i = NUM_DELAY_STEPS - 1; i >= 0; i--) {
                        if (DELAY_STEPS[i] < delay_sec - 0.01) { delay_sec = DELAY_STEPS[i]; break; }
                    }
                    break;
                case '-':
                case '_':
                    for (int i = 0; i < NUM_DELAY_STEPS; i++) {
                        if (DELAY_STEPS[i] > delay_sec + 0.01) { delay_sec = DELAY_STEPS[i]; break; }
                    }
                    break;
                case 'k': if (st.selected_idx > 0) st.selected_idx--; break;
                case 'j': if (st.selected_idx + 1 < pcount) st.selected_idx++; break;
                case 'g': st.selected_idx = 0; break;
                case 'G': st.selected_idx = pcount > 0 ? pcount - 1 : 0; break;
                case 'x':
                case 'X':
                    if (pcount > 0 && st.selected_idx < pcount) {
                        const ProcEntry *selp = plist[st.selected_idx];
                        st.pending_kill_pid = selp->pid;
                        st.pending_kill_sig = 1;
                        snprintf(st.pending_kill_name, sizeof(st.pending_kill_name), "%s", selp->name);
                    }
                    break;
                default:
                    break;
            }
            break;
        }
    }

    if (st.manual_fan) {
        sensors_fan_set_auto(-1);
    }

    printf("\x1b[?25h\x1b[?1049l");
    fflush(stdout);
    if (have_mode) SetConsoleMode(hOut, orig_mode);
    SetConsoleOutputCP(orig_cp);
    free(plist);
    return 0;
}

void ui_print_once(const SystemSnapshot *snap) {
    char up[32];
    fmt_uptime(snap->uptime_sec, up, sizeof(up));
    printf("mtop %s | %s (%s) | %s | Up %s | Tasks %d (%d run)\n",
           MTOP_VERSION, snap->chip_name, snap->hw_model, snap->os_version,
           up, snap->total_procs, snap->running_procs);

    printf("\nCPU Overall: %.1f%% (user %.1f%%, sys %.1f%%, idle %.1f%%)\n",
           snap->cpu.total_pct, snap->cpu.user_pct, snap->cpu.sys_pct, snap->cpu.idle_pct);

    for (int i = 0; i < snap->cluster_count; i++) {
        const ClusterMetric *cl = &snap->clusters[i];
        printf("  Cluster %-11s (%2d cores): %5.1f%%  %4.0f MHz (max %.0f MHz)\n",
               cl->name, cl->core_count, cl->active_pct, cl->freq_mhz, cl->max_mhz);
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
        printf("SoC avg %.1f C (min %.1f C, max %.1f C) | Board %.1f C | SSD %.1f C (%d sensors)\n",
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
            const char *unit = fi->is_percent ? "%" : " RPM";
            printf("  Fan %d: %.0f%s (target %.0f%s, %s, safe min %.0f - max %.0f%s)\n",
                   i, fi->rpm, unit, fi->target_rpm, unit,
                   (fi->mode == 1) ? "MANUAL" : "AUTO",
                   fi->safe_min_rpm, fi->max_rpm, unit);
        }
    } else {
        printf(" | Fan N/A\n");
    }

    char m_used[24], m_tot[24], m_app[24], m_wired[24], m_cache[24];
    char sw_used[24], sw_tot[24];
    fmt_bytes_iec(snap->mem.used_bytes, m_used, sizeof(m_used));
    fmt_bytes_iec(snap->mem.total_bytes, m_tot, sizeof(m_tot));
    fmt_bytes_iec(snap->mem.app_bytes, m_app, sizeof(m_app));
    fmt_bytes_iec(snap->mem.wired_bytes, m_wired, sizeof(m_wired));
    fmt_bytes_iec(snap->mem.cached_bytes, m_cache, sizeof(m_cache));
    fmt_bytes_iec(snap->mem.swap_used_bytes, sw_used, sizeof(sw_used));
    fmt_bytes_iec(snap->mem.swap_total_bytes, sw_tot, sizeof(sw_tot));
    printf("Memory: %s / %s (App %s, Kernel %s, Cached %s) | Pagefile: %s / %s\n",
           m_used, m_tot, m_app, m_wired, m_cache, sw_used, sw_tot);

    char n_rx[24], n_tx[24], d_rd[24], d_wr[24];
    fmt_rate(snap->io.net_rx_bps, n_rx, sizeof(n_rx));
    fmt_rate(snap->io.net_tx_bps, n_tx, sizeof(n_tx));
    fmt_rate(snap->io.disk_read_bps, d_rd, sizeof(d_rd));
    fmt_rate(snap->io.disk_write_bps, d_wr, sizeof(d_wr));
    printf("I/O: Net RX %s TX %s | Disk R %s W %s\n", n_rx, n_tx, d_rd, d_wr);

    const ProcEntry **plist = (const ProcEntry **)calloc(MAX_PROCS, sizeof(const ProcEntry *));
    if (plist) {
        WinUiState st = { .sort_key = SORT_CPU, .sort_desc = true };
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
