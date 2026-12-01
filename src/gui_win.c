#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include "mtop.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---------------- Constants & Control IDs ---------------- */

#define TIMER_SAMPLE_ID 1
#define TIMER_SIGNAL_ID 2
#define WM_TRAY_ICON    (WM_APP + 1)

enum {
    IDC_RATE_05 = 101,
    IDC_RATE_10,
    IDC_RATE_20,
    IDC_PAUSE_BTN,
    IDC_FAN_SLIDER,
    IDC_FAN_MIN,
    IDC_FAN_MID,
    IDC_FAN_MAX,
    IDC_FAN_AUTO,
    IDC_TAB_PROCS,
    IDC_TAB_THERM,
    IDC_SEARCH_EDIT,
    IDC_TERM_BTN,
    IDC_LISTVIEW,

    IDM_TRAY_TOGGLE = 2001,
    IDM_TRAY_PAUSE,
    IDM_TRAY_FAN_AUTO,
    IDM_TRAY_FAN_MIN,
    IDM_TRAY_FAN_50,
    IDM_TRAY_FAN_MAX,
    IDM_TRAY_RATE_05,
    IDM_TRAY_RATE_10,
    IDM_TRAY_RATE_20,
    IDM_TRAY_QUIT
};

typedef enum {
    WSORT_PID = 0,
    WSORT_USER,
    WSORT_STATE,
    WSORT_THR,
    WSORT_CPU,
    WSORT_MEM,
    WSORT_RSS,
    WSORT_TIME,
    WSORT_CMD
} WinSortKey;

typedef struct {
    SystemSnapshot *snap;
    double          delay_sec;
    ULONGLONG       last_sample_ms;
    bool            tray_mode;
    bool            paused;
    bool            manual_fan;
    double          manual_target;
    int             bottom_tab; /* 0 = Processes, 1 = Thermal Sensors */
    char            filter[64];
    WinSortKey      sort_key;
    bool            sort_desc;

    const ProcEntry *filtered_procs[MAX_PROCS];
    int              filtered_proc_count;
    SensorReading    filtered_sensors[MAX_SENSORS];
    int              filtered_sensor_count;

    HWND            hwnd;
    HWND            btn_rate05, btn_rate10, btn_rate20, btn_pause;
    HWND            slider_fan, btn_fmin, btn_fmid, btn_fmax, btn_fauto;
    HWND            btn_tab_procs, btn_tab_therm, edit_search, btn_term;
    HWND            listview;
    HFONT           font_ui, font_bold, font_mono;
    HBRUSH          br_bg, br_card, br_edit;
    NOTIFYICONDATAW nid;
    bool            tray_added;

    char            fan_msg[128];
    ULONGLONG       fan_msg_until;
} WinGuiState;

static WinGuiState *g_wg = NULL;

/* ---------------- Colors ---------------- */

#define COL_BG      RGB(13, 16, 23)
#define COL_CARD    RGB(22, 25, 33)
#define COL_BORDER  RGB(44, 50, 66)
#define COL_TEXT    RGB(235, 240, 248)
#define COL_MUTED   RGB(145, 155, 175)
#define COL_CYAN    RGB(82, 199, 245)
#define COL_GREEN   RGB(61, 214, 138)
#define COL_AMBER   RGB(250, 189, 61)
#define COL_RED     RGB(245, 92, 102)
#define COL_MAGENTA RGB(199, 117, 245)
#define COL_BLUE    RGB(87, 148, 250)
#define COL_TRACK   RGB(38, 43, 56)

static COLORREF col_for_pct(double pct) {
    if (pct >= 80.0) return COL_RED;
    if (pct >= 55.0) return COL_AMBER;
    return COL_GREEN;
}

static COLORREF col_for_temp(double c) {
    if (c >= 80.0) return COL_RED;
    if (c >= 60.0) return COL_AMBER;
    return COL_GREEN;
}

/* ---------------- Formatting & Filtering ---------------- */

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
    uint64_t d = sec / 86400, h = (sec % 86400) / 3600, m = (sec % 3600) / 60, s = sec % 60;
    if (d > 0)       snprintf(buf, sz, "%llud %02lluh %02llum", (unsigned long long)d, (unsigned long long)h, (unsigned long long)m);
    else if (h > 0)  snprintf(buf, sz, "%lluh %02llum %02llus", (unsigned long long)h, (unsigned long long)m, (unsigned long long)s);
    else             snprintf(buf, sz, "%llum %02llus", (unsigned long long)m, (unsigned long long)s);
}

static void fmt_cputime(uint64_t ns, char *buf, size_t sz) {
    double t = (double)ns / 1e9;
    uint64_t mins = (uint64_t)(t / 60.0);
    double rem = t - (double)(mins * 60);
    if (mins >= 60) {
        snprintf(buf, sz, "%llu:%02llu:%02.0f", (unsigned long long)(mins / 60), (unsigned long long)(mins % 60), rem);
    } else {
        snprintf(buf, sz, "%llu:%05.2f", (unsigned long long)mins, rem);
    }
}

static bool str_ci_has(const char *hay, const char *needle) {
    if (!needle || !*needle) return true;
    if (!hay) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

static void to_wide(const char *src, wchar_t *dst, int cap) {
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = L'\0'; return; }
    MultiByteToWideChar(CP_UTF8, 0, src, -1, dst, cap);
}

static WinSortKey g_wsort_key  = WSORT_CPU;
static bool       g_wsort_desc = true;

static int cmp_wproc(const void *a, const void *b) {
    const ProcEntry *pa = *(const ProcEntry *const *)a;
    const ProcEntry *pb = *(const ProcEntry *const *)b;
    int r = 0;
    switch (g_wsort_key) {
        case WSORT_PID:   r = (pa->pid < pb->pid) ? -1 : (pa->pid > pb->pid ? 1 : 0); break;
        case WSORT_USER:  r = strcasecmp(pa->user, pb->user); break;
        case WSORT_STATE: r = (pa->state < pb->state) ? -1 : (pa->state > pb->state ? 1 : 0); break;
        case WSORT_THR:   r = (pa->threads < pb->threads) ? -1 : (pa->threads > pb->threads ? 1 : 0); break;
        case WSORT_CPU:   r = (pa->cpu_pct < pb->cpu_pct) ? -1 : (pa->cpu_pct > pb->cpu_pct ? 1 : 0); break;
        case WSORT_MEM:   r = (pa->mem_pct < pb->mem_pct) ? -1 : (pa->mem_pct > pb->mem_pct ? 1 : 0); break;
        case WSORT_RSS:   r = (pa->rss_bytes < pb->rss_bytes) ? -1 : (pa->rss_bytes > pb->rss_bytes ? 1 : 0); break;
        case WSORT_TIME:  r = (pa->total_time_ns < pb->total_time_ns) ? -1 : (pa->total_time_ns > pb->total_time_ns ? 1 : 0); break;
        case WSORT_CMD:   r = strcasecmp(pa->name, pb->name); break;
    }
    if (r == 0) r = (pa->pid < pb->pid) ? -1 : (pa->pid > pb->pid ? 1 : 0);
    return g_wsort_desc ? -r : r;
}

static void rebuild_filtered(WinGuiState *wg) {
    const SystemSnapshot *s = wg->snap;
    wg->filtered_proc_count = 0;
    for (int i = 0; i < s->proc_count && wg->filtered_proc_count < MAX_PROCS; i++) {
        const ProcEntry *p = &s->procs[i];
        if (wg->filter[0] != '\0') {
            char pidbuf[16];
            snprintf(pidbuf, sizeof(pidbuf), "%d", p->pid);
            if (!str_ci_has(p->name, wg->filter) &&
                !str_ci_has(p->cmd, wg->filter) &&
                !str_ci_has(p->user, wg->filter) &&
                !str_ci_has(pidbuf, wg->filter)) {
                continue;
            }
        }
        wg->filtered_procs[wg->filtered_proc_count++] = p;
    }
    if (wg->filtered_proc_count > 1) {
        g_wsort_key  = wg->sort_key;
        g_wsort_desc = wg->sort_desc;
        qsort(wg->filtered_procs, (size_t)wg->filtered_proc_count, sizeof(const ProcEntry *), cmp_wproc);
    }

    wg->filtered_sensor_count = 0;
    for (int i = 0; i < s->thermal.sensor_count && wg->filtered_sensor_count < MAX_SENSORS; i++) {
        const SensorReading *sr = &s->thermal.sensors[i];
        if (wg->filter[0] != '\0' && !str_ci_has(sr->name, wg->filter)) continue;
        wg->filtered_sensors[wg->filtered_sensor_count++] = *sr;
    }
}

/* ---------------- ListView Management ---------------- */

static void setup_listview_columns(WinGuiState *wg) {
    while (ListView_DeleteColumn(wg->listview, 0)) {}

    LVCOLUMNW col;
    memset(&col, 0, sizeof(col));
    col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_FMT;

    if (wg->bottom_tab == 0) {
        struct { const wchar_t *t; int w; int fmt; } cols[] = {
            { L"PID",     68,  LVCFMT_RIGHT },
            { L"USER",    92,  LVCFMT_LEFT  },
            { L"S",       32,  LVCFMT_CENTER },
            { L"THR",     48,  LVCFMT_RIGHT },
            { L"CPU%",    64,  LVCFMT_RIGHT },
            { L"MEM%",    60,  LVCFMT_RIGHT },
            { L"RSS",     86,  LVCFMT_RIGHT },
            { L"TIME+",   82,  LVCFMT_RIGHT },
            { L"COMMAND", 520, LVCFMT_LEFT  }
        };
        for (int i = 0; i < 9; i++) {
            col.pszText = (LPWSTR)cols[i].t;
            col.cx      = cols[i].w;
            col.fmt     = cols[i].fmt;
            ListView_InsertColumn(wg->listview, i, &col);
        }
    } else {
        struct { const wchar_t *t; int w; int fmt; } cols[] = {
            { L"SENSOR",  420, LVCFMT_LEFT  },
            { L"TEMP",    120, LVCFMT_RIGHT },
            { L"STATUS",  180, LVCFMT_LEFT  }
        };
        for (int i = 0; i < 3; i++) {
            col.pszText = (LPWSTR)cols[i].t;
            col.cx      = cols[i].w;
            col.fmt     = cols[i].fmt;
            ListView_InsertColumn(wg->listview, i, &col);
        }
    }
}

static void refresh_listview(WinGuiState *wg) {
    if (!wg->listview || !IsWindowVisible(wg->hwnd)) return;

    int32_t sel_pid = -1;
    int cur_sel = ListView_GetNextItem(wg->listview, -1, LVNI_SELECTED);
    if (wg->bottom_tab == 0 && cur_sel >= 0 && cur_sel < wg->filtered_proc_count) {
        sel_pid = wg->filtered_procs[cur_sel]->pid;
    }

    rebuild_filtered(wg);
    SendMessageW(wg->listview, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(wg->listview);

    wchar_t wbuf[256];
    char cbuf[256];

    if (wg->bottom_tab == 0) {
        int lim = wg->filtered_proc_count;
        if (lim > 500) lim = 500;
        int new_sel = -1;
        for (int i = 0; i < lim; i++) {
            const ProcEntry *p = wg->filtered_procs[i];
            if (sel_pid > 0 && p->pid == sel_pid) new_sel = i;

            snprintf(cbuf, sizeof(cbuf), "%d", p->pid);
            to_wide(cbuf, wbuf, 256);

            LVITEMW item;
            memset(&item, 0, sizeof(item));
            item.mask = LVIF_TEXT | LVIF_PARAM;
            item.iItem = i;
            item.lParam = (LPARAM)p->pid;
            item.pszText = wbuf;
            ListView_InsertItem(wg->listview, &item);

            to_wide(p->user, wbuf, 256);
            ListView_SetItemText(wg->listview, i, 1, wbuf);
            snprintf(cbuf, sizeof(cbuf), "%c", p->state);
            to_wide(cbuf, wbuf, 256);
            ListView_SetItemText(wg->listview, i, 2, wbuf);
            snprintf(cbuf, sizeof(cbuf), "%d", p->threads);
            to_wide(cbuf, wbuf, 256);
            ListView_SetItemText(wg->listview, i, 3, wbuf);
            snprintf(cbuf, sizeof(cbuf), "%.1f", p->cpu_pct);
            to_wide(cbuf, wbuf, 256);
            ListView_SetItemText(wg->listview, i, 4, wbuf);
            snprintf(cbuf, sizeof(cbuf), "%.1f", p->mem_pct);
            to_wide(cbuf, wbuf, 256);
            ListView_SetItemText(wg->listview, i, 5, wbuf);
            fmt_bytes_iec(p->rss_bytes, cbuf, sizeof(cbuf));
            to_wide(cbuf, wbuf, 256);
            ListView_SetItemText(wg->listview, i, 6, wbuf);
            fmt_cputime(p->total_time_ns, cbuf, sizeof(cbuf));
            to_wide(cbuf, wbuf, 256);
            ListView_SetItemText(wg->listview, i, 7, wbuf);
            to_wide(p->cmd, wbuf, 256);
            ListView_SetItemText(wg->listview, i, 8, wbuf);
        }
        if (new_sel >= 0) {
            ListView_SetItemState(wg->listview, new_sel, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        }
    } else {
        for (int i = 0; i < wg->filtered_sensor_count; i++) {
            const SensorReading *sr = &wg->filtered_sensors[i];
            to_wide(sr->name, wbuf, 256);
            LVITEMW item;
            memset(&item, 0, sizeof(item));
            item.mask = LVIF_TEXT;
            item.iItem = i;
            item.pszText = wbuf;
            ListView_InsertItem(wg->listview, &item);

            snprintf(cbuf, sizeof(cbuf), "%.1f C", sr->temp_c);
            to_wide(cbuf, wbuf, 256);
            ListView_SetItemText(wg->listview, i, 1, wbuf);

            const wchar_t *status = (sr->temp_c >= 80.0) ? L"Hot" : (sr->temp_c >= 60.0) ? L"Warm" : L"Normal";
            ListView_SetItemText(wg->listview, i, 2, (LPWSTR)status);
        }
    }

    SendMessageW(wg->listview, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(wg->listview, NULL, FALSE);
}

/* ---------------- GDI Drawing Helpers ---------------- */

static void draw_card(HDC hdc, RECT rc) {
    HPEN pen   = CreatePen(PS_SOLID, 1, COL_BORDER);
    HBRUSH br  = CreateSolidBrush(COL_CARD);
    HGDIOBJ op = SelectObject(hdc, pen);
    HGDIOBJ ob = SelectObject(hdc, br);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 16, 16);
    SelectObject(hdc, op);
    SelectObject(hdc, ob);
    DeleteObject(pen);
    DeleteObject(br);
}

static void draw_text_w(HDC hdc, HFONT font, COLORREF col, int x, int y, int w, int h, UINT fmt, const char *utf8) {
    wchar_t wb[512];
    to_wide(utf8, wb, 512);
    HGDIOBJ of = SelectObject(hdc, font);
    SetTextColor(hdc, col);
    SetBkMode(hdc, TRANSPARENT);
    RECT r = { x, y, x + w, y + h };
    DrawTextW(hdc, wb, -1, &r, fmt | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
    SelectObject(hdc, of);
}

static void draw_bar_gdi(HDC hdc, int x, int y, int w, int h, double ratio, COLORREF col) {
    if (w < 4 || h < 3) return;
    if (ratio < 0.0) ratio = 0.0;
    if (ratio > 1.0) ratio = 1.0;

    HBRUSH b_bg = CreateSolidBrush(COL_TRACK);
    HPEN   p_no = (HPEN)GetStockObject(NULL_PEN);
    HGDIOBJ op  = SelectObject(hdc, p_no);
    HGDIOBJ ob  = SelectObject(hdc, b_bg);
    RoundRect(hdc, x, y, x + w, y + h, h, h);
    SelectObject(hdc, ob);
    DeleteObject(b_bg);

    int fw = (int)llround(ratio * (double)w);
    if (fw > 2) {
        HBRUSH b_fg = CreateSolidBrush(col);
        ob = SelectObject(hdc, b_fg);
        RoundRect(hdc, x, y, x + fw, y + h, h, h);
        SelectObject(hdc, ob);
        DeleteObject(b_fg);
    }
    SelectObject(hdc, op);
}

static void draw_sparkline_gdi(HDC hdc, int x, int y, int w, int h, const RingBuf *rb, double max_val, COLORREF col) {
    if (w < 10 || h < 8) return;
    HBRUSH bg = CreateSolidBrush(RGB(18, 21, 29));
    HPEN   pn = CreatePen(PS_SOLID, 1, RGB(34, 39, 52));
    HGDIOBJ op = SelectObject(hdc, pn);
    HGDIOBJ ob = SelectObject(hdc, bg);
    RoundRect(hdc, x, y, x + w, y + h, 8, 8);
    SelectObject(hdc, op);
    SelectObject(hdc, ob);
    DeleteObject(bg);
    DeleteObject(pn);

    if (!rb || rb->count < 2) return;
    int n = rb->count < HIST_LEN ? rb->count : HIST_LEN;
    int start = (rb->head - n + HIST_LEN) % HIST_LEN;
    int offset = HIST_LEN - n;

    POINT pts[HIST_LEN];
    for (int i = 0; i < n; i++) {
        double v = rb->vals[(start + i) % HIST_LEN];
        double r = (max_val > 0.0) ? (v / max_val) : 0.0;
        if (r < 0.0) r = 0.0;
        if (r > 1.0) r = 1.0;
        pts[i].x = x + 3 + (int)((double)(w - 6) * ((double)(offset + i) / (double)(HIST_LEN - 1)));
        pts[i].y = y + h - 3 - (int)((double)(h - 6) * r);
    }

    HPEN sp = CreatePen(PS_SOLID, 2, col);
    op = SelectObject(hdc, sp);
    Polyline(hdc, pts, n);
    SelectObject(hdc, op);
    DeleteObject(sp);
}

/* ---------------- Layout & Painting ---------------- */

static void layout_controls(WinGuiState *wg) {
    if (!wg->hwnd) return;
    RECT cr;
    GetClientRect(wg->hwnd, &cr);
    int W = cr.right - cr.left;
    int H = cr.bottom - cr.top;
    if (W < 400 || H < 300) return;

    int pad = 14, gap = 10;
    MoveWindow(wg->btn_pause,  W - pad - 76, 10, 76, 24, TRUE);
    MoveWindow(wg->btn_rate20, W - pad - 76 - 48, 10, 44, 24, TRUE);
    MoveWindow(wg->btn_rate10, W - pad - 76 - 94, 10, 44, 24, TRUE);
    MoveWindow(wg->btn_rate05, W - pad - 76 - 140, 10, 44, 24, TRUE);

    int top_y = 44, top_h = 264;
    int avail = W - 2 * pad - 2 * gap;
    int cpu_w = (int)(avail * 0.43);
    int gpu_w = (int)(avail * 0.27);
    int thm_w = avail - cpu_w - gpu_w;

    /* Fan controls inside Thermal & Fan card */
    int tx = pad + cpu_w + gap + gpu_w + gap + 12;
    int tw = thm_w - 24;
    int fy = top_y + 178;
    MoveWindow(wg->slider_fan, tx, fy, tw, 24, TRUE);
    int bw = (tw - 18) / 4;
    MoveWindow(wg->btn_fmin,  tx,              fy + 28, bw, 22, TRUE);
    MoveWindow(wg->btn_fmid,  tx + (bw + 6),   fy + 28, bw, 22, TRUE);
    MoveWindow(wg->btn_fmax,  tx + 2*(bw + 6), fy + 28, bw, 22, TRUE);
    MoveWindow(wg->btn_fauto, tx + 3*(bw + 6), fy + 28, bw, 22, TRUE);

    int mid_y = top_y + top_h + gap;
    int mid_h = 68;
    int bot_y = mid_y + mid_h + gap;
    int bot_h = H - bot_y - pad;
    if (bot_h < 120) bot_h = 120;

    int bx = pad + 12;
    int bw_all = W - 2 * pad - 24;
    MoveWindow(wg->btn_tab_procs, bx,       bot_y + 10, 96, 24, TRUE);
    MoveWindow(wg->btn_tab_therm, bx + 100, bot_y + 10, 122, 24, TRUE);
    MoveWindow(wg->btn_term,      bx + bw_all - 88, bot_y + 10, 88, 24, TRUE);

    int sx = bx + 232;
    int sw = (bx + bw_all - 98) - sx;
    if (sw < 80) sw = 80;
    MoveWindow(wg->edit_search, sx, bot_y + 11, sw, 22, TRUE);

    MoveWindow(wg->listview, bx, bot_y + 42, bw_all, bot_h - 52, TRUE);
}

static void paint_dashboard(WinGuiState *wg, HDC hdc_out) {
    RECT cr;
    GetClientRect(wg->hwnd, &cr);
    int W = cr.right - cr.left;
    int H = cr.bottom - cr.top;
    if (W <= 0 || H <= 0) return;

    HDC memdc = CreateCompatibleDC(hdc_out);
    HBITMAP bmp = CreateCompatibleBitmap(hdc_out, W, H);
    HGDIOBJ obmp = SelectObject(memdc, bmp);

    FillRect(memdc, &cr, wg->br_bg);

    const SystemSnapshot *s = wg->snap;
    int pad = 14, gap = 10;

    /* Header */
    draw_text_w(memdc, wg->font_bold, COL_CYAN, pad, 12, 72, 20, DT_LEFT, "mtop " MTOP_VERSION);

    char up[32], hdr[512];
    fmt_uptime(s->uptime_sec, up, sizeof(up));
    snprintf(hdr, sizeof(hdr), "%.120s (%.60s)  |  %.60s  |  Up %s  |  Tasks %d (%d run)%s",
             s->chip_name, s->hw_model, s->os_version, up, s->total_procs, s->running_procs,
             wg->paused ? "  [PAUSED]" : "");
    draw_text_w(memdc, wg->font_mono, COL_MUTED, pad + 82, 13, W - pad - 310, 18, DT_LEFT, hdr);

    /* Top Bento Row */
    int top_y = 44, top_h = 264;
    int avail = W - 2 * pad - 2 * gap;
    int cpu_w = (int)(avail * 0.43);
    int gpu_w = (int)(avail * 0.27);
    int thm_w = avail - cpu_w - gpu_w;

    RECT r_cpu = { pad, top_y, pad + cpu_w, top_y + top_h };
    RECT r_gpu = { r_cpu.right + gap, top_y, r_cpu.right + gap + gpu_w, top_y + top_h };
    RECT r_thm = { r_gpu.right + gap, top_y, W - pad, top_y + top_h };
    draw_card(memdc, r_cpu);
    draw_card(memdc, r_gpu);
    draw_card(memdc, r_thm);

    /* CPU Card Content */
    int cp = 12, cx = r_cpu.left + cp, cw = cpu_w - 2 * cp, cy = r_cpu.top + 10;
    char buf[256];
    draw_text_w(memdc, wg->font_bold, COL_CYAN, cx, cy, 150, 16, DT_LEFT, "CPU & FREQUENCIES");
    snprintf(buf, sizeof(buf), "%.1f%% (u:%.1f s:%.1f)", s->cpu.total_pct, s->cpu.user_pct, s->cpu.sys_pct);
    draw_text_w(memdc, wg->font_bold, COL_TEXT, cx + cw - 190, cy - 1, 190, 18, DT_RIGHT, buf);
    cy += 20;
    draw_bar_gdi(memdc, cx, cy, cw, 8, s->cpu.total_pct / 100.0, col_for_pct(s->cpu.total_pct));
    cy += 14;
    draw_sparkline_gdi(memdc, cx, cy, cw, 40, &s->hist_cpu, 100.0, COL_GREEN);
    cy += 46;

    for (int i = 0; i < s->cluster_count; i++) {
        const ClusterMetric *cl = &s->clusters[i];
        snprintf(buf, sizeof(buf), "%s (%d)", cl->name, cl->core_count);
        draw_text_w(memdc, wg->font_bold, COL_CYAN, cx, cy, 80, 16, DT_LEFT, buf);
        int bar_w = cw - 84 - 114;
        if (bar_w < 20) bar_w = 20;
        draw_bar_gdi(memdc, cx + 82, cy + 4, bar_w, 8, cl->active_pct / 100.0, COL_CYAN);
        if (cl->freq_mhz > 0.5) snprintf(buf, sizeof(buf), "%5.1f%% %4.0f MHz", cl->active_pct, cl->freq_mhz);
        else snprintf(buf, sizeof(buf), "%5.1f%% idle", cl->active_pct);
        draw_text_w(memdc, wg->font_mono, COL_TEXT, cx + cw - 110, cy, 110, 16, DT_RIGHT, buf);
        cy += 20;
    }

    int show_cores = s->core_count;
    if (show_cores > 16) show_cores = 16;
    if (show_cores > 0) {
        int rows = (show_cores + 1) / 2;
        int cell_w = (cw - 12) / 2;
        for (int i = 0; i < show_cores; i++) {
            int col = i / rows, row = i % rows;
            int x0 = cx + col * (cell_w + 12);
            int y0 = cy + 4 + row * 16;
            if (y0 + 14 > r_cpu.bottom - 6) continue;
            const CoreMetric *cm = &s->cores[i];
            draw_text_w(memdc, wg->font_mono, COL_CYAN, x0, y0, 26, 14, DT_LEFT, cm->label);
            int mb = cell_w - 28 - 80;
            if (mb < 10) mb = 10;
            draw_bar_gdi(memdc, x0 + 28, y0 + 4, mb, 6, cm->active_pct / 100.0, col_for_pct(cm->active_pct));
            if (cm->freq_mhz > 0.5) snprintf(buf, sizeof(buf), "%3.0f%% %4.0fM", cm->active_pct, cm->freq_mhz);
            else snprintf(buf, sizeof(buf), "%3.0f%% idle", cm->active_pct);
            draw_text_w(memdc, wg->font_mono, COL_TEXT, x0 + cell_w - 78, y0, 78, 14, DT_RIGHT, buf);
        }
    }

    /* GPU & Power Card */
    int gx = r_gpu.left + cp, gw = gpu_w - 2 * cp, gy = r_gpu.top + 10;
    draw_text_w(memdc, wg->font_bold, COL_MAGENTA, gx, gy, 50, 16, DT_LEFT, "GPU");
    if (s->gpu.available) {
        snprintf(buf, sizeof(buf), "%.1f%% | %.0f MHz | %.1fW", s->gpu.active_pct, s->gpu.freq_mhz, s->gpu.power_w);
    } else {
        snprintf(buf, sizeof(buf), "N/A");
    }
    draw_text_w(memdc, wg->font_mono, COL_TEXT, gx + 52, gy, gw - 52, 16, DT_RIGHT, buf);
    gy += 20;
    draw_bar_gdi(memdc, gx, gy, gw, 8, s->gpu.available ? (s->gpu.active_pct / 100.0) : 0.0, COL_MAGENTA);
    gy += 14;
    draw_sparkline_gdi(memdc, gx, gy, gw, 74, &s->hist_gpu, 100.0, COL_MAGENTA);
    gy += 84;

    draw_text_w(memdc, wg->font_bold, COL_AMBER, gx, gy, 110, 16, DT_LEFT, "SYSTEM POWER");
    if (s->smc.has_power) snprintf(buf, sizeof(buf), "%.2f W", s->smc.sys_power_w);
    else snprintf(buf, sizeof(buf), "N/A");
    draw_text_w(memdc, wg->font_bold, COL_AMBER, gx + 112, gy - 1, gw - 112, 18, DT_RIGHT, buf);
    gy += 22;
    draw_sparkline_gdi(memdc, gx, gy, gw, 74, &s->hist_power, 200.0, COL_AMBER);

    /* Thermal & Fan Card */
    int tx = r_thm.left + cp, tw = thm_w - 2 * cp, ty = r_thm.top + 10;
    draw_text_w(memdc, wg->font_bold, COL_CYAN, tx, ty, tw - 95, 16, DT_LEFT, "THERMAL & FAN");
    if (s->thermal.available) {
        snprintf(buf, sizeof(buf), "%.1f C", s->thermal.soc_max_c);
        draw_text_w(memdc, wg->font_bold, col_for_temp(s->thermal.soc_max_c), tx + tw - 95, ty - 1, 95, 20, DT_RIGHT, buf);
        snprintf(buf, sizeof(buf), "Avg %.1fC | Board %.1fC | SSD %.1fC",
                 s->thermal.soc_avg_c, s->thermal.board_avg_c, s->thermal.nand_c);
        draw_text_w(memdc, wg->font_mono, COL_MUTED, tx, ty + 20, tw, 15, DT_LEFT, buf);
        draw_sparkline_gdi(memdc, tx, ty + 40, tw, 64, &s->hist_temp, 105.0, col_for_temp(s->thermal.soc_max_c));
    } else {
        draw_text_w(memdc, wg->font_bold, COL_MUTED, tx + tw - 95, ty, 95, 18, DT_RIGHT, "N/A");
        draw_text_w(memdc, wg->font_mono, COL_MUTED, tx, ty + 20, tw, 15, DT_LEFT, "No ACPI/LHM thermal sensors exposed");
        draw_sparkline_gdi(memdc, tx, ty + 40, tw, 64, &s->hist_temp, 105.0, COL_GREEN);
    }

    int fan_y = r_thm.top + 156;
    draw_text_w(memdc, wg->font_bold, COL_MUTED, tx, fan_y, 34, 16, DT_LEFT, "FAN");
    if (s->smc.has_fan && s->smc.fan_count > 0) {
        const FanInfo *f0 = &s->smc.fans[0];
        bool is_man = (f0->mode == 1) || wg->manual_fan;
        const char *unit = f0->is_percent ? "%" : " RPM";
        draw_text_w(memdc, wg->font_bold, is_man ? COL_MAGENTA : COL_GREEN, tx + 36, fan_y, 58, 16, DT_LEFT,
                    is_man ? "MANUAL" : "AUTO");
        double tgt = (is_man && wg->manual_fan) ? wg->manual_target : f0->target_rpm;
        snprintf(buf, sizeof(buf), "%.0f / Tgt %.0f%s (%.0f..%.0f)",
                 f0->rpm, tgt, unit, f0->safe_min_rpm, f0->max_rpm);
        draw_text_w(memdc, wg->font_mono, COL_TEXT, tx + 96, fan_y, tw - 96, 16, DT_RIGHT, buf);
    } else {
        draw_text_w(memdc, wg->font_mono, COL_MUTED, tx + 36, fan_y, tw - 36, 16, DT_LEFT, "No controllable fan detected");
    }

    if (wg->fan_msg[0] != '\0' && GetTickCount64() < wg->fan_msg_until) {
        draw_text_w(memdc, wg->font_ui, COL_AMBER, tx, r_thm.bottom - 24, tw, 16, DT_LEFT, wg->fan_msg);
    } else if (s->smc.has_fan && s->smc.fan_count > 0) {
        draw_text_w(memdc, wg->font_ui, COL_MUTED, tx, r_thm.bottom - 24, tw, 16, DT_LEFT,
                    "Safety floor enforced (fan cannot be stopped)");
    }

    /* Middle Strip */
    int mid_y = top_y + top_h + gap, mid_h = 68;
    int mem_w = (int)((W - 2 * pad - gap) * 0.56);
    RECT r_mem = { pad, mid_y, pad + mem_w, mid_y + mid_h };
    RECT r_io  = { r_mem.right + gap, mid_y, W - pad, mid_y + mid_h };
    draw_card(memdc, r_mem);
    draw_card(memdc, r_io);

    int mx = r_mem.left + cp, mw = mem_w - 2 * cp;
    char m_used[24], m_tot[24], m_app[24], m_wire[24], m_cache[24], sw_u[24], sw_t[24];
    fmt_bytes_iec(s->mem.used_bytes, m_used, sizeof(m_used));
    fmt_bytes_iec(s->mem.total_bytes, m_tot, sizeof(m_tot));
    fmt_bytes_iec(s->mem.app_bytes, m_app, sizeof(m_app));
    fmt_bytes_iec(s->mem.wired_bytes, m_wire, sizeof(m_wire));
    fmt_bytes_iec(s->mem.cached_bytes, m_cache, sizeof(m_cache));
    fmt_bytes_iec(s->mem.swap_used_bytes, sw_u, sizeof(sw_u));
    fmt_bytes_iec(s->mem.swap_total_bytes, sw_t, sizeof(sw_t));
    draw_text_w(memdc, wg->font_bold, COL_CYAN, mx, r_mem.top + 8, 140, 16, DT_LEFT, "MEMORY & PAGEFILE");
    snprintf(buf, sizeof(buf), "%s / %s", m_used, m_tot);
    draw_text_w(memdc, wg->font_mono, COL_TEXT, mx + 142, r_mem.top + 8, mw - 142, 16, DT_RIGHT, buf);
    draw_bar_gdi(memdc, mx, r_mem.top + 29, mw, 10,
                 s->mem.total_bytes > 0 ? (double)s->mem.used_bytes / (double)s->mem.total_bytes : 0.0, COL_GREEN);
    snprintf(buf, sizeof(buf), "App %s | Kernel %s | Cache %s | Pagefile %s/%s",
             m_app, m_wire, m_cache, sw_u, sw_t);
    draw_text_w(memdc, wg->font_mono, COL_MUTED, mx, r_mem.top + 44, mw, 16, DT_LEFT, buf);

    int ix = r_io.left + cp, iw = (r_io.right - r_io.left) - 2 * cp;
    char n_rx[24], n_tx[24], d_rd[24], d_wr[24];
    fmt_rate(s->io.net_rx_bps, n_rx, sizeof(n_rx));
    fmt_rate(s->io.net_tx_bps, n_tx, sizeof(n_tx));
    fmt_rate(s->io.disk_read_bps, d_rd, sizeof(d_rd));
    fmt_rate(s->io.disk_write_bps, d_wr, sizeof(d_wr));
    draw_text_w(memdc, wg->font_bold, COL_CYAN, ix, r_io.top + 8, iw, 16, DT_LEFT, "NETWORK & DISK I/O");
    snprintf(buf, sizeof(buf), "Net   RX %-11s  TX %-11s", n_rx, n_tx);
    draw_text_w(memdc, wg->font_mono, COL_GREEN, ix, r_io.top + 27, iw, 16, DT_LEFT, buf);
    snprintf(buf, sizeof(buf), "Disk  R  %-11s  W  %-11s", d_rd, d_wr);
    draw_text_w(memdc, wg->font_mono, COL_TEXT, ix, r_io.top + 45, iw, 16, DT_LEFT, buf);

    /* Bottom Card */
    int bot_y = mid_y + mid_h + gap;
    RECT r_bot = { pad, bot_y, W - pad, H - pad };
    draw_card(memdc, r_bot);

    BitBlt(hdc_out, 0, 0, W, H, memdc, 0, 0, SRCCOPY);
    SelectObject(memdc, obmp);
    DeleteObject(bmp);
    DeleteDC(memdc);
}

/* ---------------- Tray Icon Helpers ---------------- */

static void update_tray_tooltip(WinGuiState *wg) {
    if (!wg->tray_added) return;
    char tip[128];
    const SystemSnapshot *s = wg->snap;
    if (s->thermal.available && s->smc.has_power) {
        snprintf(tip, sizeof(tip), "mtop | CPU %.0f%% | %.0fC | %.1fW",
                 s->cpu.total_pct, s->thermal.soc_max_c, s->smc.sys_power_w);
    } else {
        snprintf(tip, sizeof(tip), "mtop | CPU %.0f%% | Mem %.0f%%",
                 s->cpu.total_pct,
                 s->mem.total_bytes > 0 ? (100.0 * (double)s->mem.used_bytes / (double)s->mem.total_bytes) : 0.0);
    }
    to_wide(tip, wg->nid.szTip, 128);
    wg->nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &wg->nid);
}

static void show_tray_menu(WinGuiState *wg) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    const SystemSnapshot *s = wg->snap;
    char cbuf[160];
    wchar_t wbuf[160];

    snprintf(cbuf, sizeof(cbuf), "%s | CPU %.1f%%", s->chip_name, s->cpu.total_pct);
    to_wide(cbuf, wbuf, 160);
    AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, wbuf);

    if (s->thermal.available) {
        snprintf(cbuf, sizeof(cbuf), "Temp %.1f C (avg %.1f C)", s->thermal.soc_max_c, s->thermal.soc_avg_c);
        to_wide(cbuf, wbuf, 160);
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, wbuf);
    }
    if (s->gpu.available) {
        snprintf(cbuf, sizeof(cbuf), "GPU %.1f%% | %.0f MHz | %.1f W",
                 s->gpu.active_pct, s->gpu.freq_mhz, s->gpu.power_w);
        to_wide(cbuf, wbuf, 160);
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, wbuf);
    }
    if (s->smc.has_fan && s->smc.fan_count > 0) {
        const FanInfo *f0 = &s->smc.fans[0];
        const char *unit = f0->is_percent ? "%" : " RPM";
        snprintf(cbuf, sizeof(cbuf), "Fan %.0f%s (%s)", f0->rpm, unit, (f0->mode == 1 || wg->manual_fan) ? "MAN" : "AUTO");
        to_wide(cbuf, wbuf, 160);
        AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, wbuf);
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_TOGGLE,
                IsWindowVisible(wg->hwnd) ? L"Hide Dashboard" : L"Open Dashboard");

    if (s->smc.has_fan && s->smc.fan_count > 0) {
        HMENU fmenu = CreatePopupMenu();
        AppendMenuW(fmenu, MF_STRING, IDM_TRAY_FAN_AUTO, L"Auto");
        AppendMenuW(fmenu, MF_SEPARATOR, 0, NULL);
        AppendMenuW(fmenu, MF_STRING, IDM_TRAY_FAN_MIN, L"Min (Safe)");
        AppendMenuW(fmenu, MF_STRING, IDM_TRAY_FAN_50,  L"50%");
        AppendMenuW(fmenu, MF_STRING, IDM_TRAY_FAN_MAX, L"Max (100%)");
        AppendMenuW(menu, MF_POPUP, (UINT_PTR)fmenu, L"Fan Control");
    }

    HMENU rmenu = CreatePopupMenu();
    AppendMenuW(rmenu, MF_STRING | (fabs(wg->delay_sec - 0.5) < 0.15 ? MF_CHECKED : 0), IDM_TRAY_RATE_05, L"0.5s");
    AppendMenuW(rmenu, MF_STRING | (fabs(wg->delay_sec - 1.0) < 0.25 ? MF_CHECKED : 0), IDM_TRAY_RATE_10, L"1.0s");
    AppendMenuW(rmenu, MF_STRING | (fabs(wg->delay_sec - 2.0) < 0.35 ? MF_CHECKED : 0), IDM_TRAY_RATE_20, L"2.0s");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)rmenu, L"Refresh Rate");

    AppendMenuW(menu, MF_STRING, IDM_TRAY_PAUSE, wg->paused ? L"Resume" : L"Pause");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_TRAY_QUIT, L"Quit mtop");

    POINT pt;
    GetCursorPos(&pt);
    SetForegroundWindow(wg->hwnd);
    TrackPopupMenu(menu, TPM_RIGHTALIGN | TPM_BOTTOMALIGN, pt.x, pt.y, 0, wg->hwnd, NULL);
    DestroyMenu(menu);
}

/* ---------------- Actions & Sampling ---------------- */

static void set_fan_msg(WinGuiState *wg, const char *msg) {
    snprintf(wg->fan_msg, sizeof(wg->fan_msg), "%s", msg);
    wg->fan_msg_until = GetTickCount64() + 4500ULL;
}

static void sync_fan_controls(WinGuiState *wg) {
    if (!wg->slider_fan) return;
    const SystemSnapshot *s = wg->snap;
    BOOL has_fan = (s->smc.has_fan && s->smc.fan_count > 0);
    EnableWindow(wg->slider_fan, has_fan);
    EnableWindow(wg->btn_fmin,   has_fan);
    EnableWindow(wg->btn_fmid,   has_fan);
    EnableWindow(wg->btn_fmax,   has_fan);
    EnableWindow(wg->btn_fauto,  has_fan);
    if (has_fan) {
        const FanInfo *f0 = &s->smc.fans[0];
        int mn = (int)llround(f0->safe_min_rpm);
        int mx = (int)llround(f0->max_rpm);
        if (mx <= mn) mx = mn + 1;
        SendMessageW(wg->slider_fan, TBM_SETRANGE, TRUE, MAKELPARAM(mn, mx));
        double cur = wg->manual_fan ? wg->manual_target : f0->target_rpm;
        int pos = (int)llround(cur);
        if (pos < mn) pos = mn;
        if (pos > mx) pos = mx;
        SendMessageW(wg->slider_fan, TBM_SETPOS, TRUE, pos);
    }
}

static void apply_fan_manual(WinGuiState *wg, double raw) {
    if (!wg->snap->smc.has_fan || wg->snap->smc.fan_count <= 0) {
        set_fan_msg(wg, "No controllable fans detected");
        return;
    }
    const FanInfo *f0 = &wg->snap->smc.fans[0];
    double tgt = (double)llround(raw);
    if (tgt < f0->safe_min_rpm) tgt = f0->safe_min_rpm;
    if (f0->max_rpm > 0.0 && tgt > f0->max_rpm) tgt = f0->max_rpm;

    double applied = 0.0;
    FanError err = sensors_fan_set_manual(-1, tgt, &applied);
    if (err == FAN_OK) {
        wg->manual_fan    = true;
        wg->manual_target = applied;
        set_fan_msg(wg, "Manual fan speed applied");
    } else {
        set_fan_msg(wg, sensors_fan_strerror(err));
    }
}

static void sample_tick(WinGuiState *wg) {
    ULONGLONG now = GetTickCount64();
    double dt = (double)(now - wg->last_sample_ms) / 1000.0;
    if (dt < 0.05) dt = wg->delay_sec;
    wg->last_sample_ms = now;

    sensors_sample(wg->snap, dt);
    sysinfo_sample(wg->snap, dt);

    if (wg->manual_fan && wg->snap->thermal.available && wg->snap->thermal.soc_max_c >= 95.0) {
        sensors_fan_set_auto(-1);
        wg->manual_fan = false;
        set_fan_msg(wg, "Thermal failsafe (>=95C): fans reverted to AUTO!");
    }

    update_tray_tooltip(wg);
    if (IsWindowVisible(wg->hwnd)) {
        sync_fan_controls(wg);
        refresh_listview(wg);
        InvalidateRect(wg->hwnd, NULL, FALSE);
    }
}

static void set_delay(WinGuiState *wg, double sec) {
    wg->delay_sec = sec;
    KillTimer(wg->hwnd, TIMER_SAMPLE_ID);
    SetTimer(wg->hwnd, TIMER_SAMPLE_ID, (UINT)(sec * 1000.0), NULL);
}

/* ---------------- Window Procedure ---------------- */

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    WinGuiState *wg = g_wg;
    switch (msg) {
        case WM_CREATE: {
            wg->hwnd = hwnd;
            HINSTANCE hi = GetModuleHandleW(NULL);

            wg->font_ui   = CreateFontW(-13, 0, 0, 0, FW_NORMAL,   0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            wg->font_bold = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
            wg->font_mono = CreateFontW(-12, 0, 0, 0, FW_NORMAL,   0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
            wg->br_bg     = CreateSolidBrush(COL_BG);
            wg->br_card   = CreateSolidBrush(COL_CARD);
            wg->br_edit   = CreateSolidBrush(RGB(30, 35, 46));

            wg->btn_rate05 = CreateWindowW(L"BUTTON", L"0.5s",  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_RATE_05, hi, NULL);
            wg->btn_rate10 = CreateWindowW(L"BUTTON", L"1.0s",  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_RATE_10, hi, NULL);
            wg->btn_rate20 = CreateWindowW(L"BUTTON", L"2.0s",  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_RATE_20, hi, NULL);
            wg->btn_pause  = CreateWindowW(L"BUTTON", L"Pause", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_PAUSE_BTN, hi, NULL);

            wg->slider_fan = CreateWindowW(TRACKBAR_CLASSW, L"", WS_CHILD | WS_VISIBLE | TBS_HORZ | TBS_NOTICKS, 0,0,0,0, hwnd, (HMENU)IDC_FAN_SLIDER, hi, NULL);
            wg->btn_fmin   = CreateWindowW(L"BUTTON", L"Min",  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_FAN_MIN, hi, NULL);
            wg->btn_fmid   = CreateWindowW(L"BUTTON", L"50%",  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_FAN_MID, hi, NULL);
            wg->btn_fmax   = CreateWindowW(L"BUTTON", L"Max",  WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_FAN_MAX, hi, NULL);
            wg->btn_fauto  = CreateWindowW(L"BUTTON", L"Auto", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_FAN_AUTO, hi, NULL);

            wg->btn_tab_procs = CreateWindowW(L"BUTTON", L"Processes",       WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_TAB_PROCS, hi, NULL);
            wg->btn_tab_therm = CreateWindowW(L"BUTTON", L"Thermal Sensors", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_TAB_THERM, hi, NULL);
            wg->edit_search   = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0,0,0,0, hwnd, (HMENU)IDC_SEARCH_EDIT, hi, NULL);
            wg->btn_term      = CreateWindowW(L"BUTTON", L"Terminate",       WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0,0,0,0, hwnd, (HMENU)IDC_TERM_BTN, hi, NULL);

            wg->listview = CreateWindowExW(0, WC_LISTVIEWW, L"",
                                           WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                                           0,0,0,0, hwnd, (HMENU)IDC_LISTVIEW, hi, NULL);
            ListView_SetExtendedListViewStyle(wg->listview, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            ListView_SetBkColor(wg->listview, COL_CARD);
            ListView_SetTextBkColor(wg->listview, COL_CARD);
            ListView_SetTextColor(wg->listview, COL_TEXT);

            HWND ctrls[] = {
                wg->btn_rate05, wg->btn_rate10, wg->btn_rate20, wg->btn_pause,
                wg->btn_fmin, wg->btn_fmid, wg->btn_fmax, wg->btn_fauto,
                wg->btn_tab_procs, wg->btn_tab_therm, wg->edit_search, wg->btn_term
            };
            for (size_t i = 0; i < sizeof(ctrls)/sizeof(ctrls[0]); i++) {
                SendMessageW(ctrls[i], WM_SETFONT, (WPARAM)wg->font_ui, TRUE);
            }
            SendMessageW(wg->listview, WM_SETFONT, (WPARAM)wg->font_mono, TRUE);
            SendMessageW(wg->edit_search, EM_SETCUEBANNER, FALSE, (LPARAM)L"Filter processes / sensors...");

            setup_listview_columns(wg);
            layout_controls(wg);
            return 0;
        }

        case WM_GETMINMAXINFO: {
            MINMAXINFO *mmi = (MINMAXINFO *)lParam;
            mmi->ptMinTrackSize.x = 960;
            mmi->ptMinTrackSize.y = 660;
            return 0;
        }

        case WM_SIZE:
            layout_controls(wg);
            InvalidateRect(hwnd, NULL, FALSE);
            return 0;

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            paint_dashboard(wg, hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CTLCOLOREDIT: {
            HDC hdc = (HDC)wParam;
            SetTextColor(hdc, COL_TEXT);
            SetBkColor(hdc, RGB(30, 35, 46));
            return (LRESULT)wg->br_edit;
        }

        case WM_HSCROLL:
            if ((HWND)lParam == wg->slider_fan && LOWORD(wParam) == TB_ENDTRACK) {
                LRESULT pos = SendMessageW(wg->slider_fan, TBM_GETPOS, 0, 0);
                apply_fan_manual(wg, (double)pos);
                sample_tick(wg);
            }
            return 0;

        case WM_NOTIFY: {
            NMHDR *nm = (NMHDR *)lParam;
            if (nm->idFrom == IDC_LISTVIEW && nm->code == LVN_COLUMNCLICK && wg->bottom_tab == 0) {
                NMLISTVIEW *lv = (NMLISTVIEW *)lParam;
                WinSortKey sk = (WinSortKey)lv->iSubItem;
                if (wg->sort_key == sk) wg->sort_desc = !wg->sort_desc;
                else {
                    wg->sort_key  = sk;
                    wg->sort_desc = (sk == WSORT_CPU || sk == WSORT_MEM || sk == WSORT_RSS || sk == WSORT_TIME);
                }
                refresh_listview(wg);
            }
            return 0;
        }

        case WM_TIMER:
            if (wParam == TIMER_SIGNAL_ID) {
                if (g_stop) DestroyWindow(hwnd);
            } else if (wParam == TIMER_SAMPLE_ID) {
                if (!wg->paused) sample_tick(wg);
            }
            return 0;

        case WM_TRAY_ICON:
            if (lParam == WM_LBUTTONDBLCLK) {
                if (IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
                else {
                    ShowWindow(hwnd, SW_SHOW);
                    SetForegroundWindow(hwnd);
                    sample_tick(wg);
                }
            } else if (lParam == WM_RBUTTONUP || lParam == WM_CONTEXTMENU) {
                show_tray_menu(wg);
            }
            return 0;

        case WM_COMMAND: {
            int id   = LOWORD(wParam);
            int code = HIWORD(wParam);
            if (id == IDC_SEARCH_EDIT && code == EN_CHANGE) {
                wchar_t wq[64];
                GetWindowTextW(wg->edit_search, wq, 64);
                WideCharToMultiByte(CP_UTF8, 0, wq, -1, wg->filter, sizeof(wg->filter), NULL, NULL);
                refresh_listview(wg);
                return 0;
            }
            switch (id) {
                case IDC_RATE_05:
                case IDM_TRAY_RATE_05: set_delay(wg, 0.5); break;
                case IDC_RATE_10:
                case IDM_TRAY_RATE_10: set_delay(wg, 1.0); break;
                case IDC_RATE_20:
                case IDM_TRAY_RATE_20: set_delay(wg, 2.0); break;

                case IDC_PAUSE_BTN:
                case IDM_TRAY_PAUSE:
                    wg->paused = !wg->paused;
                    SetWindowTextW(wg->btn_pause, wg->paused ? L"Resume" : L"Pause");
                    if (!wg->paused) sample_tick(wg);
                    else InvalidateRect(hwnd, NULL, FALSE);
                    break;

                case IDC_FAN_MIN:
                case IDM_TRAY_FAN_MIN:
                    if (wg->snap->smc.fan_count > 0) apply_fan_manual(wg, wg->snap->smc.fans[0].safe_min_rpm);
                    sample_tick(wg);
                    break;
                case IDC_FAN_MID:
                case IDM_TRAY_FAN_50:
                    if (wg->snap->smc.fan_count > 0) {
                        const FanInfo *f0 = &wg->snap->smc.fans[0];
                        apply_fan_manual(wg, f0->safe_min_rpm + 0.5 * (f0->max_rpm - f0->safe_min_rpm));
                    }
                    sample_tick(wg);
                    break;
                case IDC_FAN_MAX:
                case IDM_TRAY_FAN_MAX:
                    if (wg->snap->smc.fan_count > 0) apply_fan_manual(wg, wg->snap->smc.fans[0].max_rpm);
                    sample_tick(wg);
                    break;
                case IDC_FAN_AUTO:
                case IDM_TRAY_FAN_AUTO: {
                    FanError err = sensors_fan_set_auto(-1);
                    if (err == FAN_OK) {
                        wg->manual_fan = false;
                        set_fan_msg(wg, "Fans restored to AUTO");
                    } else {
                        set_fan_msg(wg, sensors_fan_strerror(err));
                    }
                    sample_tick(wg);
                    break;
                }

                case IDC_TAB_PROCS:
                    if (wg->bottom_tab != 0) {
                        wg->bottom_tab = 0;
                        EnableWindow(wg->btn_term, TRUE);
                        setup_listview_columns(wg);
                        refresh_listview(wg);
                    }
                    break;
                case IDC_TAB_THERM:
                    if (wg->bottom_tab != 1) {
                        wg->bottom_tab = 1;
                        EnableWindow(wg->btn_term, FALSE);
                        setup_listview_columns(wg);
                        refresh_listview(wg);
                    }
                    break;

                case IDC_TERM_BTN: {
                    if (wg->bottom_tab != 0) break;
                    int sel = ListView_GetNextItem(wg->listview, -1, LVNI_SELECTED);
                    if (sel < 0 || sel >= wg->filtered_proc_count) break;
                    const ProcEntry *p = wg->filtered_procs[sel];
                    wchar_t wmsg[256], wname[64];
                    to_wide(p->name, wname, 64);
                    swprintf(wmsg, 256, L"Terminate %s (PID %d)?", wname, p->pid);
                    if (MessageBoxW(hwnd, wmsg, L"mtop", MB_YESNO | MB_ICONWARNING) == IDYES) {
                        HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, (DWORD)p->pid);
                        if (!hp || !TerminateProcess(hp, 1)) {
                            MessageBoxW(hwnd, L"Permission denied or process already exited.", L"mtop", MB_OK | MB_ICONERROR);
                        }
                        if (hp) CloseHandle(hp);
                        sample_tick(wg);
                    }
                    break;
                }

                case IDM_TRAY_TOGGLE:
                    if (IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
                    else {
                        ShowWindow(hwnd, SW_SHOW);
                        SetForegroundWindow(hwnd);
                        sample_tick(wg);
                    }
                    break;

                case IDM_TRAY_QUIT:
                    DestroyWindow(hwnd);
                    break;
            }
            return 0;
        }

        case WM_CLOSE:
            if (wg->tray_mode) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, TIMER_SAMPLE_ID);
            KillTimer(hwnd, TIMER_SIGNAL_ID);
            if (wg->tray_added) {
                Shell_NotifyIconW(NIM_DELETE, &wg->nid);
                wg->tray_added = false;
            }
            if (wg->manual_fan) {
                sensors_fan_set_auto(-1);
                wg->manual_fan = false;
            }
            if (wg->font_ui)   DeleteObject(wg->font_ui);
            if (wg->font_bold) DeleteObject(wg->font_bold);
            if (wg->font_mono) DeleteObject(wg->font_mono);
            if (wg->br_bg)     DeleteObject(wg->br_bg);
            if (wg->br_card)   DeleteObject(wg->br_card);
            if (wg->br_edit)   DeleteObject(wg->br_edit);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static int run_win_gui_loop(SystemSnapshot *snap, double delay_sec, bool tray_mode) {
    if (!snap) return -1;

    INITCOMMONCONTROLSEX icc;
    icc.dwSize = sizeof(icc);
    icc.dwICC  = ICC_BAR_CLASSES | ICC_LISTVIEW_CLASSES;
    InitCommonControlsEx(&icc);

    WinGuiState *wg = (WinGuiState *)calloc(1, sizeof(WinGuiState));
    if (!wg) return -1;
    wg->snap           = snap;
    wg->delay_sec      = delay_sec;
    wg->tray_mode      = tray_mode;
    wg->sort_key       = WSORT_CPU;
    wg->sort_desc      = true;
    wg->last_sample_ms = GetTickCount64();
    g_wg = wg;

    HINSTANCE hi = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = wnd_proc;
    wc.hInstance     = hi;
    wc.hCursor       = LoadCursorW(NULL, IDC_ARROW);
    wc.hIcon         = LoadIconW(NULL, IDI_APPLICATION);
    wc.lpszClassName = L"MtopWinClass";
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(
        0, L"MtopWinClass", L"mtop",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 1240, 820,
        NULL, NULL, hi, NULL);
    if (!hwnd) {
        free(wg);
        g_wg = NULL;
        return -1;
    }

    /* Request Windows 10/11 dark title bar */
    HMODULE dwm = LoadLibraryA("dwmapi.dll");
    if (dwm) {
        typedef HRESULT (WINAPI *PFN_DwmSetWindowAttribute)(HWND, DWORD, LPCVOID, DWORD);
        PFN_DwmSetWindowAttribute pDwm = (PFN_DwmSetWindowAttribute)(void *)GetProcAddress(
            dwm, "DwmSetWindowAttribute");
        if (pDwm) {
            BOOL dark = TRUE;
            pDwm(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof(dark));
        }
        FreeLibrary(dwm);
    }

    if (tray_mode) {
        memset(&wg->nid, 0, sizeof(wg->nid));
        wg->nid.cbSize           = sizeof(wg->nid);
        wg->nid.hWnd             = hwnd;
        wg->nid.uID              = 1;
        wg->nid.uFlags           = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        wg->nid.uCallbackMessage = WM_TRAY_ICON;
        wg->nid.hIcon            = LoadIconW(NULL, IDI_APPLICATION);
        wcscpy(wg->nid.szTip, L"mtop");
        wg->tray_added = Shell_NotifyIconW(NIM_ADD, &wg->nid) ? true : false;
    } else {
        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
    }

    sample_tick(wg);
    SetTimer(hwnd, TIMER_SAMPLE_ID, (UINT)(delay_sec * 1000.0), NULL);
    SetTimer(hwnd, TIMER_SIGNAL_ID, 150, NULL);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    free(wg);
    g_wg = NULL;
    return 0;
}

int gui_run(SystemSnapshot *snap, double delay_sec) {
    return run_win_gui_loop(snap, delay_sec, false);
}

int menubar_run(SystemSnapshot *snap, double delay_sec) {
    return run_win_gui_loop(snap, delay_sec, true);
}
