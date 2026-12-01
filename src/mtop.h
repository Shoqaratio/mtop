#ifndef MTOP_H
#define MTOP_H

#include <stdint.h>
#include <stdbool.h>
#include <signal.h>

#define MTOP_VERSION "1.3.0"

#define MAX_CORES    128
#define MAX_CLUSTERS 8
#define MAX_SENSORS  128
#define MAX_PROCS    4096
#define MAX_FANS     4
#define HIST_LEN     60

typedef enum {
    TIER_SUPER = 0,
    TIER_PERF,
    TIER_EFF,
    TIER_GENERIC
} CoreTier;

typedef struct {
    char     label[24];
    CoreTier tier;
    double   active_pct;
    double   freq_mhz;
    double   max_mhz;
} CoreMetric;

typedef struct {
    char     name[24];
    CoreTier tier;
    int      core_count;
    double   active_pct;
    double   freq_mhz;
    double   min_mhz;
    double   max_mhz;
} ClusterMetric;

typedef struct {
    bool   available;
    double active_pct;
    double freq_mhz;
    double max_mhz;
    double power_w;
} GpuMetric;

typedef struct {
    char   name[64];
    double temp_c;
} SensorReading;

typedef struct {
    bool          available;
    double        soc_avg_c;
    double        soc_max_c;
    double        soc_min_c;
    double        board_avg_c;
    double        nand_c;
    int           sensor_count;
    SensorReading sensors[MAX_SENSORS];
} ThermalMetric;

typedef enum {
    FAN_OK = 0,
    FAN_ERR_NO_SMC,
    FAN_ERR_NO_FANS,
    FAN_ERR_PERM,
    FAN_ERR_RANGE,
    FAN_ERR_IO
} FanError;

typedef struct {
    double rpm;
    double min_rpm;
    double max_rpm;
    double safe_min_rpm;
    double target_rpm;
    int    mode; /* 0 = Auto, 1 = Manual, 3 = System */
    bool   is_percent;
} FanInfo;

typedef struct {
    bool    has_fan;
    double  fan_rpm;
    double  fan_min_rpm;
    double  fan_max_rpm;
    int     fan_count;
    FanInfo fans[MAX_FANS];
    bool    has_power;
    double  sys_power_w;
    double  dc_in_w;
} SmcMetric;

typedef struct {
    double user_pct;
    double sys_pct;
    double idle_pct;
    double total_pct;
    int    mach_core_count;
    double mach_core_pct[MAX_CORES];
    double mach_core_user[MAX_CORES];
    double mach_core_sys[MAX_CORES];
} CpuOverall;

typedef struct {
    uint64_t total_bytes;
    uint64_t used_bytes;
    uint64_t app_bytes;
    uint64_t wired_bytes;
    uint64_t compressed_bytes;
    uint64_t cached_bytes;
    uint64_t free_bytes;
    uint64_t swap_total_bytes;
    uint64_t swap_used_bytes;
} MemMetric;

typedef struct {
    double net_rx_bps;
    double net_tx_bps;
    double disk_read_bps;
    double disk_write_bps;
} IoMetric;

typedef struct {
    int32_t  pid;
    uint32_t uid;
    char     user[32];
    char     state;
    int32_t  threads;
    double   cpu_pct;
    double   mem_pct;
    uint64_t rss_bytes;
    uint64_t total_time_ns;
    char     name[64];
    char     cmd[256];
} ProcEntry;

typedef struct {
    double vals[HIST_LEN];
    int    count;
    int    head;
} RingBuf;

typedef struct {
    char          hostname[128];
    char          chip_name[128];
    char          hw_model[64];
    char          os_version[64];
    uint64_t      uptime_sec;
    double        loadavg[3];
    int           total_procs;
    int           running_procs;

    CpuOverall    cpu;
    int           core_count;
    CoreMetric    cores[MAX_CORES];
    int           cluster_count;
    ClusterMetric clusters[MAX_CLUSTERS];

    GpuMetric     gpu;
    ThermalMetric thermal;
    SmcMetric     smc;
    MemMetric     mem;
    IoMetric      io;

    int           proc_count;
    ProcEntry     procs[MAX_PROCS];

    RingBuf       hist_cpu;
    RingBuf       hist_gpu;
    RingBuf       hist_temp;
    RingBuf       hist_power;
} SystemSnapshot;

extern volatile sig_atomic_t g_stop;

/* sensors.c */
int         sensors_init(void);
void        sensors_sample(SystemSnapshot *snap, double dt_sec);
void        sensors_cleanup(void);
int         sensors_fan_get_count(void);
bool        sensors_fan_get_info(int fan_idx, FanInfo *out);
FanError    sensors_fan_set_manual(int fan_idx, double target_rpm, double *applied_rpm);
FanError    sensors_fan_set_auto(int fan_idx);
bool        sensors_fan_is_manual_override_active(void);
void        sensors_fan_set_persist(bool persist);
const char *sensors_fan_strerror(FanError err);

/* sysinfo.c */
int  sysinfo_init(SystemSnapshot *snap);
void sysinfo_sample(SystemSnapshot *snap, double dt_sec);
void sysinfo_cleanup(void);

/* ui.c */
int  ui_run(SystemSnapshot *snap, double delay_sec);
void ui_print_once(const SystemSnapshot *snap);

/* gui.m */
int  gui_run(SystemSnapshot *snap, double delay_sec);
int  menubar_run(SystemSnapshot *snap, double delay_sec);

#endif /* MTOP_H */
