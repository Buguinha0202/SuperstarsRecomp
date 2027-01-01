// OpenPak Recomp API client (MIT): browser OAuth 2.0 + PKCE (S256), token persistence,
// Switch BAAS id_token minting, dynamic /endpoints + /tls-pins discovery, friends, and presence.
// Uses WinHTTP/BCrypt on Windows and curl/urandom on POSIX — no extra third-party dependencies.
#include "openpak_client.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <winhttp.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace nx::openpak {

namespace {

// Self-contained FIPS 180-4 SHA-256 (used for PKCE S256 and X.509 SPKI pinning without external deps).
struct Sha256 {
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    uint64_t total = 0;
    uint8_t buf[64]{};
    size_t blen = 0;

    static inline uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

    void compress(const uint8_t b[64]) {
        static constexpr uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(b[i * 4]) << 24) | (uint32_t(b[i * 4 + 1]) << 16) |
                   (uint32_t(b[i * 4 + 2]) << 8) | uint32_t(b[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], bb = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & bb) ^ (a & c) ^ (bb & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = bb; bb = a; a = t1 + t2;
        }
        h[0] += a; h[1] += bb; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }

    void update(const uint8_t* data, size_t len) {
        total += len;
        while (len > 0) {
            size_t take = std::min(len, 64 - blen);
            std::memcpy(buf + blen, data, take);
            blen += take; data += take; len -= take;
            if (blen == 64) { compress(buf); blen = 0; }
        }
    }

    std::array<uint8_t, 32> finish() {
        uint64_t bits = total * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t zero = 0;
        while (blen != 56) update(&zero, 1);
        uint8_t len_be[8];
        for (int i = 0; i < 8; ++i) len_be[i] = uint8_t(bits >> (56 - i * 8));
        update(len_be, 8);
        std::array<uint8_t, 32> out{};
        for (int i = 0; i < 8; ++i) {
            out[i * 4] = uint8_t(h[i] >> 24);
            out[i * 4 + 1] = uint8_t(h[i] >> 16);
            out[i * 4 + 2] = uint8_t(h[i] >> 8);
            out[i * 4 + 3] = uint8_t(h[i]);
        }
        return out;
    }
};

std::array<uint8_t, 32> sha256(const uint8_t* data, size_t len) {
    Sha256 s;
    s.update(data, len);
    return s.finish();
}

std::mutex g_mu;
std::string g_data_root;
bool g_enabled = false;
std::string g_access_token;
std::string g_refresh_token;
int64_t g_access_exp = 0;
std::string g_handle;
std::string g_display_name;
std::string g_friend_code;
uint64_t g_pid = 0;
std::string g_last_error;

std::string g_cached_jwt;
int64_t g_cached_jwt_exp = 0;

bool g_endpoints_loaded = false;
int64_t g_endpoints_at = 0;
std::string g_server_host = "switch.openpak.org";
std::string g_nat_host = "145.241.228.207";
std::vector<std::string> g_domains = {"nintendo.net", "nintendo.com", "nintendowifi.net", "nintendo.co.jp"};

bool g_pins_loaded = false;
int64_t g_pins_at = 0;
std::vector<std::array<uint8_t, 32>> g_pins;

std::vector<FriendInfo> g_cached_friends;
int64_t g_friends_at = 0;

std::atomic<bool> g_login_busy{false};
std::atomic<bool> g_login_cancel{false};
std::atomic<bool> g_hb_running{false};
std::atomic<bool> g_hb_stop{false};
std::thread g_hb_thread;

int64_t now_epoch() { return static_cast<int64_t>(std::time(nullptr)); }

const char* os_name() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__ANDROID__)
    return "android";
#else
    return "linux";
#endif
}

std::string client_header() {
#ifdef NX_VERSION_STRING
    return std::string(kClientId) + "/" + NX_VERSION_STRING + " (" + os_name() + ")";
#else
    return std::string(kClientId) + "/0.9.0 (" + os_name() + ")";
#endif
}

std::string base_url() {
    if (const char* ov = std::getenv("OPENPAK_API_URL"); ov && *ov) {
        std::string s(ov);
        if (s.rfind("https://", 0) == 0 || s.rfind("http://127.0.0.1", 0) == 0 || s.rfind("http://localhost", 0) == 0) {
            while (!s.empty() && s.back() == '/') s.pop_back();
            return s;
        }
    }
    return "https://openpak.org";
}

bool env_selects_openpak() {
    if (const char* p = std::getenv("NX_ONLINE_PROVIDER"); p && *p) {
        std::string low(p);
        for (char& ch : low) ch = char(std::tolower(static_cast<unsigned char>(ch)));
        return low == "openpak";
    }
    return false;
}

bool fill_random(uint8_t* dst, size_t n) {
#if defined(_WIN32)
    return BCryptGenRandom(nullptr, dst, ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
#elif defined(__APPLE__)
    arc4random_buf(dst, n);
    return true;
#else
    std::ifstream f("/dev/urandom", std::ios::binary);
    return bool(f.read(reinterpret_cast<char*>(dst), std::streamsize(n)));
#endif
}

std::string lower_ascii(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool ends_with_domain(const std::string& host, const std::string& domain) {
    if (host.size() < domain.size()) return false;
    if (host.compare(host.size() - domain.size(), domain.size(), domain) != 0) return false;
    return host.size() == domain.size() || host[host.size() - domain.size() - 1] == '.';
}

std::string url_encode(const std::string& in) {
    static constexpr char hx[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(in.size() * 3);
    for (unsigned char c : in) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(char(c));
        } else {
            out.push_back('%');
            out.push_back(hx[c >> 4]);
            out.push_back(hx[c & 15]);
        }
    }
    return out;
}

int hex_val(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string url_decode(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size()) {
            int hi = hex_val(static_cast<unsigned char>(in[i + 1]));
            int lo = hex_val(static_cast<unsigned char>(in[i + 2]));
            if (hi >= 0 && lo >= 0) {
                out.push_back(char((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(in[i] == '+' ? ' ' : in[i]);
    }
    return out;
}

bool b64_decode_32(const std::string& s, std::array<uint8_t, 32>& out) {
    auto val = [](int c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+' || c == '-') return 62;
        if (c == '/' || c == '_') return 63;
        return -1;
    };
    uint32_t buf = 0;
    int bits = 0;
    size_t o = 0;
    for (unsigned char c : s) {
        if (c == '=' || std::isspace(c)) continue;
        int v = val(c);
        if (v < 0) return false;
        buf = (buf << 6) | uint32_t(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= 32) return false;
            out[o++] = uint8_t((buf >> bits) & 0xFF);
        }
    }
    return o == 32;
}

// ---- minimal JSON helpers

const char* json_find_key(const char* p, const char* end, const char* key) {
    std::string pat = std::string("\"") + key + "\"";
    while (p < end) {
        if (*p != '"') { ++p; continue; }
        if (size_t(end - p) >= pat.size() && std::memcmp(p, pat.data(), pat.size()) == 0) {
            const char* q = p + pat.size();
            while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) ++q;
            if (q < end && *q == ':') {
                ++q;
                while (q < end && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) ++q;
                return q;
            }
        }
        ++p;
        while (p < end && *p != '"') {
            if (*p == '\\' && p + 1 < end) ++p;
            ++p;
        }
        if (p < end) ++p;
    }
    return nullptr;
}

bool json_get_str(const char* p, const char* end, const char* key, std::string& out) {
    out.clear();
    const char* q = json_find_key(p, end, key);
    if (!q || q >= end || *q != '"') return false;
    ++q;
    while (q < end && *q != '"') {
        if (*q == '\\' && q + 1 < end) {
            ++q;
            char ch = *q;
            if (ch == 'n') ch = '\n';
            else if (ch == 'r') ch = '\r';
            else if (ch == 't') ch = '\t';
            out.push_back(ch);
        } else {
            out.push_back(*q);
        }
        ++q;
    }
    return q < end && *q == '"';
}

bool json_get_u64(const char* p, const char* end, const char* key, uint64_t& out) {
    const char* q = json_find_key(p, end, key);
    if (!q || q >= end) return false;
    if (*q == '"') ++q;
    if (q >= end || !std::isdigit(static_cast<unsigned char>(*q))) return false;
    char* stop = nullptr;
    unsigned long long v = std::strtoull(q, &stop, 10);
    if (stop == q) return false;
    out = uint64_t(v);
    return true;
}

bool json_get_bool(const char* p, const char* end, const char* key, bool& out) {
    const char* q = json_find_key(p, end, key);
    if (!q || q >= end) return false;
    if (size_t(end - q) >= 4 && std::memcmp(q, "true", 4) == 0) { out = true; return true; }
    if (size_t(end - q) >= 5 && std::memcmp(q, "false", 5) == 0) { out = false; return true; }
    return false;
}

std::vector<std::string> json_get_str_array(const std::string& json, const char* key) {
    std::vector<std::string> out;
    const char* end = json.data() + json.size();
    const char* q = json_find_key(json.data(), end, key);
    if (!q || q >= end || *q != '[') return out;
    ++q;
    while (q < end && *q != ']') {
        while (q < end && *q != '"' && *q != ']') ++q;
        if (q >= end || *q != '"') break;
        ++q;
        std::string item;
        while (q < end && *q != '"') {
            if (*q == '\\' && q + 1 < end) ++q;
            item.push_back(*q++);
        }
        if (q < end && *q == '"') ++q;
        if (!item.empty()) out.push_back(std::move(item));
    }
    return out;
}

std::string json_escape(const std::string& s) {
    std::string out = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { out.push_back('\\'); out.push_back(char(c)); }
        else if (c >= 0x20) out.push_back(char(c));
    }
    out.push_back('"');
    return out;
}

// ---- HTTPS transport (WinHTTP on Windows, curl on POSIX)

int http_request(const std::string& method, const std::string& path, const std::string& content_type,
                 const std::string& bearer, const std::string* body, std::string& resp) {
    resp.clear();
    const std::string url = base_url() + path;
    const std::string chdr = client_header();

#if defined(_WIN32)
    auto to_wide = [](const std::string& s) {
        int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
        std::wstring w(n > 0 ? size_t(n - 1) : 0, L'\0');
        if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
        return w;
    };
    std::wstring wurl = to_wide(url);
    URL_COMPONENTSW uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{}, upath[512]{};
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = upath; uc.dwUrlPathLength = 512;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) return -1;

    HINTERNET hSess = WinHttpOpen(L"SuperstarsRecomp-OpenPak", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSess) return -1;
    WinHttpSetTimeouts(hSess, 10000, 10000, 15000, 15000);
    HINTERNET hConn = WinHttpConnect(hSess, host, uc.nPort, 0);
    if (!hConn) { WinHttpCloseHandle(hSess); return -1; }
    std::wstring wm = to_wide(method);
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hReq = WinHttpOpenRequest(hConn, wm.c_str(), upath, nullptr, WINHTTP_NO_REFERER,
                                        WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!hReq) { WinHttpCloseHandle(hConn); WinHttpCloseHandle(hSess); return -1; }

    std::string hdrs = "X-OpenPak-Client: " + chdr + "\r\nAccept: application/json\r\n";
    if (!content_type.empty()) hdrs += "Content-Type: " + content_type + "\r\n";
    if (!bearer.empty()) hdrs += "Authorization: Bearer " + bearer + "\r\n";
    std::wstring whdrs = to_wide(hdrs);
    WinHttpAddRequestHeaders(hReq, whdrs.c_str(), DWORD(-1), WINHTTP_ADDREQ_FLAG_ADD);

    DWORD blen = body ? DWORD(body->size()) : 0;
    int status = -1;
    if (WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                           blen ? const_cast<char*>(body->data()) : WINHTTP_NO_REQUEST_DATA, blen, blen, 0) &&
        WinHttpReceiveResponse(hReq, nullptr)) {
        DWORD sc = 0, sclen = sizeof(sc);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &sc, &sclen, WINHTTP_NO_HEADER_INDEX))
            status = int(sc);
        for (;;) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0) break;
            char tmp[4096];
            DWORD rd = 0;
            if (!WinHttpReadData(hReq, tmp, std::min<DWORD>(avail, sizeof(tmp)), &rd) || rd == 0) break;
            if (resp.size() < 256 * 1024) resp.append(tmp, rd);
        }
    }
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSess);
    return status;
#else
    int out_p[2], in_p[2] = {-1, -1};
    if (pipe(out_p) != 0) return -1;
    if (body && pipe(in_p) != 0) { close(out_p[0]); close(out_p[1]); return -1; }

    std::string hdr_client = "X-OpenPak-Client: " + chdr;
    std::string hdr_ct = "Content-Type: " + content_type;
    std::string hdr_auth = "Authorization: Bearer " + bearer;
    std::vector<const char*> argv;
    argv.push_back("curl");
    argv.push_back("-sS");
    if (url.rfind("https://", 0) == 0) {
        argv.push_back("--proto"); argv.push_back("=https");
        argv.push_back("--proto-redir"); argv.push_back("=https");
    }
    argv.push_back("--connect-timeout"); argv.push_back("10");
    argv.push_back("--max-time"); argv.push_back("20");
    argv.push_back("-X"); argv.push_back(method.c_str());
    argv.push_back("-H"); argv.push_back(hdr_client.c_str());
    argv.push_back("-H"); argv.push_back("Accept: application/json");
    if (!content_type.empty()) { argv.push_back("-H"); argv.push_back(hdr_ct.c_str()); }
    if (!bearer.empty()) { argv.push_back("-H"); argv.push_back(hdr_auth.c_str()); }
    if (body) { argv.push_back("--data-binary"); argv.push_back("@-"); }
    argv.push_back("-w"); argv.push_back("\n%{http_code}");
    argv.push_back("--"); argv.push_back(url.c_str());
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]);
        close(out_p[1]);
        if (body) { close(in_p[0]); close(in_p[1]); }
        return -1;
    }
    if (pid == 0) {
        dup2(out_p[1], STDOUT_FILENO);
        close(out_p[0]);
        close(out_p[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        if (body) {
            dup2(in_p[0], STDIN_FILENO);
            close(in_p[0]);
            close(in_p[1]);
        }
#ifdef __APPLE__
        execv("/usr/bin/curl", const_cast<char* const*>(argv.data()));
#else
        execvp("curl", const_cast<char* const*>(argv.data()));
#endif
        _exit(127);
    }
    close(out_p[1]);
    if (body) close(in_p[0]);
    if (body) {
        size_t off = 0;
        while (off < body->size()) {
            ssize_t wr = write(in_p[1], body->data() + off, body->size() - off);
            if (wr <= 0) break;
            off += size_t(wr);
        }
        close(in_p[1]);
    }
    std::string raw;
    char tmp[4096];
    for (;;) {
        ssize_t rd = read(out_p[0], tmp, sizeof(tmp));
        if (rd <= 0) break;
        if (raw.size() < 256 * 1024) raw.append(tmp, size_t(rd));
    }
    close(out_p[0]);
    int wstatus = 0;
    while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {}
    const size_t nl = raw.rfind('\n');
    if (nl == std::string::npos) return -1;
    int code = std::atoi(raw.c_str() + nl + 1);
    resp = raw.substr(0, nl);
    return (WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0 && code > 0) ? code : -1;
#endif
}

void open_browser(const std::string& url) {
#if defined(_WIN32)
    int n = MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? size_t(n - 1) : 0, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, w.data(), n);
    ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__ANDROID__)
    (void)url;
#elif defined(__APPLE__)
    const char* argv[] = {"open", url.c_str(), nullptr};
    pid_t pid = fork();
    if (pid == 0) {
        execv("/usr/bin/open", const_cast<char* const*>(argv));
        _exit(127);
    } else if (pid > 0) {
        waitpid(pid, nullptr, WNOHANG);
    }
#else
    const char* argv[] = {"xdg-open", url.c_str(), nullptr};
    pid_t pid = fork();
    if (pid == 0) {
        execvp("xdg-open", const_cast<char* const*>(argv));
        _exit(127);
    } else if (pid > 0) {
        waitpid(pid, nullptr, WNOHANG);
    }
#endif
}

std::string token_path() {
    if (g_data_root.empty()) return {};
    return g_data_root + "/openpak.json";
}

void save_locked() {
    const std::string path = token_path();
    if (path.empty()) return;
    const std::string tmp = path + ".tmp";
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return;
    f << "{\n"
      << "  \"enabled\": " << (g_enabled ? "true" : "false") << ",\n"
      << "  \"access_token\": " << json_escape(g_access_token) << ",\n"
      << "  \"refresh_token\": " << json_escape(g_refresh_token) << ",\n"
      << "  \"expires_at\": " << g_access_exp << ",\n"
      << "  \"handle\": " << json_escape(g_handle) << ",\n"
      << "  \"display_name\": " << json_escape(g_display_name) << ",\n"
      << "  \"friend_code\": " << json_escape(g_friend_code) << ",\n"
      << "  \"pid\": " << g_pid << "\n}\n";
    f.close();
#if !defined(_WIN32)
    chmod(tmp.c_str(), 0600);
#endif
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        std::filesystem::rename(tmp, path, ec);
    }
}

void load_locked() {
    const std::string path = token_path();
    if (path.empty()) return;
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    std::ostringstream ss;
    ss << f.rdbuf();
    const std::string buf = ss.str();
    const char* p = buf.data();
    const char* end = p + buf.size();
    bool en = false;
    if (json_get_bool(p, end, "enabled", en)) g_enabled = en;
    json_get_str(p, end, "access_token", g_access_token);
    json_get_str(p, end, "refresh_token", g_refresh_token);
    uint64_t exp = 0, pid = 0;
    if (json_get_u64(p, end, "expires_at", exp)) g_access_exp = int64_t(exp);
    json_get_str(p, end, "handle", g_handle);
    json_get_str(p, end, "display_name", g_display_name);
    json_get_str(p, end, "friend_code", g_friend_code);
    if (json_get_u64(p, end, "pid", pid)) g_pid = pid;
}

void ensure_endpoints_fresh() {
    {
        std::lock_guard lk(g_mu);
        if (g_endpoints_loaded && now_epoch() - g_endpoints_at < 300) return;
    }
    std::string resp;
    if (http_request("GET", "/api/recomp/v1/endpoints", "", "", nullptr, resp) == 200)
        parse_endpoints_json(resp);
}

void ensure_pins_fresh() {
    {
        std::lock_guard lk(g_mu);
        if (g_pins_loaded && !g_pins.empty() && now_epoch() - g_pins_at < 300) return;
    }
    std::string resp;
    if (http_request("GET", "/api/recomp/v1/tls-pins", "", "", nullptr, resp) == 200)
        parse_pins_json(resp);
}

bool refresh_access_if_needed(std::string& out_access) {
    std::string refresh;
    {
        std::lock_guard lk(g_mu);
        if (!g_access_token.empty() && now_epoch() + 60 < g_access_exp) {
            out_access = g_access_token;
            return true;
        }
        refresh = g_refresh_token;
    }
    if (refresh.empty()) return false;
    const std::string body = "grant_type=refresh_token&client_id=" + std::string(kClientId) +
                             "&refresh_token=" + url_encode(refresh);
    std::string resp;
    if (http_request("POST", "/oauth/token", "application/x-www-form-urlencoded", "", &body, resp) != 200)
        return false;
    std::string acc, nref;
    uint64_t exp_in = 3600;
    const char* p = resp.data();
    const char* end = p + resp.size();
    if (!json_get_str(p, end, "access_token", acc) || acc.empty()) return false;
    json_get_str(p, end, "refresh_token", nref);
    json_get_u64(p, end, "expires_in", exp_in);

    std::lock_guard lk(g_mu);
    g_access_token = acc;
    if (!nref.empty()) g_refresh_token = nref;
    g_access_exp = now_epoch() + int64_t(exp_in);
    save_locked();
    out_access = g_access_token;
    return true;
}

void fetch_me(const std::string& access) {
    std::string resp;
    if (http_request("GET", "/api/recomp/v1/me", "", access, nullptr, resp) != 200) return;
    const char* p = resp.data();
    const char* end = p + resp.size();
    std::string handle, dname, fc;
    uint64_t pid = 0;
    json_get_str(p, end, "handle", handle);
    json_get_str(p, end, "display_name", dname);
    json_get_str(p, end, "friend_code", fc);
    json_get_u64(p, end, "pid", pid);
    std::lock_guard lk(g_mu);
    if (!handle.empty()) g_handle = handle;
    if (!dname.empty()) g_display_name = dname;
    if (!fc.empty()) g_friend_code = fc;
    if (pid) g_pid = pid;
    save_locked();
}

void send_presence(const char* state) {
    std::string access;
    if (!refresh_access_if_needed(access)) return;
    const std::string body = std::string("{\"state\":\"") + state + "\",\"app_id\":\"" + kMpsTitleId +
                             "\",\"os\":\"" + os_name() + "\"}";
    std::string resp;
    http_request("POST", "/api/recomp/v1/presence", "application/json", access, &body, resp);
}

bool query_param(std::string_view q, std::string_view key, std::string& out) {
    size_t pos = 0;
    while (pos < q.size()) {
        size_t amp = q.find('&', pos);
        std::string_view seg = (amp == std::string_view::npos) ? q.substr(pos) : q.substr(pos, amp - pos);
        if (seg.size() > key.size() && seg.substr(0, key.size()) == key && seg[key.size()] == '=') {
            out = url_decode(seg.substr(key.size() + 1));
            return true;
        }
        if (amp == std::string_view::npos) break;
        pos = amp + 1;
    }
    return false;
}

}  // namespace

std::string base64url(const uint8_t* data, size_t len) {
    static constexpr char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t a = data[i];
        uint32_t b = (i + 1 < len) ? data[i + 1] : 0;
        uint32_t c = (i + 2 < len) ? data[i + 2] : 0;
        uint32_t v = (a << 16) | (b << 8) | c;
        out.push_back(tbl[(v >> 18) & 0x3F]);
        out.push_back(tbl[(v >> 12) & 0x3F]);
        if (i + 1 < len) out.push_back(tbl[(v >> 6) & 0x3F]);
        if (i + 2 < len) out.push_back(tbl[v & 0x3F]);
    }
    return out;
}

std::string pkce_challenge(const std::string& verifier) {
    if (verifier.empty()) return {};
    auto digest = sha256(reinterpret_cast<const uint8_t*>(verifier.data()), verifier.size());
    return base64url(digest.data(), digest.size());
}

bool parse_endpoints_json(const std::string& json) {
    const char* p = json.data();
    const char* end = p + json.size();
    std::string srv, nat;
    const bool got_srv = json_get_str(p, end, "server", srv) && !srv.empty();
    const bool got_nat = json_get_str(p, end, "nat", nat) && !nat.empty();
    auto doms = json_get_str_array(json, "domains");
    if (!got_srv && doms.empty()) return false;
    std::lock_guard lk(g_mu);
    if (got_srv) g_server_host = srv;
    if (got_nat) g_nat_host = nat;
    if (!doms.empty()) g_domains = std::move(doms);
    g_endpoints_loaded = true;
    g_endpoints_at = now_epoch();
    return true;
}

bool parse_pins_json(const std::string& json) {
    auto raw = json_get_str_array(json, "pins");
    std::vector<std::array<uint8_t, 32>> decoded;
    for (const auto& s : raw) {
        std::array<uint8_t, 32> d{};
        if (b64_decode_32(s, d)) decoded.push_back(d);
    }
    if (decoded.empty()) return false;
    std::lock_guard lk(g_mu);
    g_pins = std::move(decoded);
    g_pins_loaded = true;
    g_pins_at = now_epoch();
    return true;
}

std::vector<FriendInfo> parse_friends_json(const std::string& json, const std::string& title_id) {
    std::vector<FriendInfo> out;
    const char* end = json.data() + json.size();
    const char* q = json_find_key(json.data(), end, "friends");
    if (!q || q >= end || *q != '[') return out;
    ++q;
    const std::string target_app = lower_ascii(title_id);
    while (q < end && *q != ']') {
        while (q < end && *q != '{' && *q != ']') ++q;
        if (q >= end || *q != '{') break;
        const char* obj_start = q++;
        int depth = 1;
        while (q < end && depth > 0) {
            if (*q == '"') {
                ++q;
                while (q < end && *q != '"') { if (*q == '\\' && q + 1 < end) ++q; ++q; }
            } else if (*q == '{') ++depth;
            else if (*q == '}') --depth;
            if (q < end) ++q;
        }
        const char* obj_end = q;
        FriendInfo fi;
        uint64_t pid = 0;
        if (!json_get_u64(obj_start, obj_end, "pid", pid) || pid == 0) continue;
        fi.pid = pid;
        if (!json_get_str(obj_start, obj_end, "display_name", fi.username) || fi.username.empty())
            json_get_str(obj_start, obj_end, "handle", fi.username);
        std::string st, app;
        json_get_str(obj_start, obj_end, "state", st);
        json_get_str(obj_start, obj_end, "app_id", app);
        const std::string low_st = lower_ascii(st);
        if (low_st == "playing") fi.presence_status = 2;
        else if (low_st == "online") fi.presence_status = 1;
        else fi.presence_status = 0;
        fi.same_app = !app.empty() && lower_ascii(app) == target_app;
        out.push_back(std::move(fi));
    }
    return out;
}

bool extract_x509_spki_sha256(const uint8_t* der, size_t der_len, std::array<uint8_t, 32>& out) {
    auto next_tlv = [](const uint8_t* b, size_t len, size_t& off, uint8_t& tag,
                       const uint8_t*& val, size_t& vlen, size_t& tlv_start, size_t& tlv_len) -> bool {
        if (off >= len) return false;
        tlv_start = off;
        tag = b[off++];
        if (off >= len) return false;
        uint8_t lb = b[off++];
        size_t n = 0;
        if ((lb & 0x80) == 0) {
            n = lb;
        } else {
            int nb = lb & 0x7F;
            if (nb == 0 || nb > 4 || off + size_t(nb) > len) return false;
            for (int i = 0; i < nb; ++i) n = (n << 8) | b[off++];
        }
        if (off + n > len) return false;
        val = b + off;
        vlen = n;
        tlv_len = (off - tlv_start) + n;
        off += n;
        return true;
    };
    size_t off = 0, clen = 0, tlen = 0, s0 = 0, l0 = 0;
    uint8_t tag = 0;
    const uint8_t *cval = nullptr, *tval = nullptr;
    if (!next_tlv(der, der_len, off, tag, cval, clen, s0, l0) || tag != 0x30) return false;
    size_t coff = 0;
    if (!next_tlv(cval, clen, coff, tag, tval, tlen, s0, l0) || tag != 0x30) return false;
    size_t toff = 0;
    if (toff < tlen && tval[toff] == 0xA0) {
        const uint8_t* v = nullptr; size_t vl = 0;
        if (!next_tlv(tval, tlen, toff, tag, v, vl, s0, l0)) return false;
    }
    for (int i = 0; i < 5; ++i) {
        const uint8_t* v = nullptr; size_t vl = 0;
        if (!next_tlv(tval, tlen, toff, tag, v, vl, s0, l0)) return false;
    }
    const uint8_t* v = nullptr; size_t vl = 0; size_t spki_start = 0, spki_len = 0;
    if (!next_tlv(tval, tlen, toff, tag, v, vl, spki_start, spki_len) || tag != 0x30) return false;
    out = sha256(tval + spki_start, spki_len);
    return true;
}

bool verify_spki_sha256(const std::array<uint8_t, 32>& digest) {
    ensure_pins_fresh();
    std::lock_guard lk(g_mu);
    for (const auto& p : g_pins) {
        if (p == digest) return true;
    }
    return false;
}

bool is_switch_host(const std::string& host) {
    if (host.empty()) return false;
    const std::string low = lower_ascii(host);
    std::lock_guard lk(g_mu);
    for (const auto& d : g_domains) {
        if (ends_with_domain(low, d)) return true;
    }
    return false;
}

std::string redirect_target_host(const std::string& host, bool& is_nat) {
    is_nat = false;
    if (!is_switch_host(host)) return {};
    ensure_endpoints_fresh();
    const std::string low = lower_ascii(host);
    const bool nncs2 = (low.rfind("nncs2-", 0) == 0 || low.rfind("nncs2.", 0) == 0);
    std::lock_guard lk(g_mu);
    if (nncs2) {
        is_nat = true;
        return g_nat_host;
    }
    if (low.rfind("nncs1-", 0) == 0 || low.rfind("nncs1.", 0) == 0) is_nat = true;
    return g_server_host;
}

void init(const std::string& data_root) {
    std::lock_guard lk(g_mu);
    if (!data_root.empty()) g_data_root = data_root;
    load_locked();
    if (env_selects_openpak()) g_enabled = true;
}

void shutdown() {
    g_login_cancel.store(true);
    if (g_hb_running.load()) {
        g_hb_stop.store(true);
        if (g_hb_thread.joinable()) g_hb_thread.join();
    }
}

Status status() {
    std::lock_guard lk(g_mu);
    Status s;
    s.enabled = g_enabled || env_selects_openpak();
    s.signed_in = !g_access_token.empty() || !g_refresh_token.empty();
    s.login_in_progress = g_login_busy.load();
    s.pid = g_pid;
    s.handle = g_handle;
    s.display_name = g_display_name;
    s.friend_code = g_friend_code;
    s.last_error = g_last_error;
    return s;
}

bool is_active() {
    std::lock_guard lk(g_mu);
    return g_enabled || env_selects_openpak();
}

void set_enabled(bool enabled) {
    std::lock_guard lk(g_mu);
    g_enabled = enabled;
    save_locked();
}

bool begin_oauth_login() {
    bool expected = false;
    if (!g_login_busy.compare_exchange_strong(expected, true)) return false;
    g_login_cancel.store(false);
    {
        std::lock_guard lk(g_mu);
        g_last_error.clear();
    }
    std::thread([] {
#if defined(_WIN32)
        WSADATA wd{};
        WSAStartup(MAKEWORD(2, 2), &wd);
        using Sock = SOCKET;
        constexpr Sock kBad = INVALID_SOCKET;
        auto close_s = [](Sock s) { closesocket(s); };
#else
        using Sock = int;
        constexpr Sock kBad = -1;
        auto close_s = [](Sock s) { close(s); };
#endif
        uint8_t rv[32]{}, rs[16]{};
        if (!fill_random(rv, sizeof(rv)) || !fill_random(rs, sizeof(rs))) {
            std::lock_guard lk(g_mu);
            g_last_error = "Could not generate random PKCE verifier";
            g_login_busy.store(false);
            return;
        }
        const std::string verifier = base64url(rv, sizeof(rv));
        const std::string challenge = pkce_challenge(verifier);
        const std::string state = base64url(rs, sizeof(rs));

        Sock srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv == kBad) {
            std::lock_guard lk(g_mu);
            g_last_error = "Could not open loopback listener";
            g_login_busy.store(false);
            return;
        }
        int one = 1;
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof(one));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(srv, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(srv, 4) != 0) {
            close_s(srv);
            std::lock_guard lk(g_mu);
            g_last_error = "Could not bind 127.0.0.1 callback port";
            g_login_busy.store(false);
            return;
        }
        socklen_t alen = sizeof(addr);
        getsockname(srv, reinterpret_cast<sockaddr*>(&addr), &alen);
        const int port = int(ntohs(addr.sin_port));

        const std::string redirect = "http://127.0.0.1:" + std::to_string(port) + "/callback";
        const std::string auth_url =
            base_url() + "/oauth/authorize?response_type=code&client_id=" + kClientId +
            "&redirect_uri=" + url_encode(redirect) +
            "&scope=identity+friends+presence+game:switch+bcat&code_challenge=" + challenge +
            "&code_challenge_method=S256&state=" + state;
        open_browser(auth_url);

        std::string code, got_state, oauth_err;
        bool got_cb = false;
        const int64_t deadline = now_epoch() + 180;
        while (!g_login_cancel.load() && now_epoch() < deadline && !got_cb) {
#if defined(_WIN32)
            fd_set rfds; FD_ZERO(&rfds); FD_SET(srv, &rfds);
            timeval tv{0, 250000};
            if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) continue;
#else
            pollfd pfd{srv, POLLIN, 0};
            if (poll(&pfd, 1, 250) <= 0) continue;
#endif
            Sock c = accept(srv, nullptr, nullptr);
            if (c == kBad) continue;
            char req[4096]{};
            int rn = recv(c, req, int(sizeof(req) - 1), 0);
            if (rn > 0) {
                char m[16]{}, target[1024]{};
                if (std::sscanf(req, "%15s %1023s", m, target) == 2 && std::strncmp(target, "/callback?", 10) == 0) {
                    std::string_view q(target + 10);
                    query_param(q, "code", code);
                    query_param(q, "state", got_state);
                    query_param(q, "error", oauth_err);
                    got_cb = true;
                    const char* html = oauth_err.empty()
                        ? "<!doctype html><html><body style='font-family:sans-serif;text-align:center;margin-top:60px'><h2>Signed in to OpenPak</h2><p>You can close this tab and return to Mario Party Superstars.</p></body></html>"
                        : "<!doctype html><html><body style='font-family:sans-serif;text-align:center;margin-top:60px'><h2>Sign-in cancelled</h2><p>You can close this tab.</p></body></html>";
                    std::string http = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
                                       std::to_string(std::strlen(html)) + "\r\nConnection: close\r\n\r\n" + html;
                    send(c, http.data(), int(http.size()), 0);
                }
            }
            close_s(c);
        }
        close_s(srv);

        if (g_login_cancel.load()) { g_login_busy.store(false); return; }
        if (!got_cb || !oauth_err.empty() || code.empty() || got_state != state) {
            std::lock_guard lk(g_mu);
            g_last_error = !oauth_err.empty() ? oauth_err : (!got_cb ? "Sign-in timed out" : "Invalid OAuth state");
            g_login_busy.store(false);
            return;
        }
        const std::string body = "grant_type=authorization_code&client_id=" + std::string(kClientId) +
                                 "&code=" + url_encode(code) + "&redirect_uri=" + url_encode(redirect) +
                                 "&code_verifier=" + verifier;
        std::string resp;
        int sc = http_request("POST", "/oauth/token", "application/x-www-form-urlencoded", "", &body, resp);
        std::string acc, ref;
        uint64_t exp_in = 3600;
        const char* p = resp.data();
        const char* end = p + resp.size();
        if (sc != 200 || !json_get_str(p, end, "access_token", acc) || acc.empty()) {
            std::lock_guard lk(g_mu);
            g_last_error = "Token exchange failed (HTTP " + std::to_string(sc) + ")";
            g_login_busy.store(false);
            return;
        }
        json_get_str(p, end, "refresh_token", ref);
        json_get_u64(p, end, "expires_in", exp_in);
        {
            std::lock_guard lk(g_mu);
            g_access_token = acc;
            g_refresh_token = ref;
            g_access_exp = now_epoch() + int64_t(exp_in);
            g_cached_jwt.clear();
            g_cached_jwt_exp = 0;
            g_enabled = true;
            g_last_error.clear();
            save_locked();
        }
        fetch_me(acc);
        ensure_endpoints_fresh();
        ensure_pins_fresh();
        start_session_heartbeat();
        g_login_busy.store(false);
    }).detach();
    return true;
}

void cancel_oauth_login() { g_login_cancel.store(true); }

void sign_out() {
    std::string ref;
    {
        std::lock_guard lk(g_mu);
        ref = g_refresh_token;
        g_access_token.clear();
        g_refresh_token.clear();
        g_cached_jwt.clear();
        g_access_exp = 0;
        g_cached_jwt_exp = 0;
        g_handle.clear();
        g_display_name.clear();
        g_friend_code.clear();
        g_pid = 0;
        g_last_error.clear();
        save_locked();
    }
    if (!ref.empty()) {
        const std::string body = "token=" + url_encode(ref) + "&client_id=" + kClientId;
        std::string resp;
        http_request("POST", "/oauth/revoke", "application/x-www-form-urlencoded", "", &body, resp);
    }
}

std::string get_baas_id_token(const std::string& title_id) {
    {
        std::lock_guard lk(g_mu);
        if (!g_cached_jwt.empty() && now_epoch() + 60 < g_cached_jwt_exp) return g_cached_jwt;
    }
    std::string access;
    if (!refresh_access_if_needed(access)) return {};
    const std::string body = "{\"title_id\":\"" + title_id + "\",\"os\":\"" + os_name() + "\"}";
    std::string resp;
    if (http_request("POST", "/api/recomp/v1/switch/id-token", "application/json", access, &body, resp) != 200)
        return {};
    std::string jwt;
    uint64_t pid = 0, exp_in = 3600;
    const char* p = resp.data();
    const char* end = p + resp.size();
    if (!json_get_str(p, end, "id_token", jwt) || jwt.empty()) return {};
    json_get_u64(p, end, "pid", pid);
    json_get_u64(p, end, "expires_in", exp_in);

    std::lock_guard lk(g_mu);
    g_cached_jwt = jwt;
    g_cached_jwt_exp = now_epoch() + int64_t(exp_in);
    if (pid) g_pid = pid;
    return g_cached_jwt;
}

uint64_t current_pid() {
    std::lock_guard lk(g_mu);
    return g_pid;
}

void start_session_heartbeat() {
    if (!is_active()) return;
    bool expected = false;
    if (!g_hb_running.compare_exchange_strong(expected, true)) return;
    g_hb_stop.store(false);
    g_hb_thread = std::thread([] {
        ensure_endpoints_fresh();
        ensure_pins_fresh();
        while (!g_hb_stop.load()) {
            if (is_active() && status().signed_in) send_presence("playing");
            for (int i = 0; i < 45 && !g_hb_stop.load(); ++i)
                std::this_thread::sleep_for(std::chrono::seconds(1));
        }
        if (status().signed_in) send_presence("offline");
        g_hb_running.store(false);
    });
}

std::vector<FriendInfo> get_friends() {
    {
        std::lock_guard lk(g_mu);
        if (now_epoch() - g_friends_at < 15) return g_cached_friends;
    }
    std::string access;
    if (!refresh_access_if_needed(access)) return {};
    std::string resp;
    if (http_request("GET", "/api/recomp/v1/friends", "", access, nullptr, resp) != 200) return {};
    auto parsed = parse_friends_json(resp, kMpsTitleId);
    std::lock_guard lk(g_mu);
    g_cached_friends = parsed;
    g_friends_at = now_epoch();
    return g_cached_friends;
}

}  // namespace nx::openpak
