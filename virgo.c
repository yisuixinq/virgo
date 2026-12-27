#define WIN32_LEAN_AND_MEAN
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <shellapi.h>
#include <dwmapi.h>

#define sb_free(a) ((a) ? HeapFree(GetProcessHeap(), 0, stb__sbraw(a)), 0 : 0)
#define sb_push(a, v) (stb__sbmaybegrow(a, 1), (a)[stb__sbn(a)++] = (v))
#define sb_count(a) ((a) ? stb__sbn(a) : 0)

#define stb__sbraw(a) ((int *)(a)-2)
#define stb__sbm(a) stb__sbraw(a)[0]
#define stb__sbn(a) stb__sbraw(a)[1]

#define stb__sbneedgrow(a, n) ((a) == 0 || stb__sbn(a) + (n) >= stb__sbm(a))
#define stb__sbmaybegrow(a, n) (stb__sbneedgrow(a, (n)) ? stb__sbgrow(a, n) : 0)
#define stb__sbgrow(a, n) ((a) = stb__sbgrowf((a), (n), sizeof(*(a))))

#ifndef MOD_NOREPEAT
#define MOD_NOREPEAT 0x4000
#endif

#define NUM_DESKTOPS 8

/* Hotkey ids: even ids below HK_QUIT switch desktop, odd ones move the
   active window; HK_QUIT/HK_TOGGLE stay registered even when hotkeys are off. */
#define HK_QUIT (NUM_DESKTOPS * 2)
#define HK_TOGGLE (NUM_DESKTOPS * 2 + 1)
/* menu-only commands, same id space as the hotkeys above */
#define CMD_REFRESH (NUM_DESKTOPS * 2 + 2)
#define CMD_HELP (NUM_DESKTOPS * 2 + 3)
#define CMD_RECOVER (NUM_DESKTOPS * 2 + 4)
#define CMD_AUTOSTART (NUM_DESKTOPS * 2 + 5)
#define CMD_RESTART (NUM_DESKTOPS * 2 + 6)

typedef struct {
	HWND *windows;
	unsigned count;
	HWND active;
} Windows;

typedef struct {
	NOTIFYICONDATA nid;
	HBITMAP hBitmap;
	HFONT hFont;
	HWND hwnd;
	HDC mdc;
	unsigned bitmapWidth;
} Trayicon;

typedef struct {
	unsigned current;
	unsigned handle_hotkeys;
	unsigned session_end;
	HWND fg_suppress;
	Windows desktops[NUM_DESKTOPS];
	Trayicon trayicon;
} Virgo;

static void windows_show(Windows *wins);
static void windows_hide(Windows *wins);
static void virgo_deinit(Virgo *v);
static void virgo_reconcile(Virgo *v);
static void virgo_restore(Virgo *v);
static void virgo_save(Virgo *v);
static void trayicon_menu(Virgo *v);
static void trayicon_command(Virgo *v, unsigned id);
static int virgo_command(Virgo *v, unsigned id);

static void *stb__sbgrowf(void *arr, unsigned increment, unsigned itemsize)
{
	unsigned dbl_cur = arr ? 2 * stb__sbm(arr) : 0;
	unsigned min_needed = sb_count(arr) + increment;
	unsigned m = dbl_cur > min_needed ? dbl_cur : min_needed;
	unsigned *p;
	if (arr) {
		p = HeapReAlloc(GetProcessHeap(), 0, stb__sbraw(arr),
						itemsize * m + sizeof(unsigned) * 2);
	} else {
		p = HeapAlloc(GetProcessHeap(), 0, itemsize * m + sizeof(unsigned) * 2);
	}
	if (p) {
		if (!arr) {
			p[1] = 0;
		}
		p[0] = m;
		return p + 2;
	} else {
		ExitProcess(1);
		return (void *)(2 * sizeof(unsigned));
	}
}

static HICON trayicon_draw(Trayicon *t, char *text, unsigned len)
{
	ICONINFO iconInfo;
	HBITMAP hOldBitmap;
	HFONT hOldFont;
	hOldBitmap = (HBITMAP)SelectObject(t->mdc, t->hBitmap);
	hOldFont = (HFONT)SelectObject(t->mdc, t->hFont);
	TextOut(t->mdc, t->bitmapWidth / 4, 0, text, len);
	SelectObject(t->mdc, hOldBitmap);
	SelectObject(t->mdc, hOldFont);
	iconInfo.fIcon = TRUE;
	iconInfo.xHotspot = iconInfo.yHotspot = 0;
	iconInfo.hbmMask = iconInfo.hbmColor = t->hBitmap;
	return CreateIconIndirect(&iconInfo);
}

static unsigned g_taskbar_created;

/* Exclusive instance handover: the old process holds "virgo_singleton"; a
   newly launched process signals "virgo_takeover", waits for the old process
   to hand over (save state, release hotkeys, exit without restoring hidden
   windows) and then resumes from the saved desktop state. */
static HANDLE g_singleton;
static HANDLE g_takeover;

static unsigned virgo_takeover_requested(void);
static void virgo_handover(Virgo *v);

/* Tray window: TaskbarCreated re-adds the icon after an Explorer restart,
   right click opens the menu, and WM_CLOSE / session end restore every
   hidden window instead of leaving orphaned windows behind. */
static LRESULT CALLBACK trayicon_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	Virgo *v = (Virgo *)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
	unsigned i;
	if (!v) {
		return DefWindowProcA(hwnd, msg, wp, lp);
	}
	if (g_taskbar_created && msg == g_taskbar_created) {
		Shell_NotifyIcon(NIM_ADD, &v->trayicon.nid);
		return 0;
	}
	if (msg == WM_COMMAND) {
		trayicon_command(v, (unsigned)(wp & 0xffff));
		return 0;
	}
	if (msg == WM_APP + 1) {
		if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
			trayicon_menu(v);
		}
		return 0;
	}
	if (msg == WM_CONTEXTMENU) {
		trayicon_menu(v);
		return 0;
	}
	if (msg == WM_CLOSE) {
		virgo_deinit(v);
		ExitProcess(0);
	}
	if (msg == WM_QUERYENDSESSION) {
		/* reveal hidden windows so apps can show their save prompts */
		v->session_end = 1;
		for (i = 0; i < NUM_DESKTOPS; i++) {
			windows_show(&v->desktops[i]);
		}
		return TRUE;
	}
	if (msg == WM_ENDSESSION) {
		v->session_end = 0;
		if (wp) {
			virgo_deinit(v);
			ExitProcess(0);
		}
		/* shutdown was cancelled: hide the other desktops again */
		for (i = 0; i < NUM_DESKTOPS; i++) {
			if (i != v->current) {
				windows_hide(&v->desktops[i]);
			}
		}
		windows_show(&v->desktops[v->current]);
		return 0;
	}
	return DefWindowProcA(hwnd, msg, wp, lp);
}

static void trayicon_init(Trayicon *t)
{
	WNDCLASSA wc;
	HDC hdc;
	wc.style = 0;
	wc.lpfnWndProc = trayicon_proc;
	wc.cbClsExtra = 0;
	wc.cbWndExtra = 0;
	wc.hInstance = GetModuleHandleA(NULL);
	wc.hIcon = NULL;
	wc.hCursor = NULL;
	wc.hbrBackground = NULL;
	wc.lpszMenuName = NULL;
	wc.lpszClassName = "virgo_tray";
	RegisterClassA(&wc);
	g_taskbar_created = RegisterWindowMessageA("TaskbarCreated");
	t->hwnd = CreateWindowExA(0, "virgo_tray", "virgo", 0, 0, 0, 0, 0, NULL,
							  NULL, wc.hInstance, NULL);
	t->bitmapWidth = GetSystemMetrics(SM_CXSMICON);
	t->nid.cbSize = sizeof(t->nid);
	t->nid.hWnd = t->hwnd;
	t->nid.uID = 100;
	t->nid.uFlags = NIF_ICON | NIF_MESSAGE;
	t->nid.uCallbackMessage = WM_APP + 1;
	hdc = GetDC(t->hwnd);
	t->hBitmap = CreateCompatibleBitmap(hdc, t->bitmapWidth, t->bitmapWidth);
	t->mdc = CreateCompatibleDC(hdc);
	ReleaseDC(t->hwnd, hdc);
	SetBkColor(t->mdc, RGB(0x00, 0x00, 0x00));
	SetTextColor(t->mdc, RGB(0x00, 0xFF, 0x00));
	t->hFont = CreateFont(-MulDiv(11, GetDeviceCaps(t->mdc, LOGPIXELSY), 72), 0,
						  0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, TEXT("Arial"));
	t->nid.hIcon = trayicon_draw(t, "1", 1);
	Shell_NotifyIcon(NIM_ADD, &t->nid);
}

static void trayicon_set(Trayicon *t, unsigned number)
{
	char snumber[2];
	if (number > 9) {
		return;
	}
	snumber[0] = number + '0';
	snumber[1] = 0;
	DestroyIcon(t->nid.hIcon);
	t->nid.hIcon = trayicon_draw(t, snumber, 1);
	Shell_NotifyIcon(NIM_MODIFY, &t->nid);
}

static void trayicon_deinit(Trayicon *t)
{
	Shell_NotifyIcon(NIM_DELETE, &t->nid);
	DestroyIcon(t->nid.hIcon);
	DeleteObject(t->hBitmap);
	DeleteObject(t->hFont);
	DeleteDC(t->mdc);
	DestroyWindow(t->hwnd);
}

static void windows_mod(Windows *wins, unsigned state)
{
	unsigned i;
	for (i = 0; i < wins->count; i++) {
		ShowWindow(wins->windows[i], state);
	}
}

static void windows_show(Windows *wins) { windows_mod(wins, SW_SHOW); }

static void windows_hide(Windows *wins) { windows_mod(wins, SW_HIDE); }

static void windows_add(Windows *wins, HWND hwnd)
{
	if (wins->count >= sb_count(wins->windows)) {
		sb_push(wins->windows, hwnd);
	} else {
		wins->windows[wins->count] = hwnd;
	}
	wins->count++;
}

static void windows_del(Windows *wins, HWND hwnd)
{
	unsigned i, e;
	for (i = 0; i < wins->count; i++) {
		if (wins->windows[i] != hwnd) {
			continue;
		}
		if (i != wins->count - 1) {
			for (e = i; e < wins->count - 1; e++) {
				wins->windows[e] = wins->windows[e + 1];
			}
		}
		wins->count--;
		break;
	}
}

static unsigned windows_contains(const Windows *wins, HWND hwnd)
{
	unsigned i;
	for (i = 0; i < wins->count; i++) {
		if (wins->windows[i] == hwnd) {
			return 1;
		}
	}
	return 0;
}

/* Removes every window accepted by the predicate.  Walks backwards so the
   compaction done by windows_del cannot skip the next element. */
static void windows_remove_if(Windows *wins, unsigned (*pred)(HWND))
{
	unsigned i;
	for (i = wins->count; i > 0; i--) {
		if (pred(wins->windows[i - 1])) {
			windows_del(wins, wins->windows[i - 1]);
		}
	}
}

static unsigned window_dead(HWND hwnd) { return !IsWindow(hwnd); }

static unsigned window_hidden(HWND hwnd)
{
	return IsWindow(hwnd) && !IsWindowVisible(hwnd);
}

static unsigned is_valid_window(HWND hwnd)
{
	WINDOWINFO wi;
	DWORD cloaked = 0;
	wi.cbSize = sizeof(wi);
	if (!hwnd || hwnd == GetDesktopWindow() || hwnd == GetShellWindow()) {
		return 0;
	}
	if (!GetWindowInfo(hwnd, &wi)) {
		return 0;
	}
	if (!(wi.dwStyle & WS_VISIBLE) || (wi.dwExStyle & WS_EX_TOOLWINDOW)) {
		return 0;
	}
	/* cloaked windows (e.g. suspended UWP apps) are invisible to the user */
	if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
										sizeof(cloaked))) &&
		cloaked) {
		return 0;
	}
	return 1;
}

/* Single id mapping shared by the hotkey table, the tray menu and dispatch:
   even id = switch to desk id/2, odd id = move active window to desk (id-1)/2. */
static unsigned desk_cmd_id(unsigned desk, unsigned odd)
{
	return desk * 2 + odd;
}

/* Single source of truth for every hotkey: id -> modifiers and virtual key. */
static unsigned hotkey_mod(unsigned id)
{
	unsigned mod;
	if (id >= HK_QUIT) {
		return MOD_ALT | MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT;
	}
	mod = MOD_ALT | MOD_NOREPEAT;
	if (id % 2) {
		mod |= MOD_SHIFT;
	}
	return mod;
}

static unsigned hotkey_vk(unsigned id)
{
	if (id < HK_QUIT) {
		return (unsigned)('1' + id / 2);
	}
	return id == HK_QUIT ? 'Q' : 'S';
}

static unsigned register_hotkey(unsigned id)
{
	return RegisterHotKey(NULL, id, hotkey_mod(id), hotkey_vk(id)) != 0;
}

static void unregister_hotkey(unsigned id)
{
	UnregisterHotKey(NULL, id);
}

static BOOL enum_func(HWND hwnd, LPARAM lParam)
{
	unsigned i;
	Virgo *v;
	v = (Virgo *)lParam;
	if (!is_valid_window(hwnd)) {
		return 1;
	}
	for (i = 0; i < NUM_DESKTOPS; i++) {
		if (windows_contains(&v->desktops[i], hwnd)) {
			return 1;
		}
	}
	windows_add(&(v->desktops[v->current]), hwnd);
	return 1;
}

static void virgo_update(Virgo *v)
{
	unsigned i;
	for (i = 0; i < NUM_DESKTOPS; i++) {
		windows_remove_if(&v->desktops[i], window_dead);
	}
	windows_remove_if(&v->desktops[v->current], window_hidden);
	EnumWindows((WNDENUMPROC)&enum_func, (LPARAM)v);
}

/* Ghost window recovery: every owned window carries a "virgo_desk" property
   holding the bitmask of desktops it belongs to.  The property lives in the
   window itself, so it survives a virgo crash even when virgo.state was lost
   or is stale; a restarted instance can reclaim the hidden windows from it. */
static void virgo_mark_window(Virgo *v, HWND hwnd)
{
	UINT_PTR mask = 0;
	unsigned d;
	for (d = 0; d < NUM_DESKTOPS; d++) {
		if (windows_contains(&v->desktops[d], hwnd)) {
			mask |= (UINT_PTR)1 << d;
		}
	}
	if (mask) {
		SetPropA(hwnd, "virgo_desk", (HANDLE)mask);
	} else {
		RemovePropA(hwnd, "virgo_desk");
	}
}

static void virgo_mark_all(Virgo *v)
{
	unsigned d, e;
	HWND hwnd;
	for (d = 0; d < NUM_DESKTOPS; d++) {
		for (e = 0; e < v->desktops[d].count; e++) {
			hwnd = v->desktops[d].windows[e];
			if (IsWindow(hwnd)) {
				virgo_mark_window(v, hwnd);
			}
		}
	}
}

static BOOL enum_marked(HWND hwnd, LPARAM lParam)
{
	Virgo *v = (Virgo *)lParam;
	HANDLE val;
	UINT_PTR mask;
	unsigned d;
	if (hwnd == GetDesktopWindow() || hwnd == GetShellWindow() ||
		hwnd == v->trayicon.hwnd || !IsWindow(hwnd)) {
		return 1;
	}
	val = GetPropA(hwnd, "virgo_desk");
	if (!val) {
		return 1;
	}
	mask = (UINT_PTR)val;
	for (d = 0; d < NUM_DESKTOPS; d++) {
		if ((mask & ((UINT_PTR)1 << d)) &&
			!windows_contains(&v->desktops[d], hwnd)) {
			windows_add(&v->desktops[d], hwnd);
		}
	}
	return 1;
}

static unsigned virgo_fingerprint(Virgo *v)
{
	unsigned i, e, sum = v->current;
	for (i = 0; i < NUM_DESKTOPS; i++) {
		sum = sum * 31 + v->desktops[i].count;
		for (e = 0; e < v->desktops[i].count; e++) {
			sum = sum * 31 + (unsigned)(UINT_PTR)v->desktops[i].windows[e];
		}
	}
	return sum;
}

/* Runs every 500 ms and after menu selection: windows that became visible
   again while owned by another desktop (single-instance apps such as Excel or
   Everything re-activating their existing window) are pulled to the current
   desktop, then the window lists are refreshed. */
static void virgo_reconcile(Virgo *v)
{
	unsigned before, d, i;
	HWND hwnd, fg;
	before = virgo_fingerprint(v);
	if (!v->session_end) {
		/* An app that re-activates its hidden window from another desktop
		   (e.g. single-instance Excel / Everything asked to open again) usually
		   only calls SetForegroundWindow and never ShowWindow, so the window
		   stays hidden.  A hidden window of another desktop becoming foreground
		   is therefore an activation request: show it on the current desktop. */
		fg = GetForegroundWindow();
		if (v->fg_suppress && fg != v->fg_suppress) {
			/* focus moved away: the suppression (our own hide leftover) is over */
			v->fg_suppress = NULL;
		}
		if (fg && fg != v->trayicon.hwnd && fg != v->fg_suppress &&
			!IsWindowVisible(fg)) {
			for (d = 0; d < NUM_DESKTOPS; d++) {
				if (d != v->current &&
					windows_contains(&v->desktops[d], fg)) {
					/* share it: keep the original desktop's copy too */
					if (!windows_contains(&v->desktops[v->current], fg)) {
						windows_add(&v->desktops[v->current], fg);
					}
					v->desktops[v->current].active = fg;
					ShowWindow(fg, SW_SHOW);
					break;
				}
			}
		}
		/* Windows that re-showed themselves while owned by another desktop
		   (single-instance apps asked to open again) are shared with the
		   current desktop instead of being moved away from their desktop. */
		for (d = 0; d < NUM_DESKTOPS; d++) {
			if (d == v->current) {
				continue;
			}
			for (i = v->desktops[d].count; i > 0; i--) {
				hwnd = v->desktops[d].windows[i - 1];
				if (IsWindow(hwnd) && IsWindowVisible(hwnd) &&
					!windows_contains(&v->desktops[v->current], hwnd)) {
					windows_add(&v->desktops[v->current], hwnd);
				}
			}
		}
		/* track the active window of the current desktop so the tray menu
		   can still offer "Move Active Window" while the right-click holds
		   the foreground on the taskbar */
		fg = GetForegroundWindow();
		if (fg && fg != v->trayicon.hwnd && IsWindowVisible(fg) &&
			windows_contains(&v->desktops[v->current], fg)) {
			v->desktops[v->current].active = fg;
		}
	}
	virgo_update(v);
	if (virgo_fingerprint(v) != before) {
		virgo_save(v);
	}
}

/* Event driven instead of polling: react to top-level windows being shown,
   hidden or destroyed and to foreground changes (single-instance apps asking
   for activation, windows re-showing themselves on another desktop). */
static Virgo *g_virgo;
static int g_in_reconcile;

static void event_reconcile(void)
{
	if (!g_virgo || g_in_reconcile) {
		return;
	}
	g_in_reconcile = 1;
	virgo_reconcile(g_virgo);
	g_in_reconcile = 0;
}

static void CALLBACK win_event_proc(HWINEVENTHOOK hook, DWORD event, HWND hwnd,
									LONG idObject, LONG idChild, DWORD tid,
									DWORD time)
{
	(void)hook;
	(void)tid;
	(void)time;
	if (event == EVENT_SYSTEM_FOREGROUND) {
		event_reconcile();
		return;
	}
	if (idObject == OBJID_WINDOW && idChild == CHILDID_SELF && hwnd &&
		GetAncestor(hwnd, GA_ROOT) == hwnd) {
		event_reconcile();
	}
}

/* ---------------- crash recovery state file (next to the exe) ------------ */

static unsigned state_path(char *buf)
{
	static const char name[] = "virgo.state";
	unsigned k;
	DWORD n = GetModuleFileNameA(NULL, buf, 240);
	unsigned i;
	if (n == 0 || n >= 240) {
		return 0;
	}
	for (i = n; i > 0; i--) {
		if (buf[i - 1] == '\\') {
			break;
		}
	}
	if (i == 0) {
		return 0;
	}
	for (k = 0; k < sizeof(name); k++) {
		buf[i + k] = name[k];
	}
	return i + (unsigned)sizeof(name);
}

static unsigned put_hex(char *dst, UINT_PTR val)
{
	static const char digits[] = "0123456789abcdef";
	char tmp[16];
	unsigned n = 0, i;
	do {
		tmp[n++] = digits[val & 0xf];
		val >>= 4;
	} while (val);
	for (i = 0; i < n; i++) {
		dst[i] = tmp[n - 1 - i];
	}
	return n;
}

static UINT_PTR get_hex(const char **ps)
{
	const char *s = *ps;
	UINT_PTR v = 0;
	while (*s) {
		char c = *s;
		unsigned d;
		if (c >= '0' && c <= '9') {
			d = (unsigned)(c - '0');
		} else if (c >= 'a' && c <= 'f') {
			d = (unsigned)(c - 'a' + 10);
		} else {
			break;
		}
		v = (v << 4) | d;
		s++;
	}
	*ps = s;
	return v;
}

/* Seconds since the Windows epoch minus system uptime identifies the boot
   session: a state file from another boot refers to stale window handles. */
static UINT_PTR boot_seconds(void)
{
	FILETIME ft;
	UINT_PTR now, up;
	GetSystemTimeAsFileTime(&ft);
	now = ((UINT_PTR)ft.dwHighDateTime << 32) | (UINT_PTR)ft.dwLowDateTime;
	now /= 10000000;
	up = (UINT_PTR)GetTickCount64() / 1000;
	return now - up;
}

/* Saves the desktop layout so a killed or crashed instance can be resumed. */
static void virgo_save(Virgo *v)
{
	char path[260];
	char buf[2048];
	unsigned len = 0, i, e;
	HANDLE h;
	DWORD written;
	virgo_mark_all(v);
	if (!state_path(path)) {
		return;
	}
	buf[len++] = '2';
	buf[len++] = '\n';
	len += put_hex(buf + len, boot_seconds());
	buf[len++] = '\n';
	len += put_hex(buf + len, (UINT_PTR)v->current);
	buf[len++] = '\n';
	for (i = 0; i < NUM_DESKTOPS; i++) {
		for (e = 0; e < v->desktops[i].count; e++) {
			if (len + 40 > (unsigned)sizeof(buf)) {
				break;
			}
			len += put_hex(buf + len, (UINT_PTR)i);
			buf[len++] = ' ';
			len += put_hex(buf + len, (UINT_PTR)v->desktops[i].windows[e]);
			buf[len++] = '\n';
		}
	}
	h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
					FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		return;
	}
	WriteFile(h, buf, len, &written, NULL);
	CloseHandle(h);
}

/* Re-adopts hidden windows recorded by the previous instance. */
static void virgo_restore(Virgo *v)
{
	char path[260];
	char buf[2048];
	HANDLE h;
	DWORD got = 0;
	const char *s;
	UINT_PTR cur, desk, wnd, boot, nowboot;
	int read_ok = 0, parsed = 0;
	if (state_path(path)) {
		h = CreateFileA(path, GENERIC_READ,
						FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
						OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (h != INVALID_HANDLE_VALUE) {
			if (ReadFile(h, buf, sizeof(buf) - 1, &got, NULL)) {
				read_ok = 1;
			}
			CloseHandle(h);
		}
		if (read_ok) {
			buf[got] = 0;
			if (buf[0] == '2' && buf[1] == '\n') {
				nowboot = boot_seconds();
				s = buf + 2;
				boot = get_hex(&s);
				if (*s == '\n' &&
					(boot > nowboot ? boot - nowboot : nowboot - boot) <= 30) {
					s++;
					cur = get_hex(&s);
					if (*s == '\n') {
						s++;
						if (cur < NUM_DESKTOPS) {
							v->current = (unsigned)cur;
						}
						parsed = 1;
						while (*s) {
							desk = get_hex(&s);
							if (*s != ' ') {
								break;
							}
							s++;
							wnd = get_hex(&s);
							if (desk < NUM_DESKTOPS && wnd) {
								HWND hwnd = (HWND)wnd;
								/* keep every recorded membership (shared
								   windows included); visibility is reconciled
								   afterwards; never adopt the desktop, shell or
								   our own tray window from a damaged file */
								if (IsWindow(hwnd) &&
									hwnd != GetDesktopWindow() &&
									hwnd != GetShellWindow() &&
									hwnd != v->trayicon.hwnd &&
									!windows_contains(&v->desktops[desk],
													  hwnd)) {
									windows_add(&v->desktops[desk], hwnd);
								}
							}
							if (*s == '\n') {
								s++;
							} else if (*s) {
								break;
							}
						}
					}
				}
			}
		}
		if (read_ok && !parsed) {
			/* corrupt or stale-boot state file: discard it */
			DeleteFileA(path);
		}
	}
	/* even without a usable state file, reclaim ghost windows marked with
	   our desktop-mask property by a crashed previous instance */
	EnumWindows((WNDENUMPROC)&enum_marked, (LPARAM)v);
}

static unsigned virgo_takeover_requested(void)
{
	return g_takeover &&
		   WaitForSingleObject(g_takeover, 0) == WAIT_OBJECT_0;
}

/* Called when a new virgo instance asked to take over: save the layout,
   release hotkeys and exit WITHOUT showing hidden windows, so the new
   process can resume the same desktop state. */
static void virgo_handover(Virgo *v)
{
	unsigned i;
	virgo_save(v);
	for (i = 0; i <= HK_TOGGLE; i++) {
		unregister_hotkey(i);
	}
	Shell_NotifyIcon(NIM_DELETE, &v->trayicon.nid);
	if (g_singleton) {
		CloseHandle(g_singleton);
		g_singleton = NULL;
	}
	ExitProcess(0);
}

static void virgo_toggle_hotkeys(Virgo *v)
{
	unsigned i;
	v->handle_hotkeys = !v->handle_hotkeys;
	for (i = 0; i < HK_QUIT; i++) {
		if (v->handle_hotkeys) {
			register_hotkey(i);
		} else {
			unregister_hotkey(i);
		}
	}
}

static void virgo_init(Virgo *v)
{
	unsigned i;
	unsigned failed = 0;
	v->handle_hotkeys = 1;
	for (i = 0; i < HK_QUIT; i++) {
		failed += !register_hotkey(i);
	}
	failed += !register_hotkey(HK_QUIT);
	failed += !register_hotkey(HK_TOGGLE);
	if (failed) {
		MessageBox(NULL,
				   TEXT("virgo: some hotkeys could not be registered, they "
						"may be in use by another program."),
				   TEXT("virgo"), MB_OK | MB_ICONWARNING);
	}
	trayicon_init(&v->trayicon);
	SetWindowLongPtrA(v->trayicon.hwnd, GWLP_USERDATA, (LONG_PTR)v);
	virgo_restore(v);
	trayicon_set(&v->trayicon, v->current + 1);
	g_virgo = v;
	SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE, NULL,
					win_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT);
	SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL,
					win_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT);
	/* adopt windows that were already on screen before our hooks existed */
	virgo_reconcile(v);
}

static void virgo_deinit(Virgo *v)
{
	unsigned i, e;
	char path[260];
	for (i = 0; i < NUM_DESKTOPS; i++) {
		windows_show(&v->desktops[i]);
		for (e = 0; e < v->desktops[i].count; e++) {
			HWND hwnd = v->desktops[i].windows[e];
			if (IsWindow(hwnd)) {
				RemovePropA(hwnd, "virgo_desk");
			}
		}
		sb_free(v->desktops[i].windows);
	}
	trayicon_deinit(&v->trayicon);
	if (state_path(path)) {
		DeleteFileA(path);
	}
}

/* Gives focus back to the desktop's last active window.  Without this the
   system keeps reporting the just-hidden window of the other desktop as the
   foreground window, so keystrokes leak to the hidden desktop. */
static void windows_activate(Windows *wins)
{
	HWND target, fg;
	DWORD fg_tid, tid;
	unsigned i;
	if (wins->active && windows_contains(wins, wins->active)) {
		target = wins->active;
	} else {
		/* no recorded active window: prefer any visible window left on it */
		target = NULL;
		for (i = wins->count; i > 0; i--) {
			if (IsWindowVisible(wins->windows[i - 1])) {
				target = wins->windows[i - 1];
				break;
			}
		}
		if (!target) {
			target = GetDesktopWindow();
		}
	}
	SetForegroundWindow(target);
	if (GetForegroundWindow() == target) {
		return;
	}
	/* SetForegroundWindow is refused for a background process; the Alt+Tab
	   path usually works */
	SwitchToThisWindow(target, TRUE);
	if (GetForegroundWindow() == target) {
		return;
	}
	/* last resort: share the input queue with the current foreground thread */
	fg = GetForegroundWindow();
	fg_tid = fg ? GetWindowThreadProcessId(fg, NULL) : 0;
	tid = GetCurrentThreadId();
	if (fg_tid && fg_tid != tid) {
		AttachThreadInput(tid, fg_tid, TRUE);
		BringWindowToTop(target);
		SetForegroundWindow(target);
		AttachThreadInput(tid, fg_tid, FALSE);
	}
}

/* Remembers a hidden window that the system still reports as foreground right
   after our own hide, so the reconcile rescue does not mistake it for an app
   activation request. */
static void virgo_drop_stale_focus(Virgo *v)
{
	HWND fg = GetForegroundWindow();
	if (fg && fg != v->trayicon.hwnd && !IsWindowVisible(fg)) {
		v->fg_suppress = fg;
	} else {
		v->fg_suppress = NULL;
	}
}

static void virgo_move_to_desk(Virgo *v, unsigned desk)
{
	HWND hwnd;
	unsigned i;
	if (v->current == desk) {
		return;
	}
	virgo_update(v);
	hwnd = GetForegroundWindow();
	if (!hwnd || !is_valid_window(hwnd) ||
		!windows_contains(&v->desktops[v->current], hwnd)) {
		/* invoked from the tray menu: the foreground is the taskbar or our
		   own tray window, so move the recorded active window instead */
		hwnd = v->desktops[v->current].active;
	}
	if (!hwnd || !IsWindowVisible(hwnd) ||
		!windows_contains(&v->desktops[v->current], hwnd)) {
		return;
	}
	/* explicit move: exclusive, drop any shared memberships first */
	for (i = 0; i < NUM_DESKTOPS; i++) {
		windows_del(&v->desktops[i], hwnd);
		if (v->desktops[i].active == hwnd) {
			v->desktops[i].active = NULL;
		}
	}
	windows_add(&v->desktops[desk], hwnd);
	v->desktops[desk].active = hwnd;
	ShowWindow(hwnd, SW_HIDE);
	windows_activate(&v->desktops[v->current]);
	virgo_drop_stale_focus(v);
	virgo_save(v);
}

static void virgo_go_to_desk(Virgo *v, unsigned desk)
{
	Windows *from, *to;
	HWND fg;
	if (v->current == desk) {
		return;
	}
	virgo_update(v);
	from = &v->desktops[v->current];
	to = &v->desktops[desk];
	fg = GetForegroundWindow();
	if (fg && fg != v->trayicon.hwnd && windows_contains(from, fg)) {
		from->active = fg;
	} else if (from->active && !windows_contains(from, from->active)) {
		from->active = NULL;
	}
	windows_hide(from);
	windows_show(to);
	windows_activate(to);
	virgo_drop_stale_focus(v);
	v->current = desk;
	trayicon_set(&v->trayicon, v->current + 1);
	virgo_save(v);
}

/* Help is a small custom window drawn with ClearType UI fonts: commands in
   "Consolas" at a fixed left column, descriptions in "Microsoft YaHei UI"
   at a fixed right column, so both columns line up despite proportional
   fonts.  No system sound is played. */
static wchar_t g_help_text[1600];
static HWND g_help_hwnd;

static LRESULT CALLBACK help_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (msg == WM_PAINT) {
		PAINTSTRUCT ps;
		HDC dc = BeginPaint(hwnd, &ps);
		RECT rc, r;
		HFONT body, cmd, title, bold, old;
		TEXTMETRICW tm;
		wchar_t line[300];
		int dpi, y, lineH, descX, x, len, tab, idx, i, ln;
		GetClientRect(hwnd, &rc);
		dpi = GetDeviceCaps(dc, LOGPIXELSY);
		body = CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
						   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
						   CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
						   DEFAULT_PITCH, L"Microsoft YaHei UI");
		cmd = CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
						  DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
						  CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
						  FIXED_PITCH, L"Consolas");
		title = CreateFontW(-MulDiv(21, dpi, 96), 0, 0, 0, FW_BOLD, 0, 0, 0,
							DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
							CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
							DEFAULT_PITCH, L"Microsoft YaHei UI");
		bold = CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_BOLD, 0, 0, 0,
						   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
						   CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
						   DEFAULT_PITCH, L"Microsoft YaHei UI");
		old = (HFONT)SelectObject(dc, body);
		GetTextMetricsW(dc, &tm);
		lineH = tm.tmHeight + MulDiv(4, dpi, 96);
		SetBkMode(dc, TRANSPARENT);
		x = MulDiv(22, dpi, 96);
		descX = MulDiv(240, dpi, 96);
		y = MulDiv(12, dpi, 96);
		idx = 0;
		i = 0;
		while (g_help_text[i]) {
			len = 0;
			tab = -1;
			while (g_help_text[i] && g_help_text[i] != '\n') {
				if (len < 299) {
					line[len] = g_help_text[i];
					if (g_help_text[i] == '\t') {
						tab = len;
					}
					len++;
				}
				i++;
			}
			if (g_help_text[i] == '\n') {
				i++;
			}
			line[len] = 0;
			if (len == 0) {
				y += lineH;
				idx++;
				continue;
			}
			if (idx == 0) {
				SelectObject(dc, title);
				r.left = x;
				r.top = y;
				r.right = rc.right - MulDiv(10, dpi, 96);
				r.bottom = y + MulDiv(34, dpi, 96);
				DrawTextW(dc, line, len, &r,
						  DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
				y += MulDiv(38, dpi, 96);
				idx++;
				continue;
			}
			if (line[0] == 0x3010) { /* （section header starts with U+3010 */
				SelectObject(dc, bold);
				r.left = x;
				r.top = y;
				r.right = rc.right - MulDiv(10, dpi, 96);
				r.bottom = y + lineH;
				DrawTextW(dc, line, len, &r,
						  DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
			} else if (tab > 0) {
				SelectObject(dc, cmd);
				r.left = x;
				r.top = y;
				r.right = descX - MulDiv(8, dpi, 96);
				r.bottom = y + lineH;
				DrawTextW(dc, line, tab, &r,
						  DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX |
							  DT_END_ELLIPSIS);
				SelectObject(dc, body);
				r.left = descX;
				r.top = y;
				r.right = rc.right - MulDiv(10, dpi, 96);
				r.bottom = y + lineH;
				ln = len - tab - 1;
				DrawTextW(dc, line + tab + 1, ln, &r,
						  DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
			} else if (tab == 0) {
				SelectObject(dc, body);
				r.left = descX;
				r.top = y;
				r.right = rc.right - MulDiv(10, dpi, 96);
				r.bottom = y + lineH;
				DrawTextW(dc, line + 1, len - 1, &r,
						  DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
			} else {
				SelectObject(dc, body);
				r.left = x;
				r.top = y;
				r.right = rc.right - MulDiv(10, dpi, 96);
				r.bottom = y + lineH;
				DrawTextW(dc, line, len, &r,
						  DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
			}
			y += lineH;
			idx++;
		}
		SelectObject(dc, old);
		DeleteObject(body);
		DeleteObject(cmd);
		DeleteObject(title);
		DeleteObject(bold);
		EndPaint(hwnd, &ps);
		return 0;
	}
	if (msg == WM_CLOSE) {
		DestroyWindow(hwnd);
		return 0;
	}
	if (msg == WM_DESTROY) {
		g_help_hwnd = NULL;
		return 0;
	}
	if (msg == WM_KEYDOWN &&
		(wp == VK_ESCAPE || wp == VK_RETURN || wp == VK_SPACE)) {
		DestroyWindow(hwnd);
		return 0;
	}
	return DefWindowProcW(hwnd, msg, wp, lp);
}

static void virgo_help(Virgo *v)
{
	static const wchar_t *parts[] = {
		L"virgo 使用说明\n"
		L"──────────────────────────────\n"
		L"【热键】\n"
		L"Alt + 1..8\t切换到桌面 1..8\n"
		L"Alt + Shift + 1..8\t将当前活动窗口移到桌面 1..8\n"
		L"Alt + Ctrl + Shift + S\t启用 / 停用切换与移窗热键\n"
		L"Alt + Ctrl + Shift + Q\t退出并显示所有窗口\n"
		L"\n"
		L"【托盘右键菜单】\n"
		L"Switch to Desktop\t切换到 Desktop 1..8（勾选=当前桌面）\n"
		L"Move <应用名> to\t把当前活动窗口独占移到 Desktop 1..8\n"
		L"\t空桌面无活动窗口时此项为灰色\n",
		L"Enable Hotkeys\t启用 / 停用切换与移窗热键\n"
		L"Start with Windows\t开机自动启动 virgo（勾选=已启用）\n"
		L"Refresh Windows\t立即重新核对并同步窗口归属\n"
		L"Recover Hidden Windows\t找回无归属的隐藏窗口（幽灵窗口兜底）\n"
		L"Help\t显示本说明\n"
		L"Restart\t重启 virgo：新进程无缝接管桌面状态\n"
		L"Quit\t退出并显示所有窗口\n"
		L"\n"
		L"【说明】\n"
		L"  · 在另一桌面再次打开已运行的单实例应用时，会把它的窗口\n"
		L"    召回到当前桌面，同时原桌面也保留一份。\n",
		L"  · 被召回的窗口由多个桌面共享；用 Move 可收回为独占。\n"
		L"  · 退出（Quit 或热键 Q）会恢复全部窗口；异常退出后重新\n"
		L"    启动会按状态记录和窗口标记自动接管隐藏窗口。\n"
		L"  · Restart 走接管流程：旧进程不恢复窗口，新进程接手。\n"
		L"\n"
		L"  （按 Esc 或 Enter 关闭）\n"
	};
	WNDCLASSW wc = {0};
	RECT wa;
	HWND hwnd;
	MSG m;
	HDC sdc;
	unsigned i;
	int dpi, w, h, x, y, lineH, descX, x0, needW, needH, len, tab, iy;
	HFONT mBody, mCmd, mTitle, mBold, mOld;
	TEXTMETRICW mtm;
	SIZE ext;
	RECT wr;
	DWORD style;
	wchar_t mline[300];
	g_help_text[0] = 0;
	for (i = 0; i < sizeof(parts) / sizeof(parts[0]); i++) {
		lstrcatW(g_help_text, parts[i]);
	}
	wc.lpfnWndProc = help_proc;
	wc.hInstance = GetModuleHandleA(NULL);
	wc.hIcon = LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1));
	wc.hCursor = LoadCursorA(NULL, IDC_ARROW);
	wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
	wc.lpszClassName = L"virgo_help";
	RegisterClassW(&wc);
	sdc = GetDC(NULL);
	dpi = sdc ? GetDeviceCaps(sdc, LOGPIXELSY) : 96;
	if (!dpi) {
		dpi = 96;
	}
	/* measure the text so the window fits its content exactly */
	mBody = CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
						DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
						CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
						DEFAULT_PITCH, L"Microsoft YaHei UI");
	mCmd = CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_NORMAL, 0, 0, 0,
					   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
					   CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
					   FIXED_PITCH, L"Consolas");
	mTitle = CreateFontW(-MulDiv(21, dpi, 96), 0, 0, 0, FW_BOLD, 0, 0, 0,
						 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
						 CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
						 DEFAULT_PITCH, L"Microsoft YaHei UI");
	mBold = CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_BOLD, 0, 0, 0,
						DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
						CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
						DEFAULT_PITCH, L"Microsoft YaHei UI");
	descX = MulDiv(240, dpi, 96);
	x0 = MulDiv(22, dpi, 96);
	needW = MulDiv(360, dpi, 96);
	needH = MulDiv(12 + 38 + 16, dpi, 96);
	mOld = (HFONT)SelectObject(sdc, mBody);
	GetTextMetricsW(sdc, &mtm);
	lineH = mtm.tmHeight + MulDiv(4, dpi, 96);
	i = 0;
	iy = 0;
	while (g_help_text[i]) {
		len = 0;
		tab = -1;
		while (g_help_text[i] && g_help_text[i] != '\n') {
			if (len < 299) {
				mline[len] = g_help_text[i];
				if (g_help_text[i] == '\t') {
					tab = len;
				}
				len++;
			}
			i++;
		}
		if (g_help_text[i] == '\n') {
			i++;
		}
		mline[len] = 0;
		if (iy == 0) {
			SelectObject(sdc, mTitle);
			GetTextExtentPoint32W(sdc, mline, len, &ext);
			if (x0 + ext.cx > needW) {
				needW = x0 + ext.cx;
			}
		} else {
			needH += lineH;
			if (len) {
				if (mline[0] == 0x3010) {
					SelectObject(sdc, mBold);
					GetTextExtentPoint32W(sdc, mline, len, &ext);
					if (x0 + ext.cx > needW) {
						needW = x0 + ext.cx;
					}
				} else if (tab > 0) {
					SelectObject(sdc, mCmd);
					GetTextExtentPoint32W(sdc, mline, tab, &ext);
					if (x0 + ext.cx > needW) {
						needW = x0 + ext.cx;
					}
					SelectObject(sdc, mBody);
					GetTextExtentPoint32W(sdc, mline + tab + 1,
										  len - tab - 1, &ext);
					if (descX + ext.cx > needW) {
						needW = descX + ext.cx;
					}
				} else if (tab == 0) {
					SelectObject(sdc, mBody);
					GetTextExtentPoint32W(sdc, mline + 1, len - 1, &ext);
					if (descX + ext.cx > needW) {
						needW = descX + ext.cx;
					}
				} else {
					SelectObject(sdc, mBody);
					GetTextExtentPoint32W(sdc, mline, len, &ext);
					if (x0 + ext.cx > needW) {
						needW = x0 + ext.cx;
					}
				}
			}
		}
		iy++;
	}
	SelectObject(sdc, mOld);
	DeleteObject(mBody);
	DeleteObject(mCmd);
	DeleteObject(mTitle);
	DeleteObject(mBold);
	if (sdc) {
		ReleaseDC(NULL, sdc);
	}
	w = needW + MulDiv(28, dpi, 96);
	h = needH;
	style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE;
	wr.left = 0;
	wr.top = 0;
	wr.right = w;
	wr.bottom = h;
	AdjustWindowRectEx(&wr, style, FALSE, 0);
	w = wr.right - wr.left;
	h = wr.bottom - wr.top;
	SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
	if (h > (wa.bottom - wa.top) - MulDiv(24, dpi, 96)) {
		h = (wa.bottom - wa.top) - MulDiv(24, dpi, 96);
	}
	if (w > (wa.right - wa.left) - MulDiv(16, dpi, 96)) {
		w = (wa.right - wa.left) - MulDiv(16, dpi, 96);
	}
	x = wa.left + ((wa.right - wa.left) - w) / 2;
	y = wa.top + ((wa.bottom - wa.top) - h) / 2;
	if (x < 0) {
		x = 0;
	}
	if (y < 0) {
		y = 0;
	}
	hwnd = CreateWindowExW(0, L"virgo_help", L"virgo 帮助",
						   WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
						   x, y, w, h, NULL, NULL, wc.hInstance, NULL);
	if (!hwnd) {
		return;
	}
	SendMessageW(hwnd, WM_SETICON, ICON_BIG,
				 (LPARAM)LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1)));
	SendMessageW(hwnd, WM_SETICON, ICON_SMALL,
				 (LPARAM)LoadIconA(wc.hInstance, MAKEINTRESOURCEA(1)));
	g_help_hwnd = hwnd;
	SetForegroundWindow(hwnd);
	SetFocus(hwnd);
	while (g_help_hwnd && IsWindow(g_help_hwnd)) {
		if (GetMessageA(&m, NULL, 0, 0) <= 0) {
			break;
		}
		if (m.message == WM_HOTKEY) {
			if (!virgo_command(v, (unsigned)m.wParam)) {
				virgo_deinit(v);
				ExitProcess(0);
			}
		} else {
			DispatchMessageA(&m);
		}
	}
}

/* HKCU\...\Run entry "virgo" = "\"<exe path>\"" toggled from the tray menu */
#define RUN_KEY "Software\\Microsoft\\Windows\\CurrentVersion\\Run"

static void autostart_target(char *out, unsigned cap)
{
	char path[260];
	DWORD n;
	unsigned i = 0;
	GetModuleFileNameA(NULL, path, sizeof(path));
	if (cap < 3) {
		if (cap) {
			out[0] = 0;
		}
		return;
	}
	out[i++] = '"';
	for (n = 0; path[n] && i + 2 < cap; n++) {
		out[i++] = path[n];
	}
	out[i++] = '"';
	out[i] = 0;
}

static unsigned autostart_on(void)
{
	char target[300];
	char val[600];
	HKEY key;
	DWORD type = 0, size = sizeof(val);
	unsigned on = 0;
	autostart_target(target, sizeof(target));
	if (RegOpenKeyExA(HKEY_CURRENT_USER, RUN_KEY, 0, KEY_QUERY_VALUE,
					  &key) != ERROR_SUCCESS) {
		return 0;
	}
	if (RegQueryValueExA(key, "virgo", NULL, &type, (LPBYTE)val, &size) ==
			ERROR_SUCCESS &&
		type == REG_SZ) {
		val[sizeof(val) - 1] = 0;
		on = lstrcmpA(val, target) == 0;
	}
	RegCloseKey(key);
	return on;
}

static void autostart_toggle(void)
{
	char target[300];
	HKEY key;
	unsigned on = autostart_on();
	if (RegCreateKeyExA(HKEY_CURRENT_USER, RUN_KEY, 0, NULL, 0,
						KEY_SET_VALUE, NULL, &key, NULL) != ERROR_SUCCESS) {
		return;
	}
	if (on) {
		RegDeleteValueA(key, "virgo");
	} else {
		autostart_target(target, sizeof(target));
		RegSetValueExA(key, "virgo", 0, REG_SZ, (const BYTE *)target,
					   (DWORD)(lstrlenA(target) + 1));
	}
	RegCloseKey(key);
}

/* Start a fresh virgo process; the old one hands over and exits without
   restoring hidden windows (seamless restart). */
static void virgo_restart(void)
{
	char path[260];
	if (!GetModuleFileNameA(NULL, path, sizeof(path))) {
		return;
	}
	ShellExecuteA(NULL, "open", path, NULL, NULL, SW_SHOWNORMAL);
}

/* Manual ghost recovery: adopts hidden top-level windows that no instance
   tracks (e.g. hidden by an older build or with both state file and property
   lost).  A candidate is hidden, titled, unowned by a visible window, not a
   tool window, not cloaked, and its process has no visible top-level window
   at all (so an app that merely sits in the tray with another window open is
   not pulled out).  Explicit menu command only. */
typedef struct {
	DWORD pid;
	unsigned found;
} VisibleScan;

static BOOL enum_visible_of_pid(HWND hwnd, LPARAM lParam)
{
	VisibleScan *vs = (VisibleScan *)lParam;
	DWORD pid = 0;
	LONG_PTR ex;
	HWND owner;
	if (!IsWindowVisible(hwnd)) {
		return 1;
	}
	/* ignore IME/helper tool windows when deciding whether the process still
	   shows a real window */
	ex = GetWindowLongPtrA(hwnd, GWL_EXSTYLE);
	if (ex & WS_EX_TOOLWINDOW) {
		return 1;
	}
	/* untitled overlay/indicator helpers (UAC prompt, IME, Sogou status)
	   live in the target process but are not the app's real window */
	if (GetWindowTextLengthA(hwnd) == 0) {
		return 1;
	}
	owner = GetWindow(hwnd, GW_OWNER);
	if (owner && IsWindowVisible(owner)) {
		return 1;
	}
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid == vs->pid) {
		vs->found = 1;
		return 0;
	}
	return 1;
}

typedef struct {
	Virgo *v;
	HWND *found;
} RecoverCtx;

/* collection pass: decides on the pre-recovery visibility of every process,
   so showing the first candidate does not disqualify later candidates of the
   same process */
static BOOL enum_recover(HWND hwnd, LPARAM lParam)
{
	RecoverCtx *rc = (RecoverCtx *)lParam;
	Virgo *v = rc->v;
	WINDOWINFO wi;
	DWORD pid = 0, cloaked = 0;
	HWND owner;
	VisibleScan vs;
	if (hwnd == GetDesktopWindow() || hwnd == GetShellWindow() ||
		hwnd == v->trayicon.hwnd) {
		return 1;
	}
	if (IsWindowVisible(hwnd) || GetPropA(hwnd, "virgo_desk")) {
		return 1;
	}
	wi.cbSize = sizeof(wi);
	if (!GetWindowInfo(hwnd, &wi)) {
		return 1;
	}
	if (wi.dwExStyle & WS_EX_TOOLWINDOW) {
		return 1;
	}
	if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked,
										sizeof(cloaked))) &&
		cloaked) {
		return 1;
	}
	if (GetWindowTextLengthA(hwnd) == 0) {
		return 1;
	}
	owner = GetWindow(hwnd, GW_OWNER);
	if (owner && IsWindowVisible(owner)) {
		return 1;
	}
	GetWindowThreadProcessId(hwnd, &pid);
	if (!pid || pid == GetCurrentProcessId()) {
		return 1;
	}
	vs.pid = pid;
	vs.found = 0;
	EnumWindows((WNDENUMPROC)&enum_visible_of_pid, (LPARAM)&vs);
	if (vs.found) {
		return 1;
	}
	sb_push(rc->found, hwnd);
	return 1;
}

static void virgo_recover_hidden(Virgo *v)
{
	RecoverCtx rc;
	unsigned i, n;
	HWND hwnd;
	rc.v = v;
	rc.found = NULL;
	EnumWindows((WNDENUMPROC)&enum_recover, (LPARAM)&rc);
	n = (unsigned)sb_count(rc.found);
	for (i = 0; i < n; i++) {
		hwnd = rc.found[i];
		if (!IsWindow(hwnd)) {
			continue;
		}
		if (!windows_contains(&v->desktops[v->current], hwnd)) {
			windows_add(&v->desktops[v->current], hwnd);
		}
		v->desktops[v->current].active = hwnd;
		ShowWindow(hwnd, SW_SHOW);
	}
	sb_free(rc.found);
	virgo_save(v);
}

/* Executes a command id shared by WM_HOTKEY and the tray menu.
   Returns 0 when the program should quit. */
static int virgo_command(Virgo *v, unsigned id)
{
	if (id == HK_QUIT) {
		return 0;
	}
	if (id == HK_TOGGLE) {
		virgo_toggle_hotkeys(v);
	} else if (id == CMD_REFRESH) {
		virgo_reconcile(v);
	} else if (id == CMD_RECOVER) {
		virgo_recover_hidden(v);
	} else if (id == CMD_AUTOSTART) {
		autostart_toggle();
	} else if (id == CMD_RESTART) {
		virgo_restart();
	} else if (id == CMD_HELP) {
		virgo_help(v);
	} else if (id < HK_QUIT) {
		if (id % 2 == 0) {
			virgo_go_to_desk(v, id / 2);
		} else {
			virgo_move_to_desk(v, (id - 1) / 2);
		}
	}
	return 1;
}

/* Entry for menu selections: TrackPopupMenu sends WM_COMMAND with the item
   id (same id space as the hotkey table). */
static void trayicon_command(Virgo *v, unsigned id)
{
	if (!virgo_command(v, id)) {
		virgo_deinit(v);
		ExitProcess(0);
	}
}

/* odd == 0 adds switch commands (id i*2), odd == 1 adds move commands
   (id i*2+1), matching the hotkey id mapping in virgo_command. */
static void menu_add_desktops(HMENU sub, unsigned odd, int checked)
{
	static const char prefix[] = "Desktop ";
	unsigned i, k;
	char label[16];
	for (i = 0; i < NUM_DESKTOPS; i++) {
		for (k = 0; k < 8; k++) {
			label[k] = prefix[k];
		}
		label[8] = (char)('1' + i);
		label[9] = 0;
		AppendMenuA(sub, MF_STRING | ((int)i == checked ? MF_CHECKED : 0),
					desk_cmd_id(i, odd), label);
	}
}

/* Process base name (without .exe) of a window, falling back to its title;
   used to show what "Move ... to" would move. */
static void active_window_name(HWND hwnd, char *out, unsigned cap)
{
	char buf[260];
	DWORD n = sizeof(buf), pid = 0;
	HANDLE hp;
	unsigned i;
	char *base;
	if (!out || !cap) {
		return;
	}
	out[0] = 0;
	if (!hwnd) {
		return;
	}
	GetWindowThreadProcessId(hwnd, &pid);
	if (pid) {
		hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
		if (hp) {
			if (QueryFullProcessImageNameA(hp, 0, buf, &n)) {
				base = buf;
				for (i = 0; buf[i]; i++) {
					if (buf[i] == '\\' || buf[i] == '/') {
						base = buf + i + 1;
					}
				}
				for (i = 0; base[i] && i + 1 < cap; i++) {
					out[i] = base[i];
				}
				out[i] = 0;
				if (i > 4 && out[i - 4] == '.' &&
					(out[i - 3] == 'e' || out[i - 3] == 'E') &&
					(out[i - 2] == 'x' || out[i - 2] == 'X') &&
					(out[i - 1] == 'e' || out[i - 1] == 'E')) {
					out[i - 4] = 0;
				}
				CloseHandle(hp);
				return;
			}
			CloseHandle(hp);
		}
	}
	GetWindowTextA(hwnd, out, (int)cap);
	out[cap - 1] = 0;
}

static void trayicon_menu(Virgo *v)
{
	HMENU menu, sub;
	POINT pt;
	HWND fg, own, active;
	int win_desk = -1;
	char title[16];
	char appname[64];
	char move_label[96];

	virgo_reconcile(v);
	active = NULL;
	fg = GetForegroundWindow();
	if (fg && fg != v->trayicon.hwnd && is_valid_window(fg) &&
		windows_contains(&v->desktops[v->current], fg)) {
		/* remember it: opening the menu moves focus away from it */
		v->desktops[v->current].active = fg;
		active = fg;
	} else if (v->desktops[v->current].active &&
			   IsWindowVisible(v->desktops[v->current].active) &&
			   windows_contains(&v->desktops[v->current],
								v->desktops[v->current].active)) {
		/* right click on the tray: foreground is the taskbar, fall back to
		   the last active window tracked for the current desktop */
		active = v->desktops[v->current].active;
	}
	if (active) {
		win_desk = (int)v->current;
	}
	appname[0] = 0;
	if (active) {
		active_window_name(active, appname, sizeof(appname));
	}
	{
		const char *parts[3];
		unsigned pi, si, bi = 0;
		parts[0] = "Move ";
		parts[1] = active && appname[0] ? appname : "Active Window";
		parts[2] = " to";
		for (pi = 0; pi < 3; pi++) {
			for (si = 0; parts[pi][si] && bi + 1 < sizeof(move_label);
				 si++) {
				move_label[bi++] = parts[pi][si];
			}
		}
		move_label[bi] = 0;
	}

	menu = CreatePopupMenu();
	if (!menu) {
		return;
	}
	title[0] = 'D';
	title[1] = 'e';
	title[2] = 's';
	title[3] = 'k';
	title[4] = 't';
	title[5] = 'o';
	title[6] = 'p';
	title[7] = ':';
	title[8] = ' ';
	title[9] = (char)('1' + v->current);
	title[10] = 0;
	AppendMenuA(menu, MF_STRING | MF_GRAYED, 0, title);

	sub = CreatePopupMenu();
	menu_add_desktops(sub, 0, (int)v->current);
	AppendMenuA(menu, MF_POPUP, (UINT_PTR)sub, "Switch to Desktop");

	sub = CreatePopupMenu();
	menu_add_desktops(sub, 1, win_desk);
	AppendMenuA(menu, MF_POPUP | (win_desk < 0 ? MF_GRAYED : 0), (UINT_PTR)sub,
				move_label);

	AppendMenuA(menu, MF_SEPARATOR, 0, NULL);
	AppendMenuA(menu, MF_STRING | (v->handle_hotkeys ? MF_CHECKED : 0),
				HK_TOGGLE, "Enable Hotkeys");
	AppendMenuA(menu, MF_STRING | (autostart_on() ? MF_CHECKED : 0),
				CMD_AUTOSTART, "Start with Windows");
	AppendMenuA(menu, MF_STRING, CMD_REFRESH, "Refresh Windows");
	AppendMenuA(menu, MF_STRING, CMD_RECOVER, "Recover Hidden Windows");
	AppendMenuA(menu, MF_STRING, CMD_HELP, "Help");
	AppendMenuA(menu, MF_STRING, CMD_RESTART, "Restart");
	AppendMenuA(menu, MF_SEPARATOR, 0, NULL);
	AppendMenuA(menu, MF_STRING, HK_QUIT, "Quit");

	GetCursorPos(&pt);
	own = v->trayicon.hwnd;
	SetForegroundWindow(own);
	/* selection is delivered as WM_COMMAND to the tray window */
	TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, own, NULL);
	PostMessageA(own, WM_NULL, 0, 0);
	DestroyMenu(menu);
}

void __main(void) __asm__("__main");
void __main(void)
{
	Virgo v = {0};
	MSG msg;
	HANDLE ev;
	DWORD wr;
	g_singleton = CreateMutexA(NULL, FALSE, "virgo_singleton");
	if (g_singleton && GetLastError() == ERROR_ALREADY_EXISTS) {
		/* another instance owns the mutex: request handover and wait until
		   it exits (releasing the mutex); once acquired we own it */
		ev = CreateEventA(NULL, TRUE, FALSE, "virgo_takeover");
		if (ev) {
			SetEvent(ev);
			CloseHandle(ev);
		}
		wr = WaitForSingleObject(g_singleton, 5000);
		if (wr != WAIT_OBJECT_0 && wr != WAIT_ABANDONED) {
			/* the old instance did not hand over: refuse to start a
			   second instance at all */
			CloseHandle(g_singleton);
			ExitProcess(0);
		}
	} else if (g_singleton) {
		/* hold the mutex for the whole lifetime of this instance */
		WaitForSingleObject(g_singleton, 0);
	}
	g_takeover = CreateEventA(NULL, TRUE, FALSE, "virgo_takeover");
	if (g_takeover) {
		ResetEvent(g_takeover);
	}
	SetProcessDPIAware();
	virgo_init(&v);
	/* event driven loop: block on messages OR the takeover event, no timer */
	for (;;) {
		while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) {
				goto done;
			}
			if (msg.message == WM_HOTKEY) {
				if (!virgo_command(&v, (unsigned)msg.wParam)) {
					goto done;
				}
			} else {
				DispatchMessageA(&msg);
			}
		}
		if (virgo_takeover_requested()) {
			virgo_handover(&v);
		}
		MsgWaitForMultipleObjects(g_takeover ? 1 : 0, &g_takeover, FALSE,
								  INFINITE, QS_ALLINPUT);
	}
done:
	virgo_deinit(&v);
	ExitProcess(0);
}
