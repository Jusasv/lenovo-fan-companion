# Lenovo Fan Companion — tray preview 0.5

Extract the archive, then open `LenovoFanManual.exe`. Windows requests administrator approval because the existing Lenovo driver and GameZone WMI provider require it. Opening the app sends no fan commands. Close any earlier manual preview before opening this version.

- **Live telemetry & Min/Max** reads Fan 1 & Fan 2 firmware RPM (GameZone WMI) and temperatures every 2 seconds while the window is open or **Auto mode** is active. Temperature prefers LibreHardwareMonitor WMI when running, and falls back on verified `80NV / CDCN54WW` systems to the live `\_TZ.TZ00` ACPI thermal zone via native Win32 PDH (labeled **ACPI TZ00**). Before querying NVIDIA NVML/NVAPI, the app checks the GPU's Windows power state (`D0` vs `D3`) so an asleep Optimus GPU stays off (`Asleep (--)`) and is never woken up by polling. Hiding to the tray with Auto off stops polling completely so idle CPU stays near zero. Use **Reset Min/Max** to clear recorded session peaks and lows.
- **Normal** sends one EnergyDrv Normal request (or turns Turbo off if Turbo is currently active).
- **Turbo: OFF / ON** toggles sustained cooling via Lenovo GameZone `SetFanCooling(1)` / `SetFanCooling(0)`. Turbo automatically turns OFF on **Exit** or system sleep. If turning Turbo off fails, the button switches to **Retry Turbo Off** and blocks other modes until recovery succeeds.
- **Auto mode (3-stage)** watches the hottest available thermal reading using your adjustable thresholds (saved in `HKCU\Software\LenovoFanCompanion`):
  - **Quiet** (`< Quiet below`, default `50 °C`, releases at `+5 °C`): silently holds EnergyDrv Normal settle so Fan 1 stays quiet (~1000 RPM).
  - **Firmware Auto** (middle band): lets the laptop EC manage fans normally.
  - **Auto-Turbo** (`≥ Auto-Turbo at`, default `80 °C`, releases at `-6 °C`): enables `SetFanCooling(1)` under heavy load and turns it off automatically once cooled.
  - If temperature readings become unavailable, Auto immediately falls back to firmware Auto (and turns Turbo off if active).
  - Across system sleep, Auto pauses cleanly (turning Turbo off if active) and automatically resumes 3 seconds after wake once drivers and sensors settle.
  - Clicking **Normal**, **Turbo** or **Boost** turns Auto off, including its automatic Turbo. The app says so in the status box and session history, the button reads **Auto: OFF**, and the tray tooltip shows `[AUTO OFF]`. Click **Auto: OFF** to turn it back on (turn Turbo off first).
- **Boost (3s)** sends one EnergyDrv dust-removal request and attempts Normal after three seconds. **Stop** ends the wait early.
- **Close** and **Hide to tray** keep the app running in the notification area. Click its fan icon to reopen the window; right-click for controls and **Exit**. Windows may initially put the icon under the taskbar's hidden-icons arrow.
- **Exit** stops an active test and waits for restoration (`Turbo Off` or `Normal`) before quitting. If restoration fails, the window opens and stays available for retry. A stuck call, forced termination, sleep or power loss can prevent restoration; see MANUAL_TEST.md.

The app uses no temperature polling or periodic idle timer. A five-second warning timer runs only during a driver request; if the call remains pending, the window opens and reports an unknown fan state. This warning does not cancel or time out the driver call. It adds no startup task and does not install a driver or change login settings. It permits one copy per Windows session. If the notification area is unavailable, the app stays visible and Close exits instead. If Explorer restarts, the icon is registered again; failure brings back the window.

Keep your usual temperature monitor open when testing. Buttons and tray menu commands share the same serialized worker, and concurrent mode commands are disabled. Tooltips show the latest command status, not actual fan speed. There is no RPM telemetry or automatic Quiet/Gaming mode.

Controls remain restricted to model 80NV / BIOS CDCN54WW with an existing Lenovo ACPI driver. The app is unsigned; Windows security may block it on some systems. Do not disable protections to run it.

The CI `--ui-smoke-test` option exercises window/tray lifecycle with device access disabled, then exits. It is for testing only. Exit code 3 means the desktop has no accessible tray and only the window fallback was tested; code 2 means another instance prevented the UI test. The normal `--self-check` exits before any window or device access.

The initial Y700 user confirmed that closing hides the window and reopening from the tray icon works. This does not establish compatibility on other models.

## Status and session history (0.2.1 candidate)

The window distinguishes requesting Boost, waiting briefly, requesting Normal, and final acceptance/failure. Acceptance describes the driver's response, not measured fan speed.

If Normal fails, Boost stays blocked until a Normal request is accepted. Normal remains available for retry. Exit also attempts Normal while recovery is required and stays open on failure.

The last 50 events stay in memory, with local timestamps, command results, Windows error descriptions and driver-call duration. Each event is limited to 600 characters. **Copy history** copies that session text to your clipboard only when selected. Nothing is written to disk or uploaded automatically, and there is no persistent log. Review copied text before sharing it.

A five-second warning during a pending driver call shows that the request is still unresolved. It does not cancel the call or guarantee a deadline. No warning timer runs while idle.

The additional CI `--recovery-smoke-test` mode simulates a failed Normal restoration, verifies that another Boost is rejected, then verifies that an accepted Normal retry unlocks Boost. Hardware access is disabled throughout this mode and the UI is marked TEST MODE. It is not a hardware compatibility test.
