#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include "AppUpdate.h"
#include "Theme.h"
#include "ui.h"
#include "ConfirmDialog.h"

#include <windows.h>
#include <wininet.h>
#include <urlmon.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <dwmapi.h>
#include <commctrl.h>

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

#ifndef DWMWA_USE_IMMERSIVE_DARK_MODE
#define DWMWA_USE_IMMERSIVE_DARK_MODE 20
#endif

namespace {

constexpr const char* kUpdateJsonUrl = "https://comtech.ae/tools/data/tools_data.json";
constexpr const char* kRepoKey = "markvayson/CST";
constexpr const char* kDownloadBaseUrl = "https://comtech.ae/tools/";
constexpr ULONGLONG kCheckIntervalSeconds = 24ULL * 60ULL * 60ULL;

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
        SetBkColor(hdc, RGB(23, 32, 51));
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
