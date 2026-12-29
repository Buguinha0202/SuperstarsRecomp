#include <cassert>
#include <cstdio>
#include <string>

#include "crash_diagnostics.h"

int main() {
    using nx::diag::format_symbol_offset;
    using nx::diag::is_noisy_nvn_counter_line;
    using nx::diag::line_has_crash_marker;

    // Spam filter: periodic zero-unknown counters and list/handle counters are filtered.
    assert(is_noisy_nvn_counter_line("nvn: 985088 handles submitted, 0 unknown"));
    assert(is_noisy_nvn_counter_line("nvn: 987136 lists ended (11021565 commands), 0 CallCommands"));
    assert(is_noisy_nvn_counter_line("nvn: handles: 434 live, 3468 queued, 986702 dropped by overlap"));
    // Non-spam must be preserved.
    assert(!is_noisy_nvn_counter_line("nvn: 985088 handles submitted, 3 unknown"));
    assert(!is_noisy_nvn_counter_line("nvn/vk: per frame over 60: 60.0 fps"));
    assert(!is_noisy_nvn_counter_line("nvn/hdr: HDR output on"));
    assert(!is_noisy_nvn_counter_line("nvn: window 50009040d0: 2 textures"));
    assert(!is_noisy_nvn_counter_line("CRASH: exception c0000005"));
    std::puts("[PASS] is_noisy_nvn_counter_line");

    // Crash markers.
    assert(line_has_crash_marker("CRASH: exception c0000005 at foo+10"));
    assert(line_has_crash_marker("FATAL: svcBreak(0, 0, 4)"));
    assert(line_has_crash_marker("GPU hang detected"));
    assert(line_has_crash_marker("host exception: bad_alloc"));
    assert(line_has_crash_marker("VK_ERROR_DEVICE_LOST"));
    assert(!line_has_crash_marker("nvn/vk: swapchain created"));
    std::puts("[PASS] line_has_crash_marker");

    // Symbol bounds formatting.
    assert(format_symbol_offset("main", 0x1010, "foo", 0x1000, 0x40) == "main+1010 (foo+10)");
    assert(format_symbol_offset("main", 0x1080, "foo", 0x1000, 0x40) == "main+1080 (after foo+80)");
    assert(format_symbol_offset("main", 0x6000, "foo", 0x1000, 0x40) == "main+6000");
    assert(format_symbol_offset("main", 0x2000, "bar", 0x1000, 0) == "main+2000 (bar+1000)");
    assert(format_symbol_offset("main", 0x5000, "bar", 0x1000, 0) == "main+5000");
    assert(format_symbol_offset("main", 0x1234, nullptr, 0, 0) == "main+1234");
    std::puts("[PASS] format_symbol_offset");

    std::puts("ALL CRASH DIAGNOSTICS TESTS PASSED");
    return 0;
}
