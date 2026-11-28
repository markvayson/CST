#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "AppUpdate.h"
#include "Theme.h"
#include "ui.h"
#include "ConfirmDialog.h"
#include "Resource.h"

#include <windows.h>
#include <wininet.h>
#include <urlmon.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <dwmapi.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <richedit.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "urlmon.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "uxtheme.lib")

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

static void (*g_showAppSettingsDialogFn)(HWND) = nullptr;

namespace {

constexpr const char* kUpdateJsonUrl = "https://comtech.ae/tools/data/tools_data.json";
constexpr const char* kRepoKey = "markvayson/CST";
constexpr const char* kDownloadBaseUrl = "https://comtech.ae/tools/";
constexpr ULONGLONG kCheckIntervalSeconds = 24ULL * 60ULL * 60ULL;

static AppUpdateInfo g_lastUpdateInfo;
static bool g_hasLastUpdateInfo = false;

struct UpdateDialogState {
    HWND hwnd = NULL;
    HWND hNotesEdit = NULL;
    AppUpdateInfo info;
    bool updateNow = false;
};

std::string Trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (unsigned char)s[start] <= ' ') start++;
    size_t end = s.size();
    while (end > start && (unsigned char)s[end - 1] <= ' ') end--;
    return s.substr(start, end - start);
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return L"";
    int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, NULL, 0);
    if (len <= 0) return L"";
    std::wstring w(len - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], len);
    return w;
}

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return "";
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, NULL, 0, NULL, NULL);
    if (len <= 0) return "";
    std::string s(len - 1, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], len, NULL, NULL);
    return s;
}

bool FileExistsA(const std::string& path) {
    DWORD attrs = GetFileAttributesA(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool EnsureDirectory(const std::string& path) {
    if (path.empty()) return false;
    DWORD attrs = GetFileAttributesA(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES) return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
    size_t slash = path.find_last_of("\\/");
    if (slash != std::string::npos) {
        std::string parent = path.substr(0, slash);
        if (!parent.empty() && parent != path) EnsureDirectory(parent);
    }
    return CreateDirectoryA(path.c_str(), NULL) != FALSE || GetLastError() == ERROR_ALREADY_EXISTS;
}

std::string GetLocalAppDataDir() {
    char buf[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableA("LOCALAPPDATA", buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) return std::string(buf);
    char path[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathA(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, path))) return std::string(path);
    return "";
}

std::string GetStateDir() {
    std::string base = GetLocalAppDataDir();
    if (base.empty()) return "";
    return base + "\\CSCsecure";
}

std::string GetStatePath() {
    std::string dir = GetStateDir();
    if (dir.empty()) return "";
    return dir + "\\update_state.json";
}

std::string GetUpdatesDir() {
    std::string dir = GetStateDir();
    if (dir.empty()) return "";
    return dir + "\\updates";
}

ULONGLONG NowUnixSeconds() {
    FILETIME ft = {};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli = {};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    const ULONGLONG EPOCH_DIFF_100NS = 116444736000000000ULL;
    if (uli.QuadPart < EPOCH_DIFF_100NS) return 0;
    return (uli.QuadPart - EPOCH_DIFF_100NS) / 10000000ULL;
}

std::string ReadSmallFile(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return "";
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

bool WriteSmallFile(const std::string& path, const std::string& content) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << content;
    return (bool)f;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8];
                sprintf_s(buf, "\\u%04x", c);
                out += buf;
            } else {
                out += (char)c;
            }
        }
    }
    return out;
}

std::string ExtractJsonStringField(const std::string& json, const std::string& field, size_t startPos = 0) {
    std::string key = "\"" + field + "\"";
    size_t p = json.find(key, startPos);
    if (p == std::string::npos) return "";
    p = json.find(':', p + key.size());
    if (p == std::string::npos) return "";
    p++;
    while (p < json.size() && (unsigned char)json[p] <= ' ') p++;
    if (p >= json.size() || json[p] != '"') return "";
    p++;
    std::string out;
    while (p < json.size()) {
        char c = json[p++];
        if (c == '"') break;
        if (c == '\\' && p < json.size()) {
            char e = json[p++];
            switch (e) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                if (p + 4 <= json.size()) {
                    std::string hex = json.substr(p, 4);
                    p += 4;
                    char* endp = nullptr;
                    long code = strtol(hex.c_str(), &endp, 16);
                    if (endp && *endp == '\0' && code >= 0 && code < 0x80) {
                        out += (char)code;
                    } else {
                        out += '?';
                    }
                }
                break;
            }
            default: out += e; break;
            }
        } else {
            out += c;
        }
    }
    return out;
}

size_t FindMatchingBrace(const std::string& s, size_t openPos) {
    if (openPos >= s.size() || s[openPos] != '{') return std::string::npos;
    int depth = 0;
    bool inString = false;
    bool escape = false;
    for (size_t i = openPos; i < s.size(); ++i) {
        char c = s[i];
        if (inString) {
            if (escape) escape = false;
            else if (c == '\\') escape = true;
            else if (c == '"') inString = false;
        } else {
            if (c == '"') inString = true;
            else if (c == '{') depth++;
            else if (c == '}') {
                depth--;
                if (depth == 0) return i;
            }
        }
    }
    return std::string::npos;
}

std::string ExtractJsonObjectField(const std::string& json, const std::string& field, size_t startPos = 0) {
    std::string key = "\"" + field + "\"";
    size_t p = json.find(key, startPos);
    if (p == std::string::npos) return "";
    p = json.find(':', p + key.size());
    if (p == std::string::npos) return "";
    p++;
    while (p < json.size() && (unsigned char)json[p] <= ' ') p++;
    if (p >= json.size() || json[p] != '{') return "";
    size_t end = FindMatchingBrace(json, p);
    if (end == std::string::npos) return "";
    return json.substr(p, end - p + 1);
}

std::vector<int> ParseVersionParts(std::string v) {
    v = Trim(v);
    if (!v.empty() && (v[0] == 'v' || v[0] == 'V')) v = v.substr(1);
    std::vector<int> parts;
    std::string num;
    for (size_t i = 0; i <= v.size(); ++i) {
        if (i == v.size() || !std::isdigit((unsigned char)v[i])) {
            if (!num.empty()) {
                parts.push_back(std::atoi(num.c_str()));
                num.clear();
            }
            if (i == v.size()) break;
            if (v[i] != '.' && v[i] != '-' && v[i] != '_') break;
        } else {
            num += v[i];
        }
    }
    while (!parts.empty() && parts.back() == 0) parts.pop_back();
    if (parts.empty()) parts.push_back(0);
    return parts;
}

int CompareVersions(const std::string& a, const std::string& b) {
    auto pa = ParseVersionParts(a);
    auto pb = ParseVersionParts(b);
    size_t n = (std::max)(pa.size(), pb.size());
    for (size_t i = 0; i < n; ++i) {
        int va = i < pa.size() ? pa[i] : 0;
        int vb = i < pb.size() ? pb[i] : 0;
        if (va < vb) return -1;
        if (va > vb) return 1;
    }
    return 0;
}

std::string NormalizeVersionTag(std::string v) {
    v = Trim(v);
    if (v.empty()) return v;
    if (v[0] != 'v' && v[0] != 'V') v = "v" + v;
    v[0] = 'v';
    return v;
}

bool HttpGetText(const std::string& url, std::string& out, std::string& err, DWORD timeoutMs = 4000) {
    out.clear();
    err.clear();
    HINTERNET hInternet = InternetOpenA("CSCsecure-Updater/1.0", INTERNET_OPEN_TYPE_PRECONFIG, NULL, NULL, 0);
    if (!hInternet) { err = "InternetOpen failed."; return false; }

    InternetSetOptionA(hInternet, INTERNET_OPTION_CONNECT_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
    InternetSetOptionA(hInternet, INTERNET_OPTION_SEND_TIMEOUT, &timeoutMs, sizeof(timeoutMs));
    InternetSetOptionA(hInternet, INTERNET_OPTION_RECEIVE_TIMEOUT, &timeoutMs, sizeof(timeoutMs));

    const char* accept[] = { "application/json", "text/*", "*/*", NULL };
    HINTERNET hUrl = InternetOpenUrlA(hInternet, url.c_str(),
        "Accept: application/json\r\nUser-Agent: CSCsecure-Updater/1.0\r\n",
        -1L,
        INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE | INTERNET_FLAG_SECURE | INTERNET_FLAG_IGNORE_REDIRECT_TO_HTTP,
        0);
    if (!hUrl) {
        DWORD e = GetLastError();
        InternetCloseHandle(hInternet);
        char buf[64]; sprintf_s(buf, "Request failed (%lu).", e);
        err = buf;
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    HttpQueryInfoA(hUrl, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &statusCode, &statusSize, NULL);
    if (statusCode != 200) {
        InternetCloseHandle(hUrl);
        InternetCloseHandle(hInternet);
        char buf[64]; sprintf_s(buf, "HTTP %lu.", statusCode);
        err = buf;
        return false;
    }

    char buffer[4096];
    DWORD bytesRead = 0;
    while (InternetReadFile(hUrl, buffer, sizeof(buffer), &bytesRead) && bytesRead > 0) {
        out.append(buffer, bytesRead);
        if (out.size() > 1024 * 1024) { err = "Response too large."; break; }
    }

    InternetCloseHandle(hUrl);
    InternetCloseHandle(hInternet);
    if (!err.empty()) return false;
    if (out.empty()) { err = "Empty response."; return false; }
    return true;
}

std::string ResolveDownloadUrl(std::string url) {
    url = Trim(url);
    if (url.empty()) return url;
    if (url.find("http://") == 0 || url.find("https://") == 0) return url;
    if (!url.empty() && url[0] == '/') return "https://comtech.ae" + url;
    return std::string(kDownloadBaseUrl) + url;
}

bool IsCheckedWithin24Hours() {
    std::string path = GetStatePath();
    std::string content = ReadSmallFile(path);
    if (content.empty()) return false;
    std::string lastStr = ExtractJsonStringField(content, "last_check_utc");
    if (lastStr.empty()) return false;
    ULONGLONG last = _strtoui64(lastStr.c_str(), NULL, 10);
    ULONGLONG now = NowUnixSeconds();
    if (last == 0 || now == 0 || now < last) return false;
    return (now - last) < kCheckIntervalSeconds;
}

void WriteCheckState(const std::string& latestVersion) {
    std::string dir = GetStateDir();
    if (dir.empty()) return;
    EnsureDirectory(dir);
    std::string path = GetStatePath();
    std::ostringstream ss;
    ss << "{\n";
    ss << "  \"last_check_utc\": \"" << NowUnixSeconds() << "\",\n";
    ss << "  \"last_seen_latest\": \"" << JsonEscape(latestVersion) << "\"\n";
    ss << "}\n";
    WriteSmallFile(path, ss.str());
}

struct VersionNote {
    std::string version;
    std::string notes;
};

std::string NormalizeReleaseNotesForDisplay(const std::string& notes, const std::string& version) {
    std::string s = notes;
    // Normalize newlines
    std::string normalized;
    normalized.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\r') {
            if (i + 1 < s.size() && s[i + 1] == '\n') ++i;
            normalized += '\n';
        } else {
            normalized += s[i];
        }
    }

    std::vector<std::string> lines;
    std::string cur;
    for (size_t i = 0; i <= normalized.size(); ++i) {
        if (i == normalized.size() || normalized[i] == '\n') {
            lines.push_back(cur);
            cur.clear();
        } else {
            cur += normalized[i];
        }
    }

    std::string out;
    auto trimLine = [](std::string t) {
        size_t a = 0; while (a < t.size() && (unsigned char)t[a] <= ' ') ++a;
        size_t b = t.size(); while (b > a && (unsigned char)t[b - 1] <= ' ') --b;
        return t.substr(a, b - a);
    };
    auto stripMd = [&](std::string line) {
        // headings
        size_t i = 0;
        while (i < line.size() && line[i] == '#') ++i;
        if (i > 0 && i < line.size() && line[i] == ' ') line = trimLine(line.substr(i + 1));
        // bold/italic markers
        std::string r;
        for (size_t j = 0; j < line.size(); ++j) {
            if (line[j] == '*' && j + 1 < line.size() && line[j + 1] == '*') { j++; continue; }
            if (line[j] == '`') continue;
            r += line[j];
        }
        return r;
    };

    std::string verNoV = version;
    if (!verNoV.empty() && (verNoV[0] == 'v' || verNoV[0] == 'V')) verNoV = verNoV.substr(1);

    bool lastBlank = true;
    for (std::string line : lines) {
        std::string t = trimLine(line);
        std::string stripped = trimLine(stripMd(t));
        std::string lower = ToLowerAscii(stripped);
        if (lower == "what's new in " + ToLowerAscii(version) ||
            lower == "what's new in v" + ToLowerAscii(verNoV) ||
            lower == "whats new in " + ToLowerAscii(version) ||
            lower == ToLowerAscii(version) ||
            lower == "v" + ToLowerAscii(verNoV)) {
            continue;
        }
        if (stripped.empty()) {
            if (!lastBlank && !out.empty()) { out += "\r\n"; lastBlank = true; }
            continue;
        }
        if (!out.empty()) out += "\r\n";
        out += stripped;
        lastBlank = false;
    }
    // trim trailing blank lines
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}

std::vector<VersionNote> CollectCumulativeNotes(const std::string& versionsObj, const std::string& currentVersion, const std::string& latestVersion) {
    std::vector<VersionNote> result;
    if (versionsObj.empty()) return result;

    size_t p = 1; // inside outer object
    while (p < versionsObj.size()) {
        while (p < versionsObj.size() && (unsigned char)versionsObj[p] <= ' ') p++;
        if (p >= versionsObj.size() || versionsObj[p] == '}') break;
        if (versionsObj[p] != '"') { p++; continue; }
        p++;
        std::string verKey;
        while (p < versionsObj.size()) {
            char c = versionsObj[p++];
            if (c == '"') break;
            if (c == '\\' && p < versionsObj.size()) { verKey += versionsObj[p++]; }
            else verKey += c;
        }
        while (p < versionsObj.size() && (unsigned char)versionsObj[p] <= ' ') p++;
        if (p >= versionsObj.size() || versionsObj[p] != ':') continue;
        p++;
        while (p < versionsObj.size() && (unsigned char)versionsObj[p] <= ' ') p++;
        if (p >= versionsObj.size() || versionsObj[p] != '{') continue;
        size_t objEnd = FindMatchingBrace(versionsObj, p);
        if (objEnd == std::string::npos) break;
        std::string obj = versionsObj.substr(p, objEnd - p + 1);
        std::string notes = ExtractJsonStringField(obj, "notes");
        if (!notes.empty()) {
            int cmpCurrent = CompareVersions(verKey, currentVersion);
            int cmpLatest = CompareVersions(verKey, latestVersion);
            if (cmpCurrent > 0 && cmpLatest <= 0) {
                result.push_back({ NormalizeVersionTag(verKey), notes });
            }
        }
        p = objEnd + 1;
        while (p < versionsObj.size() && (versionsObj[p] == ',' || (unsigned char)versionsObj[p] <= ' ')) p++;
    }

    std::sort(result.begin(), result.end(), [](const VersionNote& a, const VersionNote& b) {
        return CompareVersions(a.version, b.version) > 0;
    });

    if (result.empty()) {
        // Fallback to latest only
        std::string latestObj = ExtractJsonObjectField(versionsObj, NormalizeVersionTag(latestVersion));
        if (latestObj.empty()) latestObj = ExtractJsonObjectField(versionsObj, latestVersion);
        std::string notes = ExtractJsonStringField(latestObj, "notes");
        if (!notes.empty()) result.push_back({ NormalizeVersionTag(latestVersion), notes });
    }

    return result;
}

AppUpdateInfo* CheckForUpdateInternal(bool manual) {
    AppUpdateInfo* info = new AppUpdateInfo();
    info->currentVersion = g_appVersion.empty() ? "0.0" : g_appVersion;

    std::string body;
    std::string err;
    if (!HttpGetText(kUpdateJsonUrl, body, err, manual ? 6000 : 3500)) {
        info->success = false;
        info->error = err;
        return info;
    }

    std::string repoObj = ExtractJsonObjectField(body, kRepoKey);
    if (repoObj.empty()) {
        info->success = false;
        info->error = "Update data not found.";
        return info;
    }

    info->latestVersion = ExtractJsonStringField(repoObj, "latest");
    info->publishedDate = ExtractJsonStringField(repoObj, "date");
    info->downloadUrl = ResolveDownloadUrl(ExtractJsonStringField(repoObj, "download_url"));
    std::string versionsObj = ExtractJsonObjectField(repoObj, "versions");

    if (info->latestVersion.empty()) {
        info->success = false;
        info->error = "Latest version missing.";
        return info;
    }

    WriteCheckState(info->latestVersion);

    auto notes = CollectCumulativeNotes(versionsObj, info->currentVersion, info->latestVersion);
    std::ostringstream ns;
    for (size_t i = 0; i < notes.size(); ++i) {
        if (i > 0) ns << "\r\n\r\n";
        ns << notes[i].version << "\r\n" << NormalizeReleaseNotesForDisplay(notes[i].notes, notes[i].version);
    }
    info->notes = ns.str();
    if (info->notes.empty()) info->notes = "No release notes provided.";

    info->updateAvailable = CompareVersions(info->latestVersion, info->currentVersion) > 0;
    info->success = true;
    return info;
}

void PostUpdateResult(HWND hwnd, AppUpdateInfo* info, bool manual) {
    if (!IsWindow(hwnd)) { delete info; return; }
    PostMessageA(hwnd, WM_APP_UPDATE_RESULT, (WPARAM)manual ? 1 : 0, (LPARAM)info);
}

void StartCheck(HWND hwnd, bool manual) {
    std::thread([hwnd, manual]() {
        AppUpdateInfo* info = CheckForUpdateInternal(manual);
        PostUpdateResult(hwnd, info, manual);
    }).detach();
}

std::string GetExePath() {
    char buf[MAX_PATH] = {};
    GetModuleFileNameA(NULL, buf, MAX_PATH);
    return std::string(buf);
}

std::string GetFileNameFromUrl(const std::string& url) {
    size_t p = url.find_last_of("/\\");
    std::string name = (p == std::string::npos) ? url : url.substr(p + 1);
    if (name.empty()) name = "CSCsecure-update.exe";
    for (char& c : name) {
        if (c == '<' || c == '>' || c == ':' || c == '"' || c == '|' || c == '?' || c == '*') c = '_';
    }
    return name;
}

bool DownloadFile(const std::string& url, const std::string& destPath, std::string& err) {
    err.clear();
    HRESULT hr = URLDownloadToFileA(NULL, url.c_str(), destPath.c_str(), 0, NULL);
    if (SUCCEEDED(hr)) return true;
    char buf[64]; sprintf_s(buf, "Download failed (0x%08lX).", (unsigned long)hr);
    err = buf;
    return false;
}

bool LaunchUpdaterScript(const std::string& downloadedExe, const std::string& targetExe, std::string& err) {
    err.clear();
    char tempPath[MAX_PATH] = {};
    GetTempPathA(MAX_PATH, tempPath);
    std::string scriptPath = std::string(tempPath) + "CSCsecure_update.cmd";
    DWORD pid = GetCurrentProcessId();

    std::string backup = targetExe + ".bak";
    std::ostringstream ss;
    ss << "@echo off\r\n";
    ss << "setlocal\r\n";
    ss << "set \"PID=" << pid << "\"\r\n";
    ss << "set \"SRC=" << downloadedExe << "\"\r\n";
    ss << "set \"DST=" << targetExe << "\"\r\n";
    ss << "set \"BAK=" << backup << "\"\r\n";
    ss << ":waitpid\r\n";
    ss << "tasklist /FI \"PID eq %PID%\" | find \"%PID%\" >nul\r\n";
    ss << "if not errorlevel 1 (\r\n";
    ss << "  timeout /t 1 /nobreak >nul\r\n";
    ss << "  goto waitpid\r\n";
    ss << ")\r\n";
    ss << ":copyloop\r\n";
    ss << "if exist \"%BAK%\" del /F /Q \"%BAK%\" >nul 2>nul\r\n";
    ss << "if exist \"%DST%\" move /Y \"%DST%\" \"%BAK%\" >nul 2>nul\r\n";
    ss << "copy /Y \"%SRC%\" \"%DST%\" >nul 2>nul\r\n";
    ss << "if errorlevel 1 (\r\n";
    ss << "  timeout /t 1 /nobreak >nul\r\n";
    ss << "  goto copyloop\r\n";
    ss << ")\r\n";
    ss << "start \"\" \"%DST%\"\r\n";
    ss << "del \"%~f0\" >nul 2>nul\r\n";

    if (!WriteSmallFile(scriptPath, ss.str())) {
        err = "Could not create updater script.";
        return false;
    }

    std::string cmdArgs = "/C \"" + scriptPath + "\"";
    HINSTANCE r = ShellExecuteA(NULL, "open", "cmd.exe", cmdArgs.c_str(), NULL, SW_HIDE);
    if ((INT_PTR)r <= 32) {
        err = "Could not launch updater script.";
        return false;
    }
    return true;
}

LRESULT CALLBACK UpdateDialogProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    UpdateDialogState* st = (UpdateDialogState*)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE: {
        auto cs = (CREATESTRUCTA*)lParam;
        SetWindowLongPtrA(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return TRUE;
    }
    case WM_CREATE: {
        st = (UpdateDialogState*)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
        if (!st) return -1;
        st->hwnd = hwnd;
        BOOL useDark = TRUE;
        DwmSetWindowAttribute(hwnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDark, sizeof(useDark));

        HFONT hFont = g_hFontSub ? g_hFontSub : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HFONT hBold = g_hFontBold ? g_hFontBold : hFont;

        CreateWindowA("STATIC", "A newer version is available.", WS_VISIBLE | WS_CHILD,
            16, 14, 420, 20, hwnd, (HMENU)10, NULL, NULL);
        std::string verLine = "Current: " + st->info.currentVersion + "    Latest: " + st->info.latestVersion;
        if (!st->info.publishedDate.empty()) verLine += "    Date: " + st->info.publishedDate;
        CreateWindowA("STATIC", verLine.c_str(), WS_VISIBLE | WS_CHILD,
            16, 36, 460, 20, hwnd, (HMENU)11, NULL, NULL);
        CreateWindowA("STATIC", "What's new:", WS_VISIBLE | WS_CHILD,
            16, 60, 120, 20, hwnd, (HMENU)12, NULL, NULL);

        st->hNotesEdit = CreateWindowExA(WS_EX_CLIENTEDGE, "EDIT", st->info.notes.c_str(),
            WS_VISIBLE | WS_CHILD | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            16, 82, 456, 170, hwnd, (HMENU)13, NULL, NULL);

        HWND hUpdate = CreateWindowA("BUTTON", "Update Now", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            272, 266, 95, 32, hwnd, (HMENU)IDOK, NULL, NULL);
        HWND hLater = CreateWindowA("BUTTON", "Later", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            377, 266, 95, 32, hwnd, (HMENU)IDCANCEL, NULL, NULL);

        for (HWND h : { (HWND)GetDlgItem(hwnd,10), (HWND)GetDlgItem(hwnd,11), (HWND)GetDlgItem(hwnd,12), st->hNotesEdit, hUpdate, hLater }) {
            if (h) SendMessage(h, WM_SETFONT, (WPARAM)hFont, TRUE);
        }
        if (GetDlgItem(hwnd,10)) SendMessage(GetDlgItem(hwnd,10), WM_SETFONT, (WPARAM)hBold, TRUE);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLOREDIT: {
        HDC hdc = (HDC)wParam;
        SetTextColor(hdc, COLOR_TEXT_WHITE);
        SetBkMode(hdc, TRANSPARENT);
        if (msg == WM_CTLCOLOREDIT) {
            SetBkColor(hdc, COLOR_BG);
            SetBkMode(hdc, OPAQUE);
        }
        return (LRESULT)g_hBrushBg;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, g_hBrushBg);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT pdis = (LPDRAWITEMSTRUCT)lParam;
        if (!pdis) return TRUE;
        bool primary = (pdis->CtlID == IDOK);
        COLORREF bg = primary ? RGB(59, 130, 246) : RGB(45, 55, 72);
        if (pdis->itemState & ODS_SELECTED) bg = primary ? RGB(37, 99, 235) : RGB(55, 65, 81);
        HBRUSH br = CreateSolidBrush(bg);
        FillRect(pdis->hDC, &pdis->rcItem, br);
        DeleteObject(br);
        HPEN pen = CreatePen(PS_SOLID, 1, primary ? RGB(96, 165, 250) : RGB(71, 85, 105));
        HGDIOBJ oldPen = SelectObject(pdis->hDC, pen);
        HGDIOBJ oldBr = SelectObject(pdis->hDC, GetStockObject(NULL_BRUSH));
        RoundRect(pdis->hDC, pdis->rcItem.left, pdis->rcItem.top, pdis->rcItem.right, pdis->rcItem.bottom, 4, 4);
        SelectObject(pdis->hDC, oldPen);
        SelectObject(pdis->hDC, oldBr);
        DeleteObject(pen);
        SetBkMode(pdis->hDC, TRANSPARENT);
        SetTextColor(pdis->hDC, COLOR_TEXT_WHITE);
        SelectObject(pdis->hDC, g_hFontBold ? g_hFontBold : g_hFontSub);
        char text[64] = {};
        GetWindowTextA(pdis->hwndItem, text, 63);
        DrawTextA(pdis->hDC, text, -1, &pdis->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == IDOK || id == IDCANCEL) {
            if (st) st->updateNow = (id == IDOK);
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        if (st) st->updateNow = false;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: {
        HWND hParent = GetParent(hwnd);
        if (hParent) {
            EnableWindow(hParent, TRUE);
            SetForegroundWindow(hParent);
        }
        return 0;
    }
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

bool ShowUpdateDialog(HWND hParent, const AppUpdateInfo& info) {
    UpdateDialogState st;
    st.info = info;

    WNDCLASSA wc = {};
    wc.lpfnWndProc = UpdateDialogProc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "CSCsecureUpdateDialog";
    wc.hbrBackground = g_hBrushBg;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);

    RECT rcParent = { 0,0,800,600 };
    if (hParent) GetWindowRect(hParent, &rcParent);
    int w = 500, h = 350;
    int x = rcParent.left + ((rcParent.right - rcParent.left) - w) / 2;
    int y = rcParent.top + ((rcParent.bottom - rcParent.top) - h) / 2;

    HWND hwnd = CreateWindowExA(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, wc.lpszClassName, "CSCsecure Update",
        WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w, h, hParent, NULL, wc.hInstance, &st);
    if (!hwnd) return false;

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

    if (hParent) {
        EnableWindow(hParent, TRUE);
        SetForegroundWindow(hParent);
    }
    return st.updateNow;
}

void PerformUpdateNow(HWND hwnd, const AppUpdateInfo& info) {
    if (info.downloadUrl.empty()) {
        ShowDarkNoticeDialog(hwnd, "Update", "Download URL is missing in update data.");
        return;
    }

    std::string updatesDir = GetUpdatesDir();
    if (updatesDir.empty() || !EnsureDirectory(updatesDir)) {
        ShowDarkNoticeDialog(hwnd, "Update", "Could not create local updates folder.");
        return;
    }

    std::string fileName = GetFileNameFromUrl(info.downloadUrl);
    std::string dest = updatesDir + "\\" + fileName;

    std::string err;
    if (!DownloadFile(info.downloadUrl, dest, err)) {
        std::string msg = "Failed to download update.\r\n" + err + "\r\n\r\nFile: " + info.downloadUrl;
        ShowDarkNoticeDialog(hwnd, "Update Failed", msg.c_str());
        return;
    }

    if (!FileExistsA(dest)) {
        ShowDarkNoticeDialog(hwnd, "Update Failed", "Downloaded file was not found.");
        return;
    }

    std::string targetExe = GetExePath();
    if (targetExe.empty()) {
        ShowDarkNoticeDialog(hwnd, "Update Failed", "Could not determine current app path.");
        return;
    }

    std::string confirmMsg = "Downloaded: " + dest + "\r\n\r\nThe app will close, replace the server EXE, and restart. Make sure other users have closed CSCsecure. Continue?";
    if (!ShowDarkConfirmDialog(hwnd, "Install Update", confirmMsg.c_str())) {
        std::string msg = "Update downloaded to:\r\n" + dest;
        ShowDarkNoticeDialog(hwnd, "Update Downloaded", msg.c_str());
        return;
    }

    std::string launchErr;
    if (!LaunchUpdaterScript(dest, targetExe, launchErr)) {
        std::string msg = "Downloaded update to:\r\n" + dest + "\r\n\r\nCould not start updater: " + launchErr;
        ShowDarkNoticeDialog(hwnd, "Update Failed", msg.c_str());
        return;
    }

    PostMessageA(hwnd, WM_CLOSE, 0, 0);
}

#define WM_APP_SETTINGS_AUTOCHECK (WM_APP + 31)

static bool IsVersionHeaderLine(const std::string& line) {
    std::string t = Trim(line);
    if (t.empty()) return false;
    if (t[0] == 'v' || t[0] == 'V') {
        size_t i = 1;
        bool hasDigit = false;
        while (i < t.size()) {
            char c = t[i];
            if (std::isdigit((unsigned char)c)) { hasDigit = true; i++; continue; }
            if (c == '.' || c == '-' || c == '_') { i++; continue; }
            break;
        }
        return hasDigit && i == t.size();
    }
    return false;
}

static void AppendRichText(HWND hEdit, const std::string& text, COLORREF color, bool bold, int yHeightTwips = 200, WORD alignment = PFA_LEFT) {
    if (!hEdit) return;
    CHARRANGE cr;
    cr.cpMin = -1;
    cr.cpMax = -1;
    SendMessageW(hEdit, EM_EXSETSEL, 0, (LPARAM)&cr);

    CHARFORMAT2W cf = {};
    cf.cbSize = sizeof(cf);
    cf.dwMask = CFM_COLOR | CFM_BOLD | CFM_SIZE | CFM_FACE;
    cf.dwEffects = bold ? CFE_BOLD : 0;
    cf.crTextColor = color;
    cf.yHeight = yHeightTwips;
    lstrcpyW(cf.szFaceName, L"Segoe UI");
    SendMessageW(hEdit, EM_SETCHARFORMAT, SCF_SELECTION, (LPARAM)&cf);

    PARAFORMAT2 pf = {};
    pf.cbSize = sizeof(pf);
    pf.dwMask = PFM_ALIGNMENT;
    pf.wAlignment = alignment;
    SendMessageW(hEdit, EM_SETPARAFORMAT, 0, (LPARAM)&pf);

    std::wstring w = ToWide(text);
    SendMessageW(hEdit, EM_REPLACESEL, FALSE, (LPARAM)w.c_str());
}

static void SetReleaseNotesContent(HWND hEdit, const std::string& notes) {
    if (!hEdit) return;
    SetWindowTextA(hEdit, "");
    SendMessageA(hEdit, EM_SETBKGNDCOLOR, 0, (LPARAM)COLOR_BG);

    std::string normalized = notes;
    std::string tmp;
    tmp.reserve(normalized.size());
    for (size_t i = 0; i < normalized.size(); ++i) {
        if (normalized[i] == '\r') { if (i + 1 < normalized.size() && normalized[i + 1] == '\n') ++i; tmp += '\n'; }
        else tmp += normalized[i];
    }
    normalized.swap(tmp);

    std::vector<std::string> lines;
    std::string cur;
    for (size_t i = 0; i <= normalized.size(); ++i) {
        if (i == normalized.size() || normalized[i] == '\n') { lines.push_back(cur); cur.clear(); }
        else cur += normalized[i];
    }

    bool first = true;
    for (size_t i = 0; i < lines.size(); ++i) {
        std::string line = lines[i];
        std::string t = Trim(line);
        if (t.empty()) continue;

        if (IsVersionHeaderLine(t)) continue;

        std::string body = t;
        bool isBullet = false;
        if (body.rfind("- ", 0) == 0) { isBullet = true; body = Trim(body.substr(2)); }
        else if (body.rfind("* ", 0) == 0) { isBullet = true; body = Trim(body.substr(2)); }

        if (!first) AppendRichText(hEdit, "\r\n", COLOR_TEXT_WHITE, false, 160, PFA_LEFT);

        size_t colon = body.find(':');
        if (isBullet && colon != std::string::npos && colon > 0 && colon < 60) {
            std::string label = Trim(body.substr(0, colon));
            std::string rest = Trim(body.substr(colon + 1));
            AppendRichText(hEdit, label + "\r\n", COLOR_TEXT_WHITE, true, 210, PFA_CENTER);
            if (!rest.empty()) {
                AppendRichText(hEdit, rest + "\r\n", RGB(203, 213, 225), false, 200, PFA_JUSTIFY);
            }
        } else {
            AppendRichText(hEdit, body + "\r\n", isBullet ? RGB(226, 232, 240) : RGB(226, 232, 240), isBullet ? true : false, 200, isBullet ? PFA_CENTER : PFA_JUSTIFY);
        }
        first = false;
    }

    SendMessageA(hEdit, EM_SETSEL, 0, 0);
    SendMessageA(hEdit, EM_SCROLLCARET, 0, 0);
}

struct AppSettingsDialogState {
    HWND hwnd = NULL;
    HWND hNotesEdit = NULL;
    HWND hStatusLabel = NULL;
    HWND hVersionValue = NULL;
    HWND hCreatorValue = NULL;
    HWND hCheckBtn = NULL;
    HWND hCloseBtn = NULL;
    HWND hParent = NULL;
    HFONT hNotesFont = NULL;
    HICON hAppIcon = NULL;
    bool checking = false;
    bool updateAvailable = false;
    bool doUpdateNow = false;
    COLORREF statusColor = RGB(148, 163, 184);
    AppUpdateInfo lastInfo;
};

static void ApplyDarkScrollbar(HWND hCtrl) {
    if (!hCtrl) return;
    BOOL useDark = TRUE;
    DwmSetWindowAttribute(hCtrl, DWMWA_USE_IMMERSIVE_DARK_MODE, &useDark, sizeof(useDark));
    SetWindowTheme(hCtrl, L"DarkMode_Explorer", NULL);
    SendMessageW(hCtrl, WM_THEMECHANGED, 0, 0);
    SetWindowPos(hCtrl, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);
}

static void LayoutAppSettingsDialog(AppSettingsDialogState* st) {
    if (!st || !st->hwnd) return;

    const int pad = 20;
    const int notesTop = 140;
    const int minNotesH = 120;
    const int maxNotesH = 380;
    const int gapAfterNotes = 12;
    const int statusH = 22;
    const int gapAfterStatus = 14;
    const int btnH = 34;
    const int bottomPad = 20;

    int notesH = 220;
    if (st->hNotesEdit) {
        int len = (int)SendMessageW(st->hNotesEdit, WM_GETTEXTLENGTH, 0, 0);
        if (len > 0) {
            POINTL pt = {};
            // RichEdit 2.0+: wParam = POINTL*, lParam = char index
            SendMessageW(st->hNotesEdit, EM_POSFROMCHAR, (WPARAM)&pt, (LPARAM)(len - 1));
            // Approximate last line height by asking for a char position at start of that line
            int contentH = (int)pt.y + 24; // pt.y is relative to client; add line height + padding
            // Add top internal margin
            contentH += 8;
            if (contentH < minNotesH) contentH = minNotesH;
            if (contentH > maxNotesH) contentH = maxNotesH;
            notesH = contentH;
        } else {
            notesH = minNotesH;
        }
    }

    RECT crc;
    GetClientRect(st->hwnd, &crc);
    int clientW = crc.right - crc.left;
    int contentW = clientW - pad * 2;

    int statusY = notesTop + notesH + gapAfterNotes;
    int btnY = statusY + statusH + gapAfterStatus;
    int desiredClientH = btnY + btnH + bottomPad;

    if (st->hNotesEdit) MoveWindow(st->hNotesEdit, pad, notesTop, contentW, notesH, TRUE);
    if (st->hStatusLabel) MoveWindow(st->hStatusLabel, pad, statusY, contentW, statusH, TRUE);
    if (st->hCheckBtn) MoveWindow(st->hCheckBtn, clientW - pad - 120 - 10 - 140, btnY, 140, btnH, TRUE);
    if (st->hCloseBtn) MoveWindow(st->hCloseBtn, clientW - pad - 120, btnY, 120, btnH, TRUE);

    RECT wr;
    GetWindowRect(st->hwnd, &wr);
    RECT cr2 = { 0, 0, clientW, desiredClientH };
    DWORD style = (DWORD)GetWindowLongPtrA(st->hwnd, GWL_STYLE);
    DWORD exStyle = (DWORD)GetWindowLongPtrA(st->hwnd, GWL_EXSTYLE);
    AdjustWindowRectEx(&cr2, style, FALSE, exStyle);
    int newW = cr2.right - cr2.left;
    int newH = cr2.bottom - cr2.top;
    SetWindowPos(st->hwnd, NULL, 0, 0, newW, newH, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    InvalidateRect(st->hwnd, NULL, TRUE);
}

static void StartAppSettingsCheck(AppSettingsDialogState* st) {
    if (!st || !st->hwnd || st->checking) return;
    st->checking = true;
    st->updateAvailable = false;
    EnableWindow(st->hCheckBtn, FALSE);
    SetWindowTextA(st->hCheckBtn, "Checking...");
    InvalidateRect(st->hCheckBtn, NULL, FALSE);
    st->statusColor = RGB(148, 163, 184);
    SetWindowTextA(st->hStatusLabel, "Checking for updates...");
    InvalidateRect(st->hStatusLabel, NULL, TRUE);
    StartCheck(st->hwnd, true);
}

static LRESULT CALLBACK NotesEditSubclassProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    switch (uMsg) {
    case WM_SETFOCUS:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_MOUSEACTIVATE:
    case WM_KEYDOWN:
    case WM_KEYUP: {
        LRESULT r = DefSubclassProc(hWnd, uMsg, wParam, lParam);
        HideCaret(hWnd);
        // Clear selection so it doesn't look editable
        SendMessageA(hWnd, EM_SETSEL, (WPARAM)-1, (LPARAM)-1);
        return r;
    }
    case WM_NCDESTROY:
        RemoveWindowSubclass(hWnd, NotesEditSubclassProc, uIdSubclass);
        break;
    }
    return DefSubclassProc(hWnd, uMsg, wParam, lParam);
}

static LRESULT CALLBACK AppSettingsDialogProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    AppSettingsDialogState* st = (AppSettingsDialogState*)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE: {
        auto cs = (CREATESTRUCTA*)lParam;
        SetWindowLongPtrA(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return TRUE;
    }
    case WM_CREATE: {
        st = (AppSettingsDialogState*)GetWindowLongPtrA(hwnd, GWLP_USERDATA);
        if (!st) return -1;
        st->hwnd = hwnd;
        BOOL useDark = TRUE;
        DwmSetWindowAttribute(hwnd, 20, &useDark, sizeof(useDark)); // DWMWA_USE_IMMERSIVE_DARK_MODE
        DwmSetWindowAttribute(hwnd, 19, &useDark, sizeof(useDark)); // pre-20H1 value
        COLORREF captionColor = RGB(23, 32, 51);
        COLORREF captionText = RGB(241, 245, 249);
        DwmSetWindowAttribute(hwnd, 35, &captionColor, sizeof(captionColor)); // DWMWA_CAPTION_COLOR (Win11)
        DwmSetWindowAttribute(hwnd, 36, &captionText, sizeof(captionText));   // DWMWA_TEXT_COLOR (Win11)

        HFONT hFont = g_hFontSub ? g_hFontSub : (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        HFONT hBold = g_hFontBold ? g_hFontBold : hFont;
        HFONT hTitle = g_hFontTitle ? g_hFontTitle : hBold;
        st->hNotesFont = CreateFontA(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, ANSI_CHARSET,
            OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, "Segoe UI");
        st->hAppIcon = (HICON)LoadImageA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(IDI_ICON1), IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR);
        if (!st->hAppIcon) st->hAppIcon = (HICON)LoadImageA(GetModuleHandleA(NULL), MAKEINTRESOURCEA(IDI_COMTECHTOOLS), IMAGE_ICON, 48, 48, LR_DEFAULTCOLOR);

        const int pad = 20;
        const int contentW = 508;
        const int textX = pad + 60;
        int y = 18;

        CreateWindowA("STATIC", "CSCsecure", WS_VISIBLE | WS_CHILD,
            textX, y, contentW - 60, 30, hwnd, (HMENU)30, NULL, NULL);
        y += 34;
        std::string verValue = g_appVersion.empty() ? std::string("Unknown") : ("v" + g_appVersion);
        st->hVersionValue = CreateWindowA("STATIC", verValue.c_str(), WS_VISIBLE | WS_CHILD,
            textX, y, contentW - 60, 24, hwnd, (HMENU)31, NULL, NULL);
        y += 26;
        st->hCreatorValue = CreateWindowA("STATIC", "Created by Mark Christian Vayson", WS_VISIBLE | WS_CHILD,
            textX, y, contentW - 60, 24, hwnd, (HMENU)32, NULL, NULL);
        y += 36;

        CreateWindowA("STATIC", "Release notes", WS_VISIBLE | WS_CHILD,
            pad, y, contentW, 22, hwnd, (HMENU)36, NULL, NULL);
        y += 26;

        bool hasCache = g_hasLastUpdateInfo && !g_lastUpdateInfo.notes.empty();
        std::string notes = hasCache ? g_lastUpdateInfo.notes : "Loading release notes...";
        if (hasCache) {
            st->lastInfo = g_lastUpdateInfo;
            st->updateAvailable = g_lastUpdateInfo.updateAvailable;
        }

        LoadLibraryA("msftedit.dll");
        st->hNotesEdit = CreateWindowExA(0, "RICHEDIT50W", "",
            WS_VISIBLE | WS_CHILD | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
            pad, y, contentW, 220, hwnd, (HMENU)23, NULL, NULL);
        if (st->hNotesEdit) {
            SendMessageA(st->hNotesEdit, EM_SETBKGNDCOLOR, 0, (LPARAM)COLOR_BG);
            SendMessageA(st->hNotesEdit, EM_SETEVENTMASK, 0, ENM_NONE);
            SetReleaseNotesContent(st->hNotesEdit, notes);
            SetWindowSubclass(st->hNotesEdit, NotesEditSubclassProc, 1, 0);
        }
        ApplyDarkScrollbar(st->hNotesEdit);
        y += 230;

        std::string statusText = "Checking for updates...";
        st->statusColor = RGB(148, 163, 184);
        const char* checkText = "Check for Updates";
        if (hasCache) {
            if (st->lastInfo.updateAvailable) {
                statusText = "Update available: " + st->lastInfo.latestVersion + "   |   Installed: " + st->lastInfo.currentVersion;
                st->statusColor = RGB(251, 191, 36);
                checkText = "Update Now";
            } else {
                statusText = "You're up to date";
                st->statusColor = RGB(74, 222, 128);
                checkText = "Check for Updates";
            }
        }

        st->hStatusLabel = CreateWindowA("STATIC", statusText.c_str(), WS_VISIBLE | WS_CHILD | SS_CENTER,
            pad, y, contentW, 22, hwnd, (HMENU)24, NULL, NULL);
        y += 30;

        st->hCheckBtn = CreateWindowA("BUTTON", checkText, WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            258, y, 140, 34, hwnd, (HMENU)ID_BTN_CHECK_UPDATES, NULL, NULL);
        st->hCloseBtn = CreateWindowA("BUTTON", "Close", WS_VISIBLE | WS_CHILD | BS_OWNERDRAW,
            408, y, 120, 34, hwnd, (HMENU)IDCANCEL, NULL, NULL);

        for (int id : {30,31,32,36}) {
            HWND h = GetDlgItem(hwnd, id);
            if (h) SendMessage(h, WM_SETFONT, (WPARAM)hFont, TRUE);
        }
        if (GetDlgItem(hwnd, 30)) SendMessage(GetDlgItem(hwnd, 30), WM_SETFONT, (WPARAM)hTitle, TRUE);
        if (GetDlgItem(hwnd, 31) && st->hNotesFont) SendMessage(GetDlgItem(hwnd, 31), WM_SETFONT, (WPARAM)st->hNotesFont, TRUE);
        if (GetDlgItem(hwnd, 32) && st->hNotesFont) SendMessage(GetDlgItem(hwnd, 32), WM_SETFONT, (WPARAM)st->hNotesFont, TRUE);
        if (GetDlgItem(hwnd, 36)) SendMessage(GetDlgItem(hwnd, 36), WM_SETFONT, (WPARAM)hBold, TRUE);
        // RichEdit formatting is managed by SetReleaseNotesContent; avoid WM_SETFONT resetting colors.
        if (st->hStatusLabel) SendMessage(st->hStatusLabel, WM_SETFONT, (WPARAM)hBold, TRUE);
        if (st->hCheckBtn) SendMessage(st->hCheckBtn, WM_SETFONT, (WPARAM)hBold, TRUE);
        if (st->hCloseBtn) SendMessage(st->hCloseBtn, WM_SETFONT, (WPARAM)hBold, TRUE);

        LayoutAppSettingsDialog(st);
        if (!hasCache) StartAppSettingsCheck(st);
        return 0;
    }
    case WM_CTLCOLORSTATIC: {
        HDC hdc = (HDC)wParam;
        HWND hCtl = (HWND)lParam;
        int id = hCtl ? GetDlgCtrlID(hCtl) : 0;
        if (id == 24) SetTextColor(hdc, st ? st->statusColor : RGB(148, 163, 184));
        else SetTextColor(hdc, COLOR_TEXT_WHITE);
        SetBkMode(hdc, TRANSPARENT);
        return (LRESULT)g_hBrushBg;
    }
    case WM_CTLCOLOREDIT: {
        HDC hdc = (HDC)wParam;
        SetTextColor(hdc, RGB(226, 232, 240));
        SetBkColor(hdc, COLOR_BG);
        SetBkMode(hdc, OPAQUE);
        return (LRESULT)g_hBrushBg;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc; GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, g_hBrushBg);

        if (st && st->hAppIcon) {
            DrawIconEx(hdc, 20, 16, st->hAppIcon, 48, 48, 0, NULL, DI_NORMAL);
        }

        // Divider under header
        HPEN divPen = CreatePen(PS_SOLID, 1, RGB(51, 65, 85));
        HGDIOBJ oldPen = SelectObject(hdc, divPen);
        MoveToEx(hdc, 20, 108, NULL);
        LineTo(hdc, rc.right - 20, 108);
        SelectObject(hdc, oldPen);
        DeleteObject(divPen);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_DRAWITEM: {
        LPDRAWITEMSTRUCT pdis = (LPDRAWITEMSTRUCT)lParam;
        if (!pdis) return TRUE;
        bool primary = (pdis->CtlID == ID_BTN_CHECK_UPDATES);
        bool disabled = (pdis->itemState & ODS_DISABLED) != 0;
        COLORREF bg = primary ? RGB(37, 99, 235) : RGB(45, 55, 72);
        if (pdis->itemState & ODS_SELECTED) bg = primary ? RGB(29, 78, 216) : RGB(55, 65, 81);
        if (disabled) bg = RGB(30, 41, 59);

        HBRUSH br = CreateSolidBrush(bg);
        FillRect(pdis->hDC, &pdis->rcItem, br);
        DeleteObject(br);

        HPEN pen = CreatePen(PS_SOLID, 1, disabled ? RGB(51, 65, 85) : (primary ? RGB(96, 165, 250) : RGB(71, 85, 105)));
        HGDIOBJ oldPen = SelectObject(pdis->hDC, pen);
        HGDIOBJ oldBr = SelectObject(pdis->hDC, GetStockObject(NULL_BRUSH));
        RoundRect(pdis->hDC, pdis->rcItem.left, pdis->rcItem.top, pdis->rcItem.right, pdis->rcItem.bottom, 6, 6);
        SelectObject(pdis->hDC, oldPen);
        SelectObject(pdis->hDC, oldBr);
        DeleteObject(pen);

        SetBkMode(pdis->hDC, TRANSPARENT);
        SetTextColor(pdis->hDC, disabled ? RGB(148, 163, 184) : COLOR_TEXT_WHITE);
        SelectObject(pdis->hDC, g_hFontBold ? g_hFontBold : g_hFontSub);
        char text[64] = {};
        GetWindowTextA(pdis->hwndItem, text, 63);
        DrawTextA(pdis->hDC, text, -1, &pdis->rcItem, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == IDCANCEL) {
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == ID_BTN_CHECK_UPDATES && st) {
            if (st->updateAvailable && st->lastInfo.success) {
                st->doUpdateNow = true;
                DestroyWindow(hwnd);
                return 0;
            }
            StartAppSettingsCheck(st);
            return 0;
        }
        break;
    }
    case WM_APP_UPDATE_RESULT: {
        if (!st) return 0;
        AppUpdateInfo* info = (AppUpdateInfo*)lParam;
        if (!info) return 0;
        AppUpdateInfo local = *info;
        delete info;

        st->checking = false;
        EnableWindow(st->hCheckBtn, TRUE);

        if (local.success) {
            g_lastUpdateInfo = local;
            g_hasLastUpdateInfo = true;
            st->lastInfo = local;
            st->updateAvailable = local.updateAvailable;
            if (st->hNotesEdit) SetReleaseNotesContent(st->hNotesEdit, local.notes.c_str());
        }

        if (!local.success) {
            SetWindowTextA(st->hCheckBtn, "Check for Updates");
            if (st->hNotesEdit && GetWindowTextLengthA(st->hNotesEdit) == 0) {
                SetReleaseNotesContent(st->hNotesEdit, "Release notes could not be loaded.");
            }
            st->statusColor = RGB(248, 113, 113);
            std::string msg = "Could not check for updates: " + local.error;
            SetWindowTextA(st->hStatusLabel, msg.c_str());
        } else if (local.updateAvailable) {
            SetWindowTextA(st->hCheckBtn, "Update Now");
            st->statusColor = RGB(251, 191, 36);
            std::string msg = "Update available: " + local.latestVersion + "   |   Installed: " + local.currentVersion;
            SetWindowTextA(st->hStatusLabel, msg.c_str());
        } else {
            SetWindowTextA(st->hCheckBtn, "Check for Updates");
            st->statusColor = RGB(74, 222, 128);
            SetWindowTextA(st->hStatusLabel, "You're up to date");
        }
        LayoutAppSettingsDialog(st);
        InvalidateRect(st->hStatusLabel, NULL, TRUE);
        InvalidateRect(st->hCheckBtn, NULL, FALSE);
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY: {
        if (st) {
            if (st->hNotesFont) { DeleteObject(st->hNotesFont); st->hNotesFont = NULL; }
            if (st->hAppIcon) { DestroyIcon(st->hAppIcon); st->hAppIcon = NULL; }
        }
        HWND hParent = st ? st->hParent : GetParent(hwnd);
        if (hParent) {
            EnableWindow(hParent, TRUE);
            SetForegroundWindow(hParent);
        }
        return 0;
    }
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

static void ShowAppSettingsDialogInternal(HWND hParent) {
    AppSettingsDialogState st;
    st.hParent = hParent;

    WNDCLASSA wc = {};
    wc.lpfnWndProc = AppSettingsDialogProc;
    wc.hInstance = GetModuleHandleA(NULL);
    wc.lpszClassName = "CSCsecureAppSettingsDialog";
    wc.hbrBackground = g_hBrushBg;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    RegisterClassA(&wc);

    RECT rcParent = { 0,0,800,600 };
    if (hParent) GetWindowRect(hParent, &rcParent);
    int w = 560, h = 520;
    int x = rcParent.left + ((rcParent.right - rcParent.left) - w) / 2;
    int y = rcParent.top + ((rcParent.bottom - rcParent.top) - h) / 2;

    HWND hwnd = CreateWindowExA(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, wc.lpszClassName, "App Settings",
        WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, w, h, hParent, NULL, wc.hInstance, &st);
    if (!hwnd) return;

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

    if (hParent) {
        EnableWindow(hParent, TRUE);
        SetForegroundWindow(hParent);
    }

    if (st.doUpdateNow && st.lastInfo.success) {
        PerformUpdateNow(hParent ? hParent : hwnd, st.lastInfo);
    }
}

struct AppSettingsDialogInit {
    AppSettingsDialogInit() { g_showAppSettingsDialogFn = ShowAppSettingsDialogInternal; }
};
static AppSettingsDialogInit s_appSettingsDialogInit;

} // namespace

void StartAutoUpdateCheck(HWND hwnd) {
    if (!hwnd) return;
    if (IsCheckedWithin24Hours()) return;
    StartCheck(hwnd, false);
}

void StartManualUpdateCheck(HWND hwnd) {
    if (!hwnd) return;
    StartCheck(hwnd, true);
}

void ShowAppSettingsDialog(HWND hwnd) {
    if (g_showAppSettingsDialogFn) g_showAppSettingsDialogFn(hwnd);
}

bool IsAppUpdateButton(UINT ctlId) {
    return ctlId == ID_BTN_CHECK_UPDATES;
}

bool HandleAppUpdateCommand(HWND hwnd, int wmId) {
    if (wmId == ID_BTN_CHECK_UPDATES) {
        StartManualUpdateCheck(hwnd);
        return true;
    }
    return false;
}

LRESULT HandleAppUpdateMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg != WM_APP_UPDATE_RESULT) return 0;
    bool manual = wParam != 0;
    AppUpdateInfo* info = (AppUpdateInfo*)lParam;
    if (!info) return 0;

    AppUpdateInfo local = *info;
    delete info;

    if (local.success) {
        g_lastUpdateInfo = local;
        g_hasLastUpdateInfo = true;
    }

    if (!local.success) {
        if (manual) {
            std::string m = "Could not check for updates.\r\n" + local.error;
            ShowDarkNoticeDialog(hwnd, "Update Check Failed", m.c_str());
        }
        return 0;
    }

    if (!local.updateAvailable) {
        if (manual) {
            std::string m = "CSCsecure is up to date.\r\nCurrent version: " + local.currentVersion;
            ShowDarkNoticeDialog(hwnd, "No Updates", m.c_str());
        }
        return 0;
    }

    bool doUpdate = ShowUpdateDialog(hwnd, local);
    if (doUpdate) {
        PerformUpdateNow(hwnd, local);
    }
    return 0;
}
