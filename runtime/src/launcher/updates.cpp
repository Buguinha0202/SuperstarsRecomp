// SuperWonders Update (launcher/updates.h): the launcher's UPDATES page, the check, and the install. After Savage Wind's SW
// Update (github.com/Revivedx/SavageWindRecomp, MIT: runtime/platform/windows_update.c, runtime/post_update.c), with its
// plain logic ported as launcher/update_core.c and its SHA-256 / P-256 as launcher/update_crypto.c.
//
// What it does, and the only things it does:
//   - asks GitHub for the list of releases of the repository in update.ini (next to the program) and picks the newest
//     one newer than this copy (VERSION) with this platform's file: SuperWonders-v<version>-Windows-x64.zip,
//     SuperWonders-v<version>-Linux-x64.AppImage (the Linux release; a portable SuperWonders-v<version>-Linux-x64.tar.gz
//     updates as Windows does). Pre-releases only for a copy that is one.
//   - an AppImage is replaced as one file, in place (launcher/update_appimage.c, Savage Wind's): downloaded next to
//     it, checked, started once (--update-health), swapped in, the old one kept as <file>.old until the next start.
//   - downloads it and checks it against the SHA-256 GitHub publishes for it (required), and against its .sig when a
//     release key is set: the repository owner's public key, in update.ini (pubkey=) or built in
//     (SUPERWONDERS_UPDATE_PUBKEY). ECDSA P-256, X then Y in hex: tools/sign_update.py --public. With a key, a release
//     without a .sig, or with one that doesn't check out, is never installed; without one, the SHA-256 alone.
//     docs/RELEASES.md says how an owner makes the key and signs releases.
//   - unpacks it to update/staging with the system's tar, and checks every file against the release's file list
//     (superwonders-manifest.txt: size, SHA-256, a safe relative path)
//   - moves the old files to update/backup and the new ones into place, keeping a journal: if anything fails, or the
//     install is cut off, the files go back as they were (at once, or at the next start)
//   - starts the new version's launcher, which builds the game code again if the new game-build kit needs it
// It never touches anything the old and new file lists don't name: the data folder (saves, settings, the game code
// built from the player's files), mods, and anything else a player keeps here are left alone.
//
// Off when there is no repository in update.ini (the default: nothing is published yet), and when a launcher installed
// this copy and updates it (update_core.c uc_launcher_installed, SUPERWONDERS_MANAGED=<name>, RETCOMM_HOME).
//
// Test hooks: SUPERWONDERS_UPDATE_REPO=<owner/name> (instead of update.ini), SUPERWONDERS_UPDATE_API=<base URL> (a local
// mock of api.github.com: tools/mock_release.py; an http URL is allowed only on 127.0.0.1 / localhost, and then the
// downloads may come from there too), SUPERWONDERS_UPDATE_AS=<version> (pretend to be that version),
// SUPERWONDERS_UPDATE_TEST=check|apply (the launcher checks, or checks and installs, at once).
#include "launcher/updates.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

#include <nx/gamelib.h>
#include <nx/runtime.h>

#include "imgui.h"
#include "launcher/update_core.h"
#include "launcher/update_crypto.h"
#if !defined(_WIN32)
#include "launcher/update_appimage.h"
#endif
#include "overlay/option_rows.h"
#include "overlay/overlay.h"
#include "overlay/overlay_ui.h"
#include "platform.h"

namespace fs = std::filesystem;

namespace nx::launcher {

namespace {

namespace rows = overlay::rows;
namespace ui = overlay::ui;

#if defined(_WIN32)
bool appimage() { return false; }
#else
bool appimage() { return appimage_path() != nullptr; }  // (only when $APPIMAGE is this program's own)
#endif
const char* suffix() {
#if defined(_WIN32)
    return "-Windows-x64.zip";
#else
    return appimage() ? "-Linux-x64.AppImage" : "-Linux-x64.tar.gz";
#endif
}

constexpr const char* kManifest = "mps-manifest.txt";

fs::path u8(const std::string& s) { return fs::path(reinterpret_cast<const char8_t*>(s.c_str())); }
std::string str(const fs::path& p) {
    auto s = p.u8string();
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}
std::string env(const char* n) {
    const char* e = std::getenv(n);
    return e ? e : "";
}
bool read_text(const fs::path& p, std::string& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    std::stringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

// ---- where things are ----
fs::path prog() { return u8(program_dir()); }
// The download and the journal: next to the program, or in the data folder for an AppImage (its folder is the
// AppImage's read-only mount).
fs::path work() { return appimage() ? u8(plat::data_root()) / "update" : prog() / "update"; }

std::string current_version() {
    std::string v = env("SUPERWONDERS_UPDATE_AS");
    return v.empty() ? NX_VERSION_STRING : v;
}

std::string repo() {
    std::string r = env("SUPERWONDERS_UPDATE_REPO");
    if (!r.empty()) return r;
    std::ifstream f(prog() / "update.ini");
    if (!f) return "Buguinha0202/SuperstarsRecomp";
    bool saw_repo = false;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("repo=", 0) == 0) {
            r = line.substr(5);
            saw_repo = true;
        }
    }
    return saw_repo ? r : "Buguinha0202/SuperstarsRecomp";
}

// The repository owner's release key: built in (SUPERWONDERS_UPDATE_PUBKEY), else update.ini's pubkey=. "" when there
// is none (the SHA-256 alone is checked). *bad: update.ini names one that isn't 128 hex digits, and then nothing is
// installed rather than falling back to the checksum alone.
std::string pubkey(bool* bad = nullptr) {
    if (bad) *bad = false;
#ifdef SUPERWONDERS_UPDATE_PUBKEY
    return SUPERWONDERS_UPDATE_PUBKEY;
#else
    std::string k;
    std::ifstream f(prog() / "update.ini");
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("pubkey=", 0) == 0) k = line.substr(7);
    }
    uint8_t raw[64];
    if (!k.empty() && !uc_hex_decode(k.c_str(), raw, 64)) {
        if (bad) *bad = true;
        return {};
    }
    return k;
#endif
}

bool loopback(const std::string& url) {
    for (const char* p : {"http://127.0.0.1:", "http://127.0.0.1/", "http://localhost:", "http://localhost/"})
        if (url.rfind(p, 0) == 0) return true;
    return false;
}

std::string api_base() {
    std::string a = env("SUPERWONDERS_UPDATE_API");
    if (!a.empty() && loopback(a)) return a;
    if (!a.empty()) log("update: SUPERWONDERS_UPDATE_API=%s is not a local address: ignored", a.c_str());
    return "https://api.github.com";
}

// Downloads only from GitHub over HTTPS, or from the local mock when the API is one.
bool allowed_url(const std::string& url) {
    if (loopback(api_base()) && loopback(url)) return true;
    for (const char* p : {"https://github.com/", "https://objects.githubusercontent.com/",
                          "https://release-assets.githubusercontent.com/", "https://api.github.com/"})
        if (url.rfind(p, 0) == 0) return true;
    return false;
}

// ---- a launcher installed this copy? ----
std::string managed_by() {
    std::string m = env("SUPERWONDERS_MANAGED");
    if (!m.empty() && m != "0") return m;
#if defined(_WIN32)
    const fs::path dir = prog();
#else
    const fs::path dir = appimage() ? u8(appimage_path()).parent_path() : prog();
#endif
    const fs::path up = dir.parent_path();
    auto has = [](const char* d, const char* name) {
        std::error_code ec;
        return fs::exists(u8(d) / name, ec);
    };
    std::string retro = env("RETCOMM_HOME");
    if (!retro.empty()) {
        std::string d = str(dir), r = str(u8(retro) / "apps");
        std::replace(d.begin(), d.end(), '\\', '/'), std::replace(r.begin(), r.end(), '\\', '/');
        if (d.rfind(r + "/", 0) == 0) return "Retro Launcher";
    }
    const std::string rl = env("RECOMPLAUNCHER");
    const char* who = uc_launcher_installed(str(dir).c_str(), up == dir ? "" : str(up).c_str(), has, rl.c_str());
    return who ? who : "";
}

// ---- HTTP: GET into a string or a file, with progress ----
#if defined(_WIN32)
std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(size_t(std::max(1, n)) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

// to: a file, or null for `body`. false: why says what went wrong.
bool http_get(const std::string& url, std::string* body, const fs::path* to, std::atomic<float>* progress,
              uint64_t expect, std::string& why) {
    std::wstring w = wide(url);
    URL_COMPONENTS uc{sizeof uc};
    wchar_t host[256] = {}, path[4096] = {};
    uc.lpszHostName = host, uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path, uc.dwUrlPathLength = 4096;
    if (!WinHttpCrackUrl(w.c_str(), 0, 0, &uc)) return why = "bad address " + url, false;
    HINTERNET s = WinHttpOpen(L"SuperWonders-Update", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (s) WinHttpSetTimeouts(s, 10000, 10000, 15000, 30000);
    HINTERNET c = s ? WinHttpConnect(s, host, uc.nPort, 0) : nullptr;
    const bool tls = uc.nScheme == INTERNET_SCHEME_HTTPS;
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         tls ? WINHTTP_FLAG_SECURE : 0)
                    : nullptr;
    const wchar_t* hdrs =
        to ? WINHTTP_NO_ADDITIONAL_HEADERS : L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    DWORD status = 0, size = sizeof status;
    bool ok = r && WinHttpSendRequest(r, hdrs, DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(r, nullptr) &&
              WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                                  &status, &size, WINHTTP_NO_HEADER_INDEX);
    if (!ok) why = "no connection (error " + std::to_string(GetLastError()) + ")";
    else if (status != 200) ok = false, why = "the server answered " + std::to_string(status);
    std::ofstream out;
    if (ok && to) {
        out.open(*to, std::ios::binary | std::ios::trunc);
        if (!out) ok = false, why = "can't write " + str(*to);
    }
    uint64_t got = 0;
    for (DWORD n = 0; ok && WinHttpQueryDataAvailable(r, &n) && n;) {
        std::string chunk(n, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(r, chunk.data(), n, &read)) {
            ok = false, why = "the download was cut off";
            break;
        }
        chunk.resize(read);
        got += read;
        if (to) out.write(chunk.data(), std::streamsize(chunk.size()));
        else body->append(chunk);
        if (progress && expect) *progress = float(double(got) / double(expect));
    }
    for (HINTERNET h : {r, c, s})
        if (h) WinHttpCloseHandle(h);
    return ok;
}

int run_wait(const std::vector<std::string>& args) {
    std::wstring cmd;
    for (const std::string& a : args) cmd += (cmd.empty() ? L"\"" : L" \"") + wide(a) + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess), CloseHandle(pi.hThread);
    return int(code);
}

void start_detached(const std::vector<std::string>& args) {
    std::wstring cmd;
    for (const std::string& a : args) cmd += (cmd.empty() ? L"\"" : L" \"") + wide(a) + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, wide(str(prog())).c_str(), &si, &pi))
        CloseHandle(pi.hProcess), CloseHandle(pi.hThread);
}

std::string tar_program() {
    char sys[MAX_PATH] = "C:\\Windows\\System32";
    GetSystemDirectoryA(sys, MAX_PATH);
    return std::string(sys) + "\\tar.exe";  // (Windows 10 and later: bsdtar, which unpacks zips too)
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

void start_detached(const std::vector<std::string>& args) {
    if (fork() == 0) {
        setsid();
        if (fork() != 0) _exit(0);
        std::vector<char*> argv;
        for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        execv(argv[0], argv.data());
        _exit(127);
    }
}

// The system's curl (as Savage Wind's AppImage updater does): there is no HTTP library in the program.
bool http_get(const std::string& url, std::string* body, const fs::path* to, std::atomic<float>* progress,
              uint64_t expect, std::string& why) {
    const fs::path out = to ? *to : work() / "response.json";
    std::error_code ec;
    fs::create_directories(out.parent_path(), ec);
    std::atomic<bool> done{false};
    std::thread watch([&] {  // progress: the file's size against the size GitHub gave
        while (!done && progress && expect) {
            std::error_code e2;
            const uint64_t n = fs::exists(out, e2) ? fs::file_size(out, e2) : 0;
            *progress = float(double(n) / double(expect));
            usleep(100000);
        }
    });
    const int code = run_wait({"curl", "-fsSL", "--proto", "=https,http", "--max-time", "1800", "-H",
                               "Accept: application/vnd.github+json", "-A", "SuperWonders-Update", "-o", str(out), url});
    done = true;
    watch.join();
    if (code != 0) {
        why = code == 127 || code < 0 ? "curl isn't installed" : "the download failed (curl exit " + std::to_string(code) + ")";
        return false;
    }
    if (body && !read_text(out, *body)) return why = "can't read the answer", false;
    return true;
}

std::string tar_program() { return "tar"; }
#endif

// ---- the state the page shows ----
enum class St { Off, Managed, Idle, Checking, Current, Available, Applying, Restarting, Failed };
struct State {
    std::mutex lock;
    St st = St::Idle;
    std::string message;  // what happened / why
    std::string managed;
    UcRelease rel{};
    std::atomic<float> progress{0};
    std::atomic<bool> running{false};
    std::string step;
    std::thread worker;
    bool auto_check = true;  // launcher.ini update_check
};
State g;

void set(St st, const std::string& msg = "") {
    std::lock_guard lk(g.lock);
    g.st = st, g.message = msg;
    log("update: %s", msg.empty() ? "state changed" : msg.c_str());
}

void set_step(const std::string& step, float progress = -1.0f) {
    std::lock_guard lk(g.lock);
    g.step = step;
    if (progress >= 0.0f) g.progress = progress;
}

// ---- the journal: what moved where, so a cut-off install can be undone ----
fs::path journal_path() { return work() / "journal.txt"; }

void undo(const std::vector<std::string>& lines) {
    std::error_code ec;
    for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
        const std::string& l = *it;
        if (l.size() < 3) continue;
        const fs::path rel = u8(l.substr(2));
        if (l[0] == 'n') fs::remove(prog() / rel, ec);                                   // a new file placed: removed
        if (l[0] == 'b') fs::rename(work() / "backup" / rel, prog() / rel, ec);         // an old one moved: put back
    }
}

std::vector<std::string> read_journal() {
    std::vector<std::string> lines;
    std::ifstream f(journal_path());
    for (std::string l; std::getline(f, l);)
        if (!l.empty()) lines.push_back(l);
    return lines;
}

// At start: finish or undo an install (post_update.c in Savage Wind).
void tidy_at_start() {
    std::error_code ec;
#if !defined(_WIN32)
    if (appimage() && appimage_has_old()) {  // (this is the new version, running: the old file goes)
        appimage_remove_old();
        log("update: the update to %s finished; removed the previous AppImage", NX_VERSION_STRING);
    }
#endif
    if (!fs::exists(journal_path(), ec)) return;
    std::vector<std::string> lines = read_journal();
    if (!lines.empty() && lines.back() == "done") {
        fs::remove_all(work(), ec);  // the new version runs: the old files and the download go
        log("update: the update to %s finished; removed the previous version's files", NX_VERSION_STRING);
    } else {
        undo(lines);  // cut off halfway (a crash, a power cut): the previous version back
        fs::remove_all(work(), ec);
        log("update: an update was cut off; the previous version was put back (%zu steps undone)", lines.size());
    }
}

// ---- the check ----
void check_now() {
    const std::string r = repo();
    if (r.empty()) return set(St::Off, "no release repository is set for this build (update.ini)");
    set(St::Checking, "checking " + r);
    std::string json, why;
    const std::string url = api_base() + "/repos/" + r + "/releases?per_page=30";
    if (!http_get(url, &json, nullptr, nullptr, 0, why)) return set(St::Failed, "couldn't check for updates: " + why);
    UcRelease rel{};
    int skipped = 0;
    bool bad_key = false;
    const bool need_sig = !pubkey(&bad_key).empty();
    if (bad_key) return set(St::Failed, "update.ini's pubkey isn't a release key (128 hex digits): no updates until it's fixed");
    switch (uc_pick_release(json.c_str(), current_version().c_str(), suffix(), need_sig, &rel, &skipped)) {
        case UC_PICK_BAD_JSON: return set(St::Failed, "the answer wasn't GitHub's list of releases");
        case UC_PICK_CURRENT:
            return set(St::Current, skipped ? "a newer release has no checksum" + std::string(need_sig ? " or signature" : "") +
                                                  ", so it isn't offered"
                                            : "this is the newest version");
        case UC_PICK_UPDATE: {
            std::lock_guard lk(g.lock);
            g.rel = rel;
        }
            return set(St::Available, std::string("version ") + rel.version + " is available");
    }
}

// ---- the install ----
bool sha256_hex(const fs::path& p, char out[65]) {
    uint8_t h[32];
#if defined(_WIN32)
    struct ShaAlg {
        BCRYPT_ALG_HANDLE alg = nullptr;
        ShaAlg() { BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_HASH_REUSABLE_FLAG); }
        ~ShaAlg() {
            if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        }
    };
    struct ThreadHasher {
        BCRYPT_HASH_HANDLE hash = nullptr;
        std::vector<uint8_t> buf = std::vector<uint8_t>(256 * 1024);
        explicit ThreadHasher(BCRYPT_ALG_HANDLE alg) {
            if (alg) BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG);
        }
        ~ThreadHasher() {
            if (hash) BCryptDestroyHash(hash);
        }
    };
    static ShaAlg s_alg;
    thread_local ThreadHasher t_hasher(s_alg.alg);
    if (t_hasher.hash) {
        HANDLE hf = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hf == INVALID_HANDLE_VALUE) return false;
        bool ok = true;
        for (;;) {
            DWORD n = 0;
            if (!ReadFile(hf, t_hasher.buf.data(), DWORD(t_hasher.buf.size()), &n, nullptr)) {
                ok = false;
                break;
            }
            if (n == 0) break;
            if (!BCRYPT_SUCCESS(BCryptHashData(t_hasher.hash, t_hasher.buf.data(), n, 0))) {
                ok = false;
                break;
            }
        }
        CloseHandle(hf);
        if (ok && BCRYPT_SUCCESS(BCryptFinishHash(t_hasher.hash, h, sizeof h, 0))) {
            static const char kHex[] = "0123456789abcdef";
            for (int i = 0; i < 32; i++) {
                out[2 * i] = kHex[h[i] >> 4];
                out[2 * i + 1] = kHex[h[i] & 15];
            }
            out[64] = '\0';
            return true;
        }
        return false;
    }
#endif
    if (!uc_sha256_file(str(p).c_str(), h)) return false;
    static const char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out[2 * i] = kHex[h[i] >> 4];
        out[2 * i + 1] = kHex[h[i] & 15];
    }
    out[64] = '\0';
    return true;
}

bool fail(const std::string& why) {
    set(St::Failed, why);
    // (nothing was swapped yet when this is called before the install: the download and what it unpacked go)
    std::error_code ec;
    if (!fs::exists(journal_path(), ec)) fs::remove_all(work(), ec);
    return false;
}

bool apply_now() {
    UcRelease rel;
    {
        std::lock_guard lk(g.lock);
        rel = g.rel;
    }
#if !defined(_WIN32)
    if (appimage()) {
        if (!allowed_url(rel.zip_url)) return fail("the release's file isn't on GitHub: " + std::string(rel.zip_url));
        std::error_code ec;
        fs::create_directories(work(), ec);
        set_step("Downloading", 0.0f);
        set(St::Applying, std::string("downloading ") + rel.zip_name);
        static volatile float progress;
        progress = 0;
        std::atomic<bool> done{false};
        std::thread follow([&] {
            while (!done) g.progress = progress, plat::sleep_ns(100'000'000);
        });
        UpdateProblem p{};
        const std::string key = pubkey();
        const bool ok = appimage_install(str(work()).c_str(), &rel, key.empty() ? nullptr : key.c_str(), &progress, &p);
        done = true;
        follow.join();
        if (!ok) return fail(std::string(p.title) + ": " + p.what);
        log("update: installed %s over %s (AppImage)", rel.version, NX_VERSION_STRING);
        set(St::Restarting, std::string("installed ") + rel.version + ": restarting");
        return true;
    }
#endif
    std::error_code ec;
    fs::remove_all(work(), ec);
    fs::create_directories(work() / "staging", ec);
    const fs::path archive = work() / rel.zip_name;

    // 1. download, check the checksum (and the signature, when there is a release key)
    set_step("Downloading", 0.0f);
    set(St::Applying, std::string("downloading ") + rel.zip_name);
    if (!allowed_url(rel.zip_url)) return fail("the release's file isn't on GitHub: " + std::string(rel.zip_url));
    std::string why;
    if (!http_get(rel.zip_url, nullptr, &archive, &g.progress, rel.zip_size, why)) return fail("download: " + why);
    set_step("Checking", 1.0f);
    char hex[65];
    if (!sha256_hex(archive, hex) || std::strcmp(hex, rel.digest) != 0)
        return fail("the download doesn't match its checksum: nothing was changed");
    if (const std::string key = pubkey(); !key.empty()) {
        std::string sig;
        const fs::path sig_file = work() / "release.sig";
        uint8_t pub[64], s[64], h[32];
        if (!allowed_url(rel.sig_url) || !http_get(rel.sig_url, nullptr, &sig_file, nullptr, 0, why) ||
            !read_text(sig_file, sig))
            return fail("couldn't download the release's signature");
        while (!sig.empty() && (sig.back() == '\n' || sig.back() == '\r')) sig.pop_back();
        if (!uc_hex_decode(key.c_str(), pub, 64) || !uc_hex_decode(sig.c_str(), s, 64) ||
            !uc_sha256_file(str(archive).c_str(), h) || !uc_p256_verify(h, s, pub))
            return fail("the release's signature doesn't check out: nothing was changed");
    }

    // 2. unpack, and check every file against the release's own list
    set_step("Unpacking");
    if (run_wait({tar_program(), "-xf", str(archive), "-C", str(work() / "staging")}) != 0)
        return fail("couldn't unpack " + std::string(rel.zip_name));
    const fs::path staged = work() / "staging" / "SuperstarsRecomp";
    std::string text;
    UcManifest next{}, prev{};
    char err[256] = "";
    if (!read_text(staged / kManifest, text) || !uc_manifest_parse(text.c_str(), &next, err, sizeof err))
        return fail("the release's file list is missing or wrong: " + std::string(err));
    set_step("Checking files", 0.0f);
    {
        const unsigned hw = std::thread::hardware_concurrency();
        const unsigned nthreads =
            next.count < 8 ? 1u : std::min<unsigned>(8u, std::max<unsigned>(2u, hw ? hw : 4u));
        std::atomic<int> next_i{0};
        std::atomic<int> done_i{0};
        std::atomic<bool> bad{false};
        std::mutex err_mu;
        std::string bad_path;
        auto check_worker = [&] {
            std::error_code lec;
            char fhex[65];
            while (!bad.load(std::memory_order_relaxed)) {
                const int i = next_i.fetch_add(1, std::memory_order_relaxed);
                if (i >= next.count) break;
                const UcFile& f = next.files[i];
                const fs::path p = staged / u8(f.path);
                if (!fs::is_regular_file(p, lec) || fs::file_size(p, lec) != f.size || !sha256_hex(p, fhex) ||
                    std::strcmp(fhex, f.sha256) != 0) {
                    if (!bad.exchange(true, std::memory_order_relaxed)) {
                        std::lock_guard lk(err_mu);
                        bad_path = f.path;
                    }
                    break;
                }
                const int d = done_i.fetch_add(1, std::memory_order_relaxed) + 1;
                if ((d & 15) == 0 || d == next.count) {
                    g.progress = float(d) / float(next.count);
                }
            }
        };
        if (nthreads <= 1) {
            check_worker();
        } else {
            std::vector<std::thread> workers;
            workers.reserve(nthreads);
            for (unsigned t = 0; t < nthreads; ++t) workers.emplace_back(check_worker);
            for (auto& w : workers) w.join();
        }
        if (bad.load(std::memory_order_relaxed)) {
            uc_manifest_free(&next);
            return fail(std::string("a file in the release doesn't match its list: ") + bad_path);
        }
    }
    const bool have_prev = read_text(prog() / kManifest, text) && uc_manifest_parse(text.c_str(), &prev, err, sizeof err);

    // 3. the swap, journalled: old files to backup/, new ones into place (files in use are renamed, which Windows allows)
    set_step("Installing", 0.0f);
    std::ofstream journal(journal_path(), std::ios::trunc);
    std::vector<std::string> done;
    auto note = [&](char kind, const std::string& rel_path) {
        done.push_back(std::string(1, kind) + " " + rel_path);
        journal << done.back() << "\n";
        journal.flush();
    };
    auto move_aside = [&](const std::string& rel_path) {
        const fs::path from = prog() / u8(rel_path);
        if (!fs::exists(from, ec)) return true;
        const fs::path to = work() / "backup" / u8(rel_path);
        fs::create_directories(to.parent_path(), ec);
        fs::rename(from, to, ec);
        if (ec) return false;
        note('b', rel_path);
        return true;
    };
    std::vector<std::string> names;
    for (int i = 0; i < next.count; i++) names.push_back(next.files[i].path);
    names.push_back(kManifest);
    bool ok = true;
    for (size_t i = 0; ok && i < names.size(); i++) {
        const std::string& n = names[i];
        if (!move_aside(n)) {
            ok = fail("couldn't move " + n + " aside (is SuperWonders running twice?)");
            break;
        }
        const fs::path to = prog() / u8(n);
        fs::create_directories(to.parent_path(), ec);
        fs::rename(staged / u8(n), to, ec);
        if (ec) ok = fail("couldn't put " + n + " in place");
        else note('n', n);
        g.progress = float(i + 1) / float(names.size());
    }
    // what the previous version shipped and this one doesn't: aside too (never anything the lists don't name)
    if (ok && have_prev)
        for (int i = 0; i < prev.count; i++)
            if (!uc_manifest_find(&next, prev.files[i].path) && !move_aside(prev.files[i].path))
                log("update: couldn't move %s aside; left in place", prev.files[i].path);
    uc_manifest_free(&next);
    if (have_prev) uc_manifest_free(&prev);
    if (!ok) {
        journal.close();
        undo(done);
        fs::remove_all(work(), ec);
        return false;  // (fail() set the message; the previous version is back)
    }
    journal << "done\n";
    journal.close();
    log("update: installed %s over %s", rel.version, NX_VERSION_STRING);
    set(St::Restarting, std::string("installed ") + rel.version + ": restarting");
    return true;
}

void worker(bool apply) {
    struct RunningGuard {
        ~RunningGuard() { g.running = false; }
    } guard;
    bool need_check = !apply;
    if (apply) {
        std::lock_guard lk(g.lock);
        need_check = !(g.rel.version[0] && g.rel.zip_url[0]);
    }
    if (need_check) check_now();
    bool restart = false;
    {
        std::lock_guard lk(g.lock);
        apply = apply && (g.st == St::Available || g.st == St::Applying);
    }
    if (apply) restart = apply_now();
    if (restart) {
        // The new version's launcher (--config): it finishes the update and builds the game code if it needs to.
#if !defined(_WIN32)
        if (appimage()) {
            UpdateProblem p{};
            appimage_relaunch(&p);  // (returns only if it couldn't)
            set(St::Failed, std::string(p.title) + ": " + p.what);
            return;
        }
#endif
        std::error_code rec;
#if defined(_WIN32)
        SetEnvironmentVariableA("SUPERWONDERS_UPDATE_AS", nullptr);
        const fs::path exe =
            fs::is_regular_file(prog() / "mps-launcher.exe", rec) ? (prog() / "mps-launcher.exe") : (prog() / "mps.exe");
        start_detached({str(exe), "--config"});
#else
        unsetenv("SUPERWONDERS_UPDATE_AS");
        const fs::path exe =
            fs::is_regular_file(prog() / "mps-launcher", rec) ? (prog() / "mps-launcher") : (prog() / "mps");
        start_detached({str(exe), "--config"});
#endif
        plat::sleep_ns(300'000'000);
        plat::exit_process(0);
    }
}

void start(bool apply) {
    {
        std::lock_guard lk(g.lock);
        if (g.running.load() || g.st == St::Checking || g.st == St::Applying || g.st == St::Restarting ||
            g.st == St::Off || g.st == St::Managed)
            return;
        g.running = true;
        if (apply) {
            g.st = St::Applying;
            g.step = "Downloading";
            g.progress = 0.0f;
            g.message = std::string("starting update to ") + g.rel.version;
        } else {
            g.st = St::Checking;
            g.message = "checking for updates";
        }
    }
    if (g.worker.joinable()) g.worker.join();
    g.worker = std::thread(worker, apply);
}

std::string strip_unsupported_utf8_and_md(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size();) {
        const unsigned char c = static_cast<unsigned char>(in[i]);
        if (c == '\r') {
            ++i;
            continue;
        }
        if (c == '`' || (c == '*' && i + 1 < in.size() && in[i + 1] == '*')) {
            i += (c == '*') ? 2 : 1;
            continue;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        uint32_t cp = 0;
        size_t seq = 1;
        if ((c & 0xE0) == 0xC0 && i + 1 < in.size()) {
            cp = ((c & 0x1Fu) << 6) | (static_cast<unsigned char>(in[i + 1]) & 0x3Fu);
            seq = 2;
        } else if ((c & 0xF0) == 0xE0 && i + 2 < in.size()) {
            cp = ((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(in[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(in[i + 2]) & 0x3Fu);
            seq = 3;
        } else if ((c & 0xF8) == 0xF0 && i + 3 < in.size()) {
            // Skip 4-byte emoji/SMP codepoints not in the ImGui font atlas.
            i += 4;
            continue;
        } else {
            ++i;
            continue;
        }
        const bool ok_cp = (cp >= 0x0080 && cp <= 0x00FF) || cp == 0x2013 || cp == 0x2014 ||
                           (cp >= 0x2018 && cp <= 0x201E) || cp == 0x2022 || cp == 0x2026 ||
                           (cp >= 0x2190 && cp <= 0x2193);
        if (ok_cp) out.append(in, i, seq);
        i += seq;
    }
    return out;
}

std::string format_release_notes(const std::string& raw) {
    const std::string clean = strip_unsupported_utf8_and_md(raw);
    std::istringstream iss(clean);
    std::string line;
    std::vector<std::string> lines;
    bool prev_blank = true;

    while (std::getline(iss, line)) {
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t')) line.pop_back();
        size_t first = 0;
        while (first < line.size() && (line[first] == ' ' || line[first] == '\t')) ++first;
        if (first >= line.size()) {
            if (!prev_blank) {
                lines.emplace_back();
                prev_blank = true;
            }
            continue;
        }
        std::string trimmed = line.substr(first);
        if (trimmed.rfind("#", 0) == 0) {
            size_t h = 0;
            while (h < trimmed.size() && trimmed[h] == '#') ++h;
            while (h < trimmed.size() && trimmed[h] == ' ') ++h;
            trimmed = "# " + trimmed.substr(h);
        } else if (trimmed.rfind("> ", 0) == 0) {
            trimmed = trimmed.substr(2);
            if (!trimmed.empty() && trimmed.front() == '*' && trimmed.back() == '*' && trimmed.size() >= 2) {
                trimmed = trimmed.substr(1, trimmed.size() - 2);
            }
        } else if ((trimmed.rfind("- ", 0) == 0 || trimmed.rfind("* ", 0) == 0)) {
            const std::string indent = first >= 2 ? "    " : "  ";
            trimmed = indent + "\xE2\x80\xA2 " + trimmed.substr(2);
        }
        // Collapse leading spaces on non-bullet lines.
        lines.push_back(std::move(trimmed));
        prev_blank = false;
    }
    while (!lines.empty() && lines.back().empty()) lines.pop_back();

    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        out += lines[i];
        if (i + 1 < lines.size()) out.push_back('\n');
    }
    return out;
}

}  // namespace

void updates_init(bool config_mode) {
    tidy_at_start();
    g.managed = managed_by();
    if (!g.managed.empty()) {
        set(St::Managed, g.managed + " installed this copy and keeps it up to date");
        return;
    }
    if (repo().empty()) {
        set(St::Off, "no release repository is set for this build (update.ini)");
        return;
    }
    const std::string test = env("SUPERWONDERS_UPDATE_TEST");
    if (test == "apply") start(true);
    else start(false);  // always check in the background when the launcher opens
}

bool updates_busy() {
    std::lock_guard lk(g.lock);
    return g.st == St::Checking || g.st == St::Applying || g.st == St::Restarting;
}

std::string updates_available_version() {
    std::lock_guard lk(g.lock);
    return (g.st == St::Available && g.rel.version[0]) ? std::string(g.rel.version) : std::string();
}

UpdateInfo updates_info() {
    std::lock_guard lk(g.lock);
    UpdateInfo out;
    out.available = (g.st == St::Available && g.rel.version[0] != '\0');
    out.applying = (g.st == St::Applying);
    out.restarting = (g.st == St::Restarting);
    out.failed = (g.st == St::Failed);
    out.progress = std::clamp(g.progress.load(), 0.0f, 1.0f);
    out.current_ver = current_version();
    out.new_ver = g.rel.version;
    out.title = strip_unsupported_utf8_and_md(g.rel.title);
    out.notes = format_release_notes(g.rel.body);
    out.page_url = g.rel.page_url;
    out.step = g.step;
    out.message = g.message;
    out.zip_size = g.rel.zip_size;
    return out;
}

void updates_start_apply() { start(true); }

void page_updates(float k) {
    St st;
    std::string msg, managed, step;
    UcRelease rel;
    {
        std::lock_guard lk(g.lock);
        st = g.st, msg = g.message, managed = g.managed, step = g.step, rel = g.rel;
    }
    const bool pt = overlay::menu_language() == 13;
    rows::begin("##updates", ImGui::GetContentRegionAvail().y);
    rows::section(pt ? "Atualização do SuperstarsRecomp" : "SuperstarsRecomp Update");
    rows::action(pt ? "Esta versão" : "This version", current_version().c_str(),
                 pt ? "A versão atual do SuperstarsRecomp instalada aqui."
                    : "The version of SuperstarsRecomp you have.",
                 true);
    switch (st) {
        case St::Off:
            rows::disable_next();
            rows::action(pt ? "Atualizações" : "Updates", pt ? "Desativado" : "Not set up",
                         pt ? "Esta compilação não possui repositório definido em update.ini."
                            : "This build has no release repository set (update.ini next to the program), so it doesn't check for updates.",
                         true);
            break;
        case St::Managed: {
            const std::string d =
                pt ? (managed + " instalou esta cópia e gerencia as atualizações automaticamente.")
                   : (managed + " installed this copy of SuperstarsRecomp and keeps it up to date.");
            rows::disable_next();
            rows::action(pt ? "Atualizações" : "Updates", managed.c_str(), d.c_str(), true);
            break;
        }
        case St::Checking:
            rows::disable_next();
            rows::action(pt ? "Verificando..." : "Checking...", "",
                         pt ? "Consultando lançamentos disponíveis no GitHub."
                            : "Asking GitHub for the newest release.",
                         true);
            break;
        case St::Available: {
            const std::string v = std::string(pt ? "Versão " : "Version ") + rel.version;
            const std::string size = std::to_string(rel.zip_size >> 20) + " MB";
            const std::string d =
                pt ? ("Baixa " + std::string(rel.zip_name) + " (" + size +
                      "), valida a integridade, instala sobre esta cópia e reinicia. Seus saves, configurações e mods permanecem intactos.")
                   : ("Downloads " + std::string(rel.zip_name) + " (" + size +
                      "), checks it, installs it over this copy and restarts. Your saves, settings, mods and the game set up from your files stay as they are; the game code is built again only if the new version needs it.");
            if (rows::action(pt ? "Atualizar agora" : "Update now", v.c_str(), d.c_str(), true, true)) start(true);
            if (rel.page_url[0] &&
                rows::action(pt ? "Novidades da versão" : "What's new", "",
                             pt ? "Abre as notas de lançamento no navegador."
                                : "The release's notes, in your browser.",
                             true))
                plat::open_folder(rel.page_url);
            if (rel.body[0]) {
                const std::string notes = format_release_notes(rel.body);
                if (!notes.empty()) {
                    rows::section(pt ? "O que há de novo" : "What's new");
                    const ui::Theme& th = ui::theme();
                    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::ColorConvertU32ToFloat4(th.panel));
                    ImGui::BeginChild("##updates_notes_inline", {0, 200 * k}, ImGuiChildFlags_Borders);
                    std::istringstream iss(notes);
                    std::string line;
                    while (std::getline(iss, line)) {
                        if (line.empty()) {
                            ImGui::Dummy({0, 4 * k});
                        } else if (line.rfind("# ", 0) == 0) {
                            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(th.accent2));
                            ImGui::TextWrapped("%s", line.c_str() + 2);
                            ImGui::PopStyleColor();
                        } else {
                            ImGui::TextWrapped("%s", line.c_str());
                        }
                    }
                    ImGui::EndChild();
                    ImGui::PopStyleColor();
                }
            }
            break;
        }
        case St::Applying:
        case St::Restarting: {
            const float prog_val = std::clamp(g.progress.load(), 0.0f, 1.0f);
            const char* step_lbl = step.c_str();
            if (st == St::Restarting) step_lbl = pt ? "Reiniciando..." : "Restarting...";
            else if (pt) {
                if (step == "Downloading") step_lbl = "Baixando...";
                else if (step == "Checking") step_lbl = "Verificando...";
                else if (step == "Unpacking") step_lbl = "Descompactando...";
                else if (step == "Checking files") step_lbl = "Verificando arquivos...";
                else if (step == "Installing") step_lbl = "Instalando...";
            }
            char pct[24];
            std::snprintf(pct, sizeof pct, "%d%%", int(prog_val * 100.0f + 0.5f));
            rows::disable_next();
            rows::action(step_lbl, pct,
                         pt ? "Baixando e validando os arquivos da atualização. O launcher reiniciará automaticamente ao concluir."
                            : "Downloading and verifying update files. The launcher will restart automatically when done.",
                         true);
            ImGui::Dummy({0, 10 * k});
            const ImVec2 p = ImGui::GetCursorScreenPos();
            const float bw = ImGui::GetContentRegionAvail().x;
            ui::progress_bar(ImGui::GetWindowDrawList(), p, {p.x + bw, p.y + 22 * k}, prog_val);
            ImGui::Dummy({bw, 26 * k});
            break;
        }
        default:
            if (rows::action(pt ? "Verificar atualizações" : "Check for updates", "",
                             (msg.empty() ? std::string(pt ? "Consulta o GitHub por uma versão mais nova."
                                                           : "Ask GitHub for the newest release.")
                                          : (pt ? "Última verificação: " : "Last check: ") + msg + ".")
                                 .c_str(),
                             true))
                start(false);
            break;
    }
    if (st == St::Failed || st == St::Current) rows::page_note(msg.c_str());
    rows::end();
}

}  // namespace nx::launcher
