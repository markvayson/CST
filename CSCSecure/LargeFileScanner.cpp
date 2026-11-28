#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <uxtheme.h>

#include <string>
#include <vector>
#include <algorithm>
#include <atomic>
#include <thread>
#include <mutex>
#include <cstdint>
#include <cstdio>

#include "LargeFileScanner.h"
#include "Theme.h"
#include "ConfirmDialog.h"

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "uxtheme.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

namespace {

constexpr ULONGLONG kMinSizeBytes = 1ULL * 1024ULL * 1024ULL * 1024ULL; // > 1 GB
constexpr UINT WM_SCAN_DONE = WM_APP + 60;
constexpr UINT WM_SCAN_PROGRESS = WM_APP + 61;

struct FileEntry {
    std::wstring path;
    ULONGLONG size = 0;
    FILETIME modified = {};
};

struct DialogState {
    HWND hwnd = NULL;
    HWND hList = NULL;
    HWND hStatus = NULL;
    HWND hBtnScan = NULL;
    HWND hBtnOpen = NULL;
    HWND hBtnDelete = NULL;
    HWND hBtnClose = NULL;
    HFONT hUiFont = NULL;
    HFONT hUiBold = NULL;
    std::vector<FileEntry> files;
    std::atomic<bool> scanning{false};
    std::atomic<bool> cancel{false};
    std::thread scanThread;
    std::mutex mu;
    std::vector<FileEntry> pending;
    std::atomic<int> scannedDirs{0};
    std::atomic<int> scannedFiles{0};
};

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
    std::string s(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), len, NULL, NULL);
    return s;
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

std::string FormatFileTimeLocal(const FILETIME& ft) {
    if (ft.dwLowDateTime == 0 && ft.dwHighDateTime == 0) return "-";
    FILETIME local = {};
    SYSTEMTIME st = {};
    if (!FileTimeToLocalFileTime(&ft, &local)) return "-";
    if (!FileTimeToSystemTime(&local, &st)) return "-";
    char buf[64];
    snprintf(buf, sizeof(buf), "%04u-%02u-%02u %02u:%02u",
        st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute);
    return buf;
}

DialogState* GetState(HWND hwnd) {
    return (DialogState*)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
}

void ScanDir(const std::wstring& dir, DialogState* st, std::vector<FileEntry>& out) {
    if (st->cancel.load()) return;

    std::wstring pattern = dir;
    if (!pattern.empty() && pattern.back() != L'\\') pattern += L'\\';
    pattern += L'*';

    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (hFind == INVALID_HANDLE_VALUE) return;

    st->scannedDirs.fetch_add(1);
    int localCount = 0;

    do {
        if (st->cancel.load()) break;
        const wchar_t* name = fd.cFileName;
        if (wcscmp(name, L".") == 0 || wcscmp(name, L"..") == 0) continue;

        std::wstring full = dir;
        if (!full.empty() && full.back() != L'\\') full += L'\\';
        full += name;

        bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        bool isReparse = (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

        if (isDir) {
            if (!isReparse) {
                ScanDir(full, st, out);
            }
        } else {
            st->scannedFiles.fetch_add(1);
            ULARGE_INTEGER sz;
            sz.HighPart = fd.nFileSizeHigh;
            sz.LowPart = fd.nFileSizeLow;
            if (sz.QuadPart > kMinSizeBytes) {
                FileEntry e;
                e.path = full;
                e.size = sz.QuadPart;
                e.modified = fd.ftLastWriteTime;
                out.push_back(std::move(e));
            }
        }

        if (++localCount % 200 == 0) {
            PostMessageA(st->hwnd, WM_SCAN_PROGRESS, 0, 0);
        }
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
}

void AutosizeLastColumn(HWND hList, int lastCol) {
    if (!hList) return;
    RECT rc;
    GetClientRect(hList, &rc);
    int total = 0;
    HWND hHeader = ListView_GetHeader(hList);
    int cols = hHeader ? Header_GetItemCount(hHeader) : 0;
    for (int i = 0; i < cols; ++i) {
        if (i == lastCol) continue;
        total += ListView_GetColumnWidth(hList, i);
    }
    int w = rc.right - total;
    if (w < 120) w = 120;
    ListView_SetColumnWidth(hList, lastCol, w);
}

void PopulateList(DialogState* st) {
    ListView_DeleteAllItems(st->hList);
    std::sort(st->files.begin(), st->files.end(), [](const FileEntry& a, const FileEntry& b) {
        return a.size > b.size;
    });
    for (int i = 0; i < (int)st->files.size(); ++i) {
        const auto& f = st->files[i];
        std::string size = FormatBytes(f.size);
        std::string modified = FormatFileTimeLocal(f.modified);
        std::string path = WideToUtf8(f.path);

        LVITEMA lvi = {};
        lvi.mask = LVIF_TEXT | LVIF_PARAM;
        lvi.iItem = i;
        lvi.pszText = (LPSTR)size.c_str();
        lvi.lParam = i;
        int idx = (int)SendMessageA(st->hList, LVM_INSERTITEMA, 0, (LPARAM)&lvi);
        auto setText = [&](int col, const std::string& txt) {
            LVITEMA cell = {};
            cell.iSubItem = col;
            cell.pszText = (LPSTR)txt.c_str();
            SendMessageA(st->hList, LVM_SETITEMTEXTA, idx, (LPARAM)&cell);
        };
        setText(1, modified.c_str());
        setText(2, path.c_str());
    }
    AutosizeLastColumn(st->hList, 2);
}

void UpdateStatus(DialogState* st, const std::string& text) {
    SetWindowTextA(st->hStatus, text.c_str());
}

std::wstring GetSelectedPath(DialogState* st) {
    int idx = ListView_GetNextItem(st->hList, -1, LVNI_SELECTED);
    if (idx < 0) return L"";
    char buf[2048] = {};
    LVITEMA item = {};
    item.iSubItem = 2;
    item.pszText = buf;
    item.cchTextMax = sizeof(buf);
    SendMessageA(st->hList, LVM_GETITEMTEXTA, idx, (LPARAM)&item);
    // Convert utf8 to wide
    int len = MultiByteToWideChar(CP_UTF8, 0, buf, -1, NULL, 0);
    std::wstring w(len, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, buf, -1, w.data(), len);
    if (!w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}

int GetSelectedIndex(DialogState* st) {
    return ListView_GetNextItem(st->hList, -1, LVNI_SELECTED);
}

struct DriveInfo {
    std::wstring root;
    std::wstring label;
    ULONGLONG totalBytes = 0;
    ULONGLONG freeBytes = 0;
};

std::vector<DriveInfo> EnumerateDrives() {
    std::vector<DriveInfo> drives;
    wchar_t buf[512] = {};
    DWORD len = GetLogicalDriveStringsW(512, buf);
    if (len == 0 || len >= 512) return drives;
    for (wchar_t* p = buf; *p; p += wcslen(p) + 1) {
        UINT type = GetDriveTypeW(p);
        if (type != DRIVE_FIXED && type != DRIVE_REMOVABLE && type != DRIVE_RAMDISK) continue;
        DriveInfo d;
        d.root = p;
        wchar_t volName[MAX_PATH + 1] = {};
        GetVolumeInformationW(p, volName, MAX_PATH, NULL, NULL, NULL, NULL, 0);
        d.label = volName;
        ULARGE_INTEGER freeAvail = {}, total = {}, freeTotal = {};
        if (GetDiskFreeSpaceExW(p, &freeAvail, &total, &freeTotal)) {
            d.totalBytes = total.QuadPart;
            d.freeBytes = freeTotal.QuadPart;
        }
        drives.push_back(std::move(d));
    }
    return drives;
}

struct DrivePickerState {
    HWND hwnd = NULL;
    HWND hList = NULL;
    HFONT hUiFont = NULL;
    HFONT hUiBold = NULL;
    std::vector<DriveInfo> drives;
    std::vector<std::wstring> selected;
    bool confirmed = false;
};

LRESULT CALLBACK DrivePickerProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = (DrivePickerState*)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE: {
        auto cs = (CREATESTRUCTA*)lParam;
        SetWindowLongPtrA(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return TRUE;
    }
    case WM_CREATE: {
        st = (DrivePickerState*)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
        BOOL useDark = TRUE;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDark, sizeof(useDark));
        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_LISTVIEW_CLASSES };
        InitCommonControlsEx(&icc);
        HFONT hFont = st->hUiFont ? st->hUiFont : g_hFontSub;
        HFONT hBold = st->hUiBold ? st->hUiBold : g_hFontBold;
        RECT crc; GetClientRect(hwnd, &crc);
        int cw = crc.right - crc.left, margin = 16, contentW = cw - margin * 2;
        CreateWindowA("STATIC", "Select drive(s) to scan for files larger than 1 GB.",
            WS_VISIBLE | WS_CHILD, margin, 12, contentW, 24, hwnd, (HMENU)10, NULL, NULL);
        st->hList = CreateWindowExA(0, WC_LISTVIEWA, "",
            WS_VISIBLE | WS_CHILD | LVS_REPORT | LVS_SHOWSELALWAYS,
            margin, 44, contentW, 180, hwnd, (HMENU)11, NULL, NULL);
        ListView_SetExtendedListViewStyle(st->hList, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER | LVS_EX_CHECKBOXES);
        ListView_SetBkColor(st->hList, RGB(17, 24, 39));
        ListView_SetTextBkColor(st->hList, RGB(17, 24, 39));
        ListView_SetTextColor(st->hList, COLOR_TEXT_WHITE);
        SetWindowTheme(st->hList, L"DarkMode_Explorer", NULL);
        HWND hHeader = ListView_GetHeader(st->hList);
        SetWindowTheme(hHeader, L"DarkMode_Explorer", NULL);
        SendMessage(st->hList, WM_SETFONT, (WPARAM)hFont, TRUE);
        SendMessage(hHeader, WM_SETFONT, (WPARAM)hBold, TRUE);

        LVCOLUMNA col = {}; col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        auto addCol = [&](int i, const char* t, int w) { col.pszText=(LPSTR)t; col.cx=w; col.iSubItem=i; SendMessageA(st->hList, LVM_INSERTCOLUMNA, i, (LPARAM)&col); };
        addCol(0, "Drive", 70); addCol(1, "Label", 180); addCol(2, "Free Space", 120); addCol(3, "Total Size", 120);
        for (int i = 0; i < (int)st->drives.size(); ++i) {
            auto& d = st->drives[i];
            std::string root = WideToUtf8(d.root);
            LVITEMA lvi = {}; lvi.mask = LVIF_TEXT; lvi.iItem = i; lvi.pszText = (LPSTR)root.c_str();
            int idx = (int)SendMessageA(st->hList, LVM_INSERTITEMA, 0, (LPARAM)&lvi);
            auto setText = [&](int c, const std::string& txt){ LVITEMA cell={}; cell.iSubItem=c; cell.pszText=(LPSTR)txt.c_str(); SendMessageA(st->hList, LVM_SETITEMTEXTA, idx, (LPARAM)&cell); };
            setText(1, WideToUtf8(d.label));
            setText(2, FormatBytes(d.freeBytes));
            setText(3, FormatBytes(d.totalBytes));
            ListView_SetCheckState(st->hList, idx, d.root.rfind(L"C:\\", 0) == 0 ? TRUE : FALSE);
        }
        HWND hOk = CreateWindowA("BUTTON", "Scan Selected", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW, margin, 234, 130, 34, hwnd, (HMENU)IDOK, NULL, NULL);
        HWND hCancel = CreateWindowA("BUTTON", "Cancel", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW, margin + contentW - 100, 234, 100, 34, hwnd, (HMENU)IDCANCEL, NULL, NULL);
        for (HWND h : {(HWND)GetDlgItem(hwnd,10), st->hList, hOk, hCancel}) if (h) SendMessage(h, WM_SETFONT, (WPARAM)hFont, TRUE);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wParam; SetTextColor(hdc, COLOR_TEXT_WHITE); SetBkColor(hdc, COLOR_BG); return (LRESULT)g_hBrushBg;
    }
    case WM_NOTIFY: {
        auto* nmhdr = (NMHDR*)lParam;
        if (nmhdr && nmhdr->idFrom == 11 && nmhdr->code == NM_CUSTOMDRAW) {
            auto* cd = (NMLVCUSTOMDRAW*)lParam;
            if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) { cd->clrText = COLOR_TEXT_WHITE; cd->clrTextBk = (cd->nmcd.dwItemSpec % 2 == 0) ? RGB(17,24,39) : RGB(21,30,48); return CDRF_DODEFAULT; }
        }
        return 0;
    }
    case WM_DRAWITEM: {
        auto* dis = (LPDRAWITEMSTRUCT)lParam; if (!dis) return TRUE;
        bool primary = dis->CtlID == IDOK;
        bool disabled = !IsWindowEnabled(dis->hwndItem);
        COLORREF bg = primary ? RGB(59,130,246) : RGB(45,55,72);
        if (dis->itemState & ODS_SELECTED) bg = primary ? RGB(37,99,235) : RGB(55,65,81);
        if (disabled) bg = RGB(55,65,81);
        HBRUSH br = CreateSolidBrush(bg); FillRect(dis->hDC, &dis->rcItem, br); DeleteObject(br);
        HPEN pen = CreatePen(PS_SOLID, 1, primary ? RGB(96,165,250) : RGB(71,85,105)); HGDIOBJ op = SelectObject(dis->hDC, pen); HGDIOBJ ob = SelectObject(dis->hDC, GetStockObject(NULL_BRUSH));
        RoundRect(dis->hDC, dis->rcItem.left, dis->rcItem.top, dis->rcItem.right, dis->rcItem.bottom, 4, 4); SelectObject(dis->hDC, op); SelectObject(dis->hDC, ob); DeleteObject(pen);
        SetBkMode(dis->hDC, TRANSPARENT); SetTextColor(dis->hDC, disabled ? RGB(148,163,184) : COLOR_TEXT_WHITE);
        SelectObject(dis->hDC, st && st->hUiBold ? st->hUiBold : g_hFontBold);
        char txt[64]={}; GetWindowTextA(dis->hwndItem, txt, 63); DrawTextA(dis->hDC, txt, -1, &dis->rcItem, DT_CENTER|DT_VCENTER|DT_SINGLELINE);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == IDOK) {
            st->selected.clear();
            int count = ListView_GetItemCount(st->hList);
            for (int i = 0; i < count && i < (int)st->drives.size(); ++i) {
                if (ListView_GetCheckState(st->hList, i)) st->selected.push_back(st->drives[i].root);
            }
            if (st->selected.empty()) { ShowDarkNoticeDialog(hwnd, "Scan Drives", "Select at least one drive to scan."); return 0; }
            st->confirmed = true; DestroyWindow(hwnd); return 0;
        }
        if (id == IDCANCEL) { st->confirmed = false; DestroyWindow(hwnd); return 0; }
        break;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT) { HWND hc = (HWND)wParam; char cls[32]={}; GetClassNameA(hc,cls,sizeof(cls)); if (_stricmp(cls,"Button")==0 && IsWindowEnabled(hc)) { SetCursor(LoadCursor(NULL,IDC_HAND)); return TRUE; } }
        break;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps); RECT rc; GetClientRect(hwnd,&rc); FillRect(hdc,&rc,g_hBrushBg);
        if (st && st->hList) { RECT lr; GetWindowRect(st->hList,&lr); MapWindowPoints(NULL,hwnd,(POINT*)&lr,2); InflateRect(&lr,1,1); HBRUSH b=CreateSolidBrush(RGB(51,65,85)); FrameRect(hdc,&lr,b); DeleteObject(b); }
        EndPaint(hwnd,&ps); return 0;
    }
    case WM_CLOSE: DestroyWindow(hwnd); return 0;
    case WM_DESTROY: {
        HWND hp = GetParent(hwnd); if (hp) { EnableWindow(hp, TRUE); SetForegroundWindow(hp); }
        return 0;
    }
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

std::vector<std::wstring> PromptSelectDrives(HWND hParent, HFONT hUiFont, HFONT hUiBold) {
    DrivePickerState st;
    st.hUiFont = hUiFont; st.hUiBold = hUiBold;
    st.drives = EnumerateDrives();
    static bool reg = false;
    HINSTANCE hInst = GetModuleHandleA(NULL);
    if (!reg) {
        WNDCLASSA wc = {}; wc.lpfnWndProc = DrivePickerProc; wc.hInstance = hInst; wc.lpszClassName = "CSCsecureDrivePicker"; wc.hbrBackground = g_hBrushBg; wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        RegisterClassA(&wc); reg = true;
    }
    RECT rp = {0,0,800,600}; if (hParent) GetWindowRect(hParent, &rp);
    int w=560,h=320; int x = rp.left + ((rp.right-rp.left)-w)/2; int y = rp.top + ((rp.bottom-rp.top)-h)/2;
    HWND hwnd = CreateWindowExA(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, "CSCsecureDrivePicker", "Select Drives", WS_POPUP | WS_CAPTION | WS_SYSMENU, x,y,w,h, hParent, NULL, hInst, &st);
    if (!hwnd) return {};
    SetWindowTextA(hwnd, "Select Drives");
    if (hParent) EnableWindow(hParent, FALSE);
    ShowWindow(hwnd, SW_SHOW); UpdateWindow(hwnd);
    MSG msg; while (IsWindow(hwnd) && GetMessageA(&msg, NULL, 0, 0)) { if (!IsDialogMessageA(hwnd,&msg)) { TranslateMessage(&msg); DispatchMessageA(&msg); } }
    return st.confirmed ? st.selected : std::vector<std::wstring>{};
}

void StartScan(HWND hwnd, DialogState* st) {
    if (st->scanning.load()) {
        st->cancel.store(true);
        UpdateStatus(st, "Cancelling scan...");
        return;
    }

    std::vector<std::wstring> roots = PromptSelectDrives(hwnd, st->hUiFont, st->hUiBold);
    if (roots.empty()) return;

    if (st->scanThread.joinable()) st->scanThread.join();
    st->files.clear();
    ListView_DeleteAllItems(st->hList);
    st->cancel.store(false);
    st->scanning.store(true);
    st->scannedDirs.store(0);
    st->scannedFiles.store(0);
    SetWindowTextA(st->hBtnScan, "Cancel Scan");
    EnableWindow(st->hBtnDelete, FALSE);
    EnableWindow(st->hBtnOpen, FALSE);

    std::string drivesLabel;
    for (size_t i = 0; i < roots.size(); ++i) {
        if (i) drivesLabel += ", ";
        drivesLabel += WideToUtf8(roots[i]);
    }
    UpdateStatus(st, "Scanning " + drivesLabel + " for files larger than 1 GB...");

    HWND hwndCopy = hwnd;
    st->scanThread = std::thread([st, hwndCopy, roots]() {
        std::vector<FileEntry> found;
        for (const auto& root : roots) {
            if (st->cancel.load()) break;
            ScanDir(root, st, found);
        }
        {
            std::lock_guard<std::mutex> lock(st->mu);
            st->pending = std::move(found);
        }
        st->scanning.store(false);
        PostMessageA(hwndCopy, WM_SCAN_DONE, 0, 0);
    });
}

void OnScanDone(HWND hwnd, DialogState* st) {
    if (st->scanThread.joinable()) st->scanThread.join();
    {
        std::lock_guard<std::mutex> lock(st->mu);
        st->files = std::move(st->pending);
    }
    PopulateList(st);
    SetWindowTextA(st->hBtnScan, "Scan Drives");
    EnableWindow(st->hBtnDelete, TRUE);
    EnableWindow(st->hBtnOpen, TRUE);

    char buf[256];
    if (st->cancel.load()) {
        snprintf(buf, sizeof(buf), "Scan cancelled. Found %d file(s) > 1 GB. Scanned %d files in %d folders.",
            (int)st->files.size(), st->scannedFiles.load(), st->scannedDirs.load());
    } else {
        snprintf(buf, sizeof(buf), "Found %d file(s) > 1 GB. Scanned %d files in %d folders.",
            (int)st->files.size(), st->scannedFiles.load(), st->scannedDirs.load());
    }
    UpdateStatus(st, buf);
}

void OpenSelectedFolder(DialogState* st) {
    std::wstring path = GetSelectedPath(st);
    if (path.empty()) {
        ShowDarkNoticeDialog(st->hwnd, "Large Files", "Select a file first.");
        return;
    }
    std::wstring cmd = L"/select,\"" + path + L"\"";
    ShellExecuteW(NULL, L"open", L"explorer.exe", cmd.c_str(), NULL, SW_SHOWNORMAL);
}

void DeleteSelectedPermanently(HWND hwnd, DialogState* st) {
    int idx = GetSelectedIndex(st);
    if (idx < 0 || idx >= (int)st->files.size()) {
        ShowDarkNoticeDialog(hwnd, "Large Files", "Select a file to delete.");
        return;
    }
    const auto& f = st->files[idx];
    std::string pathUtf8 = WideToUtf8(f.path);
    std::string prompt = "Enter app password to permanently delete:\n\n" + pathUtf8 + "\n(" + FormatBytes(f.size) + ")";
    if (!ShowDarkPasswordDialog(hwnd, prompt.c_str())) return;

    std::wstring wpath = f.path;
    SetFileAttributesW(wpath.c_str(), FILE_ATTRIBUTE_NORMAL);
    if (!DeleteFileW(wpath.c_str())) {
        DWORD err = GetLastError();
        std::string msg = "The file could not be permanently deleted. It may be in use or protected.\n\nWindows error: " + std::to_string(err);
        ShowDarkNoticeDialog(hwnd, "Delete Failed", msg.c_str());
        return;
    }

    st->files.erase(st->files.begin() + idx);
    PopulateList(st);
    char buf[256];
    snprintf(buf, sizeof(buf), "File permanently deleted. %d file(s) remaining.", (int)st->files.size());
    UpdateStatus(st, buf);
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

        st->hList = CreateWindowExA(0, WC_LISTVIEWA, "",
            WS_VISIBLE | WS_CHILD | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
            margin, 12, contentW, 330, hwnd, (HMENU)101, NULL, NULL);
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
        auto addCol = [&](int i, const char* text, int width) {
            col.pszText = (LPSTR)text; col.cx = width; col.iSubItem = i;
            SendMessageA(st->hList, LVM_INSERTCOLUMNA, i, (LPARAM)&col);
        };
        addCol(0, "Size", 110);
        addCol(1, "Modified", 140);
        addCol(2, "Path", 590);
        AutosizeLastColumn(st->hList, 2);

        CreateWindowA("STATIC", "Scan selected drives for files larger than 1 GB. Review before deleting.",
            WS_VISIBLE | WS_CHILD | SS_LEFT, margin, 348, contentW, 20, hwnd, (HMENU)100, NULL, NULL);
        st->hStatus = CreateWindowA("STATIC", "Click Scan Drives to find files larger than 1 GB.",
            WS_VISIBLE | WS_CHILD | SS_LEFT, margin, 370, contentW, 20, hwnd, (HMENU)102, NULL, NULL);

        st->hBtnScan = CreateWindowA("BUTTON", "Scan Drives", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            margin, 396, 110, 34, hwnd, (HMENU)201, NULL, NULL);
        st->hBtnOpen = CreateWindowA("BUTTON", "Open Folder", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            margin + 120, 396, 120, 34, hwnd, (HMENU)202, NULL, NULL);
        st->hBtnDelete = CreateWindowA("BUTTON", "Delete Permanently", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            margin + 250, 396, 160, 34, hwnd, (HMENU)203, NULL, NULL);
        st->hBtnClose = CreateWindowA("BUTTON", "Close", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            margin + contentW - 100, 396, 100, 34, hwnd, (HMENU)IDCANCEL, NULL, NULL);

        for (HWND h : { (HWND)GetDlgItem(hwnd,100), st->hList, st->hStatus, st->hBtnScan, st->hBtnOpen, st->hBtnDelete, st->hBtnClose }) {
            if (h) SendMessage(h, WM_SETFONT, (WPARAM)hFont, TRUE);
        }
        if (GetDlgItem(hwnd,100)) SendMessage(GetDlgItem(hwnd,100), WM_SETFONT, (WPARAM)hBold, TRUE);
        return 0;
    }
    case WM_SCAN_PROGRESS: {
        if (!st) return 0;
        char buf[256];
        snprintf(buf, sizeof(buf), "Scanning... %d files in %d folders checked. Found %d large file(s) so far.",
            st->scannedFiles.load(), st->scannedDirs.load(), 0); // live count not tracked precisely; kept simple
        // Better show scanned count; actual found count will be updated at end
        snprintf(buf, sizeof(buf), "Scanning selected drives... %d files checked in %d folders.",
            st->scannedFiles.load(), st->scannedDirs.load());
        UpdateStatus(st, buf);
        return 0;
    }
    case WM_SCAN_DONE:
        if (st) OnScanDone(hwnd, st);
        return 0;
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
        bool danger = (pdis->CtlID == 203);
        COLORREF bg = primary ? RGB(59, 130, 246) : (danger ? RGB(153, 27, 27) : RGB(45, 55, 72));
        if (pdis->itemState & ODS_SELECTED) bg = primary ? RGB(37, 99, 235) : (danger ? RGB(185, 28, 28) : RGB(55, 65, 81));
        if (!IsWindowEnabled(pdis->hwndItem)) bg = RGB(55, 65, 81);
        HBRUSH br = CreateSolidBrush(bg);
        FillRect(pdis->hDC, &pdis->rcItem, br);
        DeleteObject(br);
        HPEN pen = CreatePen(PS_SOLID, 1, primary ? RGB(96, 165, 250) : (danger ? RGB(248, 113, 113) : RGB(71, 85, 105)));
        HGDIOBJ oldPen = SelectObject(pdis->hDC, pen);
        HGDIOBJ oldBr = SelectObject(pdis->hDC, GetStockObject(NULL_BRUSH));
        RoundRect(pdis->hDC, pdis->rcItem.left, pdis->rcItem.top, pdis->rcItem.right, pdis->rcItem.bottom, 4, 4);
        SelectObject(pdis->hDC, oldPen); SelectObject(pdis->hDC, oldBr); DeleteObject(pen);
        SetBkMode(pdis->hDC, TRANSPARENT);
        SetTextColor(pdis->hDC, IsWindowEnabled(pdis->hwndItem) ? COLOR_TEXT_WHITE : RGB(148, 163, 184));
        SelectObject(pdis->hDC, (st && st->hUiBold) ? st->hUiBold : (g_hFontBold ? g_hFontBold : g_hFontSub));
        char text[64] = {}; GetWindowTextA(pdis->hwndItem, text, 63);
        DrawTextA(pdis->hDC, text, -1, &pdis->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (!st) break;
        if (id == 201) { StartScan(hwnd, st); return 0; }
        if (id == 202) { OpenSelectedFolder(st); return 0; }
        if (id == 203) { DeleteSelectedPermanently(hwnd, st); return 0; }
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
            st->cancel.store(true);
            st->scanning.store(false);
            if (st->scanThread.joinable()) st->scanThread.join();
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

void ShowLargeFileScannerDialog(HWND hParent) {
    static bool registered = false;
    HINSTANCE hInst = GetModuleHandleA(NULL);
    if (!registered) {
        WNDCLASSA wc = {};
        wc.lpfnWndProc = DlgProc;
        wc.hInstance = hInst;
        wc.lpszClassName = "CSCsecureLargeFileScanner";
        wc.hbrBackground = g_hBrushBg;
        wc.hCursor = LoadCursor(NULL, IDC_ARROW);
        RegisterClassA(&wc);
        registered = true;
    }

    DialogState* st = new DialogState();
    st->hwnd = NULL;
    RECT rcParent = { 0,0,800,600 };
    if (hParent) GetWindowRect(hParent, &rcParent);
    int w = 740, h = 480;
    int x = rcParent.left + ((rcParent.right - rcParent.left) - w) / 2;
    int y = rcParent.top + ((rcParent.bottom - rcParent.top) - h) / 2;

    HWND hwnd = CreateWindowExA(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, "CSCsecureLargeFileScanner",
        "Large Files", WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, w, h, hParent, NULL, hInst, st);
    if (!hwnd) { delete st; return; }
    st->hwnd = hwnd;
    SetWindowTextA(hwnd, "Large Files");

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
