#include "mtop.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <ctype.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* ---------------- Dynamic IOReport & IOHID symbols ---------------- */

typedef void *IOReportSubscriptionRef;
typedef void *IOHIDEventSystemClientRef;
typedef void *IOHIDServiceClientRef;
typedef void *IOHIDEventRef;

static void *g_ioreport_dl = NULL;
static void *g_iokit_dl    = NULL;

static CFMutableDictionaryRef (*fn_IOReportCopyChannelsInGroup)(CFStringRef, CFStringRef, uint64_t, uint64_t, uint64_t) = NULL;
static void (*fn_IOReportMergeChannels)(CFMutableDictionaryRef, CFDictionaryRef, CFTypeRef) = NULL;
static IOReportSubscriptionRef (*fn_IOReportCreateSubscription)(void *, CFMutableDictionaryRef, CFMutableDictionaryRef *, uint64_t, CFTypeRef) = NULL;
static CFDictionaryRef (*fn_IOReportCreateSamples)(IOReportSubscriptionRef, CFMutableDictionaryRef, CFTypeRef) = NULL;
static CFDictionaryRef (*fn_IOReportCreateSamplesDelta)(CFDictionaryRef, CFDictionaryRef, CFTypeRef) = NULL;
static CFStringRef (*fn_IOReportChannelGetGroup)(CFDictionaryRef) = NULL;
static CFStringRef (*fn_IOReportChannelGetSubGroup)(CFDictionaryRef) = NULL;
static CFStringRef (*fn_IOReportChannelGetChannelName)(CFDictionaryRef) = NULL;
static CFStringRef (*fn_IOReportChannelGetUnitLabel)(CFDictionaryRef) = NULL;
static int32_t (*fn_IOReportStateGetCount)(CFDictionaryRef) = NULL;
static CFStringRef (*fn_IOReportStateGetNameForIndex)(CFDictionaryRef, int32_t) = NULL;
static int64_t (*fn_IOReportStateGetResidency)(CFDictionaryRef, int32_t) = NULL;
static int64_t (*fn_IOReportSimpleGetIntegerValue)(CFDictionaryRef, int32_t) = NULL;

static IOHIDEventSystemClientRef (*fn_IOHIDEventSystemClientCreate)(CFAllocatorRef) = NULL;
static void (*fn_IOHIDEventSystemClientSetMatching)(IOHIDEventSystemClientRef, CFDictionaryRef) = NULL;
static CFArrayRef (*fn_IOHIDEventSystemClientCopyServices)(IOHIDEventSystemClientRef) = NULL;
static CFTypeRef (*fn_IOHIDServiceClientCopyProperty)(IOHIDServiceClientRef, CFStringRef) = NULL;
static IOHIDEventRef (*fn_IOHIDServiceClientCopyEvent)(IOHIDServiceClientRef, int64_t, int32_t, int64_t) = NULL;
static double (*fn_IOHIDEventGetFloatValue)(IOHIDEventRef, uint32_t) = NULL;

/* ---------------- DVFS Frequency Tables ---------------- */

#define MAX_DVFS_STATES 64

static double g_e_freqs[MAX_DVFS_STATES];
static int    g_e_freq_count = 0;

static double g_p_freqs[MAX_DVFS_STATES];
static int    g_p_freq_count = 0;

static double g_gpu_freqs[MAX_DVFS_STATES];
static int    g_gpu_freq_count = 0;

/* ---------------- IOReport & IOHID state ---------------- */

static IOReportSubscriptionRef g_ior_sub     = NULL;
static CFMutableDictionaryRef  g_ior_sub_ch  = NULL;
static CFDictionaryRef         g_ior_prev    = NULL;
static bool                    g_ior_ready   = false;

static IOHIDEventSystemClientRef g_hid_client   = NULL;
static CFArrayRef                g_hid_services = NULL;
static bool                      g_hid_ready    = false;

/* ---------------- AppleSMC definitions ---------------- */

typedef struct {
    uint32_t dataSize;
    uint32_t dataType;
    uint8_t  dataAttributes;
} SMCKeyInfoData_t;

typedef struct {
    uint32_t         key;
    uint8_t          vers[6];
    uint8_t          pLimitData[16];
    SMCKeyInfoData_t keyInfo;
    uint8_t          result;
    uint8_t          status;
    uint8_t          data8;
    uint32_t         data32;
    uint8_t          bytes[32];
} SMCKeyData_t;

static io_connect_t g_smc_conn  = 0;
static bool         g_smc_ready = false;

static FanInfo      g_cached_fans[MAX_FANS];
static int          g_cached_fan_count = 0;
static bool         g_fan_manual_active = false;
static double       g_fan_manual_target[MAX_FANS];
static bool         g_fan_used_ftst = false;
static bool         g_fan_persist = false;

/* ---------------- Helpers ---------------- */

static bool cfstr_to_cstr(CFStringRef s, char *buf, size_t sz) {
    if (!s || !buf || sz == 0) {
        if (buf && sz > 0) buf[0] = '\0';
        return false;
    }
    if (CFStringGetCString(s, buf, (CFIndex)sz, kCFStringEncodingUTF8)) {
        return true;
    }
    buf[0] = '\0';
    return false;
}

static bool strcasestr_exists(const char *haystack, const char *needle) {
    if (!haystack || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

static void decode_voltage_states(CFDataRef data, double *out_freqs, int *out_count, bool skip_zero) {
    *out_count = 0;
    if (!data || CFGetTypeID(data) != CFDataGetTypeID()) return;
    CFIndex len = CFDataGetLength(data);
    const uint8_t *bytes = CFDataGetBytePtr(data);
    if (!bytes || len < 8) return;

    int count = 0;
    for (CFIndex off = 0; off + 8 <= len && count < MAX_DVFS_STATES; off += 8) {
        uint32_t raw = (uint32_t)bytes[off] |
                       ((uint32_t)bytes[off + 1] << 8) |
                       ((uint32_t)bytes[off + 2] << 16) |
                       ((uint32_t)bytes[off + 3] << 24);
        double mhz = 0.0;
        if (raw == 0) {
            if (skip_zero) continue;
            mhz = 0.0;
        } else if (raw < 1000000U) {
            /* Q16 ns/cycle encoding used on newer Apple Silicon CPU DVFS tables */
            mhz = (double)llround(65536000.0 / (double)raw);
        } else {
            mhz = (double)llround((double)raw / 1000000.0);
        }
        out_freqs[count++] = mhz;
    }
    *out_count = count;
}

static void load_dvfs_tables(void) {
    CFMutableDictionaryRef matching = IOServiceMatching("AppleARMIODevice");
    if (!matching) return;

    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, matching, &iter) != KERN_SUCCESS) {
        return;
    }

    io_service_t svc;
    while ((svc = IOIteratorNext(iter)) != 0) {
        CFTypeRef v1 = IORegistryEntryCreateCFProperty(svc, CFSTR("voltage-states1"), kCFAllocatorDefault, 0);
        CFTypeRef v5 = IORegistryEntryCreateCFProperty(svc, CFSTR("voltage-states5"), kCFAllocatorDefault, 0);
        CFTypeRef v9 = IORegistryEntryCreateCFProperty(svc, CFSTR("voltage-states9"), kCFAllocatorDefault, 0);

        if (v1 && CFGetTypeID(v1) == CFDataGetTypeID() && g_e_freq_count == 0) {
            double tmp[MAX_DVFS_STATES];
            int n = 0;
            decode_voltage_states((CFDataRef)v1, tmp, &n, true);
            if (n > 0) {
                memcpy(g_e_freqs, tmp, (size_t)n * sizeof(double));
                g_e_freq_count = n;
            }
        }
        if (v5 && CFGetTypeID(v5) == CFDataGetTypeID() && g_p_freq_count == 0) {
            double tmp[MAX_DVFS_STATES];
            int n = 0;
            decode_voltage_states((CFDataRef)v5, tmp, &n, true);
            if (n > 0) {
                memcpy(g_p_freqs, tmp, (size_t)n * sizeof(double));
                g_p_freq_count = n;
            }
        }
        if (v9 && CFGetTypeID(v9) == CFDataGetTypeID() && g_gpu_freq_count == 0) {
            double tmp[MAX_DVFS_STATES];
            int n = 0;
            decode_voltage_states((CFDataRef)v9, tmp, &n, true);
            if (n > 0) {
                memcpy(g_gpu_freqs, tmp, (size_t)n * sizeof(double));
                g_gpu_freq_count = n;
            }
        }

        if (v1) CFRelease(v1);
        if (v5) CFRelease(v5);
        if (v9) CFRelease(v9);
        IOObjectRelease(svc);

        if (g_e_freq_count > 0 && g_p_freq_count > 0 && g_gpu_freq_count > 0) {
            break;
        }
    }
    IOObjectRelease(iter);
}

static bool init_ioreport(void) {
    g_ioreport_dl = dlopen("/usr/lib/libIOReport.dylib", RTLD_LAZY);
    if (!g_ioreport_dl) return false;

    fn_IOReportCopyChannelsInGroup = dlsym(g_ioreport_dl, "IOReportCopyChannelsInGroup");
    fn_IOReportMergeChannels         = dlsym(g_ioreport_dl, "IOReportMergeChannels");
    fn_IOReportCreateSubscription    = dlsym(g_ioreport_dl, "IOReportCreateSubscription");
    fn_IOReportCreateSamples         = dlsym(g_ioreport_dl, "IOReportCreateSamples");
    fn_IOReportCreateSamplesDelta    = dlsym(g_ioreport_dl, "IOReportCreateSamplesDelta");
    fn_IOReportChannelGetGroup       = dlsym(g_ioreport_dl, "IOReportChannelGetGroup");
    fn_IOReportChannelGetSubGroup    = dlsym(g_ioreport_dl, "IOReportChannelGetSubGroup");
    fn_IOReportChannelGetChannelName = dlsym(g_ioreport_dl, "IOReportChannelGetChannelName");
    fn_IOReportChannelGetUnitLabel   = dlsym(g_ioreport_dl, "IOReportChannelGetUnitLabel");
    fn_IOReportStateGetCount         = dlsym(g_ioreport_dl, "IOReportStateGetCount");
    fn_IOReportStateGetNameForIndex  = dlsym(g_ioreport_dl, "IOReportStateGetNameForIndex");
    fn_IOReportStateGetResidency     = dlsym(g_ioreport_dl, "IOReportStateGetResidency");
    fn_IOReportSimpleGetIntegerValue = dlsym(g_ioreport_dl, "IOReportSimpleGetIntegerValue");

    if (!fn_IOReportCopyChannelsInGroup || !fn_IOReportMergeChannels ||
        !fn_IOReportCreateSubscription || !fn_IOReportCreateSamples ||
        !fn_IOReportCreateSamplesDelta || !fn_IOReportChannelGetSubGroup ||
        !fn_IOReportChannelGetChannelName || !fn_IOReportStateGetCount ||
        !fn_IOReportStateGetNameForIndex || !fn_IOReportStateGetResidency) {
        return false;
    }

    CFMutableDictionaryRef ch_cpu = fn_IOReportCopyChannelsInGroup(CFSTR("CPU Stats"), NULL, 0, 0, 0);
    CFMutableDictionaryRef ch_gpu = fn_IOReportCopyChannelsInGroup(CFSTR("GPU Stats"), NULL, 0, 0, 0);
    CFMutableDictionaryRef ch_pwr = fn_IOReportCopyChannelsInGroup(CFSTR("Energy Model"), NULL, 0, 0, 0);

    CFMutableDictionaryRef merged = ch_cpu ? ch_cpu : (ch_gpu ? ch_gpu : ch_pwr);
    if (!merged) return false;

    if (ch_gpu && merged != ch_gpu) {
        fn_IOReportMergeChannels(merged, ch_gpu, NULL);
        CFRelease(ch_gpu);
    }
    if (ch_pwr && merged != ch_pwr) {
        fn_IOReportMergeChannels(merged, ch_pwr, NULL);
        CFRelease(ch_pwr);
    }

    g_ior_sub = fn_IOReportCreateSubscription(NULL, merged, &g_ior_sub_ch, 0, NULL);
    CFRelease(merged);

    if (!g_ior_sub || !g_ior_sub_ch) return false;

    g_ior_prev = fn_IOReportCreateSamples(g_ior_sub, g_ior_sub_ch, NULL);
    if (!g_ior_prev) return false;

    g_ior_ready = true;
    return true;
}

static bool init_iohid_thermal(void) {
    g_iokit_dl = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
    if (!g_iokit_dl) return false;

    fn_IOHIDEventSystemClientCreate       = dlsym(g_iokit_dl, "IOHIDEventSystemClientCreate");
    fn_IOHIDEventSystemClientSetMatching  = dlsym(g_iokit_dl, "IOHIDEventSystemClientSetMatching");
    fn_IOHIDEventSystemClientCopyServices = dlsym(g_iokit_dl, "IOHIDEventSystemClientCopyServices");
    fn_IOHIDServiceClientCopyProperty     = dlsym(g_iokit_dl, "IOHIDServiceClientCopyProperty");
    fn_IOHIDServiceClientCopyEvent        = dlsym(g_iokit_dl, "IOHIDServiceClientCopyEvent");
    fn_IOHIDEventGetFloatValue            = dlsym(g_iokit_dl, "IOHIDEventGetFloatValue");

    if (!fn_IOHIDEventSystemClientCreate || !fn_IOHIDEventSystemClientSetMatching ||
        !fn_IOHIDEventSystemClientCopyServices || !fn_IOHIDServiceClientCopyProperty ||
        !fn_IOHIDServiceClientCopyEvent || !fn_IOHIDEventGetFloatValue) {
        return false;
    }

    g_hid_client = fn_IOHIDEventSystemClientCreate(kCFAllocatorDefault);
    if (!g_hid_client) return false;

    int32_t page = 0xff00;
    int32_t usage = 5;
    CFNumberRef cf_page  = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &page);
    CFNumberRef cf_usage = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &usage);
    const void *keys[2]  = { CFSTR("PrimaryUsagePage"), CFSTR("PrimaryUsage") };
    const void *vals[2]  = { cf_page, cf_usage };
    CFDictionaryRef matching = CFDictionaryCreate(
        kCFAllocatorDefault, keys, vals, 2,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

    fn_IOHIDEventSystemClientSetMatching(g_hid_client, matching);
    g_hid_services = fn_IOHIDEventSystemClientCopyServices(g_hid_client);

    CFRelease(matching);
    CFRelease(cf_page);
    CFRelease(cf_usage);

    g_hid_ready = (g_hid_services != NULL && CFArrayGetCount(g_hid_services) > 0);
    return g_hid_ready;
}

static bool init_smc(void) {
    CFMutableDictionaryRef matching = IOServiceMatching("AppleSMC");
    if (!matching) return false;

    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (!svc) return false;

    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &g_smc_conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || g_smc_conn == 0) {
        g_smc_conn = 0;
        return false;
    }
    g_smc_ready = true;
    return true;
}

static uint32_t smc_fourcc(const char *s) {
    return ((uint32_t)(uint8_t)s[0] << 24) |
           ((uint32_t)(uint8_t)s[1] << 16) |
           ((uint32_t)(uint8_t)s[2] << 8)  |
           ((uint32_t)(uint8_t)s[3]);
}

static bool smc_read_float(io_connect_t conn, const char *key, double *out_val) {
    if (!conn || !key || strlen(key) != 4 || !out_val) return false;

    SMCKeyData_t in;
    SMCKeyData_t out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));

    in.key = smc_fourcc(key);
    in.data8 = 9; /* SMC_CMD_READ_KEYINFO */
    size_t out_sz = sizeof(out);
    kern_return_t kr = IOConnectCallStructMethod(conn, 2, &in, sizeof(in), &out, &out_sz);
    if (kr != KERN_SUCCESS || out.result != 0 || out.keyInfo.dataSize == 0 || out.keyInfo.dataSize > 32) {
        return false;
    }

    uint32_t dtype = out.keyInfo.dataType;
    uint32_t dsize = out.keyInfo.dataSize;

    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.key = smc_fourcc(key);
    in.keyInfo.dataSize = dsize;
    in.data8 = 5; /* SMC_CMD_READ_BYTES */
    out_sz = sizeof(out);
    kr = IOConnectCallStructMethod(conn, 2, &in, sizeof(in), &out, &out_sz);
    if (kr != KERN_SUCCESS || out.result != 0) {
        return false;
    }

    if (dtype == smc_fourcc("flt ") && dsize == 4) {
        float f = 0.0f;
        memcpy(&f, out.bytes, 4);
        if (isnan(f) || isinf(f)) return false;
        *out_val = (double)f;
        return true;
    }
    if (dtype == smc_fourcc("fpe2") && dsize == 2) {
        uint16_t v = ((uint16_t)out.bytes[0] << 8) | (uint16_t)out.bytes[1];
        *out_val = (double)v / 4.0;
        return true;
    }
    if (dtype == smc_fourcc("ui8 ") && dsize == 1) {
        *out_val = (double)out.bytes[0];
        return true;
    }
    if (dtype == smc_fourcc("ui16") && dsize == 2) {
        uint16_t v = ((uint16_t)out.bytes[0] << 8) | (uint16_t)out.bytes[1];
        *out_val = (double)v;
        return true;
    }
    if (dtype == smc_fourcc("sp78") && dsize == 2) {
        int16_t v = (int16_t)(((uint16_t)out.bytes[0] << 8) | (uint16_t)out.bytes[1]);
        *out_val = (double)v / 256.0;
        return true;
    }
    return false;
}

static bool smc_key_exists(io_connect_t conn, const char *key) {
    if (!conn || !key || strlen(key) != 4) return false;
    SMCKeyData_t in;
    SMCKeyData_t out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.key = smc_fourcc(key);
    in.data8 = 9; /* SMC_CMD_READ_KEYINFO */
    size_t out_sz = sizeof(out);
    kern_return_t kr = IOConnectCallStructMethod(conn, 2, &in, sizeof(in), &out, &out_sz);
    return kr == KERN_SUCCESS && out.result == 0 && out.keyInfo.dataSize > 0;
}

static bool smc_write_value(io_connect_t conn, const char *key, double val, FanError *err_out) {
    if (!conn || !key || strlen(key) != 4) {
        if (err_out) *err_out = FAN_ERR_NO_SMC;
        return false;
    }
    if (geteuid() != 0) {
        if (err_out) *err_out = FAN_ERR_PERM;
        return false;
    }

    SMCKeyData_t in;
    SMCKeyData_t out;
    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));

    in.key = smc_fourcc(key);
    in.data8 = 9; /* SMC_CMD_READ_KEYINFO */
    size_t out_sz = sizeof(out);
    kern_return_t kr = IOConnectCallStructMethod(conn, 2, &in, sizeof(in), &out, &out_sz);
    if (kr == kIOReturnNotPrivileged) {
        if (err_out) *err_out = FAN_ERR_PERM;
        return false;
    }
    if (kr != KERN_SUCCESS || out.result != 0 || out.keyInfo.dataSize == 0 || out.keyInfo.dataSize > 32) {
        if (err_out) *err_out = FAN_ERR_IO;
        return false;
    }

    uint32_t dtype = out.keyInfo.dataType;
    uint32_t dsize = out.keyInfo.dataSize;

    memset(&in, 0, sizeof(in));
    memset(&out, 0, sizeof(out));
    in.key = smc_fourcc(key);
    in.keyInfo.dataSize = dsize;
    in.data8 = 6; /* SMC_CMD_WRITE_BYTES */

    if (dtype == smc_fourcc("flt ") && dsize == 4) {
        float f = (float)val;
        memcpy(in.bytes, &f, 4);
    } else if (dtype == smc_fourcc("fpe2") && dsize == 2) {
        long raw = llround(val * 4.0);
        if (raw < 0) raw = 0;
        if (raw > 65535) raw = 65535;
        in.bytes[0] = (uint8_t)((raw >> 8) & 0xff);
        in.bytes[1] = (uint8_t)(raw & 0xff);
    } else if (dtype == smc_fourcc("ui8 ") && dsize == 1) {
        long raw = llround(val);
        if (raw < 0) raw = 0;
        if (raw > 255) raw = 255;
        in.bytes[0] = (uint8_t)raw;
    } else if (dtype == smc_fourcc("ui16") && dsize == 2) {
        long raw = llround(val);
        if (raw < 0) raw = 0;
        if (raw > 65535) raw = 65535;
        in.bytes[0] = (uint8_t)((raw >> 8) & 0xff);
        in.bytes[1] = (uint8_t)(raw & 0xff);
    } else {
        if (err_out) *err_out = FAN_ERR_IO;
        return false;
    }

    out_sz = sizeof(out);
    kr = IOConnectCallStructMethod(conn, 2, &in, sizeof(in), &out, &out_sz);
    if (kr == kIOReturnNotPrivileged) {
        if (err_out) *err_out = FAN_ERR_PERM;
        return false;
    }
    if (kr != KERN_SUCCESS || out.result != 0) {
        if (err_out) *err_out = FAN_ERR_IO;
        return false;
    }
    if (err_out) *err_out = FAN_OK;
    return true;
}

static bool is_idle_state(const char *name) {
    if (!name || !*name) return true;
    return strcmp(name, "IDLE") == 0 ||
           strcmp(name, "DOWN") == 0 ||
           strcmp(name, "OFF") == 0 ||
           strcmp(name, "NON_IDLE") == 0;
}

static int parse_trailing_int(const char *s) {
    if (!s) return 0;
    size_t len = strlen(s);
    while (len > 0 && isdigit((unsigned char)s[len - 1])) {
        len--;
    }
    if (s[len] == '\0') return 0;
    return atoi(s + len);
}

typedef struct {
    char     name[32];
    CoreTier tier;
    int      idx;
    double   active_pct;
    double   freq_mhz;
    double   max_mhz;
} RawCoreSample;

static int cmp_raw_core(const void *a, const void *b) {
    const RawCoreSample *ca = (const RawCoreSample *)a;
    const RawCoreSample *cb = (const RawCoreSample *)b;
    if (ca->tier != cb->tier) return (int)ca->tier - (int)cb->tier;
    if (ca->idx != cb->idx) return ca->idx - cb->idx;
    return strcmp(ca->name, cb->name);
}

static int cmp_sensor_desc(const void *a, const void *b) {
    const SensorReading *sa = (const SensorReading *)a;
    const SensorReading *sb = (const SensorReading *)b;
    if (sb->temp_c > sa->temp_c) return 1;
    if (sb->temp_c < sa->temp_c) return -1;
    return strcmp(sa->name, sb->name);
}

static void sample_ioreport(SystemSnapshot *snap, double dt_sec) {
    snap->core_count = 0;
    snap->cluster_count = 0;
    memset(&snap->gpu, 0, sizeof(snap->gpu));

    if (!g_ior_ready || !g_ior_prev) return;

    CFDictionaryRef curr = fn_IOReportCreateSamples(g_ior_sub, g_ior_sub_ch, NULL);
    if (!curr) return;

    CFDictionaryRef delta = fn_IOReportCreateSamplesDelta(g_ior_prev, curr, NULL);
    CFRelease(g_ior_prev);
    g_ior_prev = curr;
    if (!delta) return;

    CFArrayRef channels = CFDictionaryGetValue(delta, CFSTR("IOReportChannels"));
    if (!channels || CFGetTypeID(channels) != CFArrayGetTypeID()) {
        CFRelease(delta);
        return;
    }

    CFIndex n = CFArrayGetCount(channels);

    /* First pass: detect if MCPU channels exist (3-tier chips like Apple M6) */
    bool has_mcpu = false;
    bool has_scpu = false;
    for (CFIndex i = 0; i < n; i++) {
        CFDictionaryRef item = CFArrayGetValueAtIndex(channels, i);
        char sg[64], cn[64];
        cfstr_to_cstr(fn_IOReportChannelGetSubGroup(item), sg, sizeof(sg));
        if (strcmp(sg, "CPU Core Performance States") == 0) {
            cfstr_to_cstr(fn_IOReportChannelGetChannelName(item), cn, sizeof(cn));
            if (strstr(cn, "MCPU") != NULL) has_mcpu = true;
            if (strstr(cn, "SCPU") != NULL) has_scpu = true;
        }
    }

    RawCoreSample raw_cores[MAX_CORES];
    int raw_count = 0;

    for (CFIndex i = 0; i < n; i++) {
        CFDictionaryRef item = CFArrayGetValueAtIndex(channels, i);
        char grp[64], sg[64], cn[64], unit[32];
        grp[0] = sg[0] = cn[0] = unit[0] = '\0';
        if (fn_IOReportChannelGetGroup) {
            cfstr_to_cstr(fn_IOReportChannelGetGroup(item), grp, sizeof(grp));
        }
        cfstr_to_cstr(fn_IOReportChannelGetSubGroup(item), sg, sizeof(sg));
        cfstr_to_cstr(fn_IOReportChannelGetChannelName(item), cn, sizeof(cn));
        if (fn_IOReportChannelGetUnitLabel) {
            cfstr_to_cstr(fn_IOReportChannelGetUnitLabel(item), unit, sizeof(unit));
        }

        if (strcmp(sg, "CPU Core Performance States") == 0) {
            bool is_eff   = (strstr(cn, "ECPU") != NULL);
            bool is_super = (strstr(cn, "SCPU") != NULL) || (has_mcpu && strstr(cn, "PCPU") != NULL);
            bool is_perf  = (strstr(cn, "MCPU") != NULL) || (!has_mcpu && strstr(cn, "PCPU") != NULL);
            if (!is_eff && !is_super && !is_perf) {
                /* Fallback for unknown core names */
                if (!has_scpu && !has_mcpu && strstr(cn, "CPU") == NULL) continue;
            }

            const double *freqs = is_eff ? g_e_freqs : g_p_freqs;
            int freq_cnt        = is_eff ? g_e_freq_count : g_p_freq_count;

            int32_t sc = fn_IOReportStateGetCount(item);
            double total_res  = 0.0;
            double active_res = 0.0;
            double freq_sum   = 0.0;
            int active_idx    = 0;

            for (int32_t j = 0; j < sc; j++) {
                char st[32];
                cfstr_to_cstr(fn_IOReportStateGetNameForIndex(item, j), st, sizeof(st));
                int64_t r = fn_IOReportStateGetResidency(item, j);
                if (r < 0) r = 0;
                total_res += (double)r;
                if (is_idle_state(st)) continue;

                double f = 0.0;
                if (freq_cnt > 0) {
                    int fi = active_idx < freq_cnt ? active_idx : (freq_cnt - 1);
                    f = freqs[fi];
                }
                active_res += (double)r;
                freq_sum   += (double)r * f;
                active_idx++;
            }

            if (raw_count < MAX_CORES) {
                RawCoreSample *rc = &raw_cores[raw_count++];
                memset(rc, 0, sizeof(*rc));
                snprintf(rc->name, sizeof(rc->name), "%s", cn);
                if (is_super) rc->tier = TIER_SUPER;
                else if (is_perf) rc->tier = TIER_PERF;
                else if (is_eff) rc->tier = TIER_EFF;
                else rc->tier = TIER_GENERIC;
                rc->idx        = parse_trailing_int(cn);
                rc->active_pct = (total_res > 0.0) ? (100.0 * active_res / total_res) : 0.0;
                rc->freq_mhz   = (active_res > 0.0) ? (freq_sum / active_res) : 0.0;
                rc->max_mhz    = (freq_cnt > 0) ? freqs[freq_cnt - 1] : 0.0;
            }
        } else if (strcmp(sg, "GPU Performance States") == 0 && strcmp(cn, "GPUPH") == 0) {
            int32_t sc = fn_IOReportStateGetCount(item);
            double total_res  = 0.0;
            double active_res = 0.0;
            double freq_sum   = 0.0;
            int active_idx    = 0;

            for (int32_t j = 0; j < sc; j++) {
                char st[32];
                cfstr_to_cstr(fn_IOReportStateGetNameForIndex(item, j), st, sizeof(st));
                int64_t r = fn_IOReportStateGetResidency(item, j);
                if (r < 0) r = 0;
                total_res += (double)r;
                if (is_idle_state(st)) continue;

                double f = 0.0;
                if (g_gpu_freq_count > 0) {
                    int fi = active_idx < g_gpu_freq_count ? active_idx : (g_gpu_freq_count - 1);
                    f = g_gpu_freqs[fi];
                }
                active_res += (double)r;
                freq_sum   += (double)r * f;
                active_idx++;
            }

            snap->gpu.available  = true;
            snap->gpu.active_pct = (total_res > 0.0) ? (100.0 * active_res / total_res) : 0.0;
            snap->gpu.freq_mhz   = (active_res > 0.0) ? (freq_sum / active_res) : 0.0;
            snap->gpu.max_mhz    = (g_gpu_freq_count > 0) ? g_gpu_freqs[g_gpu_freq_count - 1] : 0.0;
        } else if (strcmp(grp, "Energy Model") == 0 && strcmp(cn, "GPU Energy") == 0 &&
                   fn_IOReportSimpleGetIntegerValue && dt_sec > 0.0) {
            int64_t val = fn_IOReportSimpleGetIntegerValue(item, 0);
            if (val > 0) {
                double scale = 1e-6; /* default uJ */
                if (strcmp(unit, "nJ") == 0) scale = 1e-9;
                else if (strcmp(unit, "uJ") == 0) scale = 1e-6;
                else if (strcmp(unit, "mJ") == 0) scale = 1e-3;
                else if (strcmp(unit, "J") == 0)  scale = 1.0;
                snap->gpu.power_w = ((double)val * scale) / dt_sec;
            }
        }
    }

    if (raw_count > 0) {
        qsort(raw_cores, (size_t)raw_count, sizeof(RawCoreSample), cmp_raw_core);

        int tier_counts[4]   = {0, 0, 0, 0};
        double tier_pct[4]   = {0, 0, 0, 0};
        double tier_wfreq[4] = {0, 0, 0, 0};
        double tier_wsum[4]  = {0, 0, 0, 0};
        double tier_max[4]   = {0, 0, 0, 0};
        double tier_min[4]   = {0, 0, 0, 0};

        for (int i = 0; i < raw_count; i++) {
            RawCoreSample *rc = &raw_cores[i];
            int t = (int)rc->tier;
            int num = tier_counts[t]++;

            CoreMetric *cm = &snap->cores[snap->core_count++];
            char prefix = (rc->tier == TIER_SUPER) ? 'S' :
                          (rc->tier == TIER_PERF)  ? 'P' :
                          (rc->tier == TIER_EFF)   ? 'E' : 'C';
            snprintf(cm->label, sizeof(cm->label), "%c%d", prefix, num);
            cm->tier       = rc->tier;
            cm->active_pct = rc->active_pct;
            cm->freq_mhz   = rc->freq_mhz;
            cm->max_mhz    = rc->max_mhz;

            tier_pct[t] += rc->active_pct;
            if (rc->active_pct > 0.01 && rc->freq_mhz > 0.0) {
                tier_wfreq[t] += rc->freq_mhz * rc->active_pct;
                tier_wsum[t]  += rc->active_pct;
            }
            if (rc->max_mhz > tier_max[t]) tier_max[t] = rc->max_mhz;
        }

        const double *tier_tbl[4] = { g_p_freqs, g_p_freqs, g_e_freqs, g_p_freqs };
        int tier_tbl_cnt[4]       = { g_p_freq_count, g_p_freq_count, g_e_freq_count, g_p_freq_count };
        const char *tier_names[4] = { "Super", "Performance", "Efficiency", "CPU" };

        for (int t = 0; t < 4; t++) {
            if (tier_counts[t] == 0) continue;
            if (tier_tbl_cnt[t] > 0) tier_min[t] = tier_tbl[t][0];

            ClusterMetric *cl = &snap->clusters[snap->cluster_count++];
            snprintf(cl->name, sizeof(cl->name), "%s", tier_names[t]);
            cl->tier       = (CoreTier)t;
            cl->core_count = tier_counts[t];
            cl->active_pct = tier_pct[t] / (double)tier_counts[t];
            cl->freq_mhz   = (tier_wsum[t] > 0.0) ? (tier_wfreq[t] / tier_wsum[t]) : 0.0;
            cl->min_mhz    = tier_min[t];
            cl->max_mhz    = tier_max[t];
        }
    }

    CFRelease(delta);
}

static void sample_thermal(SystemSnapshot *snap) {
    memset(&snap->thermal, 0, sizeof(snap->thermal));
    if (!g_hid_ready || !g_hid_services) return;

    CFIndex n = CFArrayGetCount(g_hid_services);
    double soc_sum = 0.0, soc_max = 0.0, soc_min = 999.0;
    int soc_cnt = 0;
    double brd_sum = 0.0;
    int brd_cnt = 0;
    double nand_sum = 0.0;
    int nand_cnt = 0;

    for (CFIndex i = 0; i < n; i++) {
        IOHIDServiceClientRef svc = (IOHIDServiceClientRef)CFArrayGetValueAtIndex(g_hid_services, i);
        if (!svc) continue;

        CFTypeRef prop = fn_IOHIDServiceClientCopyProperty(svc, CFSTR("Product"));
        char name[64];
        name[0] = '\0';
        if (prop) {
            if (CFGetTypeID(prop) == CFStringGetTypeID()) {
                cfstr_to_cstr((CFStringRef)prop, name, sizeof(name));
            }
            CFRelease(prop);
        }
        if (name[0] == '\0') continue;
        if (strcasestr_exists(name, "tcal")) continue;

        IOHIDEventRef ev = fn_IOHIDServiceClientCopyEvent(svc, 15, 0, 0);
        if (!ev) continue;
        double temp = fn_IOHIDEventGetFloatValue(ev, (uint32_t)(15 << 16));
        CFRelease(ev);

        if (isnan(temp) || temp <= 0.0 || temp >= 130.0) continue;

        if (snap->thermal.sensor_count < MAX_SENSORS) {
            SensorReading *sr = &snap->thermal.sensors[snap->thermal.sensor_count++];
            snprintf(sr->name, sizeof(sr->name), "%s", name);
            sr->temp_c = temp;
        }

        if (strcasestr_exists(name, "tdie")) {
            soc_sum += temp;
            if (temp > soc_max) soc_max = temp;
            if (temp < soc_min) soc_min = temp;
            soc_cnt++;
        } else if (strcasestr_exists(name, "tdev")) {
            brd_sum += temp;
            brd_cnt++;
        } else if (strcasestr_exists(name, "NAND")) {
            nand_sum += temp;
            nand_cnt++;
        }
    }

    if (snap->thermal.sensor_count > 0) {
        snap->thermal.available = true;
        qsort(snap->thermal.sensors, (size_t)snap->thermal.sensor_count, sizeof(SensorReading), cmp_sensor_desc);
        if (soc_cnt > 0) {
            snap->thermal.soc_avg_c = soc_sum / (double)soc_cnt;
            snap->thermal.soc_max_c = soc_max;
            snap->thermal.soc_min_c = soc_min;
        } else {
            snap->thermal.soc_avg_c = snap->thermal.sensors[0].temp_c;
            snap->thermal.soc_max_c = snap->thermal.sensors[0].temp_c;
            snap->thermal.soc_min_c = snap->thermal.sensors[snap->thermal.sensor_count - 1].temp_c;
        }
        snap->thermal.board_avg_c = (brd_cnt > 0) ? (brd_sum / (double)brd_cnt) : 0.0;
        snap->thermal.nand_c      = (nand_cnt > 0) ? (nand_sum / (double)nand_cnt) : 0.0;
    }
}

static void read_smc_fans(SmcMetric *smc) {
    smc->fan_count = 0;
    smc->has_fan   = false;
    if (!g_smc_ready || !g_smc_conn) return;

    double fnum = 0.0;
    if (!smc_read_float(g_smc_conn, "FNum", &fnum) || fnum < 1.0) {
        g_cached_fan_count = 0;
        return;
    }

    int count = (int)llround(fnum);
    if (count > MAX_FANS) count = MAX_FANS;

    for (int i = 0; i < count; i++) {
        char k_ac[5], k_mn[5], k_mx[5], k_tg[5], k_md[5];
        snprintf(k_ac, sizeof(k_ac), "F%dAc", i);
        snprintf(k_mn, sizeof(k_mn), "F%dMn", i);
        snprintf(k_mx, sizeof(k_mx), "F%dMx", i);
        snprintf(k_tg, sizeof(k_tg), "F%dTg", i);
        snprintf(k_md, sizeof(k_md), "F%dmd", i);

        double rpm = 0.0, fmin = 0.0, fmax = 0.0, ftgt = 0.0, fmd = 0.0;
        if (!smc_read_float(g_smc_conn, k_ac, &rpm)) continue;

        FanInfo *fi = &smc->fans[smc->fan_count];
        memset(fi, 0, sizeof(*fi));
        fi->rpm = rpm;
        if (smc_read_float(g_smc_conn, k_mn, &fmin)) fi->min_rpm = fmin;
        if (smc_read_float(g_smc_conn, k_mx, &fmax)) fi->max_rpm = fmax;
        if (smc_read_float(g_smc_conn, k_tg, &ftgt)) fi->target_rpm = ftgt;
        else fi->target_rpm = rpm;
        if (smc_read_float(g_smc_conn, k_md, &fmd)) fi->mode = (int)llround(fmd);

        /* Enforce mandatory non-zero minimum floor */
        double safe_min = (fi->min_rpm >= 1000.0) ? fi->min_rpm : 1000.0;
        if (fi->max_rpm > 0.0 && safe_min > fi->max_rpm) {
            safe_min = fi->max_rpm;
        }
        fi->safe_min_rpm = safe_min;

        g_cached_fans[smc->fan_count] = *fi;
        smc->fan_count++;
    }

    g_cached_fan_count = smc->fan_count;
    if (smc->fan_count > 0) {
        smc->has_fan     = true;
        smc->fan_rpm     = smc->fans[0].rpm;
        smc->fan_min_rpm = smc->fans[0].min_rpm;
        smc->fan_max_rpm = smc->fans[0].max_rpm;
    }
}

static void sample_smc(SystemSnapshot *snap) {
    memset(&snap->smc, 0, sizeof(snap->smc));
    if (!g_smc_ready || !g_smc_conn) return;

    read_smc_fans(&snap->smc);

    double pstr = 0.0, pdtr = 0.0;
    if (smc_read_float(g_smc_conn, "PSTR", &pstr) && pstr >= 0.0 && pstr < 500.0) {
        snap->smc.has_power   = true;
        snap->smc.sys_power_w = pstr;
    }
    if (smc_read_float(g_smc_conn, "PDTR", &pdtr) && pdtr >= 0.0 && pdtr < 500.0) {
        snap->smc.dc_in_w = pdtr;
        if (!snap->smc.has_power) {
            snap->smc.has_power   = true;
            snap->smc.sys_power_w = pdtr;
        }
    }
}

/* ---------------- Public API ---------------- */

int sensors_init(void) {
    load_dvfs_tables();
    init_ioreport();
    init_iohid_thermal();
    if (init_smc()) {
        SmcMetric tmp;
        memset(&tmp, 0, sizeof(tmp));
        read_smc_fans(&tmp);
    }
    return 0;
}

void sensors_sample(SystemSnapshot *snap, double dt_sec) {
    if (!snap) return;
    sample_ioreport(snap, dt_sec);
    sample_thermal(snap);
    sample_smc(snap);
}

int sensors_fan_get_count(void) {
    return g_cached_fan_count;
}

bool sensors_fan_get_info(int fan_idx, FanInfo *out) {
    if (!out || fan_idx < 0 || fan_idx >= g_cached_fan_count) return false;
    *out = g_cached_fans[fan_idx];
    return true;
}

FanError sensors_fan_set_manual(int fan_idx, double target_rpm, double *applied_rpm) {
    if (!g_smc_ready || !g_smc_conn) return FAN_ERR_NO_SMC;
    if (g_cached_fan_count <= 0) {
        SmcMetric tmp;
        memset(&tmp, 0, sizeof(tmp));
        read_smc_fans(&tmp);
    }
    if (g_cached_fan_count <= 0) return FAN_ERR_NO_FANS;
    if (fan_idx >= g_cached_fan_count) return FAN_ERR_RANGE;

    int start = (fan_idx < 0) ? 0 : fan_idx;
    int end   = (fan_idx < 0) ? g_cached_fan_count : (fan_idx + 1);

    /* Validate minimum floor & max bounds BEFORE checking permissions */
    double rounded = (double)llround(target_rpm);
    for (int i = start; i < end; i++) {
        double safe_min = g_cached_fans[i].safe_min_rpm;
        double max_rpm  = g_cached_fans[i].max_rpm;
        if (rounded < safe_min || (max_rpm > 0.0 && rounded > max_rpm)) {
            return FAN_ERR_RANGE;
        }
    }

    if (geteuid() != 0) return FAN_ERR_PERM;

    FanError err = FAN_OK;
    if (smc_key_exists(g_smc_conn, "Ftst")) {
        if (!smc_write_value(g_smc_conn, "Ftst", 1.0, &err)) {
            return err;
        }
        g_fan_used_ftst = true;
    }

    for (int i = start; i < end; i++) {
        char k_md[5], k_tg[5];
        snprintf(k_md, sizeof(k_md), "F%dmd", i);
        snprintf(k_tg, sizeof(k_tg), "F%dTg", i);
        if (!smc_write_value(g_smc_conn, k_md, 1.0, &err)) return err;
        if (!smc_write_value(g_smc_conn, k_tg, rounded, &err)) return err;
        g_fan_manual_target[i] = rounded;
    }

    g_fan_manual_active = true;
    if (applied_rpm) *applied_rpm = rounded;
    return FAN_OK;
}

FanError sensors_fan_set_auto(int fan_idx) {
    if (!g_smc_ready || !g_smc_conn) return FAN_ERR_NO_SMC;
    if (g_cached_fan_count <= 0) {
        SmcMetric tmp;
        memset(&tmp, 0, sizeof(tmp));
        read_smc_fans(&tmp);
    }
    if (g_cached_fan_count <= 0) return FAN_ERR_NO_FANS;
    if (fan_idx >= g_cached_fan_count) return FAN_ERR_RANGE;
    if (geteuid() != 0) return FAN_ERR_PERM;

    int start = (fan_idx < 0) ? 0 : fan_idx;
    int end   = (fan_idx < 0) ? g_cached_fan_count : (fan_idx + 1);

    FanError err = FAN_OK;
    for (int i = start; i < end; i++) {
        char k_md[5];
        snprintf(k_md, sizeof(k_md), "F%dmd", i);
        if (!smc_write_value(g_smc_conn, k_md, 0.0, &err)) return err;
    }

    if (fan_idx < 0 && (g_fan_used_ftst || smc_key_exists(g_smc_conn, "Ftst"))) {
        smc_write_value(g_smc_conn, "Ftst", 0.0, &err);
        g_fan_used_ftst = false;
    }

    g_fan_manual_active = false;
    return FAN_OK;
}

bool sensors_fan_is_manual_override_active(void) {
    return g_fan_manual_active;
}

void sensors_fan_set_persist(bool persist) {
    g_fan_persist = persist;
}

const char *sensors_fan_strerror(FanError err) {
    switch (err) {
        case FAN_OK:         return "OK";
        case FAN_ERR_NO_SMC: return "AppleSMC unavailable";
        case FAN_ERR_NO_FANS:return "No fans detected on this system";
        case FAN_ERR_PERM:   return "Fan control requires root: run 'sudo mtop'";
        case FAN_ERR_RANGE:  return "Target RPM out of safe bounds (fan cannot be stopped)";
        case FAN_ERR_IO:     return "AppleSMC write failed";
        default:             return "Unknown fan error";
    }
}

void sensors_cleanup(void) {
    if (g_fan_manual_active && !g_fan_persist) {
        sensors_fan_set_auto(-1);
    }
    if (g_ior_prev) {
        CFRelease(g_ior_prev);
        g_ior_prev = NULL;
    }
    if (g_ior_sub_ch) {
        CFRelease(g_ior_sub_ch);
        g_ior_sub_ch = NULL;
    }
    g_ior_sub   = NULL;
    g_ior_ready = false;

    if (g_hid_services) {
        CFRelease(g_hid_services);
        g_hid_services = NULL;
    }
    if (g_hid_client) {
        CFRelease(g_hid_client);
        g_hid_client = NULL;
    }
    g_hid_ready = false;

    if (g_smc_conn) {
        IOServiceClose(g_smc_conn);
        g_smc_conn  = 0;
        g_smc_ready = false;
    }

    if (g_ioreport_dl) {
        dlclose(g_ioreport_dl);
        g_ioreport_dl = NULL;
    }
    if (g_iokit_dl) {
        dlclose(g_iokit_dl);
        g_iokit_dl = NULL;
    }
}
