// acc:u0 (accounts) and the storage objects am hands out (launch parameters).
#include "ipc.h"
#include "platform.h"
#include "kernel.h"
#include "user_profiles.h"
#include "profile_image.h"
#include "hle_net.h"
#include "nextendo_client.h"
#include "openpak_client.h"

#include <nx/runtime.h>

#include <algorithm>
#include <fstream>
#include <filesystem>
#include <string_view>
static inline std::filesystem::path nx_u8path(std::string_view s) { return nx::plat::u8path(s); }

namespace nx {

// The launcher selects one local profile before the game starts.
const profiles::User& user() { return profiles::current(); }

// IStorage / IStorageAccessor over a byte blob (am's storage objects).
std::shared_ptr<Service> make_storage(std::vector<uint8_t> data) {
    auto blob = std::make_shared<std::vector<uint8_t>>(std::move(data));
    auto s = std::make_shared<Service>("IStorage");
    s->cmds[0] = [blob](IpcCtx& c) {  // Open -> IStorageAccessor
        auto a = std::make_shared<Service>("IStorageAccessor");
        a->cmds[0] = [blob](IpcCtx& c) { c.push<int64_t>(int64_t(blob->size())); return 0u; };  // GetSize
        a->cmds[11] = [blob](IpcCtx& c) {                                                       // Read(offset)
            int64_t off = c.arg<int64_t>(0);
            Buffer out = c.out_buf(0);
            if (off < 0 || uint64_t(off) > blob->size()) return 0x3E880u;  // out of bounds
            size_t n = std::min<size_t>(out.size, blob->size() - size_t(off));
            std::memcpy(reinterpret_cast<void*>(out.addr), blob->data() + off, n);
            return 0u;
        };
        c.push_object(a);
        return 0u;
    };
    return s;
}

std::shared_ptr<Service> preselected_user_storage() {
    std::vector<uint8_t> d(0x88, 0);
    uint32_t magic = 0xC79497CA, selected = 1;
    std::memcpy(d.data(), &magic, 4);
    std::memcpy(d.data() + 4, &selected, 4);
    std::memcpy(d.data() + 8, &user().lo, 8);
    std::memcpy(d.data() + 16, &user().hi, 8);
    return make_storage(std::move(d));
}

namespace {

void push_uid(IpcCtx& c) {
    c.push<uint64_t>(user().lo);
    c.push<uint64_t>(user().hi);
}

void write_uid_list(IpcCtx& c) {
    Buffer out = c.out_buf(0);
    if (out.addr && out.size >= 16) {
        std::memset(reinterpret_cast<void*>(out.addr), 0, out.size);
        st<uint64_t>(out.addr, user().lo);
        st<uint64_t>(out.addr + 8, user().hi);
    }
}

std::shared_ptr<Service> profile() {
    auto s = std::make_shared<Service>("IProfile");
    auto base = [](IpcCtx& c) {  // ProfileBase {Uid; u64 last_edit; char nickname[0x20]}
        push_uid(c);
        c.push<uint64_t>(0);
        char name[0x20] = {};
        profiles::write_profile_nickname(user().name, name, sizeof(name));
        for (char ch : name) c.push<char>(ch);
    };
    s->cmds[0] = [base](IpcCtx& c) {  // Get(out UserData buffer) -> ProfileBase
        Buffer out = c.out_buf(0);
        if (out.addr) std::memset(reinterpret_cast<void*>(out.addr), 0, out.size);
        base(c);
        return 0u;
    };
    s->cmds[1] = [base](IpcCtx& c) { base(c); return 0u; };            // GetBase
    auto image = [] {
        std::vector<uint8_t> bytes;
        if (user().icon.empty()) return bytes;
        if (user().icon.rfind("builtin:", 0) == 0 && user().icon.size() == 9)
            return profiles::builtin_icon(user().icon[8] - '0');
        std::ifstream f(nx_u8path(user().icon), std::ios::binary | std::ios::ate);
        if (!f) return bytes;
        const auto size = f.tellg();
        if (size <= 0 || size > 0x20000) return bytes;
        bytes.resize(size_t(size));
        f.seekg(0);
        if (!f.read(reinterpret_cast<char*>(bytes.data()), size) || !profiles::valid_icon(bytes)) bytes.clear();
        return bytes;
    };
    s->cmds[10] = [image](IpcCtx& c) { c.push<uint32_t>(uint32_t(image().size())); return 0u; };
    s->cmds[11] = [image](IpcCtx& c) {
        const auto bytes = image();
        const Buffer out = c.out_buf(0);
        const size_t n = out.addr ? std::min<size_t>(bytes.size(), out.size) : 0;
        if (n) std::memcpy(reinterpret_cast<void*>(out.addr), bytes.data(), n);
        c.push<uint32_t>(uint32_t(n));
        return 0u;
    };
    return s;
}

std::shared_ptr<Service> manager_for_application() {
    auto s = std::make_shared<Service>("IManagerForApplication");
    s->cmds[0] = [](IpcCtx& c) {  // CheckAvailability -> Result (0 when available)
        const uint64_t pid = openpak::is_active() ? openpak::current_pid() : nextendo::current_pid();
        const bool avail = net::online_enabled() && pid != 0;
        log("acc: CheckAvailability -> %d (online=%d openpak=%d pid=%llu)", int(avail), int(net::online_enabled()),
            int(openpak::is_active()), (unsigned long long)pid);
        return avail ? 0u : ((124u << 9) | 200u);
    };
    s->cmds[1] = [](IpcCtx& c) {  // GetAccountId
        const uint64_t pid = openpak::is_active() ? openpak::current_pid() : nextendo::current_pid();
        log("acc: GetAccountId -> %llu", (unsigned long long)pid);
        c.push<uint64_t>(pid ? pid : 0x1234ABCD5678EF90ull);
        return 0u;
    };
    s->cmds[2] = [](IpcCtx& c) {  // EnsureIdTokenCacheAsync -> IAsyncContext
        log("acc: EnsureIdTokenCacheAsync");
        auto ev = std::make_shared<KEvent>();
        ev->state = std::make_shared<EventState>();
        ev->state->signaled = true;
        auto ctx = std::make_shared<Service>("IAsyncContext");
        ctx->cmds[0] = [ev](IpcCtx& ac) {  // GetSystemEvent
            ac.out_copy.push_back(handle_add(ev));
            return 0u;
        };
        ctx->cmds[1] = [](IpcCtx&) { return 0u; };                             // Cancel
        ctx->cmds[2] = [](IpcCtx& ac) { ac.push<uint8_t>(1); return 0u; };   // HasDone = true
        ctx->cmds[3] = [](IpcCtx&) {                                           // GetResult
            if (!net::online_enabled()) return (124u << 9) | 200u;
            const std::string tok = openpak::is_active()
                ? openpak::get_baas_id_token(openpak::kMpsTitleId)
                : nextendo::get_baas_id_token("1.2.1");
            log("acc: AsyncContext::GetResult -> tok_len=%zu", tok.size());
            return tok.empty() ? ((124u << 9) | 200u) : 0u;
        };
        c.push_object(ctx);
        return 0u;
    };
    s->cmds[3] = [](IpcCtx& c) {  // LoadIdTokenCache(out buffer) -> u32 size
        const std::string jwt = openpak::is_active()
            ? openpak::get_baas_id_token(openpak::kMpsTitleId)
            : nextendo::get_baas_id_token("1.2.1");
        Buffer out = c.out_buf(0);
        const uint32_t n = (out.addr && !jwt.empty()) ? uint32_t(std::min<size_t>(out.size, jwt.size())) : 0u;
        if (n) std::memcpy(reinterpret_cast<void*>(out.addr), jwt.data(), n);
        log("acc: LoadIdTokenCache -> %u bytes", n);
        c.push<uint32_t>(n);
        return jwt.empty() ? ((124u << 9) | 200u) : 0u;
    };
    return s;
}

void account(Service& s) {
    s.cmds[0] = [](IpcCtx& c) { c.push<int32_t>(1); return 0u; };  // GetUserCount
    s.cmds[1] = [](IpcCtx& c) {                                     // GetUserExistence(uid)
        c.push<uint8_t>(c.arg<uint64_t>(0) == user().lo && c.arg<uint64_t>(8) == user().hi);
        return 0u;
    };
    s.cmds[2] = [](IpcCtx& c) { write_uid_list(c); return 0u; };  // ListAllUsers
    s.cmds[3] = [](IpcCtx& c) { write_uid_list(c); return 0u; };  // ListOpenUsers
    s.cmds[4] = [](IpcCtx& c) { push_uid(c); return 0u; };        // GetLastOpenedUser
    s.cmds[5] = [](IpcCtx& c) { c.push_object(profile()); return 0u; };  // GetProfile
    s.cmds[50] = [](IpcCtx& c) { c.push<uint8_t>(0); return 0u; };  // IsUserRegistrationRequestPermitted
    s.cmds[51] = [](IpcCtx& c) { push_uid(c); return 0u; };         // TrySelectUserWithoutInteraction
    s.cmds[100] = [](IpcCtx&) { return 0u; };                       // InitializeApplicationInfo (old)
    s.cmds[101] = [](IpcCtx& c) { c.push_object(manager_for_application()); return 0u; };
    s.cmds[130] = [](IpcCtx& c) {                                   // ActivateOpenContextHolder
        c.push_object(std::make_shared<Service>("IOpenContext"));
        return 0u;
    };
    s.cmds[131] = [](IpcCtx& c) {                                   // ListOpenContextStoredUsers
        Buffer out = c.out_buf(0);
        if (out.addr && out.size) std::memset(reinterpret_cast<void*>(out.addr), 0, out.size);
        return 0u;
    };
    s.cmds[140] = [](IpcCtx&) { return 0u; };  // InitializeApplicationInfo
    s.cmds[141] = [](IpcCtx& c) { write_uid_list(c); return 0u; };  // ListQualifiedUsers (SDK 16)
    s.cmds[160] = [](IpcCtx&) { return 0u; };                       // InitializeApplicationInfoV2 (SDK 16)
    s.cmds[150] = [](IpcCtx& c) { c.push<uint8_t>(0); return 0u; };  // IsUserAccountSwitchLocked
}

ServiceRegistrar r_acc_u0("acc:u0", [] { auto s = std::make_shared<Service>("acc:u0"); account(*s); return s; });
ServiceRegistrar r_acc_u1("acc:u1", [] { auto s = std::make_shared<Service>("acc:u1"); account(*s); return s; });

void hle_show_user_selector(CPU& c) {
    const uint64_t out_ptr = c.x[0];
    const uint64_t settings_ptr = c.x[1];
    const auto& u = user();
    bool excluded = false;
    bool additional_select = false;
    if (settings_ptr != 0) {
        for (int i = 0; i < 8; ++i) {
            if (ld<uint64_t>(settings_ptr + uint64_t(i) * 16) == u.lo &&
                ld<uint64_t>(settings_ptr + uint64_t(i) * 16 + 8) == u.hi) {
                excluded = true;
                break;
            }
        }
        additional_select = ld<uint8_t>(settings_ptr + 0x83) != 0;
    }
    if (excluded || additional_select) {
        if (out_ptr != 0) {
            st<uint64_t>(out_ptr, 0);
            st<uint64_t>(out_ptr + 8, 0);
        }
        log("acc: ShowUserSelector -> ResultCancelledByUser (excluded=%d additional=%d)",
            int(excluded), int(additional_select));
        c.x[0] = 0x27Cu;  // nn::account::ResultCancelledByUser
        return;
    }
    if (out_ptr != 0) {
        st<uint64_t>(out_ptr, u.lo);
        st<uint64_t>(out_ptr + 8, u.hi);
    }
    log("acc: ShowUserSelector -> selected active profile");
    c.x[0] = 0u;  // ResultSuccess
}

void hle_show_user_creator(CPU& c) {
    log("acc: ShowUserCreator -> ResultCancelledByUser");
    c.x[0] = 0x27Cu;  // nn::account::ResultCancelledByUser
}

}  // namespace

NX_HLE("_ZN2nn7account16ShowUserSelectorEPNS0_3UidERKNS0_21UserSelectionSettingsE", hle_show_user_selector);
NX_HLE("_ZN2nn7account15ShowUserCreatorEv", hle_show_user_creator);

}  // namespace nx
