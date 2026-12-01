#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#include "mtop.h"

#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/* ---------------- Formatting Helpers ---------------- */

static NSString *fmt_bytes_str(uint64_t b) {
    double v = (double)b;
    if (v >= 1073741824.0) return [NSString stringWithFormat:@"%.2f GiB", v / 1073741824.0];
    if (v >= 1048576.0)    return [NSString stringWithFormat:@"%.1f MiB", v / 1048576.0];
    if (v >= 1024.0)       return [NSString stringWithFormat:@"%.0f KiB", v / 1024.0];
    return [NSString stringWithFormat:@"%llu B", (unsigned long long)b];
}

static NSString *fmt_rate_str(double bps) {
    if (bps < 0.0) bps = 0.0;
    if (bps >= 1073741824.0) return [NSString stringWithFormat:@"%.2f GiB/s", bps / 1073741824.0];
    if (bps >= 1048576.0)    return [NSString stringWithFormat:@"%.2f MiB/s", bps / 1048576.0];
    if (bps >= 1024.0)       return [NSString stringWithFormat:@"%.1f KiB/s", bps / 1024.0];
    return [NSString stringWithFormat:@"%.0f B/s", bps];
}

static NSString *fmt_uptime_str(uint64_t sec) {
    uint64_t days  = sec / 86400;
    uint64_t hours = (sec % 86400) / 3600;
    uint64_t mins  = (sec % 3600) / 60;
    uint64_t secs  = sec % 60;
    if (days > 0) {
        return [NSString stringWithFormat:@"%llud %02lluh %02llum",
                (unsigned long long)days, (unsigned long long)hours, (unsigned long long)mins];
    }
    if (hours > 0) {
        return [NSString stringWithFormat:@"%lluh %02llum %02llus",
                (unsigned long long)hours, (unsigned long long)mins, (unsigned long long)secs];
    }
    return [NSString stringWithFormat:@"%llum %02llus", (unsigned long long)mins, (unsigned long long)secs];
}

static NSString *fmt_cputime_str(uint64_t ns) {
    double total_sec = (double)ns / 1e9;
    uint64_t mins = (uint64_t)(total_sec / 60.0);
    double rem_sec = total_sec - (double)(mins * 60);
    if (mins >= 60) {
        uint64_t hrs = mins / 60;
        mins %= 60;
        return [NSString stringWithFormat:@"%llu:%02llu:%02.0f",
                (unsigned long long)hrs, (unsigned long long)mins, rem_sec];
    }
    return [NSString stringWithFormat:@"%llu:%05.2f", (unsigned long long)mins, rem_sec];
}

static NSColor *color_green(void)   { return [NSColor colorWithSRGBRed:0.24 green:0.84 blue:0.54 alpha:1.0]; }
static NSColor *color_cyan(void)    { return [NSColor colorWithSRGBRed:0.32 green:0.78 blue:0.96 alpha:1.0]; }
static NSColor *color_amber(void)   { return [NSColor colorWithSRGBRed:0.98 green:0.74 blue:0.24 alpha:1.0]; }
static NSColor *color_red(void)     { return [NSColor colorWithSRGBRed:0.96 green:0.36 blue:0.40 alpha:1.0]; }
static NSColor *color_magenta(void) { return [NSColor colorWithSRGBRed:0.78 green:0.46 blue:0.96 alpha:1.0]; }
static NSColor *color_blue(void)    { return [NSColor colorWithSRGBRed:0.34 green:0.58 blue:0.98 alpha:1.0]; }
static NSColor *color_muted(void)   { return [NSColor colorWithWhite:1.0 alpha:0.58]; }

static NSColor *color_for_temp(double c) {
    if (c >= 80.0) return color_red();
    if (c >= 60.0) return color_amber();
    return color_green();
}

static NSColor *color_for_pct(double pct) {
    if (pct >= 80.0) return color_red();
    if (pct >= 55.0) return color_amber();
    return color_green();
}

static NSTextField *make_label(NSString *text, CGFloat size, NSFontWeight weight, NSColor *color, BOOL mono) {
    NSTextField *tf = [NSTextField labelWithString:(text ?: @"")];
    tf.font = mono ? [NSFont monospacedDigitSystemFontOfSize:size weight:weight]
                   : [NSFont systemFontOfSize:size weight:weight];
    tf.textColor = color ?: [NSColor labelColor];
    tf.lineBreakMode = NSLineBreakByTruncatingTail;
    return tf;
}

/* ---------------- Custom CoreGraphics Views ---------------- */

@interface MtopCardView : NSView
@end

@implementation MtopCardView
- (BOOL)isOpaque { return NO; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect bounds = NSInsetRect(self.bounds, 0.5, 0.5);
    NSBezierPath *path = [NSBezierPath bezierPathWithRoundedRect:bounds xRadius:12.0 yRadius:12.0];
    [[NSColor colorWithSRGBRed:0.085 green:0.098 blue:0.129 alpha:0.78] setFill];
    [path fill];
    [[NSColor colorWithWhite:1.0 alpha:0.10] setStroke];
    [path setLineWidth:1.0];
    [path stroke];
}
@end

@interface MtopBarView : NSView
@property (nonatomic, assign) double ratio1;
@property (nonatomic, assign) double ratio2;
@property (nonatomic, assign) double ratio3;
@property (nonatomic, assign) BOOL stacked;
@property (nonatomic, strong) NSColor *color1;
@property (nonatomic, strong) NSColor *color2;
@property (nonatomic, strong) NSColor *color3;
@end

@implementation MtopBarView
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        _color1 = color_cyan();
        _color2 = color_blue();
        _color3 = color_amber();
    }
    return self;
}
- (BOOL)isOpaque { return NO; }
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    CGFloat r = MIN(b.size.height * 0.5, 4.0);
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:r yRadius:r];
    [[NSColor colorWithWhite:1.0 alpha:0.08] setFill];
    [bg fill];

    if (b.size.width <= 2.0) return;

    [NSGraphicsContext saveGraphicsState];
    [bg addClip];

    if (!self.stacked) {
        double clamp = fmax(0.0, fmin(1.0, self.ratio1));
        if (clamp > 0.002) {
            CGFloat w = (CGFloat)(b.size.width * clamp);
            NSRect fillRect = NSMakeRect(b.origin.x, b.origin.y, w, b.size.height);
            NSBezierPath *fp = [NSBezierPath bezierPathWithRoundedRect:fillRect xRadius:r yRadius:r];
            [self.color1 setFill];
            [fp fill];
        }
    } else {
        double r1 = fmax(0.0, fmin(1.0, self.ratio1));
        double r2 = fmax(0.0, fmin(1.0 - r1, self.ratio2));
        double r3 = fmax(0.0, fmin(1.0 - r1 - r2, self.ratio3));
        CGFloat x = b.origin.x;
        CGFloat w1 = (CGFloat)(b.size.width * r1);
        CGFloat w2 = (CGFloat)(b.size.width * r2);
        CGFloat w3 = (CGFloat)(b.size.width * r3);
        if (w1 > 0.5) {
            [self.color1 setFill];
            NSRectFill(NSMakeRect(x, b.origin.y, w1, b.size.height));
            x += w1;
        }
        if (w2 > 0.5) {
            [self.color2 setFill];
            NSRectFill(NSMakeRect(x, b.origin.y, w2, b.size.height));
            x += w2;
        }
        if (w3 > 0.5) {
            [self.color3 setFill];
            NSRectFill(NSMakeRect(x, b.origin.y, w3, b.size.height));
        }
    }

    [NSGraphicsContext restoreGraphicsState];
}
@end

@interface MtopSparklineView : NSView {
    double _vals[HIST_LEN];
    int    _count;
}
@property (nonatomic, strong) NSColor *strokeColor;
@property (nonatomic, assign) double maxValue;
- (void)updateFromRing:(const RingBuf *)rb maxVal:(double)maxVal;
@end

@implementation MtopSparklineView
- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        _strokeColor = color_cyan();
        _maxValue = 100.0;
    }
    return self;
}
- (BOOL)isOpaque { return NO; }
- (void)updateFromRing:(const RingBuf *)rb maxVal:(double)maxVal {
    _maxValue = (maxVal > 0.0) ? maxVal : 100.0;
    _count = 0;
    if (!rb || rb->count <= 0) {
        [self setNeedsDisplay:YES];
        return;
    }
    int n = rb->count < HIST_LEN ? rb->count : HIST_LEN;
    int start = (rb->head - n + HIST_LEN) % HIST_LEN;
    for (int i = 0; i < n; i++) {
        _vals[i] = rb->vals[(start + i) % HIST_LEN];
    }
    _count = n;
    [self setNeedsDisplay:YES];
}
- (void)drawRect:(NSRect)dirtyRect {
    (void)dirtyRect;
    NSRect b = self.bounds;
    NSBezierPath *bg = [NSBezierPath bezierPathWithRoundedRect:b xRadius:6.0 yRadius:6.0];
    [[NSColor colorWithWhite:1.0 alpha:0.04] setFill];
    [bg fill];

    /* Subtle horizontal guide lines */
    [[NSColor colorWithWhite:1.0 alpha:0.06] setStroke];
    for (int g = 1; g <= 2; g++) {
        CGFloat gy = b.origin.y + b.size.height * ((CGFloat)g / 3.0);
        NSBezierPath *line = [NSBezierPath bezierPath];
        [line moveToPoint:NSMakePoint(b.origin.x + 2.0, gy)];
        [line lineToPoint:NSMakePoint(b.origin.x + b.size.width - 2.0, gy)];
        [line setLineWidth:0.75];
        [line stroke];
    }

    if (_count < 1 || b.size.width < 8.0 || b.size.height < 6.0) return;

    [NSGraphicsContext saveGraphicsState];
    [bg addClip];

    CGFloat padX = 2.0;
    CGFloat padY = 3.0;
    CGFloat drawW = b.size.width - 2.0 * padX;
    CGFloat drawH = b.size.height - 2.0 * padY;

    NSBezierPath *strokePath = [NSBezierPath bezierPath];
    NSBezierPath *fillPath   = [NSBezierPath bezierPath];

    int slots = HIST_LEN;
    int offset = slots - _count;

    CGFloat firstX = b.origin.x + padX + drawW * ((CGFloat)offset / (CGFloat)(slots - 1));
    CGFloat lastX  = b.origin.x + padX + drawW;

    for (int i = 0; i < _count; i++) {
        double ratio = _vals[i] / _maxValue;
        if (ratio < 0.0) ratio = 0.0;
        if (ratio > 1.0) ratio = 1.0;
        CGFloat px = b.origin.x + padX + drawW * ((CGFloat)(offset + i) / (CGFloat)(slots - 1));
        CGFloat py = b.origin.y + padY + drawH * (CGFloat)ratio;
        if (i == 0) {
            [strokePath moveToPoint:NSMakePoint(px, py)];
            [fillPath moveToPoint:NSMakePoint(firstX, b.origin.y)];
            [fillPath lineToPoint:NSMakePoint(px, py)];
        } else {
            [strokePath lineToPoint:NSMakePoint(px, py)];
            [fillPath lineToPoint:NSMakePoint(px, py)];
        }
    }
    [fillPath lineToPoint:NSMakePoint(lastX, b.origin.y)];
    [fillPath closePath];

    NSColor *cTop = [self.strokeColor colorWithAlphaComponent:0.32];
    NSColor *cBot = [self.strokeColor colorWithAlphaComponent:0.02];
    NSGradient *grad = [[NSGradient alloc] initWithStartingColor:cBot endingColor:cTop];
    [grad drawInBezierPath:fillPath angle:90.0];

    [self.strokeColor setStroke];
    [strokePath setLineWidth:1.6];
    [strokePath setLineJoinStyle:NSLineJoinStyleRound];
    [strokePath stroke];

    [NSGraphicsContext restoreGraphicsState];
}
@end

/* ---------------- Row Containers for Dynamic CPU Views ---------------- */

@interface MtopClusterRow : NSObject
@property (nonatomic, strong) NSTextField *nameLabel;
@property (nonatomic, strong) MtopBarView *bar;
@property (nonatomic, strong) NSTextField *valLabel;
@end
@implementation MtopClusterRow @end

@interface MtopCoreCell : NSObject
@property (nonatomic, strong) NSTextField *nameLabel;
@property (nonatomic, strong) MtopBarView *bar;
@property (nonatomic, strong) NSTextField *valLabel;
@end
@implementation MtopCoreCell @end

/* ---------------- Main Window & Controller ---------------- */

typedef enum {
    GUI_SORT_PID = 0,
    GUI_SORT_USER,
    GUI_SORT_STATE,
    GUI_SORT_THR,
    GUI_SORT_CPU,
    GUI_SORT_MEM,
    GUI_SORT_RSS,
    GUI_SORT_TIME,
    GUI_SORT_CMD
} GuiSortKey;

static GuiSortKey g_gui_sort_key  = GUI_SORT_CPU;
static BOOL       g_gui_sort_desc = YES;

static int cmp_gui_proc(const void *a, const void *b) {
    const ProcEntry *pa = *(const ProcEntry *const *)a;
    const ProcEntry *pb = *(const ProcEntry *const *)b;
    int r = 0;
    switch (g_gui_sort_key) {
        case GUI_SORT_PID:
            r = (pa->pid < pb->pid) ? -1 : (pa->pid > pb->pid ? 1 : 0);
            break;
        case GUI_SORT_USER:
            r = strcasecmp(pa->user, pb->user);
            break;
        case GUI_SORT_STATE:
            r = (pa->state < pb->state) ? -1 : (pa->state > pb->state ? 1 : 0);
            break;
        case GUI_SORT_THR:
            r = (pa->threads < pb->threads) ? -1 : (pa->threads > pb->threads ? 1 : 0);
            break;
        case GUI_SORT_CPU:
            if (pa->cpu_pct < pb->cpu_pct) r = -1;
            else if (pa->cpu_pct > pb->cpu_pct) r = 1;
            else if (pa->rss_bytes < pb->rss_bytes) r = -1;
            else if (pa->rss_bytes > pb->rss_bytes) r = 1;
            break;
        case GUI_SORT_MEM:
            if (pa->mem_pct < pb->mem_pct) r = -1;
            else if (pa->mem_pct > pb->mem_pct) r = 1;
            break;
        case GUI_SORT_RSS:
            if (pa->rss_bytes < pb->rss_bytes) r = -1;
            else if (pa->rss_bytes > pb->rss_bytes) r = 1;
            break;
        case GUI_SORT_TIME:
            if (pa->total_time_ns < pb->total_time_ns) r = -1;
            else if (pa->total_time_ns > pb->total_time_ns) r = 1;
            break;
        case GUI_SORT_CMD:
            r = strcasecmp(pa->name, pb->name);
            break;
    }
    if (r == 0) r = (pa->pid < pb->pid) ? -1 : (pa->pid > pb->pid ? 1 : 0);
    return g_gui_sort_desc ? -r : r;
}

static bool gui_str_contains_ci(const char *hay, const char *needle) {
    if (!needle || !*needle) return true;
    if (!hay) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

@interface MtopAppDelegate : NSObject <NSApplicationDelegate, NSWindowDelegate, NSTableViewDataSource, NSTableViewDelegate, NSSearchFieldDelegate> {
    SystemSnapshot *_snap;
    double _delaySec;
    struct timespec _lastSampleTs;
    BOOL _paused;
    BOOL _manualFan;
    double _manualTargetRpm;
    NSString *_fanAlertText;
    NSTimeInterval _fanAlertUntil;

    const ProcEntry *_filteredProcs[MAX_PROCS];
    int _filteredProcCount;

    SensorReading _filteredSensors[MAX_SENSORS];
    int _filteredSensorCount;

    NSInteger _bottomMode; /* 0 = Processes, 1 = Thermal Sensors */
    char _filterBuf[64];

    BOOL _menubarMode;
    BOOL _windowBuilt;
    BOOL _mbShowCpu;
    BOOL _mbShowTemp;
    BOOL _mbShowPower;
    BOOL _mbShowFan;
    BOOL _mbShowGpu;
}

@property (nonatomic, strong) NSWindow *window;
@property (nonatomic, strong) NSVisualEffectView *rootEffect;
@property (nonatomic, strong) NSTimer *sampleTimer;
@property (nonatomic, strong) NSTimer *signalTimer;

/* Menu Bar */
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSMenu *statusMenu;
@property (nonatomic, strong) NSMenuItem *mbInfoHost;
@property (nonatomic, strong) NSMenuItem *mbInfoCpu;
@property (nonatomic, strong) NSMenuItem *mbInfoGpu;
@property (nonatomic, strong) NSMenuItem *mbInfoTemp;
@property (nonatomic, strong) NSMenuItem *mbInfoPowerFan;
@property (nonatomic, strong) NSMenuItem *mbInfoMemIo;
@property (nonatomic, strong) NSMenuItem *mbToggleWindowItem;
@property (nonatomic, strong) NSMenuItem *mbPauseItem;
@property (nonatomic, strong) NSMenuItem *mbFanAutoItem;
@property (nonatomic, strong) NSMenuItem *mbFanMinItem;
@property (nonatomic, strong) NSMenuItem *mbFan25Item;
@property (nonatomic, strong) NSMenuItem *mbFan50Item;
@property (nonatomic, strong) NSMenuItem *mbFan75Item;
@property (nonatomic, strong) NSMenuItem *mbFanMaxItem;
@property (nonatomic, strong) NSMenuItem *mbFanRootHintItem;
@property (nonatomic, strong) NSMenuItem *mbDispCpuItem;
@property (nonatomic, strong) NSMenuItem *mbDispTempItem;
@property (nonatomic, strong) NSMenuItem *mbDispPowerItem;
@property (nonatomic, strong) NSMenuItem *mbDispFanItem;
@property (nonatomic, strong) NSMenuItem *mbDispGpuItem;
@property (nonatomic, strong) NSMenuItem *mbRate05Item;
@property (nonatomic, strong) NSMenuItem *mbRate10Item;
@property (nonatomic, strong) NSMenuItem *mbRate20Item;
@property (nonatomic, strong) NSMenuItem *mbRate50Item;

/* Header */
@property (nonatomic, strong) NSTextField *hdrTitleLabel;
@property (nonatomic, strong) NSTextField *hdrMetaLabel;
@property (nonatomic, strong) NSSegmentedControl *rateSegment;
@property (nonatomic, strong) NSButton *pauseButton;

/* Cards */
@property (nonatomic, strong) MtopCardView *cpuCard;
@property (nonatomic, strong) MtopCardView *gpuCard;
@property (nonatomic, strong) MtopCardView *thermalCard;
@property (nonatomic, strong) MtopCardView *memCard;
@property (nonatomic, strong) MtopCardView *ioCard;
@property (nonatomic, strong) MtopCardView *bottomCard;

/* CPU card subviews */
@property (nonatomic, strong) NSTextField *cpuTitleLabel;
@property (nonatomic, strong) NSTextField *cpuValueLabel;
@property (nonatomic, strong) MtopBarView *cpuBar;
@property (nonatomic, strong) MtopSparklineView *cpuSpark;
@property (nonatomic, strong) NSMutableArray<MtopClusterRow *> *clusterRows;
@property (nonatomic, strong) NSMutableArray<MtopCoreCell *> *coreCells;

/* GPU & Power card subviews */
@property (nonatomic, strong) NSTextField *gpuTitleLabel;
@property (nonatomic, strong) NSTextField *gpuValueLabel;
@property (nonatomic, strong) MtopBarView *gpuBar;
@property (nonatomic, strong) MtopSparklineView *gpuSpark;
@property (nonatomic, strong) NSTextField *pwrTitleLabel;
@property (nonatomic, strong) NSTextField *pwrValueLabel;
@property (nonatomic, strong) MtopSparklineView *pwrSpark;

/* Thermal & Fan card subviews */
@property (nonatomic, strong) NSTextField *thermTitleLabel;
@property (nonatomic, strong) NSTextField *thermBigLabel;
@property (nonatomic, strong) NSTextField *thermSubLabel;
@property (nonatomic, strong) MtopSparklineView *thermSpark;
@property (nonatomic, strong) NSTextField *fanHeaderLabel;
@property (nonatomic, strong) NSTextField *fanModePill;
@property (nonatomic, strong) NSTextField *fanRpmLabel;
@property (nonatomic, strong) NSSlider *fanSlider;
@property (nonatomic, strong) NSButton *fanMinBtn;
@property (nonatomic, strong) NSButton *fanMidBtn;
@property (nonatomic, strong) NSButton *fanMaxBtn;
@property (nonatomic, strong) NSButton *fanAutoBtn;
@property (nonatomic, strong) NSTextField *fanHintLabel;

/* Memory & I/O subviews */
@property (nonatomic, strong) NSTextField *memTitleLabel;
@property (nonatomic, strong) NSTextField *memValueLabel;
@property (nonatomic, strong) MtopBarView *memBar;
@property (nonatomic, strong) NSTextField *memDetailLabel;
@property (nonatomic, strong) NSTextField *ioTitleLabel;
@property (nonatomic, strong) NSTextField *ioNetLabel;
@property (nonatomic, strong) NSTextField *ioDiskLabel;

/* Bottom panel */
@property (nonatomic, strong) NSSegmentedControl *bottomSegment;
@property (nonatomic, strong) NSSearchField *searchField;
@property (nonatomic, strong) NSButton *termButton;
@property (nonatomic, strong) NSButton *killButton;
@property (nonatomic, strong) NSScrollView *procScroll;
@property (nonatomic, strong) NSTableView *procTable;
@property (nonatomic, strong) NSScrollView *thermScroll;
@property (nonatomic, strong) NSTableView *thermTable;

- (instancetype)initWithSnapshot:(SystemSnapshot *)snap delay:(double)delay menubarMode:(BOOL)menubarMode;
@end

@implementation MtopAppDelegate

- (instancetype)initWithSnapshot:(SystemSnapshot *)snap delay:(double)delay menubarMode:(BOOL)menubarMode {
    self = [super init];
    if (self) {
        _snap = snap;
        _delaySec = delay;
        _menubarMode = menubarMode;
        _windowBuilt = NO;
        _mbShowCpu   = YES;
        _mbShowTemp  = YES;
        _mbShowPower = YES;
        _mbShowFan   = NO;
        _mbShowGpu   = NO;
        _clusterRows = [NSMutableArray array];
        _coreCells   = [NSMutableArray array];
        clock_gettime(CLOCK_MONOTONIC, &_lastSampleTs);
    }
    return self;
}

- (NSMenuItem *)makeInfoMenuItem {
    NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:@"..." action:nil keyEquivalent:@""];
    item.enabled = NO;
    return item;
}

- (void)setupMenuBarItem {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    if (self.statusItem.button) {
        self.statusItem.button.font = [NSFont monospacedDigitSystemFontOfSize:12.0 weight:NSFontWeightMedium];
        self.statusItem.button.title = @"mtop";
    }

    self.statusMenu = [[NSMenu alloc] initWithTitle:@"mtop"];
    self.statusMenu.autoenablesItems = NO;

    self.mbInfoHost     = [self makeInfoMenuItem];
    self.mbInfoCpu      = [self makeInfoMenuItem];
    self.mbInfoGpu      = [self makeInfoMenuItem];
    self.mbInfoTemp     = [self makeInfoMenuItem];
    self.mbInfoPowerFan = [self makeInfoMenuItem];
    self.mbInfoMemIo    = [self makeInfoMenuItem];

    [self.statusMenu addItem:self.mbInfoHost];
    [self.statusMenu addItem:self.mbInfoCpu];
    [self.statusMenu addItem:self.mbInfoGpu];
    [self.statusMenu addItem:self.mbInfoTemp];
    [self.statusMenu addItem:self.mbInfoPowerFan];
    [self.statusMenu addItem:self.mbInfoMemIo];
    [self.statusMenu addItem:[NSMenuItem separatorItem]];

    self.mbToggleWindowItem = [[NSMenuItem alloc] initWithTitle:@"Open Dashboard…"
                                                          action:@selector(onToggleDashboardWindow:)
                                                   keyEquivalent:@"d"];
    self.mbToggleWindowItem.target = self;
    [self.statusMenu addItem:self.mbToggleWindowItem];

    /* Fan Control Submenu */
    NSMenuItem *fanSubItem = [[NSMenuItem alloc] initWithTitle:@"Fan Control" action:nil keyEquivalent:@""];
    NSMenu *fanMenu = [[NSMenu alloc] initWithTitle:@"Fan Control"];
    fanMenu.autoenablesItems = NO;

    self.mbFanAutoItem = [[NSMenuItem alloc] initWithTitle:@"Auto (macOS)" action:@selector(onFanAuto:) keyEquivalent:@""];
    self.mbFanMinItem  = [[NSMenuItem alloc] initWithTitle:@"Min" action:@selector(onFanPresetMin:) keyEquivalent:@""];
    self.mbFan25Item   = [[NSMenuItem alloc] initWithTitle:@"25%" action:@selector(onFanPreset25:) keyEquivalent:@""];
    self.mbFan50Item   = [[NSMenuItem alloc] initWithTitle:@"50%" action:@selector(onFanPresetMid:) keyEquivalent:@""];
    self.mbFan75Item   = [[NSMenuItem alloc] initWithTitle:@"75%" action:@selector(onFanPreset75:) keyEquivalent:@""];
    self.mbFanMaxItem  = [[NSMenuItem alloc] initWithTitle:@"Max" action:@selector(onFanPresetMax:) keyEquivalent:@""];
    for (NSMenuItem *mi in @[self.mbFanAutoItem, self.mbFanMinItem, self.mbFan25Item,
                             self.mbFan50Item, self.mbFan75Item, self.mbFanMaxItem]) {
        mi.target = self;
    }
    [fanMenu addItem:self.mbFanAutoItem];
    [fanMenu addItem:[NSMenuItem separatorItem]];
    [fanMenu addItem:self.mbFanMinItem];
    [fanMenu addItem:self.mbFan25Item];
    [fanMenu addItem:self.mbFan50Item];
    [fanMenu addItem:self.mbFan75Item];
    [fanMenu addItem:self.mbFanMaxItem];

    self.mbFanRootHintItem = [[NSMenuItem alloc] initWithTitle:@"Requires root (sudo mtop --menubar)"
                                                        action:nil
                                                 keyEquivalent:@""];
    self.mbFanRootHintItem.enabled = NO;
    if (geteuid() != 0) {
        [fanMenu addItem:[NSMenuItem separatorItem]];
        [fanMenu addItem:self.mbFanRootHintItem];
    }
    [fanSubItem setSubmenu:fanMenu];
    [self.statusMenu addItem:fanSubItem];

    /* Display Toggles Submenu */
    NSMenuItem *dispSubItem = [[NSMenuItem alloc] initWithTitle:@"Menu Bar Display" action:nil keyEquivalent:@""];
    NSMenu *dispMenu = [[NSMenu alloc] initWithTitle:@"Menu Bar Display"];
    self.mbDispCpuItem   = [[NSMenuItem alloc] initWithTitle:@"CPU %" action:@selector(onToggleMbDispCpu:) keyEquivalent:@""];
    self.mbDispTempItem  = [[NSMenuItem alloc] initWithTitle:@"Temperature (°C)" action:@selector(onToggleMbDispTemp:) keyEquivalent:@""];
    self.mbDispPowerItem = [[NSMenuItem alloc] initWithTitle:@"Power (W)" action:@selector(onToggleMbDispPower:) keyEquivalent:@""];
    self.mbDispFanItem   = [[NSMenuItem alloc] initWithTitle:@"Fan (RPM)" action:@selector(onToggleMbDispFan:) keyEquivalent:@""];
    self.mbDispGpuItem   = [[NSMenuItem alloc] initWithTitle:@"GPU %" action:@selector(onToggleMbDispGpu:) keyEquivalent:@""];
    for (NSMenuItem *mi in @[self.mbDispCpuItem, self.mbDispTempItem, self.mbDispPowerItem,
                             self.mbDispFanItem, self.mbDispGpuItem]) {
        mi.target = self;
        [dispMenu addItem:mi];
    }
    [dispSubItem setSubmenu:dispMenu];
    [self.statusMenu addItem:dispSubItem];

    /* Refresh Rate Submenu */
    NSMenuItem *rateSubItem = [[NSMenuItem alloc] initWithTitle:@"Refresh Rate" action:nil keyEquivalent:@""];
    NSMenu *rateMenu = [[NSMenu alloc] initWithTitle:@"Refresh Rate"];
    self.mbRate05Item = [[NSMenuItem alloc] initWithTitle:@"0.5s" action:@selector(onSelectRateMenu:) keyEquivalent:@""];
    self.mbRate10Item = [[NSMenuItem alloc] initWithTitle:@"1.0s" action:@selector(onSelectRateMenu:) keyEquivalent:@""];
    self.mbRate20Item = [[NSMenuItem alloc] initWithTitle:@"2.0s" action:@selector(onSelectRateMenu:) keyEquivalent:@""];
    self.mbRate50Item = [[NSMenuItem alloc] initWithTitle:@"5.0s" action:@selector(onSelectRateMenu:) keyEquivalent:@""];
    self.mbRate05Item.tag = 5;
    self.mbRate10Item.tag = 10;
    self.mbRate20Item.tag = 20;
    self.mbRate50Item.tag = 50;
    for (NSMenuItem *mi in @[self.mbRate05Item, self.mbRate10Item, self.mbRate20Item, self.mbRate50Item]) {
        mi.target = self;
        [rateMenu addItem:mi];
    }
    [rateSubItem setSubmenu:rateMenu];
    [self.statusMenu addItem:rateSubItem];

    self.mbPauseItem = [[NSMenuItem alloc] initWithTitle:@"Pause" action:@selector(onTogglePause:) keyEquivalent:@"p"];
    self.mbPauseItem.target = self;
    [self.statusMenu addItem:self.mbPauseItem];

    [self.statusMenu addItem:[NSMenuItem separatorItem]];
    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:@"Quit mtop" action:@selector(terminate:) keyEquivalent:@"q"];
    [self.statusMenu addItem:quitItem];

    self.statusItem.menu = self.statusMenu;
}

- (void)refreshMenuBar {
    if (!self.statusItem) return;

    NSMutableArray<NSString *> *parts = [NSMutableArray array];
    if (_mbShowCpu) {
        [parts addObject:[NSString stringWithFormat:@"CPU %.0f%%", _snap->cpu.total_pct]];
    }
    if (_mbShowGpu && _snap->gpu.available) {
        [parts addObject:[NSString stringWithFormat:@"GPU %.0f%%", _snap->gpu.active_pct]];
    }
    if (_mbShowTemp && _snap->thermal.available) {
        [parts addObject:[NSString stringWithFormat:@"%.0f°C", _snap->thermal.soc_max_c]];
    }
    if (_mbShowPower && _snap->smc.has_power) {
        [parts addObject:[NSString stringWithFormat:@"%.1fW", _snap->smc.sys_power_w]];
    }
    if (_mbShowFan && _snap->smc.has_fan) {
        [parts addObject:[NSString stringWithFormat:@"%.0fRPM", _snap->smc.fan_rpm]];
    }
    if (_paused) {
        [parts addObject:@"PAUSED"];
    }
    NSString *barTitle = (parts.count > 0) ? [parts componentsJoinedByString:@" • "] : @"mtop";
    if (self.statusItem.button) {
        self.statusItem.button.title = barTitle;
    }

    NSString *upStr = fmt_uptime_str(_snap->uptime_sec);
    self.mbInfoHost.title = [NSString stringWithFormat:@"%s (%s) • Up %@ • Load %.2f",
                             _snap->chip_name, _snap->hw_model, upStr, _snap->loadavg[0]];

    NSMutableString *cpuStr = [NSMutableString stringWithFormat:@"CPU %.1f%% (u:%.1f s:%.1f)",
                               _snap->cpu.total_pct, _snap->cpu.user_pct, _snap->cpu.sys_pct];
    for (int i = 0; i < _snap->cluster_count; i++) {
        const ClusterMetric *cl = &_snap->clusters[i];
        char ch = cl->name[0] ? cl->name[0] : 'C';
        if (cl->freq_mhz > 0.5) {
            [cpuStr appendFormat:@"  %c:%.0fMHz", ch, cl->freq_mhz];
        }
    }
    self.mbInfoCpu.title = cpuStr;

    if (_snap->gpu.available) {
        self.mbInfoGpu.title = [NSString stringWithFormat:@"GPU %.1f%% • %.0f MHz • %.2f W",
                                _snap->gpu.active_pct, _snap->gpu.freq_mhz, _snap->gpu.power_w];
    } else {
        self.mbInfoGpu.title = @"GPU N/A";
    }

    if (_snap->thermal.available) {
        self.mbInfoTemp.title = [NSString stringWithFormat:@"Temp SoC %.1f°C (avg %.1f°C) • SSD %.1f°C",
                                 _snap->thermal.soc_max_c, _snap->thermal.soc_avg_c, _snap->thermal.nand_c];
    } else {
        self.mbInfoTemp.title = @"Temp N/A";
    }

    NSString *pwrPart = _snap->smc.has_power
        ? [NSString stringWithFormat:@"Power %.2f W", _snap->smc.sys_power_w]
        : @"Power N/A";
    if (_snap->smc.has_fan && _snap->smc.fan_count > 0) {
        const FanInfo *f0 = &_snap->smc.fans[0];
        BOOL isMan = (f0->mode == 1) || _manualFan;
        self.mbInfoPowerFan.title = [NSString stringWithFormat:@"%@ • Fan %.0f RPM (%@)",
                                     pwrPart, f0->rpm, isMan ? @"MAN" : @"AUTO"];
    } else {
        self.mbInfoPowerFan.title = [NSString stringWithFormat:@"%@ • Fan passive", pwrPart];
    }

    self.mbInfoMemIo.title = [NSString stringWithFormat:@"Mem %@/%@ • Net ↓%@ ↑%@",
                              fmt_bytes_str(_snap->mem.used_bytes),
                              fmt_bytes_str(_snap->mem.total_bytes),
                              fmt_rate_str(_snap->io.net_rx_bps),
                              fmt_rate_str(_snap->io.net_tx_bps)];

    self.mbToggleWindowItem.title = (_windowBuilt && self.window.isVisible) ? @"Hide Dashboard" : @"Open Dashboard…";
    self.mbPauseItem.title        = _paused ? @"Resume" : @"Pause";

    BOOL isRoot = (geteuid() == 0);
    BOOL hasFan = (_snap->smc.has_fan && _snap->smc.fan_count > 0);
    for (NSMenuItem *mi in @[self.mbFanAutoItem, self.mbFanMinItem, self.mbFan25Item,
                             self.mbFan50Item, self.mbFan75Item, self.mbFanMaxItem]) {
        mi.enabled = (isRoot && hasFan);
        mi.state   = NSControlStateValueOff;
    }

    if (hasFan) {
        const FanInfo *f0 = &_snap->smc.fans[0];
        double minR = f0->safe_min_rpm;
        double maxR = f0->max_rpm;
        double r25  = (double)llround(minR + 0.25 * (maxR - minR));
        double r50  = (double)llround(minR + 0.50 * (maxR - minR));
        double r75  = (double)llround(minR + 0.75 * (maxR - minR));
        self.mbFanMinItem.title = [NSString stringWithFormat:@"Min (%.0f RPM)", minR];
        self.mbFan25Item.title  = [NSString stringWithFormat:@"25%% (%.0f RPM)", r25];
        self.mbFan50Item.title  = [NSString stringWithFormat:@"50%% (%.0f RPM)", r50];
        self.mbFan75Item.title  = [NSString stringWithFormat:@"75%% (%.0f RPM)", r75];
        self.mbFanMaxItem.title = [NSString stringWithFormat:@"Max (%.0f RPM)", maxR];

        BOOL isMan = (f0->mode == 1) || _manualFan;
        if (!isMan) {
            self.mbFanAutoItem.state = NSControlStateValueOn;
        } else {
            double cur = _manualFan ? _manualTargetRpm : f0->target_rpm;
            if (fabs(cur - minR) < 60.0)      self.mbFanMinItem.state = NSControlStateValueOn;
            else if (fabs(cur - r25) < 60.0)  self.mbFan25Item.state  = NSControlStateValueOn;
            else if (fabs(cur - r50) < 60.0)  self.mbFan50Item.state  = NSControlStateValueOn;
            else if (fabs(cur - r75) < 60.0)  self.mbFan75Item.state  = NSControlStateValueOn;
            else if (fabs(cur - maxR) < 60.0) self.mbFanMaxItem.state = NSControlStateValueOn;
        }
    }

    self.mbDispCpuItem.state   = _mbShowCpu   ? NSControlStateValueOn : NSControlStateValueOff;
    self.mbDispTempItem.state  = _mbShowTemp  ? NSControlStateValueOn : NSControlStateValueOff;
    self.mbDispPowerItem.state = _mbShowPower ? NSControlStateValueOn : NSControlStateValueOff;
    self.mbDispFanItem.state   = _mbShowFan   ? NSControlStateValueOn : NSControlStateValueOff;
    self.mbDispGpuItem.state   = _mbShowGpu   ? NSControlStateValueOn : NSControlStateValueOff;

    self.mbRate05Item.state = (fabs(_delaySec - 0.5) < 0.15) ? NSControlStateValueOn : NSControlStateValueOff;
    self.mbRate10Item.state = (fabs(_delaySec - 1.0) < 0.25) ? NSControlStateValueOn : NSControlStateValueOff;
    self.mbRate20Item.state = (fabs(_delaySec - 2.0) < 0.35) ? NSControlStateValueOn : NSControlStateValueOff;
    self.mbRate50Item.state = (fabs(_delaySec - 5.0) < 0.50) ? NSControlStateValueOn : NSControlStateValueOff;
}

- (void)setupMenuBar {
    NSMenu *menubar = [[NSMenu alloc] init];
    NSMenuItem *appItem = [[NSMenuItem alloc] init];
    [menubar addItem:appItem];

    NSMenu *appMenu = [[NSMenu alloc] init];
    NSMenuItem *quitItem = [[NSMenuItem alloc] initWithTitle:@"Quit mtop"
                                                      action:@selector(terminate:)
                                               keyEquivalent:@"q"];
    [appMenu addItem:quitItem];
    [appItem setSubmenu:appMenu];

    NSMenuItem *winItem = [[NSMenuItem alloc] init];
    [menubar addItem:winItem];
    NSMenu *winMenu = [[NSMenu alloc] initWithTitle:@"Window"];
    [winMenu addItem:[[NSMenuItem alloc] initWithTitle:@"Minimize" action:@selector(performMiniaturize:) keyEquivalent:@"m"]];
    [winMenu addItem:[[NSMenuItem alloc] initWithTitle:@"Close" action:@selector(performClose:) keyEquivalent:@"w"]];
    [winItem setSubmenu:winMenu];

    [NSApp setMainMenu:menubar];
}

- (NSTableColumn *)makeColumnId:(NSString *)cid title:(NSString *)title width:(CGFloat)w align:(NSTextAlignment)align sortKey:(GuiSortKey)sk {
    NSTableColumn *col = [[NSTableColumn alloc] initWithIdentifier:cid];
    col.title = title;
    col.width = w;
    col.minWidth = (w > 48.0) ? 40.0 : w;
    col.headerCell.alignment = align;
    col.sortDescriptorPrototype = [NSSortDescriptor sortDescriptorWithKey:[NSString stringWithFormat:@"%d", (int)sk]
                                                                ascending:(sk == GUI_SORT_PID || sk == GUI_SORT_CMD || sk == GUI_SORT_USER)];
    return col;
}

- (void)buildUI {
    NSRect frame = NSMakeRect(0, 0, 1240, 820);
    NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                       NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable |
                       NSWindowStyleMaskFullSizeContentView;
    self.window = [[NSWindow alloc] initWithContentRect:frame
                                              styleMask:style
                                                backing:NSBackingStoreBuffered
                                                  defer:NO];
    self.window.title = @"mtop";
    self.window.titleVisibility = NSWindowTitleHidden;
    self.window.titlebarAppearsTransparent = YES;
    self.window.minSize = NSMakeSize(980, 680);
    self.window.appearance = [NSAppearance appearanceNamed:NSAppearanceNameDarkAqua];
    self.window.delegate = self;
    [self.window center];

    self.rootEffect = [[NSVisualEffectView alloc] initWithFrame:frame];
    self.rootEffect.material = NSVisualEffectMaterialUnderWindowBackground;
    self.rootEffect.blendingMode = NSVisualEffectBlendingModeBehindWindow;
    self.rootEffect.state = NSVisualEffectStateActive;
    self.rootEffect.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
    self.window.contentView = self.rootEffect;

    /* Header */
    self.hdrTitleLabel = make_label(@"mtop", 14.0, NSFontWeightBold, color_cyan(), NO);
    self.hdrMetaLabel  = make_label(@"", 12.0, NSFontWeightMedium, [NSColor secondaryLabelColor], YES);
    [self.rootEffect addSubview:self.hdrTitleLabel];
    [self.rootEffect addSubview:self.hdrMetaLabel];

    self.rateSegment = [NSSegmentedControl segmentedControlWithLabels:@[@"0.5s", @"1.0s", @"2.0s"]
                                                         trackingMode:NSSegmentSwitchTrackingSelectOne
                                                               target:self
                                                               action:@selector(onRateChanged:)];
    if (fabs(_delaySec - 0.5) < 0.15) self.rateSegment.selectedSegment = 0;
    else if (fabs(_delaySec - 2.0) < 0.3) self.rateSegment.selectedSegment = 2;
    else self.rateSegment.selectedSegment = 1;
    [self.rootEffect addSubview:self.rateSegment];

    self.pauseButton = [NSButton buttonWithTitle:@"Pause" target:self action:@selector(onTogglePause:)];
    self.pauseButton.bezelStyle = NSBezelStyleRounded;
    [self.rootEffect addSubview:self.pauseButton];

    /* Cards */
    self.cpuCard     = [[MtopCardView alloc] initWithFrame:NSZeroRect];
    self.gpuCard     = [[MtopCardView alloc] initWithFrame:NSZeroRect];
    self.thermalCard = [[MtopCardView alloc] initWithFrame:NSZeroRect];
    self.memCard     = [[MtopCardView alloc] initWithFrame:NSZeroRect];
    self.ioCard      = [[MtopCardView alloc] initWithFrame:NSZeroRect];
    self.bottomCard  = [[MtopCardView alloc] initWithFrame:NSZeroRect];
    for (NSView *v in @[self.cpuCard, self.gpuCard, self.thermalCard, self.memCard, self.ioCard, self.bottomCard]) {
        [self.rootEffect addSubview:v];
    }

    /* CPU Card */
    self.cpuTitleLabel = make_label(@"CPU & FREQUENCIES", 11.0, NSFontWeightBold, color_cyan(), NO);
    self.cpuValueLabel = make_label(@"0.0%", 18.0, NSFontWeightBold, [NSColor labelColor], YES);
    self.cpuValueLabel.alignment = NSTextAlignmentRight;
    self.cpuBar   = [[MtopBarView alloc] initWithFrame:NSZeroRect];
    self.cpuSpark = [[MtopSparklineView alloc] initWithFrame:NSZeroRect];
    self.cpuSpark.strokeColor = color_green();
    [self.cpuCard addSubview:self.cpuTitleLabel];
    [self.cpuCard addSubview:self.cpuValueLabel];
    [self.cpuCard addSubview:self.cpuBar];
    [self.cpuCard addSubview:self.cpuSpark];

    /* GPU & Power Card */
    self.gpuTitleLabel = make_label(@"GPU", 11.0, NSFontWeightBold, color_magenta(), NO);
    self.gpuValueLabel = make_label(@"N/A", 13.0, NSFontWeightSemibold, [NSColor labelColor], YES);
    self.gpuValueLabel.alignment = NSTextAlignmentRight;
    self.gpuBar   = [[MtopBarView alloc] initWithFrame:NSZeroRect];
    self.gpuBar.color1 = color_magenta();
    self.gpuSpark = [[MtopSparklineView alloc] initWithFrame:NSZeroRect];
    self.gpuSpark.strokeColor = color_magenta();
    self.pwrTitleLabel = make_label(@"SYSTEM POWER", 11.0, NSFontWeightBold, color_amber(), NO);
    self.pwrValueLabel = make_label(@"N/A", 14.0, NSFontWeightBold, color_amber(), YES);
    self.pwrValueLabel.alignment = NSTextAlignmentRight;
    self.pwrSpark = [[MtopSparklineView alloc] initWithFrame:NSZeroRect];
    self.pwrSpark.strokeColor = color_amber();
    for (NSView *v in @[self.gpuTitleLabel, self.gpuValueLabel, self.gpuBar, self.gpuSpark,
                        self.pwrTitleLabel, self.pwrValueLabel, self.pwrSpark]) {
        [self.gpuCard addSubview:v];
    }

    /* Thermal & Fan Card */
    self.thermTitleLabel = make_label(@"THERMAL & FAN CONTROL", 11.0, NSFontWeightBold, color_cyan(), NO);
    self.thermBigLabel   = make_label(@"--.- °C", 18.0, NSFontWeightBold, color_green(), YES);
    self.thermBigLabel.alignment = NSTextAlignmentRight;
    self.thermSubLabel   = make_label(@"", 11.0, NSFontWeightRegular, color_muted(), YES);
    self.thermSpark      = [[MtopSparklineView alloc] initWithFrame:NSZeroRect];
    self.thermSpark.strokeColor = color_green();

    self.fanHeaderLabel = make_label(@"FAN", 11.0, NSFontWeightBold, color_muted(), NO);
    self.fanModePill    = make_label(@"AUTO", 10.0, NSFontWeightBold, color_green(), YES);
    self.fanRpmLabel    = make_label(@"-- RPM", 12.0, NSFontWeightSemibold, [NSColor labelColor], YES);
    self.fanRpmLabel.alignment = NSTextAlignmentRight;

    self.fanSlider = [NSSlider sliderWithValue:1000.0 minValue:1000.0 maxValue:4900.0
                                        target:self action:@selector(onFanSliderChanged:)];
    self.fanSlider.continuous = NO;

    self.fanMinBtn  = [NSButton buttonWithTitle:@"Min" target:self action:@selector(onFanPresetMin:)];
    self.fanMidBtn  = [NSButton buttonWithTitle:@"50%" target:self action:@selector(onFanPresetMid:)];
    self.fanMaxBtn  = [NSButton buttonWithTitle:@"Max" target:self action:@selector(onFanPresetMax:)];
    self.fanAutoBtn = [NSButton buttonWithTitle:@"Auto" target:self action:@selector(onFanAuto:)];
    for (NSButton *b in @[self.fanMinBtn, self.fanMidBtn, self.fanMaxBtn, self.fanAutoBtn]) {
        b.bezelStyle = NSBezelStyleRounded;
        b.controlSize = NSControlSizeSmall;
        b.font = [NSFont systemFontOfSize:11.0 weight:NSFontWeightMedium];
    }
    self.fanHintLabel = make_label(@"", 10.5, NSFontWeightMedium, color_amber(), NO);

    for (NSView *v in @[self.thermTitleLabel, self.thermBigLabel, self.thermSubLabel, self.thermSpark,
                        self.fanHeaderLabel, self.fanModePill, self.fanRpmLabel, self.fanSlider,
                        self.fanMinBtn, self.fanMidBtn, self.fanMaxBtn, self.fanAutoBtn, self.fanHintLabel]) {
        [self.thermalCard addSubview:v];
    }

    /* Memory & I/O Cards */
    self.memTitleLabel  = make_label(@"MEMORY & SWAP", 11.0, NSFontWeightBold, color_cyan(), NO);
    self.memValueLabel  = make_label(@"", 12.0, NSFontWeightSemibold, [NSColor labelColor], YES);
    self.memValueLabel.alignment = NSTextAlignmentRight;
    self.memBar         = [[MtopBarView alloc] initWithFrame:NSZeroRect];
    self.memBar.stacked = YES;
    self.memBar.color1  = color_green();
    self.memBar.color2  = color_blue();
    self.memBar.color3  = color_amber();
    self.memDetailLabel = make_label(@"", 11.0, NSFontWeightRegular, color_muted(), YES);
    for (NSView *v in @[self.memTitleLabel, self.memValueLabel, self.memBar, self.memDetailLabel]) {
        [self.memCard addSubview:v];
    }

    self.ioTitleLabel = make_label(@"NETWORK & DISK I/O", 11.0, NSFontWeightBold, color_cyan(), NO);
    self.ioNetLabel   = make_label(@"", 12.0, NSFontWeightMedium, [NSColor labelColor], YES);
    self.ioDiskLabel  = make_label(@"", 12.0, NSFontWeightMedium, [NSColor labelColor], YES);
    for (NSView *v in @[self.ioTitleLabel, self.ioNetLabel, self.ioDiskLabel]) {
        [self.ioCard addSubview:v];
    }

    /* Bottom Panel */
    self.bottomSegment = [NSSegmentedControl segmentedControlWithLabels:@[@"Processes", @"Thermal Sensors"]
                                                           trackingMode:NSSegmentSwitchTrackingSelectOne
                                                                 target:self
                                                                 action:@selector(onBottomTabChanged:)];
    self.bottomSegment.selectedSegment = 0;

    self.searchField = [[NSSearchField alloc] initWithFrame:NSZeroRect];
    self.searchField.placeholderString = @"Filter name, command, user, PID...";
    self.searchField.delegate = self;

    self.termButton = [NSButton buttonWithTitle:@"Terminate" target:self action:@selector(onTerminateProc:)];
    self.killButton = [NSButton buttonWithTitle:@"Force Kill" target:self action:@selector(onKillProc:)];
    for (NSButton *b in @[self.termButton, self.killButton]) {
        b.bezelStyle = NSBezelStyleRounded;
        b.controlSize = NSControlSizeSmall;
        b.enabled = NO;
    }

    self.procTable = [[NSTableView alloc] initWithFrame:NSZeroRect];
    self.procTable.usesAlternatingRowBackgroundColors = YES;
    self.procTable.backgroundColor = [NSColor clearColor];
    self.procTable.rowHeight = 20.0;
    self.procTable.dataSource = self;
    self.procTable.delegate = self;
    self.procTable.allowsColumnReordering = NO;
    self.procTable.columnAutoresizingStyle = NSTableViewLastColumnOnlyAutoresizingStyle;

    [self.procTable addTableColumn:[self makeColumnId:@"pid"  title:@"PID"     width:66  align:NSTextAlignmentRight sortKey:GUI_SORT_PID]];
    [self.procTable addTableColumn:[self makeColumnId:@"user" title:@"USER"    width:86  align:NSTextAlignmentLeft  sortKey:GUI_SORT_USER]];
    [self.procTable addTableColumn:[self makeColumnId:@"st"   title:@"S"       width:28  align:NSTextAlignmentCenter sortKey:GUI_SORT_STATE]];
    [self.procTable addTableColumn:[self makeColumnId:@"thr"  title:@"THR"     width:44  align:NSTextAlignmentRight sortKey:GUI_SORT_THR]];
    [self.procTable addTableColumn:[self makeColumnId:@"cpu"  title:@"CPU%"    width:62  align:NSTextAlignmentRight sortKey:GUI_SORT_CPU]];
    [self.procTable addTableColumn:[self makeColumnId:@"mem"  title:@"MEM%"    width:58  align:NSTextAlignmentRight sortKey:GUI_SORT_MEM]];
    [self.procTable addTableColumn:[self makeColumnId:@"rss"  title:@"RSS"     width:82  align:NSTextAlignmentRight sortKey:GUI_SORT_RSS]];
    [self.procTable addTableColumn:[self makeColumnId:@"time" title:@"TIME+"   width:76  align:NSTextAlignmentRight sortKey:GUI_SORT_TIME]];
    [self.procTable addTableColumn:[self makeColumnId:@"cmd"  title:@"COMMAND" width:500 align:NSTextAlignmentLeft  sortKey:GUI_SORT_CMD]];

    self.procScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    self.procScroll.documentView = self.procTable;
    self.procScroll.hasVerticalScroller = YES;
    self.procScroll.drawsBackground = NO;

    self.thermTable = [[NSTableView alloc] initWithFrame:NSZeroRect];
    self.thermTable.usesAlternatingRowBackgroundColors = YES;
    self.thermTable.backgroundColor = [NSColor clearColor];
    self.thermTable.rowHeight = 22.0;
    self.thermTable.dataSource = self;
    self.thermTable.delegate = self;
    self.thermTable.allowsColumnReordering = NO;
    self.thermTable.columnAutoresizingStyle = NSTableViewLastColumnOnlyAutoresizingStyle;

    NSTableColumn *tc1 = [[NSTableColumn alloc] initWithIdentifier:@"sensor"];
    tc1.title = @"SENSOR";
    tc1.width = 220;
    NSTableColumn *tc2 = [[NSTableColumn alloc] initWithIdentifier:@"tbar"];
    tc2.title = @"LEVEL";
    tc2.width = 260;
    NSTableColumn *tc3 = [[NSTableColumn alloc] initWithIdentifier:@"temp"];
    tc3.title = @"TEMP";
    tc3.width = 100;
    tc3.headerCell.alignment = NSTextAlignmentRight;
    [self.thermTable addTableColumn:tc1];
    [self.thermTable addTableColumn:tc2];
    [self.thermTable addTableColumn:tc3];

    self.thermScroll = [[NSScrollView alloc] initWithFrame:NSZeroRect];
    self.thermScroll.documentView = self.thermTable;
    self.thermScroll.hasVerticalScroller = YES;
    self.thermScroll.drawsBackground = NO;
    self.thermScroll.hidden = YES;

    for (NSView *v in @[self.bottomSegment, self.searchField, self.termButton, self.killButton,
                        self.procScroll, self.thermScroll]) {
        [self.bottomCard addSubview:v];
    }

    [self layoutAll];
}

- (void)ensureCpuRowsForSnapshot {
    int neededClusters = _snap->cluster_count;
    while ((int)self.clusterRows.count < neededClusters) {
        MtopClusterRow *row = [[MtopClusterRow alloc] init];
        row.nameLabel = make_label(@"", 11.5, NSFontWeightSemibold, color_cyan(), NO);
        row.bar       = [[MtopBarView alloc] initWithFrame:NSZeroRect];
        row.valLabel  = make_label(@"", 11.5, NSFontWeightMedium, [NSColor labelColor], YES);
        row.valLabel.alignment = NSTextAlignmentRight;
        [self.cpuCard addSubview:row.nameLabel];
        [self.cpuCard addSubview:row.bar];
        [self.cpuCard addSubview:row.valLabel];
        [self.clusterRows addObject:row];
    }

    int neededCores = _snap->core_count > 0 ? _snap->core_count : _snap->cpu.mach_core_count;
    while ((int)self.coreCells.count < neededCores) {
        MtopCoreCell *cell = [[MtopCoreCell alloc] init];
        cell.nameLabel = make_label(@"", 10.5, NSFontWeightSemibold, color_muted(), YES);
        cell.bar       = [[MtopBarView alloc] initWithFrame:NSZeroRect];
        cell.valLabel  = make_label(@"", 10.5, NSFontWeightRegular, [NSColor labelColor], YES);
        cell.valLabel.alignment = NSTextAlignmentRight;
        [self.cpuCard addSubview:cell.nameLabel];
        [self.cpuCard addSubview:cell.bar];
        [self.cpuCard addSubview:cell.valLabel];
        [self.coreCells addObject:cell];
    }
}

- (void)layoutAll {
    NSRect b = self.rootEffect.bounds;
    CGFloat pad = 14.0;
    CGFloat gap = 10.0;
    CGFloat W = b.size.width;
    CGFloat H = b.size.height;

    /* Top bar (below/aligned with traffic lights) */
    CGFloat hdrY = H - 36.0;
    self.hdrTitleLabel.frame = NSMakeRect(80.0, hdrY + 2.0, 56.0, 20.0);
    self.pauseButton.frame   = NSMakeRect(W - pad - 76.0, hdrY, 76.0, 24.0);
    self.rateSegment.frame   = NSMakeRect(W - pad - 76.0 - 8.0 - 146.0, hdrY, 146.0, 24.0);
    CGFloat metaW = NSMinX(self.rateSegment.frame) - 144.0;
    if (metaW < 100.0) metaW = 100.0;
    self.hdrMetaLabel.frame  = NSMakeRect(136.0, hdrY + 3.0, metaW, 18.0);

    /* Top Bento Row (3 cards) */
    CGFloat topRowH = 264.0;
    CGFloat topRowY = hdrY - 10.0 - topRowH;
    CGFloat availW  = W - 2.0 * pad - 2.0 * gap;
    CGFloat cpuW    = floor(availW * 0.43);
    CGFloat gpuW    = floor(availW * 0.27);
    CGFloat thmW    = availW - cpuW - gpuW;

    self.cpuCard.frame     = NSMakeRect(pad, topRowY, cpuW, topRowH);
    self.gpuCard.frame     = NSMakeRect(pad + cpuW + gap, topRowY, gpuW, topRowH);
    self.thermalCard.frame = NSMakeRect(pad + cpuW + gap + gpuW + gap, topRowY, thmW, topRowH);

    /* Middle Strip (2 cards) */
    CGFloat midRowH = 68.0;
    CGFloat midRowY = topRowY - gap - midRowH;
    CGFloat memW    = floor((W - 2.0 * pad - gap) * 0.56);
    CGFloat ioW     = (W - 2.0 * pad - gap) - memW;
    self.memCard.frame = NSMakeRect(pad, midRowY, memW, midRowH);
    self.ioCard.frame  = NSMakeRect(pad + memW + gap, midRowY, ioW, midRowH);

    /* Bottom Card */
    CGFloat botH = midRowY - gap - pad;
    if (botH < 120.0) botH = 120.0;
    self.bottomCard.frame = NSMakeRect(pad, pad, W - 2.0 * pad, botH);

    /* Layout inside CPU Card */
    CGFloat cp = 12.0;
    CGFloat cw = cpuW - 2.0 * cp;
    CGFloat cy = topRowH - 26.0;
    self.cpuTitleLabel.frame = NSMakeRect(cp, cy, cw - 150.0, 16.0);
    self.cpuValueLabel.frame = NSMakeRect(cp + cw - 155.0, cy - 2.0, 155.0, 22.0);
    cy -= 14.0;
    self.cpuBar.frame = NSMakeRect(cp, cy, cw, 8.0);
    cy -= 44.0;
    self.cpuSpark.frame = NSMakeRect(cp, cy, cw, 38.0);
    cy -= 8.0;

    int clCount = _snap->cluster_count;
    for (int i = 0; i < (int)self.clusterRows.count; i++) {
        MtopClusterRow *row = self.clusterRows[i];
        BOOL vis = (i < clCount);
        row.nameLabel.hidden = !vis;
        row.bar.hidden       = !vis;
        row.valLabel.hidden  = !vis;
        if (vis) {
            cy -= 19.0;
            row.nameLabel.frame = NSMakeRect(cp, cy, 80.0, 16.0);
            CGFloat valW = 108.0;
            CGFloat barW = cw - 84.0 - valW - 6.0;
            if (barW < 20.0) barW = 20.0;
            row.bar.frame      = NSMakeRect(cp + 82.0, cy + 4.0, barW, 8.0);
            row.valLabel.frame = NSMakeRect(cp + cw - valW, cy, valW, 16.0);
        }
    }

    int coreCount = _snap->core_count > 0 ? _snap->core_count : _snap->cpu.mach_core_count;
    int colsGrid = 2;
    int gridRows = (coreCount + 1) / 2;
    CGFloat cellW = (cw - 12.0) / 2.0;
    CGFloat gridTop = cy - 6.0;
    for (int i = 0; i < (int)self.coreCells.count; i++) {
        MtopCoreCell *cell = self.coreCells[i];
        BOOL vis = (i < coreCount && gridRows > 0);
        cell.nameLabel.hidden = !vis;
        cell.bar.hidden       = !vis;
        cell.valLabel.hidden  = !vis;
        if (vis) {
            int col = i / gridRows;
            int row = i % gridRows;
            CGFloat cx = cp + col * (cellW + 12.0);
            CGFloat rry = gridTop - (row + 1) * 16.5;
            if (rry < 8.0) {
                cell.nameLabel.hidden = cell.bar.hidden = cell.valLabel.hidden = YES;
                continue;
            }
            CGFloat valW = 78.0;
            CGFloat barW = cellW - 26.0 - valW - 4.0;
            if (barW < 12.0) barW = 12.0;
            cell.nameLabel.frame = NSMakeRect(cx, rry, 24.0, 14.0);
            cell.bar.frame       = NSMakeRect(cx + 26.0, rry + 3.0, barW, 6.0);
            cell.valLabel.frame  = NSMakeRect(cx + cellW - valW, rry, valW, 14.0);
        }
    }
    (void)colsGrid;

    /* Layout inside GPU & Power Card */
    CGFloat gw = gpuW - 2.0 * cp;
    CGFloat gy = topRowH - 26.0;
    self.gpuTitleLabel.frame = NSMakeRect(cp, gy, 50.0, 16.0);
    self.gpuValueLabel.frame = NSMakeRect(cp + 52.0, gy, gw - 52.0, 16.0);
    gy -= 14.0;
    self.gpuBar.frame   = NSMakeRect(cp, gy, gw, 8.0);
    gy -= 78.0;
    self.gpuSpark.frame = NSMakeRect(cp, gy, gw, 70.0);

    gy -= 24.0;
    self.pwrTitleLabel.frame = NSMakeRect(cp, gy, 110.0, 16.0);
    self.pwrValueLabel.frame = NSMakeRect(cp + 112.0, gy - 1.0, gw - 112.0, 18.0);
    gy -= 78.0;
    self.pwrSpark.frame = NSMakeRect(cp, gy, gw, 70.0);

    /* Layout inside Thermal & Fan Card */
    CGFloat tw = thmW - 2.0 * cp;
    CGFloat ty = topRowH - 26.0;
    self.thermTitleLabel.frame = NSMakeRect(cp, ty, tw - 90.0, 16.0);
    self.thermBigLabel.frame   = NSMakeRect(cp + tw - 95.0, ty - 2.0, 95.0, 22.0);
    ty -= 18.0;
    self.thermSubLabel.frame   = NSMakeRect(cp, ty, tw, 15.0);
    ty -= 64.0;
    self.thermSpark.frame      = NSMakeRect(cp, ty, tw, 58.0);

    ty -= 24.0;
    self.fanHeaderLabel.frame = NSMakeRect(cp, ty, 34.0, 16.0);
    self.fanModePill.frame    = NSMakeRect(cp + 36.0, ty, 56.0, 16.0);
    self.fanRpmLabel.frame    = NSMakeRect(cp + 92.0, ty, tw - 92.0, 16.0);
    ty -= 24.0;
    self.fanSlider.frame      = NSMakeRect(cp, ty, tw, 20.0);
    ty -= 26.0;
    CGFloat bw4 = floor((tw - 18.0) / 4.0);
    self.fanMinBtn.frame  = NSMakeRect(cp, ty, bw4, 22.0);
    self.fanMidBtn.frame  = NSMakeRect(cp + (bw4 + 6.0), ty, bw4, 22.0);
    self.fanMaxBtn.frame  = NSMakeRect(cp + 2.0 * (bw4 + 6.0), ty, bw4, 22.0);
    self.fanAutoBtn.frame = NSMakeRect(cp + 3.0 * (bw4 + 6.0), ty, bw4, 22.0);
    ty -= 18.0;
    self.fanHintLabel.frame = NSMakeRect(cp, ty, tw, 15.0);

    /* Layout inside Memory Card */
    CGFloat mw = memW - 2.0 * cp;
    self.memTitleLabel.frame  = NSMakeRect(cp, midRowH - 22.0, 130.0, 15.0);
    self.memValueLabel.frame  = NSMakeRect(cp + 132.0, midRowH - 22.0, mw - 132.0, 15.0);
    self.memBar.frame         = NSMakeRect(cp, midRowH - 37.0, mw, 10.0);
    self.memDetailLabel.frame = NSMakeRect(cp, 8.0, mw, 16.0);

    /* Layout inside I/O Card */
    CGFloat iw = ioW - 2.0 * cp;
    self.ioTitleLabel.frame = NSMakeRect(cp, midRowH - 22.0, iw, 15.0);
    self.ioNetLabel.frame   = NSMakeRect(cp, midRowH - 42.0, iw, 16.0);
    self.ioDiskLabel.frame  = NSMakeRect(cp, 8.0, iw, 16.0);

    /* Layout inside Bottom Card */
    CGFloat bw = self.bottomCard.bounds.size.width - 2.0 * cp;
    CGFloat bh = self.bottomCard.bounds.size.height;
    CGFloat barY = bh - 34.0;
    self.bottomSegment.frame = NSMakeRect(cp, barY, 210.0, 24.0);
    self.killButton.frame    = NSMakeRect(cp + bw - 82.0, barY + 1.0, 82.0, 22.0);
    self.termButton.frame    = NSMakeRect(NSMinX(self.killButton.frame) - 86.0, barY + 1.0, 80.0, 22.0);
    CGFloat sfX = NSMaxX(self.bottomSegment.frame) + 12.0;
    CGFloat sfW = NSMinX(self.termButton.frame) - 12.0 - sfX;
    if (sfW < 100.0) sfW = 100.0;
    self.searchField.frame = NSMakeRect(sfX, barY + 1.0, sfW, 22.0);

    NSRect tblRect = NSMakeRect(cp, 10.0, bw, barY - 18.0);
    self.procScroll.frame  = tblRect;
    self.thermScroll.frame = tblRect;
}

- (void)windowDidResize:(NSNotification *)notification {
    (void)notification;
    [self layoutAll];
}

- (void)rebuildFilteredData {
    /* Processes */
    _filteredProcCount = 0;
    for (int i = 0; i < _snap->proc_count && _filteredProcCount < MAX_PROCS; i++) {
        const ProcEntry *p = &_snap->procs[i];
        if (_filterBuf[0] != '\0') {
            char pidStr[16];
            snprintf(pidStr, sizeof(pidStr), "%d", p->pid);
            if (!gui_str_contains_ci(p->name, _filterBuf) &&
                !gui_str_contains_ci(p->cmd, _filterBuf) &&
                !gui_str_contains_ci(p->user, _filterBuf) &&
                !gui_str_contains_ci(pidStr, _filterBuf)) {
                continue;
            }
        }
        _filteredProcs[_filteredProcCount++] = p;
    }
    if (_filteredProcCount > 1) {
        qsort(_filteredProcs, (size_t)_filteredProcCount, sizeof(const ProcEntry *), cmp_gui_proc);
    }

    /* Thermal Sensors */
    _filteredSensorCount = 0;
    for (int i = 0; i < _snap->thermal.sensor_count && _filteredSensorCount < MAX_SENSORS; i++) {
        const SensorReading *sr = &_snap->thermal.sensors[i];
        if (_filterBuf[0] != '\0' && !gui_str_contains_ci(sr->name, _filterBuf)) {
            continue;
        }
        _filteredSensors[_filteredSensorCount++] = *sr;
    }
}

- (void)refreshViews {
    if (_menubarMode) {
        [self refreshMenuBar];
        if (!_windowBuilt || !self.window.isVisible) {
            return;
        }
    }

    [self ensureCpuRowsForSnapshot];

    /* Header */
    NSString *upStr = fmt_uptime_str(_snap->uptime_sec);
    self.hdrMetaLabel.stringValue = [NSString stringWithFormat:@"%s (%s)  •  macOS %s  •  Up %@  •  Load %.2f %.2f %.2f  •  %d tasks (%d run)%@",
                                     _snap->chip_name, _snap->hw_model, _snap->os_version, upStr,
                                     _snap->loadavg[0], _snap->loadavg[1], _snap->loadavg[2],
                                     _snap->total_procs, _snap->running_procs,
                                     _paused ? @"  [PAUSED]" : @""];

    /* CPU Card */
    self.cpuValueLabel.stringValue = [NSString stringWithFormat:@"%.1f%% (u:%.1f s:%.1f)",
                                      _snap->cpu.total_pct, _snap->cpu.user_pct, _snap->cpu.sys_pct];
    self.cpuBar.ratio1 = _snap->cpu.total_pct / 100.0;
    self.cpuBar.color1 = color_for_pct(_snap->cpu.total_pct);
    [self.cpuBar setNeedsDisplay:YES];
    [self.cpuSpark updateFromRing:&_snap->hist_cpu maxVal:100.0];

    for (int i = 0; i < _snap->cluster_count && i < (int)self.clusterRows.count; i++) {
        const ClusterMetric *cl = &_snap->clusters[i];
        MtopClusterRow *row = self.clusterRows[i];
        NSColor *cc = (cl->tier == TIER_SUPER) ? color_magenta() :
                      (cl->tier == TIER_PERF)  ? color_cyan() :
                      (cl->tier == TIER_EFF)   ? color_blue() : color_green();
        row.nameLabel.stringValue = [NSString stringWithFormat:@"%s (%d)", cl->name, cl->core_count];
        row.nameLabel.textColor   = cc;
        row.bar.ratio1            = cl->active_pct / 100.0;
        row.bar.color1            = cc;
        [row.bar setNeedsDisplay:YES];
        row.valLabel.stringValue  = (cl->freq_mhz > 0.5)
            ? [NSString stringWithFormat:@"%5.1f%% %4.0f MHz", cl->active_pct, cl->freq_mhz]
            : [NSString stringWithFormat:@"%5.1f%% idle", cl->active_pct];
    }

    if (_snap->core_count > 0) {
        for (int i = 0; i < _snap->core_count && i < (int)self.coreCells.count; i++) {
            const CoreMetric *cm = &_snap->cores[i];
            MtopCoreCell *cell = self.coreCells[i];
            NSColor *cc = (cm->tier == TIER_SUPER) ? color_magenta() :
                          (cm->tier == TIER_PERF)  ? color_cyan() :
                          (cm->tier == TIER_EFF)   ? color_blue() : color_green();
            cell.nameLabel.stringValue = [NSString stringWithUTF8String:cm->label];
            cell.nameLabel.textColor   = cc;
            cell.bar.ratio1            = cm->active_pct / 100.0;
            cell.bar.color1            = color_for_pct(cm->active_pct);
            [cell.bar setNeedsDisplay:YES];
            cell.valLabel.stringValue  = (cm->freq_mhz > 0.5)
                ? [NSString stringWithFormat:@"%3.0f%% %4.0fM", cm->active_pct, cm->freq_mhz]
                : [NSString stringWithFormat:@"%3.0f%% idle", cm->active_pct];
        }
    } else {
        for (int i = 0; i < _snap->cpu.mach_core_count && i < (int)self.coreCells.count; i++) {
            MtopCoreCell *cell = self.coreCells[i];
            double pct = _snap->cpu.mach_core_pct[i];
            cell.nameLabel.stringValue = [NSString stringWithFormat:@"C%d", i];
            cell.bar.ratio1            = pct / 100.0;
            cell.bar.color1            = color_for_pct(pct);
            [cell.bar setNeedsDisplay:YES];
            cell.valLabel.stringValue  = [NSString stringWithFormat:@"%5.1f%%", pct];
        }
    }

    /* GPU & Power Card */
    if (_snap->gpu.available) {
        self.gpuValueLabel.stringValue = [NSString stringWithFormat:@"%.1f%% • %.0f MHz • %.2f W",
                                          _snap->gpu.active_pct, _snap->gpu.freq_mhz, _snap->gpu.power_w];
        self.gpuBar.ratio1 = _snap->gpu.active_pct / 100.0;
    } else {
        self.gpuValueLabel.stringValue = @"N/A";
        self.gpuBar.ratio1 = 0.0;
    }
    [self.gpuBar setNeedsDisplay:YES];
    [self.gpuSpark updateFromRing:&_snap->hist_gpu maxVal:100.0];

    if (_snap->smc.has_power) {
        self.pwrValueLabel.stringValue = [NSString stringWithFormat:@"%.2f W", _snap->smc.sys_power_w];
    } else {
        self.pwrValueLabel.stringValue = @"N/A";
    }
    [self.pwrSpark updateFromRing:&_snap->hist_power maxVal:60.0];

    /* Thermal & Fan Card */
    if (_snap->thermal.available) {
        NSColor *tc = color_for_temp(_snap->thermal.soc_max_c);
        self.thermBigLabel.stringValue = [NSString stringWithFormat:@"%.1f °C", _snap->thermal.soc_max_c];
        self.thermBigLabel.textColor   = tc;
        self.thermSubLabel.stringValue = [NSString stringWithFormat:@"SoC avg %.1f°C • Board %.1f°C • SSD %.1f°C",
                                          _snap->thermal.soc_avg_c, _snap->thermal.board_avg_c, _snap->thermal.nand_c];
        self.thermSpark.strokeColor    = tc;
        [self.thermSpark updateFromRing:&_snap->hist_temp maxVal:105.0];
    } else {
        self.thermBigLabel.stringValue = @"N/A";
        self.thermSubLabel.stringValue = @"No thermal sensors";
    }

    BOOL isRoot = (geteuid() == 0);
    if (_snap->smc.has_fan && _snap->smc.fan_count > 0) {
        const FanInfo *f0 = &_snap->smc.fans[0];
        BOOL isMan = (f0->mode == 1) || _manualFan;
        self.fanModePill.stringValue = isMan ? @"MANUAL" : @"AUTO";
        self.fanModePill.textColor   = isMan ? color_magenta() : color_green();
        double showTgt = (isMan && _manualFan) ? _manualTargetRpm : f0->target_rpm;
        self.fanRpmLabel.stringValue = [NSString stringWithFormat:@"%.0f / Tgt %.0f RPM (%.0f..%.0f)",
                                        f0->rpm, showTgt, f0->safe_min_rpm, f0->max_rpm];
        self.fanSlider.minValue = f0->safe_min_rpm;
        self.fanSlider.maxValue = (f0->max_rpm > f0->safe_min_rpm) ? f0->max_rpm : f0->safe_min_rpm + 1.0;
        if (!self.fanSlider.highlighted) {
            self.fanSlider.doubleValue = fmax(self.fanSlider.minValue, fmin(self.fanSlider.maxValue, showTgt));
        }

        self.fanSlider.enabled  = isRoot;
        self.fanMinBtn.enabled  = isRoot;
        self.fanMidBtn.enabled  = isRoot;
        self.fanMaxBtn.enabled  = isRoot;
        self.fanAutoBtn.enabled = isRoot;

        NSTimeInterval now = [[NSDate date] timeIntervalSinceReferenceDate];
        if (_fanAlertText && now < _fanAlertUntil) {
            self.fanHintLabel.stringValue = _fanAlertText;
            self.fanHintLabel.textColor   = color_red();
        } else if (!isRoot) {
            self.fanHintLabel.stringValue = @"Read-only — run 'sudo mtop --gui' for fan control";
            self.fanHintLabel.textColor   = color_amber();
        } else if (isMan) {
            self.fanHintLabel.stringValue = @"95°C thermal failsafe active • Auto restored on quit";
            self.fanHintLabel.textColor   = color_magenta();
        } else {
            self.fanHintLabel.stringValue = @"Safety floor active (fan cannot be stopped)";
            self.fanHintLabel.textColor   = color_muted();
        }
    } else {
        self.fanModePill.stringValue = @"PASSIVE";
        self.fanModePill.textColor   = color_muted();
        self.fanRpmLabel.stringValue = @"No fan";
        self.fanSlider.enabled = self.fanMinBtn.enabled = self.fanMidBtn.enabled = self.fanMaxBtn.enabled = self.fanAutoBtn.enabled = NO;
        self.fanHintLabel.stringValue = @"";
    }

    /* Memory & I/O */
    self.memValueLabel.stringValue = [NSString stringWithFormat:@"%@ / %@",
                                      fmt_bytes_str(_snap->mem.used_bytes), fmt_bytes_str(_snap->mem.total_bytes)];
    if (_snap->mem.total_bytes > 0) {
        double tot = (double)_snap->mem.total_bytes;
        self.memBar.ratio1 = (double)_snap->mem.app_bytes / tot;
        self.memBar.ratio2 = (double)_snap->mem.wired_bytes / tot;
        self.memBar.ratio3 = (double)_snap->mem.compressed_bytes / tot;
    } else {
        self.memBar.ratio1 = self.memBar.ratio2 = self.memBar.ratio3 = 0.0;
    }
    [self.memBar setNeedsDisplay:YES];
    self.memDetailLabel.stringValue = [NSString stringWithFormat:@"App %@ • Wired %@ • Comp %@ • Cache %@ • Swap %@/%@",
                                       fmt_bytes_str(_snap->mem.app_bytes),
                                       fmt_bytes_str(_snap->mem.wired_bytes),
                                       fmt_bytes_str(_snap->mem.compressed_bytes),
                                       fmt_bytes_str(_snap->mem.cached_bytes),
                                       fmt_bytes_str(_snap->mem.swap_used_bytes),
                                       fmt_bytes_str(_snap->mem.swap_total_bytes)];

    self.ioNetLabel.stringValue  = [NSString stringWithFormat:@"Net   ↓ %-11s   ↑ %-11s",
                                    [fmt_rate_str(_snap->io.net_rx_bps) UTF8String],
                                    [fmt_rate_str(_snap->io.net_tx_bps) UTF8String]];
    self.ioDiskLabel.stringValue = [NSString stringWithFormat:@"Disk  R %-11s   W %-11s",
                                    [fmt_rate_str(_snap->io.disk_read_bps) UTF8String],
                                    [fmt_rate_str(_snap->io.disk_write_bps) UTF8String]];

    /* Preserve selected PID across reload */
    int32_t selectedPid = -1;
    NSInteger selRow = self.procTable.selectedRow;
    if (selRow >= 0 && selRow < _filteredProcCount) {
        selectedPid = _filteredProcs[selRow]->pid;
    }

    [self rebuildFilteredData];

    if (_bottomMode == 0) {
        [self.procTable reloadData];
        if (selectedPid > 0) {
            for (int i = 0; i < _filteredProcCount; i++) {
                if (_filteredProcs[i]->pid == selectedPid) {
                    [self.procTable selectRowIndexes:[NSIndexSet indexSetWithIndex:(NSUInteger)i] byExtendingSelection:NO];
                    break;
                }
            }
        }
    } else {
        [self.thermTable reloadData];
    }

    BOOL canSignal = (_bottomMode == 0 && self.procTable.selectedRow >= 0 && self.procTable.selectedRow < _filteredProcCount);
    self.termButton.enabled = canSignal;
    self.killButton.enabled = canSignal;

    [self layoutAll];
}

- (void)sampleNow {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    double dt = (double)(now.tv_sec - _lastSampleTs.tv_sec) + (double)(now.tv_nsec - _lastSampleTs.tv_nsec) * 1e-9;
    if (dt < 0.05) dt = _delaySec;
    _lastSampleTs = now;

    sensors_sample(_snap, dt);
    sysinfo_sample(_snap, dt);

    if (_manualFan) {
        if (_snap->thermal.available && _snap->thermal.soc_max_c >= 95.0) {
            sensors_fan_set_auto(-1);
            _manualFan = NO;
            _fanAlertText = @"Thermal failsafe (>=95°C): fans reverted to AUTO!";
            _fanAlertUntil = [[NSDate date] timeIntervalSinceReferenceDate] + 6.0;
        } else if (_snap->smc.fan_count > 0 && _snap->smc.fans[0].mode != 1) {
            sensors_fan_set_manual(-1, _manualTargetRpm, NULL);
        }
    }

    [self refreshViews];
}

- (void)restartSampleTimer {
    [self.sampleTimer invalidate];
    self.sampleTimer = [NSTimer timerWithTimeInterval:_delaySec
                                              target:self
                                            selector:@selector(onSampleTimer:)
                                            userInfo:nil
                                             repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:self.sampleTimer forMode:NSRunLoopCommonModes];
}

/* ---------------- Actions ---------------- */

- (void)onSampleTimer:(NSTimer *)t {
    (void)t;
    if (!_paused) {
        [self sampleNow];
    }
}

- (void)onSignalTimer:(NSTimer *)t {
    (void)t;
    if (g_stop) {
        [NSApp terminate:nil];
    }
}

- (void)onRateChanged:(NSSegmentedControl *)sender {
    NSInteger seg = sender.selectedSegment;
    if (seg == 0) _delaySec = 0.5;
    else if (seg == 2) _delaySec = 2.0;
    else _delaySec = 1.0;
    [self restartSampleTimer];
}

- (void)onTogglePause:(NSButton *)sender {
    (void)sender;
    _paused = !_paused;
    self.pauseButton.title = _paused ? @"Resume" : @"Pause";
    if (!_paused) {
        [self sampleNow];
    } else {
        [self refreshViews];
    }
}

- (void)applyManualRpm:(double)rawRpm {
    if (!_snap->smc.has_fan || _snap->smc.fan_count <= 0) return;
    const FanInfo *f0 = &_snap->smc.fans[0];
    double rpm = (double)llround(rawRpm);
    if (rpm < f0->safe_min_rpm) rpm = f0->safe_min_rpm;
    if (f0->max_rpm > 0.0 && rpm > f0->max_rpm) rpm = f0->max_rpm;

    double applied = 0.0;
    FanError err = sensors_fan_set_manual(-1, rpm, &applied);
    if (err == FAN_OK) {
        _manualFan = YES;
        _manualTargetRpm = applied;
    } else {
        _fanAlertText = [NSString stringWithUTF8String:sensors_fan_strerror(err)];
        _fanAlertUntil = [[NSDate date] timeIntervalSinceReferenceDate] + 4.0;
    }
    [self sampleNow];
}

- (void)onFanSliderChanged:(NSSlider *)sender {
    [self applyManualRpm:sender.doubleValue];
}

- (void)onToggleDashboardWindow:(id)sender {
    (void)sender;
    if (!_windowBuilt) {
        [self buildUI];
        _windowBuilt = YES;
    }
    if (self.window.isVisible) {
        [self.window orderOut:nil];
        if (_menubarMode) [self refreshMenuBar];
    } else {
        [self refreshViews];
        [self.window makeKeyAndOrderFront:nil];
        if ([NSApp respondsToSelector:@selector(activate)]) {
            [NSApp activate];
        }
        if (_menubarMode) [self refreshMenuBar];
    }
}

- (void)onSelectRateMenu:(NSMenuItem *)sender {
    _delaySec = (double)sender.tag / 10.0;
    if (_windowBuilt && self.rateSegment) {
        if (fabs(_delaySec - 0.5) < 0.15) self.rateSegment.selectedSegment = 0;
        else if (fabs(_delaySec - 2.0) < 0.35) self.rateSegment.selectedSegment = 2;
        else self.rateSegment.selectedSegment = 1;
    }
    [self restartSampleTimer];
    if (_menubarMode) [self refreshMenuBar];
}

- (void)onToggleMbDispCpu:(id)sender   { (void)sender; _mbShowCpu   = !_mbShowCpu;   [self refreshMenuBar]; }
- (void)onToggleMbDispTemp:(id)sender  { (void)sender; _mbShowTemp  = !_mbShowTemp;  [self refreshMenuBar]; }
- (void)onToggleMbDispPower:(id)sender { (void)sender; _mbShowPower = !_mbShowPower; [self refreshMenuBar]; }
- (void)onToggleMbDispFan:(id)sender   { (void)sender; _mbShowFan   = !_mbShowFan;   [self refreshMenuBar]; }
- (void)onToggleMbDispGpu:(id)sender   { (void)sender; _mbShowGpu   = !_mbShowGpu;   [self refreshMenuBar]; }

- (void)onFanPresetMin:(id)sender {
    (void)sender;
    if (_snap->smc.fan_count > 0) [self applyManualRpm:_snap->smc.fans[0].safe_min_rpm];
}

- (void)onFanPreset25:(id)sender {
    (void)sender;
    if (_snap->smc.fan_count > 0) {
        const FanInfo *f0 = &_snap->smc.fans[0];
        [self applyManualRpm:f0->safe_min_rpm + 0.25 * (f0->max_rpm - f0->safe_min_rpm)];
    }
}

- (void)onFanPresetMid:(id)sender {
    (void)sender;
    if (_snap->smc.fan_count > 0) {
        const FanInfo *f0 = &_snap->smc.fans[0];
        [self applyManualRpm:f0->safe_min_rpm + 0.5 * (f0->max_rpm - f0->safe_min_rpm)];
    }
}

- (void)onFanPreset75:(id)sender {
    (void)sender;
    if (_snap->smc.fan_count > 0) {
        const FanInfo *f0 = &_snap->smc.fans[0];
        [self applyManualRpm:f0->safe_min_rpm + 0.75 * (f0->max_rpm - f0->safe_min_rpm)];
    }
}

- (void)onFanPresetMax:(id)sender {
    (void)sender;
    if (_snap->smc.fan_count > 0) [self applyManualRpm:_snap->smc.fans[0].max_rpm];
}

- (void)onFanAuto:(id)sender {
    (void)sender;
    FanError err = sensors_fan_set_auto(-1);
    if (err == FAN_OK) {
        _manualFan = NO;
    } else {
        _fanAlertText = [NSString stringWithUTF8String:sensors_fan_strerror(err)];
        _fanAlertUntil = [[NSDate date] timeIntervalSinceReferenceDate] + 4.0;
    }
    [self sampleNow];
}

- (void)onBottomTabChanged:(NSSegmentedControl *)sender {
    _bottomMode = sender.selectedSegment;
    self.procScroll.hidden  = (_bottomMode != 0);
    self.thermScroll.hidden = (_bottomMode != 1);
    self.termButton.hidden  = (_bottomMode != 0);
    self.killButton.hidden  = (_bottomMode != 0);
    [self refreshViews];
}

- (void)controlTextDidChange:(NSNotification *)obj {
    if (obj.object == self.searchField) {
        const char *utf8 = [self.searchField.stringValue UTF8String];
        snprintf(_filterBuf, sizeof(_filterBuf), "%s", utf8 ? utf8 : "");
        [self refreshViews];
    }
}

- (void)signalSelectedWithSig:(int)sig label:(NSString *)sigLabel {
    NSInteger row = self.procTable.selectedRow;
    if (row < 0 || row >= _filteredProcCount) return;
    const ProcEntry *p = _filteredProcs[row];
    int32_t pid = p->pid;
    NSString *pname = [NSString stringWithUTF8String:p->name];

    NSAlert *alert = [[NSAlert alloc] init];
    alert.messageText = [NSString stringWithFormat:@"Send %@ to %@ (PID %d)?", sigLabel, pname, pid];
    alert.informativeText = (sig == SIGKILL) ? @"Force kill terminates immediately without cleanup."
                                             : @"Terminate requests a graceful exit.";
    [alert addButtonWithTitle:sigLabel];
    [alert addButtonWithTitle:@"Cancel"];
    alert.alertStyle = NSAlertStyleWarning;

    [alert beginSheetModalForWindow:self.window completionHandler:^(NSModalResponse resp) {
        if (resp == NSAlertFirstButtonReturn) {
            if (kill(pid, sig) != 0) {
                NSAlert *errAlert = [[NSAlert alloc] init];
                errAlert.messageText = [NSString stringWithFormat:@"Failed to signal PID %d", pid];
                errAlert.informativeText = @"Permission denied or process already exited.";
                [errAlert beginSheetModalForWindow:self.window completionHandler:nil];
            } else {
                [self sampleNow];
            }
        }
    }];
}

- (void)onTerminateProc:(id)sender { (void)sender; [self signalSelectedWithSig:SIGTERM label:@"SIGTERM"]; }
- (void)onKillProc:(id)sender      { (void)sender; [self signalSelectedWithSig:SIGKILL label:@"SIGKILL"]; }

/* ---------------- Table DataSource & Delegate ---------------- */

- (NSInteger)numberOfRowsInTableView:(NSTableView *)tableView {
    if (tableView == self.procTable)  return _filteredProcCount;
    if (tableView == self.thermTable) return _filteredSensorCount;
    return 0;
}

- (void)tableView:(NSTableView *)tableView sortDescriptorsDidChange:(NSArray<NSSortDescriptor *> *)oldDescriptors {
    (void)oldDescriptors;
    if (tableView != self.procTable) return;
    NSSortDescriptor *sd = tableView.sortDescriptors.firstObject;
    if (!sd) return;
    g_gui_sort_key  = (GuiSortKey)[sd.key intValue];
    g_gui_sort_desc = !sd.ascending;
    [self refreshViews];
}

- (void)tableViewSelectionDidChange:(NSNotification *)notification {
    (void)notification;
    BOOL canSignal = (_bottomMode == 0 && self.procTable.selectedRow >= 0 && self.procTable.selectedRow < _filteredProcCount);
    self.termButton.enabled = canSignal;
    self.killButton.enabled = canSignal;
}

- (NSView *)tableView:(NSTableView *)tableView viewForTableColumn:(NSTableColumn *)tableColumn row:(NSInteger)row {
    NSString *cid = tableColumn.identifier;

    if (tableView == self.thermTable) {
        if (row < 0 || row >= _filteredSensorCount) return nil;
        const SensorReading *sr = &_filteredSensors[row];
        if ([cid isEqualToString:@"tbar"]) {
            MtopBarView *bar = [tableView makeViewWithIdentifier:@"tbar" owner:self];
            if (!bar) {
                bar = [[MtopBarView alloc] initWithFrame:NSMakeRect(0, 0, 200, 10)];
                bar.identifier = @"tbar";
            }
            bar.ratio1 = sr->temp_c / 105.0;
            bar.color1 = color_for_temp(sr->temp_c);
            [bar setNeedsDisplay:YES];
            return bar;
        }
        NSTextField *tf = [tableView makeViewWithIdentifier:cid owner:self];
        if (!tf) {
            tf = make_label(@"", 12.0, NSFontWeightRegular, [NSColor labelColor], YES);
            tf.identifier = cid;
        }
        if ([cid isEqualToString:@"sensor"]) {
            tf.stringValue = [NSString stringWithUTF8String:sr->name];
            tf.textColor = [NSColor labelColor];
            tf.alignment = NSTextAlignmentLeft;
        } else {
            tf.stringValue = [NSString stringWithFormat:@"%.1f °C", sr->temp_c];
            tf.textColor = color_for_temp(sr->temp_c);
            tf.alignment = NSTextAlignmentRight;
        }
        return tf;
    }

    if (row < 0 || row >= _filteredProcCount) return nil;
    const ProcEntry *p = _filteredProcs[row];

    NSTextField *tf = [tableView makeViewWithIdentifier:cid owner:self];
    if (!tf) {
        tf = make_label(@"", 11.5, NSFontWeightRegular, [NSColor labelColor], YES);
        tf.identifier = cid;
    }

    NSColor *rowColor = [NSColor labelColor];
    if (p->cpu_pct >= 50.0) rowColor = color_red();
    else if (p->cpu_pct >= 15.0) rowColor = color_amber();

    if ([cid isEqualToString:@"pid"]) {
        tf.stringValue = [NSString stringWithFormat:@"%d", p->pid];
        tf.alignment = NSTextAlignmentRight;
        tf.textColor = color_muted();
    } else if ([cid isEqualToString:@"user"]) {
        tf.stringValue = [NSString stringWithUTF8String:p->user];
        tf.alignment = NSTextAlignmentLeft;
        tf.textColor = [NSColor secondaryLabelColor];
    } else if ([cid isEqualToString:@"st"]) {
        tf.stringValue = [NSString stringWithFormat:@"%c", p->state];
        tf.alignment = NSTextAlignmentCenter;
        tf.textColor = (p->state == 'R') ? color_green() : color_muted();
    } else if ([cid isEqualToString:@"thr"]) {
        tf.stringValue = [NSString stringWithFormat:@"%d", p->threads];
        tf.alignment = NSTextAlignmentRight;
        tf.textColor = color_muted();
    } else if ([cid isEqualToString:@"cpu"]) {
        tf.stringValue = [NSString stringWithFormat:@"%.1f", p->cpu_pct];
        tf.alignment = NSTextAlignmentRight;
        tf.textColor = rowColor;
    } else if ([cid isEqualToString:@"mem"]) {
        tf.stringValue = [NSString stringWithFormat:@"%.1f", p->mem_pct];
        tf.alignment = NSTextAlignmentRight;
        tf.textColor = [NSColor labelColor];
    } else if ([cid isEqualToString:@"rss"]) {
        tf.stringValue = fmt_bytes_str(p->rss_bytes);
        tf.alignment = NSTextAlignmentRight;
        tf.textColor = [NSColor labelColor];
    } else if ([cid isEqualToString:@"time"]) {
        tf.stringValue = fmt_cputime_str(p->total_time_ns);
        tf.alignment = NSTextAlignmentRight;
        tf.textColor = color_muted();
    } else {
        tf.stringValue = [NSString stringWithUTF8String:p->cmd];
        tf.alignment = NSTextAlignmentLeft;
        tf.textColor = rowColor;
    }
    return tf;
}

/* ---------------- App Lifecycle ---------------- */

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    [self setupMenuBar];
    if (_menubarMode) {
        [self setupMenuBarItem];
    } else {
        [self buildUI];
        _windowBuilt = YES;
    }

    sensors_sample(_snap, 0.25);
    sysinfo_sample(_snap, 0.25);
    [self refreshViews];

    [self restartSampleTimer];
    self.signalTimer = [NSTimer timerWithTimeInterval:0.15
                                              target:self
                                            selector:@selector(onSignalTimer:)
                                            userInfo:nil
                                             repeats:YES];
    [[NSRunLoop mainRunLoop] addTimer:self.signalTimer forMode:NSRunLoopCommonModes];

    if (!_menubarMode) {
        [self.window makeKeyAndOrderFront:nil];
        if ([NSApp respondsToSelector:@selector(activate)]) {
            [NSApp activate];
        }
    }
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    if (_menubarMode) {
        [sender orderOut:nil];
        [self refreshMenuBar];
        return NO;
    }
    return YES;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return !_menubarMode;
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    [self.sampleTimer invalidate];
    [self.signalTimer invalidate];
    if (self.statusItem) {
        [[NSStatusBar systemStatusBar] removeStatusItem:self.statusItem];
        self.statusItem = nil;
    }
    if (_manualFan) {
        sensors_fan_set_auto(-1);
        _manualFan = NO;
    }
}

@end

int gui_run(SystemSnapshot *snap, double delay_sec) {
    if (!snap) return -1;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        MtopAppDelegate *delegate = [[MtopAppDelegate alloc] initWithSnapshot:snap delay:delay_sec menubarMode:NO];
        [app setDelegate:delegate];
        [app run];
    }
    return 0;
}

int menubar_run(SystemSnapshot *snap, double delay_sec) {
    if (!snap) return -1;
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        MtopAppDelegate *delegate = [[MtopAppDelegate alloc] initWithSnapshot:snap delay:delay_sec menubarMode:YES];
        [app setDelegate:delegate];
        [app run];
    }
    return 0;
}
