#pragma once

#include <windows.h>
#include <string>

#define ID_BTN_CHECK_UPDATES 3016
#define ID_BTN_APP_SETTINGS  3019

#define WM_APP_UPDATE_RESULT   (WM_APP + 20)
#define WM_APP_UPDATE_PROGRESS (WM_APP + 21)

struct AppUpdateInfo {
    bool success = false;
    bool updateAvailable = false;
    std::string currentVersion;
    std::string latestVersion;
    std::string publishedDate;
    std::string notes;
    std::string downloadUrl;
    std::string error;
};

void StartAutoUpdateCheck(HWND hwnd);
void StartManualUpdateCheck(HWND hwnd);
void ShowAppSettingsDialog(HWND hwnd);
bool HandleAppUpdateCommand(HWND hwnd, int wmId);
LRESULT HandleAppUpdateMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
bool IsAppUpdateButton(UINT ctlId);
