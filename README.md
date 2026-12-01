# mtop

A fast, native C11 / Objective-C system monitor for **macOS (Apple Silicon & Intel)** and **Windows x64** (`htop`-style CLI + native desktop GUI + Menu Bar / System Tray + live CPU frequencies, temperatures, GPU, power, memory, I/O, and safe manual fan control).

## Features

- **Triple Mode on Both Platforms**:
  - **CLI TUI (`mtop` / `mtop.exe`)**: interactive `htop`-style terminal UI (`ncurses` on macOS, VT100 console on Windows).
  - **Native Desktop GUI (`--gui` / `-g`)**: dark translucent macOS `AppKit` window or double-buffered Win32 dark window with live sparkline graphs, interactive fan slider, and sortable tables.
  - **Menu Bar / System Tray (`--menubar` / `--tray` / `-m`)**: lightweight live readout in the macOS menu bar or Windows System Tray with one-click dashboard toggle and quick fan presets.
- **Per-Core & Per-Cluster CPU + Live Frequencies (`MHz`)**:
  - **macOS**: `IOReport` + `pmgr` DVFS tables (including 3-tier Apple M6 `Super` / `Performance` / `Efficiency`).
  - **Windows**: `NtQuerySystemInformation` + `CallNtPowerInformation` + PDH processor performance counters.
- **GPU Telemetry**:
  - **macOS**: `IOReport` (`GPU Stats` + `Energy Model`: utilization `%`, `MHz`, `W`).
  - **Windows**: NVIDIA NVML (`nvml.dll` for utilization `%`, clock `MHz`, temperature `°C`, power `W`, and fan `%`), with PDH GPU Engine fallback for Intel/AMD GPUs.
- **Live Thermal Sensors (`°C`) & Power**:
  - **macOS**: `IOHIDEventSystemClient` (SoC die, board, SSD/NAND) + `AppleSMC` system power & fan RPM.
  - **Windows**: WMI `LibreHardwareMonitor` / `OpenHardwareMonitor` (CPU/GPU/SSD temps, package power, fans) + built-in `MSAcpi_ThermalZoneTemperature`.
- **Safe Manual Fan Control** (with `sudo` on macOS, or Administrator + NVIDIA NVML on Windows):
  - Enforces a mandatory non-zero minimum floor (`max(F0Mn, 1000)` RPM on macOS; `30%` on Windows NVML — fans can never be stopped).
  - Automatic thermal failsafe at `95 °C` and automatic restoration to `AUTO` when exiting interactive/GUI/Tray modes.
- **Memory, Pagefile/Swap, Network & Disk I/O + Interactive Process Table**.

## Installation

### macOS — Homebrew
```bash
brew install Shoqaratio/tap/mtop
```

### macOS — From Source
Requires Xcode Command Line Tools:
```bash
make
sudo make install
```

### Windows x64 — Prebuilt Binary
Download `mtop-windows-x64.exe` from the [GitHub Releases](https://github.com/Shoqaratio/mtop/releases) page (standalone executable, zero external DLL dependencies).

### Windows x64 — Build or Cross-Compile
Cross-compile `mtop.exe` from macOS/Linux (requires `mingw-w64`):
```bash
make windows
```
Or build natively on Windows using MSYS2 (`MINGW64`):
```bash
make
```

## Usage

```bash
mtop                  # Launch interactive CLI monitor (1.0s refresh)
mtop --gui            # Launch native desktop GUI window (-g)
mtop --menubar        # Launch macOS Menu Bar / Windows System Tray (--tray, -m)
mtop -d 0.5           # Set refresh interval to 0.5s
mtop --once           # Print a single telemetry snapshot to stdout
```

### Fan Control (requires `sudo` on macOS / Administrator on Windows)
```bash
sudo mtop             # Interactive CLI with fan controls enabled
sudo mtop --gui       # Native GUI with live fan slider & presets enabled
sudo mtop --menubar   # Menu Bar / Tray monitor with quick fan presets & Auto
sudo mtop --fan-rpm 2500
sudo mtop --fan-pct 50
sudo mtop --fan-auto
```

## Keyboard Shortcuts (CLI)

| Key | Action |
| --- | --- |
| `↑`/`↓`, `j`/`k`, `PgUp`/`PgDn`, `g`/`G` | Navigate process list |
| `/` (`Esc` to clear) | Filter processes by name, command, user, or PID |
| `c` / `m` / `p` / `i` / `n` | Sort by `CPU%`, `MEM%`, `PID`, `TIME+`, or `NAME` |
| `r` | Reverse sort order |
| `t` | Toggle detailed Thermal Sensors panel |
| `f` | Toggle Fan Control panel |
| `[` / `]` or `{` / `}` | Decrease / increase fan target |
| `1`–`5` (in Fan panel) / `a` | Fan presets (`Min`, `25%`, `50%`, `75%`, `Max`) / `AUTO` mode |
| `x` / `X` | Terminate selected process (with confirmation) |
| `Space` | Pause / Resume updates |
| `+` / `-` | Faster / Slower refresh rate |
| `h` / `?` | Help overlay |
| `q` / `F10` | Quit |

## License

MIT — see [LICENSE](LICENSE).
