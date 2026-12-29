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

}  // namespace nx::mps_guards
