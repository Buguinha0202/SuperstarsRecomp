// Mods Workshop (launcher/workshop.cpp): curated GitHub JSON catalog + local .zip mod installer.
#include "launcher/workshop.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if !defined(NX_WORKSHOP_CORE_ONLY)
#include <winhttp.h>
#endif
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#if !defined(NX_WORKSHOP_CORE_ONLY)
#include <nx/runtime.h>
#include "imgui.h"
#include "launcher/update_crypto.h"
#include "overlay/overlay.h"
#include "overlay/overlay_internal.h"
#include "overlay/overlay_ui.h"
#include "platform.h"
#include "profile_image.h"
#endif

namespace fs = std::filesystem;

namespace nx::launcher::workshop {

namespace {

constexpr const char* kDefaultCatalogUrl =
    "https://raw.githubusercontent.com/Buguinha0202/SuperstarsRecomp/main/mods-catalog.json";
constexpr const char* kMetaFilename = ".workshop.json";

fs::path u8(const std::string& s) {
    return fs::path(std::u8string_view(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string str(const fs::path& p) {
    auto s = p.u8string();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

std::string to_lower(std::string s) {
    for (char& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof buf, "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(char(c));
                }
        }
    }
    return out;
}

// ---- Minimal self-contained JSON parser ----
struct JsonParser {
    const std::string& s;
    size_t pos = 0;

    void skip_ws() {
        while (pos < s.size() && std::isspace(static_cast<unsigned char>(s[pos]))) ++pos;
    }

    bool consume(char c) {
        skip_ws();
        if (pos < s.size() && s[pos] == c) {
            ++pos;
            return true;
        }
        return false;
    }

    char peek() {
        skip_ws();
        return pos < s.size() ? s[pos] : '\0';
    }

    static void append_utf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7Fu) {
            out.push_back(char(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(char(0xC0u | (cp >> 6)));
            out.push_back(char(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(char(0xE0u | (cp >> 12)));
            out.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(char(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            out.push_back(char(0xF0u | (cp >> 18)));
            out.push_back(char(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(char(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(char(0x80u | (cp & 0x3Fu)));
        }
    }

    bool parse_hex4(uint32_t& out) {
        if (pos + 4 > s.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            char c = s[pos++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= uint32_t(c - '0');
            else if (c >= 'a' && c <= 'f') out |= uint32_t(10 + (c - 'a'));
            else if (c >= 'A' && c <= 'F') out |= uint32_t(10 + (c - 'A'));
            else return false;
        }
        return true;
    }

    bool parse_string(std::string& out) {
        if (!consume('"')) return false;
        out.clear();
        while (pos < s.size()) {
            char c = s[pos++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos >= s.size()) return false;
                char e = s[pos++];
                switch (e) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        uint32_t cp = 0;
                        if (!parse_hex4(cp)) return false;
                        if (cp >= 0xD800u && cp <= 0xDBFFu && pos + 2 <= s.size() && s[pos] == '\\' && s[pos + 1] == 'u') {
                            pos += 2;
                            uint32_t low = 0;
                            if (!parse_hex4(low)) return false;
                            if (low >= 0xDC00u && low <= 0xDFFFu) {
                                cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                            }
                        }
                        append_utf8(out, cp);
                        break;
                    }
                    default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_uint64(uint64_t& out) {
        skip_ws();
        if (pos >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos]))) return false;
        uint64_t v = 0;
        while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) {
            v = v * 10 + uint64_t(s[pos++] - '0');
        }
        out = v;
        return true;
    }

    bool skip_value() {
        char c = peek();
        if (c == '"') {
            std::string dummy;
            return parse_string(dummy);
        }
        if (c == '{') {
            ++pos;
            if (consume('}')) return true;
            for (;;) {
                std::string k;
                if (!parse_string(k) || !consume(':') || !skip_value()) return false;
                if (consume('}')) return true;
                if (!consume(',')) return false;
            }
        }
        if (c == '[') {
            ++pos;
            if (consume(']')) return true;
            for (;;) {
                if (!skip_value()) return false;
                if (consume(']')) return true;
                if (!consume(',')) return false;
            }
        }
        if (s.compare(pos, 4, "true") == 0) { pos += 4; return true; }
        if (s.compare(pos, 5, "false") == 0) { pos += 5; return true; }
        if (s.compare(pos, 4, "null") == 0) { pos += 4; return true; }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            size_t start = pos;
            if (s[pos] == '-') ++pos;
            while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
            if (pos < s.size() && s[pos] == '.') {
                ++pos;
                while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
            }
            if (pos < s.size() && (s[pos] == 'e' || s[pos] == 'E')) {
                ++pos;
                if (pos < s.size() && (s[pos] == '+' || s[pos] == '-')) ++pos;
                while (pos < s.size() && std::isdigit(static_cast<unsigned char>(s[pos]))) ++pos;
            }
            return pos > start;
        }
        return false;
    }

    bool parse_mod_object(CatalogMod& m) {
        if (!consume('{')) return false;
        if (consume('}')) return true;
        for (;;) {
            std::string key;
            if (!parse_string(key) || !consume(':')) return false;
            if (key == "id") { if (!parse_string(m.id)) return false; }
            else if (key == "name") { if (!parse_string(m.name)) return false; }
            else if (key == "author") { if (!parse_string(m.author)) return false; }
            else if (key == "version") { if (!parse_string(m.version)) return false; }
            else if (key == "category") { if (!parse_string(m.category)) return false; }
            else if (key == "description") { if (!parse_string(m.description)) return false; }
            else if (key == "download_url") { if (!parse_string(m.download_url)) return false; }
            else if (key == "image_url") { if (!parse_string(m.image_url)) return false; }
            else if (key == "homepage") { if (!parse_string(m.homepage)) return false; }
            else if (key == "sha256") { if (!parse_string(m.sha256)) return false; }
            else if (key == "size_bytes") {
                if (!parse_uint64(m.size_bytes)) return false;
            } else {
                if (!skip_value()) return false;
            }
            if (consume('}')) return true;
            if (!consume(',')) return false;
        }
    }
};

// ---- Process helpers for tar extraction ----
#if defined(_WIN32)
std::wstring wide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(size_t(std::max(1, n)) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

std::wstring quote_win_arg(const std::wstring& arg) {
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            out.append(backslashes, L'\\');
            out.push_back(ch);
            backslashes = 0;
        }
    }
    out.append(backslashes * 2, L'\\');
    out.push_back(L'"');
    return out;
}

int run_wait(const std::vector<std::string>& args) {
    std::wstring cmd;
    for (const std::string& a : args) {
        if (!cmd.empty()) cmd.push_back(L' ');
        cmd += quote_win_arg(wide(a));
    }
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return int(code);
}

std::string tar_program() {
    char sys[MAX_PATH] = "C:\\Windows\\System32";
    GetSystemDirectoryA(sys, MAX_PATH);
    return std::string(sys) + "\\tar.exe";
}
#else
int run_wait(const std::vector<std::string>& args) {
    pid_t pid = fork();
    if (pid == 0) {
        std::vector<char*> argv;
        for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }
    if (pid < 0) return -1;
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

std::string tar_program() { return "tar"; }
#endif

bool find_romfs_within_depth(const fs::path& root, int max_depth, fs::path& found_out) {
    std::error_code ec;
    if (!fs::is_directory(root, ec)) return false;
    if (to_lower(str(root.filename())) == "romfs") {
        found_out = root;
        return true;
    }
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (it.depth() >= max_depth) it.disable_recursion_pending();
        if (it->is_directory(ec) && to_lower(str(it->path().filename())) == "romfs") {
            found_out = it->path();
            return true;
        }
    }
    return false;
}

bool validate_staging_tree(const fs::path& staging_dir, std::string& err) {
    std::error_code ec;
    for (auto it = fs::recursive_directory_iterator(staging_dir, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) return err = "Failed to inspect extracted archive.", false;
        if (it->is_symlink(ec)) return err = "Archive contains disallowed symbolic links.", false;
        fs::path rel = fs::relative(it->path(), staging_dir, ec);
        if (ec) return err = "Archive contains an invalid path.", false;
        for (const fs::path& part : rel) {
            if (part == "..") return err = "Archive contains a path traversal entry.", false;
        }
    }
    return true;
}

bool write_meta_file(const fs::path& mod_dir, const InstalledMeta& meta) {
    const fs::path path = mod_dir / kMetaFilename;
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f << "{\n"
      << "  \"id\": \"" << json_escape(meta.id) << "\",\n"
      << "  \"name\": \"" << json_escape(meta.name) << "\",\n"
      << "  \"author\": \"" << json_escape(meta.author) << "\",\n"
      << "  \"version\": \"" << json_escape(meta.version) << "\"\n"
      << "}\n";
    return bool(f);
}

InstalledMeta read_meta_from_dir(const fs::path& mod_dir) {
    InstalledMeta m;
    const fs::path path = mod_dir / kMetaFilename;
    std::ifstream f(path, std::ios::binary);
    if (!f) return m;
    std::ostringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();
    JsonParser p{text};
    if (!p.consume('{')) return m;
    if (p.consume('}')) return m;
    for (;;) {
        std::string key;
        if (!p.parse_string(key) || !p.consume(':')) return InstalledMeta{};
        if (key == "id") { if (!p.parse_string(m.id)) return InstalledMeta{}; }
        else if (key == "name") { if (!p.parse_string(m.name)) return InstalledMeta{}; }
        else if (key == "author") { if (!p.parse_string(m.author)) return InstalledMeta{}; }
        else if (key == "version") { if (!p.parse_string(m.version)) return InstalledMeta{}; }
        else if (!p.skip_value()) return InstalledMeta{};
        if (p.consume('}')) break;
        if (!p.consume(',')) return InstalledMeta{};
    }
    m.valid = !m.id.empty();
    return m;
}

}  // namespace

std::string sanitize_mod_id(const std::string& raw) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), 64));
    for (unsigned char c : raw) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
            c == '-') {
            out.push_back(char(c));
        } else if (c == ' ') {
            if (!out.empty() && out.back() != '-') out.push_back('-');
        }
        if (out.size() >= 64) break;
    }
    // Strip leading dots/dashes (leading '-' means disabled mod, leading '.' means hidden dir).
    while (!out.empty() && (out.front() == '-' || out.front() == '.')) out.erase(out.begin());
    while (!out.empty() && (out.back() == '-' || out.back() == '.')) out.pop_back();
    if (out.empty() || out == "." || out == "..") return {};
    return out;
}

bool parse_catalog_json(const std::string& json, std::vector<CatalogMod>& out, std::string& err) {
    out.clear();
    JsonParser p{json};
    if (!p.consume('{')) {
        err = "Invalid catalog JSON (expected object).";
        return false;
    }
    bool found_mods = false;
    if (!p.consume('}')) {
        for (;;) {
            std::string key;
            if (!p.parse_string(key) || !p.consume(':')) {
                err = "Invalid catalog JSON (expected field key).";
                return false;
            }
            if (key == "mods") {
                found_mods = true;
                if (!p.consume('[')) {
                    err = "Invalid catalog JSON ('mods' must be an array).";
                    return false;
                }
                if (!p.consume(']')) {
                    for (;;) {
                        CatalogMod m;
                        if (!p.parse_mod_object(m)) {
                            err = "Invalid catalog JSON (malformed mod entry).";
                            return false;
                        }
                        m.id = sanitize_mod_id(m.id);
                        if (!m.id.empty() && !m.name.empty() && !m.download_url.empty()) {
                            out.push_back(std::move(m));
                        }
                        if (p.consume(']')) break;
                        if (!p.consume(',')) {
                            err = "Invalid catalog JSON (expected ',' or ']').";
                            return false;
                        }
                    }
                }
            } else {
                if (!p.skip_value()) {
                    err = "Invalid catalog JSON (malformed field value).";
                    return false;
                }
            }
            if (p.consume('}')) break;
            if (!p.consume(',')) {
                err = "Invalid catalog JSON (expected ',' or '}').";
                return false;
            }
        }
    }
    if (!found_mods) {
        err = "Invalid catalog JSON (missing 'mods' array).";
        return false;
    }
    return true;
}

bool install_zip_to_mods_dir(const fs::path& zip_path, const fs::path& mods_dir, const std::string& mod_id,
                             const InstalledMeta* meta, std::string& installed_id, std::string& err) {
    installed_id.clear();
    std::error_code ec;
    if (!fs::is_regular_file(zip_path, ec)) {
        err = "Mod archive not found.";
        return false;
    }

    std::string id = sanitize_mod_id(mod_id);
    if (id.empty()) id = sanitize_mod_id(str(zip_path.stem()));
    if (id.empty()) {
        err = "Could not derive a valid mod ID from the archive name.";
        return false;
    }

    const fs::path staging_root = mods_dir / ".staging";
    const fs::path staging_dir = staging_root / u8(id);
    fs::remove_all(staging_dir, ec);
    ec.clear();
    fs::create_directories(staging_dir, ec);
    if (ec) {
        err = "Failed to create staging directory.";
        return false;
    }

    auto cleanup_staging = [&] {
        std::error_code cec;
        fs::remove_all(staging_dir, cec);
        cec.clear();
        if (fs::is_directory(staging_root, cec) && fs::is_empty(staging_root, cec)) {
            fs::remove(staging_root, cec);
        }
    };

    const int rc = run_wait({tar_program(), "-xf", str(zip_path), "-C", str(staging_dir)});
    if (rc != 0) {
        cleanup_staging();
        err = "Failed to extract .zip archive (tar exit " + std::to_string(rc) + ").";
        return false;
    }

    if (!validate_staging_tree(staging_dir, err)) {
        cleanup_staging();
        return false;
    }

    // Unwrap a single top-level wrapper folder (e.g. MyMod-1.0/contents/.../romfs) if it isn't "romfs" itself.
    fs::path source_dir = staging_dir;
    {
        std::vector<fs::directory_entry> top_entries;
        for (const auto& e : fs::directory_iterator(staging_dir, ec)) {
            if (ec) break;
            const std::string fn = str(e.path().filename());
            if (fn == "__MACOSX") continue;
            top_entries.push_back(e);
        }
        if (top_entries.size() == 1 && top_entries[0].is_directory(ec) &&
            to_lower(str(top_entries[0].path().filename())) != "romfs") {
            source_dir = top_entries[0].path();
        }
    }

    fs::path romfs_found;
    if (!find_romfs_within_depth(source_dir, 3, romfs_found)) {
        cleanup_staging();
        err = "Archive does not contain a romfs/ folder (expected within 3 levels).";
        return false;
    }

    // Preserve disabled state if the user had turned this mod off.
    const fs::path enabled_path = mods_dir / u8(id);
    const fs::path disabled_path = mods_dir / u8("-" + id);
    const bool was_disabled = fs::is_directory(disabled_path, ec) && !fs::is_directory(enabled_path, ec);
    const fs::path target_dir = was_disabled ? disabled_path : enabled_path;
    const fs::path backup_dir = staging_root / u8("old_" + id);
    fs::remove_all(backup_dir, ec);
    ec.clear();

    bool backed_up = false;
    if (fs::exists(target_dir, ec)) {
        fs::rename(target_dir, backup_dir, ec);
        if (ec) {
            cleanup_staging();
            err = "Failed to replace existing mod folder (is the game using it?).";
            return false;
        }
        backed_up = true;
    }

    fs::rename(source_dir, target_dir, ec);
    if (ec) {
        if (backed_up) {
            std::error_code rec;
            fs::rename(backup_dir, target_dir, rec);
        }
        cleanup_staging();
        err = "Failed to move installed mod into mods folder.";
        return false;
    }

    if (backed_up) {
        std::error_code bec;
        fs::remove_all(backup_dir, bec);
    }

    InstalledMeta to_write;
    if (meta) {
        to_write = *meta;
        to_write.id = id;
        if (to_write.name.empty()) to_write.name = id;
    } else {
        to_write.id = id;
        to_write.name = id;
    }
    write_meta_file(target_dir, to_write);

    cleanup_staging();
    installed_id = id;
    return true;
}

InstalledMeta read_installed_meta(const fs::path& mods_dir, const std::string& id) {
    const std::string clean = sanitize_mod_id(id);
    if (clean.empty()) return {};
    std::error_code ec;
    const fs::path en = mods_dir / u8(clean);
    if (fs::is_directory(en, ec)) return read_meta_from_dir(en);
    const fs::path dis = mods_dir / u8("-" + clean);
    if (fs::is_directory(dis, ec)) return read_meta_from_dir(dis);
    return {};
}

bool is_mod_installed(const fs::path& mods_dir, const std::string& id) {
    const std::string clean = sanitize_mod_id(id);
    if (clean.empty()) return false;
    std::error_code ec;
    return fs::is_directory(mods_dir / u8(clean), ec) || fs::is_directory(mods_dir / u8("-" + clean), ec);
}

bool remove_mod_from_dir(const fs::path& mods_dir, const std::string& id, std::string& err) {
    const std::string clean = sanitize_mod_id(id);
    if (clean.empty()) {
        err = "Invalid mod ID.";
        return false;
    }
    std::error_code ec;
    const fs::path en = mods_dir / u8(clean);
    const fs::path dis = mods_dir / u8("-" + clean);
    bool removed = false;
    if (fs::is_directory(en, ec)) {
        fs::remove_all(en, ec);
        if (ec) { err = "Failed to remove mod folder."; return false; }
        removed = true;
    }
    if (fs::is_directory(dis, ec)) {
        fs::remove_all(dis, ec);
        if (ec) { err = "Failed to remove disabled mod folder."; return false; }
        removed = true;
    }
    if (!removed) {
        err = "Mod folder not found.";
        return false;
    }
    return true;
}

#if !defined(NX_WORKSHOP_CORE_ONLY)

namespace {

bool is_loopback(const std::string& url) {
    return url.rfind("http://127.0.0.1", 0) == 0 || url.rfind("http://localhost", 0) == 0;
}

std::string catalog_url() {
    if (const char* e = std::getenv("NX_WORKSHOP_URL"); e && *e) {
        std::string u(e);
        if (u.rfind("https://", 0) == 0 || is_loopback(u)) return u;
    }
    return kDefaultCatalogUrl;
}

bool allowed_download_url(const std::string& url) {
    if (url.rfind("https://", 0) == 0) return true;
    if (is_loopback(catalog_url()) && is_loopback(url)) return true;
    return false;
}

#if defined(_WIN32)
bool http_get(const std::string& url, std::string* body, const fs::path* to, std::atomic<float>* progress,
              uint64_t expect, std::string& why) {
    std::wstring w = wide(url);
    URL_COMPONENTS uc{sizeof uc};
    wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host, uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path, uc.dwUrlPathLength = 4096;
    if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc)) {
        why = "Invalid URL.";
        return false;
    }
    HINTERNET s = WinHttpOpen(L"SuperstarsRecomp-Workshop", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (s) WinHttpSetTimeouts(s, 10000, 10000, 15000, 30000);
    HINTERNET c = s ? WinHttpConnect(s, host, uc.nPort, 0) : nullptr;
    const bool tls = uc.nScheme == INTERNET_SCHEME_HTTPS;
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         tls ? WINHTTP_FLAG_SECURE : 0)
                    : nullptr;
    DWORD status = 0, sz = sizeof status;
    bool ok = r && WinHttpSendRequest(r, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(r, nullptr) &&
              WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                  &status, &sz, WINHTTP_NO_HEADER_INDEX);
    if (!ok) {
        why = "Connection failed (error " + std::to_string(GetLastError()) + ").";
    } else if (status != 200) {
        ok = false;
        why = "Server returned HTTP " + std::to_string(status) + ".";
    }
    std::ofstream out;
    if (ok && to) {
        out.open(*to, std::ios::binary | std::ios::trunc);
        if (!out) {
            ok = false;
            why = "Cannot write temporary download file.";
        }
    }
    uint64_t got = 0;
    uint64_t total = expect;
    if (ok && r && !total) {
        DWORD cl = 0, cl_sz = sizeof cl;
        if (WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &cl, &cl_sz, WINHTTP_NO_HEADER_INDEX)) {
            total = cl;
        }
    }
    for (DWORD n = 0; ok && WinHttpQueryDataAvailable(r, &n) && n;) {
        std::string chunk(n, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(r, chunk.data(), n, &read)) {
            ok = false;
            why = "Download interrupted.";
            break;
        }
        chunk.resize(read);
        got += read;
        if (to) out.write(chunk.data(), std::streamsize(chunk.size()));
        else body->append(chunk);
        if (progress && total > 0) *progress = std::clamp(float(double(got) / double(total)), 0.0f, 1.0f);
    }
    for (HINTERNET h : {r, c, s})
        if (h) WinHttpCloseHandle(h);
    return ok;
}
#else
bool http_get(const std::string& url, std::string* body, const fs::path* to, std::atomic<float>* progress,
              uint64_t expect, std::string& why) {
    const fs::path tmp_out = to ? *to : (u8(plat::data_root()) / "mods" / ".staging" / "catalog.json");
    std::error_code ec;
    fs::create_directories(tmp_out.parent_path(), ec);
    std::atomic<bool> done{false};
    std::thread watch([&] {
        while (!done && progress && expect) {
            std::error_code e2;
            const uint64_t n = fs::exists(tmp_out, e2) ? fs::file_size(tmp_out, e2) : 0;
            *progress = std::clamp(float(double(n) / double(expect)), 0.0f, 1.0f);
            usleep(100000);
        }
    });
    const int code = run_wait({"curl", "-fsSL", "--proto", "=https,http", "--max-time", "600", "-A",
                               "SuperstarsRecomp-Workshop", "-o", str(tmp_out), url});
    done = true;
    watch.join();
    if (code != 0) {
        why = code == 127 || code < 0 ? "curl is not installed." : "Download failed (curl exit " + std::to_string(code) + ").";
        return false;
    }
    if (body) {
        std::ifstream f(tmp_out, std::ios::binary);
        if (!f) {
            why = "Failed to read downloaded catalog.";
            return false;
        }
        std::ostringstream ss;
        ss << f.rdbuf();
        *body = ss.str();
        fs::remove(tmp_out, ec);
    }
    return true;
}
#endif

bool verify_file_sha256(const fs::path& path, const std::string& expected_hex) {
    if (expected_hex.empty()) return true;
    std::string norm;
    norm.reserve(64);
    for (unsigned char c : expected_hex) {
        if (!std::isspace(c)) norm.push_back(char(std::tolower(c)));
    }
    if (norm.size() != 64) return false;
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    UcSha256 ctx;
    uc_sha256_init(&ctx);
    char buf[16384];
    while (f) {
        f.read(buf, sizeof buf);
        std::streamsize n = f.gcount();
        if (n > 0) uc_sha256_update(&ctx, buf, size_t(n));
    }
    uint8_t digest[32];
    uc_sha256_final(&ctx, digest);
    char hex[65];
    for (int i = 0; i < 32; ++i) std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
    hex[64] = '\0';
    return norm == hex;
}

std::string format_size(uint64_t bytes) {
    if (!bytes) return "";
    char buf[32];
    if (bytes >= 1024ull * 1024ull) {
        std::snprintf(buf, sizeof buf, "%.1f MB", double(bytes) / (1024.0 * 1024.0));
    } else if (bytes >= 1024ull) {
        std::snprintf(buf, sizeof buf, "%.0f KB", double(bytes) / 1024.0);
    } else {
        std::snprintf(buf, sizeof buf, "%llu B", (unsigned long long)bytes);
    }
    return buf;
}

struct ThumbTex {
    uint64_t tex_id = 0;
    int w = 0;
    int h = 0;
    bool failed = false;
};

struct WorkshopState {
    std::mutex lock;
    std::vector<CatalogMod> catalog;
    bool loaded_once = false;
    bool busy = false;
    bool is_error = false;
    std::string status;
    std::string active_mod_id;
    std::atomic<float> progress{0.0f};
    std::atomic<bool> mods_dirty{false};
    std::atomic<bool> thumbs_busy{false};
    std::unordered_map<std::string, ThumbTex> thumbs;  // UI-thread only
    std::unordered_map<std::string, bool> thumb_ready; // guarded by lock: downloaded or failed
    char search[128] = "";
    int category_idx = 0;
};

WorkshopState& state() {
    static WorkshopState s;
    return s;
}

fs::path mods_dir_path() { return u8(plat::data_root()) / "mods"; }
fs::path thumb_cache_dir() { return mods_dir_path() / ".cache"; }

fs::path thumb_file_for(const std::string& id) {
    return thumb_cache_dir() / u8(id + ".img");
}

void start_thumb_downloads(std::vector<CatalogMod> mods) {
    auto& st = state();
    bool expected = false;
    if (!st.thumbs_busy.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) return;
    std::thread([mods = std::move(mods)] {
        auto& s = state();
        std::error_code ec;
        fs::create_directories(thumb_cache_dir(), ec);
        for (const CatalogMod& m : mods) {
            if (m.id.empty() || m.image_url.empty()) continue;
            if (!allowed_download_url(m.image_url)) {
                std::lock_guard lk(s.lock);
                s.thumb_ready[m.id] = false;
                continue;
            }
            const fs::path dst = thumb_file_for(m.id);
            if (fs::is_regular_file(dst, ec) && fs::file_size(dst, ec) > 0) {
                std::lock_guard lk(s.lock);
                s.thumb_ready[m.id] = true;
                continue;
            }
            const fs::path tmp = thumb_cache_dir() / u8(m.id + ".tmp");
            std::string err;
            const bool ok = http_get(m.image_url, nullptr, &tmp, nullptr, 0, err);
            if (ok && fs::is_regular_file(tmp, ec) && fs::file_size(tmp, ec) > 0) {
                fs::remove(dst, ec);
                ec.clear();
                fs::rename(tmp, dst, ec);
                const bool moved = !ec;
                if (!moved) fs::remove(tmp, ec);
                std::lock_guard lk(s.lock);
                s.thumb_ready[m.id] = moved;
            } else {
                fs::remove(tmp, ec);
                std::lock_guard lk(s.lock);
                s.thumb_ready[m.id] = false;
            }
        }
        s.thumbs_busy.store(false, std::memory_order_release);
    }).detach();
}

void pump_thumb_uploads(const std::vector<CatalogMod>& mods) {
    auto& st = state();
    int uploaded_this_frame = 0;
    for (const CatalogMod& m : mods) {
        if (m.image_url.empty() || uploaded_this_frame >= 2) continue;
        if (st.thumbs.count(m.id)) continue;
        bool ready = false;
        bool has_status = false;
        {
            std::lock_guard lk(st.lock);
            auto it = st.thumb_ready.find(m.id);
            if (it != st.thumb_ready.end()) {
                has_status = true;
                ready = it->second;
            }
        }
        if (!has_status) {
            std::error_code ec;
            const fs::path cached = thumb_file_for(m.id);
            if (fs::is_regular_file(cached, ec) && fs::file_size(cached, ec) > 0) {
                has_status = true;
                ready = true;
            } else {
                continue;
            }
        }
        ThumbTex tex;
        if (ready) {
            int w = 0, h = 0;
            const auto rgba = profiles::decode_image_rgba(thumb_file_for(m.id), w, h);
            if (!rgba.empty() && w > 0 && h > 0) {
                tex.tex_id = overlay::vk_upload_rgba_texture(rgba.data(), w, h);
                tex.w = w;
                tex.h = h;
            } else {
                tex.failed = true;
            }
        } else {
            tex.failed = true;
        }
        st.thumbs[m.id] = tex;
        ++uploaded_this_frame;
    }
}

void draw_thumb_cover(ImDrawList* dl, const ThumbTex* tex, ImVec2 p0, ImVec2 p1, float rounding,
                      const overlay::ui::Theme& th) {
    const float fw = p1.x - p0.x;
    const float fh = p1.y - p0.y;
    dl->AddRectFilled(p0, p1, overlay::ui::fade(th.panel, 0.95f), rounding);
    if (tex && tex->tex_id && tex->w > 0 && tex->h > 0) {
        const float img_aspect = float(tex->w) / float(tex->h);
        const float box_aspect = fw / std::max(1.0f, fh);
        ImVec2 uv0{0.0f, 0.0f}, uv1{1.0f, 1.0f};
        if (img_aspect > box_aspect) {
            const float keep = box_aspect / img_aspect;
            uv0.x = (1.0f - keep) * 0.5f;
            uv1.x = 1.0f - uv0.x;
        } else {
            const float keep = img_aspect / box_aspect;
            uv0.y = (1.0f - keep) * 0.5f;
            uv1.y = 1.0f - uv0.y;
        }
        dl->AddImageRounded((ImTextureID)(uintptr_t)tex->tex_id, p0, p1, uv0, uv1, IM_COL32_WHITE, rounding);
    } else {
        const ImVec2 c{(p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f};
        dl->AddCircle(c, fw * 0.16f, overlay::ui::fade(th.text_off, 0.45f), 20, 2.0f);
        dl->AddCircleFilled(c, fw * 0.05f, overlay::ui::fade(th.accent, 0.35f), 12);
    }
    dl->AddRect(p0, p1, overlay::ui::fade(th.text_off, 0.35f), rounding, 0, 1.0f);
}

void draw_tag_pill(ImDrawList* dl, ImFont* font, float fs, ImVec2 pos, const char* text, ImU32 bg, ImU32 fg,
                   float pad_x, float pad_y, float rounding, float& out_w) {
    const ImVec2 tsz = font->CalcTextSizeA(fs, 1000.0f, 0.0f, text);
    const float w = tsz.x + pad_x * 2.0f;
    const float h = tsz.y + pad_y * 2.0f;
    dl->AddRectFilled(pos, {pos.x + w, pos.y + h}, bg, rounding);
    dl->AddText(font, fs, {pos.x + pad_x, pos.y + pad_y}, fg, text);
    out_w = w;
}

void install_catalog_mod_async(CatalogMod mod) {
    auto& st = state();
    {
        std::lock_guard lk(st.lock);
        if (st.busy) return;
        st.busy = true;
        st.is_error = false;
        st.active_mod_id = mod.id;
        st.status = "Downloading " + mod.name + "...";
        st.progress.store(0.0f, std::memory_order_relaxed);
    }
    std::thread([mod = std::move(mod)] {
        auto& s = state();
        std::string err;
        bool ok = false;
        if (!allowed_download_url(mod.download_url)) {
            err = "Blocked insecure download URL (HTTPS required).";
        } else {
            const fs::path mdir = mods_dir_path();
            const fs::path staging_root = mdir / ".staging";
            std::error_code ec;
            fs::create_directories(staging_root, ec);
            const fs::path zip_file = staging_root / u8(mod.id + ".zip");
            if (http_get(mod.download_url, nullptr, &zip_file, &s.progress, mod.size_bytes, err)) {
                if (!verify_file_sha256(zip_file, mod.sha256)) {
                    err = "Checksum mismatch (SHA-256 verification failed).";
                } else {
                    {
                        std::lock_guard lk(s.lock);
                        s.status = "Installing " + mod.name + "...";
                        s.progress.store(1.0f, std::memory_order_relaxed);
                    }
                    InstalledMeta meta{mod.id, mod.name, mod.author, mod.version, true};
                    std::string installed_id;
                    ok = install_zip_to_mods_dir(zip_file, mdir, mod.id, &meta, installed_id, err);
                }
            }
            fs::remove(zip_file, ec);
        }
        {
            std::lock_guard lk(s.lock);
            s.busy = false;
            s.active_mod_id.clear();
            s.is_error = !ok;
            s.status = ok ? ("Installed " + mod.name + ".") : err;
            s.progress.store(0.0f, std::memory_order_relaxed);
        }
        if (ok) s.mods_dirty.store(true, std::memory_order_release);
    }).detach();
}

}  // namespace

void refresh_catalog() {
    auto& st = state();
    {
        std::lock_guard lk(st.lock);
        if (st.busy) return;
        st.loaded_once = true;
        st.busy = true;
        st.is_error = false;
        st.status = "Loading workshop catalog...";
        st.progress.store(0.0f, std::memory_order_relaxed);
    }
    std::thread([] {
        auto& s = state();
        std::string body, err;
        std::vector<CatalogMod> parsed;
        const bool ok = http_get(catalog_url(), &body, nullptr, &s.progress, 0, err) &&
                        parse_catalog_json(body, parsed, err);
        {
            std::lock_guard lk(s.lock);
            s.busy = false;
            s.is_error = !ok;
            if (ok) {
                s.catalog = std::move(parsed);
                s.status = s.catalog.empty() ? "" : ("Catalog updated (" + std::to_string(s.catalog.size()) + " mods).");
                start_thumb_downloads(s.catalog);
            } else {
                if (err.find("HTTP 404") != std::string::npos) {
                    const bool pt = (overlay::menu_language() == 13);
                    s.status = pt ? "O catálogo online (mods-catalog.json) ainda não foi publicado no GitHub. "
                                    "Você já pode instalar mods locais (.zip) pela aba \"Instalados\"."
                                  : "The online catalog (mods-catalog.json) is not published on GitHub yet. "
                                    "You can install local .zip mods from the \"Installed\" tab right now.";
                } else {
                    s.status = err;
                }
            }
            s.progress.store(0.0f, std::memory_order_relaxed);
        }
    }).detach();
}

void trigger_local_zip_install(const std::string& zip_path) {
    if (zip_path.empty()) return;
    auto& st = state();
    {
        std::lock_guard lk(st.lock);
        if (st.busy) return;
        st.busy = true;
        st.is_error = false;
        st.status = "Installing mod from .zip...";
        st.progress.store(0.0f, std::memory_order_relaxed);
    }
    std::thread([zip_path] {
        auto& s = state();
        std::string installed_id, err;
        const bool ok = install_zip_to_mods_dir(u8(zip_path), mods_dir_path(), "", nullptr, installed_id, err);
        {
            std::lock_guard lk(s.lock);
            s.busy = false;
            s.is_error = !ok;
            s.status = ok ? ("Installed mod \"" + installed_id + "\".") : err;
        }
        if (ok) s.mods_dirty.store(true, std::memory_order_release);
    }).detach();
}

bool consume_mods_dirty() {
    return state().mods_dirty.exchange(false, std::memory_order_acq_rel);
}

bool remove_installed_mod(const std::string& name) {
    std::string err;
    const bool ok = remove_mod_from_dir(mods_dir_path(), name, err);
    auto& st = state();
    std::lock_guard lk(st.lock);
    st.is_error = !ok;
    st.status = ok ? ("Removed mod \"" + name + "\".") : err;
    if (ok) st.mods_dirty.store(true, std::memory_order_release);
    return ok;
}

std::string status_banner() {
    auto& st = state();
    std::lock_guard lk(st.lock);
    return st.status;
}

void release_textures() {
    auto& st = state();
    for (auto& [id, tex] : st.thumbs) {
        if (tex.tex_id) overlay::vk_free_rgba_texture(tex.tex_id);
    }
    st.thumbs.clear();
}

void draw_workshop_tab(bool& mods_dirty) {
    namespace ui = overlay::ui;
    auto& st = state();
    const bool pt = (overlay::menu_language() == 13);
    const ui::Theme& th = ui::theme();
    const float k = ImGui::GetIO().FontGlobalScale > 0.0f ? ImGui::GetIO().FontGlobalScale : 1.0f;

    bool should_auto_load = false;
    bool busy = false;
    bool is_error = false;
    std::string status;
    std::vector<CatalogMod> catalog_copy;
    {
        std::lock_guard lk(st.lock);
        if (!st.loaded_once && !st.busy) should_auto_load = true;
        busy = st.busy;
        is_error = st.is_error;
        status = st.status;
        catalog_copy = st.catalog;
    }
    if (should_auto_load) refresh_catalog();
    if (!catalog_copy.empty()) {
        pump_thumb_uploads(catalog_copy);
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImFont* body_font = ImGui::GetFont();
    const float avail_w = ImGui::GetContentRegionAvail().x;

    // ---- Steam Workshop-style horizontal category tabs with accent underline ----
    const char* categories_en[] = {"All", "Textures", "Gameplay / UI", "Audio", "Translations"};
    const char* categories_pt[] = {"Todos", "Texturas", "Gameplay / UI", "Áudio", "Traduções"};
    const char* cat_keys[] = {"", "texture", "gameplay", "audio", "translation"};
    const char** cats = pt ? categories_pt : categories_en;

    const float bar_start_x = ImGui::GetCursorScreenPos().x;
    const float bar_y = ImGui::GetCursorScreenPos().y;
    for (int i = 0; i < 5; ++i) {
        if (i > 0) ImGui::SameLine(0, 18.0f * k);
        const bool active = (st.category_idx == i);
        const char* label = cats[i];
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, IM_COL32(255, 255, 255, 18));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, IM_COL32(255, 255, 255, 28));
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(active ? th.text : th.text_dim));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {4.0f * k, 6.0f * k});
        if (ImGui::Button(label)) st.category_idx = i;
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(4);
        if (active) {
            const ImVec2 r0 = ImGui::GetItemRectMin();
            const ImVec2 r1 = ImGui::GetItemRectMax();
            dl->AddRectFilled({r0.x, r1.y - 2.0f * k}, {r1.x, r1.y + 1.0f * k}, ui::fade(th.accent), 1.5f * k);
        }
    }

    // Right-aligned search + refresh on a sleek row below or inline when wide enough
    const float right_w = 240.0f * k + 96.0f * k + 8.0f * k;
    if (avail_w >= 860.0f * k) {
        ImGui::SameLine(std::max(ImGui::GetCursorPosX() + 16.0f * k, ImGui::GetWindowContentRegionMax().x - right_w));
    } else {
        ImGui::Spacing();
    }
    ImGui::SetNextItemWidth(240.0f * k);
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * k);
    ImGui::InputTextWithHint("##ws_search", pt ? "Buscar mods..." : "Search mods...", st.search, sizeof st.search);
    ImGui::SameLine(0, 8.0f * k);
    if (busy) ImGui::BeginDisabled();
    if (ImGui::Button(pt ? "Atualizar" : "Refresh", {96.0f * k, 0})) refresh_catalog();
    if (busy) ImGui::EndDisabled();
    ImGui::PopStyleVar();

    dl->AddLine({bar_start_x, ImGui::GetCursorScreenPos().y + 2.0f * k},
                {bar_start_x + avail_w, ImGui::GetCursorScreenPos().y + 2.0f * k},
                ui::fade(th.text_off, 0.35f), 1.0f);
    ImGui::Dummy({0, 8.0f * k});

    // Status / progress feedback
    if (busy) {
        const float prog = st.progress.load(std::memory_order_relaxed);
        ImGui::ProgressBar(prog > 0.0f ? prog : -1.0f * float(ImGui::GetTime()), {-1.0f, 18.0f * k},
                           status.empty() ? nullptr : status.c_str());
        ImGui::Dummy({0, 6.0f * k});
    } else if (!status.empty() && is_error) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(th.warn));
        ImGui::TextWrapped("%s", status.c_str());
        ImGui::PopStyleColor();
        ImGui::Dummy({0, 6.0f * k});
    }

    if (catalog_copy.empty()) {
        if (!busy) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(th.text_dim));
            ImGui::TextWrapped("%s", pt
                ? "O catálogo do Workshop ainda não tem mods listados.\n"
                  "Você já pode instalar qualquer mod local em formato .zip pela aba \"Instalados\" "
                  "(ou enviando um Pull Request em mods-catalog.json no GitHub)."
                : "The curated Workshop catalog has no mods listed yet.\n"
                  "You can install any local .zip mod from the \"Installed\" tab right now "
                  "(or contribute curated mods via Pull Request to mods-catalog.json on GitHub).");
            ImGui::PopStyleColor();
        }
        return;
    }

    const std::string q = to_lower(st.search);
    const std::string cat_filter = cat_keys[std::clamp(st.category_idx, 0, 4)];
    const fs::path mdir = mods_dir_path();

    std::vector<const CatalogMod*> filtered;
    filtered.reserve(catalog_copy.size());
    for (const CatalogMod& mod : catalog_copy) {
        if (!cat_filter.empty() && to_lower(mod.category).find(cat_filter) == std::string::npos) continue;
        if (!q.empty()) {
            const std::string hay = to_lower(mod.name + " " + mod.author + " " + mod.description + " " + mod.id);
            if (hay.find(q) == std::string::npos) continue;
        }
        filtered.push_back(&mod);
    }

    if (filtered.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(th.text_dim));
        ImGui::TextUnformatted(pt ? "Nenhum mod encontrado para esse filtro." : "No mods match your filter.");
        ImGui::PopStyleColor();
        return;
    }

    // ---- Steam Workshop-style 2-column card grid ----
    const int cols = avail_w >= 760.0f * k ? 2 : 1;
    const float col_gap = 12.0f * k;
    const float row_gap = 12.0f * k;
    const float card_w = (cols == 2) ? (avail_w - col_gap) * 0.5f : avail_w;
    const float card_h = 124.0f * k;
    const float pad = 11.0f * k;
    const float thumb_sz = card_h - pad * 2.0f;  // square 102x102 * k
    const float base_fs = ImGui::GetFontSize();

    for (size_t idx = 0; idx < filtered.size(); ++idx) {
        const CatalogMod& mod = *filtered[idx];
        const int col = int(idx % size_t(cols));
        if (col > 0) ImGui::SameLine(0, col_gap);

        const bool installed = is_mod_installed(mdir, mod.id);
        const InstalledMeta meta = installed ? read_installed_meta(mdir, mod.id) : InstalledMeta{};
        const bool has_update = installed && !mod.version.empty() && meta.valid && !meta.version.empty() &&
                                meta.version != mod.version;

        auto tit = st.thumbs.find(mod.id);
        const ThumbTex* tex = (tit != st.thumbs.end()) ? &tit->second : nullptr;

        ImGui::PushID(mod.id.c_str());
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(th.card));
        ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(ui::fade(th.text_off, 0.25f)));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * k);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {pad, pad});
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);

        if (ImGui::BeginChild("card", {card_w, card_h}, ImGuiChildFlags_Border,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            ImDrawList* cdl = ImGui::GetWindowDrawList();
            const ImVec2 win_pos = ImGui::GetWindowPos();
            const ImVec2 tp0{win_pos.x + pad, win_pos.y + pad};
            const ImVec2 tp1{tp0.x + thumb_sz, tp0.y + thumb_sz};
            draw_thumb_cover(cdl, tex, tp0, tp1, 6.0f * k, th);

            const float text_x = tp1.x + 12.0f * k;
            const float right_edge = win_pos.x + card_w - pad;
            const float content_w = std::max(80.0f * k, right_edge - text_x);

            // Title (clipped cleanly if long) + author + pills on left side of card content
            const float btn_h = 28.0f * k;
            const float main_btn_w = 88.0f * k;
            const float rm_btn_w = installed ? 76.0f * k : 0.0f;
            const float btns_total_w = installed ? (main_btn_w + rm_btn_w + 6.0f * k) : main_btn_w;

            // Title
            const float title_max_w = std::max(60.0f * k, content_w - btns_total_w - 8.0f * k);
            ImVec2 title_pos{text_x, tp0.y + 1.0f * k};
            cdl->PushClipRect(title_pos, {title_pos.x + title_max_w, title_pos.y + base_fs * 1.15f}, true);
            cdl->AddText(body_font, base_fs * 0.96f, title_pos, ui::fade(th.text), mod.name.c_str());
            cdl->PopClipRect();

            // Action buttons aligned top-right
            ImGui::SetCursorScreenPos({right_edge - btns_total_w, tp0.y - 1.0f * k});
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * k);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, {6.0f * k, 3.0f * k});
            if (busy) ImGui::BeginDisabled();
            if (!installed) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(th.accent));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(th.accent2));
                if (ImGui::Button(pt ? "Instalar" : "Install", {main_btn_w, btn_h})) install_catalog_mod_async(mod);
                ImGui::PopStyleColor(2);
            } else if (has_update) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImGui::ColorConvertU32ToFloat4(th.accent));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(th.accent2));
                if (ImGui::Button(pt ? "Atualizar" : "Update", {main_btn_w, btn_h})) install_catalog_mod_async(mod);
                ImGui::PopStyleColor(2);
                ImGui::SameLine(0, 6.0f * k);
                if (ImGui::Button(pt ? "Remover" : "Remove", {rm_btn_w, btn_h})) {
                    if (remove_installed_mod(mod.id)) mods_dirty = true;
                }
            } else {
                ImGui::BeginDisabled();
                ImGui::Button(pt ? "Instalado" : "Installed", {main_btn_w, btn_h});
                ImGui::EndDisabled();
                ImGui::SameLine(0, 6.0f * k);
                if (ImGui::Button(pt ? "Remover" : "Remove", {rm_btn_w, btn_h})) {
                    if (remove_installed_mod(mod.id)) mods_dirty = true;
                }
            }
            if (busy) ImGui::EndDisabled();
            ImGui::PopStyleVar(2);

            // Author line
            const float author_y = tp0.y + base_fs * 1.18f + 2.0f * k;
            const std::string author_line = mod.author.empty()
                                                ? std::string(pt ? "Comunidade" : "Community")
                                                : ((pt ? "Por " : "By ") + mod.author);
            cdl->AddText(body_font, base_fs * 0.72f, {text_x, author_y}, ui::fade(th.text_dim), author_line.c_str());

            // Steam-style tag pills row
            const float pill_y = author_y + base_fs * 0.88f + 6.0f * k;
            const float pill_fs = base_fs * 0.66f;
            const ImU32 pill_bg = IM_COL32(55, 66, 84, 210);
            const ImU32 pill_fg = IM_COL32(205, 218, 235, 255);
            float px = text_x;
            float pw = 0.0f;
            auto add_pill = [&](const std::string& t) {
                if (t.empty()) return;
                const ImVec2 tsz = body_font->CalcTextSizeA(pill_fs, 1000.0f, 0.0f, t.c_str());
                if (px + tsz.x + 12.0f * k > right_edge) return;
                draw_tag_pill(cdl, body_font, pill_fs, {px, pill_y}, t.c_str(), pill_bg, pill_fg,
                              6.0f * k, 3.0f * k, 4.0f * k, pw);
                px += pw + 5.0f * k;
            };
            add_pill(mod.category);
            if (!mod.version.empty()) add_pill("v" + mod.version);
            add_pill(format_size(mod.size_bytes));

            // Compact description clipped to remaining card space
            const float desc_y = pill_y + pill_fs + 12.0f * k;
            if (!mod.description.empty() && desc_y < tp1.y - 4.0f * k) {
                cdl->PushClipRect({text_x, desc_y}, {right_edge, tp1.y}, true);
                cdl->AddText(body_font, base_fs * 0.70f, {text_x, desc_y}, ui::fade(th.text_dim, 0.90f),
                             mod.description.c_str(), nullptr, content_w);
                cdl->PopClipRect();
            }
        }
        const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);
        ImGui::EndChild();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(2);
        if (hovered && !mod.description.empty()) {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(mod.name.c_str());
            if (!mod.author.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(th.text_dim));
                ImGui::Text("%s%s  •  v%s", pt ? "Por " : "By ", mod.author.c_str(), mod.version.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::Spacing();
            ImGui::PushTextWrapPos(360.0f * k);
            ImGui::TextWrapped("%s", mod.description.c_str());
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
        ImGui::PopID();

        if (col == cols - 1 || idx + 1 == filtered.size()) ImGui::Dummy({0, row_gap - 4.0f * k});
    }
}

#endif  // !NX_WORKSHOP_CORE_ONLY

}  // namespace nx::launcher::workshop
