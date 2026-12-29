#include "user_profiles.h"
#include "profile_image.h"
#include "platform.h"
#include <filesystem>
#include <string_view>
static inline std::filesystem::path nx_u8path(std::string_view s) { return nx::plat::u8path(s); }

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <random>
#include <sstream>
#include <system_error>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace nx::profiles {
namespace {
constexpr uint64_t legacy_hi = 0x4E58485553455231ull;
std::filesystem::path path(const std::filesystem::path& root) { return root / "user" / "profiles.txt"; }

bool decode_and_strip_utf8(std::string_view raw, std::string& cleaned, bool* saw_ctrl = nullptr) {
    cleaned.clear();
    if (saw_ctrl) *saw_ctrl = false;
    cleaned.reserve(raw.size());
    const size_t n = raw.size();
    size_t i = 0;
    while (i < n) {
        const auto b0 = static_cast<unsigned char>(raw[i]);
        if (b0 < 0x80u) {
            if (b0 < 0x20u || b0 == 0x7Fu) {
                if (saw_ctrl) *saw_ctrl = true;
            } else {
                cleaned.push_back(static_cast<char>(b0));
            }
            ++i;
        } else if (b0 >= 0xC2u && b0 <= 0xDFu) {
            if (i + 1 >= n) return false;
            const auto b1 = static_cast<unsigned char>(raw[i + 1]);
            if ((b1 & 0xC0u) != 0x80u) return false;
            cleaned.append(raw.substr(i, 2));
            i += 2;
        } else if (b0 >= 0xE0u && b0 <= 0xEFu) {
            if (i + 2 >= n) return false;
            const auto b1 = static_cast<unsigned char>(raw[i + 1]);
            const auto b2 = static_cast<unsigned char>(raw[i + 2]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xE0u && b1 < 0xA0u) return false;
            if (b0 == 0xEDu && b1 > 0x9Fu) return false;
            cleaned.append(raw.substr(i, 3));
            i += 3;
        } else if (b0 >= 0xF0u && b0 <= 0xF4u) {
            if (i + 3 >= n) return false;
            const auto b1 = static_cast<unsigned char>(raw[i + 1]);
            const auto b2 = static_cast<unsigned char>(raw[i + 2]);
            const auto b3 = static_cast<unsigned char>(raw[i + 3]);
            if ((b1 & 0xC0u) != 0x80u || (b2 & 0xC0u) != 0x80u || (b3 & 0xC0u) != 0x80u) return false;
            if (b0 == 0xF0u && b1 < 0x90u) return false;
            if (b0 == 0xF4u && b1 > 0x8Fu) return false;
            cleaned.append(raw.substr(i, 4));
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

void truncate_valid_utf8_and_trim(std::string& s, size_t max_bytes) {
    while (!s.empty() && s.front() == ' ') s.erase(s.begin());
    while (!s.empty() && s.back() == ' ') s.pop_back();
    if (s.size() > max_bytes) {
        size_t len = max_bytes;
        while (len > 0 && (static_cast<unsigned char>(s[len]) & 0xC0u) == 0x80u) --len;
        s.resize(len);
        while (!s.empty() && s.back() == ' ') s.pop_back();
    }
}

std::string default_profile_name() {
#if defined(_WIN32)
    for (const char* env : {"COMPUTERNAME", "USERNAME"}) {
        const std::string raw = plat::getenv_utf8(env);
        if (std::string name = sanitize_profile_name(raw); !name.empty()) return name;
    }
#else
    char host[256] = {};
    if (gethostname(host, sizeof(host) - 1) == 0) {
        host[sizeof(host) - 1] = '\0';
        if (std::string name = sanitize_profile_name(host); !name.empty()) return name;
    }
    for (const char* env : {"USER", "LOGNAME"}) {
        if (const char* v = std::getenv(env); v && *v) {
            if (std::string name = sanitize_profile_name(v); !name.empty()) return name;
        }
    }
#endif
    return effective_profile_name({});
}
}
std::string sanitize_profile_name(std::string_view raw) {
    if (raw.empty()) return {};
    std::string out;
    if (!decode_and_strip_utf8(raw, out)) return {};
    truncate_valid_utf8_and_trim(out, 31);
    return out;
}
std::string effective_profile_name(std::string_view raw) {
    std::string name = sanitize_profile_name(raw);
    return name.empty() ? std::string("Player") : name;
}
void write_profile_nickname(std::string_view raw, char* out, size_t out_size) {
    if (!out || out_size == 0) return;
    std::memset(out, 0, out_size);
    if (out_size == 1) return;
    std::string name = effective_profile_name(raw);
    const size_t max_bytes = out_size - 1;
    if (max_bytes < 31 && name.size() > max_bytes) {
        truncate_valid_utf8_and_trim(name, max_bytes);
        if (name.empty()) {
            static constexpr std::string_view kFallback = "Player";
            name = std::string(kFallback.substr(0, std::min(max_bytes, kFallback.size())));
        }
    }
    std::memcpy(out, name.data(), name.size());
}
const User& current() {
    static User selected = [] {
        const Database db = load(nx_u8path(plat::data_root()));
        return db.users[db.selected];
    }();
    return selected;
}
bool rename_current(const std::filesystem::path& root, const std::string& new_name) {
    if (new_name.empty() || new_name.size() > 31) return false;
    std::string cleaned;
    bool has_ctrl = false;
    if (!decode_and_strip_utf8(new_name, cleaned, &has_ctrl) || has_ctrl) return false;
    truncate_valid_utf8_and_trim(cleaned, 31);
    if (cleaned.empty()) return false;
    Database db = load(root);
    if (!db.valid || db.users.empty() || db.selected >= db.users.size()) return false;
    db.users[db.selected].name = cleaned;
    if (!save(root, db)) return false;
    const_cast<User&>(current()).name = cleaned;
    return true;
}
Database load(const std::filesystem::path& root) {
    Database db;
    std::ifstream f(path(root));
    if (!f) {
        std::error_code ec;
        db.valid = !std::filesystem::exists(path(root), ec) && !ec;
        if (db.valid) {
            std::error_code sec;
            const bool has_legacy_save = !root.empty() && std::filesystem::exists(root / "user" / "save", sec) && !sec;
            const std::string name = default_profile_name();
            if (has_legacy_save) {
                db.users[0].name = name;
            } else {
                db.users[0] = make_user(Database{{}, 0, true}, name);
            }
            if (!root.empty()) save(root, db);
        }
        return db;
    }
    auto invalid = [&] { db.valid = false; return db; };
    std::string magic;
    size_t selected = 0, count = 0;
    if (!(f >> magic >> selected >> count) || magic != "SUPERWONDERS_PROFILES_1" || count == 0 || count > 8)
        return invalid();
    std::vector<User> users;
    for (size_t i = 0; i < count; ++i) {
        User u;
        if (!(f >> std::hex >> u.hi >> u.lo >> std::dec >> std::quoted(u.name) >> std::quoted(u.icon)) ||
            (!u.hi && !u.lo) || u.icon.size() > 4096)
            return invalid();
        u.name = effective_profile_name(u.name);
        for (const auto& old : users) if (old.lo == u.lo && old.hi == u.hi) return invalid();
        users.push_back(std::move(u));
    }
    db.users = std::move(users);
    db.selected = selected < db.users.size() ? selected : 0;
    return db;
}
bool save(const std::filesystem::path& root, const Database& db) {
    if (!db.valid || db.users.empty() || db.users.size() > 8 || db.selected >= db.users.size()) return false;
    std::error_code ec;
    std::filesystem::create_directories(path(root).parent_path(), ec);
    if (ec) return false;
    auto tmp = path(root); tmp += ".tmp";
    {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) return false;
        f << "SUPERWONDERS_PROFILES_1 " << db.selected << ' ' << db.users.size() << '\n';
        for (const User& u : db.users)
            f << std::hex << u.hi << ' ' << u.lo << std::dec << ' ' << std::quoted(u.name) << ' ' << std::quoted(u.icon) << '\n';
        f.flush();
        if (!f) return false;
    }
#if defined(_WIN32)
    // Windows rename cannot replace an existing file. Keep the original until replacement succeeds.
    auto backup = path(root); backup += ".bak";
    std::filesystem::remove(backup, ec); ec.clear();
    if (std::filesystem::exists(path(root))) {
        std::filesystem::rename(path(root), backup, ec);
        if (ec) return false;
    }
    std::filesystem::rename(tmp, path(root), ec);
    if (ec) { std::error_code ignored; std::filesystem::rename(backup, path(root), ignored); return false; }
    std::filesystem::remove(backup, ec);
    return true;
#else
    std::filesystem::rename(tmp, path(root), ec);
    return !ec;
#endif
}
bool valid_icon(const std::vector<uint8_t>& image) {
    if (image.size() < 4 || image.size() > 0x20000 || image[0] != 0xff || image[1] != 0xd8) return false;
    size_t i = 2;
    while (i + 3 < image.size()) {
        if (image[i++] != 0xff) return false;
        while (i < image.size() && image[i] == 0xff) ++i;
        if (i >= image.size()) return false;
        const uint8_t marker = image[i++];
        if (marker == 0xd9 || marker == 0xda) return false;
        if (marker == 0x01 || (marker >= 0xd0 && marker <= 0xd7)) continue;
        if (i + 1 >= image.size()) return false;
        const size_t len = (size_t(image[i]) << 8) | image[i + 1];
        if (len < 2 || len > image.size() - i) return false;
        if ((marker >= 0xc0 && marker <= 0xc3) || (marker >= 0xc5 && marker <= 0xc7) ||
            (marker >= 0xc9 && marker <= 0xcb) || (marker >= 0xcd && marker <= 0xcf)) {
            if (len < 8) return false;
            const int height = (int(image[i + 3]) << 8) | image[i + 4];
            const int width = (int(image[i + 5]) << 8) | image[i + 6];
            return width == 256 && height == 256;
        }
        i += len;
    }
    return false;
}
User make_user(const Database& db, const std::string& name) {
    std::random_device rng;
    User u;
    u.name = name;
    do {
        u.lo = (uint64_t(rng()) << 32) | rng();
        u.hi = (uint64_t(rng()) << 32) | rng();
    } while ((!u.lo && !u.hi) || (u.lo == 1 && u.hi == legacy_hi) ||
             std::any_of(db.users.begin(), db.users.end(), [&](const User& old) {
        return old.lo == u.lo && old.hi == u.hi;
    }));
    return u;
}
std::filesystem::path save_path(const std::filesystem::path& root, const User& user) {
    if (user.lo == 1 && user.hi == legacy_hi) return root / "user" / "save";
    char uid[33];
    std::snprintf(uid, sizeof uid, "%016llx%016llx", (unsigned long long)user.hi, (unsigned long long)user.lo);
    return root / "user" / "profiles" / uid / "save";
}
static bool copy_save_dir(const std::filesystem::path& from, const std::filesystem::path& to,
                          std::filesystem::path& backup, std::string& error) {
    namespace fs = std::filesystem;
    backup.clear(); error.clear();
    std::error_code ec;
    if (fs::is_symlink(fs::symlink_status(from, ec)) || ec || !fs::is_directory(from, ec) || ec) {
        error = "The source save directory is not accessible."; return false;
    }
    // Refuse links and special files so copies cannot escape their directories.
    for (fs::recursive_directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
        const auto status = it->symlink_status(ec);
        if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status))) {
            error = "The source save contains an unsupported file or link."; return false;
        }
    }
    if (ec) { error = "Could not read the source save."; return false; }
    fs::create_directories(to.parent_path(), ec);
    if (ec) { error = "Could not prepare the destination directory."; return false; }
    const auto status = fs::symlink_status(to, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) { error = "Could not inspect the destination."; return false; }
    const bool exists = fs::exists(status);
    if (exists && (!fs::is_directory(status) || fs::is_symlink(status))) {
        error = "The destination is not a normal save directory."; return false;
    }
    ec.clear();
    fs::path stage;
    for (unsigned i = 0; i < 10000; ++i) {
        stage = to.parent_path() / ("save.copy-staging-" + std::to_string(i));
        if (fs::create_directory(stage, ec)) break;
        if (ec) { error = "Could not create the staging directory."; return false; }
        stage.clear();
    }
    if (stage.empty()) { error = "No staging directory is available."; return false; }
    fs::copy(from, stage, fs::copy_options::recursive, ec);
    if (ec) { std::error_code ignored; fs::remove_all(stage, ignored); error = "Could not copy the source save."; return false; }
    if (exists) {
        for (unsigned i = 0; i < 10000; ++i) {
            backup = to.parent_path() / ("save.backup-" + std::to_string(i));
            if (!fs::exists(backup, ec) && !ec) break;
            if (ec) break;
            backup.clear();
        }
        if (ec || backup.empty()) { std::error_code ignored; fs::remove_all(stage, ignored); error = "Could not reserve a backup name."; return false; }
        fs::rename(to, backup, ec);
        if (ec) { std::error_code ignored; fs::remove_all(stage, ignored); backup.clear(); error = "Could not back up the destination save."; return false; }
    }
    fs::rename(stage, to, ec);
    if (ec) {
        std::error_code ignored;
        if (exists) {
            fs::rename(backup, to, ignored);
            if (ignored) { error = "Copy failed; the original save remains at " + plat::path_utf8(backup); return false; }
            backup.clear();
        }
        fs::remove_all(stage, ignored);
        error = "Could not install the copied save."; return false;
    }
    return true;
}

bool copy_save(const std::filesystem::path& root, const User& source, const User& destination,
               std::filesystem::path& backup, std::string& error) {
    if (source.lo == destination.lo && source.hi == destination.hi) {
        backup.clear();
        error = "Choose two different profiles.";
        return false;
    }
    return copy_save_dir(save_path(root, source), save_path(root, destination), backup, error);
}

bool import_save(const std::filesystem::path& root, const std::filesystem::path& source_dir,
                 const User& destination, std::filesystem::path& backup, std::string& error) {
    namespace fs = std::filesystem;
    backup.clear(); error.clear();
#if defined(NX_GAME_NAME)
    const bool mps = std::strcmp(NX_GAME_NAME, "mps") == 0;
#else
    const bool mps = false;
#endif
    auto has_sav = [mps](const fs::path& dir) {
        std::error_code ec;
        if (!fs::is_directory(dir, ec) || ec) return false;
        if (mps && fs::is_regular_file(dir / "hs_save_data", ec) && !ec) return true;
        for (const auto& entry : fs::directory_iterator(dir, ec)) {
            if (!ec && entry.is_regular_file(ec) && entry.path().extension() == ".sav") return true;
        }
        return false;
    };
    fs::path from = source_dir;
    if (!has_sav(from)) {
        if (has_sav(source_dir / "0")) from = source_dir / "0";
        else {
            error = mps ? "Selected folder does not contain a Mario Party Superstars save (hs_save_data)."
                        : "Selected folder does not contain Wonder save files (*.sav).";
            return false;
        }
    }
    return copy_save_dir(from, save_path(root, destination), backup, error);
}

std::vector<EmulatorSave> detect_emulator_saves() {
    namespace fs = std::filesystem;
    std::vector<EmulatorSave> out;
    std::error_code ec;
#if defined(NX_GAME_NAME)
    const bool mps = std::strcmp(NX_GAME_NAME, "mps") == 0;
#else
    const bool mps = false;
#endif

    auto is_game_save = [mps](const fs::path& dir) {
        std::error_code lec;
        if (!fs::is_directory(dir, lec) || lec) return false;
        if (mps) return fs::is_regular_file(dir / "hs_save_data", lec) && !lec;
        return fs::is_regular_file(dir / "game_data.sav", lec) && !lec &&
               fs::is_regular_file(dir / "game_account.sav", lec) && !lec;
    };
    auto add_unique = [&](std::string label, const fs::path& p) {
        const fs::path norm = p.lexically_normal();
        for (const auto& existing : out) {
            if (existing.path == norm) return;
        }
        out.push_back({std::move(label), norm});
    };
    auto short_id = [](const std::string& id) {
        if (id.size() <= 8) return id;
        return id.substr(0, 4) + "..." + id.substr(id.size() - 4);
    };

    struct NamedRoot {
        const char* label;
        fs::path path;
    };
    std::vector<NamedRoot> yuzu_roots;
    std::vector<NamedRoot> ryu_roots;
#ifdef _WIN32
    if (std::string appdata = plat::getenv_utf8("APPDATA"); !appdata.empty()) {
        const fs::path base = plat::u8path(appdata);
        yuzu_roots.push_back({"Eden", base / "eden" / "nand" / "user" / "save"});
        yuzu_roots.push_back({"Yuzu", base / "yuzu" / "nand" / "user" / "save"});
        yuzu_roots.push_back({"Suyu", base / "suyu" / "nand" / "user" / "save"});
        yuzu_roots.push_back({"Sudachi", base / "sudachi" / "nand" / "user" / "save"});
        yuzu_roots.push_back({"Citron", base / "citron" / "nand" / "user" / "save"});
        ryu_roots.push_back({"Ryujinx", base / "Ryujinx" / "bis" / "user" / "save"});
        ryu_roots.push_back({"Ryubing", base / "Ryubing" / "bis" / "user" / "save"});
    }
#else
    const char* home = std::getenv("HOME");
    const char* xdg_data = std::getenv("XDG_DATA_HOME");
    const char* xdg_cfg = std::getenv("XDG_CONFIG_HOME");
    const fs::path data_base = (xdg_data && *xdg_data)
                                   ? fs::path(xdg_data)
                                   : ((home && *home) ? (fs::path(home) / ".local" / "share") : fs::path{});
    if (!data_base.empty()) {
        yuzu_roots.push_back({"Eden", data_base / "eden" / "nand" / "user" / "save"});
        yuzu_roots.push_back({"Yuzu", data_base / "yuzu" / "nand" / "user" / "save"});
        yuzu_roots.push_back({"Suyu", data_base / "suyu" / "nand" / "user" / "save"});
        yuzu_roots.push_back({"Sudachi", data_base / "sudachi" / "nand" / "user" / "save"});
        yuzu_roots.push_back({"Citron", data_base / "citron" / "nand" / "user" / "save"});
    }
    const fs::path cfg_base = (xdg_cfg && *xdg_cfg)
                                  ? fs::path(xdg_cfg)
                                  : ((home && *home) ? (fs::path(home) / ".config") : fs::path{});
    if (!cfg_base.empty()) {
        ryu_roots.push_back({"Ryujinx", cfg_base / "Ryujinx" / "bis" / "user" / "save"});
        ryu_roots.push_back({"Ryubing", cfg_base / "Ryubing" / "bis" / "user" / "save"});
    }
#endif

    for (const auto& entry : yuzu_roots) {
        const fs::path& save_root = entry.path;
        ec.clear();
        if (!fs::is_directory(save_root, ec) || ec) continue;
        for (const auto& acct : fs::directory_iterator(save_root, ec)) {
            if (ec) break;
            std::error_code dec;
            if (!acct.is_directory(dec) || dec) continue;
            for (const auto& uid_dir : fs::directory_iterator(acct.path(), dec)) {
                if (dec) break;
                std::error_code uec;
                if (!uid_dir.is_directory(uec) || uec) continue;
                const char* tids[2] = {mps ? "01006FE013472000" : "010015100B514000",
                                       mps ? "01006fe013472000" : "010015100b514000"};
                for (const char* tid : tids) {
                    const fs::path candidate = uid_dir.path() / tid;
                    if (is_game_save(candidate)) {
                        add_unique(std::string(entry.label) + " (" + short_id(plat::path_utf8(uid_dir.path().filename())) + ")",
                                   candidate);
                    }
                }
            }
        }
    }

    for (const auto& entry : ryu_roots) {
        const fs::path& save_root = entry.path;
        ec.clear();
        if (!fs::is_directory(save_root, ec) || ec) continue;
        for (const auto& slot_parent : fs::directory_iterator(save_root, ec)) {
            if (ec) break;
            std::error_code sec;
            if (!slot_parent.is_directory(sec) || sec) continue;
            const fs::path slot0 = slot_parent.path() / "0";
            const fs::path slot1 = slot_parent.path() / "1";
            const fs::path candidate = is_game_save(slot0) ? slot0 : (is_game_save(slot1) ? slot1 : fs::path{});
            if (!candidate.empty()) {
                std::string id = plat::path_utf8(slot_parent.path().filename());
                size_t nz = id.find_first_not_of('0');
                if (nz != std::string::npos) id = id.substr(nz);
                add_unique(std::string(entry.label) + " (save " + id + ")", candidate);
            }
        }
    }
    return out;
}

namespace {
constexpr size_t kMaxZipFiles = 512;
constexpr uint64_t kMaxZipTotalBytes = 64ull * 1024ull * 1024ull;

uint32_t crc32_ieee(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            const uint32_t mask = -(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

void append_u16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(uint8_t(v & 0xFFu));
    out.push_back(uint8_t((v >> 8) & 0xFFu));
}

void append_u32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(uint8_t(v & 0xFFu));
    out.push_back(uint8_t((v >> 8) & 0xFFu));
    out.push_back(uint8_t((v >> 16) & 0xFFu));
    out.push_back(uint8_t((v >> 24) & 0xFFu));
}

uint16_t read_u16(const uint8_t* p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}

uint32_t read_u32(const uint8_t* p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// Returns false if invalid/unsafe, true with empty rel_out if skippable (directory, __MACOSX, .DS_Store).
bool sanitize_zip_entry_path(std::string_view raw, std::filesystem::path& rel_out) {
    rel_out.clear();
    std::string norm;
    norm.reserve(raw.size());
    for (char c : raw) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc < 0x20u || uc == 0x7Fu) return false;
        norm.push_back(c == '\\' ? '/' : c);
    }
    while (norm.rfind("./", 0) == 0) norm.erase(0, 2);
    if (norm.empty()) return true;
    if (norm.front() == '/') return false;
    if (norm.size() >= 2 && std::isalpha(static_cast<unsigned char>(norm[0])) && norm[1] == ':') return false;
    if (norm.back() == '/') return true;  // directory entry

    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < norm.size()) {
        const size_t slash = norm.find('/', pos);
        const std::string seg = (slash == std::string::npos) ? norm.substr(pos) : norm.substr(pos, slash - pos);
        pos = (slash == std::string::npos) ? norm.size() : (slash + 1);
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") return false;
        if (seg.find(':') != std::string::npos) return false;
        parts.push_back(seg);
    }
    if (parts.empty()) return true;
    if (parts[0] == "__MACOSX" || parts.back() == ".DS_Store") return true;

    std::filesystem::path rel;
    for (const auto& part : parts) rel /= nx_u8path(part);
    rel_out = std::move(rel);
    return true;
}

bool is_mps_game() {
#if defined(NX_GAME_NAME)
    return std::strcmp(NX_GAME_NAME, "mps") == 0;
#else
    return false;
#endif
}

bool dir_has_save_files(const std::filesystem::path& dir, bool mps) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) return false;
    if (mps) return fs::is_regular_file(dir / "hs_save_data", ec) && !ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) return false;
        std::error_code fec;
        if (entry.is_regular_file(fec) && !fec && entry.path().extension() == ".sav") return true;
    }
    return false;
}

bool find_save_dir_within_depth(const std::filesystem::path& root, bool mps, int max_depth,
                                std::filesystem::path& out_dir) {
    namespace fs = std::filesystem;
    out_dir.clear();
    if (dir_has_save_files(root, mps)) {
        out_dir = root;
        return true;
    }
    std::error_code ec;
    int best_depth = max_depth + 1;
    for (fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code dec;
        if (!it->is_directory(dec) || dec) continue;
        const int depth = it.depth() + 1;
        if (depth >= max_depth) it.disable_recursion_pending();
        if (depth < best_depth && dir_has_save_files(it->path(), mps)) {
            out_dir = it->path();
            best_depth = depth;
        }
    }
    return !out_dir.empty();
}

struct StagingGuard {
    std::filesystem::path dir;
    ~StagingGuard() {
        if (!dir.empty()) {
            std::error_code ignored;
            std::filesystem::remove_all(dir, ignored);
        }
    }
};
}  // namespace

std::string suggested_save_zip_name(const User& user) {
    std::string clean;
    clean.reserve(std::min<size_t>(user.name.size(), 32));
    for (unsigned char c : user.name) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' ||
            c == '-') {
            clean.push_back(char(c));
        } else if (c == ' ') {
            if (!clean.empty() && clean.back() != '_') clean.push_back('_');
        }
        if (clean.size() >= 32) break;
    }
    while (!clean.empty() && (clean.front() == '.' || clean.front() == '_')) clean.erase(clean.begin());
    while (!clean.empty() && (clean.back() == '.' || clean.back() == '_')) clean.pop_back();
    if (clean.empty()) clean = "Player";
    return std::string(is_mps_game() ? "MPS_Save_" : "Wonder_Save_") + clean + ".zip";
}

bool export_save_zip(const std::filesystem::path& root, const User& source,
                     const std::filesystem::path& zip_path, std::string& error) {
    namespace fs = std::filesystem;
    error.clear();
    if (zip_path.empty()) {
        error = "Choose a destination .zip file.";
        return false;
    }
    const fs::path src_dir = save_path(root, source);
    std::error_code ec;
    const auto root_status = fs::symlink_status(src_dir, ec);
    if (ec || fs::is_symlink(root_status) || !fs::is_directory(root_status)) {
        error = "This profile does not have a save folder yet.";
        return false;
    }

    struct FileEntry {
        std::string rel;
        fs::path abs;
    };
    std::vector<FileEntry> files;
    uint64_t total_raw = 0;
    for (fs::recursive_directory_iterator it(src_dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto st = it->symlink_status(ec);
        if (ec || (!fs::is_regular_file(st) && !fs::is_directory(st))) {
            error = "The save folder contains an unsupported file or link.";
            return false;
        }
        if (!fs::is_regular_file(st)) continue;
        if (files.size() >= kMaxZipFiles) {
            error = "The save folder contains too many files.";
            return false;
        }
        const uint64_t sz = fs::file_size(it->path(), ec);
        if (ec || sz > kMaxZipTotalBytes || total_raw > kMaxZipTotalBytes - sz) {
            error = "The save folder exceeds the maximum backup size (64 MiB).";
            return false;
        }
        total_raw += sz;
        fs::path rel_p = fs::relative(it->path(), src_dir, ec);
        if (ec || rel_p.empty()) {
            error = "Could not inspect save file path.";
            return false;
        }
        std::string rel = plat::path_utf8(rel_p);
        std::replace(rel.begin(), rel.end(), '\\', '/');
        files.push_back({std::move(rel), it->path()});
    }
    if (ec) {
        error = "Could not read the save folder.";
        return false;
    }
    if (files.empty()) {
        error = "This profile has no save files to export.";
        return false;
    }
    std::sort(files.begin(), files.end(), [](const FileEntry& a, const FileEntry& b) { return a.rel < b.rel; });

    struct CdRecord {
        std::string name;
        uint16_t method = 0;
        uint32_t crc = 0;
        uint32_t comp_size = 0;
        uint32_t uncomp_size = 0;
        uint32_t local_offset = 0;
    };
    std::vector<uint8_t> archive;
    archive.reserve(static_cast<size_t>(std::min<uint64_t>(total_raw + 4096, 8ull * 1024ull * 1024ull)));
    std::vector<CdRecord> cd;
    cd.reserve(files.size());

    for (const auto& fe : files) {
        std::ifstream f(fe.abs, std::ios::binary | std::ios::ate);
        if (!f) {
            error = "Could not read save file: " + fe.rel;
            return false;
        }
        const auto pos = f.tellg();
        if (pos < 0 || uint64_t(pos) > kMaxZipTotalBytes) {
            error = "Could not read save file size: " + fe.rel;
            return false;
        }
        std::vector<uint8_t> raw(static_cast<size_t>(pos));
        if (!raw.empty()) {
            f.seekg(0);
            if (!f.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()))) {
                error = "Could not read save file contents: " + fe.rel;
                return false;
            }
        }
        const uint32_t crc = crc32_ieee(raw.data(), raw.size());
        std::vector<uint8_t> deflated;
        const bool use_deflate = !raw.empty() && deflate_raw(raw.data(), raw.size(), deflated) &&
                                 deflated.size() < raw.size();
        const uint16_t method = use_deflate ? 8u : 0u;
        const std::vector<uint8_t>& payload = use_deflate ? deflated : raw;
        if (fe.rel.size() > std::numeric_limits<uint16_t>::max() ||
            archive.size() > std::numeric_limits<uint32_t>::max()) {
            error = "Save archive exceeds supported PKZIP limits.";
            return false;
        }

        const uint32_t local_off = static_cast<uint32_t>(archive.size());
        // Local File Header
        append_u32(archive, 0x04034b50u);
        append_u16(archive, 20u);      // version needed
        append_u16(archive, 0x0800u);  // UTF-8 filename flag
        append_u16(archive, method);
        append_u16(archive, 0u);  // mod time
        append_u16(archive, 0u);  // mod date
        append_u32(archive, crc);
        append_u32(archive, static_cast<uint32_t>(payload.size()));
        append_u32(archive, static_cast<uint32_t>(raw.size()));
        append_u16(archive, static_cast<uint16_t>(fe.rel.size()));
        append_u16(archive, 0u);  // extra length
        archive.insert(archive.end(), fe.rel.begin(), fe.rel.end());
        archive.insert(archive.end(), payload.begin(), payload.end());

        cd.push_back({fe.rel, method, crc, static_cast<uint32_t>(payload.size()),
                      static_cast<uint32_t>(raw.size()), local_off});
    }

    if (archive.size() > std::numeric_limits<uint32_t>::max()) {
        error = "Save archive exceeds supported PKZIP limits.";
        return false;
    }
    const uint32_t cd_offset = static_cast<uint32_t>(archive.size());
    for (const auto& rec : cd) {
        append_u32(archive, 0x02014b50u);
        append_u16(archive, 20u);      // version made by
        append_u16(archive, 20u);      // version needed
        append_u16(archive, 0x0800u);  // UTF-8 filename flag
        append_u16(archive, rec.method);
        append_u16(archive, 0u);
        append_u16(archive, 0u);
        append_u32(archive, rec.crc);
        append_u32(archive, rec.comp_size);
        append_u32(archive, rec.uncomp_size);
        append_u16(archive, static_cast<uint16_t>(rec.name.size()));
        append_u16(archive, 0u);  // extra length
        append_u16(archive, 0u);  // comment length
        append_u16(archive, 0u);  // disk start
        append_u16(archive, 0u);  // internal attrs
        append_u32(archive, 0u);  // external attrs
        append_u32(archive, rec.local_offset);
        archive.insert(archive.end(), rec.name.begin(), rec.name.end());
    }
    const uint32_t cd_size = static_cast<uint32_t>(archive.size() - cd_offset);
    // End of Central Directory
    append_u32(archive, 0x06054b50u);
    append_u16(archive, 0u);
    append_u16(archive, 0u);
    append_u16(archive, static_cast<uint16_t>(cd.size()));
    append_u16(archive, static_cast<uint16_t>(cd.size()));
    append_u32(archive, cd_size);
    append_u32(archive, cd_offset);
    append_u16(archive, 0u);

    if (const fs::path parent = zip_path.parent_path(); !parent.empty()) {
        fs::create_directories(parent, ec);
        if (ec) {
            error = "Could not create destination folder.";
            return false;
        }
    }
    const fs::path tmp = nx_u8path(plat::path_utf8(zip_path) + ".tmp");
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out || !out.write(reinterpret_cast<const char*>(archive.data()), static_cast<std::streamsize>(archive.size())) ||
            !out.flush()) {
            std::error_code ignored;
            fs::remove(tmp, ignored);
            error = "Could not write the backup .zip file.";
            return false;
        }
    }
#if defined(_WIN32)
    if (!MoveFileExW(tmp.c_str(), zip_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        std::error_code ignored;
        fs::remove(tmp, ignored);
        error = "Could not finalize the backup .zip file.";
        return false;
    }
#else
    fs::rename(tmp, zip_path, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(tmp, ignored);
        error = "Could not finalize the backup .zip file.";
        return false;
    }
#endif
    return true;
}

bool import_save_zip(const std::filesystem::path& root, const std::filesystem::path& zip_path,
                     const User& destination, std::filesystem::path& backup, std::string& error) {
    namespace fs = std::filesystem;
    backup.clear();
    error.clear();
    std::error_code ec;
    if (!fs::is_regular_file(zip_path, ec) || ec) {
        error = "Selected .zip file is missing or unreadable.";
        return false;
    }
    const uint64_t fsize = fs::file_size(zip_path, ec);
    if (ec || fsize < 22 || fsize > kMaxZipTotalBytes) {
        error = "Selected .zip file is invalid or exceeds 64 MiB.";
        return false;
    }
    std::vector<uint8_t> zip(static_cast<size_t>(fsize));
    {
        std::ifstream f(zip_path, std::ios::binary);
        if (!f || !f.read(reinterpret_cast<char*>(zip.data()), static_cast<std::streamsize>(zip.size()))) {
            error = "Could not read the selected .zip file.";
            return false;
        }
    }

    // Locate EOCD scanning backwards up to 65535-byte comment + 22-byte header.
    const size_t min_off = (zip.size() > 65557u) ? (zip.size() - 65557u) : 0u;
    size_t eocd_off = std::string::npos;
    for (size_t i = zip.size() - 22u;; --i) {
        if (read_u32(zip.data() + i) == 0x06054b50u) {
            const uint16_t comment_len = read_u16(zip.data() + i + 20u);
            if (i + 22u + comment_len == zip.size()) {
                eocd_off = i;
                break;
            }
        }
        if (i == min_off) break;
    }
    if (eocd_off == std::string::npos) {
        error = "Selected file is not a valid .zip archive.";
        return false;
    }

    const uint16_t disk = read_u16(zip.data() + eocd_off + 4u);
    const uint16_t cd_disk = read_u16(zip.data() + eocd_off + 6u);
    const uint16_t cd_entries = read_u16(zip.data() + eocd_off + 10u);
    const uint32_t cd_size = read_u32(zip.data() + eocd_off + 12u);
    const uint32_t cd_offset = read_u32(zip.data() + eocd_off + 16u);
    if (disk != 0 || cd_disk != 0 || cd_entries > kMaxZipFiles ||
        uint64_t(cd_offset) + uint64_t(cd_size) > zip.size()) {
        error = "Unsupported or corrupted .zip archive.";
        return false;
    }

    const fs::path dest = save_path(root, destination);
    fs::create_directories(dest.parent_path(), ec);
    if (ec) {
        error = "Could not prepare the staging directory.";
        return false;
    }
    StagingGuard guard;
    for (unsigned i = 0; i < 10000; ++i) {
        const fs::path cand = dest.parent_path() / ("save.zip-staging-" + std::to_string(i));
        if (fs::create_directory(cand, ec)) {
            guard.dir = cand;
            break;
        }
        if (ec) {
            error = "Could not create the staging directory.";
            return false;
        }
    }
    if (guard.dir.empty()) {
        error = "No staging directory is available.";
        return false;
    }

    size_t pos = cd_offset;
    const size_t cd_end = size_t(cd_offset) + size_t(cd_size);
    uint64_t extracted_total = 0;
    size_t extracted_files = 0;
    for (uint16_t idx = 0; idx < cd_entries; ++idx) {
        if (pos + 46u > cd_end || read_u32(zip.data() + pos) != 0x02014b50u) {
            error = "Corrupted .zip central directory.";
            return false;
        }
        const uint16_t method = read_u16(zip.data() + pos + 10u);
        const uint32_t crc = read_u32(zip.data() + pos + 16u);
        const uint32_t comp_size = read_u32(zip.data() + pos + 20u);
        const uint32_t uncomp_size = read_u32(zip.data() + pos + 24u);
        const uint16_t name_len = read_u16(zip.data() + pos + 28u);
        const uint16_t extra_len = read_u16(zip.data() + pos + 30u);
        const uint16_t comment_len = read_u16(zip.data() + pos + 32u);
        const uint32_t local_off = read_u32(zip.data() + pos + 42u);
        if (pos + 46u + name_len + extra_len + comment_len > cd_end) {
            error = "Corrupted .zip central directory entry.";
            return false;
        }
        const std::string_view raw_name(reinterpret_cast<const char*>(zip.data() + pos + 46u), name_len);
        pos += 46u + name_len + extra_len + comment_len;

        fs::path rel;
        if (!sanitize_zip_entry_path(raw_name, rel)) {
            error = "The .zip archive contains an unsafe or invalid path.";
            return false;
        }
        if (rel.empty()) continue;

        if (uint64_t(local_off) + 30u > zip.size() || read_u32(zip.data() + local_off) != 0x04034b50u) {
            error = "Corrupted .zip local file header.";
            return false;
        }
        const uint16_t lfh_name_len = read_u16(zip.data() + local_off + 26u);
        const uint16_t lfh_extra_len = read_u16(zip.data() + local_off + 28u);
        const uint64_t payload_off = uint64_t(local_off) + 30u + lfh_name_len + lfh_extra_len;
        if (payload_off + uint64_t(comp_size) > zip.size()) {
            error = "Corrupted .zip file payload bounds.";
            return false;
        }
        if (uncomp_size > kMaxZipTotalBytes || extracted_total > kMaxZipTotalBytes - uncomp_size) {
            error = "Extracted save exceeds the maximum allowed size (64 MiB).";
            return false;
        }

        const uint8_t* comp_ptr = zip.data() + payload_off;
        std::vector<uint8_t> decoded;
        if (method == 0u) {
            if (comp_size != uncomp_size) {
                error = "Corrupted stored entry in .zip archive.";
                return false;
            }
            decoded.assign(comp_ptr, comp_ptr + comp_size);
        } else if (method == 8u) {
            if (!inflate_raw(comp_ptr, comp_size, uncomp_size, decoded)) {
                error = "Failed to decompress entry in .zip archive.";
                return false;
            }
        } else {
            error = "Unsupported compression method in .zip archive.";
            return false;
        }
        if (crc32_ieee(decoded.data(), decoded.size()) != crc) {
            error = "CRC-32 checksum mismatch in .zip archive.";
            return false;
        }
        extracted_total += decoded.size();

        const fs::path out_file = guard.dir / rel;
        fs::create_directories(out_file.parent_path(), ec);
        if (ec) {
            error = "Could not create extracted directory.";
            return false;
        }
        std::ofstream out(out_file, std::ios::binary | std::ios::trunc);
        if (!out || (!decoded.empty() &&
                     !out.write(reinterpret_cast<const char*>(decoded.data()), static_cast<std::streamsize>(decoded.size()))) ||
            !out.flush()) {
            error = "Could not write extracted save file.";
            return false;
        }
        ++extracted_files;
    }

    if (extracted_files == 0) {
        error = "The .zip archive is empty.";
        return false;
    }
    const bool mps = is_mps_game();
    fs::path found_dir;
    if (!find_save_dir_within_depth(guard.dir, mps, 3, found_dir)) {
        error = mps ? "ZIP archive does not contain a Mario Party Superstars save (hs_save_data)."
                    : "ZIP archive does not contain Wonder save files (*.sav).";
        return false;
    }
    return import_save(root, found_dir, destination, backup, error);
}

}
