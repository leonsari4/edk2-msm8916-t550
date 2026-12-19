/*
 * t550info.c - status and settings for the SM-T550 Windows drivers.
 *
 * Shows the live report of every T550 driver and changes their settings
 * (IOCTL_T550_SET_VALUE; the drivers store them in their Parameters key).
 * Needs administrator rights (the driver devices are open to SYSTEM and
 * Administrators only).  Native ARM64 Win32, no runtime DLLs.
 */
#define WIN32_LEAN_AND_MEAN
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <commctrl.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <stdio.h>
#include <wchar.h>
#include "../common/t550ioctl.h"

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "cfgmgr32.lib")
#pragma comment(lib, "advapi32.lib")

#define IDC_STATUS      100
#define IDC_MODE        101
#define IDC_MAXKHZ      102
#define IDC_BRIGHT      103
#define IDC_SCREENOFF   104
#define IDC_COVER       105
#define IDC_POWERLOCK   106
#define IDC_OTG         107
#define IDC_CHARGE      108
#define IDC_MOUNT       109
#define IDC_COPY        110
#define IDC_AUTO        111
#define IDT_REFRESH     1

typedef struct {
    const GUID *Guid;
    const char *Name;
    const wchar_t *Service;
} DRV;

static const DRV g_Drv[] = {
    {&GUID_T550_PLAT,  "CPU speed and temperature (t550plat)", L"t550plat"},
    {&GUID_T550_TOUCH, "Touchscreen (t550touch)",               L"t550touch"},
    {&GUID_T550_KEYS,  "Buttons and screen (t550keys)",        L"t550keys"},
    {&GUID_T550_BATT,  "Battery, charger, USB power (t550batt)", L"t550batt"},
    {&GUID_T550_ACCEL, "Rotation sensor (t550accel)",          L"t550accel"},
};
#define NDRV (sizeof(g_Drv) / sizeof(g_Drv[0]))

static HWND  g_Wnd, g_Status, g_Mode, g_MaxKhz, g_Bright, g_Cover, g_PowerLock, g_Otg, g_Charge, g_Mount, g_Auto;
static HFONT g_Font, g_Mono;
static BOOL  g_Loading;
static char  g_Report[NDRV * T550_STATUS_MAX + 4096];

static const wchar_t *g_ModeNames[] = {
    L"Automatic (speed follows load)", L"Battery saver (max 800 MHz)", L"Always maximum speed", L"Fixed 800 MHz"};
static const LONG     g_MaxValues[] = {0, 1094400, 998400, 800000, 533333};
static const wchar_t *g_MaxNames[] = {L"No limit (1190 MHz)", L"1094 MHz", L"998 MHz", L"800 MHz", L"533 MHz"};
static const wchar_t *g_ChargeNames[] = {L"Off (slow, as the charger starts)", L"By charger type (like Android)",
                                         L"Always fast"};
static const wchar_t *g_MountNames[] = {
    L"0: normal (default)", L"1: upside down", L"2: quarter turn right", L"3: quarter turn left",
    L"4: normal, Z flipped", L"5: upside down, Z flipped", L"6: right, Z flipped", L"7: left, Z flipped"};

/* ------------------------------------------------------------------ */
static HANDLE OpenDriver(const GUID *Guid)
{
    wchar_t list[2048];
    HANDLE  h;

    list[0] = 0;
    if (CM_Get_Device_Interface_ListW((LPGUID)Guid, NULL, list, ARRAYSIZE(list),
                                      CM_GET_DEVICE_INTERFACE_LIST_PRESENT) != CR_SUCCESS || list[0] == 0) {
        return INVALID_HANDLE_VALUE;
    }
    h = CreateFileW(list, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
                    NULL);
    return h;
}

static BOOL SetValue(const GUID *Guid, ULONG Key, LONG Value)
{
    HANDLE         h = OpenDriver(Guid);
    T550_SET_VALUE v;
    DWORD          got = 0;
    BOOL           ok;

    if (h == INVALID_HANDLE_VALUE) {
        MessageBoxW(g_Wnd, L"That driver is not running.", L"T550", MB_ICONWARNING);
        return FALSE;
    }
    v.Key = Key;
    v.Value = Value;
    ok = DeviceIoControl(h, IOCTL_T550_SET_VALUE, &v, sizeof(v), NULL, 0, &got, NULL);
    CloseHandle(h);
    if (!ok) {
        wchar_t msg[128];

        swprintf(msg, ARRAYSIZE(msg), L"The driver refused the setting (error %lu).", GetLastError());
        MessageBoxW(g_Wnd, msg, L"T550", MB_ICONWARNING);
    }
    return ok;
}

static DWORD RegValue(const wchar_t *Service, const wchar_t *Name, DWORD Default)
{
    wchar_t path[160];
    DWORD   v = 0, size = sizeof(v);

    swprintf(path, ARRAYSIZE(path), L"SYSTEM\\CurrentControlSet\\Services\\%s\\Parameters", Service);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, path, Name, RRF_RT_REG_DWORD, NULL, &v, &size) == ERROR_SUCCESS) {
        return v;
    }
    return Default;
}

static void BuildReport(void)
{
    size_t used = 0;
    size_t i;
    SYSTEMTIME st;

    GetLocalTime(&st);
    used += (size_t)_snprintf_s(g_Report + used, sizeof(g_Report) - used, _TRUNCATE,
                                "SM-T550 Windows drivers - report of %04u-%02u-%02u %02u:%02u:%02u\r\n"
                                "(hold Volume Up while Windows starts to boot without these drivers)\r\n\r\n",
                                st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    for (i = 0; i < NDRV; i++) {
        HANDLE h = OpenDriver(g_Drv[i].Guid);
        char  *buf = g_Report + used + 0;
        int    n;

        n = _snprintf_s(buf, sizeof(g_Report) - used, _TRUNCATE, "===== %s =====\r\n", g_Drv[i].Name);
        if (n > 0) {
            used += (size_t)n;
        }
        if (h == INVALID_HANDLE_VALUE) {
            n = _snprintf_s(g_Report + used, sizeof(g_Report) - used, _TRUNCATE,
                            "not running (driver not installed, firmware older than v0.57, Volume Up held at boot,"
                            " or test signing not active yet)\r\n\r\n");
            if (n > 0) {
                used += (size_t)n;
            }
            continue;
        }
        {
            DWORD got = 0;
            char *out = g_Report + used;
            DWORD room = (DWORD)min(sizeof(g_Report) - used - 8, T550_STATUS_MAX);

            if (DeviceIoControl(h, IOCTL_T550_GET_STATUS, NULL, 0, out, room, &got, NULL) && got > 0) {
                out[min(got, room - 1)] = 0;
                used += strlen(out);
            } else {
                n = _snprintf_s(out, sizeof(g_Report) - used, _TRUNCATE, "status request failed (error %lu)\r\n",
                                GetLastError());
                if (n > 0) {
                    used += (size_t)n;
                }
            }
            CloseHandle(h);
        }
        if (used + 4 < sizeof(g_Report)) {
            memcpy(g_Report + used, "\r\n", 3);
            used += 2;
        }
    }
}

static void Refresh(void)
{
    int first = (int)SendMessageW(g_Status, EM_GETFIRSTVISIBLELINE, 0, 0);

    BuildReport();
    SendMessageW(g_Status, WM_SETREDRAW, FALSE, 0);
    SetWindowTextA(g_Status, g_Report);
    SendMessageW(g_Status, EM_LINESCROLL, 0, first);
    SendMessageW(g_Status, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(g_Status, NULL, TRUE);
}

static void LoadSettings(void)
{
    DWORD v;
    int   i, sel = 0;

    g_Loading = TRUE;
    v = RegValue(L"t550plat", L"Mode", 0);
    SendMessageW(g_Mode, CB_SETCURSEL, (v <= 3) ? v : 0, 0);
    v = RegValue(L"t550plat", L"UserMaxKhz", 0);
    for (i = 0; i < (int)ARRAYSIZE(g_MaxValues); i++) {
        if ((DWORD)g_MaxValues[i] == v) {
            sel = i;
        }
    }
    SendMessageW(g_MaxKhz, CB_SETCURSEL, sel, 0);
    v = RegValue(L"t550keys", L"Brightness", 205);
    SendMessageW(g_Bright, TBM_SETPOS, TRUE, (v >= 8 && v <= 255) ? v : 205);
    SendMessageW(g_Cover, BM_SETCHECK, RegValue(L"t550keys", L"CoverControl", 1) ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_PowerLock, BM_SETCHECK, RegValue(L"t550keys", L"PowerLock", 0) ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_Otg, BM_SETCHECK, RegValue(L"t550batt", L"OtgPower", 1) ? BST_CHECKED : BST_UNCHECKED, 0);
    v = RegValue(L"t550batt", L"FastCharge", 1);
    SendMessageW(g_Charge, CB_SETCURSEL, (v <= 2) ? v : 1, 0);
    v = RegValue(L"t550accel", L"Mount", 0);
    SendMessageW(g_Mount, CB_SETCURSEL, (v <= 7) ? v : 0, 0);
    g_Loading = FALSE;
}

/* ------------------------------------------------------------------ */
static HWND Add(const wchar_t *Cls, const wchar_t *Text, DWORD Style, int Id)
{
    HWND h = CreateWindowExW(0, Cls, Text, WS_CHILD | WS_VISIBLE | Style, 0, 0, 10, 10, g_Wnd,
                             (HMENU)(INT_PTR)Id, GetModuleHandleW(NULL), NULL);

    SendMessageW(h, WM_SETFONT, (WPARAM)g_Font, TRUE);
    return h;
}

static HWND AddCombo(int Id, const wchar_t *const *Items, int Count)
{
    HWND h = Add(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, Id);
    int  i;

    for (i = 0; i < Count; i++) {
        SendMessageW(h, CB_ADDSTRING, 0, (LPARAM)Items[i]);
    }
    return h;
}

static HWND g_Labels[6];

static void Layout(int W, int H)
{
    int pad = 8, row = 34, x2 = 150, y = pad, cw = W - x2 - pad;
    int half = (W - 2 * pad) / 2;

    MoveWindow(g_Labels[0], pad, y + 6, x2 - pad, 24, TRUE);
    MoveWindow(g_Mode, x2, y, cw, 300, TRUE);
    y += row;
    MoveWindow(g_Labels[1], pad, y + 6, x2 - pad, 24, TRUE);
    MoveWindow(g_MaxKhz, x2, y, cw, 300, TRUE);
    y += row;
    MoveWindow(g_Labels[2], pad, y + 6, x2 - pad, 24, TRUE);
    MoveWindow(g_Bright, x2, y, cw - 130, 30, TRUE);
    MoveWindow(GetDlgItem(g_Wnd, IDC_SCREENOFF), W - pad - 120, y, 120, 28, TRUE);
    y += row;
    MoveWindow(g_Cover, pad, y, W - 2 * pad, 26, TRUE);
    y += 28;
    MoveWindow(g_PowerLock, pad, y, W - 2 * pad, 26, TRUE);
    y += 28;
    MoveWindow(g_Otg, pad, y, W - 2 * pad, 26, TRUE);
    y += row;
    MoveWindow(g_Labels[3], pad, y + 6, x2 - pad, 24, TRUE);
    MoveWindow(g_Charge, x2, y, cw, 300, TRUE);
    y += row;
    MoveWindow(g_Labels[4], pad, y + 6, x2 - pad, 24, TRUE);
    MoveWindow(g_Mount, x2, y, cw, 300, TRUE);
    y += row;
    MoveWindow(g_Auto, pad, y, half, 28, TRUE);
    MoveWindow(GetDlgItem(g_Wnd, IDC_COPY), pad + half, y, half, 28, TRUE);
    y += row;
    MoveWindow(g_Status, pad, y, W - 2 * pad, H - y - pad, TRUE);
}

static void CopyReport(void)
{
    size_t  len = strlen(g_Report) + 1;
    HGLOBAL mem;

    if (!OpenClipboard(g_Wnd)) {
        return;
    }
    EmptyClipboard();
    mem = GlobalAlloc(GMEM_MOVEABLE, len);
    if (mem != NULL) {
        memcpy(GlobalLock(mem), g_Report, len);
        GlobalUnlock(mem);
        SetClipboardData(CF_TEXT, mem);
    }
    CloseClipboard();
    MessageBoxW(g_Wnd, L"The report is in the clipboard.", L"T550", MB_ICONINFORMATION);
}

static LRESULT CALLBACK WndProc(HWND W, UINT Msg, WPARAM Wp, LPARAM Lp)
{
    switch (Msg) {
    case WM_CREATE:
        g_Wnd = W;
        g_Labels[0] = Add(L"STATIC", L"CPU speed:", 0, -1);
        g_Mode = AddCombo(IDC_MODE, g_ModeNames, ARRAYSIZE(g_ModeNames));
        g_Labels[1] = Add(L"STATIC", L"Speed limit:", 0, -1);
        g_MaxKhz = AddCombo(IDC_MAXKHZ, g_MaxNames, ARRAYSIZE(g_MaxNames));
        g_Labels[2] = Add(L"STATIC", L"Brightness:", 0, -1);
        g_Bright = Add(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP, IDC_BRIGHT);
        SendMessageW(g_Bright, TBM_SETRANGE, TRUE, MAKELPARAM(8, 255));
        SendMessageW(g_Bright, TBM_SETPAGESIZE, 0, 16);
        Add(L"BUTTON", L"Screen off", BS_PUSHBUTTON | WS_TABSTOP, IDC_SCREENOFF);
        g_Cover = Add(L"BUTTON", L"Closing the cover turns the screen off", BS_AUTOCHECKBOX | WS_TABSTOP, IDC_COVER);
        g_PowerLock = Add(L"BUTTON", L"Lock Windows when the power key turns the screen off",
                          BS_AUTOCHECKBOX | WS_TABSTOP, IDC_POWERLOCK);
        g_Otg = Add(L"BUTTON", L"Power USB devices automatically (OTG adapter)", BS_AUTOCHECKBOX | WS_TABSTOP,
                    IDC_OTG);
        g_Labels[3] = Add(L"STATIC", L"Fast charging:", 0, -1);
        g_Charge = AddCombo(IDC_CHARGE, g_ChargeNames, ARRAYSIZE(g_ChargeNames));
        g_Labels[4] = Add(L"STATIC", L"Rotation fix:", 0, -1);
        g_Mount = AddCombo(IDC_MOUNT, g_MountNames, ARRAYSIZE(g_MountNames));
        g_Auto = Add(L"BUTTON", L"Refresh every 2 seconds", BS_AUTOCHECKBOX | WS_TABSTOP, IDC_AUTO);
        SendMessageW(g_Auto, BM_SETCHECK, BST_CHECKED, 0);
        Add(L"BUTTON", L"Copy report", BS_PUSHBUTTON | WS_TABSTOP, IDC_COPY);
        g_Status = Add(L"EDIT", L"", ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_HSCROLL |
                       ES_AUTOHSCROLL | WS_BORDER, IDC_STATUS);
        SendMessageW(g_Status, WM_SETFONT, (WPARAM)g_Mono, TRUE);
        SendMessageW(g_Status, EM_SETLIMITTEXT, sizeof(g_Report), 0);
        LoadSettings();
        Refresh();
        SetTimer(W, IDT_REFRESH, 2000, NULL);
        return 0;

    case WM_SIZE:
        Layout(LOWORD(Lp), HIWORD(Lp));
        return 0;

    case WM_TIMER:
        if (SendMessageW(g_Auto, BM_GETCHECK, 0, 0) == BST_CHECKED) {
            Refresh();
        }
        return 0;

    case WM_HSCROLL:
        if ((HWND)Lp == g_Bright && !g_Loading) {
            WORD code = LOWORD(Wp);

            if (code == TB_ENDTRACK || code == TB_THUMBPOSITION) {
                (void)SetValue(&GUID_T550_KEYS, T550_KEY_KEYS_BRIGHTNESS,
                               (LONG)SendMessageW(g_Bright, TBM_GETPOS, 0, 0));
            }
        }
        return 0;

    case WM_COMMAND:
        if (g_Loading) {
            return 0;
        }
        switch (LOWORD(Wp)) {
        case IDC_MODE:
            if (HIWORD(Wp) == CBN_SELCHANGE) {
                (void)SetValue(&GUID_T550_PLAT, T550_KEY_PLAT_MODE, (LONG)SendMessageW(g_Mode, CB_GETCURSEL, 0, 0));
            }
            break;
        case IDC_MAXKHZ:
            if (HIWORD(Wp) == CBN_SELCHANGE) {
                LRESULT i = SendMessageW(g_MaxKhz, CB_GETCURSEL, 0, 0);

                if (i >= 0 && i < (LRESULT)ARRAYSIZE(g_MaxValues)) {
                    (void)SetValue(&GUID_T550_PLAT, T550_KEY_PLAT_MAXKHZ, g_MaxValues[i]);
                }
            }
            break;
        case IDC_SCREENOFF:
            (void)SetValue(&GUID_T550_KEYS, T550_KEY_KEYS_SCREEN, 0);
            break;
        case IDC_COVER:
            (void)SetValue(&GUID_T550_KEYS, T550_KEY_KEYS_COVER,
                           SendMessageW(g_Cover, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case IDC_POWERLOCK:
            (void)SetValue(&GUID_T550_KEYS, T550_KEY_KEYS_POWERLOCK,
                           SendMessageW(g_PowerLock, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case IDC_OTG:
            (void)SetValue(&GUID_T550_BATT, T550_KEY_BATT_OTG, SendMessageW(g_Otg, BM_GETCHECK, 0, 0) == BST_CHECKED);
            break;
        case IDC_CHARGE:
            if (HIWORD(Wp) == CBN_SELCHANGE) {
                (void)SetValue(&GUID_T550_BATT, T550_KEY_BATT_CHARGE,
                               (LONG)SendMessageW(g_Charge, CB_GETCURSEL, 0, 0));
            }
            break;
        case IDC_MOUNT:
            if (HIWORD(Wp) == CBN_SELCHANGE) {
                (void)SetValue(&GUID_T550_ACCEL, T550_KEY_ACCEL_MOUNT,
                               (LONG)SendMessageW(g_Mount, CB_GETCURSEL, 0, 0));
            }
            break;
        case IDC_COPY:
            BuildReport();
            CopyReport();
            break;
        }
        return 0;

    case WM_GETMINMAXINFO:
        ((MINMAXINFO *)Lp)->ptMinTrackSize.x = 480;
        ((MINMAXINFO *)Lp)->ptMinTrackSize.y = 520;
        return 0;

    case WM_DESTROY:
        KillTimer(W, IDT_REFRESH);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(W, Msg, Wp, Lp);
}

int WINAPI wWinMain(HINSTANCE Inst, HINSTANCE Prev, PWSTR Cmd, int Show)
{
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
    WNDCLASSW            wc = {0};
    NONCLIENTMETRICSW    ncm = {sizeof(ncm)};
    MSG                  msg;
    HWND                 w;

    (void)Prev;
    (void)Cmd;
    InitCommonControlsEx(&icc);
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    g_Font = CreateFontIndirectW(&ncm.lfMessageFont);
    g_Mono = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                         CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");

    wc.lpfnWndProc = WndProc;
    wc.hInstance = Inst;
    wc.hCursor = LoadCursorW(NULL, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(Inst, MAKEINTRESOURCEW(1));
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"T550Info";
    RegisterClassW(&wc);

    w = CreateWindowW(L"T550Info", L"SM-T550 drivers", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 720, 900,
                      NULL, NULL, Inst, NULL);
    if (w == NULL) {
        return 1;
    }
    ShowWindow(w, Show);
    UpdateWindow(w);
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (!IsDialogMessageW(w, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return 0;
}
