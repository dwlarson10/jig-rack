/* Jig Rack -- the off-screen rescue: the tray menu's "Rescue off-screen windows".
 * Copyright (C) 2026 Jon Raiford. GPL-3.0-or-later; see LICENSE.
 *
 * A window sometimes ends up with its title bar off every monitor (after docking or undocking, or a change of
 * monitor layout), so it can't be dragged back. When you choose the menu item, each such window is moved onto the
 * nearest monitor's work area: the same size unless it's bigger than the monitor, as close to where it was as fits.
 * It runs only when chosen: nothing watches windows in the background.
 *
 * What counts: visible windows a person uses (titled; unowned app windows, or dialogs with a title bar), not tool
 * windows, not cloaked ones (on another virtual desktop), not maximized ones, not this app's. A minimized window
 * isn't on screen at all, so for it the place it will be restored to is checked (and fixed) instead. Jig Rack is
 * per-monitor DPI aware, so all of this is in real pixels across monitors with different scaling. */
#include "jigrack.h"
#include <dwmapi.h>
#include <shellscalingapi.h>
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shcore.lib")

#define MIN_VISIBLE 50          /* px of title bar (at 100% scaling) that must be on a monitor to grab it */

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

typedef struct {
    HWND w;
    BOOL minimized;
    RECT frame;                                 /* visible frame now (minimized: where it will be restored) */
    RECT to;                                    /* where it goes */
    wchar_t name[96];                           /* its title, for the log */
} Lost;

typedef struct { Lost *out; int n, max; RECT works[16]; int nworks; } Scan;

/* A window a person moves around: visible, titled, not cloaked, not a tool window, not ours or a helper; unowned, or
   an owned dialog with a title bar. */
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
                                     L"Shell_SecondaryTrayWnd" };
    for (int i = 0; i < (int)ARRAYSIZE(skip); i++) if (!wcscmp(cls, skip[i])) return FALSE;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    return pid != GetCurrentProcessId();
}

static BOOL CALLBACK scan_enum(HWND w, LPARAM lp)
{
    Scan *s = (Scan *)lp;
    if (s->n >= s->max || !counts(w) || IsZoomed(w)) return TRUE;   /* maximized: on a monitor by definition */
    Lost l;
    ZeroMemory(&l, sizeof l);
    l.w = w;
    l.minimized = IsIconic(w);
    if (l.minimized) {
        /* where it will come back to: the normal position, in coordinates relative to the main monitor's work area */
        WINDOWPLACEMENT wp = { sizeof wp };
        if (!GetWindowPlacement(w, &wp)) return TRUE;
        MONITORINFO pm = { sizeof pm };
        GetMonitorInfoW(MonitorFromPoint((POINT){ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &pm);
        l.frame = wp.rcNormalPosition;
        OffsetRect(&l.frame, pm.rcWork.left, pm.rcWork.top);
    } else if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &l.frame, sizeof l.frame))) {
        GetWindowRect(w, &l.frame);
    }
    if (l.frame.right - l.frame.left <= 0 || l.frame.bottom - l.frame.top <= 0) return TRUE;
    /* the title bar: the top of the frame, as tall as a caption at the window's scaling */
    UINT dpi = GetDpiForWindow(w);
    if (!dpi) dpi = 96;
    int caption = GetSystemMetricsForDpi(SM_CYCAPTION, dpi) + GetSystemMetricsForDpi(SM_CYFRAME, dpi);
    if (caption < MulDiv(20, dpi, 96)) caption = MulDiv(20, dpi, 96);
    RECT band = l.frame;
    if (band.bottom > band.top + caption) band.bottom = band.top + caption;
    HMONITOR mon = MonitorFromRect(&l.frame, MONITOR_DEFAULTTONEAREST);
    UINT mdpi = 96, dy;
    GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &mdpi, &dy);
    int minWidth = MulDiv(MIN_VISIBLE, mdpi, 96);
    if (minWidth > (l.frame.right - l.frame.left) / 2) minWidth = (l.frame.right - l.frame.left) / 2;
    if (rescue_reachable(&band, s->works, s->nworks, minWidth)) return TRUE;
    MONITORINFO mi = { sizeof mi };
    GetMonitorInfoW(mon, &mi);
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

static BOOL move_back(const Lost *l)
{
    BOOL ok;
    if (l->minimized) {                                               /* stays minimized; comes back on screen */
        WINDOWPLACEMENT wp = { sizeof wp };
        GetWindowPlacement(l->w, &wp);
        MONITORINFO pm = { sizeof pm };
        GetMonitorInfoW(MonitorFromPoint((POINT){ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &pm);
        wp.rcNormalPosition = l->to;
        OffsetRect(&wp.rcNormalPosition, -pm.rcWork.left, -pm.rcWork.top);
        wp.showCmd = SW_SHOWMINNOACTIVE;
        wp.flags = 0;
        ok = SetWindowPlacement(l->w, &wp);
    } else {                                                          /* the visible frame to the target */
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
    trace("rescue: %ls%s: %ld,%ld,%ld,%ld -> %ld,%ld,%ld,%ld%s", l->name, l->minimized ? " (minimized)" : "",
          l->frame.left, l->frame.top, l->frame.right, l->frame.bottom, l->to.left, l->to.top, l->to.right, l->to.bottom,
          ok ? "" : err == ERROR_ACCESS_DENIED ? ": can't move it (it runs as administrator)" : ": can't move it");
    return ok;
}

/* The tray menu's "Rescue off-screen windows": move every one back, and say how many. */
int rescue_now(void)
{
    Lost lost[32];
    int n = scan(lost, 32), moved = 0;
    for (int i = 0; i < n; i++) moved += move_back(&lost[i]) ? 1 : 0;
    wchar_t text[160];
    if (!n) wcscpy_s(text, 160, L"No windows were off-screen.");
    else if (moved == n) swprintf_s(text, 160, L"Moved %d window%s back onto the screen.", moved, moved == 1 ? L"" : L"s");
    else swprintf_s(text, 160, L"Moved %d of %d off-screen windows back; the others can't be moved (see the log).", moved, n);
    tray_notify(moved == n, L"Off-screen windows", text);
    return moved;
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
