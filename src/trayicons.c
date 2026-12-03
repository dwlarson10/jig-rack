/* Jig Rack -- the Tray icons jig.
 * Copyright (C) 2026 Jon Raiford. GPL-3.0-or-later; see LICENSE.
 *
 * Windows 11 hides a new app's tray icon behind the ^ until it's turned on in Settings, so a program can run
 * unnoticed. Three switches, each on its own:
 *   - Show new apps' tray icons: an icon Windows hasn't been told about is turned on.
 *   - Always hide: the listed programs' icons are kept off (new Outlook, Safely Remove Hardware, ...).
 *   - Security alert: Windows Security's shield is kept off, and Jig Rack shows its own warning icon only while
 *     Windows Security reports a problem (antivirus, firewall, updates...); clicking it opens Windows Security.
 *
 * Windows keeps one record per tray icon in HKCU\Control Panel\NotifyIconSettings\<id>: ExecutablePath (or an
 * IconGuid for Windows' own icons) and IsPromoted (1 shown, 0 hidden; missing: not decided, so hidden). Explorer
 * watches those records and applies a change at once; Windows' Settings page does nothing more than write them.
 * A choice made there (1 or 0) is left alone unless the program is on the hide list. Jig Rack never deletes a record.
 *
 * What it watches: the records (Windows' registry change notification, so a new app's icon is set as soon as
 * Explorer writes its record) and Windows Security's status (its own change notification). No polling. */
#define COBJMACROS
#include "jigrack.h"
#include <shlwapi.h>
#include <shlobj.h>
#include <wscapi.h>
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "wscapi.lib")
#pragma comment(lib, "version.lib")

#define ICONS_KEY L"Control Panel\\NotifyIconSettings"
#define SHIELD_EXE L"SecurityHealthSystray.exe"

/* Windows' own icons, which are explorer.exe's and known by their GUID. */
static const struct { const wchar_t *guid, *name; } SYSTEM_ICONS[] = {
    { L"{7820AE78-23E3-4229-82C1-E41CB67D5B9C}", L"Safely Remove Hardware and Eject Media" },
};

/* ---------------------------------------------------------------- the rules ----------------------------------- */

/* Is the icon (its program's path, or its GUID) in the list? Entries are "{GUID}", a file name ("olk.exe") or the
   end of a path (with a backslash); separated by ';'; case doesn't matter. */
static BOOL listed(const wchar_t *exePath, const wchar_t *guid, const wchar_t *list)
{
    const wchar_t *file = PathFindFileNameW(exePath);
    size_t plen = wcslen(exePath);
    for (const wchar_t *p = list; *p;) {
        while (*p == L';' || *p == L' ') p++;
        const wchar_t *e = p;
        while (*e && *e != L';') e++;
        size_t n = e - p;
        while (n && p[n - 1] == L' ') n--;
        if (n) {
            BOOL path = FALSE;
            for (size_t i = 0; i < n; i++) if (p[i] == L'\\') path = TRUE;
            if (p[0] == L'{') {
                if (guid[0] && wcslen(guid) == n && !_wcsnicmp(guid, p, n)) return TRUE;
            } else if (path ? plen >= n && !_wcsnicmp(exePath + plen - n, p, n) : wcslen(file) == n && !_wcsnicmp(file, p, n)) {
                return TRUE;
            }
        }
        p = e;
    }
    return FALSE;
}

int trayicons_want(const wchar_t *exePath, const wchar_t *guid, int current, BOOL showNew, BOOL hideOn,
                   const wchar_t *hide, BOOL security)
{
    BOOL off = (hideOn && listed(exePath, guid, hide)) || (security && !_wcsicmp(PathFindFileNameW(exePath), SHIELD_EXE));
    if (off) return current == 0 ? -1 : 0;
    return showNew && current < 0 ? 1 : -1;                         /* only undecided ones: Windows' choices stay */
}

/* Every record: calls fn(key, exe, guid, current) with the record's key open for reading and writing. */
typedef void (*RecordFn)(HKEY k, const wchar_t *exe, const wchar_t *guid, int current, void *ctx);

static void each_record(RecordFn fn, void *ctx)
{
    HKEY root;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, ICONS_KEY, 0, KEY_READ, &root)) return;
    wchar_t name[64];
    for (DWORD i = 0;; i++) {
        DWORD cch = ARRAYSIZE(name);
        if (RegEnumKeyExW(root, i, name, &cch, NULL, NULL, NULL, NULL)) break;
        HKEY k;
        if (RegOpenKeyExW(root, name, 0, KEY_READ | KEY_SET_VALUE, &k)) continue;
        wchar_t exe[MAX_PATH * 2] = L"", guid[48] = L"";
        DWORD size = sizeof exe, gsize = sizeof guid, v = 0, vsize = sizeof v;
        RegGetValueW(k, NULL, L"ExecutablePath", RRF_RT_REG_SZ, NULL, exe, &size);
        RegGetValueW(k, NULL, L"IconGuid", RRF_RT_REG_SZ, NULL, guid, &gsize);
        int current = RegGetValueW(k, NULL, L"IsPromoted", RRF_RT_REG_DWORD, NULL, &v, &vsize) ? -1 : v != 0;
        if (exe[0]) fn(k, exe, guid, current, ctx);
        RegCloseKey(k);
    }
    RegCloseKey(root);
}

static BOOL set_promoted(HKEY k, const wchar_t *exe, DWORD v, BOOL write)
{
    if (write && RegSetValueExW(k, L"IsPromoted", 0, REG_DWORD, (const BYTE *)&v, sizeof v)) return FALSE;
    trace("tray icons: %s %ls (%s)", v ? "show" : "hide", PathFindFileNameW(exe), write ? "set" : "would set");
    return TRUE;
}

typedef struct { BOOL write; int changed; } SweepCtx;

static void sweep_one(HKEY k, const wchar_t *exe, const wchar_t *guid, int current, void *p)
{
    SweepCtx *c = p;
    int want = trayicons_want(exe, guid, current, g_set.trayShowNew, g_set.trayHideOn, g_set.trayHide, g_set.traySecurity);
    if (want >= 0 && set_promoted(k, exe, (DWORD)want, c->write)) c->changed++;
}

int trayicons_sweep(BOOL write)
{
    SweepCtx c = { write, 0 };
    if (g_set.trayShowNew || g_set.trayHideOn || g_set.traySecurity) each_record(sweep_one, &c);
    return c.changed;
}

/* Back on: the icons of programs taken off the list (or when a switch is turned off). */
typedef struct { const wchar_t *list; } RevealCtx;

static void reveal_one(HKEY k, const wchar_t *exe, const wchar_t *guid, int current, void *p)
{
    RevealCtx *c = p;
    if (current != 1 && listed(exe, guid, c->list)) set_promoted(k, exe, 1, TRUE);
}

void trayicons_reveal(const wchar_t *list)
{
    RevealCtx c = { list };
    if (list && list[0]) each_record(reveal_one, &c);
}

/* ---------------------------------------------------------------- names, for the hide list -------------------- */

/* "{F38BF404-...}\Microsoft\...\olk.exe" (a known folder) -> the real path. */
static void real_path(const wchar_t *exe, wchar_t *out, int cch)
{
    wcsncpy_s(out, cch, exe, _TRUNCATE);
    if (exe[0] != L'{') return;
    const wchar_t *end = wcschr(exe, L'}');
    if (!end) return;
    wchar_t g[48] = L"";
    wcsncpy_s(g, ARRAYSIZE(g), exe, end - exe + 1);
    GUID id;
    PWSTR folder = NULL;
    if (SUCCEEDED(CLSIDFromString(g, &id)) && SUCCEEDED(SHGetKnownFolderPath(&id, 0, NULL, &folder)))
        swprintf_s(out, cch, L"%s%s", folder, end + 1);
    CoTaskMemFree(folder);
}

static void file_description(const wchar_t *path, wchar_t *out, int cch)
{
    out[0] = 0;
    DWORD h = 0, size = GetFileVersionInfoSizeW(path, &h);
    if (!size) return;
    void *buf = HeapAlloc(GetProcessHeap(), 0, size);
    struct { WORD lang, cp; } *tr;
    UINT len;
    if (buf && GetFileVersionInfoW(path, 0, size, buf) && VerQueryValueW(buf, L"\\VarFileInfo\\Translation", (void **)&tr, &len) && len) {
        wchar_t key[64], *v;
        swprintf_s(key, 64, L"\\StringFileInfo\\%04x%04x\\FileDescription", tr->lang, tr->cp);
        if (VerQueryValueW(buf, key, (void **)&v, &len) && len > 1) wcsncpy_s(out, cch, v, _TRUNCATE);
    }
    if (buf) HeapFree(GetProcessHeap(), 0, buf);
}

typedef struct { TrayProgram *out; int n, max; } ProgCtx;

static void add_program(ProgCtx *c, const wchar_t *key, const wchar_t *name)
{
    for (int i = 0; i < c->n; i++) if (!_wcsicmp(c->out[i].key, key)) return;
    if (c->n >= c->max) return;
    wcsncpy_s(c->out[c->n].key, ARRAYSIZE(c->out[c->n].key), key, _TRUNCATE);
    wcsncpy_s(c->out[c->n].name, ARRAYSIZE(c->out[c->n].name), name, _TRUNCATE);
    c->n++;
}

static void program_one(HKEY k, const wchar_t *exe, const wchar_t *guid, int current, void *p)
{
    (void)current;
    ProgCtx *c = p;
    const wchar_t *file = PathFindFileNameW(exe);
    if (!_wcsicmp(file, L"explorer.exe")) {                           /* Windows' own: only the ones with a name */
        for (int i = 0; i < (int)ARRAYSIZE(SYSTEM_ICONS); i++)
            if (!_wcsicmp(guid, SYSTEM_ICONS[i].guid)) add_program(c, SYSTEM_ICONS[i].guid, SYSTEM_ICONS[i].name);
        return;
    }
    if (!_wcsicmp(file, L"JigRack.exe")) return;
    wchar_t path[MAX_PATH * 2], name[128];
    real_path(exe, path, ARRAYSIZE(path));
    file_description(path, name, ARRAYSIZE(name));
    if (!name[0]) {
        DWORD size = sizeof name;
        if (RegGetValueW(k, NULL, L"InitialTooltip", RRF_RT_REG_SZ, NULL, name, &size) || !name[0])
            wcscpy_s(name, ARRAYSIZE(name), file);
    }
    add_program(c, file, name);
}

int trayicons_programs(TrayProgram *out, int max)
{
    ProgCtx c = { out, 0, max };
    each_record(program_one, &c);
    for (int i = 1; i < c.n; i++)                                     /* by name */
        for (int j = i; j > 0 && _wcsicmp(out[j - 1].name, out[j].name) > 0; j--) {
            TrayProgram t = out[j]; out[j] = out[j - 1]; out[j - 1] = t;
        }
    return c.n;
}

void trayicons_name(const wchar_t *key, wchar_t *out, int cch)
{
    TrayProgram all[64];
    int n = trayicons_programs(all, 64);
    for (int i = 0; i < n; i++) if (!_wcsicmp(all[i].key, key)) { wcsncpy_s(out, cch, all[i].name, _TRUNCATE); return; }
    wcsncpy_s(out, cch, key, _TRUNCATE);                              /* not running lately: its file name */
}

/* ---------------------------------------------------------------- watching ------------------------------------ */

static HWND g_notify;
static HANDLE g_stop, g_thread;
static HANDLE g_wsc;

static DWORD WINAPI watch_thread(void *unused)
{
    (void)unused;
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, ICONS_KEY, 0, KEY_NOTIFY, &k)) return 0;
    HANDLE ev = CreateEventW(NULL, FALSE, FALSE, NULL);
    for (;;) {
        if (RegNotifyChangeKeyValue(k, TRUE, REG_NOTIFY_CHANGE_NAME | REG_NOTIFY_CHANGE_LAST_SET, ev, TRUE)) break;
        HANDLE hs[2] = { ev, g_stop };
        if (WaitForMultipleObjects(2, hs, FALSE, INFINITE) != WAIT_OBJECT_0) break;
        Sleep(250);                                                   /* a burst of writes: once for all of them */
        PostMessageW(g_notify, WM_TRAYICONS, 0, 0);
    }
    CloseHandle(ev);
    RegCloseKey(k);
    return 0;
}

static DWORD WINAPI security_changed(LPVOID unused)
{
    (void)unused;
    PostMessageW(g_notify, WM_SECURITY, 0, 0);
    return 0;
}

void trayicons_start(HWND notify)
{
    g_notify = notify;
    if (!g_stop) g_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_thread) g_thread = CreateThread(NULL, 0, watch_thread, NULL, 0, NULL);
    if (!g_wsc) {
        HRESULT hr = WscRegisterForChanges(NULL, &g_wsc, security_changed, NULL);
        if (FAILED(hr)) { trace("tray icons: Windows Security's change notification: 0x%08lx", hr); g_wsc = NULL; }
    }
}

void trayicons_stop(void)
{
    if (g_stop) SetEvent(g_stop);
    if (g_thread) { WaitForSingleObject(g_thread, 2000); CloseHandle(g_thread); g_thread = NULL; }
    if (g_wsc) { WscUnRegisterChanges(g_wsc); g_wsc = NULL; }
}

/* ---------------------------------------------------------------- Windows Security ---------------------------- */

BOOL trayicons_security_problem(wchar_t *what, int cch)
{
    static const struct { DWORD p; const wchar_t *name; } ps[] = {
        { WSC_SECURITY_PROVIDER_ANTIVIRUS, L"antivirus" }, { WSC_SECURITY_PROVIDER_FIREWALL, L"firewall" },
        { WSC_SECURITY_PROVIDER_AUTOUPDATE_SETTINGS, L"updates" }, { WSC_SECURITY_PROVIDER_ANTISPYWARE, L"spyware protection" },
        { WSC_SECURITY_PROVIDER_INTERNET_SETTINGS, L"internet settings" },
        { WSC_SECURITY_PROVIDER_USER_ACCOUNT_CONTROL, L"User Account Control" }, { WSC_SECURITY_PROVIDER_SERVICE, L"Security Center" },
    };
    what[0] = 0;
    for (int i = 0; i < (int)ARRAYSIZE(ps); i++) {
        WSC_SECURITY_PROVIDER_HEALTH h = WSC_SECURITY_PROVIDER_HEALTH_GOOD;
        if (FAILED(WscGetSecurityProviderHealth(ps[i].p, &h))) continue;
        if (h != WSC_SECURITY_PROVIDER_HEALTH_POOR && h != WSC_SECURITY_PROVIDER_HEALTH_SNOOZE) continue;
        if (what[0]) wcscat_s(what, cch, L", ");
        wcscat_s(what, cch, ps[i].name);
    }
    return what[0] != 0;
}
