/* Jig Rack -- showing an app on all virtual desktops.
 * Copyright (C) 2026 Jon Raiford. GPL-3.0-or-later; see LICENSE.
 *
 * Task View's "Show windows from this app on all desktops", for the Workspace's apps. Windows has no documented way
 * to do this: it's Explorer's own IVirtualDesktopPinnedApps, reached through the immersive shell, with the app named
 * by its app ID (AUMID), which Explorer's view of one of the app's windows gives. Those interfaces have been the same
 * from Windows 10 to 11 (checked on 26300); if a future Windows changes them, the calls fail and the log says so,
 * and nothing else is affected. Explorer itself remembers the setting for the app. */
#define COBJMACROS
#include "jigrack.h"
#include <servprov.h>
#pragma comment(lib, "ole32.lib")

static const CLSID CLSID_ImmersiveShell = { 0xC2F03A33, 0x21F5, 0x47FA, { 0xB4, 0xBB, 0x15, 0x63, 0x62, 0xA2, 0xF2, 0x39 } };
static const GUID SID_PinnedApps = { 0xB5A399E7, 0x1C87, 0x46B8, { 0x88, 0xE9, 0xFC, 0x57, 0x47, 0xB1, 0x71, 0xBD } };
static const IID IID_PinnedApps = { 0x4CE81583, 0x1E4C, 0x4632, { 0xA6, 0x21, 0x07, 0xA5, 0x35, 0x43, 0x14, 0x8F } };
static const IID IID_ViewCollection = { 0x1841C6D7, 0x4F9D, 0x42C0, { 0xAF, 0x41, 0x87, 0x47, 0x53, 0x8F, 0x10, 0xE5 } };

/* The undocumented interfaces, by their vtable slots (0-2 are IUnknown's). */
typedef HRESULT (STDMETHODCALLTYPE *IsAppIdPinnedFn)(void *, LPCWSTR, BOOL *);   /* IVirtualDesktopPinnedApps 3 */
typedef HRESULT (STDMETHODCALLTYPE *AppIdFn)(void *, LPCWSTR);                  /* 4 PinAppID, 5 UnpinAppID */
typedef HRESULT (STDMETHODCALLTYPE *GetViewForHwndFn)(void *, HWND, void **);   /* IApplicationViewCollection 6 */
typedef HRESULT (STDMETHODCALLTYPE *GetAppUserModelIdFn)(void *, LPWSTR *);     /* IApplicationView 17 */
#define SLOT(p, i) ((*(void ***)(p))[i])
#define RELEASE(p) ((ULONG (STDMETHODCALLTYPE *)(void *))SLOT(p, 2))(p)

/* One of Explorer's services: the pinned apps, or the app views. Asked for each time: Explorer may have restarted. */
static void *shell_service(const GUID *sid, const IID *iid)
{
    IServiceProvider *sp = NULL;
    void *out = NULL;
    HRESULT hr = CoCreateInstance(&CLSID_ImmersiveShell, NULL, CLSCTX_LOCAL_SERVER, &IID_IServiceProvider, (void **)&sp);
    if (SUCCEEDED(hr)) {
        hr = IServiceProvider_QueryService(sp, sid, iid, &out);
        IServiceProvider_Release(sp);
    }
    if (FAILED(hr)) { trace("desktops: Explorer's virtual desktop service isn't available (0x%08lx)", hr); out = NULL; }
    return out;
}

BOOL desktops_app_id(HWND w, wchar_t *out, int cch)
{
    out[0] = 0;
    void *views = shell_service(&IID_ViewCollection, &IID_ViewCollection), *view = NULL;
    if (!views) return FALSE;
    HRESULT hr = ((GetViewForHwndFn)SLOT(views, 6))(views, w, &view);
    if (SUCCEEDED(hr) && view) {
        LPWSTR id = NULL;
        hr = ((GetAppUserModelIdFn)SLOT(view, 17))(view, &id);
        if (SUCCEEDED(hr) && id) wcsncpy_s(out, cch, id, _TRUNCATE);
        CoTaskMemFree(id);
        RELEASE(view);
    }
    RELEASE(views);
    if (!out[0]) trace("desktops: no app ID for window %p (0x%08lx)", (void *)w, hr);
    return out[0] != 0;
}

int desktops_app_pinned(const wchar_t *appId)
{
    void *pins = appId[0] ? shell_service(&SID_PinnedApps, &IID_PinnedApps) : NULL;
    if (!pins) return -1;
    BOOL on = FALSE;
    HRESULT hr = ((IsAppIdPinnedFn)SLOT(pins, 3))(pins, appId, &on);
    RELEASE(pins);
    return SUCCEEDED(hr) ? on != 0 : -1;
}

BOOL desktops_pin_app(const wchar_t *appId, BOOL on)
{
    int now = desktops_app_pinned(appId);
    if (now < 0) return FALSE;
    if (now == (on != 0)) return TRUE;
    void *pins = shell_service(&SID_PinnedApps, &IID_PinnedApps);
    if (!pins) return FALSE;
    HRESULT hr = ((AppIdFn)SLOT(pins, on ? 4 : 5))(pins, appId);
    RELEASE(pins);
    trace("desktops: %ls %s all desktops: 0x%08lx", appId, on ? "shown on" : "no longer on", hr);
    return SUCCEEDED(hr);
}
