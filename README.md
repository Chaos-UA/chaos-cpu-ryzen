# Chaos CPU Tray

Lightweight C++ (Win32, no frameworks) tray application that applies Ryzen APU
power/temperature limits to the AMD SMU through the **PawnIO** driver — the same
driver Universal x86 Tuning Utility uses. One cached device handle, no
subprocesses, and no periodic hardware polling beyond an optional heartbeat.
On supported Lenovo Legion systems, an optional WMI event listener detects
thermal-mode changes.

## Screenshot

![ChaosCPU settings window](assets/app.png)

Message IDs and the MP1 mailbox protocol are from FlyGoat/RyzenAdj (`lib/api.c`,
`lib/nb_smu_ops.c`); the PawnIO wire protocol (`\\.\PawnIO`, IOCTLs 0x821/0x841)
is from namazso/PawnIOLib.

## Supported CPUs

The **PawnIO driver is generic** (AMD + Intel + EC/SMBus modules, maintained by
namazso); this **app** is Ryzen-SMU specific and currently supports only the
mobile APUs whose MP1 mailbox + message IDs are verified:

| Codename | This app | Examples |
|---|---|---|
| **Cezanne** | ✅ supported | Ryzen 7 5800H, Ryzen 5 5600H/5600U, 5700U-class refresh parts |
| **Renoir** | ✅ supported | Ryzen 7 4800H, 5 4600H, 4700U/4500U |
| **Lucienne** | ✅ supported | Ryzen 7 5700U, 5 5600U (Renoir refresh) |
| Rembrandt, Phoenix/Phoenix2, HawkPoint, Strix*, Mendocino, Vangogh, Mero… | detected, not yet supported (different mailbox addresses/message IDs) | 6800H, 7940HS, etc. |
| Vermeer, Raphael, Dragon Range, Genoa/Turin (desktop/server) | detected, not yet supported (PSMU/PBO command set, different from APU MP1) | Ryzen 5 5600 (desktop, no "H"), 7950X |
| Matisse, Zen/Zen+ desktop & HEDT, Milan/Rome/Naples EPYC, Carrizo… | detected, not yet supported (older/other SMU variants) | — |
| Non-AMD (Intel etc.) | RyzenSMU module rejects it; PawnIO itself works via Intel modules in other apps | — |

On an unsupported CPU the app shows the detected codename in the driver-status
line and refuses to send commands. Adding a family = adding its mailbox
addresses + message-ID table from RyzenAdj `lib/api.c` (no driver change needed).

## Build

Requirements: Visual Studio 2026 (or 2022) with the C++ workload, x64.

**Easiest:** double-click (or run from a terminal):

```bat
build.bat
```

It finds CMake/VS automatically, downloads `RyzenSMU.bin` if missing, refuses
to build while the tray app is running (it would lock the exe), and pauses at
the end so double-click users see the result. Pass `nopause` to skip the pause.

**One-click rebuild + restart:**

```bat
build-start.bat
```

Stops the running instance first (requesting elevation via UAC if the running
copy is elevated and can't be stopped normally), then builds and launches the
fresh exe (which self-elevates as usual). `build-debug-start.bat` is the same
one-click flow with the logging flavor compiled in (`build-debug.bat`).

Equivalent PowerShell route:

```powershell
# 1. Fetch the official signed RyzenSMU.bin module (once)
powershell -ExecutionPolicy Bypass -File scripts\download_modules.ps1

# 2. Build Release
powershell -ExecutionPolicy Bypass -File scripts\build.ps1
# -> build\Release\ChaosCPU.exe (+ RyzenSMU.bin copied next to it)
```

## Run (elevation matters)

Talking to the driver requires Administrator. **The app elevation itself on
start**: launching it non-elevated spawns an elevated copy via UAC
(`--elevated-restart`) and the original instance exits; if no instance is
running and UAC is cancelled, it continues non-elevated with an orange
driver-status warning. Escape hatches for tests/dev: launch with
`--no-elevate` or set `CHAOS_CPU_NO_ELEVATE=1`.

For unattended logon startup, a Scheduled Task (*Run with highest
privileges* → `ChaosCPU.exe`) starts it elevated with no UAC prompt at all.

## Power efficiency mode

At startup the process puts itself into Windows **power efficiency (EcoQoS)**
mode — same combination as ChaosPlay's `ProcessEfficiencyService`:
`SetProcessInformation(ProcessPowerThrottling)` with execution-speed only,
plus `IDLE` priority class (the worker thread is already lowest-priority).
Result is logged to `chaos-cpu.log`.
The app also asks Windows to trim its working set 6 seconds after startup
and 6 seconds after the settings window is closed.
Caveat: EcoQoS can coalesce timer wakeups, so a 1 s heartbeat may drift
slightly; at the 10 s default it's a non-issue.

Note on Task Manager's green leaf: Windows classifies a process with a
visible, focused window as High/Medium QoS (see Microsoft's *Quality of
Service* docs), so the efficiency leaf only shows while the settings window
is closed — opening it hides the leaf by design. Also,
Task Manager running non-elevated may not be able to read the throttling
state of this elevated app; run Task Manager as Administrator (or check
`chaos-cpu.log`, which records the queried-back masks/priority at startup).

## Debug logging

Logging comes in two flavors, chosen at build time:

- **`build.bat` (default): no logging code at all.** The binary contains
  no log-writing code — log call sites are compiled out entirely (their
  arguments are never even evaluated) and the settings window has no
  debug checkbox. One exception: a crash still writes a minidump next to
  the exe (crash-only path, zero cost otherwise), just
  without log lines.
- **`build-debug.bat`: logging compiled in and enabled** (same optimized
  Release binary otherwise). Its window title includes **(Debug build)**;
  runtime log output is written next to `ChaosCPU.exe` as `chaos-cpu.log`.
  Crash diagnostics (minidump + `CRASH` stack trace) are also enabled.

The app lives in the tray; opening its settings creates the window, and closing
it destroys the window and releases its UI resources. **Exit** is in the tray
right-click menu.

## Features

- **Profiles** (stored next to `ChaosCPU.exe` in `settings.ini`):
  starter profiles `AC` (35 W) and `Battery` (15 W), both with an 85 °C APU
  skin limit. Max CPU temp and APU skin temp are enabled by default; other
  settings start unchecked. The tray's **Profiles** submenu can select and
  apply profiles directly.
- **Per-setting checkboxes** — only checked settings are sent to the SMU:
  max CPU temp (Tctl), APU skin temp, STAPM limit, fast/slow PPT limits, STAPM/slow times.
  Tooltips explain each setting. **Save** stores edits and applies them immediately
  when the selected profile is active. **Apply** saves and applies the selected
  profile; **Revert** restores its saved values.
- **New profile from current values**, Save, Rename, and Delete (disabled when
  only one profile remains).
- **Auto-switch by power source**: assign a profile for AC power and another for
  battery; the app watches `WM_POWERBROADCAST` and switches automatically.
  On resume from sleep or hibernation, it rechecks the power source, reapplies
  the appropriate profile, and reports whether it resumed on AC or battery.
  Lenovo thermal-mode changes are also detected when the WMI provider exists;
  the app reapplies its current profile after the mode transition, so its SMU
  limits can override limits applied by Lenovo.
- **Autostart with Windows**: registers a sign-in task with highest privileges,
  avoiding a UAC prompt on each sign-in. Enabling it requires administrator approval.
  The checkbox is enabled only when the task targets this executable; stale tasks
  whose executable is missing are removed automatically.
- **Lenovo Legion thermal-mode changes**: when Lenovo's
  `LENOVO_GAMEZONE_THERMAL_MODE_EVENT` WMI event is available, the app shows a
  green listener-active line outside the power-source auto-switch section and
  reapplies the active profile on thermal-mode changes, regardless of whether
  auto-switch is enabled. The indicator is hidden when the Lenovo WMI provider
  is unavailable. Each immediate profile apply also gets one silent 5 s
  safeguard re-apply; a newer apply restarts that timer.
- **Periodic re-apply (heartbeat)**: optional, **off by default**, 10 s default
  interval (1 s minimum). Applies are silent; manual, profile-change, and
  Lenovo thermal-mode applies toast.
- **Driver status on open**: healthy connected status is hidden; missing driver
  shows a red warning and **Download PawnIO driver…** button
  (→ <https://github.com/namazso/PawnIO.Setup/releases/latest>). Other unavailable
  states show an amber warning.
- **App identity**: the settings title and tray tooltip include the active
  profile name; debug builds append `(Debug build)` to the settings title.
- **Toast notification** at bottom-center on manual/auto profile apply:
  layered window, fades in, holds ~3 s, fades out. Lenovo thermal-mode changes
  also toast once; heartbeat and 5 s safeguard re-applies don't toast.
- The window title and tray tooltip show the active profile and its latest apply
  time. The tray menu provides profile selection; applying is available from
  the settings window.

## Design notes

- `PawnIoClient` — one `\\.\PawnIO` handle, `DeviceIoControl` load/execute
  per the official PawnIOLib protocol. Opened+loaded **once**; reused for life.
- `SmuService` — loads the signed `RyzenSMU.bin` once, probes the CPU codename,
  then drives the MP1 mailbox (`0x3B10528/0x3B10564/0x3B10998`) register-by-register
  through the module's range-checked `ioctl_read/write_smu_register`
  (the same pattern UXTU's RyzenSmu uses; batch-serialized behind the
  `Global\Access_PCI` mutex so concurrent tools can't interleave commands).
  STAPM falls back to PSMU msg `0x31` if MP1 rejects it (RyzenAdj behaviour).
- `AppController` — owns profile/config state, the SMU service, worker,
  power-source handling, and the Lenovo listener. It exposes snapshots and
  commands to the settings window; listeners keep running while that window
  is destroyed.
- Controller worker — single low-priority thread, `condition_variable` sleep:
  wakes on manual apply / power change / config change / Lenovo thermal-mode
  event, or every heartbeat interval when enabled. Immediate applies schedule a
  silent one-shot retry after 5 s, replaced by a newer apply. No file IO or UI
  posts on successful heartbeat ticks or the safeguard retry.
- `LenovoThermalModeListener` — optional `root\\WMI` event subscription for
  `LENOVO_GAMEZONE_THERMAL_MODE_EVENT`; unavailable providers are ignored and
  do not affect the existing power-source or heartbeat behavior.
- Deliberately omitted in v1: Curve Optimizer and cHTC-temp — the CO value
  encoding is not used by RyzenAdj's CLI path in a way verified here, and CO
  already fails (SMU rejected) on the 5800H test machine. Add only with a
  verified encoding.

## Driver

PawnIO official edition (signed), installer from <https://pawnio.eu> /
<https://github.com/namazso/PawnIO.Setup/releases>. The app's Download button
opens that page. Do not use the unsigned "unrestricted" edition.

Log file: `chaos-cpu.log` next to `ChaosCPU.exe`.

## Icon

`assets/chaos-cpu-icon.png` (1254×1254, transparent background) is sliced into
`assets/chaos-cpu.ico` by `scripts/make_icon.py` (Pillow; entries
16/20/24/32/40/48/64/128/256, with a center-chip crop for ≤24 px tray sizes).
The `.ico` is embedded via `src/app.rc` and used for the tray icon, window
title/taskbar icon, and the exe file icon in Explorer. Regenerate after
changing the source PNG:

```powershell
python scripts\make_icon.py
```
