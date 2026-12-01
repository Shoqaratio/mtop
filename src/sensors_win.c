#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include "mtop.h"

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <wbemidl.h>

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ---------------- CallNtPowerInformation (powrprof.dll) ---------------- */

typedef struct {
    ULONG Number;
    ULONG MaxMhz;
    ULONG CurrentMhz;
    ULONG MhzLimit;
    ULONG MaxIdleState;
    ULONG CurrentIdleState;
} WIN_PROCESSOR_POWER_INFORMATION;

typedef LONG (WINAPI *PFN_CallNtPowerInformation)(
    int InformationLevel, PVOID InputBuffer, ULONG InputBufferLength,
    PVOID OutputBuffer, ULONG OutputBufferLength);

static HMODULE g_powrprof_dll = NULL;
static PFN_CallNtPowerInformation fn_CallNtPowerInformation = NULL;

/* ---------------- NVML Dynamic Loading (nvml.dll) ---------------- */

typedef void *nvmlDevice_t;
typedef int nvmlReturn_t;

typedef struct {
    unsigned int gpu;
    unsigned int memory;
} nvmlUtilization_t;

enum {
    NVML_SUCCESS_VAL              = 0,
    NVML_ERROR_NO_PERMISSION_VAL  = 4,
    NVML_CLOCK_GRAPHICS_VAL       = 0,
    NVML_TEMPERATURE_GPU_VAL      = 0
};

static HMODULE g_nvml_dll = NULL;
static bool    g_nvml_ready = false;
static nvmlDevice_t g_nvml_dev = NULL;

static nvmlReturn_t (*fn_nvmlInit_v2)(void) = NULL;
static nvmlReturn_t (*fn_nvmlShutdown)(void) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceGetHandleByIndex_v2)(unsigned int, nvmlDevice_t *) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceGetUtilizationRates)(nvmlDevice_t, nvmlUtilization_t *) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceGetClockInfo)(nvmlDevice_t, int, unsigned int *) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceGetMaxClockInfo)(nvmlDevice_t, int, unsigned int *) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceGetTemperature)(nvmlDevice_t, int, unsigned int *) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceGetPowerUsage)(nvmlDevice_t, unsigned int *) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceGetFanSpeed)(nvmlDevice_t, unsigned int *) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceGetFanSpeed_v2)(nvmlDevice_t, unsigned int, unsigned int *) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceSetFanSpeed_v2)(nvmlDevice_t, unsigned int, unsigned int) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceSetDefaultFanSpeed_v2)(nvmlDevice_t, unsigned int) = NULL;
static nvmlReturn_t (*fn_nvmlDeviceGetNumFans)(nvmlDevice_t, unsigned int *) = NULL;

/* ---------------- PDH Queries (CPU Perf & GPU Engine) ---------------- */

static PDH_HQUERY   g_pdh_query      = NULL;
static PDH_HCOUNTER g_pdh_cpu_perf   = NULL;
static PDH_HCOUNTER g_pdh_gpu_util   = NULL;
static bool         g_pdh_ready      = false;

/* ---------------- WMI Connections ---------------- */

static bool           g_com_init   = false;
static IWbemLocator  *g_wbem_loc   = NULL;
static IWbemServices *g_svc_wmi    = NULL; /* root\WMI */
static IWbemServices *g_svc_lhm    = NULL; /* root\LibreHardwareMonitor */
static IWbemServices *g_svc_ohm    = NULL; /* root\OpenHardwareMonitor */

/* ---------------- Fan State ---------------- */

static FanInfo g_cached_fans[MAX_FANS];
static int     g_cached_fan_count = 0;
static int     g_controllable_fan_count = 0;
static bool    g_fan_manual_active = false;
static double  g_fan_manual_target[MAX_FANS];
static bool    g_fan_persist = false;

/* ---------------- Helpers ---------------- */

static bool ci_contains(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return false;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        if (strncasecmp(p, needle, nlen) == 0) return true;
    }
    return false;
}

static int cmp_sensor_desc(const void *a, const void *b) {
    const SensorReading *sa = (const SensorReading *)a;
    const SensorReading *sb = (const SensorReading *)b;
    if (sb->temp_c > sa->temp_c) return 1;
    if (sb->temp_c < sa->temp_c) return -1;
    return strcmp(sa->name, sb->name);
}

static IWbemServices *connect_wmi_ns(const wchar_t *ns) {
    if (!g_wbem_loc || !ns) return NULL;
    BSTR bns = SysAllocString(ns);
    if (!bns) return NULL;
    IWbemServices *svc = NULL;
    HRESULT hr = IWbemLocator_ConnectServer(g_wbem_loc, bns, NULL, NULL, NULL, 0, NULL, NULL, &svc);
    SysFreeString(bns);
    if (FAILED(hr) || !svc) return NULL;
    CoSetProxyBlanket((IUnknown *)svc, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, NULL,
                      RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, NULL, EOAC_NONE);
    return svc;
}

static void init_wmi(void) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(hr) || hr == S_FALSE) {
        g_com_init = true;
    } else if (hr != RPC_E_CHANGED_MODE) {
        return;
    }

    hr = CoCreateInstance(&CLSID_WbemLocator, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IWbemLocator, (void **)&g_wbem_loc);
    if (FAILED(hr) || !g_wbem_loc) {
        g_wbem_loc = NULL;
        return;
    }

    g_svc_lhm = connect_wmi_ns(L"ROOT\\LibreHardwareMonitor");
    if (!g_svc_lhm) {
        g_svc_ohm = connect_wmi_ns(L"ROOT\\OpenHardwareMonitor");
    }
    g_svc_wmi = connect_wmi_ns(L"ROOT\\WMI");
}

static void init_nvml(void) {
    g_nvml_dll = LoadLibraryA("nvml.dll");
    if (!g_nvml_dll) {
        char path[MAX_PATH];
        DWORD len = ExpandEnvironmentStringsA("%ProgramFiles%\\NVIDIA Corporation\\NVSMI\\nvml.dll", path, sizeof(path));
        if (len > 0 && len < sizeof(path)) {
            g_nvml_dll = LoadLibraryA(path);
        }
    }
    if (!g_nvml_dll) return;

    fn_nvmlInit_v2                  = (void *)GetProcAddress(g_nvml_dll, "nvmlInit_v2");
    fn_nvmlShutdown                 = (void *)GetProcAddress(g_nvml_dll, "nvmlShutdown");
    fn_nvmlDeviceGetHandleByIndex_v2= (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceGetHandleByIndex_v2");
    fn_nvmlDeviceGetUtilizationRates= (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceGetUtilizationRates");
    fn_nvmlDeviceGetClockInfo       = (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceGetClockInfo");
    fn_nvmlDeviceGetMaxClockInfo    = (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceGetMaxClockInfo");
    fn_nvmlDeviceGetTemperature     = (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceGetTemperature");
    fn_nvmlDeviceGetPowerUsage      = (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceGetPowerUsage");
    fn_nvmlDeviceGetFanSpeed        = (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceGetFanSpeed");
    fn_nvmlDeviceGetFanSpeed_v2     = (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceGetFanSpeed_v2");
    fn_nvmlDeviceSetFanSpeed_v2     = (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceSetFanSpeed_v2");
    fn_nvmlDeviceSetDefaultFanSpeed_v2 = (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceSetDefaultFanSpeed_v2");
    fn_nvmlDeviceGetNumFans         = (void *)GetProcAddress(g_nvml_dll, "nvmlDeviceGetNumFans");

    if (!fn_nvmlInit_v2 || !fn_nvmlShutdown || !fn_nvmlDeviceGetHandleByIndex_v2) {
        FreeLibrary(g_nvml_dll);
        g_nvml_dll = NULL;
        return;
    }

    if (fn_nvmlInit_v2() != NVML_SUCCESS_VAL) {
        FreeLibrary(g_nvml_dll);
        g_nvml_dll = NULL;
        return;
    }

    if (fn_nvmlDeviceGetHandleByIndex_v2(0, &g_nvml_dev) != NVML_SUCCESS_VAL || !g_nvml_dev) {
        fn_nvmlShutdown();
        FreeLibrary(g_nvml_dll);
        g_nvml_dll = NULL;
        g_nvml_dev = NULL;
        return;
    }
    g_nvml_ready = true;
}

static void init_pdh(void) {
    if (PdhOpenQueryA(NULL, 0, &g_pdh_query) != ERROR_SUCCESS) {
        g_pdh_query = NULL;
        return;
    }
    if (PdhAddEnglishCounterA(g_pdh_query, "\\Processor Information(_Total)\\% Processor Performance",
                              0, &g_pdh_cpu_perf) != ERROR_SUCCESS) {
        g_pdh_cpu_perf = NULL;
    }
    if (PdhAddEnglishCounterA(g_pdh_query, "\\GPU Engine(*)\\Utilization Percentage",
                              0, &g_pdh_gpu_util) != ERROR_SUCCESS) {
        g_pdh_gpu_util = NULL;
    }
    PdhCollectQueryData(g_pdh_query);
    g_pdh_ready = true;
}

static double query_pdh_gpu_util(void) {
    if (!g_pdh_ready || !g_pdh_gpu_util) return -1.0;
    DWORD buf_sz = 0, item_cnt = 0;
    PDH_STATUS st = PdhGetFormattedCounterArrayA(g_pdh_gpu_util, PDH_FMT_DOUBLE, &buf_sz, &item_cnt, NULL);
    if (st != (PDH_STATUS)PDH_MORE_DATA || buf_sz == 0) return -1.0;

    PDH_FMT_COUNTERVALUE_ITEM_A *items = (PDH_FMT_COUNTERVALUE_ITEM_A *)malloc(buf_sz);
    if (!items) return -1.0;

    double sum = 0.0;
    bool any = false;
    if (PdhGetFormattedCounterArrayA(g_pdh_gpu_util, PDH_FMT_DOUBLE, &buf_sz, &item_cnt, items) == ERROR_SUCCESS) {
        for (DWORD i = 0; i < item_cnt; i++) {
            if (items[i].FmtValue.CStatus == ERROR_SUCCESS && items[i].FmtValue.doubleValue > 0.0) {
                sum += items[i].FmtValue.doubleValue;
                any = true;
            }
        }
    }
    free(items);
    if (!any) return 0.0;
    if (sum > 100.0) sum = 100.0;
    return sum;
}

static void add_thermal_reading(SystemSnapshot *snap, const char *name, double temp_c) {
    if (!snap || !name || !*name) return;
    if (isnan(temp_c) || temp_c <= 0.5 || temp_c >= 130.0) return;
    if (snap->thermal.sensor_count >= MAX_SENSORS) return;
    SensorReading *sr = &snap->thermal.sensors[snap->thermal.sensor_count++];
    snprintf(sr->name, sizeof(sr->name), "%s", name);
    sr->temp_c = temp_c;
}

static void sample_wmi_lhm_ohm(IWbemServices *svc, SystemSnapshot *snap, double *pkg_power_w) {
    if (!svc) return;
    BSTR lang  = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT Name, SensorType, Value FROM Sensor");
    if (!lang || !query) {
        if (lang) SysFreeString(lang);
        if (query) SysFreeString(query);
        return;
    }

    IEnumWbemClassObject *enm = NULL;
    HRESULT hr = IWbemServices_ExecQuery(
        svc, lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, NULL, &enm);
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr) || !enm) return;

    IWbemClassObject *obj = NULL;
    ULONG ret = 0;
    while (IEnumWbemClassObject_Next(enm, 1000, 1, &obj, &ret) == S_OK && ret > 0) {
        VARIANT vName, vType, vVal;
        VariantInit(&vName);
        VariantInit(&vType);
        VariantInit(&vVal);

        if (SUCCEEDED(IWbemClassObject_Get(obj, L"Name", 0, &vName, NULL, NULL)) &&
            SUCCEEDED(IWbemClassObject_Get(obj, L"SensorType", 0, &vType, NULL, NULL)) &&
            SUCCEEDED(IWbemClassObject_Get(obj, L"Value", 0, &vVal, NULL, NULL)) &&
            vName.vt == VT_BSTR && vType.vt == VT_BSTR) {

            char name[64], stype[32];
            WideCharToMultiByte(CP_UTF8, 0, vName.bstrVal, -1, name, sizeof(name), NULL, NULL);
            WideCharToMultiByte(CP_UTF8, 0, vType.bstrVal, -1, stype, sizeof(stype), NULL, NULL);

            double val = 0.0;
            if (vVal.vt == VT_R4) val = (double)vVal.fltVal;
            else if (vVal.vt == VT_R8) val = vVal.dblVal;
            else if (vVal.vt == VT_I4) val = (double)vVal.lVal;

            if (strcmp(stype, "Temperature") == 0) {
                add_thermal_reading(snap, name, val);
            } else if (strcmp(stype, "Power") == 0 && val > 0.0 && val < 1000.0) {
                if (ci_contains(name, "Package") || ci_contains(name, "CPU Total")) {
                    *pkg_power_w = val;
                }
            } else if (strcmp(stype, "Fan") == 0 && val >= 0.0 && val < 20000.0) {
                if (g_controllable_fan_count == 0 && snap->smc.fan_count < MAX_FANS && val > 0.0) {
                    FanInfo *fi = &snap->smc.fans[snap->smc.fan_count++];
                    memset(fi, 0, sizeof(*fi));
                    fi->rpm          = val;
                    fi->target_rpm   = val;
                    fi->min_rpm      = 0.0;
                    fi->max_rpm      = 5000.0;
                    fi->safe_min_rpm = 1000.0;
                    fi->mode         = 0;
                    fi->is_percent   = false;
                }
            }
        }

        VariantClear(&vName);
        VariantClear(&vType);
        VariantClear(&vVal);
        IWbemClassObject_Release(obj);
        obj = NULL;
    }
    IEnumWbemClassObject_Release(enm);
}

static void sample_wmi_acpi_thermal(SystemSnapshot *snap) {
    if (!g_svc_wmi) return;
    BSTR lang  = SysAllocString(L"WQL");
    BSTR query = SysAllocString(L"SELECT InstanceName, CurrentTemperature FROM MSAcpi_ThermalZoneTemperature");
    if (!lang || !query) {
        if (lang) SysFreeString(lang);
        if (query) SysFreeString(query);
        return;
    }

    IEnumWbemClassObject *enm = NULL;
    HRESULT hr = IWbemServices_ExecQuery(
        g_svc_wmi, lang, query, WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, NULL, &enm);
    SysFreeString(lang);
    SysFreeString(query);
    if (FAILED(hr) || !enm) return;

    IWbemClassObject *obj = NULL;
    ULONG ret = 0;
    int tz_idx = 0;
    while (IEnumWbemClassObject_Next(enm, 1000, 1, &obj, &ret) == S_OK && ret > 0) {
        VARIANT vInst, vTemp;
        VariantInit(&vInst);
        VariantInit(&vTemp);
        if (SUCCEEDED(IWbemClassObject_Get(obj, L"CurrentTemperature", 0, &vTemp, NULL, NULL))) {
            double raw = 0.0;
            if (vTemp.vt == VT_I4) raw = (double)vTemp.lVal;
            else if (vTemp.vt == VT_UI4) raw = (double)vTemp.ulVal;
            else if (vTemp.vt == VT_I2) raw = (double)vTemp.iVal;
            else if (vTemp.vt == VT_UI2) raw = (double)vTemp.uiVal;

            double temp_c = (raw / 10.0) - 273.15;
            char name[64];
            if (SUCCEEDED(IWbemClassObject_Get(obj, L"InstanceName", 0, &vInst, NULL, NULL)) &&
                vInst.vt == VT_BSTR && vInst.bstrVal) {
                char inst[64];
                WideCharToMultiByte(CP_UTF8, 0, vInst.bstrVal, -1, inst, sizeof(inst), NULL, NULL);
                snprintf(name, sizeof(name), "ACPI %.58s", inst);
            } else {
                snprintf(name, sizeof(name), "ACPI Zone %d", tz_idx);
            }
            add_thermal_reading(snap, name, temp_c);
            tz_idx++;
        }
        VariantClear(&vInst);
        VariantClear(&vTemp);
        IWbemClassObject_Release(obj);
        obj = NULL;
    }
    IEnumWbemClassObject_Release(enm);
}

static void sample_cpu_frequencies(SystemSnapshot *snap) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int ncpu = (int)si.dwNumberOfProcessors;
    if (ncpu <= 0) ncpu = 1;
    if (ncpu > MAX_CORES) ncpu = MAX_CORES;

    double perf_pct = 0.0;
    if (g_pdh_ready && g_pdh_cpu_perf) {
        PDH_FMT_COUNTERVALUE cv;
        if (PdhGetFormattedCounterValue(g_pdh_cpu_perf, PDH_FMT_DOUBLE, NULL, &cv) == ERROR_SUCCESS &&
            cv.CStatus == ERROR_SUCCESS && cv.doubleValue > 0.0) {
            perf_pct = cv.doubleValue;
        }
    }

    WIN_PROCESSOR_POWER_INFORMATION ppi[MAX_CORES];
    memset(ppi, 0, sizeof(ppi));
    bool have_ppi = false;
    if (fn_CallNtPowerInformation) {
        LONG st = fn_CallNtPowerInformation(11 /* ProcessorInformation */, NULL, 0,
                                            ppi, (ULONG)(ncpu * sizeof(WIN_PROCESSOR_POWER_INFORMATION)));
        if (st == 0) have_ppi = true;
    }

    double sum_freq = 0.0;
    double max_freq = 0.0;
    snap->core_count = ncpu;

    for (int i = 0; i < ncpu; i++) {
        CoreMetric *cm = &snap->cores[i];
        snprintf(cm->label, sizeof(cm->label), "C%d", i);
        cm->tier = TIER_GENERIC;

        double cur_mhz = 0.0;
        double m_mhz   = 0.0;
        if (have_ppi) {
            m_mhz   = (double)ppi[i].MaxMhz;
            cur_mhz = (double)ppi[i].CurrentMhz;
            if (perf_pct > 1.0 && m_mhz > 0.0) {
                cur_mhz = m_mhz * (perf_pct / 100.0);
            }
        }
        cm->freq_mhz = cur_mhz;
        cm->max_mhz  = (cur_mhz > m_mhz) ? cur_mhz : m_mhz;
        sum_freq += cur_mhz;
        if (cm->max_mhz > max_freq) max_freq = cm->max_mhz;
    }

    snap->cluster_count = 1;
    ClusterMetric *cl = &snap->clusters[0];
    snprintf(cl->name, sizeof(cl->name), "CPU");
    cl->tier       = TIER_GENERIC;
    cl->core_count = ncpu;
    cl->freq_mhz   = (ncpu > 0) ? (sum_freq / (double)ncpu) : 0.0;
    cl->min_mhz    = 0.0;
    cl->max_mhz    = max_freq;
}

static void refresh_nvml_fans(SmcMetric *smc) {
    if (!g_nvml_ready || !g_nvml_dev) return;

    unsigned int num_fans = 1;
    if (fn_nvmlDeviceGetNumFans) {
        if (fn_nvmlDeviceGetNumFans(g_nvml_dev, &num_fans) != NVML_SUCCESS_VAL || num_fans == 0) {
            num_fans = 1;
        }
    }
    if (num_fans > MAX_FANS) num_fans = MAX_FANS;

    smc->fan_count = 0;
    g_controllable_fan_count = 0;

    for (unsigned int i = 0; i < num_fans; i++) {
        unsigned int spd = 0;
        nvmlReturn_t rc = -1;
        if (fn_nvmlDeviceGetFanSpeed_v2) {
            rc = fn_nvmlDeviceGetFanSpeed_v2(g_nvml_dev, i, &spd);
        } else if (i == 0 && fn_nvmlDeviceGetFanSpeed) {
            rc = fn_nvmlDeviceGetFanSpeed(g_nvml_dev, &spd);
        }
        if (rc != NVML_SUCCESS_VAL) continue;

        FanInfo *fi = &smc->fans[smc->fan_count];
        memset(fi, 0, sizeof(*fi));
        fi->rpm          = (double)spd;
        fi->min_rpm      = 30.0;
        fi->max_rpm      = 100.0;
        fi->safe_min_rpm = 30.0; /* Mandatory minimum floor: never allow 0% stop */
        fi->target_rpm   = g_fan_manual_active ? g_fan_manual_target[smc->fan_count] : (double)spd;
        fi->mode         = g_fan_manual_active ? 1 : 0;
        fi->is_percent   = true;

        g_cached_fans[smc->fan_count] = *fi;
        smc->fan_count++;
        g_controllable_fan_count++;
    }

    g_cached_fan_count = smc->fan_count;
    if (smc->fan_count > 0) {
        smc->has_fan     = true;
        smc->fan_rpm     = smc->fans[0].rpm;
        smc->fan_min_rpm = smc->fans[0].min_rpm;
        smc->fan_max_rpm = smc->fans[0].max_rpm;
    }
}

/* ---------------- Public API ---------------- */

int sensors_init(void) {
    g_powrprof_dll = LoadLibraryA("powrprof.dll");
    if (g_powrprof_dll) {
        fn_CallNtPowerInformation = (PFN_CallNtPowerInformation)(void *)GetProcAddress(
            g_powrprof_dll, "CallNtPowerInformation");
    }

    init_pdh();
    init_nvml();
    init_wmi();

    if (g_nvml_ready) {
        SmcMetric tmp;
        memset(&tmp, 0, sizeof(tmp));
        refresh_nvml_fans(&tmp);
    }
    return 0;
}

void sensors_sample(SystemSnapshot *snap, double dt_sec) {
    (void)dt_sec;
    if (!snap) return;

    memset(&snap->gpu, 0, sizeof(snap->gpu));
    memset(&snap->thermal, 0, sizeof(snap->thermal));
    memset(&snap->smc, 0, sizeof(snap->smc));

    if (g_pdh_ready && g_pdh_query) {
        PdhCollectQueryData(g_pdh_query);
    }

    sample_cpu_frequencies(snap);

    double gpu_pwr = 0.0;
    if (g_nvml_ready && g_nvml_dev) {
        snap->gpu.available = true;
        nvmlUtilization_t util;
        if (fn_nvmlDeviceGetUtilizationRates &&
            fn_nvmlDeviceGetUtilizationRates(g_nvml_dev, &util) == NVML_SUCCESS_VAL) {
            snap->gpu.active_pct = (double)util.gpu;
        }
        unsigned int clk = 0, mclk = 0;
        if (fn_nvmlDeviceGetClockInfo &&
            fn_nvmlDeviceGetClockInfo(g_nvml_dev, NVML_CLOCK_GRAPHICS_VAL, &clk) == NVML_SUCCESS_VAL) {
            snap->gpu.freq_mhz = (double)clk;
        }
        if (fn_nvmlDeviceGetMaxClockInfo &&
            fn_nvmlDeviceGetMaxClockInfo(g_nvml_dev, NVML_CLOCK_GRAPHICS_VAL, &mclk) == NVML_SUCCESS_VAL) {
            snap->gpu.max_mhz = (double)mclk;
        }
        unsigned int mw = 0;
        if (fn_nvmlDeviceGetPowerUsage &&
            fn_nvmlDeviceGetPowerUsage(g_nvml_dev, &mw) == NVML_SUCCESS_VAL) {
            gpu_pwr = (double)mw / 1000.0;
            snap->gpu.power_w = gpu_pwr;
        }
        unsigned int gtemp = 0;
        if (fn_nvmlDeviceGetTemperature &&
            fn_nvmlDeviceGetTemperature(g_nvml_dev, NVML_TEMPERATURE_GPU_VAL, &gtemp) == NVML_SUCCESS_VAL) {
            add_thermal_reading(snap, "GPU Core", (double)gtemp);
        }
        refresh_nvml_fans(&snap->smc);
    } else {
        double pdh_gpu = query_pdh_gpu_util();
        if (pdh_gpu >= 0.0) {
            snap->gpu.available  = true;
            snap->gpu.active_pct = pdh_gpu;
        }
    }

    double pkg_power = 0.0;
    if (g_svc_lhm) sample_wmi_lhm_ohm(g_svc_lhm, snap, &pkg_power);
    else if (g_svc_ohm) sample_wmi_lhm_ohm(g_svc_ohm, snap, &pkg_power);

    if (snap->smc.fan_count > 0 && !g_nvml_ready) {
        snap->smc.has_fan     = true;
        snap->smc.fan_rpm     = snap->smc.fans[0].rpm;
        snap->smc.fan_min_rpm = snap->smc.fans[0].min_rpm;
        snap->smc.fan_max_rpm = snap->smc.fans[0].max_rpm;
        memcpy(g_cached_fans, snap->smc.fans, (size_t)snap->smc.fan_count * sizeof(FanInfo));
        g_cached_fan_count = snap->smc.fan_count;
    }

    if (pkg_power > 0.0) {
        snap->smc.has_power   = true;
        snap->smc.sys_power_w = pkg_power + gpu_pwr;
    } else if (gpu_pwr > 0.0) {
        snap->smc.has_power   = true;
        snap->smc.sys_power_w = gpu_pwr;
    }

    if (snap->thermal.sensor_count == 0) {
        sample_wmi_acpi_thermal(snap);
    } else {
        sample_wmi_acpi_thermal(snap);
    }

    if (snap->thermal.sensor_count > 0) {
        snap->thermal.available = true;
        qsort(snap->thermal.sensors, (size_t)snap->thermal.sensor_count,
              sizeof(SensorReading), cmp_sensor_desc);

        double soc_sum = 0.0, soc_max = 0.0, soc_min = 999.0;
        int soc_cnt = 0;
        double brd_sum = 0.0;
        int brd_cnt = 0;
        double ssd_sum = 0.0;
        int ssd_cnt = 0;

        for (int i = 0; i < snap->thermal.sensor_count; i++) {
            const SensorReading *sr = &snap->thermal.sensors[i];
            if (ci_contains(sr->name, "CPU") || ci_contains(sr->name, "Core") ||
                ci_contains(sr->name, "Package") || ci_contains(sr->name, "ACPI")) {
                soc_sum += sr->temp_c;
                if (sr->temp_c > soc_max) soc_max = sr->temp_c;
                if (sr->temp_c < soc_min) soc_min = sr->temp_c;
                soc_cnt++;
            } else if (ci_contains(sr->name, "SSD") || ci_contains(sr->name, "NVMe") ||
                       ci_contains(sr->name, "Drive")) {
                ssd_sum += sr->temp_c;
                ssd_cnt++;
            } else {
                brd_sum += sr->temp_c;
                brd_cnt++;
            }
        }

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
        snap->thermal.nand_c      = (ssd_cnt > 0) ? (ssd_sum / (double)ssd_cnt) : 0.0;
    }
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
    if (g_controllable_fan_count <= 0 || !g_nvml_ready || !fn_nvmlDeviceSetFanSpeed_v2) {
        return FAN_ERR_NO_FANS;
    }
    if (fan_idx >= g_controllable_fan_count) return FAN_ERR_RANGE;

    int start = (fan_idx < 0) ? 0 : fan_idx;
    int end   = (fan_idx < 0) ? g_controllable_fan_count : (fan_idx + 1);

    double rounded = (double)llround(target_rpm);
    for (int i = start; i < end; i++) {
        if (rounded < g_cached_fans[i].safe_min_rpm || rounded > g_cached_fans[i].max_rpm) {
            return FAN_ERR_RANGE;
        }
    }

    for (int i = start; i < end; i++) {
        nvmlReturn_t rc = fn_nvmlDeviceSetFanSpeed_v2(g_nvml_dev, (unsigned int)i, (unsigned int)rounded);
        if (rc == NVML_ERROR_NO_PERMISSION_VAL) return FAN_ERR_PERM;
        if (rc != NVML_SUCCESS_VAL) return FAN_ERR_IO;
        g_fan_manual_target[i] = rounded;
    }

    g_fan_manual_active = true;
    if (applied_rpm) *applied_rpm = rounded;
    return FAN_OK;
}

FanError sensors_fan_set_auto(int fan_idx) {
    if (g_controllable_fan_count <= 0 || !g_nvml_ready || !fn_nvmlDeviceSetDefaultFanSpeed_v2) {
        return FAN_ERR_NO_FANS;
    }
    if (fan_idx >= g_controllable_fan_count) return FAN_ERR_RANGE;

    int start = (fan_idx < 0) ? 0 : fan_idx;
    int end   = (fan_idx < 0) ? g_controllable_fan_count : (fan_idx + 1);

    for (int i = start; i < end; i++) {
        nvmlReturn_t rc = fn_nvmlDeviceSetDefaultFanSpeed_v2(g_nvml_dev, (unsigned int)i);
        if (rc == NVML_ERROR_NO_PERMISSION_VAL) return FAN_ERR_PERM;
        if (rc != NVML_SUCCESS_VAL) return FAN_ERR_IO;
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
        case FAN_OK:          return "OK";
        case FAN_ERR_NO_SMC:  return "Hardware sensor backend unavailable";
        case FAN_ERR_NO_FANS: return "No controllable fans detected (requires NVIDIA NVML GPU fan)";
        case FAN_ERR_PERM:    return "Fan control requires Administrator privileges";
        case FAN_ERR_RANGE:   return "Target speed out of safe bounds (fan cannot be stopped)";
        case FAN_ERR_IO:      return "Driver rejected fan speed change";
        default:              return "Unknown fan error";
    }
}

void sensors_cleanup(void) {
    if (g_fan_manual_active && !g_fan_persist) {
        sensors_fan_set_auto(-1);
    }

    if (g_svc_wmi) { IWbemServices_Release(g_svc_wmi); g_svc_wmi = NULL; }
    if (g_svc_lhm) { IWbemServices_Release(g_svc_lhm); g_svc_lhm = NULL; }
    if (g_svc_ohm) { IWbemServices_Release(g_svc_ohm); g_svc_ohm = NULL; }
    if (g_wbem_loc){ IWbemLocator_Release(g_wbem_loc); g_wbem_loc = NULL; }
    if (g_com_init) { CoUninitialize(); g_com_init = false; }

    if (g_pdh_query) {
        PdhCloseQuery(g_pdh_query);
        g_pdh_query = NULL;
        g_pdh_ready = false;
    }

    if (g_nvml_ready && fn_nvmlShutdown) {
        fn_nvmlShutdown();
        g_nvml_ready = false;
        g_nvml_dev = NULL;
    }
    if (g_nvml_dll) {
        FreeLibrary(g_nvml_dll);
        g_nvml_dll = NULL;
    }
    if (g_powrprof_dll) {
        FreeLibrary(g_powrprof_dll);
        g_powrprof_dll = NULL;
    }
}
