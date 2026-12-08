#include "crash_recovery.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <system_error>

#include <nx/game.h>
#include <nx/runtime.h>

#include "platform.h"
#include "user_profiles.h"

namespace fs = std::filesystem;

namespace nx::crash_recovery {

namespace {

std::mutex g_mu;
std::string g_version;
std::string g_game_id;
std::string g_gpu_name = "Unknown GPU";
std::string g_active_nro;
std::string g_fatal_msg;
bool g_lock_armed = false;

bool g_has_pending_crash = false;
CrashReportInfo g_pending_crash;
uint64_t g_last_backup_ns = 0;

constexpr const char* kGithubIssuesNewUrl = "https://github.com/Buguinha0202/SuperstarsRecomp/issues/new";
constexpr size_t kMaxSavedReports = 10;
constexpr size_t kMaxSaveBackups = 5;
constexpr uint64_t kBackupThrottleNs = 15'000'000'000ull;  // 15 seconds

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

std::string url_encode(const std::string& value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 2);
    for (unsigned char c : value) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

fs::path session_lock_path() { return fs::path(plat::data_root()) / "session.lock"; }
fs::path reports_dir_path() { return fs::path(plat::data_root()) / "crash_reports"; }
fs::path backups_dir_path() { return fs::path(plat::data_root()) / "save_backups"; }

void write_session_lock_locked() {
    if (!g_lock_armed) return;
    const fs::path lock_path = session_lock_path();
    const fs::path tmp_path = fs::path(lock_path.string() + ".tmp");
    std::error_code ec;
    fs::create_directories(lock_path.parent_path(), ec);
    {
        FILE* f = plat::fopen_utf8(tmp_path.string(), "wb");
        if (!f) return;
        std::string payload;
        payload += "version=" + sanitize_single_line(g_version) + "\n";
        payload += "game=" + sanitize_single_line(g_game_id) + "\n";
        payload += "gpu=" + sanitize_single_line(g_gpu_name) + "\n";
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
    std::string nro;
    std::string fatal;
};

LockData read_session_lock(const fs::path& p) {
    LockData out;
    FILE* f = plat::fopen_utf8(p.string(), "rb");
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
        else if (key == "nro") out.nro = val;
        else if (key == "fatal") out.fatal = val;
    }
    return out;
}

std::vector<std::string> read_log_tail(const fs::path& log_path, size_t max_lines) {
    std::vector<std::string> out;
    FILE* f = plat::fopen_utf8(log_path.string(), "rb");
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
        "Unhandled exception",
        "SIGSEGV",
        "SIGBUS",
        "SIGILL",
        "SIGFPE",
        "host exception:",
        "vkQueueSubmit",
    };
    for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        for (const char* pat : kPatterns) {
            if (it->find(pat) != std::string::npos) return *it;
        }
    }
    return "Unexpected termination";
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
        const std::string name = entry.path().filename().string();
        if (name.rfind(prefix, 0) != 0) continue;
        items.push_back({name, entry.path()});
    }
    if (items.size() <= keep_max) return;
    std::sort(items.begin(), items.end(), [](const Entry& a, const Entry& b) { return a.name > b.name; });
    for (size_t i = keep_max; i < items.size(); ++i) {
        fs::remove_all(items[i].path, ec);
    }
}

std::string build_github_url(const std::string& title, const std::string& body, const std::string& attach_note) {
    const std::string base = std::string(kGithubIssuesNewUrl) + "?labels=bug&title=" + url_encode(title) + "&body=";
    constexpr size_t kMaxUrlLen = 1900;
    std::string encoded_body = url_encode(body);
    if (base.size() + encoded_body.size() <= kMaxUrlLen) return base + encoded_body;

    // Trim body cleanly by lines until URL fits comfortably in browser limits.
    std::string trimmed = body;
    while (!trimmed.empty()) {
        const size_t nl = trimmed.rfind('\n');
        if (nl == std::string::npos) {
            trimmed.clear();
            break;
        }
        trimmed.resize(nl);
        const std::string candidate = trimmed + "\n```\n\n" + attach_note;
        encoded_body = url_encode(candidate);
        if (base.size() + encoded_body.size() <= kMaxUrlLen) return base + encoded_body;
    }
    return base + url_encode(attach_note);
}

CrashReportInfo build_and_save_report(bool is_crash, const std::string& version, const std::string& gpu,
                                      const std::string& nro, const std::string& reason,
                                      const std::string& settings_summary,
                                      const std::vector<std::string>& tail_lines) {
    CrashReportInfo info;
    info.version = version.empty() ? current_version_string() : sanitize_text(version);
    info.gpu = gpu.empty() ? "Unknown GPU" : sanitize_text(gpu);
    info.active_nro = nro.empty() ? "None (Main Menu / Board)" : sanitize_text(nro);
    info.reason = reason.empty() ? (is_crash ? "Unexpected termination" : "Manual bug report") : sanitize_text(reason);

    const fs::path rdir = reports_dir_path();
    plat::make_dirs(rdir.string());
    info.reports_dir = rdir.string();

    const std::string ts = timestamp_compact();
    const std::string fname = std::string(is_crash ? "crash_" : "bug_") + ts + ".txt";
    const fs::path rpath = rdir / fname;
    info.report_path = rpath.string();

    std::ostringstream file_ss;
    file_ss << (is_crash ? "SuperstarsRecomp Crash Report\n" : "SuperstarsRecomp Bug Report\n");
    file_ss << "==============================\n";
    file_ss << "Version: " << info.version << "\n";
    file_ss << "OS: " << os_label() << "\n";
    file_ss << "GPU: " << info.gpu << "\n";
    file_ss << "Active NRO / Minigame: " << info.active_nro << "\n";
    if (!settings_summary.empty()) file_ss << "Settings: " << sanitize_text(settings_summary) << "\n";
    file_ss << "Reason: " << info.reason << "\n\n";
    file_ss << "--- Sanitized Log Tail (" << tail_lines.size() << " lines) ---\n";
    for (const std::string& line : tail_lines) file_ss << line << "\n";

    if (FILE* f = plat::fopen_utf8(info.report_path, "wb")) {
        const std::string content = file_ss.str();
        std::fwrite(content.data(), 1, content.size(), f);
        std::fflush(f);
        std::fclose(f);
    }
    prune_old_entries(rdir, is_crash ? "crash_" : "bug_", false, kMaxSavedReports);

    std::ostringstream md;
    md << "### " << (is_crash ? "Crash Report" : "Bug Report") << "\n";
    md << "- **Version:** " << info.version << "\n";
    md << "- **OS:** " << os_label() << "\n";
    md << "- **GPU:** " << info.gpu << "\n";
    md << "- **Active NRO / Minigame:** " << info.active_nro << "\n";
    if (!settings_summary.empty()) md << "- **Settings:** " << sanitize_text(settings_summary) << "\n";
    md << "- **Summary / Reason:** `" << info.reason << "`\n\n";
    md << "### What happened?\n";
    md << "_Please describe what you were doing right before this happened._\n\n";
    md << "### Log tail (last lines, sanitized)\n";
    md << "```text\n";
    const size_t md_start = tail_lines.size() > 120 ? tail_lines.size() - 120 : 0;
    for (size_t i = md_start; i < tail_lines.size(); ++i) md << tail_lines[i] << "\n";
    md << "```\n\n";
    const std::string attach_note = "_Full 200-line report saved locally as `" + fname +
                                    "` in `crash_reports/` (up to 120 lines copied to clipboard — press Ctrl+V or drag & drop the `.txt` file here)._\n";
    md << attach_note;
    info.markdown_body = md.str();

    std::string issue_title = is_crash ? "[Crash] " : "[Bug] ";
    if (!nro.empty()) {
        issue_title += nro + ": ";
    }
    std::string short_reason = info.reason;
    if (short_reason.size() > 72) short_reason = short_reason.substr(0, 69) + "...";
    issue_title += short_reason;
    info.github_url = build_github_url(issue_title, info.markdown_body, attach_note);
    return info;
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
        fs::path log_prev = fs::path(root) / "nx.log.prev";
        if (!fs::exists(log_prev, ec)) log_prev = fs::path(root) / "nx.log";
        const std::vector<std::string> tail = read_log_tail(log_prev, 200);
        const std::string reason = test_forced && !had_lock
                                       ? "Simulated crash recovery test (NX_TEST_CRASH_MODAL=1)"
                                       : detect_reason(prev.fatal, tail);
        CrashReportInfo report = build_and_save_report(true, prev.version, prev.gpu, prev.nro, reason, "", tail);
        std::lock_guard lk(g_mu);
        g_pending_crash = std::move(report);
        g_has_pending_crash = true;
    }

    {
        std::lock_guard lk(g_mu);
        g_version = current_version_string();
        g_game_id = game::kInfo.id ? game::kInfo.id : "nx";
        g_fatal_msg.clear();
        g_lock_armed = true;
        write_session_lock_locked();
    }
}

void on_clean_exit() {
    std::lock_guard lk(g_mu);
    g_lock_armed = false;
    std::error_code ec;
    fs::remove(session_lock_path(), ec);
    fs::remove(fs::path(session_lock_path().string() + ".tmp"), ec);
}

void set_gpu_name(const char* name) {
    if (!name || !*name) return;
    std::lock_guard lk(g_mu);
    if (g_gpu_name == name) return;
    g_gpu_name = name;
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

CrashReportInfo create_bug_report(const std::string& settings_summary) {
    std::string ver, gpu, nro;
    {
        std::lock_guard lk(g_mu);
        ver = g_version;
        gpu = g_gpu_name;
        nro = g_active_nro;
    }
    const fs::path log_path = fs::path(plat::data_root()) / "nx.log";
    const std::vector<std::string> tail = read_log_tail(log_path, 200);
    const std::string reason = nro.empty() ? "In-game bug report" : ("Issue in " + nro);
    return build_and_save_report(false, ver, gpu, nro, reason, settings_summary, tail);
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
    plat::make_dirs(bdir.string());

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
        const std::string id = entry.path().filename().string();
        if (id.rfind("backup_", 0) != 0) continue;
        list.push_back({id, format_backup_display_time(id), entry.path().string()});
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
    plat::make_dirs(bdir.string());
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

    plat::make_dirs(dst.string());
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
