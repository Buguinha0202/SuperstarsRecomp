#ifdef NDEBUG
#undef NDEBUG
#endif
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include "user_profiles.h"
#include "profile_image.h"
#include <array>
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <random>
#include <string>
#include <string_view>

namespace nx::plat {
std::string data_root() { return {}; }
#if defined(_WIN32)
std::string getenv_utf8(const char* name) {
    if (!name || !*name) return {};
    int wn = MultiByteToWideChar(CP_UTF8, 0, name, -1, nullptr, 0);
    if (wn <= 1) return {};
    std::wstring wname(static_cast<size_t>(wn) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wname.data(), wn);
    DWORD len = GetEnvironmentVariableW(wname.c_str(), nullptr, 0);
    if (len == 0) return {};
    std::wstring wval(len, L'\0');
    DWORD got = GetEnvironmentVariableW(wname.c_str(), wval.data(), len);
    if (got == 0) return {};
    if (got >= len) {
        wval.resize(got + 1);
        got = GetEnvironmentVariableW(wname.c_str(), wval.data(), static_cast<DWORD>(wval.size()));
        if (got == 0) return {};
    }
    wval.resize(got);
    int un = WideCharToMultiByte(CP_UTF8, 0, wval.data(), static_cast<int>(wval.size()), nullptr, 0, nullptr, nullptr);
    if (un <= 0) return {};
    std::string out(static_cast<size_t>(un), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wval.data(), static_cast<int>(wval.size()), out.data(), un, nullptr, nullptr);
    return out;
}
std::filesystem::path u8path(std::string_view s) {
    if (s.empty()) return {};
    const int n = static_cast<int>(s.size());
    int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), n, nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (wn <= 0) {
        cp = CP_ACP;
        flags = 0;
        wn = MultiByteToWideChar(cp, flags, s.data(), n, nullptr, 0);
    }
    if (wn <= 0) {
        cp = CP_UTF8;
        flags = 0;
        wn = MultiByteToWideChar(cp, flags, s.data(), n, nullptr, 0);
    }
    if (wn <= 0) return {};
    std::wstring w(static_cast<size_t>(wn), L'\0');
    MultiByteToWideChar(cp, flags, s.data(), n, w.data(), wn);
    return std::filesystem::path(std::move(w));
}
std::string path_utf8(const std::filesystem::path& p) {
    const std::wstring& w = p.native();
    if (w.empty()) return {};
    const int un = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (un <= 0) return {};
    std::string out(static_cast<size_t>(un), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), un, nullptr, nullptr);
    return out;
}
#else
std::string getenv_utf8(const char* name) {
    const char* v = name ? std::getenv(name) : nullptr;
    return (v && *v) ? std::string(v) : std::string{};
}
std::filesystem::path u8path(std::string_view s) { return std::filesystem::path(s); }
std::string path_utf8(const std::filesystem::path& p) { return p.native(); }
#endif
}  // namespace nx::plat

namespace {
std::string repeat_str(std::string_view unit, size_t count) {
    std::string out;
    out.reserve(unit.size() * count);
    for (size_t i = 0; i < count; ++i) out.append(unit);
    return out;
}

void write_raw_profile_file(const std::filesystem::path& root, uint64_t hi, uint64_t lo, const std::string& raw_name,
                            const std::string& icon = {}) {
    std::filesystem::create_directories(root / "user");
    std::ofstream f(root / "user" / "profiles.txt", std::ios::trunc | std::ios::binary);
    assert(static_cast<bool>(f));
    f << "SUPERWONDERS_PROFILES_1 0 1\n"
      << std::hex << hi << ' ' << lo << std::dec << ' ' << std::quoted(raw_name) << ' ' << std::quoted(icon) << '\n';
    f.flush();
    assert(static_cast<bool>(f));
}

void check_nickname_buffer(std::string_view raw, std::string_view expected) {
    std::array<char, 0x20> buf{};
    buf.fill(static_cast<char>(0xAA));
    nx::profiles::write_profile_nickname(raw, buf.data(), buf.size());
    assert(expected.size() < buf.size());
    assert(std::memcmp(buf.data(), expected.data(), expected.size()) == 0);
    for (size_t i = expected.size(); i < buf.size(); ++i) assert(buf[i] == '\0');
}

#if defined(_WIN32)
struct ScopedEnvW {
    std::wstring name;
    std::wstring prev;
    bool had_prev = false;
    explicit ScopedEnvW(const wchar_t* n, const wchar_t* val) : name(n) {
        DWORD len = GetEnvironmentVariableW(n, nullptr, 0);
        if (len > 0) {
            had_prev = true;
            prev.resize(len, L'\0');
            DWORD got = GetEnvironmentVariableW(n, prev.data(), len);
            prev.resize(got);
        }
        SetEnvironmentVariableW(n, val);
    }
    ~ScopedEnvW() { SetEnvironmentVariableW(name.c_str(), had_prev ? prev.c_str() : nullptr); }
};
#endif

void test_utf8_profile_names(const std::filesystem::path& root) {
    namespace fs = std::filesystem;
    namespace p = nx::profiles;

    struct SanitizeCase {
        std::string input;
        std::string expected_sanitized;
        std::string expected_effective;
    };
    const SanitizeCase cases[] = {
        // Valid ASCII & whitespace trimming
        {"Player1", "Player1", "Player1"},
        {"  Alice  ", "Alice", "Alice"},
        {"", "", "Player"},
        {"     ", "", "Player"},
        // Valid multi-byte UTF-8 (2-, 3-, and 4-byte codepoints + boundaries)
        {"Jo\xC3\xA3o", "Jo\xC3\xA3o", "Jo\xC3\xA3o"},
        {"\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86", "\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86",
         "\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86"},
        {"\xEB\xA7\x88\xEB\xA6\xAC\xEC\x98\xA4", "\xEB\xA7\x88\xEB\xA6\xAC\xEC\x98\xA4",
         "\xEB\xA7\x88\xEB\xA6\xAC\xEC\x98\xA4"},
        {"\xF0\x9F\x8E\xAEPlayer", "\xF0\x9F\x8E\xAEPlayer", "\xF0\x9F\x8E\xAEPlayer"},
        // Valid UTF-8 boundary codepoints (U+0080, U+0800, U+D7FF, U+E000, U+10000, U+10FFFF)
        {"\xC2\x80", "\xC2\x80", "\xC2\x80"},
        {"\xE0\xA0\x80", "\xE0\xA0\x80", "\xE0\xA0\x80"},
        {"\xED\x9F\xBF", "\xED\x9F\xBF", "\xED\x9F\xBF"},
        {"\xEE\x80\x80", "\xEE\x80\x80", "\xEE\x80\x80"},
        {"\xF0\x90\x80\x80", "\xF0\x90\x80\x80", "\xF0\x90\x80\x80"},
        {"\xF4\x8F\xBF\xBF", "\xF4\x8F\xBF\xBF", "\xF4\x8F\xBF\xBF"},
        // Control char stripping
        {"Al\nice\t\x7F!", "Alice!", "Alice!"},
        {"  \t Bob \r\n ", "Bob", "Bob"},
        {"\x01\x1F\x7F", "", "Player"},
        // Multi-byte 31-byte truncation without splitting codepoints
        {std::string(31, 'a'), std::string(31, 'a'), std::string(31, 'a')},
        {std::string(35, 'a'), std::string(31, 'a'), std::string(31, 'a')},
        {std::string(30, 'a') + "\xC3\xA9", std::string(30, 'a'), std::string(30, 'a')},
        {repeat_str("\xC3\xA3", 16), repeat_str("\xC3\xA3", 15), repeat_str("\xC3\xA3", 15)},
        {repeat_str("\xE3\x81\x82", 11), repeat_str("\xE3\x81\x82", 10), repeat_str("\xE3\x81\x82", 10)},
        {repeat_str("\xF0\x9F\x8E\xAE", 8), repeat_str("\xF0\x9F\x8E\xAE", 7), repeat_str("\xF0\x9F\x8E\xAE", 7)},
        // Trailing space trim exposed after codepoint-boundary truncation (leading spaces are trimmed before truncation)
        {std::string(28, 'a') + "  \xC3\xA9", std::string(28, 'a'), std::string(28, 'a')},
        {"a" + std::string(29, ' ') + "\xC3\xA9", "a", "a"},
        {std::string(30, ' ') + "\xC3\xA9", "\xC3\xA9", "\xC3\xA9"},
        // Full-string validation: invalid bytes past byte 31 must reject the entire input
        {std::string(35, 'a') + "\xFF", "", "Player"},
        {std::string(32, 'a') + "\xED\xA0\x80", "", "Player"},
        {std::string(31, 'a') + "\xE3\x81", "", "Player"},
        // CP1252 / truncated / lone continuation / invalid lead bytes
        {"Jo\xE3o", "", "Player"},
        {"\x80", "", "Player"},
        {"\xBF", "", "Player"},
        {"\xC2", "", "Player"},
        {"\xE3\x81", "", "Player"},
        {"\xF0\x9F\x8E", "", "Player"},
        {"\xF5\x80\x80\x80", "", "Player"},
        {"\xFF", "", "Player"},
        // Overlong 2/3/4-byte sequences
        {"\xC0\xAF", "", "Player"},
        {"\xC1\xBF", "", "Player"},
        {"\xE0\x80\xAF", "", "Player"},
        {"\xE0\x9F\xBF", "", "Player"},
        {"\xF0\x80\x80\xAF", "", "Player"},
        {"\xF0\x8F\xBF\xBF", "", "Player"},
        // UTF-16 surrogates (U+D800..U+DFFF) and > U+10FFFF
        {"\xED\xA0\x80", "", "Player"},
        {"\xED\xBF\xBF", "", "Player"},
        {"\xF4\x90\x80\x80", "", "Player"},
    };
    for (const auto& tc : cases) {
        assert(p::sanitize_profile_name(tc.input) == tc.expected_sanitized);
        assert(p::effective_profile_name(tc.input) == tc.expected_effective);
        check_nickname_buffer(tc.input, tc.expected_effective);
    }

    // rename_current: accept valid UTF-8 (<=31 bytes, no controls), reject invalid/overlong/surrogate/controls/>31/empty
    const fs::path rename_root = root / "rename_utf8";
    fs::create_directories(rename_root);
    auto rdb = p::load(rename_root);
    assert(rdb.valid);
    assert(p::rename_current(rename_root, "Jo\xC3\xA3o"));
    assert(p::load(rename_root).users[0].name == "Jo\xC3\xA3o");
    assert(p::rename_current(rename_root, "  \xEB\xA7\x88\xEB\xA6\xAC\xEC\x98\xA4  "));
    assert(p::load(rename_root).users[0].name == "\xEB\xA7\x88\xEB\xA6\xAC\xEC\x98\xA4");
    assert(p::rename_current(rename_root, std::string(31, 'Z')));
    assert(p::load(rename_root).users[0].name == std::string(31, 'Z'));

    const std::string rejected_renames[] = {
        "",
        "   ",
        std::string(32, 'a'),
        std::string(30, 'a') + "\xC3\xA9",
        "Al\nice",
        "Al\tice",
        "Al\x7Fice",
        "Jo\xE3o",
        "\xE3\x81",
        "\xC0\xAF",
        "\xE0\x80\xAF",
        "\xF0\x80\x80\xAF",
        "\xED\xA0\x80",
        "\xED\xBF\xBF",
        "\xF4\x90\x80\x80",
        "\xFF",
    };
    for (const auto& bad : rejected_renames) {
        assert(!p::rename_current(rename_root, bad));
        assert(p::load(rename_root).users[0].name == std::string(31, 'Z'));
    }

    // load(root): preserves valid UTF-8, truncates valid >31-byte names on codepoint boundaries,
    // and falls back to "Player" for invalid/empty/control-only names without discarding the profile UID.
    struct LoadCase {
        std::string raw_name;
        std::string expected_name;
    };
    const LoadCase load_cases[] = {
        {"Jo\xC3\xA3o", "Jo\xC3\xA3o"},
        {std::string(30, 'a') + "\xC3\xA9", std::string(30, 'a')},
        {std::string(28, 'a') + "  \xC3\xA9", std::string(28, 'a')},
        {std::string(35, 'a') + "\xFF", "Player"},
        {"Jo\xE3o", "Player"},
        {"\xC0\xAF", "Player"},
        {"\xE0\x80\xAF", "Player"},
        {"\xF0\x80\x80\xAF", "Player"},
        {"\xED\xA0\x80", "Player"},
        {"\xF4\x90\x80\x80", "Player"},
        {"", "Player"},
        {"\x01\x02\x7F", "Player"},
    };
    for (size_t i = 0; i < sizeof(load_cases) / sizeof(load_cases[0]); ++i) {
        const fs::path case_root = root / ("load_utf8_" + std::to_string(i));
        constexpr uint64_t kHi = 0x1122334455667788ull;
        const uint64_t kLo = 0x100ull + i;
        write_raw_profile_file(case_root, kHi, kLo, load_cases[i].raw_name);
        auto loaded = p::load(case_root);
        assert(loaded.valid && loaded.users.size() == 1);
        assert(loaded.users[0].hi == kHi && loaded.users[0].lo == kLo);
        assert(loaded.users[0].name == load_cases[i].expected_name);
    }

#if defined(_WIN32)
    // default_profile_name() via load(): UTF-8 truncation and "Player" fallback when env vars yield empty
    {
        const fs::path env_trunc = root / "env_trunc";
        fs::create_directories(env_trunc);
        ScopedEnvW comp(L"COMPUTERNAME", L"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\u00e9");
        ScopedEnvW user(L"USERNAME", L"FallbackUser");
        auto edb = p::load(env_trunc);
        assert(edb.valid && edb.users.size() == 1);
        assert(edb.users[0].name == std::string(30, 'a'));
    }
    {
        const fs::path env_empty = root / "env_empty";
        fs::create_directories(env_empty);
        ScopedEnvW comp(L"COMPUTERNAME", L"   \x0001   ");
        ScopedEnvW user(L"USERNAME", L"");
        auto edb = p::load(env_empty);
        assert(edb.valid && edb.users.size() == 1);
        assert(edb.users[0].name == "Player");
    }
#endif
}
}  // namespace

int main() {
    namespace fs = std::filesystem;
    namespace p = nx::profiles;
    auto root = fs::temp_directory_path() / ("superwonders-profile-test-" + std::to_string(std::random_device{}()));
    const std::vector<uint8_t> jpg = {0xff,0xd8,0xff,0xc0,0,8,8,1,0,1,0,3};
    assert(p::valid_icon(jpg));
    auto large = jpg; large[7] = 2;
    assert(!p::valid_icon(large));
    assert(!p::valid_icon({0xff, 0xd8}));
    fs::create_directories(root);
    for (int i = 0; i < 6; ++i) assert(p::valid_icon(p::builtin_icon(i)));
    assert(p::builtin_icon(-1).empty());
    auto generated = p::builtin_icon(0);
    { std::ofstream f(root / "input.jpg", std::ios::binary); f.write((const char*)generated.data(), generated.size()); }
    assert(p::valid_icon(p::import_icon(root / "input.jpg")));
    assert(p::import_icon(root / "missing.png").empty());
    // Fresh install (no user/save, no profiles.txt): random non-legacy UID + machine/OS name, persisted.
    auto fresh_a = root / "fresh_a";
    auto fresh_b = root / "fresh_b";
    fs::create_directories(fresh_a);
    fs::create_directories(fresh_b);
    auto fa = p::load(fresh_a);
    assert(fa.valid && fa.users.size() == 1);
    assert(!fa.users[0].name.empty() && fa.users[0].name.size() <= 31);
    assert(!(fa.users[0].lo == 1 && fa.users[0].hi == 0x4E58485553455231ull));
    assert(fs::exists(fresh_a / "user" / "profiles.txt"));
    assert(p::save_path(fresh_a, fa.users[0]) != fresh_a / "user" / "save");
    auto fa_reload = p::load(fresh_a);
    assert(fa_reload.valid && fa_reload.users[0].lo == fa.users[0].lo &&
           fa_reload.users[0].hi == fa.users[0].hi && fa_reload.users[0].name == fa.users[0].name);
    auto fb = p::load(fresh_b);
    assert(fb.valid && (fb.users[0].lo != fa.users[0].lo || fb.users[0].hi != fa.users[0].hi));

    // Legacy install (existing user/save, no profiles.txt): preserve legacy UID and save path.
    auto legacy_root = root / "legacy";
    fs::create_directories(legacy_root / "user" / "save");
    auto leg = p::load(legacy_root);
    assert(leg.valid && leg.users.size() == 1);
    assert(!leg.users[0].name.empty() && leg.users[0].name.size() <= 31);
    assert(leg.users[0].lo == 1 && leg.users[0].hi == 0x4E58485553455231ull);
    assert(p::save_path(legacy_root, leg.users[0]) == legacy_root / "user" / "save");
    assert(fs::exists(legacy_root / "user" / "profiles.txt"));

    // Existing copy/backup/rename/corrupt tests use a fresh root with explicit legacy user fixture.
    auto original = p::load(root);
    assert(original.valid && original.users.size() == 1);
    original.users[0].lo = 1;
    original.users[0].hi = 0x4E58485553455231ull;
    assert(p::save_path(root, original.users[0]) == root / "user" / "save");
    auto user = p::make_user(original, "New user");
    user.icon = "/some path/image.jpg";
    original.users.push_back(user);
    original.selected = 1;
    assert(p::save(root, original));
    auto loaded = p::load(root);
    assert(loaded.selected == 1 && loaded.users.size() == 2);
    assert(loaded.users[1].lo == user.lo && loaded.users[1].hi == user.hi);
    assert(loaded.users[1].name == user.name && loaded.users[1].icon == user.icon);
    assert(p::save_path(root, loaded.users[1]) != p::save_path(root, loaded.users[0]));
    fs::path backup;
    std::string error;
    assert(!p::copy_save(root, loaded.users[0], loaded.users[0], backup, error));
    assert(!p::copy_save(root, loaded.users[0], loaded.users[1], backup, error));
    auto src = p::save_path(root, loaded.users[0]);
    auto dst = p::save_path(root, loaded.users[1]);
    fs::create_directories(src / "sub");
    { std::ofstream f(src / "game_data.sav"); f << "source"; }
    { std::ofstream f(src / "sub" / "other.sav"); f << "nested"; }
    assert(p::copy_save(root, loaded.users[0], loaded.users[1], backup, error));
    assert(backup.empty() && fs::exists(dst / "game_data.sav") && fs::exists(dst / "sub" / "other.sav"));
    { std::ofstream f(dst / "old.sav"); f << "old"; }
    assert(p::copy_save(root, loaded.users[0], loaded.users[1], backup, error));
    assert(!backup.empty() && fs::exists(backup / "old.sav") && !fs::exists(dst / "old.sav"));
    assert(fs::exists(dst / "game_data.sav"));
    auto first_backup = backup;
    assert(p::copy_save(root, loaded.users[0], loaded.users[1], backup, error));
    assert(backup != first_backup && fs::exists(first_backup / "old.sav"));
#ifndef _WIN32
    fs::create_symlink("/tmp", src / "link");
    assert(!p::copy_save(root, loaded.users[0], loaded.users[1], backup, error));
    assert(fs::exists(dst / "game_data.sav"));
#endif
    loaded.users[1].name = "Renamed";
    assert(p::save(root, loaded));
    assert(p::load(root).users[1].name == "Renamed");
    { std::ofstream f(root / "user" / "profiles.txt", std::ios::trunc); f << "invalid"; }
    auto corrupt = p::load(root);
    assert(!corrupt.valid && !p::save(root, corrupt));
    test_utf8_profile_names(root);

    // Save .zip export/import tests.
    {
        auto zip_root = root / "zip_test";
        fs::create_directories(zip_root);
        auto zdb = p::load(zip_root);
        zdb.users[0].name = "João Player";
        auto zpeer = p::make_user(zdb, "Friend");
        zdb.users.push_back(zpeer);
        assert(p::save(zip_root, zdb));

        const std::string sug = p::suggested_save_zip_name(zdb.users[0]);
        assert(sug.size() > 4 && sug.substr(sug.size() - 4) == ".zip");

        std::string err;
        fs::path backup;
        const fs::path empty_zip = zip_root / "missing_save.zip";
        assert(!p::export_save_zip(zip_root, zdb.users[0], empty_zip, err));
        assert(!fs::exists(empty_zip));

        // Create nested save with compressible text, random-ish binary, and an empty file.
        const fs::path zsrc = p::save_path(zip_root, zdb.users[0]);
        fs::create_directories(zsrc / "sub");
        const std::string compressible(4096, 'A');
        std::vector<uint8_t> binary(512);
        std::mt19937 rng(42);
        for (auto& b : binary) b = uint8_t(rng() & 0xFFu);
        {
            std::ofstream f(zsrc / "game_data.sav", std::ios::binary);
            f.write(compressible.data(), std::streamsize(compressible.size()));
        }
        {
            std::ofstream f(zsrc / "sub" / "bin.dat", std::ios::binary);
            f.write(reinterpret_cast<const char*>(binary.data()), std::streamsize(binary.size()));
        }
        {
            std::ofstream f(zsrc / "empty.bin", std::ios::binary);
        }

        const fs::path out_zip = zip_root / "backup.zip";
        assert(p::export_save_zip(zip_root, zdb.users[0], out_zip, err));
        assert(fs::is_regular_file(out_zip));
        {
            std::ifstream f(out_zip, std::ios::binary);
            uint8_t sig[4] = {};
            f.read(reinterpret_cast<char*>(sig), 4);
            assert(sig[0] == 'P' && sig[1] == 'K' && sig[2] == 3 && sig[3] == 4);
        }

        // Roundtrip import into a second profile.
        assert(p::import_save_zip(zip_root, out_zip, zdb.users[1], backup, err));
        assert(backup.empty());
        const fs::path zdst = p::save_path(zip_root, zdb.users[1]);
        {
            std::ifstream f(zdst / "game_data.sav", std::ios::binary);
            std::string got((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            assert(got == compressible);
        }
        {
            std::ifstream f(zdst / "sub" / "bin.dat", std::ios::binary);
            std::vector<uint8_t> got((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            assert(got == binary);
        }
        assert(fs::is_regular_file(zdst / "empty.bin") && fs::file_size(zdst / "empty.bin") == 0);

        // Re-import over existing save creates sibling backup.
        { std::ofstream f(zdst / "stale.sav", std::ios::binary); f << "old"; }
        assert(p::import_save_zip(zip_root, out_zip, zdb.users[1], backup, err));
        assert(!backup.empty() && fs::exists(backup / "stale.sav") && !fs::exists(zdst / "stale.sav"));
        assert(fs::exists(zdst / "game_data.sav"));

        // Crafted ZIP helper for wrapper/macOS metadata/data-descriptor and negative tests.
        auto crc32_fn = [](const std::vector<uint8_t>& d) {
            uint32_t c = 0xFFFFFFFFu;
            for (uint8_t b : d) {
                c ^= b;
                for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0xEDB88320u & -(c & 1u));
            }
            return ~c;
        };
        auto u16 = [](std::vector<uint8_t>& v, uint16_t x) {
            v.push_back(uint8_t(x & 0xFFu));
            v.push_back(uint8_t((x >> 8) & 0xFFu));
        };
        auto u32 = [](std::vector<uint8_t>& v, uint32_t x) {
            v.push_back(uint8_t(x & 0xFFu));
            v.push_back(uint8_t((x >> 8) & 0xFFu));
            v.push_back(uint8_t((x >> 16) & 0xFFu));
            v.push_back(uint8_t((x >> 24) & 0xFFu));
        };
        struct CraftEntry {
            std::string name;
            std::vector<uint8_t> data;
            bool deflate = false;
            bool bit3_dd = false;
            bool corrupt_crc = false;
        };
        auto write_crafted = [&](const fs::path& path, const std::vector<CraftEntry>& entries) {
            std::vector<uint8_t> z;
            struct Rec { std::string n; uint16_t m, fl; uint32_t c, cs, us, off; };
            std::vector<Rec> cd;
            for (const auto& e : entries) {
                std::vector<uint8_t> payload = e.data;
                uint16_t method = 0;
                if (e.deflate && p::deflate_raw(e.data.data(), e.data.size(), payload)) method = 8;
                const uint32_t crc = crc32_fn(e.data) ^ (e.corrupt_crc ? 0x12345678u : 0u);
                const uint16_t flags = uint16_t(0x0800u | (e.bit3_dd ? 0x0008u : 0u));
                const uint32_t off = uint32_t(z.size());
                u32(z, 0x04034b50u); u16(z, 20); u16(z, flags); u16(z, method);
                u16(z, 0); u16(z, 0);
                u32(z, e.bit3_dd ? 0u : crc);
                u32(z, e.bit3_dd ? 0u : uint32_t(payload.size()));
                u32(z, e.bit3_dd ? 0u : uint32_t(e.data.size()));
                u16(z, uint16_t(e.name.size())); u16(z, 0);
                z.insert(z.end(), e.name.begin(), e.name.end());
                z.insert(z.end(), payload.begin(), payload.end());
                if (e.bit3_dd) {
                    u32(z, 0x08074b50u);
                    u32(z, crc);
                    u32(z, uint32_t(payload.size()));
                    u32(z, uint32_t(e.data.size()));
                }
                cd.push_back({e.name, method, flags, crc, uint32_t(payload.size()), uint32_t(e.data.size()), off});
            }
            const uint32_t cd_off = uint32_t(z.size());
            for (const auto& r : cd) {
                u32(z, 0x02014b50u); u16(z, 20); u16(z, 20); u16(z, r.fl); u16(z, r.m);
                u16(z, 0); u16(z, 0); u32(z, r.c); u32(z, r.cs); u32(z, r.us);
                u16(z, uint16_t(r.n.size())); u16(z, 0); u16(z, 0); u16(z, 0); u16(z, 0); u32(z, 0); u32(z, r.off);
                z.insert(z.end(), r.n.begin(), r.n.end());
            }
            const uint32_t cd_sz = uint32_t(z.size() - cd_off);
            u32(z, 0x06054b50u); u16(z, 0); u16(z, 0);
            u16(z, uint16_t(cd.size())); u16(z, uint16_t(cd.size()));
            u32(z, cd_sz); u32(z, cd_off); u16(z, 0);
            std::ofstream f(path, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(z.data()), std::streamsize(z.size()));
        };

        // Wrapper folder + __MACOSX metadata + bit-3 data descriptor + DEFLATE.
        const fs::path wrap_zip = zip_root / "wrapped.zip";
        const std::vector<uint8_t> wdata(1024, 'W');
        const std::vector<uint8_t> sdata = {'s', 't', 'o', 'r', 'e', 'd'};
        const std::vector<uint8_t> macmeta = {'x'};
        write_crafted(wrap_zip, {
            {"__MACOSX/._game_data.sav", macmeta, false, false, false},
            {"FriendSave/0/game_data.sav", wdata, true, true, false},
            {"FriendSave/0/extra.bin", sdata, false, true, false},
        });
        assert(p::import_save_zip(zip_root, wrap_zip, zdb.users[1], backup, err));
        {
            std::ifstream f(zdst / "game_data.sav", std::ios::binary);
            std::vector<uint8_t> got((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            assert(got == wdata);
        }
        {
            std::ifstream f(zdst / "extra.bin", std::ios::binary);
            std::vector<uint8_t> got((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            assert(got == sdata);
        }

        // Negative: corrupted CRC-32.
        const fs::path bad_crc_zip = zip_root / "bad_crc.zip";
        write_crafted(bad_crc_zip, {{"game_data.sav", wdata, true, false, true}});
        assert(!p::import_save_zip(zip_root, bad_crc_zip, zdb.users[1], backup, err));

        // Negative: path traversal.
        const fs::path trav_zip = zip_root / "traversal.zip";
        write_crafted(trav_zip, {{"../escape.sav", sdata, false, false, false}});
        assert(!p::import_save_zip(zip_root, trav_zip, zdb.users[1], backup, err));
        assert(!fs::exists(zdst.parent_path() / "escape.sav"));

        // Negative: no save files.
        const fs::path nosave_zip = zip_root / "nosave.zip";
        write_crafted(nosave_zip, {{"readme.txt", sdata, false, false, false}});
        assert(!p::import_save_zip(zip_root, nosave_zip, zdb.users[1], backup, err));
    }

    fs::remove_all(root);
}
