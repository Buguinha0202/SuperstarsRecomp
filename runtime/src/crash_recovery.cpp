#include "crash_recovery.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string_view>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winhttp.h>
#elif !defined(__ANDROID__)
#include <SDL3/SDL.h>
#include <fcntl.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <nx/game.h>
#include <nx/runtime.h>

#include "crash_diagnostics.h"
#include "platform.h"
#include "user_profiles.h"

namespace fs = std::filesystem;

namespace nx::crash_recovery {

namespace {

std::mutex g_mu;
std::string g_version;
std::string g_game_id;
std::string g_gpu_name = "Unknown GPU";
std::string g_gpu_driver;
std::string g_settings_summary;
std::string g_active_nro;
std::string g_fatal_msg;
bool g_lock_armed = false;

std::atomic<bool> g_crash_dialog_armed{false};
std::atomic<bool> g_crash_dialog_spawned{false};
#if defined(_WIN32)
wchar_t g_self_exe_w[4096]{};
wchar_t g_crash_cmdline_w[4200]{};
#elif !defined(__ANDROID__)
char g_self_exe[4096]{};
#endif

bool g_has_pending_crash = false;
CrashReportInfo g_pending_crash;
uint64_t g_last_backup_ns = 0;

constexpr size_t kMaxSavedReports = 10;
constexpr size_t kMaxSaveBackups = 5;
constexpr uint64_t kBackupThrottleNs = 15'000'000'000ull;  // 15 seconds
constexpr uint64_t kReportCooldownNs = 10'000'000'000ull;  // 10 seconds after a successful upload
constexpr size_t kMaxHttpResponseBytes = 65536;
constexpr size_t kMaxReportTextUploadBytes = 60000;

struct AsyncReportState {
    std::mutex mu;
    ReportSendStatus status;
    uint64_t last_sent_ns = 0;
};

AsyncReportState& async_report_state() {
    static AsyncReportState* s = new AsyncReportState();
    return *s;
}

std::string os_label() {
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#elif defined(__ANDROID__)
    return "Android";
#elif defined(__linux__)
    return "Linux";
#else
    return "Unknown OS";
#endif
}

std::string current_version_string() {
#ifdef NX_VERSION_STRING
    return std::string("v") + NX_VERSION_STRING;
#else
    return "dev";
#endif
}

std::string timestamp_compact() {
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_val{};
#if defined(_WIN32)
    localtime_s(&tm_val, &t);
#else
    localtime_r(&t, &tm_val);
#endif
    char buf[32];
    std::snprintf(buf, sizeof buf, "%04d%02d%02d_%02d%02d%02d",
                  tm_val.tm_year + 1900, tm_val.tm_mon + 1, tm_val.tm_mday,
                  tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec);
    return buf;
}

std::string format_backup_display_time(const std::string& id) {
    // Expected prefix: "backup_YYYYMMDD_HHMMSS"
    const size_t pos = id.find("backup_");
    if (pos == std::string::npos || id.size() < pos + 22) return id;
    const std::string s = id.substr(pos + 7, 15);  // YYYYMMDD_HHMMSS
    if (s[8] != '_') return id;
    return s.substr(0, 4) + "-" + s.substr(4, 2) + "-" + s.substr(6, 2) + " " +
           s.substr(9, 2) + ":" + s.substr(11, 2) + ":" + s.substr(13, 2);
}

std::string trim_cr(std::string s) {
    while (!s.empty() && (s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

std::string sanitize_single_line(std::string s) {
    for (char& ch : s) {
        if (ch == '\r' || ch == '\n') ch = ' ';
    }
    return s;
}

void replace_user_segments(std::string& line, const std::string& prefix, const std::string& replacement) {
    size_t pos = 0;
    while ((pos = line.find(prefix, pos)) != std::string::npos) {
        const size_t user_start = pos + prefix.size();
        size_t user_end = user_start;
        while (user_end < line.size() && line[user_end] != '\\' && line[user_end] != '/' &&
               !std::isspace(static_cast<unsigned char>(line[user_end])) &&
               line[user_end] != '"' && line[user_end] != '\'' && line[user_end] != ')') {
            ++user_end;
        }
        if (user_end > user_start) {
            line.replace(pos, user_end - pos, replacement);
            pos += replacement.size();
        } else {
            pos = user_start;
        }
    }
}

void replace_user_segments_ci(std::string& line, const std::string& prefix_lower, const std::string& replacement) {
    std::string lower = line;
    for (char& ch : lower) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    size_t pos = 0;
    while ((pos = lower.find(prefix_lower, pos)) != std::string::npos) {
        const size_t user_start = pos + prefix_lower.size();
        size_t user_end = user_start;
        while (user_end < line.size() && line[user_end] != '\\' && line[user_end] != '/' &&
               !std::isspace(static_cast<unsigned char>(line[user_end])) &&
               line[user_end] != '"' && line[user_end] != '\'' && line[user_end] != ')') {
            ++user_end;
        }
        if (user_end > user_start) {
            line.replace(pos, user_end - pos, replacement);
            lower.replace(pos, user_end - pos, replacement);
            pos += replacement.size();
        } else {
            pos = user_start;
        }
    }
}

std::string sanitize_text(std::string text) {
    replace_user_segments_ci(text, "c:\\users\\", "C:\\Users\\<USER>");
    replace_user_segments_ci(text, "c:/users/", "C:/Users/<USER>");
    replace_user_segments(text, "/home/", "/home/<USER>");
    replace_user_segments(text, "/Users/", "/Users/<USER>");
    return text;
}

std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string json_get_string(const std::string& json, const char* key) {
    const std::string pat = std::string("\"") + key + "\"";
    size_t p = json.find(pat);
    if (p == std::string::npos) return {};
    p = json.find(':', p + pat.size());
    if (p == std::string::npos) return {};
    p = json.find_first_not_of(" \t\r\n", p + 1);
    if (p == std::string::npos || json[p] != '"') return {};
    ++p;
    std::string out;
    while (p < json.size() && json[p] != '"') {
        if (json[p] == '\\' && p + 1 < json.size()) {
            ++p;
            switch (json[p]) {
                case 'n': out.push_back('\n'); ++p; continue;
                case 'r': out.push_back('\r'); ++p; continue;
                case 't': out.push_back('\t'); ++p; continue;
                default: break;
            }
        }
        out.push_back(json[p++]);
    }
    return out;
}

std::string truncate_utf8_safe(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
    return s.substr(0, n);
}

std::string trim_whitespace(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

#if defined(_WIN32)
bool http_post_json(const std::string& url, const std::string& json_body,
                    uint32_t& out_status, std::string& out_body, std::string& out_err) {
    out_status = 0;
    out_body.clear();
    out_err.clear();

    const int wlen = MultiByteToWideChar(CP_UTF8, 0, url.c_str(), static_cast<int>(url.size()), nullptr, 0);
    if (wlen <= 0) {
        out_err = "Invalid report endpoint URL.";
        return false;
    }
    std::wstring wurl(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, url.c_str(), static_cast<int>(url.size()), wurl.data(), wlen);

    wchar_t host[256]{};
    wchar_t path[1024]{};
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc) || host[0] == L'\0') {
        out_err = "Invalid report endpoint URL.";
        return false;
    }
    if (path[0] == L'\0') {
        path[0] = L'/';
        path[1] = L'\0';
    }
    const bool is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);

    HINTERNET ses = WinHttpOpen(L"SuperstarsRecomp/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) {
        out_err = "Failed to initialize HTTP client.";
        return false;
    }
    WinHttpSetTimeouts(ses, 5000, 5000, 10000, 10000);

    HINTERNET con = WinHttpConnect(ses, host, uc.nPort, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"POST", path, nullptr, WINHTTP_NO_REFERER,
                                             WINHTTP_DEFAULT_ACCEPT_TYPES,
                                             is_https ? WINHTTP_FLAG_SECURE : 0)
                        : nullptr;
    static constexpr wchar_t kHeaders[] =
        L"Content-Type: application/json; charset=utf-8\r\nX-Recomp-Client: SuperstarsRecomp\r\n";

    bool ok = false;
    if (req &&
        WinHttpSendRequest(req, kHeaders, static_cast<DWORD>(std::wcslen(kHeaders)),
                           const_cast<char*>(json_body.data()), static_cast<DWORD>(json_body.size()),
                           static_cast<DWORD>(json_body.size()), 0) &&
        WinHttpReceiveResponse(req, nullptr)) {
        DWORD st = 0;
        DWORD sz = sizeof(st);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
        out_status = static_cast<uint32_t>(st);
        DWORD avail = 0;
        while (out_body.size() < kMaxHttpResponseBytes && WinHttpQueryDataAvailable(req, &avail) && avail > 0) {
            const DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(kMaxHttpResponseBytes - out_body.size()));
            std::string chunk(to_read, '\0');
            DWORD read = 0;
            if (!WinHttpReadData(req, chunk.data(), to_read, &read) || read == 0) break;
            chunk.resize(read);
            out_body += chunk;
        }
        ok = out_status > 0;
    }
    if (!ok) {
        const DWORD err_code = GetLastError();
        char buf[128];
        std::snprintf(buf, sizeof buf, "Network error while contacting report server (WinHTTP %lu).",
                      static_cast<unsigned long>(err_code));
        out_err = buf;
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return ok;
}
#elif !defined(__ANDROID__)
bool http_post_json(const std::string& url, const std::string& json_body,
                    uint32_t& out_status, std::string& out_body, std::string& out_err) {
    out_status = 0;
    out_body.clear();
    out_err.clear();

    int in_pipe[2]{-1, -1};
    int out_pipe[2]{-1, -1};
    if (pipe(in_pipe) != 0) {
        out_err = "Failed to initialize HTTP pipe.";
        return false;
    }
    if (pipe(out_pipe) != 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        out_err = "Failed to initialize HTTP pipe.";
        return false;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        out_err = "Failed to launch curl for report upload.";
        return false;
    }
    if (pid == 0) {
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        const int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        const char* argv[] = {
            "curl", "-sS", "--connect-timeout", "5", "--max-time", "12",
            "-X", "POST",
            "-H", "Content-Type: application/json; charset=utf-8",
            "-H", "X-Recomp-Client: SuperstarsRecomp",
            "--data-binary", "@-",
            "-w", "\n%{http_code}",
            url.c_str(),
            nullptr,
        };
        execvp("curl", const_cast<char* const*>(argv));
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);
    size_t written = 0;
    while (written < json_body.size()) {
        const ssize_t w = write(in_pipe[1], json_body.data() + written, json_body.size() - written);
        if (w <= 0) break;
        written += static_cast<size_t>(w);
    }
    close(in_pipe[1]);
    std::string raw;
    char buf[4096];
    for (;;) {
        const ssize_t r = read(out_pipe[0], buf, sizeof buf);
        if (r <= 0) break;
        if (raw.size() < kMaxHttpResponseBytes + 32) {
            raw.append(buf, static_cast<size_t>(r));
        }
    }
    close(out_pipe[0]);
    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        out_err = "Network error while contacting report server.";
        return false;
    }
    const size_t nl = raw.rfind('\n');
    if (nl == std::string::npos) {
        out_err = "Invalid response from report server.";
        return false;
    }
    out_status = static_cast<uint32_t>(std::strtoul(raw.substr(nl + 1).c_str(), nullptr, 10));
    out_body = raw.substr(0, nl);
    if (out_status == 0) {
        out_err = "Network error while contacting report server.";
        return false;
    }
    return true;
}
#else
bool http_post_json(const std::string&, const std::string&,
                    uint32_t& out_status, std::string& out_body, std::string& out_err) {
    out_status = 0;
    out_body.clear();
    out_err = "Direct report upload is not supported on Android yet.";
    return false;
}
#endif

fs::path session_lock_path() { return plat::u8path(plat::data_root()) / "session.lock"; }
fs::path last_crash_path() { return plat::u8path(plat::data_root()) / "last_crash.txt"; }
fs::path reports_dir_path() { return plat::u8path(plat::data_root()) / "crash_reports"; }
fs::path backups_dir_path() { return plat::u8path(plat::data_root()) / "save_backups"; }

void write_session_lock_locked() {
    if (!g_lock_armed) return;
    const fs::path lock_path = session_lock_path();
    const fs::path tmp_path = plat::u8path(plat::path_utf8(lock_path) + ".tmp");
    std::error_code ec;
    fs::create_directories(lock_path.parent_path(), ec);
    {
        FILE* f = plat::fopen_utf8(plat::path_utf8(tmp_path), "wb");
        if (!f) return;
        std::string payload;
        payload += "version=" + sanitize_single_line(g_version) + "\n";
        payload += "game=" + sanitize_single_line(g_game_id) + "\n";
        payload += "gpu=" + sanitize_single_line(g_gpu_name) + "\n";
        payload += "driver=" + sanitize_single_line(g_gpu_driver) + "\n";
        payload += "settings=" + sanitize_single_line(g_settings_summary) + "\n";
        payload += "nro=" + sanitize_single_line(g_active_nro) + "\n";
        payload += "fatal=" + sanitize_single_line(g_fatal_msg) + "\n";
        std::fwrite(payload.data(), 1, payload.size(), f);
        std::fflush(f);
        std::fclose(f);
    }
    fs::remove(lock_path, ec);
    fs::rename(tmp_path, lock_path, ec);
    if (ec) {
        fs::copy_file(tmp_path, lock_path, fs::copy_options::overwrite_existing, ec);
        fs::remove(tmp_path, ec);
    }
}

struct LockData {
    std::string version;
    std::string game;
    std::string gpu;
    std::string driver;
    std::string settings;
    std::string nro;
    std::string fatal;
};

LockData read_session_lock(const fs::path& p) {
    LockData out;
    FILE* f = plat::fopen_utf8(plat::path_utf8(p), "rb");
    if (!f) return out;
    std::string content;
    char buf[1024];
    while (size_t n = std::fread(buf, 1, sizeof buf, f)) content.append(buf, n);
    std::fclose(f);

    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        line = trim_cr(line);
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        if (key == "version") out.version = val;
        else if (key == "game") out.game = val;
        else if (key == "gpu") out.gpu = val;
        else if (key == "driver") out.driver = val;
        else if (key == "settings") out.settings = val;
        else if (key == "nro") out.nro = val;
        else if (key == "fatal") out.fatal = val;
    }
    return out;
}

std::string read_settings_summary_from_ini() {
    const fs::path ini_path = plat::u8path(plat::data_root()) / "pc-settings.ini";
    FILE* f = plat::fopen_utf8(plat::path_utf8(ini_path), "rb");
    if (!f) return "";
    std::string content;
    char buf[4096];
    while (size_t n = std::fread(buf, 1, sizeof buf, f)) content.append(buf, n);
    std::fclose(f);

    int width = -1, height = -1, fs = -1, ir = -1, up = -1, aa = -1, vsync = -1, cap = -1;
    int fg = -1, aniso = -1, aspect = -1, hdr = -1, low_vram = -1, precompile = -1;
    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        line = trim_cr(line);
        const size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string k = line.substr(0, eq);
        const int v = std::atoi(line.substr(eq + 1).c_str());
        if (k == "width") width = v;
        else if (k == "height") height = v;
        else if (k == "fullscreen") fs = v ? 1 : 0;
        else if (k == "internal_resolution") ir = v;
        else if (k == "upscaler") up = v;
        else if (k == "antialiasing") aa = v;
        else if (k == "vsync") vsync = v;
        else if (k == "frame_cap") cap = v;
        else if (k == "frame_gen") fg = v ? 1 : 0;
        else if (k == "anisotropy") aniso = v;
        else if (k == "aspect_ratio") aspect = v;
        else if (k == "hdr") hdr = v ? 1 : 0;
        else if (k == "low_vram_profile") low_vram = v ? 1 : 0;
        else if (k == "shader_precompile") precompile = v ? 1 : 0;
    }
    if (width < 0 && ir < 0 && up < 0) return "";
    char out[256];
    std::snprintf(out, sizeof out,
                  "win=%dx%d fs=%d, internal_res=%d, upscaler=%d, aa=%d, vsync=%d, cap=%d, fg=%d, aniso=%d, "
                  "aspect=%d, hdr=%d, low_vram=%d, precompile=%d",
                  width > 0 ? width : 1280, height > 0 ? height : 720, fs >= 0 ? fs : 0, ir, up, aa, vsync, cap, fg,
                  aniso, aspect, hdr, low_vram, precompile);
    return out;
}

std::vector<std::string> read_log_tail(const fs::path& log_path, size_t max_lines) {
    std::vector<std::string> out;
    FILE* f = plat::fopen_utf8(plat::path_utf8(log_path), "rb");
    if (!f) return out;
    std::string content;
    char buf[4096];
    while (size_t n = std::fread(buf, 1, sizeof buf, f)) content.append(buf, n);
    std::fclose(f);

    std::deque<std::string> tail;
    std::istringstream iss(content);
    std::string line;
    while (std::getline(iss, line)) {
        line = sanitize_text(trim_cr(line));
        if (tail.size() >= max_lines) tail.pop_front();
        tail.push_back(std::move(line));
    }
    out.assign(tail.begin(), tail.end());
    return out;
}

std::string detect_reason(const std::string& fatal_from_lock, const std::vector<std::string>& tail) {
    if (!fatal_from_lock.empty()) return sanitize_text(fatal_from_lock);
    static const char* kPatterns[] = {
        "FATAL:",
        "GPU hang",
        "CRASH:",
        "Unhandled exception",
        "SIGSEGV",
        "SIGBUS",
        "SIGILL",
        "SIGFPE",
        "host exception:",
        "vkQueueSubmit",
        "descriptor pool exhausted",
    };
    for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        for (const char* pat : kPatterns) {
            if (it->find(pat) != std::string::npos) return *it;
        }
    }
    return "Unexpected termination";
}

std::vector<std::string> collapse_consecutive_duplicates(const std::vector<std::string>& lines) {
    std::vector<std::string> out;
    out.reserve(lines.size());
    for (const std::string& line : lines) {
        if (line.empty()) continue;
        if (!out.empty()) {
            const std::string& prev = out.back();
            if (prev == line) {
                out.back() += " (x2)";
                continue;
            }
            if (prev.size() > line.size() + 4 && prev.compare(0, line.size(), line) == 0 &&
                prev.compare(line.size(), 3, " (x") == 0 && prev.back() == ')') {
                const int count = std::atoi(prev.c_str() + line.size() + 3);
                if (count >= 2) {
                    out.back() = line + " (x" + std::to_string(count + 1) + ")";
                    continue;
                }
            }
        }
        out.push_back(line);
    }
    return out;
}

bool is_key_event(const std::string& line) {
    static const char* kMarkers[] = {
        "ro: loaded",
        "ro: unloading",
        "live internal resolution",
        "VSync changed",
        "swapchain",
        "FXAA",
        "SMAA",
        "upscaler",
        "nvn/temporal:",
        "nvn/dlss:",
        "nvn/framegen:",
        "descriptor pool",
        "overlay: menu",
        "stall:",
        "hang:",
        "memory:",
        "rejected",
        "failed",
        "GPU hang",
        "CRASH:",
        "FATAL:",
        "host exception",
        "VK_ERROR",
        "platform:",
    };
    for (const char* m : kMarkers) {
        if (line.find(m) != std::string::npos) return true;
    }
    return false;
}

std::vector<std::string> extract_breadcrumbs(const std::vector<std::string>& collapsed, size_t max_items) {
    std::vector<std::string> events;
    for (const std::string& line : collapsed) {
        if (is_key_event(line)) events.push_back(line);
    }
    if (events.size() > max_items) {
        events.erase(events.begin(), events.begin() + (events.size() - max_items));
    }
    return events;
}

std::string join_newest_lines(const std::vector<std::string>& lines, size_t start_idx) {
    std::string out;
    for (size_t i = start_idx; i < lines.size(); ++i) {
        out += lines[i];
        out.push_back('\n');
    }
    return out;
}

void prune_old_entries(const fs::path& dir, const std::string& prefix, bool directories, size_t keep_max) {
    std::error_code ec;
    if (!fs::exists(dir, ec)) return;
    struct Entry {
        std::string name;
        fs::path path;
    };
    std::vector<Entry> items;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) break;
        const bool is_dir = entry.is_directory(ec);
        if (directories != is_dir) continue;
        const std::string name = plat::path_utf8(entry.path().filename());
        if (name.rfind(prefix, 0) != 0) continue;
        items.push_back({name, entry.path()});
    }
    if (items.size() <= keep_max) return;
    std::sort(items.begin(), items.end(), [](const Entry& a, const Entry& b) { return a.name > b.name; });
    for (size_t i = keep_max; i < items.size(); ++i) {
        fs::remove_all(items[i].path, ec);
    }
}

CrashReportInfo build_and_save_report(bool is_crash, const std::string& version, const std::string& gpu,
                                      const std::string& driver, const std::string& nro, const std::string& reason,
                                      const std::string& settings_summary,
                                      const std::vector<std::string>& raw_tail_lines,
                                      const std::string& extra_context = {}) {
    CrashReportInfo info;
    info.is_crash = is_crash;
    info.version = version.empty() ? current_version_string() : sanitize_text(version);
    info.os = os_label();
    info.gpu = gpu.empty() ? "Unknown GPU" : sanitize_text(gpu);
    info.driver = sanitize_text(driver);
    info.active_nro = nro.empty() ? "None (Main Menu / Board)" : sanitize_text(nro);
    info.settings = sanitize_text(settings_summary);
    info.reason = reason.empty() ? (is_crash ? "Unexpected termination" : "Manual bug report") : sanitize_text(reason);

    const std::vector<std::string> collapsed_all = collapse_consecutive_duplicates(raw_tail_lines);
    const std::vector<std::string> breadcrumbs = extract_breadcrumbs(collapsed_all, 20);
    info.breadcrumbs_text = join_newest_lines(breadcrumbs, 0);
    std::vector<std::string> saved_tail;
    saved_tail.reserve(collapsed_all.size());
    for (const std::string& line : collapsed_all) {
        if (!diag::is_noisy_nvn_counter_line(line)) saved_tail.push_back(line);
    }
    if (saved_tail.size() > 200) {
        saved_tail.erase(saved_tail.begin(), saved_tail.begin() + (saved_tail.size() - 200));
    }

    const fs::path rdir = reports_dir_path();
    plat::make_dirs(plat::path_utf8(rdir));
    info.reports_dir = plat::path_utf8(rdir);

    const std::string ts = timestamp_compact();
    const std::string fname = std::string(is_crash ? "crash_" : "bug_") + ts + ".txt";
    const fs::path rpath = rdir / fname;
    info.report_filename = fname;
    info.report_path = plat::path_utf8(rpath);

    std::ostringstream file_ss;
    file_ss << (is_crash ? "SuperstarsRecomp Crash Report\n" : "SuperstarsRecomp Bug Report\n");
    file_ss << "==============================\n";
    file_ss << "Version: " << info.version << "\n";
    file_ss << "OS: " << info.os << "\n";
    file_ss << "GPU: " << info.gpu << "\n";
    if (!info.driver.empty()) file_ss << "Driver: " << info.driver << "\n";
    file_ss << "Active NRO / Minigame: " << info.active_nro << "\n";
    if (!info.settings.empty()) file_ss << "Settings: " << info.settings << "\n";
    file_ss << "Reason: " << info.reason << "\n\n";
    if (!breadcrumbs.empty()) {
        file_ss << "--- Recent Key Events (" << breadcrumbs.size() << ") ---\n";
        for (const std::string& ev : breadcrumbs) file_ss << ev << "\n";
        file_ss << "\n";
    }
    file_ss << "--- Sanitized Log Tail (" << saved_tail.size() << " lines, duplicates collapsed) ---\n";
    for (const std::string& line : saved_tail) file_ss << line << "\n";
    if (!extra_context.empty()) {
        file_ss << "\n" << extra_context;
        if (extra_context.back() != '\n') file_ss << "\n";
    }
    info.report_text = file_ss.str();

    if (FILE* f = plat::fopen_utf8(info.report_path, "wb")) {
        std::fwrite(info.report_text.data(), 1, info.report_text.size(), f);
        std::fflush(f);
        std::fclose(f);
    }
    if (is_crash) {
        if (FILE* lf = plat::fopen_utf8(plat::path_utf8(last_crash_path()), "wb")) {
            std::fwrite(info.report_text.data(), 1, info.report_text.size(), lf);
            std::fflush(lf);
            std::fclose(lf);
        }
    }
    prune_old_entries(rdir, is_crash ? "crash_" : "bug_", false, kMaxSavedReports);

    std::ostringstream hdr_md;
    hdr_md << "### " << (is_crash ? "Crash Report" : "Bug Report") << "\n";
    hdr_md << "- **Version:** " << info.version << "\n";
    hdr_md << "- **OS:** " << info.os << "\n";
    hdr_md << "- **GPU:** " << info.gpu << "\n";
    if (!info.driver.empty()) hdr_md << "- **Driver:** " << info.driver << "\n";
    hdr_md << "- **Active NRO / Minigame:** " << info.active_nro << "\n";
    if (!info.settings.empty()) hdr_md << "- **Settings:** " << info.settings << "\n";
    hdr_md << "- **Summary / Reason:** `" << info.reason << "`\n\n";

    const std::string attach_note =
        "_Full report saved locally as `" + fname + "` in `crash_reports/`._\n";

    std::ostringstream md;
    md << hdr_md.str();
    md << "### What happened?\n";
    md << "_Please describe what you were doing right before this happened._\n\n";
    if (!breadcrumbs.empty()) {
        md << "### Recent key events\n```text\n";
        for (const std::string& ev : breadcrumbs) md << ev << "\n";
        md << "```\n\n";
    }
    md << "### Log tail (last lines, sanitized)\n";
    md << "```text\n";
    const size_t md_start = saved_tail.size() > 120 ? saved_tail.size() - 120 : 0;
    for (size_t i = md_start; i < saved_tail.size(); ++i) md << saved_tail[i] << "\n";
    md << "```\n\n";
    md << attach_note;
    info.markdown_body = md.str();
    return info;
}

bool was_launcher_only_exit(const std::vector<std::string>& tail) {
    bool saw_launcher = false;
    for (const std::string& line : tail) {
        if (line.find("launcher: play") != std::string::npos ||
            line.find("entering nnMain") != std::string::npos ||
            line.find("entering nn::init::Start") != std::string::npos) {
            return false;
        }
        if (line.find("launcher: shown") != std::string::npos) saw_launcher = true;
    }
    return saw_launcher;
}

}  // namespace

void on_boot() {
    const std::string root = plat::data_root();
    plat::make_dirs(root);

    const fs::path lock_path = session_lock_path();
    std::error_code ec;
    const bool had_lock = fs::exists(lock_path, ec);
    const char* test_env = std::getenv("NX_TEST_CRASH_MODAL");
    const bool test_forced = test_env && *test_env == '1';

    if (had_lock || test_forced) {
        const LockData prev = had_lock ? read_session_lock(lock_path) : LockData{};
        if (had_lock) fs::remove(lock_path, ec);
        fs::path log_prev = plat::u8path(root) / "nx.log.prev";
        if (!fs::exists(log_prev, ec)) log_prev = plat::u8path(root) / "nx.log";
        const std::vector<std::string> tail = read_log_tail(log_prev, 600);
        const std::string reason = test_forced && !had_lock
                                       ? "Simulated crash recovery test (NX_TEST_CRASH_MODAL=1)"
                                       : detect_reason(prev.fatal, tail);
        const bool suppress_launcher_close =
            had_lock && !test_forced && reason == "Unexpected termination" && was_launcher_only_exit(tail);
        if (!suppress_launcher_close) {
            const std::string settings = !prev.settings.empty() ? prev.settings : read_settings_summary_from_ini();
            CrashReportInfo report =
                build_and_save_report(true, prev.version, prev.gpu, prev.driver, prev.nro, reason, settings, tail);
            std::lock_guard lk(g_mu);
            g_pending_crash = std::move(report);
            g_has_pending_crash = true;
        }
    }

    {
        const std::string ini_settings = read_settings_summary_from_ini();
        std::lock_guard lk(g_mu);
        g_version = current_version_string();
        g_game_id = game::kInfo.id ? game::kInfo.id : "nx";
        if (g_settings_summary.empty() && !ini_settings.empty()) g_settings_summary = ini_settings;
        g_fatal_msg.clear();
        g_lock_armed = true;
        write_session_lock_locked();
    }
    arm_crash_dialog_spawn();
}

void arm_crash_dialog_spawn() {
    const char* no_dlg = std::getenv("NX_NO_CRASH_DIALOG");
    if (no_dlg && *no_dlg == '1') {
        g_crash_dialog_armed.store(false, std::memory_order_release);
        return;
    }
#if defined(_WIN32)
    const DWORD len = GetModuleFileNameW(nullptr, g_self_exe_w, DWORD(sizeof(g_self_exe_w) / sizeof(g_self_exe_w[0])));
    if (len > 0 && len < 4000) {
        std::swprintf(g_crash_cmdline_w, sizeof(g_crash_cmdline_w) / sizeof(g_crash_cmdline_w[0]),
                      L"\"%ls\" --crash-dialog", g_self_exe_w);
        g_crash_dialog_armed.store(true, std::memory_order_release);
    }
#elif defined(__linux__) && !defined(__ANDROID__)
    const ssize_t n = ::readlink("/proc/self/exe", g_self_exe, sizeof(g_self_exe) - 1);
    if (n > 0) {
        g_self_exe[n] = '\0';
        g_crash_dialog_armed.store(true, std::memory_order_release);
    }
#elif defined(__APPLE__)
    uint32_t sz = uint32_t(sizeof(g_self_exe));
    if (_NSGetExecutablePath(g_self_exe, &sz) == 0 && g_self_exe[0] != '\0') {
        g_crash_dialog_armed.store(true, std::memory_order_release);
    }
#endif
}

void spawn_crash_dialog_now() {
    if (!g_crash_dialog_armed.load(std::memory_order_acquire)) return;
    if (g_crash_dialog_spawned.exchange(true, std::memory_order_acq_rel)) return;
#if defined(_WIN32)
    wchar_t cmd[sizeof(g_crash_cmdline_w) / sizeof(g_crash_cmdline_w[0])];
    for (size_t i = 0; i < sizeof(cmd) / sizeof(cmd[0]); ++i) {
        cmd[i] = g_crash_cmdline_w[i];
        if (cmd[i] == L'\0') break;
    }
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(g_self_exe_w, cmd, nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
#elif !defined(__ANDROID__)
    const pid_t pid = ::fork();
    if (pid == 0) {
        char arg1[] = "--crash-dialog";
        char* argv[] = {g_self_exe, arg1, nullptr};
        ::execv(g_self_exe, argv);
        ::_exit(127);
    }
#endif
}

int run_crash_dialog_process() {
    const char* headless_env = std::getenv("NX_CRASH_DIALOG_HEADLESS");
    const bool headless = headless_env && *headless_env == '1';
    if (!headless) {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
    }

    const std::string root = plat::data_root();
    plat::make_dirs(root);

    const fs::path lock_path = session_lock_path();
    std::error_code ec;
    const bool had_lock = fs::exists(lock_path, ec);
    const LockData prev = had_lock ? read_session_lock(lock_path) : LockData{};
    if (had_lock) {
        fs::remove(lock_path, ec);
        fs::remove(plat::u8path(plat::path_utf8(lock_path) + ".tmp"), ec);
    }

    fs::path log_file = plat::u8path(root) / "nx.log";
    if (!fs::exists(log_file, ec)) log_file = plat::u8path(root) / "nx.log.prev";
    const std::vector<std::string> tail = read_log_tail(log_file, 600);
    const std::string reason = detect_reason(prev.fatal, tail);
    const std::string settings = !prev.settings.empty() ? prev.settings : read_settings_summary_from_ini();
    const CrashReportInfo report =
        build_and_save_report(true, prev.version, prev.gpu, prev.driver, prev.nro, reason, settings, tail);

    if (headless) return 0;

    std::string body = "SuperstarsRecomp stopped unexpectedly.\n\n";
    body += "Reason: " + report.reason + "\n\n";
    body += "A sanitized crash report was saved to:\n";
    body += "data/last_crash.txt\n\n";
    body += "Would you like to send this sanitized report now so we can fix it?";

#if defined(_WIN32)
    auto to_wide = [](const std::string& s) -> std::wstring {
        if (s.empty()) return {};
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), nullptr, 0);
        if (n <= 0) return {};
        std::wstring out(size_t(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), int(s.size()), out.data(), n);
        return out;
    };
    const int choice = MessageBoxW(nullptr, to_wide(body).c_str(), L"SuperstarsRecomp - Crash Report",
                                   MB_YESNO | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND);
    if (choice == IDYES) {
        std::string report_id, err;
        if (submit_report_sync(report, "", report_id, err)) {
            std::string ok_msg = "Thanks! Your crash report was sent.\n\nReport ID: " + report_id;
            MessageBoxW(nullptr, to_wide(ok_msg).c_str(), L"SuperstarsRecomp - Crash Report",
                        MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
        } else {
            std::string fail_msg = "Could not send the crash report:\n" + err +
                                   "\n\nThe sanitized report is saved at data/last_crash.txt.";
            MessageBoxW(nullptr, to_wide(fail_msg).c_str(), L"SuperstarsRecomp - Crash Report",
                        MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
        }
    }
#elif !defined(__ANDROID__)
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Don't Send"},
        {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Send Crash Report"},
    };
    SDL_MessageBoxData mb{};
    mb.flags = SDL_MESSAGEBOX_ERROR;
    mb.title = "SuperstarsRecomp - Crash Report";
    mb.message = body.c_str();
    mb.numbuttons = 2;
    mb.buttons = buttons;
    int button_id = 0;
    if (SDL_ShowMessageBox(&mb, &button_id) && button_id == 1) {
        std::string report_id, err;
        if (submit_report_sync(report, "", report_id, err)) {
            std::string ok_msg = "Thanks! Your crash report was sent.\n\nReport ID: " + report_id;
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "SuperstarsRecomp - Crash Report", ok_msg.c_str(),
                                     nullptr);
        } else {
            std::string fail_msg = "Could not send the crash report:\n" + err +
                                   "\n\nThe sanitized report is saved at data/last_crash.txt.";
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_WARNING, "SuperstarsRecomp - Crash Report", fail_msg.c_str(),
                                     nullptr);
        }
    }
#endif
    return 0;
}

void on_clean_exit() {
    std::lock_guard lk(g_mu);
    g_lock_armed = false;
    std::error_code ec;
    fs::remove(session_lock_path(), ec);
    fs::remove(plat::u8path(plat::path_utf8(session_lock_path()) + ".tmp"), ec);
}

void set_gpu_name(const char* name) { set_gpu_info(name, nullptr); }

void set_gpu_info(const char* name, const char* driver) {
    std::lock_guard lk(g_mu);
    bool changed = false;
    if (name && *name && g_gpu_name != name) {
        g_gpu_name = name;
        changed = true;
    }
    if (driver && *driver && g_gpu_driver != driver) {
        g_gpu_driver = driver;
        changed = true;
    }
    if (changed) write_session_lock_locked();
}

void set_settings_summary(const std::string& summary) {
    std::lock_guard lk(g_mu);
    if (g_settings_summary == summary) return;
    g_settings_summary = summary;
    write_session_lock_locked();
}

void set_active_nro(const char* name) {
    std::string next = name ? name : "";
    std::lock_guard lk(g_mu);
    if (g_active_nro == next) return;
    g_active_nro = std::move(next);
    write_session_lock_locked();
}

void record_fatal(const char* msg) {
    if (!msg || !*msg) return;
    std::lock_guard lk(g_mu);
    g_fatal_msg = msg;
    write_session_lock_locked();
}

bool has_pending_crash() {
    std::lock_guard lk(g_mu);
    return g_has_pending_crash;
}

CrashReportInfo pending_crash_info() {
    std::lock_guard lk(g_mu);
    return g_pending_crash;
}

void dismiss_pending_crash() {
    std::lock_guard lk(g_mu);
    g_has_pending_crash = false;
}

std::string collect_previous_crash_context() {
    constexpr size_t kMaxContextLines = 120;
    constexpr size_t kMaxContextBytes = 12000;
    std::string out;
    size_t lines_used = 0;

    auto append_block = [&](const std::string& header, const std::vector<std::string>& lines) {
        if (lines.empty() || lines_used >= kMaxContextLines || out.size() >= kMaxContextBytes) return;
        std::string block = header + "\n";
        for (const std::string& line : lines) {
            if (lines_used >= kMaxContextLines) break;
            if (out.size() + block.size() + line.size() + 1 > kMaxContextBytes) break;
            block += line;
            block.push_back('\n');
            ++lines_used;
        }
        out += block;
    };

    const fs::path prev_log = plat::u8path(plat::data_root()) / "nx.log.prev";
    std::error_code ec;
    if (fs::is_regular_file(prev_log, ec) && !ec) {
        const std::vector<std::string> prev_tail = read_log_tail(prev_log, 400);
        bool has_crash = false;
        for (const std::string& line : prev_tail) {
            if (diag::line_has_crash_marker(line)) {
                has_crash = true;
                break;
            }
        }
        if (has_crash) {
            std::vector<std::string> collapsed = collapse_consecutive_duplicates(prev_tail);
            std::vector<std::string> filtered;
            filtered.reserve(collapsed.size());
            for (const std::string& line : collapsed) {
                if (!diag::is_noisy_nvn_counter_line(line)) filtered.push_back(line);
            }
            if (filtered.size() > 80) {
                filtered.erase(filtered.begin(), filtered.begin() + (filtered.size() - 80));
            }
            append_block("--- Previous Session Crash Context (nx.log.prev) ---", filtered);
        }
    }

    const fs::path rdir = reports_dir_path();
    ec.clear();
    if (fs::is_directory(rdir, ec) && !ec) {
        const auto now = fs::file_time_type::clock::now();
        fs::path newest_path;
        fs::file_time_type newest_time{};
        bool found = false;
        for (const auto& entry : fs::directory_iterator(rdir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            const std::string name = plat::path_utf8(entry.path().filename());
            if (name.rfind("crash_", 0) != 0 || name.size() < 10 || name.substr(name.size() - 4) != ".txt") continue;
            const auto wt = entry.last_write_time(ec);
            if (ec) {
                ec.clear();
                continue;
            }
            const auto age = now - wt;
            if (age > std::chrono::minutes(15)) continue;
            if (!found || wt > newest_time) {
                found = true;
                newest_time = wt;
                newest_path = entry.path();
            }
        }
        if (found) {
            std::vector<std::string> crash_lines = read_log_tail(newest_path, 60);
            std::vector<std::string> filtered;
            filtered.reserve(crash_lines.size());
            for (const std::string& line : crash_lines) {
                if (!diag::is_noisy_nvn_counter_line(line)) filtered.push_back(line);
            }
            append_block("--- Previous Session Crash Context (" + plat::path_utf8(newest_path.filename()) + ") ---",
                         filtered);
        }
    }

    return out;
}

CrashReportInfo create_bug_report(const std::string& settings_summary) {
    std::string ver, gpu, drv, nro, cached_settings;
    {
        std::lock_guard lk(g_mu);
        ver = g_version;
        gpu = g_gpu_name;
        drv = g_gpu_driver;
        nro = g_active_nro;
        cached_settings = g_settings_summary;
    }
    nx::flush_log(2000);
    const fs::path log_path = plat::u8path(plat::data_root()) / "nx.log";
    const std::vector<std::string> tail = read_log_tail(log_path, 600);
    const std::string reason = nro.empty() ? "In-game bug report" : ("Issue in " + nro);
    const std::string effective_settings =
        !settings_summary.empty() ? settings_summary
                                  : (!cached_settings.empty() ? cached_settings : read_settings_summary_from_ini());
    const std::string prev_crash = collect_previous_crash_context();
    return build_and_save_report(false, ver, gpu, drv, nro, reason, effective_settings, tail, prev_crash);
}

std::string report_endpoint_url() {
    std::string url;
    if (const char* env_url = std::getenv("NX_REPORT_ENDPOINT"); env_url && *env_url) {
        url = env_url;
    }
#ifdef NX_REPORT_ENDPOINT
    else {
        url = NX_REPORT_ENDPOINT;
    }
#endif
    url = trim_whitespace(std::move(url));
    if (url.empty()) return {};
    if (url.rfind("https://", 0) == 0 ||
        url.rfind("http://127.0.0.1", 0) == 0 ||
        url.rfind("http://localhost", 0) == 0) {
        return url;
    }
    return {};
}

void reset_send_status() {
    AsyncReportState& st = async_report_state();
    std::lock_guard lk(st.mu);
    if (st.status.state == ReportSendState::Sending) return;
    st.status.state = ReportSendState::Idle;
    st.status.report_id.clear();
    st.status.error_message.clear();
}

ReportSendStatus send_status() {
    AsyncReportState& st = async_report_state();
    std::lock_guard lk(st.mu);
    return st.status;
}

bool submit_report_sync(const CrashReportInfo& info, const std::string& user_note,
                        std::string& out_report_id, std::string& out_error) {
    out_report_id.clear();
    out_error.clear();

    const std::string url = report_endpoint_url();
    if (url.empty()) {
        out_error = "Report bridge URL not configured yet. Use 'Copy full report' or 'Show log report file'.";
        return false;
    }

    const std::string clean_note = truncate_utf8_safe(trim_whitespace(sanitize_single_line(sanitize_text(user_note))), 300);
    const std::string clean_version = info.version.empty() ? current_version_string() : sanitize_text(info.version);
    const std::string clean_os = info.os.empty() ? os_label() : sanitize_text(info.os);
    const std::string clean_gpu = info.gpu.empty() ? "Unknown GPU" : sanitize_text(info.gpu);
    const std::string clean_driver = sanitize_text(info.driver);
    const std::string clean_nro = info.active_nro.empty() ? "None (Main Menu / Board)" : sanitize_text(info.active_nro);
    const std::string clean_settings = truncate_utf8_safe(sanitize_text(info.settings), 1000);
    const std::string clean_reason =
        truncate_utf8_safe(sanitize_text(info.reason.empty() ? "Manual bug report" : info.reason), 250);
    const std::string clean_breadcrumbs = truncate_utf8_safe(sanitize_text(info.breadcrumbs_text), 1500);
    const std::string clean_filename = info.report_filename.empty()
                                           ? (info.is_crash ? "crash_report.txt" : "bug_report.txt")
                                           : info.report_filename;
    const std::string raw_report = !info.report_text.empty() ? info.report_text : info.markdown_body;
    const std::string clean_report = truncate_utf8_safe(sanitize_text(raw_report), kMaxReportTextUploadBytes);

    std::ostringstream json;
    json << "{";
    json << "\"type\":\"" << (info.is_crash ? "crash" : "bug") << "\",";
    json << "\"version\":\"" << json_escape(clean_version) << "\",";
    json << "\"os\":\"" << json_escape(clean_os) << "\",";
    json << "\"gpu\":\"" << json_escape(clean_gpu) << "\",";
    json << "\"driver\":\"" << json_escape(clean_driver) << "\",";
    json << "\"active_nro\":\"" << json_escape(clean_nro) << "\",";
    json << "\"settings\":\"" << json_escape(clean_settings) << "\",";
    json << "\"reason\":\"" << json_escape(clean_reason) << "\",";
    json << "\"user_note\":\"" << json_escape(clean_note) << "\",";
    json << "\"breadcrumbs\":\"" << json_escape(clean_breadcrumbs) << "\",";
    json << "\"report_filename\":\"" << json_escape(clean_filename) << "\",";
    json << "\"report_text\":\"" << json_escape(clean_report) << "\"";
    json << "}";

    uint32_t status = 0;
    std::string resp_body;
    std::string net_err;
    if (!http_post_json(url, json.str(), status, resp_body, net_err)) {
        out_error = net_err.empty() ? "Network error while sending report." : net_err;
        return false;
    }

    if (status >= 200 && status < 300) {
        std::string rid = json_get_string(resp_body, "report_id");
        if (rid.empty()) rid = "OK";
        out_report_id = std::move(rid);
        log("crash_recovery: uploaded report %s (%s)", out_report_id.c_str(), clean_filename.c_str());
        return true;
    }

    std::string srv_err = json_get_string(resp_body, "error");
    if (srv_err.empty()) {
        srv_err = "Report server returned HTTP " + std::to_string(status) + ".";
    }
    out_error = std::move(srv_err);
    log("crash_recovery: report upload failed (HTTP %u): %s", status, out_error.c_str());
    return false;
}

bool submit_report_async(const CrashReportInfo& info, const std::string& user_note) {
    AsyncReportState& st = async_report_state();
    const uint64_t now_ns = plat::monotonic_ns();
    {
        std::lock_guard lk(st.mu);
        if (st.status.state == ReportSendState::Sending) return false;
        if (st.status.state == ReportSendState::Sent && st.last_sent_ns != 0 && now_ns >= st.last_sent_ns &&
            (now_ns - st.last_sent_ns) < kReportCooldownNs) {
            return false;
        }
        st.status.state = ReportSendState::Sending;
        st.status.report_id.clear();
        st.status.error_message.clear();
        ++st.status.sequence;
    }

    std::thread([info, user_note, &st]() {
        std::string rid;
        std::string err;
        const bool ok = submit_report_sync(info, user_note, rid, err);
        std::lock_guard lk(st.mu);
        if (ok) {
            st.status.state = ReportSendState::Sent;
            st.status.report_id = std::move(rid);
            st.status.error_message.clear();
            st.last_sent_ns = plat::monotonic_ns();
        } else {
            st.status.state = ReportSendState::Failed;
            st.status.report_id.clear();
            st.status.error_message = std::move(err);
        }
        ++st.status.sequence;
    }).detach();
    return true;
}

void backup_current_save() {
    const uint64_t now_ns = plat::monotonic_ns();
    {
        std::lock_guard lk(g_mu);
        if (g_last_backup_ns != 0 && now_ns >= g_last_backup_ns &&
            (now_ns - g_last_backup_ns) < kBackupThrottleNs) {
            return;
        }
        g_last_backup_ns = now_ns;
    }

    const fs::path src = profiles::save_path(plat::data_root(), profiles::current());
    std::error_code ec;
    if (!fs::exists(src, ec) || !fs::is_directory(src, ec) || fs::is_empty(src, ec)) return;

    const fs::path bdir = backups_dir_path();
    plat::make_dirs(plat::path_utf8(bdir));

    const std::string ts = timestamp_compact();
    const fs::path staging = bdir / (".staging_" + ts);
    fs::path dest = bdir / ("backup_" + ts);
    if (fs::exists(dest, ec)) dest = bdir / ("backup_" + ts + "_" + std::to_string(now_ns % 1000));

    fs::remove_all(staging, ec);
    fs::create_directories(staging, ec);
    if (ec) return;

    fs::copy(src, staging, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) {
        fs::remove_all(staging, ec);
        return;
    }

    fs::rename(staging, dest, ec);
    if (ec) {
        fs::remove_all(staging, ec);
        return;
    }

    prune_old_entries(bdir, "backup_", true, kMaxSaveBackups);
}

std::vector<SaveBackupInfo> list_save_backups() {
    std::vector<SaveBackupInfo> list;
    const fs::path bdir = backups_dir_path();
    std::error_code ec;
    if (!fs::exists(bdir, ec)) return list;
    for (const auto& entry : fs::directory_iterator(bdir, ec)) {
        if (ec) break;
        if (!entry.is_directory(ec)) continue;
        const std::string id = plat::path_utf8(entry.path().filename());
        if (id.rfind("backup_", 0) != 0) continue;
        list.push_back({id, format_backup_display_time(id), plat::path_utf8(entry.path())});
    }
    std::sort(list.begin(), list.end(),
              [](const SaveBackupInfo& a, const SaveBackupInfo& b) { return a.id > b.id; });
    return list;
}

bool restore_save_backup(const std::string& backup_id, std::string& out_error) {
    out_error.clear();
    const fs::path bdir = backups_dir_path();
    const fs::path src = bdir / backup_id;
    std::error_code ec;
    if (backup_id.empty() || !fs::exists(src, ec) || !fs::is_directory(src, ec)) {
        out_error = "Backup folder not found.";
        return false;
    }

    const fs::path dst = profiles::save_path(plat::data_root(), profiles::current());
    plat::make_dirs(plat::path_utf8(bdir));
    if (fs::exists(dst, ec) && !fs::is_empty(dst, ec)) {
        const fs::path pre = bdir / "pre_restore";
        const fs::path pre_tmp = bdir / ".pre_restore_tmp";
        fs::remove_all(pre_tmp, ec);
        fs::create_directories(pre_tmp, ec);
        fs::copy(dst, pre_tmp, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
        if (!ec) {
            fs::remove_all(pre, ec);
            fs::rename(pre_tmp, pre, ec);
        } else {
            fs::remove_all(pre_tmp, ec);
        }
    }

    const fs::path restore_stage = bdir / ".restore_stage";
    fs::remove_all(restore_stage, ec);
    fs::create_directories(restore_stage, ec);
    fs::copy(src, restore_stage, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    if (ec) {
        out_error = "Failed to stage backup files.";
        fs::remove_all(restore_stage, ec);
        return false;
    }

    plat::make_dirs(plat::path_utf8(dst));
    fs::copy(restore_stage, dst, fs::copy_options::recursive | fs::copy_options::overwrite_existing, ec);
    fs::remove_all(restore_stage, ec);
    if (ec) {
        out_error = "Failed to copy backup into active save folder.";
        return false;
    }
    log("crash_recovery: restored save backup %s", backup_id.c_str());
    return true;
}

}  // namespace nx::crash_recovery
