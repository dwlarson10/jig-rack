/* Jig Rack -- the off-screen rescue jig.
 * Copyright (C) 2026 Jon Raiford. GPL-3.0-or-later; see LICENSE.
 *
 * A window sometimes ends up with its title bar off every monitor (after docking or undocking, or a change of
 * monitor layout), so it can't be dragged back. This spots such windows and moves them onto the nearest monitor's
 * work area: same size unless it's bigger than the monitor, as close to where it was as fits. Automatically, or after
 * a notification you click; and the tray menu's "Rescue off-screen windows" does it at once.
 *
 * What counts: visible windows a person uses (titled; unowned app windows, or dialogs with a title bar), not tool
 * windows, not cloaked ones (on another virtual desktop), not this app's. A minimized window isn't on screen at all,
 * so for it the place it will be restored to is checked (and fixed) instead. Jig Rack is per-monitor DPI aware, so
 * all of this is in real pixels across monitors with different scaling.
 *
 * When: the monitors change (after a moment, once the layout settles), a window is shown, moved or restored, and a
 * light check every minute. */
#include "jigrack.h"
#include <dwmapi.h>
#include <shlwapi.h>
#include <shellscalingapi.h>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "shlwapi.lib")

#define LOG_MAX 20

/* ---------------------------------------------------------------- the rules (no windows involved) -------------- */

/* Can the title bar be grabbed: does some monitor's work area hold at least minWidth of it, and at least half its
   height? */
BOOL rescue_reachable(const RECT *band, const RECT *works, int n, int minWidth)
{
    int needH = (band->bottom - band->top) / 2;
    if (needH < 1) needH = 1;
    for (int k = 0; k < n; k++) {
        RECT x;
        if (IntersectRect(&x, band, &works[k]) && x.right - x.left >= minWidth && x.bottom - x.top >= needH) return TRUE;
    }
    return FALSE;
}

/* Where it goes in a work area: its size (cut to the work area if bigger), as close to where it was as fits. */
void rescue_target(const RECT *frame, const RECT *work, RECT *out)
{
    int w = frame->right - frame->left, h = frame->bottom - frame->top;
    int W = work->right - work->left, H = work->bottom - work->top;
    if (w > W) w = W;
    if (h > H) h = H;
    int x = frame->left, y = frame->top;
    if (x + w > work->right) x = work->right - w;
    if (x < work->left) x = work->left;
    if (y + h > work->bottom) y = work->bottom - h;
    if (y < work->top) y = work->top;
    SetRect(out, x, y, x + w, y + h);
}

/* ---------------------------------------------------------------- finding them -------------------------------- */

static HWND g_owner;
static HWINEVENTHOOK g_hooks[3];
static wchar_t g_moves[LOG_MAX][200];
static int g_nmoves;                              /* entries in g_moves, newest last */
static HWND g_notified[32];                     /* "ask" mode: windows already in a notification */
static int g_nnotified;
static BOOL g_pending;                          /* a notification about off-screen windows is up */
static struct { HWND w; int tries; } g_tried[32];   /* moved but still off-screen: give up after two tries */

typedef struct {
    HWND w;
    BOOL minimized;
    RECT frame;                                 /* visible frame now (minimized: where it will be restored) */
    RECT to;                                    /* where it goes */
    HMONITOR mon;
    wchar_t name[96];                           /* title, for the log and the notification */
} Lost;

typedef struct { Lost *out; int n, max; RECT works[16]; int nworks; } Scan;

static BOOL excluded(DWORD pid)
{
    if (!g_set.rsExCount) return FALSE;
    wchar_t path[MAX_PATH];
    DWORD cch = MAX_PATH;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return FALSE;
    BOOL ok = QueryFullProcessImageNameW(p, 0, path, &cch);
    CloseHandle(p);
    if (!ok) return FALSE;
    const wchar_t *file = PathFindFileNameW(path);
    for (int i = 0; i < g_set.rsExCount; i++)                         /* by file name: survives app updates */
        if (!_wcsicmp(PathFindFileNameW(g_set.rsExclude[i]), file)) return TRUE;
    return FALSE;
}

/* A window a person moves around: visible, titled, not cloaked, not a tool window, ours or a helper; unowned, or an
   owned dialog with a title bar. */
static BOOL counts(HWND w)
{
    if (!IsWindowVisible(w) || GetWindowTextLengthW(w) == 0) return FALSE;
    LONG_PTR st = GetWindowLongPtrW(w, GWL_STYLE), ex = GetWindowLongPtrW(w, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) && !(ex & WS_EX_APPWINDOW)) return FALSE;
    if (ex & WS_EX_NOACTIVATE) return FALSE;
    if (GetWindow(w, GW_OWNER) && (st & WS_CAPTION) != WS_CAPTION && !(ex & WS_EX_APPWINDOW)) return FALSE;
    DWORD cloaked = 0;
    DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof cloaked);
    if (cloaked) return FALSE;
    wchar_t cls[64];
    GetClassNameW(w, cls, 64);
    static const wchar_t *skip[] = { L"PseudoConsoleWindow", L"Progman", L"WorkerW", L"Shell_TrayWnd",
                                     L"Shell_SecondaryTrayWnd", L"JigRackDownloads", L"JigRackCountdown" };
    for (int i = 0; i < (int)ARRAYSIZE(skip); i++) if (!wcscmp(cls, skip[i])) return FALSE;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return pid != GetCurrentProcessId() && !excluded(pid);
}

static BOOL gave_up(HWND w)
{
    for (int i = 0; i < (int)ARRAYSIZE(g_tried); i++) if (g_tried[i].w == w) return g_tried[i].tries >= 2;
    return FALSE;
}

static void tried(HWND w)
{
    int free = -1;
    for (int i = 0; i < (int)ARRAYSIZE(g_tried); i++) {
        if (g_tried[i].w == w) { g_tried[i].tries++; return; }
        if (free < 0 && (!g_tried[i].w || !IsWindow(g_tried[i].w))) free = i;
    }
    if (free >= 0) { g_tried[free].w = w; g_tried[free].tries = 1; }
}

static BOOL CALLBACK scan_enum(HWND w, LPARAM lp)
{
    Scan *s = (Scan *)lp;
    if (s->n >= s->max || !counts(w) || gave_up(w)) return TRUE;
    Lost l;
    ZeroMemory(&l, sizeof l);
    l.w = w;
    l.minimized = IsIconic(w);
    if (l.minimized) {
        /* where it will come back to: the normal position, in coordinates relative to the main monitor's work area */
        WINDOWPLACEMENT wp = { sizeof wp };
        if (!GetWindowPlacement(w, &wp) || IsZoomed(w)) return TRUE;
        MONITORINFO pm = { sizeof pm };
        GetMonitorInfoW(MonitorFromPoint((POINT){ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &pm);
        l.frame = wp.rcNormalPosition;
        if (!(GetWindowLongPtrW(w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) OffsetRect(&l.frame, pm.rcWork.left, pm.rcWork.top);
    } else {
        if (IsZoomed(w)) return TRUE;                                 /* maximized: on a monitor by definition */
        if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &l.frame, sizeof l.frame)))
            GetWindowRect(w, &l.frame);
    }
    if (l.frame.right - l.frame.left <= 0 || l.frame.bottom - l.frame.top <= 0) return TRUE;
    UINT dpi = GetDpiForWindow(w);
    if (!dpi) dpi = 96;
    int caption = GetSystemMetricsForDpi(SM_CYCAPTION, dpi) + GetSystemMetricsForDpi(SM_CYFRAME, dpi);
    if (caption < MulDiv(20, dpi, 96)) caption = MulDiv(20, dpi, 96);
    RECT band = l.frame;
    if (band.bottom > band.top + caption) band.bottom = band.top + caption;
    l.mon = MonitorFromRect(&l.frame, MONITOR_DEFAULTTONEAREST);
    UINT mdpi = 96, dy;
    GetDpiForMonitor(l.mon, MDT_EFFECTIVE_DPI, &mdpi, &dy);
    int minWidth = MulDiv(g_set.rsVisible, mdpi, 96);
    if (minWidth > (l.frame.right - l.frame.left) / 2) minWidth = (l.frame.right - l.frame.left) / 2;
    if (rescue_reachable(&band, s->works, s->nworks, minWidth)) return TRUE;
    MONITORINFO mi = { sizeof mi };
    GetMonitorInfoW(l.mon, &mi);
    rescue_target(&l.frame, &mi.rcWork, &l.to);
    GetWindowTextW(w, l.name, ARRAYSIZE(l.name));
    s->out[s->n++] = l;
    return TRUE;
}

static BOOL CALLBACK work_enum(HMONITOR m, HDC dc, LPRECT r, LPARAM lp)
{
    (void)dc; (void)r;
    Scan *s = (Scan *)lp;
    MONITORINFO mi = { sizeof mi };
    if (s->nworks < 16 && GetMonitorInfoW(m, &mi)) s->works[s->nworks++] = mi.rcWork;
    return TRUE;
}

static int scan(Lost *out, int max)
{
    Scan s = { out, 0, max };
    EnumDisplayMonitors(NULL, NULL, work_enum, (LPARAM)&s);
    EnumWindows(scan_enum, (LPARAM)&s);
    return s.n;
}

/* ---------------------------------------------------------------- moving them --------------------------------- */

static void log_add(const wchar_t *text)
{
    if (g_nmoves == LOG_MAX) { MoveMemory(g_moves[0], g_moves[1], (LOG_MAX - 1) * sizeof g_moves[0]); g_nmoves--; }
    SYSTEMTIME t;
    GetLocalTime(&t);
    swprintf_s(g_moves[g_nmoves++], ARRAYSIZE(g_moves[0]), L"%02d:%02d  %s", t.wHour, t.wMinute, text);
    settings_window_refresh();
}

static void monitor_name(HMONITOR mon, wchar_t *out, int cch)
{
    MONITORINFOEXW mi;
    mi.cbSize = sizeof mi;
    GetMonitorInfoW(mon, (MONITORINFO *)&mi);
    MonitorDesc m[16];
    int n = monitors_list(m, 16);
    swprintf_s(out, cch, L"%s", mi.szDevice);
    for (int k = 0; k < n; k++) if (!_wcsicmp(m[k].gdi, mi.szDevice)) swprintf_s(out, cch, L"%s", m[k].name);
}

static BOOL move_back(const Lost *l)
{
    BOOL ok;
    if (l->minimized) {
        /* stays minimized; it will come back on the monitor */
        WINDOWPLACEMENT wp = { sizeof wp };
        GetWindowPlacement(l->w, &wp);
        MONITORINFO pm = { sizeof pm };
        GetMonitorInfoW(MonitorFromPoint((POINT){ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &pm);
        RECT n = l->to;
        if (!(GetWindowLongPtrW(l->w, GWL_EXSTYLE) & WS_EX_TOOLWINDOW)) OffsetRect(&n, -pm.rcWork.left, -pm.rcWork.top);
        wp.rcNormalPosition = n;
        wp.showCmd = SW_SHOWMINNOACTIVE;
        wp.flags = 0;
        ok = SetWindowPlacement(l->w, &wp);
    } else {
        /* the visible frame to the target: allow for the invisible resize borders */
        RECT wr;
        GetWindowRect(l->w, &wr);
        int ml = l->frame.left - wr.left, mt = l->frame.top - wr.top, mr = wr.right - l->frame.right, mb = wr.bottom - l->frame.bottom;
        BOOL resize = l->to.right - l->to.left != l->frame.right - l->frame.left ||
                      l->to.bottom - l->to.top != l->frame.bottom - l->frame.top;
        ok = SetWindowPos(l->w, NULL, l->to.left - ml, l->to.top - mt, l->to.right - l->to.left + ml + mr,
                          l->to.bottom - l->to.top + mt + mb,
                          SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS | (resize ? 0 : SWP_NOSIZE));
    }
    DWORD err = ok ? 0 : GetLastError();
    tried(l->w);
    wchar_t mon[64], text[200];
    monitor_name(MonitorFromRect(&l->to, MONITOR_DEFAULTTONEAREST), mon, 64);
    if (ok)
        swprintf_s(text, ARRAYSIZE(text), L"%s: %s %s", l->name, l->minimized ? L"will come back on" : L"moved back to", mon);
    else
        swprintf_s(text, ARRAYSIZE(text), L"%s: can't move it%s", l->name, err == ERROR_ACCESS_DENIED ? L" (it runs as administrator)" : L"");
    trace("rescue: %ls (frame %ld,%ld,%ld,%ld -> %ld,%ld,%ld,%ld)", text, l->frame.left, l->frame.top, l->frame.right,
          l->frame.bottom, l->to.left, l->to.top, l->to.right, l->to.bottom);
    log_add(text);
    return ok;
}

/* Move every off-screen window back now (the tray command, a click on the notification, or "automatic"). */
int rescue_now(BOOL quiet)
{
    Lost lost[32];
    int n = scan(lost, 32), moved = 0;
    for (int i = 0; i < n; i++) moved += move_back(&lost[i]) ? 1 : 0;
    g_pending = FALSE;
    g_nnotified = 0;
    if (!quiet) {
        wchar_t text[128];
        if (!n) wcscpy_s(text, 128, L"No windows were off-screen.");
        else swprintf_s(text, 128, L"Moved %d window%s back onto the screen.", moved, moved == 1 ? L"" : L"s");
        tray_notify(TRUE, L"Off-screen windows", text);
    }
    return moved;
}

/* The check the triggers run: automatic mode moves them; "tell me" mode notifies about ones it hasn't yet. */
static void check(void)
{
    if (!g_set.rsOn) return;
    Lost lost[32];
    int n = scan(lost, 32);
    if (!n) return;
    if (!g_set.rsAsk) {
        for (int i = 0; i < n; i++) move_back(&lost[i]);
        return;
    }
    int fresh = 0;
    for (int i = 0; i < n; i++) {
        int k;
        for (k = 0; k < g_nnotified && g_notified[k] != lost[i].w; k++) {}
        if (k == g_nnotified) { fresh++; if (g_nnotified < (int)ARRAYSIZE(g_notified)) g_notified[g_nnotified++] = lost[i].w; }
    }
    if (!fresh) return;
    wchar_t text[256];
    if (n == 1) swprintf_s(text, 256, L"\"%s\" is off-screen. Click here to bring it back.", lost[0].name);
    else swprintf_s(text, 256, L"%d windows are off-screen, including \"%s\". Click here to bring them back.", n, lost[0].name);
    trace("rescue: %d off-screen window(s); asking", n);
    g_pending = TRUE;
    tray_notify(FALSE, L"Off-screen windows", text);
}

BOOL rescue_balloon_clicked(void)
{
    if (!g_pending) return FALSE;
    rescue_now(TRUE);
    return TRUE;
}

/* --offscreen: what would be moved, in the log. Moves nothing. */
void rescue_report(void)
{
    Lost lost[32];
    int n = scan(lost, 32);
    trace("off-screen: %d window(s) whose title bar is out of reach", n);
    for (int i = 0; i < n; i++)
        trace("  %ls%s: %ld,%ld,%ld,%ld -> %ld,%ld,%ld,%ld", lost[i].name, lost[i].minimized ? " (minimized; restores there)" : "",
              lost[i].frame.left, lost[i].frame.top, lost[i].frame.right, lost[i].frame.bottom,
              lost[i].to.left, lost[i].to.top, lost[i].to.right, lost[i].to.bottom);
}

int rescue_log_count(void) { return g_nmoves; }
const wchar_t *rescue_log_line(int i) { return i >= 0 && i < g_nmoves ? g_moves[i] : L""; }

/* ---------------------------------------------------------------- when to check ------------------------------- */

static void CALLBACK on_event(HWINEVENTHOOK h, DWORD ev, HWND w, LONG obj, LONG child, DWORD thread, DWORD time)
{
    (void)h; (void)ev; (void)thread; (void)time;
    if (obj != OBJID_WINDOW || child != CHILDID_SELF || !w || GetAncestor(w, GA_ROOT) != w) return;
    SetTimer(g_owner, TIMER_RESCUE, 700, NULL);                       /* once things settle */
}

void rescue_init(HWND owner)
{
    g_owner = owner;
    rescue_apply();
}

/* Settings changed: the hooks and the minute's check are on only while the rescue is. */
void rescue_apply(void)
{
    for (int i = 0; i < 3; i++) if (g_hooks[i]) { UnhookWinEvent(g_hooks[i]); g_hooks[i] = NULL; }
    KillTimer(g_owner, TIMER_RESCUE);
    KillTimer(g_owner, TIMER_RESCUE_SWEEP);
    ZeroMemory(g_tried, sizeof g_tried);
    if (!g_set.rsOn || !g_owner) return;
    DWORD f = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    g_hooks[0] = SetWinEventHook(EVENT_OBJECT_SHOW, EVENT_OBJECT_SHOW, NULL, on_event, 0, 0, f);
    g_hooks[1] = SetWinEventHook(EVENT_SYSTEM_MOVESIZEEND, EVENT_SYSTEM_MOVESIZEEND, NULL, on_event, 0, 0, f);
    g_hooks[2] = SetWinEventHook(EVENT_SYSTEM_MINIMIZEEND, EVENT_SYSTEM_MINIMIZEEND, NULL, on_event, 0, 0, f);
    SetTimer(g_owner, TIMER_RESCUE_SWEEP, 60000, NULL);
    SetTimer(g_owner, TIMER_RESCUE, 1500, NULL);                      /* a first look */
    trace("rescue: on (%s, at least %d px of title bar)", g_set.rsAsk ? "ask first" : "automatic", g_set.rsVisible);
}

void rescue_display_changed(void)
{
    ZeroMemory(g_tried, sizeof g_tried);                              /* a new layout: try again */
    if (g_set.rsOn) SetTimer(g_owner, TIMER_RESCUE, 2500, NULL);      /* after the layout settles */
}

void rescue_tick(UINT_PTR id)
{
    if (id == TIMER_RESCUE) KillTimer(g_owner, TIMER_RESCUE);
    check();
}
