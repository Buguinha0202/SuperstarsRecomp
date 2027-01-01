#include <cstdint>
#include <cstdio>

#include "memory_layout.h"

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

void verify_layout(uint64_t base, const char* label) {
    constexpr uint64_t kAsBase = 0x0008000000ull;
    constexpr uint64_t kAsDefaultSize = 0x7FF8000000ull;
    constexpr uint64_t kHeapMax = 0x180000000ull;    // 6 GiB
    constexpr uint64_t kAliasSize = 0x100000000ull;  // 4 GiB
    constexpr uint64_t kStackSize = 0x100000000ull;  // 4 GiB
    constexpr uint64_t kKernelSize = 0x100000000ull; // 4 GiB
    constexpr uint64_t kThunkSize = 0x100000ull;     // 1 MiB
    constexpr uint64_t kAlign = 0x200000ull;         // 2 MiB

    const nx::MacDynamicLayout layout = nx::compute_macos_dynamic_layout(
        base, kAsBase, kAsDefaultSize, kHeapMax, kAliasSize, kStackSize, kKernelSize, kThunkSize);

    if (layout.total_size != 0x480100000ull) {
        std::fprintf(stderr, "FAIL (%s): unexpected total_size=%#llx\n", label,
                     (unsigned long long)layout.total_size);
        ++g_failures;
    }
    check(layout.heap_base == base, label);
    check(layout.alias_base == layout.heap_base + kHeapMax, label);
    check(layout.stack_base == layout.alias_base + kAliasSize, label);
    check(layout.kernel_base == layout.stack_base + kStackSize, label);
    check(layout.thunk_base == layout.kernel_base + kKernelSize, label);
    check((layout.thunk_base + kThunkSize) - layout.heap_base == layout.total_size, label);

    check((layout.heap_base & (kAlign - 1)) == 0, "heap_base 2 MiB aligned");
    check((layout.alias_base & (kAlign - 1)) == 0, "alias_base 2 MiB aligned");
    check((layout.stack_base & (kAlign - 1)) == 0, "stack_base 2 MiB aligned");
    check((layout.kernel_base & (kAlign - 1)) == 0, "kernel_base 2 MiB aligned");
    check((layout.thunk_base & (kAlign - 1)) == 0, "thunk_base 2 MiB aligned");

    const uint64_t as_end = kAsBase + layout.address_space_size;
    check(as_end >= layout.thunk_base + kThunkSize, "address space covers thunk end");
    check(as_end >= 0x8000000000ull, "address space at least 39-bit default end");
    check(layout.alias_base > kAsBase, "alias_base > address_space_base (no underflow)");
    check(layout.alias_base + kAliasSize <= layout.stack_base, "alias does not overlap stack");
    check(as_end >= layout.stack_base + kStackSize, "address space end >= stack end (no underflow)");
}

}  // namespace

int main() {
    verify_layout(0x00400000000ull, "low 0x4_0000_0000");
    verify_layout(0x07000000000ull, "near-39-bit 0x70_0000_0000");
    verify_layout(0x10000000000ull, "high ASLR 0x100_0000_0000");
    verify_layout(0x30000000000ull, "high ASLR 0x300_0000_0000");

    if (g_failures != 0) {
        std::fprintf(stderr, "%d FAILURE(S)\n", g_failures);
        return 1;
    }
    std::printf("ALL PASS\n");
    return 0;
}
