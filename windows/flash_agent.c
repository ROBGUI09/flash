/*
 * Windows 10 side of the "flash::bridge" dynamic virtual channel.
 *
 * Cross-compile from Linux with Zig:
 *   zig cc -target x86_64-windows-gnu -Wl,--subsystem,windows -O2 -Wall -Wextra \
 *       -o flash-agent.exe flash_agent.c -luser32 -lwtsapi32 -ldwmapi
 *
 * Sends one short line per event over the DVC:
 *   F\n  HSHELL_FLASH
 *   W\n  new framed, non-click-through window appeared (not de-minimized)
 *   N\n  Windows 10 toast notification appeared
 *
 * The client side only needs the event, not titles or notification contents.
 */

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <wtsapi32.h>
#include <dwmapi.h>

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#ifndef HSHELL_WINDOWCREATED
#define HSHELL_WINDOWCREATED 1
#endif
#ifndef HSHELL_WINDOWDESTROYED
#define HSHELL_WINDOWDESTROYED 2
#endif
#ifndef HSHELL_FLASH
#define HSHELL_FLASH 0x8006
#endif

#define FLASH_DVC_NAME "flash::bridge"

#define MAX_TRACKED_WINDOWS 4096
#define MAX_ACTIVE_TOASTS 32
#define RESTORE_SUPPRESS_MS 1500

typedef struct
{
	HWND hwnd;
	BOOL seen_visible;
	BOOL minimized;
	DWORD minimize_end_tick;
} WIN_TRACK;

typedef struct
{
	HWND hwnds[MAX_ACTIVE_TOASTS];
	size_t count;
} TOAST_SCAN;

static UINT g_shell_msg = 0;
static HANDLE g_dvc = NULL;
static HWND g_agent_hwnd = NULL;
static HANDLE g_instance_mutex = NULL;
static DWORD g_self_pid = 0;

static WIN_TRACK g_tracked[MAX_TRACKED_WINDOWS];
static size_t g_tracked_count = 0;

static HWND g_active_toasts[MAX_ACTIVE_TOASTS];
static size_t g_active_toast_count = 0;
static DWORD g_last_toast_tick = 0;

static HWINEVENTHOOK g_hook_show = NULL;
static HWINEVENTHOOK g_hook_hide = NULL;
static HWINEVENTHOOK g_hook_destroy = NULL;
static HWINEVENTHOOK g_hook_namechange = NULL;
static HWINEVENTHOOK g_hook_min_start = NULL;
static HWINEVENTHOOK g_hook_min_end = NULL;

static void agent_log(const char* fmt, ...)
{
	const char* path = getenv("FLASH_AGENT_LOG");
	if (!path || !path[0])
		return;

	FILE* file = fopen(path, "a");
	if (!file)
		return;

	va_list ap;
	va_start(ap, fmt);
	vfprintf(file, fmt, ap);
	va_end(ap);
	fputc('\n', file);
	fclose(file);
}

/* ------------------------- DVC transport ------------------------- */

static BOOL dvc_ensure_open(void)
{
	if (g_dvc)
		return TRUE;

	g_dvc = WTSVirtualChannelOpenEx(WTS_CURRENT_SESSION, FLASH_DVC_NAME,
	                                WTS_CHANNEL_OPTION_DYNAMIC |
	                                    WTS_CHANNEL_OPTION_DYNAMIC_PRI_MED);
	if (!g_dvc)
		agent_log("DVC open failed: %lu", (unsigned long)GetLastError());
	return g_dvc != NULL;
}

static void dvc_send(char event)
{
	if (!dvc_ensure_open())
		return;

	char line[2] = { event, '\n' };
	DWORD written = 0;
	if (!WTSVirtualChannelWrite(g_dvc, line, (ULONG)sizeof(line), &written) ||
	    written != sizeof(line))
	{
		agent_log("DVC write failed: err=%lu written=%lu", (unsigned long)GetLastError(),
		          (unsigned long)written);
		WTSVirtualChannelClose(g_dvc);
		g_dvc = NULL;
		return;
	}

	agent_log("DVC sent %c", event);
}

/* ------------------------- process helpers ----------------------- */

static BOOL wstr_ieq(const wchar_t* a, const wchar_t* b)
{
	return CompareStringOrdinal(a, -1, b, -1, TRUE) == CSTR_EQUAL;
}

static BOOL get_process_basename(DWORD pid, wchar_t* out, size_t cch)
{
	if (pid == 0 || cch == 0)
		return FALSE;

	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (!process)
		return FALSE;

	wchar_t path[1024];
	DWORD size = (DWORD)(sizeof(path) / sizeof(path[0]));
	const BOOL ok = QueryFullProcessImageNameW(process, 0, path, &size);
	CloseHandle(process);
	if (!ok)
		return FALSE;

	const wchar_t* base = path;
	for (const wchar_t* p = path; *p; ++p)
	{
		if (*p == L'\\' || *p == L'/')
			base = p + 1;
	}

	wcsncpy(out, base, cch - 1);
	out[cch - 1] = L'\0';
	return TRUE;
}

static BOOL window_is_shell_ui_or_self(HWND hwnd)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid == g_self_pid)
		return TRUE;

	wchar_t name[128];
	if (!get_process_basename(pid, name, sizeof(name) / sizeof(name[0])))
		return FALSE;

	static const wchar_t* const ignored[] = {
		L"ShellExperienceHost.exe", L"ShellHost.exe",       L"StartMenuExperienceHost.exe",
		L"SearchApp.exe",           L"SearchUI.exe",        L"TextInputHost.exe",
		L"LockApp.exe",             L"dwm.exe",
	};

	for (size_t i = 0; i < sizeof(ignored) / sizeof(ignored[0]); i++)
	{
		if (wstr_ieq(name, ignored[i]))
			return TRUE;
	}
	return FALSE;
}

/* ------------------------- window tracking ----------------------- */

static WIN_TRACK* track_find(HWND hwnd)
{
	for (size_t i = 0; i < g_tracked_count; i++)
	{
		if (g_tracked[i].hwnd == hwnd)
			return &g_tracked[i];
	}
	return NULL;
}

static void track_remove_at(size_t index)
{
	if (index >= g_tracked_count)
		return;
	g_tracked[index] = g_tracked[g_tracked_count - 1];
	g_tracked_count--;
}

static void track_remove(HWND hwnd)
{
	WIN_TRACK* entry = track_find(hwnd);
	if (!entry)
		return;
	track_remove_at((size_t)(entry - g_tracked));
}

static WIN_TRACK* track_add(HWND hwnd, BOOL seen_visible)
{
	WIN_TRACK* entry = track_find(hwnd);
	if (entry)
	{
		entry->seen_visible = entry->seen_visible || seen_visible;
		return entry;
	}

	if (g_tracked_count >= MAX_TRACKED_WINDOWS)
	{
		for (size_t i = 0; i < g_tracked_count; i++)
		{
			if (!IsWindow(g_tracked[i].hwnd))
			{
				track_remove_at(i);
				break;
			}
		}
		if (g_tracked_count >= MAX_TRACKED_WINDOWS)
			return NULL;
	}

	entry = &g_tracked[g_tracked_count++];
	memset(entry, 0, sizeof(*entry));
	entry->hwnd = hwnd;
	entry->seen_visible = seen_visible;
	return entry;
}

static BOOL is_root_window(HWND hwnd)
{
	return hwnd != NULL && GetAncestor(hwnd, GA_ROOT) == hwnd;
}

static BOOL is_cloaked(HWND hwnd)
{
	DWORD cloaked = 0;
	const HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
	return SUCCEEDED(hr) && cloaked != 0;
}

static BOOL has_frame(HWND hwnd)
{
	const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
	if ((style & WS_CHILD) != 0)
		return FALSE;

	/* WS_CAPTION == WS_BORDER | WS_DLGFRAME: a title bar / standard frame. */
	return (style & WS_CAPTION) == WS_CAPTION;
}

static BOOL is_clickthrough(HWND hwnd)
{
	const LONG_PTR exstyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);

	/* WS_EX_TRANSPARENT is the usual mouse pass-through / click-through flag. */
	if ((exstyle & WS_EX_TRANSPARENT) != 0)
		return TRUE;

	/* Fully transparent layered windows are also not clickable targets. */
	if ((exstyle & WS_EX_LAYERED) != 0)
	{
		COLORREF key = 0;
		BYTE alpha = 255;
		DWORD flags = 0;
		if (GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags))
		{
			if ((flags & LWA_ALPHA) != 0 && alpha == 0)
				return TRUE;
		}
	}
	return FALSE;
}

static BOOL is_minimized_placement(HWND hwnd)
{
	WINDOWPLACEMENT wp;
	memset(&wp, 0, sizeof(wp));
	wp.length = sizeof(wp);
	if (!GetWindowPlacement(hwnd, &wp))
		return FALSE;

	return wp.showCmd == SW_SHOWMINIMIZED || wp.showCmd == SW_SHOWMINNOACTIVE;
}

static BOOL window_qualifies(HWND hwnd)
{
	if (!hwnd || !IsWindow(hwnd))
		return FALSE;
	if (!IsWindowVisible(hwnd) || IsIconic(hwnd))
		return FALSE;
	if (!is_root_window(hwnd))
		return FALSE;
	if (window_is_shell_ui_or_self(hwnd))
		return FALSE;
	if (is_cloaked(hwnd))
		return FALSE;
	if (is_minimized_placement(hwnd))
		return FALSE;
	if (!has_frame(hwnd))
		return FALSE;
	if (is_clickthrough(hwnd))
		return FALSE;

	RECT rect;
	if (!GetWindowRect(hwnd, &rect))
		return FALSE;
	if (rect.right <= rect.left || rect.bottom <= rect.top)
		return FALSE;

	return TRUE;
}

static void observe_shown(HWND hwnd)
{
	if (!hwnd || !is_root_window(hwnd))
		return;

	WIN_TRACK* entry = track_find(hwnd);
	if (!entry)
		entry = track_add(hwnd, FALSE);
	if (!entry)
		return;

	/* Already visible / already handled (includes restoring from minimized). */
	if (entry->seen_visible)
		return;

	if (entry->minimized || IsIconic(hwnd) || is_minimized_placement(hwnd))
	{
		entry->seen_visible = TRUE;
		return;
	}

	/* Also covers SHOW arriving right around EVENT_SYSTEM_MINIMIZEEND. */
	if (entry->minimize_end_tick != 0 &&
	    (DWORD)(GetTickCount() - entry->minimize_end_tick) < RESTORE_SUPPRESS_MS)
	{
		entry->seen_visible = TRUE;
		return;
	}

	if (!IsWindowVisible(hwnd))
		return;

	/* A cloaked window is not actually visible yet; leave it unhandled. */
	if (is_cloaked(hwnd))
		return;

	entry->seen_visible = TRUE;

	if (window_qualifies(hwnd))
	{
		agent_log("new window hwnd=%p", (void*)hwnd);
		dvc_send('W');
	}
}

static void observe_hidden(HWND hwnd)
{
	WIN_TRACK* entry = track_find(hwnd);
	if (!entry)
		return;

	/* Minimize often produces a HIDE/WM_SHOWWINDOW transition internally. */
	if (entry->minimized || IsIconic(hwnd))
		return;

	entry->seen_visible = FALSE;
	entry->minimize_end_tick = 0;
}

static void on_minimize_start(HWND hwnd)
{
	WIN_TRACK* entry = track_find(hwnd);
	if (!entry)
		entry = track_add(hwnd, IsWindowVisible(hwnd) != FALSE);
	if (!entry)
		return;
	entry->minimized = TRUE;
	entry->minimize_end_tick = 0;
}

static void on_minimize_end(HWND hwnd)
{
	WIN_TRACK* entry = track_find(hwnd);
	if (!entry)
		return;
	entry->minimized = FALSE;
	entry->minimize_end_tick = GetTickCount();
}

static void on_shell_window_created(HWND hwnd)
{
	if (!hwnd || !IsWindow(hwnd))
		return;

	WIN_TRACK* entry = track_find(hwnd);
	if (entry)
	{
		/* SHOW arrived first and already took care of it. */
		return;
	}

	entry = track_add(hwnd, FALSE);
	if (!entry)
		return;

	if (IsWindowVisible(hwnd) || IsIconic(hwnd))
		observe_shown(hwnd);
}

/* ---------------------- Windows 10 notifications ----------------- */

static BOOL is_toast_title(const wchar_t* title)
{
	static const wchar_t* const titles[] = {
		L"New notification",
		L"Новое уведомление",
		L"Нове сповіщення",
		L"Neue Benachrichtigung",
		L"Nouvelle notification",
		L"Nueva notificación",
		L"Nova notificação",
		L"Nuova notifica",
		L"Nowe powiadomienie",
		L"Yeni bildirim",
		L"Nieuwe melding",
		L"新通知",
		L"新しい通知",
		L"새 알림",
		L"Nové oznámení",
		L"Ny avisering",
		L"Ny meddelelse",
		L"Uusi ilmoitus",
		L"Ny varsling",
		L"Új értesítés",
		L"Notificare nouă",
		L"Νέα ειδοποίηση",
		L"התראה חדשה",
		L"إشعار جديد",
		L"การแจ้งเตือนใหม่",
		L"Thông báo mới",
		L"Pemberitahuan baru",
	};

	for (size_t i = 0; i < sizeof(titles) / sizeof(titles[0]); i++)
	{
		if (wstr_ieq(title, titles[i]))
			return TRUE;
	}
	return FALSE;
}

static BOOL toast_geometry_is_sane(HWND hwnd)
{
	RECT rect;
	if (!GetWindowRect(hwnd, &rect))
		return FALSE;

	const int width = rect.right - rect.left;
	const int height = rect.bottom - rect.top;
	if (width < 50 || height < 20)
		return FALSE;

	MONITORINFO mi;
	memset(&mi, 0, sizeof(mi));
	mi.cbSize = sizeof(mi);
	const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	if (GetMonitorInfoW(monitor, &mi))
	{
		const int screen_w = mi.rcMonitor.right - mi.rcMonitor.left;
		const int screen_h = mi.rcMonitor.bottom - mi.rcMonitor.top;

		/* Exclude the full-height Action Center panel and giant overlay windows. */
		if (screen_h > 0 && height > (screen_h * 3) / 4)
			return FALSE;
		if (screen_w > 0 && screen_h > 0 && width > (screen_w * 3) / 4 &&
		    height > (screen_h * 3) / 4)
			return FALSE;
	}
	return TRUE;
}

static BOOL looks_like_toast_without_title(HWND hwnd)
{
	/* Fallback only for a title-less variant: small panel in the right half. */
	RECT rect;
	if (!GetWindowRect(hwnd, &rect))
		return FALSE;

	const HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
	MONITORINFO mi;
	memset(&mi, 0, sizeof(mi));
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfoW(monitor, &mi))
		return FALSE;

	const int screen_w = mi.rcWork.right - mi.rcWork.left;
	const int screen_h = mi.rcWork.bottom - mi.rcWork.top;
	const int width = rect.right - rect.left;
	const int height = rect.bottom - rect.top;
	if (screen_w <= 0 || screen_h <= 0)
		return FALSE;

	const int center_x = (rect.left + rect.right) / 2;
	if (center_x < mi.rcWork.left + screen_w / 2)
		return FALSE;

	return width > 0 && width < (screen_w * 2) / 3 && height > 0 &&
	       height < (screen_h * 2) / 3;
}

static BOOL is_toast_window(HWND hwnd)
{
	if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd) || IsIconic(hwnd))
		return FALSE;
	if (!is_root_window(hwnd) || is_cloaked(hwnd))
		return FALSE;

	wchar_t cls[128];
	if (!GetClassNameW(hwnd, cls, (int)(sizeof(cls) / sizeof(cls[0]))))
		return FALSE;
	if (!wstr_ieq(cls, L"Windows.UI.Core.CoreWindow"))
		return FALSE;

	DWORD pid = 0;
	GetWindowThreadProcessId(hwnd, &pid);
	wchar_t process[128];
	if (!get_process_basename(pid, process, sizeof(process) / sizeof(process[0])))
		return FALSE;
	if (!wstr_ieq(process, L"ShellExperienceHost.exe") &&
	    !wstr_ieq(process, L"ShellHost.exe"))
		return FALSE;

	if (!toast_geometry_is_sane(hwnd))
		return FALSE;

	wchar_t title[256] = { 0 };
	const int len = GetWindowTextW(hwnd, title, (int)(sizeof(title) / sizeof(title[0])));
	if (len > 0 && is_toast_title(title))
		return TRUE;

	if (len <= 0)
		return looks_like_toast_without_title(hwnd);

	return FALSE;
}

static BOOL toast_is_active(HWND hwnd)
{
	for (size_t i = 0; i < g_active_toast_count; i++)
	{
		if (g_active_toasts[i] == hwnd)
			return TRUE;
	}
	return FALSE;
}

static void toast_forget(HWND hwnd)
{
	for (size_t i = 0; i < g_active_toast_count; i++)
	{
		if (g_active_toasts[i] == hwnd)
		{
			g_active_toasts[i] = g_active_toasts[g_active_toast_count - 1];
			g_active_toast_count--;
			return;
		}
	}
}

static void toast_handle(HWND hwnd)
{
	if (!is_toast_window(hwnd))
		return;
	if (toast_is_active(hwnd))
		return;

	if (g_active_toast_count < MAX_ACTIVE_TOASTS)
		g_active_toasts[g_active_toast_count++] = hwnd;

	/* Collapse duplicate SHOW/scan hits for the same burst of toasts. */
	const DWORD now = GetTickCount();
	if (g_last_toast_tick != 0 && (DWORD)(now - g_last_toast_tick) < 250)
		return;
	g_last_toast_tick = now;

	agent_log("toast notification hwnd=%p", (void*)hwnd);
	dvc_send('N');
}

static BOOL CALLBACK enum_toasts_cb(HWND hwnd, LPARAM lparam)
{
	TOAST_SCAN* scan = (TOAST_SCAN*)lparam;
	if (scan->count >= MAX_ACTIVE_TOASTS)
		return FALSE;

	if (is_toast_window(hwnd))
		scan->hwnds[scan->count++] = hwnd;
	return TRUE;
}

static void scan_toasts(BOOL notify_new)
{
	TOAST_SCAN scan;
	memset(&scan, 0, sizeof(scan));
	EnumWindows(enum_toasts_cb, (LPARAM)&scan);

	if (!notify_new)
	{
		for (size_t i = 0; i < scan.count && g_active_toast_count < MAX_ACTIVE_TOASTS; i++)
			g_active_toasts[g_active_toast_count++] = scan.hwnds[i];
		return;
	}

	for (size_t i = g_active_toast_count; i > 0; i--)
	{
		const HWND active = g_active_toasts[i - 1];
		BOOL still_present = FALSE;
		for (size_t j = 0; j < scan.count; j++)
		{
			if (scan.hwnds[j] == active)
			{
				still_present = TRUE;
				break;
			}
		}
		if (!still_present)
			toast_forget(active);
	}

	for (size_t i = 0; i < scan.count; i++)
		toast_handle(scan.hwnds[i]);
}

/* --------------------------- WinEvent hooks ---------------------- */

static BOOL maybe_handle_toast(HWND hwnd)
{
	if (!is_toast_window(hwnd))
		return FALSE;
	toast_handle(hwnd);
	return TRUE;
}

static void CALLBACK win_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG id_object,
                                    LONG id_child, DWORD event_thread, DWORD event_time)
{
	(void)hook;
	(void)event_thread;
	(void)event_time;

	if (!hwnd)
		return;

	if (event == EVENT_SYSTEM_MINIMIZESTART)
	{
		if (id_object == OBJID_WINDOW && id_child == CHILDID_SELF)
			on_minimize_start(hwnd);
		return;
	}
	if (event == EVENT_SYSTEM_MINIMIZEEND)
	{
		if (id_object == OBJID_WINDOW && id_child == CHILDID_SELF)
			on_minimize_end(hwnd);
		return;
	}

	if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF)
		return;

	switch (event)
	{
		case EVENT_OBJECT_SHOW:
			if (maybe_handle_toast(hwnd))
				break;
			observe_shown(hwnd);
			break;

		case EVENT_OBJECT_HIDE:
			toast_forget(hwnd);
			observe_hidden(hwnd);
			break;

		case EVENT_OBJECT_DESTROY:
			toast_forget(hwnd);
			track_remove(hwnd);
			break;

		case EVENT_OBJECT_NAMECHANGE:
			(void)maybe_handle_toast(hwnd);
			break;

		default:
			break;
	}
}

/* ------------------------- shell hook window -------------------- */

static BOOL CALLBACK enum_seed_cb(HWND hwnd, LPARAM lparam)
{
	(void)lparam;

	const BOOL iconic = IsIconic(hwnd) != FALSE;
	WIN_TRACK* entry = track_add(hwnd, (IsWindowVisible(hwnd) != FALSE) || iconic);
	if (entry && iconic)
		entry->minimized = TRUE;
	return TRUE;
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
{
	if (g_shell_msg != 0 && msg == g_shell_msg)
	{
		switch (wparam)
		{
			case HSHELL_FLASH:
				if (lparam != 0)
				{
					agent_log("HSHELL_FLASH hwnd=%p", (void*)(ULONG_PTR)lparam);
					dvc_send('F');
				}
				break;

			case HSHELL_WINDOWCREATED:
				on_shell_window_created((HWND)(ULONG_PTR)lparam);
				break;

			case HSHELL_WINDOWDESTROYED:
				if (lparam != 0)
				{
					const HWND target = (HWND)(ULONG_PTR)lparam;
					toast_forget(target);
					track_remove(target);
				}
				break;

			default:
				break;
		}
		return 0;
	}

	if (msg == WM_TIMER && wparam == 1)
	{
		scan_toasts(TRUE);
		return 0;
	}

	if (msg == WM_CLOSE)
	{
		DestroyWindow(hwnd);
		return 0;
	}

	if (msg == WM_DESTROY)
	{
		PostQuitMessage(0);
		return 0;
	}

	return DefWindowProcW(hwnd, msg, wparam, lparam);
}

int WINAPI WinMain(HINSTANCE instance, HINSTANCE previous, LPSTR command_line, int show_command)
{
	(void)previous;
	(void)command_line;
	(void)show_command;

	g_self_pid = GetCurrentProcessId();
	g_last_toast_tick = GetTickCount();

	/* One agent per interactive session. */
	g_instance_mutex = CreateMutexW(NULL, TRUE, L"Local\\FlashDvcAgent");
	if (!g_instance_mutex)
		return 1;
	if (GetLastError() == ERROR_ALREADY_EXISTS)
	{
		CloseHandle(g_instance_mutex);
		g_instance_mutex = NULL;
		return 0;
	}

	WNDCLASSW wc;
	memset(&wc, 0, sizeof(wc));
	wc.lpfnWndProc = wnd_proc;
	wc.hInstance = instance;
	wc.lpszClassName = L"FlashDvcAgentWindow";
	if (!RegisterClassW(&wc))
		return 1;

	/*
	 * Hidden top-level window (no WS_VISIBLE, never ShowWindow'd). A normal
	 * top-level hidden window receives shell hook messages reliably; it never
	 * appears on screen.
	 */
	g_agent_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPED, 0, 0, 0, 0, NULL,
	                               NULL, instance, NULL);
	if (!g_agent_hwnd)
		return 2;

	g_shell_msg = RegisterWindowMessageW(L"SHELLHOOK");

	/* Remember all windows that already existed so they won't ring at startup. */
	EnumWindows(enum_seed_cb, 0);
	scan_toasts(FALSE);

	if (!RegisterShellHookWindow(g_agent_hwnd))
		agent_log("RegisterShellHookWindow failed: %lu", (unsigned long)GetLastError());

	g_hook_show = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, NULL, win_event_proc, 0, 0,
	                              WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
	g_hook_hide = SetWinEventHook(EVENT_OBJECT_HIDE, EVENT_OBJECT_HIDE, NULL, win_event_proc, 0, 0,
	                              WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
	g_hook_destroy = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_DESTROY, NULL,
	                                 win_event_proc, 0, 0,
	                                 WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
	g_hook_namechange = SetWinEventHook(EVENT_OBJECT_NAMECHANGE, EVENT_OBJECT_NAMECHANGE, NULL,
	                                    win_event_proc, 0, 0,
	                                    WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
	g_hook_min_start = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZESTART,
	                                   NULL, win_event_proc, 0, 0,
	                                   WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
	g_hook_min_end = SetWinEventHook(EVENT_SYSTEM_MINIMIZEEND, EVENT_SYSTEM_MINIMIZEEND, NULL,
	                                 win_event_proc, 0, 0,
	                                 WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

	SetTimer(g_agent_hwnd, 1, 250, NULL);

	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0)
	{
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	KillTimer(g_agent_hwnd, 1);
	if (g_hook_show)
		UnhookWinEvent(g_hook_show);
	if (g_hook_hide)
		UnhookWinEvent(g_hook_hide);
	if (g_hook_destroy)
		UnhookWinEvent(g_hook_destroy);
	if (g_hook_namechange)
		UnhookWinEvent(g_hook_namechange);
	if (g_hook_min_start)
		UnhookWinEvent(g_hook_min_start);
	if (g_hook_min_end)
		UnhookWinEvent(g_hook_min_end);
	DeregisterShellHookWindow(g_agent_hwnd);

	if (g_dvc)
		WTSVirtualChannelClose(g_dvc);

	DestroyWindow(g_agent_hwnd);
	if (g_instance_mutex)
	{
		ReleaseMutex(g_instance_mutex);
		CloseHandle(g_instance_mutex);
	}
	return 0;
}
