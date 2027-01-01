// Standalone unit tests for nx::openpak (RFC 7636 PKCE S256, /endpoints dual-IP redirection,
// /tls-pins SPKI matching, and /friends JSON parsing). No game files, no network.
#include "openpak_client.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

int g_checks = 0;
int g_fail = 0;

void check(bool ok, const char* msg) {
    ++g_checks;
    std::fprintf(stderr, "%s %s\n", ok ? "  ok  " : "  FAIL", msg);
    if (!ok) ++g_fail;
}

}  // namespace

int main() {
    // 1. RFC 7636 Appendix B PKCE S256 vector
    const std::string ch = nx::openpak::pkce_challenge("dBjftJeZ4CVP-mB92K27uhbUJU1p1r_wW1gFWFOEjXk");
    check(ch == "E9Melhoa2OwvFrEMTJguCHaoeK1t8URWbuGJSstw-cM", "PKCE S256 matches RFC 7636 Appendix B");

    // 2. /api/recomp/v1/endpoints parsing + dual-IP nn-nncs host redirection
    const std::string ep =
        R"({"oauth":{"authorize":"/oauth/authorize","token":"/oauth/token"},)"
        R"("switch":{"server":"switch.openpak.org","nat":"145.241.228.207",)"
        R"("domains":["nintendo.net","nintendo.com","nintendowifi.net","nintendo.co.jp"]}})";
    check(nx::openpak::parse_endpoints_json(ep), "parsed /api/recomp/v1/endpoints");

    bool is_nat = false;
    check(nx::openpak::redirect_target_host("g2605d500-lp1.s.n.srv.nintendo.net", is_nat) == "switch.openpak.org" && !is_nat,
          "MPS NEX auth host routes to switch.openpak.org");
    check(nx::openpak::redirect_target_host("nncs1-lp1.n.n.srv.nintendo.net", is_nat) == "switch.openpak.org" && is_nat,
          "nncs1 routes to switch.openpak.org (NAT primary)");
    check(nx::openpak::redirect_target_host("nncs2-lp1.n.n.srv.nintendo.net", is_nat) == "145.241.228.207" && is_nat,
          "nncs2 routes to distinct secondary IP 145.241.228.207");
    check(nx::openpak::redirect_target_host("openpak.org", is_nat).empty(),
          "non-Nintendo host is not redirected");

    // 3. /api/recomp/v1/tls-pins SPKI pin verification
    const std::string pins = R"({"pins":["y2thIP7WPxvvlSmB9dZ71o7eBwmuhlZ2jgqtuufi7wM="]})";
    check(nx::openpak::parse_pins_json(pins), "parsed /api/recomp/v1/tls-pins");
    // Known bytes of y2thIP7WPxvvlSmB9dZ71o7eBwmuhlZ2jgqtuufi7wM=
    std::array<uint8_t, 32> ca_pin{
        0xcb, 0x6b, 0x61, 0x20, 0xfe, 0xd6, 0x3f, 0x1b,
        0xef, 0x95, 0x29, 0x81, 0xf5, 0xd6, 0x7b, 0xd6,
        0x8e, 0xde, 0x07, 0x09, 0xae, 0x86, 0x56, 0x76,
        0x8e, 0x0a, 0xad, 0xba, 0xe7, 0xe2, 0xef, 0x03,
    };
    check(nx::openpak::verify_spki_sha256(ca_pin), "live OpenPak CA SPKI pin matches");
    ca_pin[0] ^= 0xFF;
    check(!nx::openpak::verify_spki_sha256(ca_pin), "mutated SPKI pin rejected");

    // 4. /api/recomp/v1/friends JSON parsing
    const std::string friends_json =
        R"({"friends":[{"pid":1234567890,"handle":"tobagin","display_name":"Tobagin","state":"playing","app_id":"01006FE013472000"},)"
        R"({"pid":9876543210,"handle":"mario","display_name":"Mario","state":"online","app_id":""}]})";
    auto friends = nx::openpak::parse_friends_json(friends_json);
    check(friends.size() == 2, "parsed 2 friends");
    check(friends.size() == 2 && friends[0].pid == 1234567890ull && friends[0].username == "Tobagin" &&
          friends[0].presence_status == 2 && friends[0].same_app,
          "first friend playing MPS parsed accurately");
    check(friends.size() == 2 && friends[1].pid == 9876543210ull && friends[1].presence_status == 1 && !friends[1].same_app,
          "second online friend parsed accurately");

    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
