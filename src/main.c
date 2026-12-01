#include "mtop.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

volatile sig_atomic_t g_stop = 0;

static BOOL WINAPI win_ctrl_handler(DWORD ctrl_type) {
    (void)ctrl_type;
    g_stop = 1;
    return TRUE;
}

static void sleep_seconds(double sec) {
    if (sec <= 0.0) return;
    DWORD ms = (DWORD)(sec * 1000.0);
    if (ms == 0) ms = 1;
    Sleep(ms);
}
#else
#include <time.h>

volatile sig_atomic_t g_stop = 0;

static void handle_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void sleep_seconds(double sec) {
    if (sec <= 0.0) return;
    struct timespec req;
    req.tv_sec  = (time_t)sec;
    req.tv_nsec = (long)((sec - (double)req.tv_sec) * 1e9);
    while (nanosleep(&req, &req) == -1 && errno == EINTR && !g_stop) {
        /* continue sleeping remaining interval */
    }
}
#endif

static void print_usage(const char *prog) {
#ifdef _WIN32
    const char *tray_desc = "Launch Windows System Tray monitor (with dashboard toggle)";
    const char *priv_note = "Run from an Administrator terminal for manual GPU fan control:\n  mtop.exe [OPTIONS]";
#else
    const char *tray_desc = "Launch native macOS Menu Bar monitor (with dashboard toggle)";
    const char *priv_note = "Writing to AppleSMC fan keys requires root privileges:\n  sudo mtop [OPTIONS]";
#endif
    printf("Usage: %s [OPTIONS]\n"
           "Real-time macOS & Windows system monitor (CPU, frequencies, temperatures, GPU, power, processes).\n\n"
           "Options:\n"
           "  -g, --gui            Launch native desktop GUI window\n"
           "  -m, --menubar        %s (alias: --tray)\n"
           "      --tray           Alias for --menubar\n"
           "  -d, --delay SEC      Refresh interval in seconds (default: 1.0, min: 0.1)\n"
           "      --once           Take a single snapshot (~350ms delta) and print to stdout\n"
           "      --fan-rpm RPM    Set all controllable fans to manual speed (>= safe min)\n"
           "      --fan-pct PCT    Set all controllable fans to manual %% [0..100] (safe min..max)\n"
           "      --fan-auto       Restore all controllable fans to automatic control\n"
           "  -h, --help           Display this help and exit\n"
           "  -v, --version        Display version and exit\n\n"
           "Note: %s\n",
           prog, tray_desc, priv_note);
}

typedef enum {
    FAN_CMD_NONE = 0,
    FAN_CMD_RPM,
    FAN_CMD_PCT,
    FAN_CMD_AUTO
} FanCliCmd;

static int run_fan_cli(FanCliCmd cmd, double val) {
    int n = sensors_fan_get_count();
    if (n <= 0) {
        fprintf(stderr, "mtop: no controllable fans detected\n");
        return 1;
    }
    FanInfo f0;
    if (!sensors_fan_get_info(0, &f0)) {
        fprintf(stderr, "mtop: failed to read fan limits\n");
        return 1;
    }

    if (cmd == FAN_CMD_AUTO) {
        FanError err = sensors_fan_set_auto(-1);
        if (err != FAN_OK) {
            fprintf(stderr, "mtop: %s\n", sensors_fan_strerror(err));
            return 1;
        }
        printf("Fans restored to AUTO control.\n");
        return 0;
    }

    const char *unit = f0.is_percent ? "%" : " RPM";
    double target_rpm = val;
    if (cmd == FAN_CMD_PCT) {
        if (val < 0.0 || val > 100.0) {
            fprintf(stderr, "mtop: --fan-pct must be between 0 and 100 (0%% = safe min %.0f%s, fan cannot be stopped)\n",
                    f0.safe_min_rpm, unit);
            return 1;
        }
        target_rpm = f0.safe_min_rpm + (val / 100.0) * (f0.max_rpm - f0.safe_min_rpm);
    }

    if (target_rpm < f0.safe_min_rpm || (f0.max_rpm > 0.0 && target_rpm > f0.max_rpm)) {
        fprintf(stderr, "mtop: target %.0f%s is out of safe bounds [%.0f .. %.0f%s] (fan cannot be stopped)\n",
                target_rpm, unit, f0.safe_min_rpm, f0.max_rpm, unit);
        return 1;
    }

    sensors_fan_set_persist(true);
    double applied = 0.0;
    FanError err = sensors_fan_set_manual(-1, target_rpm, &applied);
    if (err != FAN_OK) {
        fprintf(stderr, "mtop: %s\n", sensors_fan_strerror(err));
        return 1;
    }
    printf("All %d fan(s) set to manual %.0f%s (safe range %.0f..%.0f%s). Use --fan-auto to restore automatic control.\n",
           n, applied, unit, f0.safe_min_rpm, f0.max_rpm, unit);
    return 0;
}

int main(int argc, char **argv) {
    double delay_sec = 1.0;
    bool once = false;
    bool use_gui = false;
    bool use_menubar = false;
    FanCliCmd fan_cmd = FAN_CMD_NONE;
    double fan_val = 0.0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
            printf("mtop %s\n", MTOP_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--once") == 0) {
            once = true;
        } else if (strcmp(argv[i], "-g") == 0 || strcmp(argv[i], "--gui") == 0) {
            use_gui = true;
        } else if (strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--menubar") == 0 || strcmp(argv[i], "--tray") == 0) {
            use_menubar = true;
        } else if (strcmp(argv[i], "--fan-auto") == 0) {
            if (fan_cmd != FAN_CMD_NONE) {
                fprintf(stderr, "mtop: specify only one of --fan-rpm, --fan-pct, or --fan-auto\n");
                return 1;
            }
            fan_cmd = FAN_CMD_AUTO;
        } else if (strcmp(argv[i], "--fan-rpm") == 0 || strcmp(argv[i], "--fan-pct") == 0) {
            if (fan_cmd != FAN_CMD_NONE) {
                fprintf(stderr, "mtop: specify only one of --fan-rpm, --fan-pct, or --fan-auto\n");
                return 1;
            }
            bool is_pct = (strcmp(argv[i], "--fan-pct") == 0);
            if (i + 1 >= argc) {
                fprintf(stderr, "mtop: %s requires an argument\n", argv[i]);
                return 1;
            }
            char *end = NULL;
            double v = strtod(argv[++i], &end);
            if (!end || *end != '\0') {
                fprintf(stderr, "mtop: invalid numeric value '%s'\n", argv[i]);
                return 1;
            }
            fan_cmd = is_pct ? FAN_CMD_PCT : FAN_CMD_RPM;
            fan_val = v;
        } else if (strcmp(argv[i], "-d") == 0 || strcmp(argv[i], "--delay") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "mtop: %s requires an argument\n", argv[i]);
                return 1;
            }
            char *end = NULL;
            double v = strtod(argv[++i], &end);
            if (!end || *end != '\0' || v < 0.1 || v > 60.0) {
                fprintf(stderr, "mtop: invalid delay '%s' (must be 0.1..60.0)\n", argv[i]);
                return 1;
            }
            delay_sec = v;
        } else {
            fprintf(stderr, "mtop: unrecognized option '%s'\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

#ifdef _WIN32
    SetConsoleCtrlHandler(win_ctrl_handler, TRUE);
#else
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
#endif

    SystemSnapshot *snap = calloc(1, sizeof(SystemSnapshot));
    if (!snap) {
        fprintf(stderr, "mtop: out of memory\n");
        return 1;
    }

    sensors_init();

    int rc = 0;
    if (fan_cmd != FAN_CMD_NONE) {
        rc = run_fan_cli(fan_cmd, fan_val);
        free(snap);
        sensors_cleanup();
        return rc;
    }

    sysinfo_init(snap);

    if (once) {
        double dt = 0.35;
        sleep_seconds(dt);
        sensors_sample(snap, dt);
        sysinfo_sample(snap, dt);
        ui_print_once(snap);
    } else if (use_menubar) {
        sleep_seconds(0.25);
        rc = menubar_run(snap, delay_sec);
    } else if (use_gui) {
        sleep_seconds(0.25);
        rc = gui_run(snap, delay_sec);
    } else {
        sleep_seconds(0.25);
        rc = ui_run(snap, delay_sec);
    }

    free(snap);
    sysinfo_cleanup();
    sensors_cleanup();
    return rc;
}
