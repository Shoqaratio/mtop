# mtop

A fast, native C11 / Objective-C CLI (`ncurses`) and desktop GUI (`AppKit`) system monitor for macOS and Apple Silicon (`htop`-style process list + real-time CPU frequencies, temperatures, GPU, power, memory, I/O, and safe manual fan control).

## Features

- **Triple Mode (CLI TUI + Native macOS GUI + Menu Bar)**: Run in any terminal (`mtop`), open the native dark translucent macOS window (`mtop --gui`), or keep a lightweight live readout in your macOS menu bar (`mtop --menubar`) with a one-click dashboard toggle and fan presets.

- **Per-Core & Per-Cluster CPU + Live Frequencies (`MHz`)** via `IOReport` and `pmgr` DVFS tables, supporting both 2-tier and 3-tier Apple Silicon chips (`Super`, `Performance`, `Efficiency` on Apple M6).
- **GPU Telemetry** via `IOReport` (`GPU Stats` + `Energy Model`): utilization (`%`), frequency (`MHz`), and power (`W`).
- **Live Thermal Sensors (`°C`)** via `IOHIDEventSystemClient`: SoC die avg/min/max, board/PMU average, SSD/NAND temperature, plus an expandable per-sensor view (`t`).
- **Power & Fan Monitoring** via `AppleSMC`: total system power (`W`) and fan speed (`RPM`, target, mode).
- **Safe Manual Fan Control** (with `sudo`):
  - Enforces a mandatory non-zero minimum RPM floor (`max(F0Mn, 1000)` RPM — fans can never be stopped).
  - Automatic thermal failsafe at `95 °C` (reverts to `AUTO` in TUI mode).
  - Automatic restoration to `AUTO` when exiting the interactive TUI.
- **Memory, Swap, Network & Disk I/O**: detailed `App`/`Wired`/`Compressed`/`Cached` memory bar, swap, interface throughput, and block storage read/write rates.
- **Interactive Process Table** via `libproc`: sort, filter, pause, refresh rate adjustment, and `SIGTERM`/`SIGKILL` with confirmation.

## Installation

### Homebrew
```bash
brew install Shoqaratio/tap/mtop
```

### From Source
Requires Xcode Command Line Tools (`clang`, `make`, `ncurses`, CoreFoundation, IOKit):
```bash
make
sudo make install
```

## Usage

```bash
mtop                  # Launch interactive CLI monitor (1.0s refresh, no sudo needed)
mtop --gui            # Launch native macOS GUI window (-g)
mtop --menubar        # Launch macOS Menu Bar monitor (-m; use `&` for background)
mtop -d 0.5           # Set refresh interval to 0.5s
mtop --once           # Print a single telemetry snapshot to stdout
```

### Fan Control (requires `sudo`)
```bash
sudo mtop             # Interactive CLI with fan controls enabled
sudo mtop --gui       # Native GUI with live fan slider & presets enabled
sudo mtop --menubar   # Menu Bar monitor with quick fan presets & Auto toggle
sudo mtop --fan-rpm 2500
sudo mtop --fan-pct 50
sudo mtop --fan-auto
```

## Keyboard Shortcuts

| Key | Action |
| --- | --- |
| `↑`/`↓`, `j`/`k`, `PgUp`/`PgDn`, `g`/`G` | Navigate process list |
| `/` (`Esc` to clear) | Filter processes by name, command, user, or PID |
| `c` / `m` / `p` / `i` / `n` | Sort by `CPU%`, `MEM%`, `PID`, `TIME+`, or `NAME` |
| `r` | Reverse sort order |
| `t` | Toggle detailed Thermal Sensors panel |
| `f` | Toggle Fan Control panel |
| `[` / `]` or `{` / `}` | Decrease / increase fan target by `200` or `500` RPM |
| `1`–`5` (in Fan panel) / `a` | Fan presets (`Min`, `25%`, `50%`, `75%`, `Max`) / `AUTO` mode |
| `x` / `X` | Send `SIGTERM` / `SIGKILL` to selected process (with confirmation) |
| `Space` | Pause / Resume updates |
| `+` / `-` | Faster / Slower refresh rate |
| `h` / `?` | Help overlay |
| `q` / `F10` | Quit |

## License

MIT — see [LICENSE](LICENSE).
