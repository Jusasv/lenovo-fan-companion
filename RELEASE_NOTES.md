# v0.5.3 — Visible Auto OFF Status

A lightweight, self-contained native Windows x64 tray companion for the **Lenovo IdeaPad Y700-15ISK (`80NV` / BIOS `CDCN54WW`)**, tested on Windows 11 25H2 with Lenovo ACPI driver `15.10.28.170`. Controls remain safely restricted to `80NV / CDCN54WW`.

## Downloads

- **`LenovoFanCompanion-0.5.3-windows-x64.zip`** — tray & cooling app (`LenovoFanManual.exe`).
- **`LenovoFanCompanion-diagnostics-0.5.3-windows-x64.zip`** — read-only hardware/sensor scanner (`LenovoFanCompanion.exe`).
- **`SHA256SUMS.txt`** — SHA-256 checksums for both archives (verifies file integrity; binaries are unsigned).

Requires the existing Lenovo ACPI virtual power driver (`EnergyDrv`) and administrator approval. No Electron, .NET, WebView2, background monitor apps, or bundled kernel drivers are required.

## New in 0.5.3

- **Auto OFF is always visible** — the button reads **Auto: OFF** (or **Auto: PAUSED** during sleep), the tray tooltip shows `[AUTO OFF]`, and the tray menu states whether Auto is on or off.
- **The app says when a click ended Auto** — Normal, Turbo and Boost have always turned Auto off, including its automatic Turbo. The status box now says so and how to turn Auto back on, and the session history names the button.
- **Failed resume is recorded** — if Auto cannot resume after sleep, the session history says it is off.
- Fan commands, temperature thresholds and Auto rules are unchanged from 0.5.2.

## Highlights

- **Automatic resume after sleep/wake** — when **Auto mode** is active, sleeping safely pauses Auto and restores Turbo OFF, then automatically waits 3 seconds after wake for ACPI/WMI/PDH providers to settle before resuming Auto mode and revalidating live sensors.
- **Embedded multi-resolution app icon** — custom anti-aliased dark slate/teal fan icon (`16×16` to `256×256`) compiled directly into `LenovoFanManual.exe` and `LenovoFanCompanion.exe` for Explorer, Desktop, Taskbar, and Tray.
- **Modern dark native Win32 UI** — double-buffered GDI rendering, dark title bar, dark scrollbar, and 2×2 telemetry cards while keeping the native lightweight memory/CPU footprint.
- **Live telemetry & Min/Max tracking** — Fan 1 & Fan 2 firmware RPM (GameZone WMI), live thermal reading (LibreHardwareMonitor WMI when running, with automatic fallback to native Win32 PDH `ACPI TZ00` on verified Y700), and **Reset Min/Max**.
- **Optimus-safe GPU detection** — checks the NVIDIA adapter's Windows power state (`D0` vs `D3`) before calling NVML/NVAPI so an asleep GTX 960M stays off (`Asleep (--)`) and is never woken by polling.
- **Sustained Turbo toggle (`Turbo: OFF / ON`)** — uses verified Lenovo GameZone `SetFanCooling(1)` / `SetFanCooling(0)` (ramping both fans over 4000 RPM without dust-removal cycling), with automatic restore to OFF on Exit or Sleep and recovery lockout on failure.
- **3-stage Auto mode with saved thresholds** — adjustable `-` / `+` thresholds persisted in `HKCU\Software\LenovoFanCompanion`:
  - **Quiet** (`< 50 °C` default, `+5 °C` hysteresis): silently holds `EnergyDrv Normal` settle (Fan 1 ~1000 RPM).
  - **Firmware Auto** (middle band): lets the laptop EC manage fans normally.
  - **Auto-Turbo** (`≥ 80 °C` default, `-6 °C` hysteresis): engages `SetFanCooling(1)` under heavy load and releases automatically when cool, with immediate fallback if sensors become unavailable.
- **Zero-polling tray idle** — hiding to the tray with Auto mode off stops telemetry timers completely.

## Limits & Notes

- Controls are gated to `80NV / CDCN54WW`. Owners of other Y700 / IdeaPad variants can run the read-only diagnostics build and share a redacted report in an issue.
- On the Y700, `EnergyDrv Normal` lowers Fan 1 (~1000 RPM) while the EC keeps Fan 2 at its ~2300–2400 RPM baseline; `Turbo` ramps both fans past 4000 RPM. Per-fan arbitrary 0–100% speed sliders are not exposed by the verified firmware interfaces.
- Unsigned build: Windows SmartScreen may warn; do not disable security protections.

Source and documentation: https://github.com/Jusasv/lenovo-fan-companion
