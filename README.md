# flash::bridge — Windows attention events → Linux FreeRDP SDL3 urgency bell

This repo bridges Windows 10 shell attention events to the Linux FreeRDP SDL3
client over a dynamic virtual channel (DVC) named `flash::bridge`.

```
Windows 10 session                               Linux desktop
┌──────────────────────────┐   RDP DVC         ┌──────────────────────────────┐
│ flash-agent.exe          │  flash::bridge    │ sdl-freerdp3 +               │
│  shell/WinEvent hooks    │ ────────────────> │ libflash-client.so           │
│  toast detection         │  "F\n" "W\n" "N\n"│  SDL_FlashWindow (urgency)   │
└──────────────────────────┘                   │  + window-attention bell     │
                                               └──────────────────────────────┘
```

The agent sends only a tiny event line; the payload carries no titles or
notification contents. The client rings once per complete line.

## Files

- `windows/flash_agent.c` — Windows agent (C, Win32, hidden top-level window,
  shell hook + WinEvent hooks + toast polling).
- `linux/flash_client.c` — FreeRDP 3 DVC plugin loaded with `/dvc:flash`.
- `tests/mock_dvc_test.c` — offscreen mock DVC harness (`make test`).
- `Makefile` — builds both artifacts with `zig`/`cc`.
- `bin/libflash-client.so`, `bin/flash-agent.exe` — prebuilt artifacts.

## Build

Requirements on Linux: `zig` (0.17.x used here), a C compiler, `pkg-config`,
FreeRDP 3 development files (`freerdp3`, `freerdp-client3`, `winpr3`), and SDL3
development files (`sdl3`).

```sh
make
```

This produces:

- `bin/libflash-client.so` — Linux FreeRDP DVC client plugin.
- `bin/flash-agent.exe` — Windows 10 x64 GUI-subsystem executable
  (cross-compiled with `zig cc -target x86_64-windows-gnu`).

The Windows command is equivalent to:

```sh
zig cc -target x86_64-windows-gnu -Wl,--subsystem,windows -O2 -Wall -Wextra \
  -o bin/flash-agent.exe windows/flash_agent.c -luser32 -lwtsapi32 -ldwmapi
```

## Install and run

### 1. Linux client plugin

FreeRDP's DVC loader looks up `/usr/lib/freerdp3/libflash-client.so` for
`/dvc:flash` (i.e. `$FREERDP_ADDIN_PATH` = `lib/freerdp3`).

```sh
sudo make install
# or: sudo install -Dm755 bin/libflash-client.so /usr/lib/freerdp3/libflash-client.so
```

Then connect with the **SDL3 client** and load the channel:

```sh
sdl-freerdp3 /v:windows-host /u:user /dvc:flash
```

`/dvc:flash` is required so FreeRDP loads the plugin. Use `sdl-freerdp3` (or a
FreeRDP client built with SDL3), not `xfreerdp3`/`wlfreerdp3`: the urgency
request uses the SDL3 window of the client.

For each event received, the plugin:

1. Requests desktop attention with `SDL_FlashWindow(window, SDL_FLASH_UNTIL_FOCUSED)`
   on the SDL main thread. On Wayland/SDL3 this issues an xdg-activation urgency
   request without forcing focus; on X11 it sets the urgency hint.
2. Rings an audible attention bell in a detached thread:
   `canberra-gtk-play -i window-attention`, falling back to
   `paplay /usr/share/sounds/freedesktop/stereo/window-attention.oga`, then a
   terminal BEL. Set `FLASH_BELL_SOUND=0` (or `off`, `false`, `no`, `none`) to
   disable the sound; the visual urgency request remains active.

### 2. Windows 10 agent

Copy `bin/flash-agent.exe` to the Windows 10 x64 machine and start it **in the
interactive user session** that owns the desktop (e.g. a Startup shortcut or a
Task Scheduler task at logon running as the logged-in user). Do not run it as a
Windows service in session 0 — shell hooks and RDP DVC access are per-session.

The agent is a hidden GUI app with no window or tray icon. It allows one
instance per session. Stop it with Task Manager or `taskkill /IM flash-agent.exe`.

Debug logging is optional:

```bat
set FLASH_AGENT_LOG=C:\Users\me\flash-agent.log
flash-agent.exe
```

## Events and filtering

| Line | Source | Meaning |
|------|--------|---------|
| `F\n` | `HSHELL_FLASH` | A window/taskbar button requested attention. Always forwarded. |
| `W\n` | `HSHELL_WINDOWCREATED` + `EVENT_OBJECT_SHOW` | A qualifying new top-level window appeared. |
| `N\n` | toast scan + `EVENT_OBJECT_SHOW`/`NAMECHANGE` | A Windows 10 toast notification appeared. |

### New-window (`W`) filtering

The agent seeds all windows existing at startup as already seen, so launching
it does not ring for existing windows. For a newly appearing window it requires:

- top-level root window, visible, not minimized/iconic (`IsIconic` and
  `GetWindowPlacement` checks);
- positive window rectangle;
- a frame (`WS_CAPTION`, i.e. `WS_BORDER | WS_DLGFRAME`, and not `WS_CHILD`);
- not click-through (`WS_EX_TRANSPARENT`), and not a fully transparent layered
  window (`WS_EX_LAYERED` with `LWA_ALPHA` alpha 0);
- not DWM-cloaked (`DWMWA_CLOAKED`, excludes suspended UWP and virtual-desktop
  windows on other desktops);
- not shell infrastructure (`ShellExperienceHost.exe`, `ShellHost.exe`,
  `StartMenuExperienceHost.exe`, `SearchApp.exe`, `SearchUI.exe`,
  `TextInputHost.exe`, `LockApp.exe`, `dwm.exe`) or the agent itself.

De-minimizing/restoring is suppressed: `EVENT_SYSTEM_MINIMIZESTART` and
minimized state mark the window as seen/hidden, and a short grace period after
`EVENT_SYSTEM_MINIMIZEEND` absorbs a restore `SHOW` event. A window that was
minimized before the agent started is seeded as minimized/seen.

### Windows 10 toast notifications (`N`)

Windows 10 renders toast banners via `ShellExperienceHost.exe` (or
`ShellHost.exe`) top-level `Windows.UI.Core.CoreWindow` windows. The agent
detects them by:

- monitoring `EVENT_OBJECT_SHOW` / `EVENT_OBJECT_NAMECHANGE` and polling every
  250 ms;
- checking visible, non-cloaked, root `Windows.UI.Core.CoreWindow` of
  `ShellExperienceHost.exe`/`ShellHost.exe`, with sane banner geometry
  (excludes full-screen Action Center/overlays), and title `New notification`
  (localized variants included); a title-less fallback accepts a small panel in
  the right half of the work area;
- tracking active toast HWNDs so repeated polls/hook events for the same banner
  do not re-ring, with a 250 ms burst coalescer for multiple toasts showing at
  once.

### Why not `UserNotificationListener`?

The WinRT `UserNotificationListener` API (`RequestAccessAsync`,
`NotificationChanged`, `UserNotificationChangedKind::Added`) would be a more
direct way to observe all app notifications, but it requires package identity
(MSIX or sparse package registration) plus the `userNotificationListener`
capability. An unpackaged, single Zig-cross-compiled `.exe` started from
Startup/Task Scheduler cannot use it without adding an MSIX/sparse-package
deployment step and capability declaration. The shell/WinEvent hook + toast
window detection above keeps the agent a single unpackaged executable. If MSIX
packaging is acceptable later, the toast portion can be swapped for
`UserNotificationListener` while keeping the same DVC transport.

## Verification notes

- Client plugin verified against FreeRDP 3.33.1 / SDL3 3.4.22:
  - `make` builds with no warnings; `nm -D` shows the exported `DVCPluginEntry`.
  - `make test` runs the mock DVC harness under `SDL_VIDEODRIVER=offscreen`
    (no visible desktop windows): plugin init, listener name `flash::bridge`,
    channel accept, fragmented line reassembly (`W\nF\r\nN\n` in three chunks
    produces exactly three flash attempts, while blank/overlong lines are
    dropped), and dispatching from the worker thread to the SDL main thread via
    `SDL_RunOnMainThread`. The mock uses a visible offscreen window, so
    `SDL_FlashWindow` logs the expected "not supported" warning from the
    offscreen driver on the main thread.
  - FreeRDP's real add-in loader was also exercised in a user/mount namespace
    overlay: `freerdp_load_channel_addin_entry("flash", NULL, NULL,
    FREERDP_ADDIN_CHANNEL_DYNAMIC)` resolved `DVCPluginEntry` from
    `/usr/lib/freerdp3/libflash-client.so`.
  - Wayland SDL3 source confirms `SDL_FlashWindow` maps to xdg-activation
    without a serial (urgency, no focus steal); a headless Weston run also
    verified the plugin loads and parses events under the Wayland SDL driver.
- Windows agent verified to cross-compile cleanly with Zig 0.17.1
  (`PE32+ executable (GUI) x86-64`, imports `USER32.dll`, `WTSAPI32.dll`,
  `dwmapi.dll`). Real Windows 10 runtime behavior of the shell hooks, toast
  detection, and live RDP DVC path still needs validation on a Windows 10 host.
