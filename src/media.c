/* Jig Rack -- the eject media jig.
 * Copyright (C) 2026 Jon Raiford. GPL-3.0-or-later; see LICENSE.
 *
 * The tray menu lists the disks that can be safely removed, each as its own "Eject" item: what Windows' "Safely
 * Remove Hardware" offers (USB sticks and disks, card readers and floppy drives that can be unplugged), and a card
 * in a built-in reader. They come from Windows' device list, not the drive letters, so a disk with no letter (one
 * formatted for a Mac, or not at all) and an empty drive are listed too. Each disk is one entry, with all of its
 * drive letters, since removing it removes them all. Ejecting is what "Safely Remove Hardware" does: ask Windows (Plug and Play) to
 * eject the disk's removable device, which first makes sure nothing has a file open on it and flushes it. A card in
 * a built-in reader, where the reader itself stays, is dismounted and its media ejected instead.
 * Ejecting runs on a worker thread (it can take a few seconds) and reports back with a notification: which disks
 * can be removed, and for each one that can't, why. When a program has a file open on it, Windows logs which one
 * (System log, Kernel-PnP event 225), and the notification names it. */
#include "jigrack.h"
#include <initguid.h>
#include <winioctl.h>
#include <setupapi.h>
#include <cfgmgr32.h>
#include <winevt.h>
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "wevtapi.lib")

/* ---------------------------------------------------------------- finding the drives -------------------------- */

static HANDLE open_volume(wchar_t letter, DWORD access)
{
    wchar_t path[8];
    swprintf_s(path, 8, L"\\\\.\\%c:", letter);
    return CreateFileW(path, access, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
}

static BOOL device_number(HANDLE h, STORAGE_DEVICE_NUMBER *n)
{
    DWORD got;
    return DeviceIoControl(h, IOCTL_STORAGE_GET_DEVICE_NUMBER, NULL, 0, n, sizeof *n, &got, NULL);
}

/* The disk's bus type, "vendor product" name and whether its media is removable, from the storage device
   descriptor. */
static int disk_describe(HANDLE h, wchar_t *name, int cch, BOOL *removableMedia)
{
    STORAGE_PROPERTY_QUERY q = { StorageDeviceProperty, PropertyStandardQuery };
    BYTE buf[1024];
    DWORD got;
    name[0] = 0;
    *removableMedia = FALSE;
    if (!DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, buf, sizeof buf, &got, NULL) ||
        got < sizeof(STORAGE_DEVICE_DESCRIPTOR)) return BusTypeUnknown;
    const STORAGE_DEVICE_DESCRIPTOR *d = (const STORAGE_DEVICE_DESCRIPTOR *)buf;
    *removableMedia = d->RemovableMedia;
    char text[200] = "";
    DWORD offs[2] = { d->VendorIdOffset, d->ProductIdOffset };
    for (int k = 0; k < 2; k++) {
        if (!offs[k] || offs[k] >= got) continue;
        char part[100];
        strncpy_s(part, sizeof part, (const char *)buf + offs[k], _TRUNCATE);
        char *s = part, *e;
        while (*s == ' ') s++;
        for (e = s + strlen(s); e > s && e[-1] == ' '; ) *--e = 0;
        if (!*s) continue;
        if (text[0]) strcat_s(text, sizeof text, " ");
        strcat_s(text, sizeof text, s);
    }
    MultiByteToWideChar(CP_ACP, 0, text, -1, name, cch);
    return d->BusType;
}

static void format_size(ULONGLONG bytes, wchar_t *out, int cch)
{
    double gb = bytes / 1e9;
    if (gb >= 1000) swprintf_s(out, cch, L"%.1f TB", gb / 1000);
    else if (gb >= 10) swprintf_s(out, cch, L"%.0f GB", gb);
    else if (gb >= 1) swprintf_s(out, cch, L"%.1f GB", gb);
    else swprintf_s(out, cch, L"%.0f MB", bytes / 1e6);
}

/* Menu text: "Eject &E: BACKUP - Samsung PSSD T7 (1.0 TB)", or with no drive letter "Eject &Samsung PSSD T7 (2.0 TB)";
   no size when there's no media in it. '&' in a label is doubled so it isn't an accelerator. */
void media_label(Drive *d)
{
    wchar_t t[200] = L"Eject &";
    if (d->letters[0]) {
        wcscat_s(t, 200, d->letters);
        if (d->volume[0]) { wcscat_s(t, 200, L" "); wcscat_s(t, 200, d->volume); }
        if (d->product[0]) { wcscat_s(t, 200, L" \x2014 "); wcscat_s(t, 200, d->product); }
    } else {
        wcscat_s(t, 200, d->product[0] ? d->product : L"disk");
    }
    if (d->bytes) {
        wchar_t size[32];
        format_size(d->bytes, size, 32);
        wcscat_s(t, 200, L" (");
        wcscat_s(t, 200, size);
        wcscat_s(t, 200, L")");
    }
    int o = 0;                                         /* double every '&' but the accelerator, at index 6 */
    for (int i = 0; t[i] && o < (int)ARRAYSIZE(d->label) - 2; i++) {
        d->label[o++] = t[i];
        if (t[i] == L'&' && i != 6) d->label[o++] = L'&';
    }
    d->label[o] = 0;
}

/* How a notification names a disk: "E: Samsung PSSD T7", or just one of the two. */
static void disk_name(const Drive *d, wchar_t *out, int cch)
{
    swprintf_s(out, cch, L"%s%s%s", d->letters, d->letters[0] && d->product[0] ? L" " : L"", d->product);
    if (!out[0]) wcscpy_s(out, cch, L"The disk");
}

/* The nearest device from the disk up (at most 4 levels) that Windows can remove, the one "Safely Remove Hardware"
   ejects: usually the USB mass storage device. 0 for an internal disk or a built-in card reader. */
static DEVINST removable_node(DEVINST node)
{
    for (int depth = 0; depth < 4 && node; depth++) {
        ULONG caps = 0, len = sizeof caps;
        if (CM_Get_DevNode_Registry_PropertyW(node, CM_DRP_CAPABILITIES, NULL, &caps, &len, 0) == CR_SUCCESS &&
            (caps & CM_DEVCAP_REMOVABLE)) return node;
        DEVINST parent;
        if (CM_Get_Parent(&parent, node, 0) != CR_SUCCESS) break;
        node = parent;
    }
    return 0;
}

/* "NEC USB UF000x USB Device" -> "NEC USB UF000x": a name when the disk doesn't give one. */
static void friendly_name(HDEVINFO set, SP_DEVINFO_DATA *dev, wchar_t *out, int cch)
{
    out[0] = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(set, dev, SPDRP_FRIENDLYNAME, NULL, (BYTE *)out, cch * sizeof(wchar_t), NULL)) return;
    static const wchar_t *tails[] = { L" USB Device", L" SCSI Disk Device" };
    for (int i = 0; i < 2; i++) {
        size_t n = wcslen(out), t = wcslen(tails[i]);
        if (n > t && !_wcsicmp(out + n - t, tails[i])) out[n - t] = 0;
    }
}

/* The disks Windows' device list has (disks and floppy drives), kept when Windows can remove them, or when there's
   media in one on USB, FireWire or SD or with removable media (a card in a built-in reader); never the Windows disk.
   Then the drive letters, matched to their disks, with the volume label when a disk has one volume. */
int media_list(Drive *out, int max)
{
    int n = 0;
    STORAGE_DEVICE_NUMBER sys = { 0, (DWORD)-1, 0 };
    wchar_t windir[MAX_PATH] = L"C";
    GetWindowsDirectoryW(windir, MAX_PATH);
    HANDLE h = open_volume(windir[0], 0);
    if (h != INVALID_HANDLE_VALUE) { device_number(h, &sys); CloseHandle(h); }
    static const GUID *kinds[2] = { &GUID_DEVINTERFACE_DISK, &GUID_DEVINTERFACE_FLOPPY };
    for (int g = 0; g < 2; g++) {
        HDEVINFO set = SetupDiGetClassDevsW(kinds[g], NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
        if (set == INVALID_HANDLE_VALUE) continue;
        SP_DEVICE_INTERFACE_DATA ifd = { sizeof ifd };
        for (DWORD i = 0; n < max && SetupDiEnumDeviceInterfaces(set, NULL, kinds[g], i, &ifd); i++) {
            BYTE buf[1024];
            SP_DEVICE_INTERFACE_DETAIL_DATA_W *det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)buf;
            det->cbSize = sizeof *det;
            SP_DEVINFO_DATA dev = { sizeof dev };
            if (!SetupDiGetDeviceInterfaceDetailW(set, &ifd, det, sizeof buf, NULL, &dev)) continue;
            h = CreateFileW(det->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
            if (h == INVALID_HANDLE_VALUE) { trace("media: can't open %ls (error %lu)", det->DevicePath, GetLastError()); continue; }
            STORAGE_DEVICE_NUMBER num = { 0 };
            wchar_t product[100];
            BOOL removableMedia, ok = device_number(h, &num);
            int bus = disk_describe(h, product, 100, &removableMedia);
            DWORD got;
            BOOL media = DeviceIoControl(h, IOCTL_STORAGE_CHECK_VERIFY2, NULL, 0, NULL, 0, &got, NULL);
            DISK_GEOMETRY_EX geo;
            ULONGLONG bytes = media && DeviceIoControl(h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &geo, sizeof geo, &got, NULL)
                              ? (ULONGLONG)geo.DiskSize.QuadPart : 0;
            CloseHandle(h);
            trace("media: %ls: number %s %lu/%lu, bus %d, media %d, removable media %d, removable device %d", det->DevicePath,
                  ok ? "ok" : "none", num.DeviceType, num.DeviceNumber, bus, media, removableMedia, removable_node(dev.DevInst) != 0);
            if (!ok || (g == 0 && num.DeviceType == sys.DeviceType && num.DeviceNumber == sys.DeviceNumber)) continue;
            BOOL external = bus == BusTypeUsb || bus == BusType1394 || bus == BusTypeSd || bus == BusTypeMmc;
            if (!removable_node(dev.DevInst) && !(media && (external || removableMedia))) continue;
            Drive *d = &out[n++];
            ZeroMemory(d, sizeof *d);
            d->devType = num.DeviceType;
            d->devNum = num.DeviceNumber;
            d->removable = removableMedia;
            d->floppy = g == 1;
            d->bytes = bytes;
            if (product[0]) wcscpy_s(d->product, ARRAYSIZE(d->product), product);
            else friendly_name(set, &dev, d->product, ARRAYSIZE(d->product));
            CM_Get_Device_IDW(dev.DevInst, d->instance, ARRAYSIZE(d->instance), 0);
        }
        SetupDiDestroyDeviceInfoList(set);
    }
    DWORD mask = GetLogicalDrives();                   /* the letters: each volume on one of those disks */
    for (int i = 0; i < 26; i++) {
        if (!(mask & (1u << i))) continue;
        wchar_t letter = (wchar_t)(L'A' + i), root[4] = { letter, L':', L'\\', 0 };
        UINT type = GetDriveTypeW(root);
        if (type != DRIVE_REMOVABLE && type != DRIVE_FIXED) continue;
        h = open_volume(letter, 0);
        if (h == INVALID_HANDLE_VALUE) continue;
        STORAGE_DEVICE_NUMBER num;
        BOOL ok = device_number(h, &num);
        CloseHandle(h);
        wchar_t dos[3] = { letter, L':', 0 }, target[MAX_PATH] = L"";
        QueryDosDeviceW(dos, target, MAX_PATH);
        BOOL floppy = !_wcsnicmp(target, L"\\Device\\Floppy", 14);   /* a floppy's numbers are its own */
        for (int k = 0; ok && k < n; k++) {
            Drive *d = &out[k];
            if (d->floppy != floppy || d->devType != num.DeviceType || d->devNum != num.DeviceNumber) continue;
            wchar_t volume[MAX_PATH + 1] = L"";
            GetVolumeInformationW(root, volume, MAX_PATH + 1, NULL, NULL, NULL, NULL, 0);
            if (d->letters[0]) {
                wcscat_s(d->letters, ARRAYSIZE(d->letters), L", ");
                d->volume[0] = 0;                      /* several volumes: no one label fits */
            } else {
                wcsncpy_s(d->volume, ARRAYSIZE(d->volume), volume, _TRUNCATE);
            }
            wchar_t l[3] = { letter, L':', 0 };
            wcscat_s(d->letters, ARRAYSIZE(d->letters), l);
            d->letterMask |= 1u << i;
            break;
        }
    }
    for (int k = 0; k < n; k++) media_label(&out[k]);
    return n;
}

/* ---------------------------------------------------------------- ejecting ------------------------------------ */

/* "\Device\HarddiskVolume3\Windows\System32\notepad.exe" (or a plain path) -> "notepad.exe" */
void media_program_name(const wchar_t *path, wchar_t *out, int cch)
{
    const wchar_t *s = wcsrchr(path, L'\\');
    wcscpy_s(out, cch, s ? s + 1 : path);
}

/* The programs Windows logged as stopping an eject since `since` (Kernel-PnP event 225), as "a.exe, b.exe".
   Ejects run one at a time, so the events in that window are this disk's. */
static BOOL eject_blockers(const FILETIME *since, wchar_t *who, int cch)
{
    who[0] = 0;
    SYSTEMTIME st;
    FileTimeToSystemTime(since, &st);
    wchar_t q[400];
    swprintf_s(q, 400, L"*[System[Provider[@Name='Microsoft-Windows-Kernel-PnP'] and EventID=225 and "
                       L"TimeCreated[@SystemTime>='%04u-%02u-%02uT%02u:%02u:%02u.000Z']]]",
               st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    EVT_HANDLE res = EvtQuery(NULL, L"System", q, EvtQueryChannelPath | EvtQueryForwardDirection);
    if (!res) { trace("eject: can't read the System log (error %lu)", GetLastError()); return FALSE; }
    LPCWSTR paths[2] = { L"Event/EventData/Data[@Name='ProcessName']", L"Event/EventData/Data[@Name='ProcessId']" };
    EVT_HANDLE ctx = EvtCreateRenderContext(2, paths, EvtRenderContextValues);
    EVT_HANDLE ev[8];
    DWORD got = 0;
    while (ctx && EvtNext(res, 8, ev, 0, 0, &got)) {
        for (DWORD i = 0; i < got; i++) {
            BYTE buf[2048];
            DWORD used = 0, count = 0;
            if (EvtRender(ctx, ev[i], EvtRenderEventValues, sizeof buf, buf, &used, &count) && count == 2) {
                const EVT_VARIANT *v = (const EVT_VARIANT *)buf;
                if (v[0].Type == EvtVarTypeString && v[0].StringVal) {
                    wchar_t name[MAX_PATH];
                    media_program_name(v[0].StringVal, name, MAX_PATH);
                    trace("eject: held open by %ls (process %lu)", v[0].StringVal, v[1].Type == EvtVarTypeUInt32 ? v[1].UInt32Val : 0);
                    if (!wcsstr(who, name) && (int)(wcslen(who) + wcslen(name) + 3) < cch) {
                        if (who[0]) wcscat_s(who, cch, L", ");
                        wcscat_s(who, cch, name);
                    }
                }
            }
            EvtClose(ev[i]);
        }
    }
    if (ctx) EvtClose(ctx);
    EvtClose(res);
    return who[0] != 0;
}

static void veto_text(PNP_VETO_TYPE veto, const wchar_t *name, const wchar_t *who, wchar_t *why, int cch)
{
    if ((veto == PNP_VetoOutstandingOpen || veto == PNP_VetoDevice) && who[0])
        swprintf_s(why, cch, L"in use by %s. Close it and try again.", who);
    else if (veto == PNP_VetoOutstandingOpen || veto == PNP_VetoDevice)
        wcscpy_s(why, cch, L"a program still has a file open on it. Close it and try again.");
    else if (veto == PNP_VetoNonDisableable || veto == PNP_VetoIllegalDeviceRequest)
        wcscpy_s(why, cch, L"Windows won't let this drive be removed.");
    else
        swprintf_s(why, cch, L"Windows refused (veto %d%s%s).", (int)veto, name[0] ? L": " : L"", name);
}

/* A card in a built-in reader: lock and dismount each volume, then eject the media. */
static BOOL eject_media_only(const Drive *d, wchar_t *why, int cch)
{
    for (int i = 0; i < 26; i++) {
        if (!(d->letterMask & (1u << i))) continue;
        HANDLE h = open_volume((wchar_t)(L'A' + i), GENERIC_READ | GENERIC_WRITE);
        if (h == INVALID_HANDLE_VALUE) { swprintf_s(why, cch, L"couldn't open %c: (error %lu).", L'A' + i, GetLastError()); return FALSE; }
        DWORD got;
        BOOL locked = FALSE;
        for (int t = 0; t < 5 && !locked; t++) {
            locked = DeviceIoControl(h, FSCTL_LOCK_VOLUME, NULL, 0, NULL, 0, &got, NULL);
            if (!locked) Sleep(300);
        }
        if (!locked) {
            CloseHandle(h);
            wcscpy_s(why, cch, L"a program still has a file open on it. Close it and try again.");
            return FALSE;
        }
        PREVENT_MEDIA_REMOVAL pmr = { FALSE };
        DeviceIoControl(h, FSCTL_DISMOUNT_VOLUME, NULL, 0, NULL, 0, &got, NULL);
        DeviceIoControl(h, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof pmr, NULL, 0, &got, NULL);
        BOOL ok = DeviceIoControl(h, IOCTL_STORAGE_EJECT_MEDIA, NULL, 0, NULL, 0, &got, NULL);
        DWORD err = GetLastError();
        CloseHandle(h);
        if (!ok) { swprintf_s(why, cch, L"the media couldn't be ejected (error %lu).", err); return FALSE; }
    }
    return TRUE;
}

BOOL media_eject(const Drive *d, wchar_t *why, int cch)
{
    why[0] = 0;
    DEVINST disk = 0;
    if (CM_Locate_DevNodeW(&disk, (DEVINSTID_W)d->instance, CM_LOCATE_DEVNODE_NORMAL) != CR_SUCCESS || !disk) {
        wcscpy_s(why, cch, L"it's no longer connected.");
        return FALSE;
    }
    DEVINST target = removable_node(disk);
    if (!target) {
        trace("eject %ls: no removable device above the disk; ejecting the media", d->instance);
        if (!d->letterMask) { wcscpy_s(why, cch, L"it has no drive letter, so its card can't be ejected from here."); return FALSE; }
        return eject_media_only(d, why, cch);
    }
    PNP_VETO_TYPE veto = PNP_VetoTypeUnknown;
    wchar_t name[MAX_PATH];
    FILETIME start;
    GetSystemTimeAsFileTime(&start);
    for (int t = 0; t < 3; t++) {                      /* a just-closed file can take a moment to let go */
        veto = PNP_VetoTypeUnknown;
        name[0] = 0;
        CONFIGRET cr = CM_Request_Device_EjectW(target, &veto, name, MAX_PATH, 0);
        trace("eject %ls: CM_Request_Device_Eject -> cr %lu, veto %d %ls", d->instance, cr, (int)veto, name);
        if (cr == CR_SUCCESS && veto == PNP_VetoTypeUnknown) return TRUE;
        Sleep(500);
    }
    wchar_t who[120] = L"";
    if (veto == PNP_VetoOutstandingOpen || veto == PNP_VetoDevice) {
        for (int t = 0; t < 3 && !eject_blockers(&start, who, ARRAYSIZE(who)); t++) Sleep(400);   /* logged a moment later */
    }
    veto_text(veto, name, who, why, cch);
    return FALSE;
}

/* ---------------------------------------------------------------- the worker ---------------------------------- */

typedef struct { HWND notify; int n; Drive d[MAX_DRIVES]; } EjectJob;
static volatile LONG g_ejecting;

/* The notification for an eject of n disks, ok[i] and why[i] being how each went. Every disk that wasn't ejected
   is named, with why; the ones that were are listed first. */
void media_report(const Drive *d, const BOOL *ok, wchar_t (*why)[200], int n, EjectResult *r)
{
    int good = 0;
    for (int i = 0; i < n; i++) good += ok[i] ? 1 : 0;
    r->ok = good == n;
    r->text[0] = 0;
    wchar_t name[200];
    if (r->ok) {
        wcscpy_s(r->title, ARRAYSIZE(r->title), L"Safe to remove");
        disk_name(&d[0], name, 200);
        if (n == 1) swprintf_s(r->text, ARRAYSIZE(r->text), L"%s can be removed now.", name);
        else swprintf_s(r->text, ARRAYSIZE(r->text), L"All %d disks can be removed now.", n);
        return;
    }
    wcscpy_s(r->title, ARRAYSIZE(r->title), good ? L"Some disks weren't ejected" : L"Not ejected");
    wchar_t t[1024] = L"";
    if (n == 1) {                                                      /* one disk: a sentence */
        disk_name(&d[0], name, 200);
        swprintf_s(t, 1024, L"%s couldn't be ejected: %s", name, why[0]);
    } else {                                                           /* "Ejected E:, G:." then a line per failure */
        if (good) {
            wcscat_s(t, 1024, L"Ejected ");
            for (int i = 0, k = 0; i < n; i++) {
                if (!ok[i]) continue;
                if (k++) wcscat_s(t, 1024, L", ");
                wcscat_s(t, 1024, d[i].letters[0] ? d[i].letters : d[i].product);
            }
            wcscat_s(t, 1024, L".");
        }
        for (int i = 0; i < n; i++) {
            if (ok[i]) continue;
            wchar_t line[400];
            disk_name(&d[i], name, 200);
            swprintf_s(line, 400, L"%s%s: %s", t[0] ? L"\n" : L"", name, why[i]);
            wcscat_s(t, 1024, line);
        }
    }
    wcsncpy_s(r->text, ARRAYSIZE(r->text), t, _TRUNCATE);              /* a notification holds 255 characters */
}

static DWORD WINAPI eject_thread(LPVOID p)
{
    EjectJob *job = (EjectJob *)p;
    EjectResult *r = (EjectResult *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *r);
    BOOL ok[MAX_DRIVES];
    static wchar_t why[MAX_DRIVES][200];
    for (int i = 0; i < job->n; i++) {
        why[i][0] = 0;
        ok[i] = media_eject(&job->d[i], why[i], 200);
        if (!ok[i]) trace("eject %ls: not ejected: %ls", job->d[i].letters, why[i]);
    }
    if (r) {
        media_report(job->d, ok, why, job->n, r);
        if (!PostMessageW(job->notify, WM_EJECTED, 0, (LPARAM)r)) HeapFree(GetProcessHeap(), 0, r);
    }
    HeapFree(GetProcessHeap(), 0, job);
    InterlockedExchange(&g_ejecting, 0);
    return 0;
}

BOOL media_eject_async(HWND notify, const Drive *list, int n)
{
    if (n <= 0 || InterlockedCompareExchange(&g_ejecting, 1, 0)) return FALSE;
    EjectJob *job = (EjectJob *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *job);
    if (!job) { g_ejecting = 0; return FALSE; }
    job->notify = notify;
    job->n = n > MAX_DRIVES ? MAX_DRIVES : n;
    CopyMemory(job->d, list, job->n * sizeof *list);
    HANDLE t = CreateThread(NULL, 0, eject_thread, job, 0, NULL);
    if (!t) { HeapFree(GetProcessHeap(), 0, job); g_ejecting = 0; return FALSE; }
    CloseHandle(t);
    return TRUE;
}
