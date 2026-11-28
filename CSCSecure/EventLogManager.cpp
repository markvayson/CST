#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <winevt.h>
#include <shlwapi.h>
#include <shellapi.h>
#include <uxtheme.h>

#include <string>
#include <vector>
#include <sstream>
#include <iomanip>
#include <algorithm>

#include "EventLogManager.h"
#include "Theme.h"
#include "ConfirmDialog.h"

#pragma comment(lib, "wevtapi.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "uxtheme.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

namespace {

struct LogInfo {
    std::wstring name;
    std::wstring filePath;
    ULONGLONG fileSize = 0;
    ULONGLONG maxSize = 0;
    bool overwriteAsNeeded = false; // retention=false, autoBackup=false
    bool retention = false;
    bool autoBackup = false;
    bool loaded = false;
    std::string error;
};

constexpr ULONGLONG kTargetMaxBytes = 1ULL * 1024ULL * 1024ULL * 1024ULL; // 1 GB

const wchar_t* kLogs[] = { L"Application", L"System", L"Security", L"Setup" };

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), len, NULL, NULL);
    return s;
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), len);
    return w;
}

std::string FormatBytes(ULONGLONG bytes) {
    const char* units[] = { "B", "KB", "MB", "GB", "TB" };
    double v = (double)bytes;
    int u = 0;
    while (v >= 1024.0 && u < 4) { v /= 1024.0; ++u; }
    char buf[64];
    if (u == 0) snprintf(buf, sizeof(buf), "%llu %s", (unsigned long long)bytes, units[u]);
    else snprintf(buf, sizeof(buf), "%.2f %s", v, units[u]);
    return buf;
}

ULONGLONG FileSizeOnDisk(const std::wstring& path) {
    // Expand environment variables in path
    wchar_t expanded[MAX_PATH * 2] = {};
    DWORD n = ExpandEnvironmentStringsW(path.c_str(), expanded, (DWORD)(MAX_PATH * 2));
    std::wstring p = (n > 0 && n < (DWORD)(MAX_PATH * 2)) ? std::wstring(expanded) : path;
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fad)) {
        ULARGE_INTEGER sz;
        sz.HighPart = fad.nFileSizeHigh;
        sz.LowPart = fad.nFileSizeLow;
        return sz.QuadPart;
    }
    return 0;
}

std::wstring GetChannelStringProperty(EVT_HANDLE hConfig, EVT_CHANNEL_CONFIG_PROPERTY_ID id) {
    DWORD bufferSize = 0;
    DWORD bufferUsed = 0;
    EvtGetChannelConfigProperty(hConfig, id, 0, 0, NULL, &bufferUsed);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bufferUsed == 0) return L"";
    std::vector<BYTE> buf(bufferUsed);
    EVT_VARIANT* v = (EVT_VARIANT*)buf.data();
    if (!EvtGetChannelConfigProperty(hConfig, id, 0, bufferUsed, v, &bufferUsed)) return L"";
    if (v->Type == EvtVarTypeString && v->StringVal) return v->StringVal;
    return L"";
}

ULONGLONG GetChannelUIntProperty(EVT_HANDLE hConfig, EVT_CHANNEL_CONFIG_PROPERTY_ID id) {
    DWORD bufferUsed = 0;
    EvtGetChannelConfigProperty(hConfig, id, 0, 0, NULL, &bufferUsed);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bufferUsed == 0) return 0;
    std::vector<BYTE> buf(bufferUsed);
    EVT_VARIANT* v = (EVT_VARIANT*)buf.data();
    if (!EvtGetChannelConfigProperty(hConfig, id, 0, bufferUsed, v, &bufferUsed)) return 0;
    if (v->Type == EvtVarTypeUInt64) return v->UInt64Val;
    if (v->Type == EvtVarTypeUInt32) return v->UInt32Val;
    return 0;
}

bool GetChannelBoolProperty(EVT_HANDLE hConfig, EVT_CHANNEL_CONFIG_PROPERTY_ID id) {
    DWORD bufferUsed = 0;
    EvtGetChannelConfigProperty(hConfig, id, 0, 0, NULL, &bufferUsed);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bufferUsed == 0) return false;
    std::vector<BYTE> buf(bufferUsed);
    EVT_VARIANT* v = (EVT_VARIANT*)buf.data();
    if (!EvtGetChannelConfigProperty(hConfig, id, 0, bufferUsed, v, &bufferUsed)) return false;
    if (v->Type == EvtVarTypeBoolean) return v->BooleanVal != FALSE;
    return false;
}

LogInfo QueryLog(const wchar_t* name) {
    LogInfo info;
    info.name = name;
    EVT_HANDLE hConfig = EvtOpenChannelConfig(NULL, name, 0);
    if (!hConfig) {
        info.error = "Unable to open log config (need admin?).";
        return info;
    }
    info.filePath = GetChannelStringProperty(hConfig, EvtChannelLoggingConfigLogFilePath);
    info.maxSize = GetChannelUIntProperty(hConfig, EvtChannelLoggingConfigMaxSize);
    info.retention = GetChannelBoolProperty(hConfig, EvtChannelLoggingConfigRetention);
    info.autoBackup = GetChannelBoolProperty(hConfig, EvtChannelLoggingConfigAutoBackup);
    info.overwriteAsNeeded = (!info.retention && !info.autoBackup);
    info.fileSize = FileSizeOnDisk(info.filePath);
    info.loaded = true;
    EvtClose(hConfig);
    return info;
}

bool ApplyDefaults(const LogInfo& log, std::string& err) {
    // wevtutil sl <log> /ms:1073741824 /rt:false /ab:false
    std::wstring cmd = L"wevtutil sl \"" + log.name + L"\" /ms:1073741824 /rt:false /ab:false";
    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::wstring mutableCmd = cmd;
    if (!CreateProcessW(NULL, mutableCmd.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        err = "Failed to run wevtutil.";
        return false;
    }
    WaitForSingleObject(pi.hProcess, 15000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exitCode != 0) {
        err = "wevtutil failed (exit " + std::to_string(exitCode) + ").";
        return false;
    }
    return true;
}

bool ClearLog(const LogInfo& log, std::string& err) {
    std::wstring cmd = L"wevtutil cl \"" + log.name + L"\"";
    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::wstring mutableCmd = cmd;
    if (!CreateProcessW(NULL, mutableCmd.data(), NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        err = "Failed to run wevtutil.";
        return false;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (exitCode != 0) {
        err = "wevtutil cl failed (exit " + std::to_string(exitCode) + ").";
        return false;
    }
    return true;
}

struct DialogState {
    HWND hwnd = NULL;
    HWND hList = NULL;
    HWND hStatus = NULL;
    HWND hBtnFix = NULL;
    HWND hBtnClear = NULL;
    HWND hBtnRefresh = NULL;
    HWND hBtnOpen = NULL;
    HWND hBtnClose = NULL;
    HFONT hUiFont = NULL;
    HFONT hUiBold = NULL;
    std::vector<LogInfo> logs;
};

DialogState* GetState(HWND hwnd) {
    return (DialogState*)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
}

void AutosizeLastColumn(HWND hList, int lastCol) {
    if (!hList) return;
    RECT rc;
    GetClientRect(hList, &rc);
    HWND hHeader = ListView_GetHeader(hList);
    int cols = hHeader ? Header_GetItemCount(hHeader) : 0;
    int total = 0;
    for (int i = 0; i < cols; ++i) {
        if (i == lastCol) continue;
        total += ListView_GetColumnWidth(hList, i);
    }
    int w = rc.right - total;
    if (w < 120) w = 120;
    ListView_SetColumnWidth(hList, lastCol, w);
}

void RefreshLogs(DialogState* st) {
    st->logs.clear();
    for (auto* name : kLogs) st->logs.push_back(QueryLog(name));
    ListView_DeleteAllItems(st->hList);
    for (int i = 0; i < (int)st->logs.size(); ++i) {
        const auto& log = st->logs[i];
        std::string name = WideToUtf8(log.name);
        LVITEMA lvi = {};
        lvi.mask = LVIF_TEXT | LVIF_PARAM;
        lvi.iItem = i;
        lvi.pszText = (LPSTR)name.c_str();
        lvi.lParam = i;
        int idx = (int)SendMessageA(st->hList, LVM_INSERTITEMA, 0, (LPARAM)&lvi);

        std::string fsize = log.loaded ? FormatBytes(log.fileSize) : "-";
        std::string msize = log.loaded ? FormatBytes(log.maxSize) : "-";
        std::string policy = !log.loaded ? "-" : (log.overwriteAsNeeded ? "Overwrite as needed" : (log.autoBackup ? "Archive when full" : "Do not overwrite"));
        std::string status = "OK";
        if (!log.loaded) status = log.error;
        else {
            bool badPolicy = !log.overwriteAsNeeded;
            bool badMax = log.maxSize != kTargetMaxBytes;
            bool oversized = log.fileSize > kTargetMaxBytes;
            if (badPolicy || badMax) status = "Needs fix";
            if (oversized) status += (status == "Needs fix" ? "; file oversized" : "File oversized");
            if (status == "OK") status = "OK (1GB, overwrite)";
        }
        auto setText = [&](int col, const std::string& txt) {
            LVITEMA cell = {};
            cell.iSubItem = col;
            cell.pszText = (LPSTR)txt.c_str();
            SendMessageA(st->hList, LVM_SETITEMTEXTA, idx, (LPARAM)&cell);
        };
        setText(1, fsize);
        setText(2, msize);
        setText(3, policy);
        setText(4, status);
    }
    AutosizeLastColumn(st->hList, 4);

    // Fit list height to exactly 4 rows to avoid empty cells
    if (ListView_GetItemCount(st->hList) > 0) {
        RECT hdrRc = {};
        HWND hHdr = ListView_GetHeader(st->hList);
        if (hHdr) GetWindowRect(hHdr, &hdrRc);
        int hdrH = hHdr ? (hdrRc.bottom - hdrRc.top) : 24;
        RECT itemRc = {};
        ListView_GetItemRect(st->hList, 0, &itemRc, LVIR_BOUNDS);
        int rowH = (itemRc.bottom - itemRc.top) > 0 ? (itemRc.bottom - itemRc.top) : 26;
        int desiredListH = hdrH + (4 * rowH) + 2;
        RECT clientRc; GetClientRect(st->hwnd, &clientRc);
        int cw = clientRc.right - clientRc.left;
        int margin = 16;
        int contentW = cw - margin * 2;
        MoveWindow(st->hList, margin, 44, contentW, desiredListH, TRUE);
        int statusY = 44 + desiredListH + 8;
        MoveWindow(st->hStatus, margin, statusY, contentW, 44, TRUE);
        int btnY = statusY + 52;
        MoveWindow(st->hBtnFix, margin, btnY, 120, 34, TRUE);
        MoveWindow(st->hBtnClear, margin + 130, btnY, 120, 34, TRUE);
        MoveWindow(st->hBtnRefresh, margin + 260, btnY, 90, 34, TRUE);
        if (st->hBtnOpen) MoveWindow(st->hBtnOpen, margin + 360, btnY, 150, 34, TRUE);
        MoveWindow(st->hBtnClose, margin + contentW - 100, btnY, 100, 34, TRUE);

        RECT dlgRc, dlgClient; GetWindowRect(st->hwnd, &dlgRc); GetClientRect(st->hwnd, &dlgClient);
        int nonClientH = (dlgRc.bottom - dlgRc.top) - (dlgClient.bottom - dlgClient.top);
        int desiredClientH = btnY + 34 + 16;
        SetWindowPos(st->hwnd, NULL, 0, 0, dlgRc.right - dlgRc.left, desiredClientH + nonClientH, SWP_NOMOVE | SWP_NOZORDER);
    }

    bool needsFix = false;
    bool anyLoaded = false;
    for (const auto& log : st->logs) {
        if (!log.loaded) { needsFix = true; continue; }
        anyLoaded = true;
        if (log.maxSize != kTargetMaxBytes || !log.overwriteAsNeeded) needsFix = true;
    }
    if (st->hBtnFix) EnableWindow(st->hBtnFix, needsFix ? TRUE : FALSE);
    if (!needsFix && anyLoaded) {
        SetWindowTextA(st->hStatus, "Already configured: all core logs are set to 1 GB max, overwrite as needed.");
    } else {
        SetWindowTextA(st->hStatus, "Core 4 logs: Application, System, Security, Setup. Target: 1 GB max, overwrite as needed.");
    }
}

int SelectedLogIndex(DialogState* st) {
    return ListView_GetNextItem(st->hList, -1, LVNI_SELECTED);
}

void DoFixDefaults(HWND hwnd, DialogState* st) {
    if (!ShowDarkConfirmDialog(hwnd, "Apply Event Log Defaults",
        "Set Application, System, Security, and Setup logs to:\n\n- Max size: 1 GB\n- Overwrite events as needed\n\nThis does not clear existing log data. Continue?")) {
        return;
    }
    EnableWindow(st->hBtnFix, FALSE);
    EnableWindow(st->hBtnClear, FALSE);
    EnableWindow(st->hBtnRefresh, FALSE);
    if (st->hBtnOpen) EnableWindow(st->hBtnOpen, FALSE);
    SetWindowTextA(st->hStatus, "Applying defaults...");
    std::string errors;
    for (auto& log : st->logs) {
        std::string err;
        if (!ApplyDefaults(log, err)) {
            errors += WideToUtf8(log.name) + ": " + err + "\n";
        }
    }
    RefreshLogs(st);
    EnableWindow(st->hBtnFix, TRUE);
    EnableWindow(st->hBtnClear, TRUE);
    EnableWindow(st->hBtnRefresh, TRUE);
    if (st->hBtnOpen) EnableWindow(st->hBtnOpen, TRUE);
    if (!errors.empty()) {
        ShowDarkNoticeDialog(hwnd, "Event Log Setup", ("Some logs could not be updated:\n\n" + errors).c_str());
    } else {
        // After applying, check for oversized existing files
        std::string oversized;
        for (auto& log : st->logs) {
            if (log.fileSize > kTargetMaxBytes) {
                oversized += WideToUtf8(log.name) + " is " + FormatBytes(log.fileSize) +
                    " (over 1 GB target). You can select it and click 'Clear Selected Log' if you want to reclaim space.\n";
            }
        }
        if (!oversized.empty()) {
            ShowDarkNoticeDialog(hwnd, "Oversized Log Files", ("Defaults applied. Existing log files are still large:\n\n" + oversized +
                "\nClearing removes log history. Security log clearing should be done only when you understand the audit impact.").c_str());
        } else {
            SetWindowTextA(st->hStatus, "Defaults applied. All core logs are set to 1 GB, overwrite as needed.");
        }
    }
}

void DoClearLogs(HWND hwnd, DialogState* st) {
    int idx = SelectedLogIndex(st);
    std::vector<int> targets;
    if (idx >= 0 && idx < (int)st->logs.size()) {
        targets.push_back(idx);
    } else {
        for (int i = 0; i < (int)st->logs.size(); ++i) targets.push_back(i);
    }

    bool all = targets.size() == st->logs.size();
    std::string msg;
    if (all) {
        msg = "Clear ALL 4 core event logs (Application, System, Security, Setup)?\n\n";
        msg += "This permanently removes log history for all selected logs.\n";
        msg += "\nWARNING: Clearing the Security log removes audit history. Make sure this is acceptable before continuing.\n\nContinue?";
    } else {
        auto& log = st->logs[targets[0]];
        std::string name = WideToUtf8(log.name);
        msg = "Clear the " + name + " event log?\n\n";
        msg += "Current file size: " + FormatBytes(log.fileSize) + "\n";
        msg += "This permanently removes the log history for " + name + ".\n";
        if (log.name == L"Security") {
            msg += "\nWARNING: Clearing the Security log removes audit history. Make sure this is acceptable before continuing.";
        }
        msg += "\n\nContinue?";
    }
    if (!ShowDarkConfirmDialog(hwnd, all ? "Clear All Event Logs" : "Clear Event Log", msg.c_str())) return;

    EnableWindow(st->hBtnFix, FALSE);
    EnableWindow(st->hBtnClear, FALSE);
    EnableWindow(st->hBtnRefresh, FALSE);
    if (st->hBtnOpen) EnableWindow(st->hBtnOpen, FALSE);

    std::string errors;
    for (int t : targets) {
        auto& log = st->logs[t];
        std::string name = WideToUtf8(log.name);
        SetWindowTextA(st->hStatus, ("Clearing " + name + "...").c_str());
        std::string err;
        if (!ClearLog(log, err)) errors += name + ": " + err + "\n";
    }
    RefreshLogs(st);
    EnableWindow(st->hBtnFix, TRUE);
    EnableWindow(st->hBtnClear, TRUE);
    EnableWindow(st->hBtnRefresh, TRUE);
    if (st->hBtnOpen) EnableWindow(st->hBtnOpen, TRUE);

    if (!errors.empty()) {
        ShowDarkNoticeDialog(hwnd, "Clear Event Log", ("Some logs could not be cleared:\n\n" + errors).c_str());
    } else {
        SetWindowTextA(st->hStatus, all ? "All selected event logs cleared." : "Selected event log cleared.");
    }
}

LRESULT CALLBACK HeaderSubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    auto* st = (DialogState*)dwRefData;
    if (uMsg == WM_ERASEBKGND) {
        RECT rc; GetClientRect(hWnd, &rc);
        HBRUSH hbr = CreateSolidBrush(RGB(30, 41, 59));
        FillRect((HDC)wParam, &rc, hbr);
        DeleteObject(hbr);
        return 1;
    }
    if (uMsg == WM_PAINT) {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hWnd, &ps);
        RECT rc; GetClientRect(hWnd, &rc);
        HBRUSH hbr = CreateSolidBrush(RGB(30, 41, 59));
        FillRect(hdc, &rc, hbr);
        DeleteObject(hbr);
        int count = Header_GetItemCount(hWnd);
        HFONT font = (st && st->hUiBold) ? st->hUiBold : g_hFontBold;
        for (int i = 0; i < count; ++i) {
            RECT ir;
            if (!Header_GetItemRect(hWnd, i, &ir)) continue;
            HPEN hpen = CreatePen(PS_SOLID, 1, RGB(51, 65, 85));
            HGDIOBJ oldPen = SelectObject(hdc, hpen);
            MoveToEx(hdc, ir.right - 1, ir.top, NULL);
            LineTo(hdc, ir.right - 1, ir.bottom);
            MoveToEx(hdc, ir.left, ir.bottom - 1, NULL);
            LineTo(hdc, ir.right, ir.bottom - 1);
            SelectObject(hdc, oldPen);
            DeleteObject(hpen);
            char text[128] = {};
            HDITEMA hdi = {};
            hdi.mask = HDI_TEXT | HDI_FORMAT;
            hdi.pszText = text;
            hdi.cchTextMax = sizeof(text);
            SendMessageA(hWnd, HDM_GETITEMA, (WPARAM)i, (LPARAM)&hdi);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(226, 232, 240));
            SelectObject(hdc, font);
            RECT tr = ir; tr.left += 8; tr.right -= 4;
            DrawTextA(hdc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        }
        EndPaint(hWnd, &ps);
        return 0;
    }
    if (uMsg == WM_NCDESTROY) {
        RemoveWindowSubclass(hWnd, HeaderSubclassProc, uIdSubclass);
    }
    return DefSubclassProc(hWnd, uMsg, wParam, lParam);
}

LRESULT CALLBACK DlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    DialogState* st = GetState(hwnd);
    switch (msg) {
    case WM_NCCREATE: {
        auto cs = (CREATESTRUCTA*)lParam;
        SetWindowLongPtrA(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return TRUE;
    }
    case WM_CREATE: {
        st = GetState(hwnd);
        if (st) st->hwnd = hwnd;
        BOOL useDark = TRUE;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDark, sizeof(useDark));

        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_LISTVIEW_CLASSES };
        InitCommonControlsEx(&icc);

        st->hUiFont = CreateFontA(20, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, ANSI_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
        st->hUiBold = CreateFontA(20, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, ANSI_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
        HFONT hFont = st->hUiFont ? st->hUiFont : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HFONT hBold = st->hUiBold ? st->hUiBold : hFont;

        RECT crc; GetClientRect(hwnd, &crc);
        int cw = crc.right - crc.left;
        int margin = 16;
        int contentW = cw - margin * 2;

        CreateWindowA("STATIC", "Manage core Windows Event Logs. Fix applies 1 GB max and Overwrite as needed.",
            WS_VISIBLE | WS_CHILD, margin, 12, contentW, 24, hwnd, (HMENU)100, NULL, NULL);

        st->hList = CreateWindowExA(0, WC_LISTVIEWA, "",
            WS_VISIBLE | WS_CHILD | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
            margin, 44, contentW, 150, hwnd, (HMENU)101, NULL, NULL);
        ListView_SetExtendedListViewStyle(st->hList, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
        ListView_SetBkColor(st->hList, RGB(17, 24, 39));
        ListView_SetTextBkColor(st->hList, RGB(17, 24, 39));
        ListView_SetTextColor(st->hList, COLOR_TEXT_WHITE);
        SetWindowTheme(st->hList, L"DarkMode_Explorer", NULL);
        HWND hHeader = ListView_GetHeader(st->hList);
        SetWindowTheme(hHeader, L"", L"");
        SendMessage(st->hList, WM_SETFONT, (WPARAM)hFont, TRUE);
        SendMessage(hHeader, WM_SETFONT, (WPARAM)hBold, TRUE);
        SetWindowSubclass(hHeader, HeaderSubclassProc, 1, (DWORD_PTR)st);

        LVCOLUMNA col = {};
        col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        auto addCol = [&](int idx, const char* text, int width) {
            col.pszText = (LPSTR)text; col.cx = width; col.iSubItem = idx;
            SendMessageA(st->hList, LVM_INSERTCOLUMNA, idx, (LPARAM)&col);
        };
        addCol(0, "Log", 90);
        addCol(1, "Current Size", 100);
        addCol(2, "Max Size", 90);
        addCol(3, "Policy", 140);
        addCol(4, "Status", 200);
        AutosizeLastColumn(st->hList, 4);

        st->hStatus = CreateWindowA("STATIC", "", WS_VISIBLE | WS_CHILD | SS_LEFT,
            margin, 202, contentW, 44, hwnd, (HMENU)102, NULL, NULL);

        st->hBtnFix = CreateWindowA("BUTTON", "Fix Defaults", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            margin, 252, 120, 34, hwnd, (HMENU)201, NULL, NULL);
        st->hBtnClear = CreateWindowA("BUTTON", "Clear Log(s)", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            margin + 130, 252, 120, 34, hwnd, (HMENU)202, NULL, NULL);
        st->hBtnRefresh = CreateWindowA("BUTTON", "Refresh", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            margin + 260, 252, 90, 34, hwnd, (HMENU)203, NULL, NULL);
        st->hBtnOpen = CreateWindowA("BUTTON", "Open Event Viewer", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            margin + 360, 252, 150, 34, hwnd, (HMENU)204, NULL, NULL);
        st->hBtnClose = CreateWindowA("BUTTON", "Close", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            margin + contentW - 100, 252, 100, 34, hwnd, (HMENU)IDCANCEL, NULL, NULL);

        for (HWND h : { (HWND)GetDlgItem(hwnd,100), st->hList, st->hStatus, st->hBtnFix, st->hBtnClear, st->hBtnRefresh, st->hBtnOpen, st->hBtnClose }) {
            if (h) SendMessage(h, WM_SETFONT, (WPARAM)hFont, TRUE);
        }
        if (GetDlgItem(hwnd,100)) SendMessage(GetDlgItem(hwnd,100), WM_SETFONT, (WPARAM)hBold, TRUE);

        RefreshLogs(st);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wParam;
        SetTextColor(hdc, COLOR_TEXT_WHITE);
        SetBkColor(hdc, COLOR_BG);
        return (LRESULT)g_hBrushBg;
    }
    case WM_NOTIFY: {
        auto* nmhdr = (NMHDR*)lParam;
        if (!nmhdr) return 0;
        if (nmhdr->idFrom == 101 && nmhdr->code == NM_CUSTOMDRAW) {
            auto* cd = (NMLVCUSTOMDRAW*)lParam;
            switch (cd->nmcd.dwDrawStage) {
            case CDDS_PREPAINT: return CDRF_NOTIFYITEMDRAW;
            case CDDS_ITEMPREPAINT:
                cd->clrText = COLOR_TEXT_WHITE;
                cd->clrTextBk = (cd->nmcd.dwItemSpec % 2 == 0) ? RGB(17, 24, 39) : RGB(21, 30, 48);
                return CDRF_DODEFAULT;
            }
        }
        (void)st;
        return 0;
    }
    case WM_DRAWITEM: {
        auto* pdis = (LPDRAWITEMSTRUCT)lParam;
        if (!pdis) return TRUE;
        bool primary = (pdis->CtlID == 201);
        bool danger = (pdis->CtlID == 202);
        COLORREF bg = primary ? RGB(59, 130, 246) : (danger ? RGB(153, 27, 27) : RGB(45, 55, 72));
        if (pdis->itemState & ODS_SELECTED) bg = primary ? RGB(37, 99, 235) : (danger ? RGB(185, 28, 28) : RGB(55, 65, 81));
        bool disabled = !IsWindowEnabled(pdis->hwndItem);
        if (disabled) bg = RGB(55, 65, 81);
        HBRUSH br = CreateSolidBrush(bg);
        FillRect(pdis->hDC, &pdis->rcItem, br);
        DeleteObject(br);
        HPEN pen = CreatePen(PS_SOLID, 1, disabled ? RGB(75, 85, 99) : (primary ? RGB(96, 165, 250) : (danger ? RGB(248, 113, 113) : RGB(71, 85, 105))));
        HGDIOBJ oldPen = SelectObject(pdis->hDC, pen);
        HGDIOBJ oldBr = SelectObject(pdis->hDC, GetStockObject(NULL_BRUSH));
        RoundRect(pdis->hDC, pdis->rcItem.left, pdis->rcItem.top, pdis->rcItem.right, pdis->rcItem.bottom, 4, 4);
        SelectObject(pdis->hDC, oldPen); SelectObject(pdis->hDC, oldBr); DeleteObject(pen);
        SetBkMode(pdis->hDC, TRANSPARENT);
        SetTextColor(pdis->hDC, disabled ? RGB(148, 163, 184) : COLOR_TEXT_WHITE);
        SelectObject(pdis->hDC, (st && st->hUiBold) ? st->hUiBold : (g_hFontBold ? g_hFontBold : g_hFontSub));
        char text[64] = {}; GetWindowTextA(pdis->hwndItem, text, 63);
        DrawTextA(pdis->hDC, text, -1, &pdis->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == 201) { DoFixDefaults(hwnd, st); return 0; }
        if (id == 202) { DoClearLogs(hwnd, st); return 0; }
        if (id == 203) { RefreshLogs(st); return 0; }
        if (id == 204) {
            ShellExecuteW(NULL, L"open", L"eventvwr.msc", NULL, NULL, SW_SHOWNORMAL);
            return 0;
        }
        if (id == IDCANCEL) { DestroyWindow(hwnd); return 0; }
        break;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT) {
            HWND hChild = (HWND)wParam;
            if (hChild && hChild != hwnd) {
                char cls[32] = {};
                GetClassNameA(hChild, cls, sizeof(cls));
                if (_stricmp(cls, "Button") == 0 && IsWindowEnabled(hChild)) {
                    SetCursor(LoadCursor(NULL, IDC_HAND));
                    return TRUE;
                }
            }
        }
        break;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, g_hBrushBg);
        if (st && st->hList) {
            RECT lr; GetWindowRect(st->hList, &lr);
            MapWindowPoints(NULL, hwnd, (POINT*)&lr, 2);
            InflateRect(&lr, 1, 1);
            HBRUSH b = CreateSolidBrush(RGB(51, 65, 85));
            FrameRect(hdc, &lr, b);
            DeleteObject(b);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: {
        if (st) {
            if (st->hUiFont) { DeleteObject(st->hUiFont); st->hUiFont = NULL; }
            if (st->hUiBold) { DeleteObject(st->hUiBold); st->hUiBold = NULL; }
        }
        HWND hParent = GetParent(hwnd);
        if (hParent) { EnableWindow(hParent, TRUE); SetForegroundWindow(hParent); }
        return 0;
    }
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

} // namespace

void ShowEventLogManagerDialog(HWND hParent) {
    static bool registered = false;
    HINSTANCE hInst = GetModuleHandleA(NULL);
    if (!registered) {
        WNDCLASSA wc = {};
        wc.lpfnWndProc = DlgProc;
        wc.hInstance = hInst;
        wc.lpszClassName = "CSCsecureEventLogManager";
        wc.hbrBackground = g_hBrushBg;
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        RegisterClassA(&wc);
        registered = true;
    }

    DialogState* st = new DialogState();
    RECT rcParent = { 0,0,800,600 };
    if (hParent) GetWindowRect(hParent, &rcParent);
    int w = 700, h = 340;
    int x = rcParent.left + ((rcParent.right - rcParent.left) - w) / 2;
    int y = rcParent.top + ((rcParent.bottom - rcParent.top) - h) / 2;

    HWND hwnd = CreateWindowExA(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, "CSCsecureEventLogManager",
        "Event Log Setup", WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, w, h, hParent, NULL, hInst, st);

    if (!hwnd) { delete st; return; }
    SetWindowTextA(hwnd, "Event Log Setup");
    if (hParent) EnableWindow(hParent, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);

    MSG msg;
    while (IsWindow(hwnd) && GetMessageA(&msg, NULL, 0, 0)) {
        if (!IsDialogMessageA(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
    }
    delete st;
}
