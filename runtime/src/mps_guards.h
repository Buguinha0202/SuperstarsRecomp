#pragma once
// Mario Party Superstars runtime guards (runtime/src/loader.cpp), kept header-only so standalone unit tests can
// exercise the exact instruction scanner and wrapper without linking the full runtime.
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cstdint>

#include <nx/cpu.h>

namespace nx::mps_guards {

struct AsyncReaderMatch {
    bool found = false;
    uint64_t fn_off = 0;
    uint64_t pop_off = 0;
    uint64_t prep_off = 0;
    uint64_t open_off = 0;
    uint64_t ready_off = 0;
    uint64_t finish_off = 0;
};

inline bool decode_bl(uint32_t insn, uint64_t pc_off, uint64_t text_start, uint64_t text_end,
                      uint64_t& target_off) {
    if ((insn & 0xFC000000u) != 0x94000000u) return false;
    const int32_t imm26 = int32_t(insn << 6) >> 6;
    const int64_t delta = int64_t(imm26) * 4;
    if (delta < 0 && uint64_t(-delta) > pc_off) return false;
    const uint64_t target = pc_off + uint64_t(delta);
    if (target < text_start || target >= text_end) return false;
    target_off = target;
    return true;
}

template <typename ReadInsn, typename HasEntry>
inline AsyncReaderMatch scan_async_reader(uint64_t text_start, uint64_t text_end, ReadInsn&& read_insn,
                                          HasEntry&& has_entry) {
    if (text_end <= text_start + 4) return {};

    for (uint64_t fn_off = text_start; fn_off + 4 <= text_end; fn_off += 4) {
        if (!has_entry(fn_off)) continue;

        const uint64_t limit = std::min(text_end, fn_off + 0x100);
        uint64_t body_end = limit;
        for (uint64_t p = fn_off + 4; p < limit; p += 4) {
            if (has_entry(p)) {
                body_end = p;
                break;
            }
        }

        for (uint64_t open_pc = fn_off; open_pc + 4 <= body_end; open_pc += 4) {
            uint64_t open_off = 0;
            if (!decode_bl(read_insn(open_pc), open_pc, text_start, text_end, open_off) || !has_entry(open_off))
                continue;

            bool has_cmp_1 = false;
            for (uint64_t back = 4; back <= 24 && open_pc >= fn_off + back; back += 4) {
                if ((read_insn(open_pc - back) & 0xFFFFFC1Fu) == 0x7100041Fu) {
                    has_cmp_1 = true;
                    break;
                }
            }
            if (!has_cmp_1) continue;

            uint64_t ready_pc = 0;
            uint64_t ready_off = 0;
            bool found_ready_bl = false;
            for (uint64_t p = open_pc + 4; p + 4 <= body_end; p += 4) {
                const uint32_t insn = read_insn(p);
                if ((insn & 0xFC000000u) == 0x94000000u) {
                    if (decode_bl(insn, p, text_start, text_end, ready_off) && has_entry(ready_off)) {
                        ready_pc = p;
                        found_ready_bl = true;
                    }
                    break;
                }
            }
            if (!found_ready_bl) continue;

            bool has_tbz_loop = false;
            for (uint64_t ahead = 4; ahead <= 8 && ready_pc + ahead + 4 <= body_end; ahead += 4) {
                const uint32_t insn = read_insn(ready_pc + ahead);
                if ((insn & 0xFFF8001Fu) == 0x36000000u) {
                    int32_t imm14 = int32_t((insn >> 5) & 0x3FFFu);
                    if (imm14 & 0x2000) imm14 -= 0x4000;
                    if (imm14 >= -4 && imm14 <= -1) {
                        has_tbz_loop = true;
                        break;
                    }
                }
            }
            if (!has_tbz_loop) continue;

            uint64_t finish_pc = 0;
            uint64_t finish_off = 0;
            bool found_finish_bl = false;
            for (uint64_t p = ready_pc + 4; p + 4 <= body_end; p += 4) {
                const uint32_t insn = read_insn(p);
                if ((insn & 0xFC000000u) == 0x94000000u) {
                    if (decode_bl(insn, p, text_start, text_end, finish_off) && has_entry(finish_off)) {
                        finish_pc = p;
                        found_finish_bl = true;
                    }
                    break;
                }
            }
            if (!found_finish_bl) continue;

            bool has_add_200 = false;
            for (uint64_t back = 4; back <= 16 && finish_pc >= ready_pc + 4 + back; back += 4) {
                if ((read_insn(finish_pc - back) & 0xFFFFFC1Fu) == 0x91080000u) {
                    has_add_200 = true;
                    break;
                }
            }
            if (!has_add_200) continue;

            uint64_t prep_pc = 0;
            uint64_t prep_off = 0;
            bool found_prep_bl = false;
            for (uint64_t p = open_pc; p > fn_off;) {
                p -= 4;
                const uint32_t insn = read_insn(p);
                if ((insn & 0xFC000000u) == 0x94000000u) {
                    if (decode_bl(insn, p, text_start, text_end, prep_off) && has_entry(prep_off)) {
                        prep_pc = p;
                        found_prep_bl = true;
                    }
                    break;
                }
            }
            if (!found_prep_bl) continue;

            bool found_pop = false;
            uint64_t pop_off = 0;
            bool pop_conflict = false;
            for (uint64_t p = fn_off; p < prep_pc; p += 4) {
                uint64_t t = 0;
                if (!decode_bl(read_insn(p), p, text_start, text_end, t) || !has_entry(t)) continue;
                if (t == prep_off) continue;
                bool has_add_1a0 = false;
                for (uint64_t back = 4; back <= 16 && p >= fn_off + back; back += 4) {
                    if ((read_insn(p - back) & 0xFFFFFC1Fu) == 0x91068000u) {
                        has_add_1a0 = true;
                        break;
                    }
                }
                if (!has_add_1a0) continue;
                if (!found_pop) {
                    found_pop = true;
                    pop_off = t;
                } else if (pop_off != t) {
                    pop_conflict = true;
                    break;
                }
            }
            if (!found_pop || pop_conflict) continue;

            const uint64_t targets[5] = {pop_off, prep_off, open_off, ready_off, finish_off};
            bool distinct = true;
            for (int i = 0; i < 5 && distinct; ++i) {
                for (int j = i + 1; j < 5; ++j) {
                    if (targets[i] == targets[j]) {
                        distinct = false;
                        break;
                    }
                }
            }
            if (!distinct) continue;

            return AsyncReaderMatch{true, fn_off, pop_off, prep_off, open_off, ready_off, finish_off};
        }
    }

    return {};
}

template <typename ReadU8Acq, typename ReadU32Acq, typename ReadU64, typename YieldFn>
inline void run_async_reader_wrapper(CPU& c, ReadU8Acq&& ld_u8_acq, ReadU32Acq&& ld_u32_acq, ReadU64&& ld_u64,
                                     YieldFn&& yield_fn, Fn pop_fn, Fn prep_fn, Fn open_fn, Fn ready_fn,
                                     Fn finish_fn) {
    const uint64_t reader = c.x[0];
    if (!reader) return;

    while ((ld_u8_acq(reader + 0x10) & 1) != 0) {
        c.x[0] = ld_u64(reader + 0x8) + 0x1a0;
        pop_fn(c);
        if (c.unwinding) return;
        const uint64_t task = c.x[0];
        if (task != 0) {
            c.x[0] = task;
            prep_fn(c);
            if (c.unwinding) return;

            for (;;) {
                c.x[0] = task;
                ready_fn(c);
                if (c.unwinding) return;
                if (c.x[0] & 1) break;
                yield_fn();
            }

            if (ld_u32_acq(task + 0x40) == 1) {
                c.x[0] = task;
                open_fn(c);
                if (c.unwinding) return;
            }

            c.x[0] = ld_u64(reader + 0x8) + 0x200;
            c.x[1] = task;
            finish_fn(c);
            if (c.unwinding) return;
        }
    }
}

template <typename LogFn>
inline bool guard_null_get_bone_translation(CPU& c, uint64_t t, uint64_t target_addr,
                                            std::atomic<uint32_t>& log_count,
                                            LogFn&& on_log,
                                            uint32_t max_logs = 5) {
    if (target_addr && t == target_addr && c.x[0] == 0) [[unlikely]] {
        if (log_count.fetch_add(1, std::memory_order_relaxed) < max_logs) {
            on_log(c.x[30]);
        }
        c.v[0].f32[0] = FLT_MAX;
        c.v[0].f32[1] = FLT_MAX;
        c.v[0].f32[2] = FLT_MAX;
        c.v[0].f32[3] = 0.0f;
        return true;
    }
    return false;
}

struct ConnectInternetMatch {
    bool found = false;
    uint64_t run_off = 0;
    uint64_t yield_off = 0;
};

template <typename ReadInsn, typename ReadU64>
inline ConnectInternetMatch scan_connect_internet_fiber(uint64_t base, uint64_t ctor_off, uint64_t text_start,
                                                        uint64_t text_end, ReadInsn&& read_insn,
                                                        ReadU64&& read_u64) {
    if (ctor_off < text_start || ctor_off + 0x20 > text_end) return {};
    const uint64_t ctor_end = std::min(text_end, ctor_off + 0x60);

    // Decode: adrp xR, #page ; ldr xR, [xR, #imm] ; add xR, xR, #0x10 (vtable pointer written to [x20]/[x0]).
    for (uint64_t p = ctor_off; p + 12 <= ctor_end; p += 4) {
        const uint32_t i0 = read_insn(p);
        if ((i0 & 0x9F000000u) != 0x90000000u) continue;  // adrp
        const uint32_t rd = i0 & 0x1Fu;
        const int64_t immlo = (i0 >> 29) & 0x3u;
        const int64_t immhi = int64_t(int32_t(i0 << 8) >> 13);
        const int64_t page_delta = ((immhi << 2) | immlo) << 12;
        const uint64_t page = ((base + p) & ~0xFFFull) + uint64_t(page_delta);

        uint64_t got_addr = 0;
        uint64_t vtable_addr = 0;
        for (uint64_t q = p + 4; q < std::min(ctor_end, p + 24); q += 4) {
            const uint32_t insn = read_insn(q);
            // ldr xRd, [xRd, #uimm12*8]
            if (!got_addr && (insn & 0xFFC00000u) == 0xF9400000u &&
                ((insn >> 5) & 0x1Fu) == rd && (insn & 0x1Fu) == rd) {
                const uint64_t imm = uint64_t((insn >> 10) & 0xFFFu) * 8;
                got_addr = page + imm;
                vtable_addr = read_u64(got_addr);
                continue;
            }
            // add xRd, xRd, #0x10
            if (got_addr && vtable_addr && (insn & 0xFFFFFC00u) == 0x91004000u &&
                ((insn >> 5) & 0x1Fu) == rd && (insn & 0x1Fu) == rd) {
                vtable_addr += 0x10;
                break;
            }
        }
        if (!vtable_addr) continue;

        // Inspect vtable slots [0x10..0x28] for Run(): waits on [x0+0x10] == 1 via bl yield.
        for (uint64_t slot_off : {0x18ull, 0x10ull, 0x20ull, 0x28ull}) {
            const uint64_t fn_addr = read_u64(vtable_addr + slot_off);
            if (fn_addr < base + text_start || fn_addr + 0x30 > base + text_end) continue;
            const uint64_t fn_off = fn_addr - base;

            bool saw_ldr_10 = false;
            bool saw_cmp_1 = false;
            uint64_t yield_off = 0;
            bool saw_loop_cmp = false;
            bool saw_bne_back = false;
            for (uint64_t k = 0; k < 0x38; k += 4) {
                const uint32_t insn = read_insn(fn_off + k);
                if (!saw_ldr_10) {
                    // ldr w?, [x0, #0x10]
                    if ((insn & 0xFFFFFFE0u) == 0xB9401000u) saw_ldr_10 = true;
                    continue;
                }
                if (!saw_cmp_1) {
                    // cmp w?, #1
                    if ((insn & 0xFFFFFC1Fu) == 0x7100041Fu) saw_cmp_1 = true;
                    continue;
                }
                if (!yield_off) {
                    if (decode_bl(insn, fn_off + k, text_start, text_end, yield_off)) continue;
                } else if (!saw_loop_cmp) {
                    if ((insn & 0xFFFFFC1Fu) == 0x7100041Fu) saw_loop_cmp = true;
                } else {
                    // b.ne backward
                    if ((insn & 0xFF00001Fu) == 0x54000001u) {
                        int32_t imm19 = int32_t((insn >> 5) & 0x7FFFFu);
                        if (imm19 & 0x40000) imm19 -= 0x80000;
                        if (imm19 < 0 && imm19 >= -8) {
                            saw_bne_back = true;
                            break;
                        }
                    }
                }
            }
            if (saw_ldr_10 && saw_cmp_1 && yield_off && saw_loop_cmp && saw_bne_back) {
                return ConnectInternetMatch{true, fn_off, yield_off};
            }
        }
    }
    return {};
}

template <typename ReadU32, typename WriteU8, typename WriteU32, typename CallFn, typename NotifyFn>
inline void run_connect_internet_guard(CPU& c, uint64_t yield_addr, ReadU32&& ld_u32, WriteU8&& st_u8,
                                       WriteU32&& st_u32, CallFn&& call_fn, NotifyFn&& on_blocked,
                                       uint32_t max_yields = 60000) {
    const uint64_t self = c.x[0];
    if (!self) return;
    uint32_t yields = 0;
    while (ld_u32(self + 0x10) != 1 && yields < max_yields) {
        if (c.unwinding) return;
        call_fn(c, yield_addr);
        ++yields;
    }
    st_u8(self + 0x14, 0);   // connected = false
    st_u32(self + 0x10, 2);  // state = done
    on_blocked();
}

}  // namespace nx::mps_guards
