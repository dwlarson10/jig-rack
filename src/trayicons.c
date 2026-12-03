/* Jig Rack -- the Tray icons jig.
 * Copyright (C) 2026 Jon Raiford. GPL-3.0-or-later; see LICENSE.
 *
 * Windows 11 hides a new app's tray icon behind the ^ until it's turned on in Settings, so a running app can go
 * unnoticed. This shows them all instead, except the programs listed (new Outlook's icon, say).
 *
 * Windows keeps one record per tray icon in HKCU\Control Panel\NotifyIconSettings\<id>: ExecutablePath, and
 * IsPromoted (1 shown, 0 hidden; missing: not decided yet, so hidden). Jig Rack sets the undecided ones to shown and
 * the listed programs' to hidden; a choice made in Windows' own settings (1 or 0) is left alone. Explorer reads the
 * records only when it starts (checked on build 26300: a changed record, a settings broadcast or the icon being
 * added again don't apply it), so the changes show at the next sign-in, or at once with "Apply tray icon changes",
 * which restarts Explorer. The records are checked at start and whenever the tray menu opens: nothing watches. */
#include "jigrack.h"
#include <shlwapi.h>
#include <restartmanager.h>
#pragma comment(lib, "rstrtmgr.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "advapi32.lib")

#define ICONS_KEY L"Control Panel\\NotifyIconSettings"

static BOOL g_pending;          /* records changed since Explorer last started */

/* Is the program (a path, or "{known folder}\...\olk.exe") in the list? Entries are file names ("olk.exe") or, with
   a backslash, the end of a path; separated by ';' or new lines; case doesn't matter. */
static BOOL listed(const wchar_t *exePath, const wchar_t *list)
{
    const wchar_t *file = PathFindFileNameW(exePath);
    size_t plen = wcslen(exePath);
    for (const wchar_t *p = list; *p;) {
        while (*p == L';' || *p == L'\r' || *p == L'\n' || *p == L' ') p++;
        const wchar_t *e = p;
        while (*e && *e != L';' && *e != L'\r' && *e != L'\n') e++;
        size_t n = e - p;
        while (n && p[n - 1] == L' ') n--;
        if (n) {
            BOOL path = FALSE;
            for (size_t i = 0; i < n; i++) if (p[i] == L'\\') path = TRUE;
            if (path ? plen >= n && !_wcsnicmp(exePath + plen - n, p, n) : wcslen(file) == n && !_wcsnicmp(file, p, n))
                return TRUE;
        }
        p = e;
    }
    return FALSE;
}

int trayicons_want(const wchar_t *exePath, int current, const wchar_t *hide)
{
    if (listed(exePath, hide)) return current == 0 ? -1 : 0;
    return current < 0 ? 1 : -1;                                      /* only undecided ones: Windows' choices stay */
}

int trayicons_sweep(BOOL write)
{
    if (!g_set.trayShowAll) return 0;
    HKEY root;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, ICONS_KEY, 0, KEY_READ | KEY_SET_VALUE | KEY_ENUMERATE_SUB_KEYS, &root)) return 0;
    int changed = 0;
    wchar_t name[64];
    for (DWORD i = 0;; i++) {
        DWORD cch = ARRAYSIZE(name);
        if (RegEnumKeyExW(root, i, name, &cch, NULL, NULL, NULL, NULL)) break;
        HKEY k;
        if (RegOpenKeyExW(root, name, 0, KEY_READ | KEY_SET_VALUE, &k)) continue;
        wchar_t exe[MAX_PATH * 2] = L"";
        DWORD size = sizeof exe, v = 0, vsize = sizeof v;
        RegGetValueW(k, NULL, L"ExecutablePath", RRF_RT_REG_SZ, NULL, exe, &size);
        int current = RegGetValueW(k, NULL, L"IsPromoted", RRF_RT_REG_DWORD, NULL, &v, &vsize) ? -1 : v != 0;
        int want = exe[0] ? trayicons_want(exe, current, g_set.trayHide) : -1;
        if (want >= 0) {
            DWORD nv = (DWORD)want;
            if (!write || !RegSetValueExW(k, L"IsPromoted", 0, REG_DWORD, (const BYTE *)&nv, sizeof nv)) {
                changed++;
                trace("tray icons: %s %ls (%s)", want ? "show" : "hide", PathFindFileNameW(exe), write ? "set" : "would set");
            }
        }
        RegCloseKey(k);
    }
    RegCloseKey(root);
    if (write && changed) g_pending = TRUE;
    return changed;
}

BOOL trayicons_pending(void)
{
    return g_pending;
}

void trayicons_explorer_started(void)
{
    g_pending = FALSE;
}

/* Restart Explorer so it reads the records: through Windows' Restart Manager, which closes it cleanly and starts it
   again with its folder windows. Asked first. */
void trayicons_apply(HWND owner)
{
    if (MessageBoxW(owner, L"Restart Explorer now so the tray icon changes show?\n\nThe taskbar and any Explorer "
                           L"windows close and reopen; your other apps aren't affected.",
                    L"Apply tray icon changes", MB_OKCANCEL | MB_ICONQUESTION | MB_DEFBUTTON1) != IDOK) return;
    DWORD session;
    WCHAR key[CCH_RM_SESSION_KEY + 1] = { 0 };
    wchar_t explorer[MAX_PATH];
    GetWindowsDirectoryW(explorer, MAX_PATH);
    wcscat_s(explorer, MAX_PATH, L"\\explorer.exe");
    DWORD r = RmStartSession(&session, 0, key);
    if (r == ERROR_SUCCESS) {
        LPCWSTR files[] = { explorer };
        r = RmRegisterResources(session, 1, files, 0, NULL, 0, NULL);
        if (r == ERROR_SUCCESS) r = RmShutdown(session, RmForceShutdown, NULL);
        int again = trayicons_sweep(TRUE);                            /* while it's closed: in case it wrote its own */
        DWORD rs = RmRestart(session, 0, NULL);
        trace("tray icons: restarting Explorer: shutdown %lu, %d record(s) set again, restart %lu", r, again, rs);
        RmEndSession(session);
    } else {
        trace("tray icons: restart manager: %lu", r);
    }
    Sleep(1500);
    if (!FindWindowW(L"Shell_TrayWnd", NULL)) {                       /* not back: start it */
        trace("tray icons: Explorer isn't back; starting it");
        ShellExecuteW(NULL, NULL, explorer, NULL, NULL, SW_SHOWNORMAL);
    }
}
