#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

namespace {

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

}  // namespace

int main() {
    // 1. ASCII round-trip
    {
        const std::string s = R"(C:\Games\SuperstarsRecomp\data)";
        const auto p = u8path(s);
        assert(path_utf8(p) == s);
        std::printf("[PASS] ASCII round-trip\n");
    }

    // 2. Trademark symbol & brackets (real NSP filename)
    {
        const std::string s =
            reinterpret_cast<const char*>(u8"Mario Party\u2122 Superstars [01006FE013472000][v0][Base].nsp");
        const auto p = u8path(s);
        assert(path_utf8(p) == s);
        std::printf("[PASS] UTF-8 trademark NSP filename round-trip\n");
    }

    // 3. Accented Latin UTF-8 (João)
    {
        const std::string s = reinterpret_cast<const char*>(u8"C:\\Users\\Jo\u00e3o\\AppData\\Roaming");
        const auto p = u8path(s);
        assert(path_utf8(p) == s);
#if defined(_WIN32)
        assert(p.wstring() == L"C:\\Users\\Jo\u00e3o\\AppData\\Roaming");
#endif
        std::printf("[PASS] UTF-8 accented Latin (Joao) round-trip\n");
    }

    // 4. Cyrillic UTF-8
    {
        const std::string s =
            reinterpret_cast<const char*>(u8"C:\\Users\\\u0410\u043d\u0434\u0440\u0435\u0439\\AppData");
        const auto p = u8path(s);
        assert(path_utf8(p) == s);
#if defined(_WIN32)
        assert(p.wstring() == L"C:\\Users\\\u0410\u043d\u0434\u0440\u0435\u0439\\AppData");
#endif
        std::printf("[PASS] UTF-8 Cyrillic round-trip\n");
    }

    // 5. Invalid UTF-8 bytes (legacy Windows CP1252: 0xE3 = 'ã')
#if defined(_WIN32)
    {
        const std::string bad_utf8 = "C:\\Users\\Jo\xE3o\\AppData";
        const auto p = u8path(bad_utf8);
        assert(!p.empty());
        const std::string round = path_utf8(p);
        assert(!round.empty());
        std::printf("[PASS] Invalid UTF-8 (CP1252) did not throw -> %s\n", round.c_str());
    }

    // 6. getenv_utf8 with wide Unicode env var
    {
        const wchar_t* expected = L"C:\\Users\\Jo\u00e3o\\AppData\\Roaming";
        assert(SetEnvironmentVariableW(L"NX_TEST_UTF8_ENV", expected) != 0);
        const std::string val = getenv_utf8("NX_TEST_UTF8_ENV");
        assert(!val.empty());
        assert(u8path(val).wstring() == expected);
        assert(SetEnvironmentVariableW(L"NX_TEST_UTF8_ENV", nullptr) != 0);
        assert(getenv_utf8("NX_TEST_UTF8_ENV").empty());
        std::printf("[PASS] getenv_utf8 wide Unicode round-trip\n");
    }
#endif

    // 7. Empty inputs
    {
        assert(u8path("").empty());
        assert(path_utf8({}).empty());
        assert(getenv_utf8(nullptr).empty());
        std::printf("[PASS] Empty inputs\n");
    }

    std::printf("ALL UTF-8 PATH TESTS PASSED\n");
    return 0;
}
