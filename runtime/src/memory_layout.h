// Pure layout calculation for dynamic contiguous guest memory reservation on macOS (Issue #52).
// Kept header-only so host tests on any platform can verify offset ordering, alignment, and address-space bounds.
#pragma once

#include <cstdint>

namespace nx {

struct MacDynamicLayout {
    uint64_t total_size = 0;
    uint64_t heap_base = 0;
    uint64_t alias_base = 0;
    uint64_t stack_base = 0;
    uint64_t kernel_base = 0;
    uint64_t thunk_base = 0;
    uint64_t address_space_size = 0;
};

constexpr uint64_t macos_dynamic_total_size(uint64_t heap_max, uint64_t alias_size, uint64_t stack_size,
                                            uint64_t kernel_size, uint64_t thunk_size) {
    return heap_max + alias_size + stack_size + kernel_size + thunk_size;
}

constexpr MacDynamicLayout compute_macos_dynamic_layout(uint64_t mem_base, uint64_t address_space_base,
                                                        uint64_t default_address_space_size, uint64_t heap_max,
                                                        uint64_t alias_size, uint64_t stack_size, uint64_t kernel_size,
                                                        uint64_t thunk_size) {
    MacDynamicLayout out{};
    out.total_size = macos_dynamic_total_size(heap_max, alias_size, stack_size, kernel_size, thunk_size);
    out.heap_base = mem_base;
    out.alias_base = out.heap_base + heap_max;
    out.stack_base = out.alias_base + alias_size;
    out.kernel_base = out.stack_base + stack_size;
    out.thunk_base = out.kernel_base + kernel_size;

    const uint64_t needed_end = (out.thunk_base + thunk_size + 0x1FFFFFull) & ~0x1FFFFFull;
    const uint64_t default_end = address_space_base + default_address_space_size;
    const uint64_t as_end = needed_end > default_end ? needed_end : default_end;
    out.address_space_size = as_end - address_space_base;
    return out;
}

}  // namespace nx
