#pragma once

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>

namespace nx::diag {

inline bool is_noisy_nvn_counter_line(std::string_view line) {
    if (line.rfind("nvn: handles: ", 0) == 0) return true;
    if (line.rfind("nvn: ", 0) != 0) return false;
    size_t i = 5;
    size_t digits = 0;
    while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) {
        ++i;
        ++digits;
    }
    if (digits == 0) return false;
    const std::string_view rest = line.substr(i);
    if (rest.rfind(" handles submitted, 0 unknown", 0) == 0) return true;
    if (rest.rfind(" lists ended (", 0) == 0) return true;
    return false;
}

inline bool line_has_crash_marker(std::string_view line) {
    static constexpr std::string_view kMarkers[] = {
        "CRASH:",
        "FATAL:",
        "GPU hang",
        "host exception:",
        "VK_ERROR",
        "Unhandled exception",
        "SIGSEGV",
        "SIGBUS",
        "SIGILL",
        "SIGFPE",
    };
    for (std::string_view m : kMarkers) {
        if (line.find(m) != std::string_view::npos) return true;
    }
    return false;
}

inline std::string format_symbol_offset(const char* mod_name, uint64_t off, const char* best_name, uint64_t best_val,
                                        uint64_t best_size) {
    char buf[512];
    const char* mod = mod_name ? mod_name : "?";
    if (!best_name) {
        std::snprintf(buf, sizeof buf, "%s+%llx", mod, (unsigned long long)off);
        return buf;
    }
    const uint64_t delta = off - best_val;
    constexpr uint64_t kMaxNearestDelta = 0x4000;
    if (best_size > 0) {
        if (delta < best_size) {
            std::snprintf(buf, sizeof buf, "%s+%llx (%s+%llx)", mod, (unsigned long long)off, best_name,
                          (unsigned long long)delta);
        } else if (delta < kMaxNearestDelta) {
            std::snprintf(buf, sizeof buf, "%s+%llx (after %s+%llx)", mod, (unsigned long long)off, best_name,
                          (unsigned long long)delta);
        } else {
            std::snprintf(buf, sizeof buf, "%s+%llx", mod, (unsigned long long)off);
        }
    } else {
        if (delta < kMaxNearestDelta) {
            std::snprintf(buf, sizeof buf, "%s+%llx (%s+%llx)", mod, (unsigned long long)off, best_name,
                          (unsigned long long)delta);
        } else {
            std::snprintf(buf, sizeof buf, "%s+%llx", mod, (unsigned long long)off);
        }
    }
    return buf;
}

}  // namespace nx::diag
