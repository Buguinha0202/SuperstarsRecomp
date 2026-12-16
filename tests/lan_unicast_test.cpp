// Local Play broadcast -> unicast decisions (runtime/src/lan_unicast.h): broadcast detection, who gets copies, and
// when the real broadcast still goes out.
#ifdef NDEBUG
#undef NDEBUG
#endif
#include "lan_unicast.h"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

// a.b.c.d in network byte order, whatever the host's order is.
uint32_t ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    const uint8_t bytes[4] = {a, b, c, d};
    uint32_t v = 0;
    std::memcpy(&v, bytes, 4);
    return v;
}

bool has(const std::vector<uint32_t>& v, uint32_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }

}  // namespace

int main() {
    namespace l = nx::lan;
    const uint32_t mask = ip(255, 255, 255, 0);
    const uint32_t self = ip(192, 168, 1, 10);
    const uint32_t a = ip(192, 168, 1, 20);
    const uint32_t b = ip(192, 168, 1, 30);

    // Broadcast detection.
    assert(l::is_broadcast(ip(255, 255, 255, 255), self, mask));
    assert(l::is_broadcast(ip(192, 168, 1, 255), self, mask));
    assert(!l::is_broadcast(ip(192, 168, 2, 255), self, mask));
    assert(!l::is_broadcast(a, self, mask));
    assert(!l::is_broadcast(ip(192, 168, 1, 255), 0, mask));
    assert(l::is_broadcast(ip(10, 1, 255, 255), ip(10, 1, 2, 3), ip(255, 255, 0, 0)));

    // No players: plain broadcast, nothing else.
    {
        l::Tracker t;
        l::SocketTimer s;
        const l::Plan p = l::plan_broadcast(t, s, {}, self, 0);
        assert(p.unicast_be.empty() && p.broadcast);
        // Only ourselves (or junk) in the room is still nobody.
        const l::Plan q = l::plan_broadcast(t, s, {self, 0, ip(127, 0, 0, 1)}, self, 0);
        assert(q.unicast_be.empty() && q.broadcast);
    }

    // Two players: unicast to both; the first send also broadcasts, then once per kBroadcastEveryMs.
    {
        l::Tracker t;
        l::SocketTimer s;
        l::Plan p = l::plan_broadcast(t, s, {a, b}, self, 0);
        assert(p.broadcast && has(p.unicast_be, a) && has(p.unicast_be, b));
        assert(!has(p.unicast_be, self));  // the real broadcast reaches us already
        int64_t now = 0;
        int broadcasts = 0;
        for (int frame = 1; frame <= 120; ++frame) {  // 2 s at 60 fps, both players heard every frame
            now = frame * 1000 / 60;
            l::note_heard(t, a, self, mask, now);
            l::note_heard(t, b, self, mask, now);
            p = l::plan_broadcast(t, s, {a, b}, self, now);
            assert(has(p.unicast_be, a) && has(p.unicast_be, b) && p.silent == 0);
            if (p.broadcast) {
                ++broadcasts;
                assert(!has(p.unicast_be, self));
            } else {
                assert(has(p.unicast_be, self));  // the copy to ourselves stands in for the broadcast loopback
            }
        }
        assert(broadcasts == 2);  // at 1000 ms and 2000 ms

        // A second socket has its own timer: its first send broadcasts.
        l::SocketTimer s2;
        assert(l::plan_broadcast(t, s2, {a, b}, self, now).broadcast);

        // b goes quiet: after kSilentAfterMs every packet is broadcast too, unicast to b continues.
        const int64_t quiet_from = now;
        bool went_silent = false;
        for (int frame = 1; frame <= 60; ++frame) {
            now = quiet_from + frame * 1000 / 60;
            l::note_heard(t, a, self, mask, now);
            p = l::plan_broadcast(t, s, {a, b}, self, now);
            assert(has(p.unicast_be, b));
            if (now - quiet_from > l::kSilentAfterMs) {
                assert(p.broadcast && p.silent == 1);
                if (!went_silent) assert(p.silent_changed);
                went_silent = true;
            }
        }
        assert(went_silent);
        // b heard again: back to unicast, the transition is reported once.
        now += 16;
        l::note_heard(t, a, self, mask, now);
        l::note_heard(t, b, self, mask, now);
        p = l::plan_broadcast(t, s, {a, b}, self, now);
        assert(p.silent == 0 && p.silent_changed && !p.broadcast);
        now += 16;
        p = l::plan_broadcast(t, s, {a, b}, self, now);
        assert(!p.silent_changed);

        // b gone for longer than kGiveUpAfterMs (still in the node list): periodic broadcast only again.
        const int64_t gone_from = now;
        now = gone_from + l::kGiveUpAfterMs + 100;
        l::note_heard(t, a, self, mask, now);
        p = l::plan_broadcast(t, s, {a, b}, self, now);  // the periodic one is due
        assert(p.broadcast && p.silent == 0 && has(p.unicast_be, b));
        now += 16;
        l::note_heard(t, a, self, mask, now);
        p = l::plan_broadcast(t, s, {a, b}, self, now);
        assert(!p.broadcast && has(p.unicast_be, b));
    }

    // A player new to the node list gets kSilentAfterMs of grace before it counts as silent.
    {
        l::Tracker t;
        l::SocketTimer s;
        l::plan_broadcast(t, s, {a}, self, 0);
        l::Plan p = l::plan_broadcast(t, s, {a}, self, 100);
        assert(!p.broadcast && p.silent == 0);
        p = l::plan_broadcast(t, s, {a}, self, l::kSilentAfterMs + 101);
        assert(p.broadcast && p.silent == 1);
    }

    // Learned players: a sender on our subnet that the node list lacks is unicast to; it expires after kLearnedTtlMs;
    // a sender from another subnet is never learned.
    {
        l::Tracker t;
        l::SocketTimer s;
        l::note_heard(t, b, self, mask, 0);
        l::note_heard(t, ip(8, 8, 8, 8), self, mask, 0);
        l::note_heard(t, self, self, mask, 0);
        l::note_heard(t, ip(127, 0, 0, 1), self, mask, 0);
        l::Plan p = l::plan_broadcast(t, s, {a}, self, 0);
        assert(has(p.unicast_be, a) && has(p.unicast_be, b) && !has(p.unicast_be, ip(8, 8, 8, 8)));
        assert(p.unicast_be.size() == 2);  // a, b (the broadcast went out, so no self copy)
        p = l::plan_broadcast(t, s, {a}, self, l::kLearnedTtlMs + 1);
        assert(has(p.unicast_be, a) && !has(p.unicast_be, b));
        // A room player on another subnet (VPN) is kept and heard like any other.
        const uint32_t vpn = ip(26, 1, 2, 3);
        l::note_heard(t, vpn, self, mask, 5);  // not learned: other subnet
        p = l::plan_broadcast(t, s, {a, vpn}, self, l::kLearnedTtlMs + 2);
        assert(has(p.unicast_be, vpn));
    }

    // The room empties: back to plain broadcast.
    {
        l::Tracker t;
        l::SocketTimer s;
        l::plan_broadcast(t, s, {a}, self, 0);
        const l::Plan p = l::plan_broadcast(t, s, {}, self, 50);
        assert(p.unicast_be.empty() && p.broadcast);
    }
    return 0;
}
