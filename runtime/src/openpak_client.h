// OpenPak Recomp API client for SuperstarsRecomp (recomp-superstars, MIT):
// optional, opt-in browser OAuth 2.0 PKCE (S256) sign-in, token persistence, Switch BAAS
// id_token minting, dynamic /endpoints + /tls-pins discovery, friends, and presence heartbeat.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace nx::openpak {

inline constexpr const char* kClientId = "recomp-superstars";
inline constexpr const char* kMpsTitleId = "01006FE013472000";

struct Status {
    bool enabled = false;
    bool signed_in = false;
    bool login_in_progress = false;
    uint64_t pid = 0;
    std::string handle;
    std::string display_name;
    std::string friend_code;
    std::string last_error;
};

struct FriendInfo {
    uint64_t pid = 0;
    std::string username;
    uint32_t presence_status = 0;  // 0=Offline, 1=Online, 2=OnlinePlay
    bool same_app = false;
};

void init(const std::string& data_root);
void shutdown();

Status status();
bool is_active();
void set_enabled(bool enabled);

// Starts OAuth 2.0 + PKCE (S256) login on an ephemeral http://127.0.0.1:<port>/callback listener.
bool begin_oauth_login();
void cancel_oauth_login();
void sign_out();

// Mints or returns a cached 1-hour Switch BAAS id_token JWT for title_id.
std::string get_baas_id_token(const std::string& title_id = kMpsTitleId);
uint64_t current_pid();

// Starts the background /api/recomp/v1/presence heartbeat thread when active and signed in.
void start_session_heartbeat();

// Returns friends from GET /api/recomp/v1/friends (cached 15s).
std::vector<FriendInfo> get_friends();

// Dynamic Nintendo Switch hostname redirection (from GET /api/recomp/v1/endpoints).
// Routes nncs2-* to switch.nat (distinct second IP for Pia NAT check) and all other
// Switch domains to switch.server. Returns empty string when host is not a Switch domain.
std::string redirect_target_host(const std::string& host, bool& is_nat);
bool is_switch_host(const std::string& host);

// Verifies a certificate's SubjectPublicKeyInfo SHA-256 digest against live /api/recomp/v1/tls-pins.
bool verify_spki_sha256(const std::array<uint8_t, 32>& sha256);
bool extract_x509_spki_sha256(const uint8_t* der, size_t der_len, std::array<uint8_t, 32>& out);

// Helpers exposed for unit testing (tests/openpak_client_test.cpp).
std::string base64url(const uint8_t* data, size_t len);
std::string pkce_challenge(const std::string& verifier);
bool parse_endpoints_json(const std::string& json);
bool parse_pins_json(const std::string& json);
std::vector<FriendInfo> parse_friends_json(const std::string& json, const std::string& title_id = kMpsTitleId);

}  // namespace nx::openpak
