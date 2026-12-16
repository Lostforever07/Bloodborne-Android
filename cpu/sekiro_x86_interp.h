#pragma once
// Lightweight x86-64 fallback interpreter for unresolved AOT jump-table targets and cold blocks.
// Runs directly on GuestState* and hands control back to native ARM64 AOT code on any compiled
// branch target, call target, or top-level ret. Zero external dependencies.

#include "guest_state.h"
#include <atomic>
#include <cmath>
#include <time.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace sekiro_interp {

struct Flags {
    bool cf = false;
    bool pf = false;
    bool af = false;
    bool zf = false;
    bool sf = false;
    bool of = false;
    bool df = false;

    void LoadFrom(const GuestState* s) {
        uint32_t nzcv = 0;
        std::memcpy(&nzcv, &s->flags[bbaot::FlagNZCV], sizeof(nzcv));
        sf = (nzcv >> 31) & 1u;
        zf = (nzcv >> 30) & 1u;
        cf = (((nzcv >> 29) & 1u) ^ 1u) != 0; // carry is inverted in NZCV
        of = (nzcv >> 28) & 1u;
        df = (s->flags[10] != 1);
        pf = (__builtin_parity(s->pf_raw & 0xFFu) == 0);
        af = (s->af_raw != 0);
    }

    void StoreTo(GuestState* s) const {
        uint32_t nzcv = (static_cast<uint32_t>(sf) << 31) |
                        (static_cast<uint32_t>(zf) << 30) |
                        (static_cast<uint32_t>(!cf) << 29) |
                        (static_cast<uint32_t>(of) << 28);
        std::memcpy(&s->flags[bbaot::FlagNZCV], &nzcv, sizeof(nzcv));
        s->flags[10] = df ? 0xFFu : 1u;
        s->pf_raw = pf ? 0u : 1u;
        s->af_raw = af ? 1u : 0u;
    }

    bool Cond(uint8_t cc) const {
        switch (cc & 0xFu) {
            case 0x0: return of;
            case 0x1: return !of;
            case 0x2: return cf;
            case 0x3: return !cf;
            case 0x4: return zf;
            case 0x5: return !zf;
            case 0x6: return cf || zf;
            case 0x7: return !cf && !zf;
            case 0x8: return sf;
            case 0x9: return !sf;
            case 0xA: return pf;
            case 0xB: return !pf;
            case 0xC: return sf != of;
            case 0xD: return sf == of;
            case 0xE: return zf || (sf != of);
            case 0xF: return !zf && (sf == of);
            default: return false;
        }
    }
};

static inline uint64_t MaskBits(int sz) {
    switch (sz) {
        case 1: return 0xFFULL;
        case 2: return 0xFFFFULL;
        case 4: return 0xFFFFFFFFULL;
        default: return ~0ULL;
    }
}

static inline uint64_t SignBit(int sz) {
    return 1ULL << (sz * 8 - 1);
}

static inline int64_t SignExt(uint64_t v, int sz) {
    switch (sz) {
        case 1: return static_cast<int8_t>(v);
        case 2: return static_cast<int16_t>(v);
        case 4: return static_cast<int32_t>(v);
        default: return static_cast<int64_t>(v);
    }
}

static inline uint64_t ReadReg(const GuestState* s, unsigned reg, int sz, bool has_rex) {
    if (sz == 1 && !has_rex && reg >= 4 && reg <= 7) {
        return (s->gregs[reg - 4] >> 8) & 0xFFULL;
    }
    return s->gregs[reg & 15u] & MaskBits(sz);
}

static inline void WriteReg(GuestState* s, unsigned reg, int sz, uint64_t v, bool has_rex) {
    if (sz == 1 && !has_rex && reg >= 4 && reg <= 7) {
        uint64_t& r = s->gregs[reg - 4];
        r = (r & ~0xFF00ULL) | ((v & 0xFFULL) << 8);
        return;
    }
    uint64_t& r = s->gregs[reg & 15u];
    switch (sz) {
        case 1: r = (r & ~0xFFULL) | (v & 0xFFULL); break;
        case 2: r = (r & ~0xFFFFULL) | (v & 0xFFFFULL); break;
        case 4: r = static_cast<uint32_t>(v); break; // 32-bit write zero-extends to 64-bit
        default: r = v; break;
    }
}

static inline uint64_t ReadMem(uint64_t addr, int sz) {
    uint64_t v = 0;
    std::memcpy(&v, reinterpret_cast<const void*>(addr), static_cast<size_t>(sz));
    return v;
}

static inline void WriteMem(uint64_t addr, int sz, uint64_t v) {
    std::memcpy(reinterpret_cast<void*>(addr), &v, static_cast<size_t>(sz));
}

static inline void SetLogicFlags(Flags& f, uint64_t res, int sz) {
    res &= MaskBits(sz);
    f.cf = false;
    f.of = false;
    f.af = false;
    f.zf = (res == 0);
    f.sf = (res & SignBit(sz)) != 0;
    f.pf = (__builtin_parity(static_cast<unsigned>(res & 0xFFu)) == 0);
}

static inline uint64_t AluOp(Flags& f, uint8_t op, uint64_t a, uint64_t b, int sz) {
    const uint64_t mask = MaskBits(sz);
    const uint64_t sb = SignBit(sz);
    a &= mask;
    b &= mask;
    uint64_t res = 0;
    switch (op & 7u) {
        case 0: { // ADD
            unsigned __int128 s128 = static_cast<unsigned __int128>(a) + b;
            res = static_cast<uint64_t>(s128) & mask;
            f.cf = (sz == 8) ? (s128 >> 64) != 0 : ((a + b) > mask);
            f.of = (((~(a ^ b)) & (a ^ res)) & sb) != 0;
            f.af = ((a ^ b ^ res) & 0x10u) != 0;
            break;
        }
        case 1: // OR
            res = a | b;
            SetLogicFlags(f, res, sz);
            return res;
        case 2: { // ADC
            uint64_t c = f.cf ? 1ULL : 0ULL;
            unsigned __int128 s128 = static_cast<unsigned __int128>(a) + b + c;
            res = static_cast<uint64_t>(s128) & mask;
            f.cf = (sz == 8) ? (s128 >> 64) != 0 : ((a + b + c) > mask);
            f.of = (((~(a ^ b)) & (a ^ res)) & sb) != 0;
            f.af = ((a ^ b ^ res) & 0x10u) != 0;
            break;
        }
        case 3: { // SBB
            uint64_t c = f.cf ? 1ULL : 0ULL;
            unsigned __int128 sub = static_cast<unsigned __int128>(b) + c;
            res = (a - static_cast<uint64_t>(sub)) & mask;
            f.cf = static_cast<unsigned __int128>(a) < sub;
            f.of = (((a ^ b) & (a ^ res)) & sb) != 0;
            f.af = ((a ^ b ^ res) & 0x10u) != 0;
            break;
        }
        case 4: // AND
            res = a & b;
            SetLogicFlags(f, res, sz);
            return res;
        case 5: // SUB
        case 7: // CMP
            res = (a - b) & mask;
            f.cf = a < b;
            f.of = (((a ^ b) & (a ^ res)) & sb) != 0;
            f.af = ((a ^ b ^ res) & 0x10u) != 0;
            break;
        case 6: // XOR
            res = a ^ b;
            SetLogicFlags(f, res, sz);
            return res;
    }
    f.zf = (res == 0);
    f.sf = (res & sb) != 0;
    f.pf = (__builtin_parity(static_cast<unsigned>(res & 0xFFu)) == 0);
    return res;
}

static inline uint64_t ShiftOp(Flags& f, uint8_t op, uint64_t v, uint8_t cnt, int sz) {
    const uint64_t mask = MaskBits(sz);
    const uint64_t sb = SignBit(sz);
    const unsigned bits = static_cast<unsigned>(sz * 8);
    cnt &= (sz == 8) ? 63u : 31u;
    v &= mask;
    if (cnt == 0) return v;
    uint64_t res = v;
    switch (op & 7u) {
        case 0: { // ROL
            unsigned c = cnt % bits;
            if (c) res = ((v << c) | (v >> (bits - c))) & mask;
            f.cf = (res & 1u) != 0;
            if (cnt == 1) f.of = (((res & sb) != 0) ^ f.cf);
            return res;
        }
        case 1: { // ROR
            unsigned c = cnt % bits;
            if (c) res = ((v >> c) | (v << (bits - c))) & mask;
            f.cf = (res & sb) != 0;
            if (cnt == 1) f.of = (((res & sb) != 0) ^ (((res << 1) & sb) != 0));
            return res;
        }
        case 4: // SHL / SAL
        case 6:
            if (cnt >= bits) {
                f.cf = (cnt == bits) ? ((v & 1u) != 0) : false;
                res = 0;
            } else {
                f.cf = ((v >> (bits - cnt)) & 1u) != 0;
                res = (v << cnt) & mask;
            }
            if (cnt == 1) f.of = (((res & sb) != 0) ^ f.cf);
            break;
        case 5: // SHR
            if (cnt >= bits) {
                f.cf = (cnt == bits) ? ((v & sb) != 0) : false;
                res = 0;
            } else {
                f.cf = ((v >> (cnt - 1)) & 1u) != 0;
                res = v >> cnt;
            }
            if (cnt == 1) f.of = (v & sb) != 0;
            break;
        case 7: { // SAR
            int64_t sv = SignExt(v, sz);
            if (cnt >= bits) {
                f.cf = (sv < 0);
                res = (sv < 0) ? mask : 0ULL;
            } else {
                f.cf = ((sv >> (cnt - 1)) & 1) != 0;
                res = static_cast<uint64_t>(sv >> cnt) & mask;
            }
            if (cnt == 1) f.of = false;
            break;
        }
        default:
            return v;
    }
    f.zf = (res == 0);
    f.sf = (res & sb) != 0;
    f.pf = (__builtin_parity(static_cast<unsigned>(res & 0xFFu)) == 0);
    return res;
}

struct ModRM {
    uint8_t mod = 0;
    uint8_t reg = 0;
    uint8_t rm = 0;
    bool is_mem = false;
    uint64_t ea = 0;
};

static inline ModRM DecodeModRM(const GuestState* s, const uint8_t*& p, uint64_t rip_base,
                                const uint8_t* insn_start, bool rex_r, bool rex_x, bool rex_b,
                                uint8_t seg_override, bool addr32) {
    ModRM m{};
    uint8_t b = *p++;
    m.mod = (b >> 6) & 3u;
    m.reg = static_cast<uint8_t>(((b >> 3) & 7u) | (rex_r ? 8u : 0u));
    uint8_t rm_low = b & 7u;
    m.rm = static_cast<uint8_t>(rm_low | (rex_b ? 8u : 0u));

    if (m.mod == 3) {
        m.is_mem = false;
        return m;
    }
    m.is_mem = true;
    uint64_t addr = 0;
    bool rip_rel = false;
    if (rm_low == 4) { // SIB
        uint8_t sib = *p++;
        uint8_t scale = (sib >> 6) & 3u;
        uint8_t idx = static_cast<uint8_t>(((sib >> 3) & 7u) | (rex_x ? 8u : 0u));
        uint8_t base = static_cast<uint8_t>((sib & 7u) | (rex_b ? 8u : 0u));
        if (idx != 4) {
            uint64_t iv = s->gregs[idx];
            if (addr32) iv = static_cast<uint32_t>(iv);
            addr += iv << scale;
        }
        if ((sib & 7u) == 5 && m.mod == 0) {
            int32_t d32 = 0;
            std::memcpy(&d32, p, 4);
            p += 4;
            addr += static_cast<uint64_t>(static_cast<int64_t>(d32));
        } else {
            uint64_t bv = s->gregs[base];
            if (addr32) bv = static_cast<uint32_t>(bv);
            addr += bv;
        }
    } else if (rm_low == 5 && m.mod == 0) {
        int32_t d32 = 0;
        std::memcpy(&d32, p, 4);
        p += 4;
        rip_rel = true;
        // RIP-relative displacement will be finalized once instruction length is known;
        // store raw displacement here and adjust after decoding immediate if any.
        addr = static_cast<uint64_t>(static_cast<int64_t>(d32));
    } else {
        uint64_t bv = s->gregs[m.rm];
        if (addr32) bv = static_cast<uint32_t>(bv);
        addr = bv;
    }

    if (m.mod == 1) {
        int8_t d8 = static_cast<int8_t>(*p++);
        addr += static_cast<uint64_t>(static_cast<int64_t>(d8));
    } else if (m.mod == 2) {
        int32_t d32 = 0;
        std::memcpy(&d32, p, 4);
        p += 4;
        addr += static_cast<uint64_t>(static_cast<int64_t>(d32));
    }

    if (addr32 && !rip_rel) addr = static_cast<uint32_t>(addr);
    if (rip_rel) {
        // Temporary base = rip_base + (p - insn_start); caller with trailing imm adjusts ea += imm_bytes.
        addr += rip_base + static_cast<uint64_t>(p - insn_start);
    }
    if (seg_override == 0x64) addr += s->fs_cached;
    else if (seg_override == 0x65) addr += s->gs_cached;
    m.ea = addr;
    return m;
}

static inline uint64_t ReadRM(const GuestState* s, const ModRM& m, int sz, bool has_rex) {
    return m.is_mem ? ReadMem(m.ea, sz) : ReadReg(s, m.rm, sz, has_rex);
}

static inline void WriteRM(GuestState* s, const ModRM& m, int sz, uint64_t v, bool has_rex) {
    if (m.is_mem) WriteMem(m.ea, sz, v);
    else WriteReg(s, m.rm, sz, v, has_rex);
}

static inline bool IsRipRel(const ModRM& m) {
    return m.is_mem && m.mod == 0 && (m.rm & 7u) == 5;
}

static inline uint64_t ReadImm(const uint8_t*& p, int sz) {
    uint64_t v = 0;
    std::memcpy(&v, p, static_cast<size_t>(sz));
    p += sz;
    return v;
}

static inline int64_t ReadSImm(const uint8_t*& p, int sz) {
    return SignExt(ReadImm(p, sz), sz);
}

static inline void ReadXmm(const GuestState* s, unsigned reg, uint64_t out[2]) {
    out[0] = s->xmm.sse.data[reg & 15u][0];
    out[1] = s->xmm.sse.data[reg & 15u][1];
}

static inline void WriteXmm(GuestState* s, unsigned reg, const uint64_t in[2], bool clear_avx_high = false) {
    s->xmm.sse.data[reg & 15u][0] = in[0];
    s->xmm.sse.data[reg & 15u][1] = in[1];
    if (clear_avx_high) {
        s->avx_high[reg & 15u][0] = 0;
        s->avx_high[reg & 15u][1] = 0;
    }
}
static inline void ReadYmm(const GuestState* s, unsigned reg, uint64_t out[4]) {
    out[0] = s->xmm.sse.data[reg & 15u][0];
    out[1] = s->xmm.sse.data[reg & 15u][1];
    out[2] = s->avx_high[reg & 15u][0];
    out[3] = s->avx_high[reg & 15u][1];
}

static inline void WriteYmm(GuestState* s, unsigned reg, const uint64_t in[4], bool is_256) {
    s->xmm.sse.data[reg & 15u][0] = in[0];
    s->xmm.sse.data[reg & 15u][1] = in[1];
    s->avx_high[reg & 15u][0] = is_256 ? in[2] : 0;
    s->avx_high[reg & 15u][1] = is_256 ? in[3] : 0;
}

static inline void ReadYmmMem(const GuestState* s, const ModRM& m, bool is_256, uint64_t out[4]) {
    if (m.is_mem) {
        std::memset(out, 0, 32);
        std::memcpy(out, reinterpret_cast<const void*>(m.ea), is_256 ? 32u : 16u);
    } else {
        ReadYmm(s, m.rm, out);
        if (!is_256) { out[2] = 0; out[3] = 0; }
    }
}

static inline bool CmpFloat(float a, float b, uint8_t pred) {
    bool unord = std::isnan(a) || std::isnan(b);
    switch (pred & 0x1Fu) {
        case 0: case 16: return !unord && a == b;
        case 1: case 17: return !unord && a < b;
        case 2: case 18: return !unord && a <= b;
        case 3: case 19: return unord;
        case 4: case 20: return unord || a != b;
        case 5: case 21: return unord || !(a < b);
        case 6: case 22: return unord || !(a <= b);
        case 7: case 23: return !unord;
        case 8: case 24: return unord || a == b;
        case 9: case 25: return unord || a < b;
        case 10: case 26: return unord || a <= b;
        case 11: case 27: return false;
        case 12: case 28: return !unord && a != b;
        case 13: case 29: return !unord && !(a < b);
        case 14: case 30: return !unord && !(a <= b);
        case 15: case 31: return true;
        default: return false;
    }
}



struct ProfSlot {
    std::atomic<uint64_t> addr{0};
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> steps{0};
    std::atomic<uint64_t> ns{0};
};

struct ProfTable {
    static constexpr size_t kSlots = 64;
    ProfSlot slots[kSlots];
    std::atomic<uint64_t> last_dump_ns{0};

    static inline uint64_t NowNs() {
        struct timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
    }

    void Record(uint64_t off, uint64_t step_cnt, uint64_t elapsed_ns) {
        if (off == 0) off = 1;
        size_t idx = (off * 11400714819323198485ULL) >> 58;
        for (size_t i = 0; i < kSlots; ++i) {
            ProfSlot& sl = slots[(idx + i) & (kSlots - 1)];
            uint64_t cur = sl.addr.load(std::memory_order_relaxed);
            if (cur == off || (cur == 0 && sl.addr.compare_exchange_strong(cur, off, std::memory_order_relaxed))) {
                sl.calls.fetch_add(1, std::memory_order_relaxed);
                sl.steps.fetch_add(step_cnt, std::memory_order_relaxed);
                sl.ns.fetch_add(elapsed_ns, std::memory_order_relaxed);
                break;
            }
        }
        uint64_t now = NowNs();
        uint64_t prev = last_dump_ns.load(std::memory_order_relaxed);
        if (prev == 0) {
            last_dump_ns.compare_exchange_strong(prev, now, std::memory_order_relaxed);
            return;
        }
        if (now - prev >= 5000000000ULL &&
            last_dump_ns.compare_exchange_strong(prev, now, std::memory_order_relaxed)) {
            struct Row { uint64_t off, calls, steps, ns; };
            Row rows[kSlots];
            size_t n = 0;
            uint64_t total_ns = 0;
            for (size_t i = 0; i < kSlots; ++i) {
                uint64_t a = slots[i].addr.load(std::memory_order_relaxed);
                if (!a) continue;
                uint64_t c = slots[i].calls.exchange(0, std::memory_order_relaxed);
                uint64_t st = slots[i].steps.exchange(0, std::memory_order_relaxed);
                uint64_t t = slots[i].ns.exchange(0, std::memory_order_relaxed);
                if (c) {
                    rows[n++] = {a, c, st, t};
                    total_ns += t;
                }
            }
            if (n > 0) {
                for (size_t i = 0; i < n; ++i) {
                    for (size_t j = i + 1; j < n; ++j) {
                        if (rows[j].ns > rows[i].ns) { Row tmp = rows[i]; rows[i] = rows[j]; rows[j] = tmp; }
                    }
                }
                std::printf("SekiroInterp 5s: total=%.1fms", static_cast<double>(total_ns) / 1e6);
                size_t lim = n < 6 ? n : 6;
                for (size_t i = 0; i < lim; ++i) {
                    std::printf(" | +0x%llx:%llu(%.1fms,%lluM)",
                                static_cast<unsigned long long>(rows[i].off),
                                static_cast<unsigned long long>(rows[i].calls),
                                static_cast<double>(rows[i].ns) / 1e6,
                                static_cast<unsigned long long>(rows[i].steps / 1000000ULL));
                }
                std::printf("\n");
                std::fflush(stdout);
            }
        }
    }
};

inline ProfTable g_prof;

struct ProfScope {
    uint64_t entry_off;
    uint64_t start_ns;
    uint64_t native_ns = 0;
    const uint64_t& step_ref;
    ProfScope(uint64_t off, const uint64_t& st)
        : entry_off(off), start_ns(ProfTable::NowNs()), step_ref(st) {}
    ~ProfScope() {
        uint64_t elapsed = ProfTable::NowNs() - start_ns;
        uint64_t self_ns = (elapsed > native_ns) ? (elapsed - native_ns) : 0;
        g_prof.Record(entry_off, step_ref, self_ns);
    }
};

template <typename TryTailFn, typename CallCompiledFn>
bool RunFallback(GuestState* s, uint64_t base, uint64_t size,
                 TryTailFn try_tail, CallCompiledFn call_compiled) {
    Flags f{};
    f.LoadFrom(s);

    uint64_t rip = s->rip;
    int call_depth = 0;
    uint64_t step_count = 0;
    ProfScope prof_scope(rip - base, step_count);
    constexpr uint64_t kMaxSteps = 200000000ULL;

    auto handoff_jump = [&](uint64_t dest) -> int {
        // Returns: 1 = finished top-level, 2 = returned into interpreted caller, 0 = not compiled (keep stepping)
        s->rip = dest;
        f.StoreTo(s);
        if (!try_tail(s, dest)) {
            rip = dest;
            return 0;
        }
        if (call_depth == 0) return 1;
        --call_depth;
        f.LoadFrom(s);
        rip = s->rip;
        return 2;
    };

    for (uint64_t step = 0; step < kMaxSteps; ++step) {
        step_count = step + 1;
        if (rip < base || rip >= base + size) {
            std::fprintf(stderr, "SekiroInterp: RIP out of image bounds 0x%llx\n",
                         static_cast<unsigned long long>(rip));
            std::fflush(stderr);
            return false;
        }

        const uint8_t* insn_start = reinterpret_cast<const uint8_t*>(rip);
        const uint8_t* p = insn_start;

#if defined(__aarch64__)
        // Fast-path: VEX 2-byte (0xC5) / 3-byte (0xC4) never have legacy prefixes or REX.
        // Handles the hottest Havok SIMD ops directly with ARM64 NEON + switch jump table,
        // falling through to the full handler for any rare/unmatched VEX op.
        if (*p == 0xC5u || *p == 0xC4u) {
            const uint8_t* vp = p;
            uint8_t v_r = 0, v_x = 0, v_b = 0, v_m = 1, v_w = 0, v_vvvv = 0, v_l = 0, v_pp = 0;
            if (*vp++ == 0xC5u) {
                uint8_t b1 = *vp++;
                v_r = ((b1 >> 7) & 1u) ^ 1u;
                v_vvvv = ((b1 >> 3) & 0xFu) ^ 0xFu;
                v_l = (b1 >> 2) & 1u;
                v_pp = b1 & 3u;
            } else {
                uint8_t b1 = *vp++;
                uint8_t b2 = *vp++;
                v_r = ((b1 >> 7) & 1u) ^ 1u;
                v_x = ((b1 >> 6) & 1u) ^ 1u;
                v_b = ((b1 >> 5) & 1u) ^ 1u;
                v_m = b1 & 0x1Fu;
                v_w = (b2 >> 7) & 1u;
                v_vvvv = ((b2 >> 3) & 0xFu) ^ 0xFu;
                v_l = (b2 >> 2) & 1u;
                v_pp = b2 & 3u;
            }
            const uint8_t vop = *vp++;
            const bool is_256 = (v_l != 0);
            bool handled = false;

            auto load_f32 = [&](unsigned r, float32x4_t& lo, float32x4_t& hi) {
                r &= 15u;
                lo = vld1q_f32(reinterpret_cast<const float*>(s->xmm.sse.data[r]));
                if (is_256) hi = vld1q_f32(reinterpret_cast<const float*>(s->avx_high[r]));
            };
            auto store_f32 = [&](unsigned r, float32x4_t lo, float32x4_t hi) {
                r &= 15u;
                vst1q_f32(reinterpret_cast<float*>(s->xmm.sse.data[r]), lo);
                if (is_256) {
                    vst1q_f32(reinterpret_cast<float*>(s->avx_high[r]), hi);
                } else {
                    s->avx_high[r][0] = 0;
                    s->avx_high[r][1] = 0;
                }
            };
            auto load_rm_f32 = [&](const ModRM& m, float32x4_t& lo, float32x4_t& hi) {
                if (m.is_mem) {
                    lo = vld1q_f32(reinterpret_cast<const float*>(m.ea));
                    if (is_256) hi = vld1q_f32(reinterpret_cast<const float*>(m.ea + 16));
                } else {
                    load_f32(m.rm, lo, hi);
                }
            };

            if (v_m == 1) {
                if (vop == 0x77 && v_pp == 0) { // VZEROUPPER / VZEROALL
                    for (unsigned r = 0; r < 16; ++r) {
                        s->avx_high[r][0] = 0;
                        s->avx_high[r][1] = 0;
                        if (is_256) { s->xmm.sse.data[r][0] = 0; s->xmm.sse.data[r][1] = 0; }
                    }
                    handled = true;
                } else {
                    switch (vop) {
                        case 0x10: case 0x28: // VMOVUPS/UPD/APS/APD load
                            if (v_pp <= 1) {
                                ModRM m = DecodeModRM(s, vp, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, 0, false);
                                float32x4_t lo, hi{};
                                load_rm_f32(m, lo, hi);
                                store_f32(m.reg, lo, hi);
                                handled = true;
                            }
                            break;
                        case 0x11: case 0x29: // VMOVUPS/UPD/APS/APD store
                            if (v_pp <= 1) {
                                ModRM m = DecodeModRM(s, vp, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, 0, false);
                                float32x4_t lo, hi{};
                                load_f32(m.reg, lo, hi);
                                if (m.is_mem) {
                                    vst1q_f32(reinterpret_cast<float*>(m.ea), lo);
                                    if (is_256) vst1q_f32(reinterpret_cast<float*>(m.ea + 16), hi);
                                } else {
                                    store_f32(m.rm, lo, hi);
                                }
                                handled = true;
                            }
                            break;
                        case 0x6F: // VMOVDQA / VMOVDQU load
                            if (v_pp == 1 || v_pp == 2) {
                                ModRM m = DecodeModRM(s, vp, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, 0, false);
                                float32x4_t lo, hi{};
                                load_rm_f32(m, lo, hi);
                                store_f32(m.reg, lo, hi);
                                handled = true;
                            }
                            break;
                        case 0x7F: // VMOVDQA / VMOVDQU store
                            if (v_pp == 1 || v_pp == 2) {
                                ModRM m = DecodeModRM(s, vp, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, 0, false);
                                float32x4_t lo, hi{};
                                load_f32(m.reg, lo, hi);
                                if (m.is_mem) {
                                    vst1q_f32(reinterpret_cast<float*>(m.ea), lo);
                                    if (is_256) vst1q_f32(reinterpret_cast<float*>(m.ea + 16), hi);
                                } else {
                                    store_f32(m.rm, lo, hi);
                                }
                                handled = true;
                            }
                            break;
                        case 0x54: case 0x55: case 0x56: case 0x57: // VAND/VANDN/VOR/VXOR PS/PD
                            if (v_pp <= 1) {
                                ModRM m = DecodeModRM(s, vp, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, 0, false);
                                float32x4_t alo, ahi{}, blo, bhi{}, rlo, rhi{};
                                load_f32(v_vvvv, alo, ahi);
                                load_rm_f32(m, blo, bhi);
                                uint64x2_t a0 = vreinterpretq_u64_f32(alo), b0 = vreinterpretq_u64_f32(blo);
                                uint64x2_t a1 = vreinterpretq_u64_f32(ahi), b1 = vreinterpretq_u64_f32(bhi);
                                if (vop == 0x54) { rlo = vreinterpretq_f32_u64(vandq_u64(a0, b0)); if (is_256) rhi = vreinterpretq_f32_u64(vandq_u64(a1, b1)); }
                                else if (vop == 0x55) { rlo = vreinterpretq_f32_u64(vbicq_u64(b0, a0)); if (is_256) rhi = vreinterpretq_f32_u64(vbicq_u64(b1, a1)); }
                                else if (vop == 0x56) { rlo = vreinterpretq_f32_u64(vorrq_u64(a0, b0)); if (is_256) rhi = vreinterpretq_f32_u64(vorrq_u64(a1, b1)); }
                                else { rlo = vreinterpretq_f32_u64(veorq_u64(a0, b0)); if (is_256) rhi = vreinterpretq_f32_u64(veorq_u64(a1, b1)); }
                                store_f32(m.reg, rlo, rhi);
                                handled = true;
                            }
                            break;
                        case 0x58: case 0x5C: case 0x59: case 0x5E: case 0x5D: case 0x5F: // VADD/VSUB/VMUL/VDIV/VMIN/VMAX PS
                            if (v_pp == 0) {
                                ModRM m = DecodeModRM(s, vp, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, 0, false);
                                float32x4_t alo, ahi{}, blo, bhi{}, rlo, rhi{};
                                load_f32(v_vvvv, alo, ahi);
                                load_rm_f32(m, blo, bhi);
                                if (vop == 0x58) { rlo = vaddq_f32(alo, blo); if (is_256) rhi = vaddq_f32(ahi, bhi); }
                                else if (vop == 0x5C) { rlo = vsubq_f32(alo, blo); if (is_256) rhi = vsubq_f32(ahi, bhi); }
                                else if (vop == 0x59) { rlo = vmulq_f32(alo, blo); if (is_256) rhi = vmulq_f32(ahi, bhi); }
                                else if (vop == 0x5E) { rlo = vdivq_f32(alo, blo); if (is_256) rhi = vdivq_f32(ahi, bhi); }
                                else if (vop == 0x5D) { rlo = vbslq_f32(vcltq_f32(alo, blo), alo, blo); if (is_256) rhi = vbslq_f32(vcltq_f32(ahi, bhi), ahi, bhi); }
                                else { rlo = vbslq_f32(vcgtq_f32(alo, blo), alo, blo); if (is_256) rhi = vbslq_f32(vcgtq_f32(ahi, bhi), ahi, bhi); }
                                store_f32(m.reg, rlo, rhi);
                                handled = true;
                            }
                            break;
                        case 0x14: case 0x15: // VUNPCKLPS / VUNPCKHPS
                            if (v_pp == 0) {
                                ModRM m = DecodeModRM(s, vp, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, 0, false);
                                float32x4_t alo, ahi{}, blo, bhi{}, rlo, rhi{};
                                load_f32(v_vvvv, alo, ahi);
                                load_rm_f32(m, blo, bhi);
                                if (vop == 0x14) { rlo = vzip1q_f32(alo, blo); if (is_256) rhi = vzip1q_f32(ahi, bhi); }
                                else { rlo = vzip2q_f32(alo, blo); if (is_256) rhi = vzip2q_f32(ahi, bhi); }
                                store_f32(m.reg, rlo, rhi);
                                handled = true;
                            }
                            break;
                        default:
                            break;
                    }
                }
            } else if (v_m == 2 && v_pp == 1 && v_w == 0) {
                switch (vop) {
                    case 0x18: { // VBROADCASTSS
                        ModRM m = DecodeModRM(s, vp, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, 0, false);
                        float val = m.is_mem ? *reinterpret_cast<const float*>(m.ea)
                                             : *reinterpret_cast<const float*>(&s->xmm.sse.data[m.rm & 15u][0]);
                        float32x4_t v = vdupq_n_f32(val);
                        store_f32(m.reg, v, v);
                        handled = true;
                        break;
                    }
                    case 0x98: case 0xA8: case 0xB8: // VFMADD132/213/231PS
                    case 0x9A: case 0xAA: case 0xBA: // VFMSUB132/213/231PS
                    case 0x9C: case 0xAC: case 0xBC: { // VFNMADD132/213/231PS
                        ModRM m = DecodeModRM(s, vp, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, 0, false);
                        float32x4_t dlo, dhi{}, vlo, vhi{}, mlo, mhi{}, rlo, rhi{};
                        load_f32(m.reg, dlo, dhi);
                        load_f32(v_vvvv, vlo, vhi);
                        load_rm_f32(m, mlo, mhi);
                        auto do_fma = [&](float32x4_t d, float32x4_t v, float32x4_t rm) -> float32x4_t {
                            switch (vop) {
                                case 0x98: return vfmaq_f32(v, d, rm);
                                case 0xA8: return vfmaq_f32(rm, v, d);
                                case 0xB8: return vfmaq_f32(d, v, rm);
                                case 0x9A: return vfmaq_f32(vnegq_f32(v), d, rm);
                                case 0xAA: return vfmaq_f32(vnegq_f32(rm), v, d);
                                case 0xBA: return vfmaq_f32(vnegq_f32(d), v, rm);
                                case 0x9C: return vfmsq_f32(v, d, rm);
                                case 0xAC: return vfmsq_f32(rm, v, d);
                                default:   return vfmsq_f32(d, v, rm); // 0xBC
                            }
                        };
                        rlo = do_fma(dlo, vlo, mlo);
                        if (is_256) rhi = do_fma(dhi, vhi, mhi);
                        store_f32(m.reg, rlo, rhi);
                        handled = true;
                        break;
                    }
                    default:
                        break;
                }
            }
            if (handled) {
                rip += static_cast<uint64_t>(vp - insn_start);
                continue;
            }
        }
#endif

        bool p66 = false, pf2 = false, pf3 = false, addr32 = false;
        uint8_t seg = 0;
        bool has_rex = false, rex_w = false, rex_r = false, rex_x = false, rex_b = false;

        // Parse legacy prefixes + REX
        for (;;) {
            uint8_t b = *p;
            if (b == 0x66) { p66 = true; ++p; }
            else if (b == 0x67) { addr32 = true; ++p; }
            else if (b == 0xF2) { pf2 = true; ++p; }
            else if (b == 0xF3) { pf3 = true; ++p; }
            else if (b == 0x64 || b == 0x65) { seg = b; ++p; }
            else if (b == 0x2E || b == 0x3E || b == 0x26 || b == 0x36 || b == 0xF0) { ++p; }
            else break;
        }
        if ((*p & 0xF0u) == 0x40u) {
            uint8_t rex = *p++;
            has_rex = true;
            rex_w = (rex & 8u) != 0;
            rex_r = (rex & 4u) != 0;
            rex_x = (rex & 2u) != 0;
            rex_b = (rex & 1u) != 0;
        }

        const int op_sz = rex_w ? 8 : (p66 ? 2 : 4);
        const int imm_sz = rex_w ? 4 : (p66 ? 2 : 4);
        uint8_t op = *p++;

        auto bail = [&]() -> bool {
            char hex[64];
            size_t pos = 0;
            for (int i = 0; i < 12 && (rip - base + i) < size; ++i) {
                pos += static_cast<size_t>(std::snprintf(hex + pos, sizeof(hex) - pos, "%02x ", insn_start[i]));
            }
            std::fprintf(stderr, "SekiroInterp: unhandled opcode at +0x%llx (step=%llu): %s\n",
                         static_cast<unsigned long long>(rip - base),
                         static_cast<unsigned long long>(step), hex);
            std::fflush(stderr);
            s->rip = rip;
            f.StoreTo(s);
            return false;
        };

        // VEX 2-byte (0xC5) or 3-byte (0xC4): BMI1/2 + full 128/256-bit AVX + VMASKMOVPS/PD + FMA3
        if (!has_rex && (op == 0xC4 || op == 0xC5)) {
            uint8_t v_r = 0, v_x = 0, v_b = 0, v_m = 1, v_w = 0, v_vvvv = 0, v_l = 0, v_pp = 0;
            if (op == 0xC5) {
                uint8_t b1 = *p++;
                v_r = ((b1 >> 7) & 1u) ^ 1u;
                v_vvvv = ((b1 >> 3) & 0xFu) ^ 0xFu;
                v_l = (b1 >> 2) & 1u;
                v_pp = b1 & 3u;
            } else {
                uint8_t b1 = *p++;
                uint8_t b2 = *p++;
                v_r = ((b1 >> 7) & 1u) ^ 1u;
                v_x = ((b1 >> 6) & 1u) ^ 1u;
                v_b = ((b1 >> 5) & 1u) ^ 1u;
                v_m = b1 & 0x1Fu;
                v_w = (b2 >> 7) & 1u;
                v_vvvv = ((b2 >> 3) & 0xFu) ^ 0xFu;
                v_l = (b2 >> 2) & 1u;
                v_pp = b2 & 3u;
            }
            uint8_t vop = *p++;
            const bool is_256 = (v_l != 0);
            const int vsz = v_w ? 8 : 4;

            // VZEROUPPER (0x77, v_l=0) / VZEROALL (0x77, v_l=1) have no ModRM!
            if (v_m == 1 && v_pp == 0 && vop == 0x77) {
                for (unsigned r = 0; r < 16; ++r) {
                    s->avx_high[r][0] = 0;
                    s->avx_high[r][1] = 0;
                    if (is_256) {
                        s->xmm.sse.data[r][0] = 0;
                        s->xmm.sse.data[r][1] = 0;
                    }
                }
                rip += static_cast<uint64_t>(p - insn_start);
                continue;
            }

            ModRM m = DecodeModRM(s, p, rip, insn_start, v_r != 0, v_x != 0, v_b != 0, seg, addr32);

            // --- BMI1 / BMI2 ---
            if (v_m == 2 && v_pp == 0 && vop == 0xF2) { // ANDN
                uint64_t src1 = ReadReg(s, v_vvvv, vsz, true);
                uint64_t src2 = ReadRM(s, m, vsz, true);
                uint64_t res = (~src1) & src2 & MaskBits(vsz);
                WriteReg(s, m.reg, vsz, res, true);
                f.cf = false; f.of = false;
                f.zf = (res == 0);
                f.sf = (res & SignBit(vsz)) != 0;
            } else if (v_m == 2 && vop == 0xF7) { // BEXTR (pp=0) / SHLX (pp=1) / SARX (pp=2) / SHRX (pp=3)
                uint64_t src = ReadRM(s, m, vsz, true);
                if (v_pp == 0) { // BEXTR
                    uint64_t ctrl = s->gregs[v_vvvv];
                    unsigned start = static_cast<unsigned>(ctrl & 0xFFu);
                    unsigned len = static_cast<unsigned>((ctrl >> 8) & 0xFFu);
                    unsigned bits = static_cast<unsigned>(vsz * 8);
                    uint64_t res = 0;
                    if (start < bits && len > 0) {
                        uint64_t shifted = src >> start;
                        res = (len >= 64) ? shifted : (shifted & ((1ULL << len) - 1ULL));
                        res &= MaskBits(vsz);
                    }
                    WriteReg(s, m.reg, vsz, res, true);
                    f.zf = (res == 0);
                    f.cf = false; f.of = false;
                } else {
                    uint8_t cnt = static_cast<uint8_t>(s->gregs[v_vvvv] & (vsz == 8 ? 63u : 31u));
                    uint64_t res = 0;
                    if (v_pp == 1) res = (src << cnt) & MaskBits(vsz);
                    else if (v_pp == 3) res = src >> cnt;
                    else res = static_cast<uint64_t>(SignExt(src, vsz) >> cnt) & MaskBits(vsz);
                    WriteReg(s, m.reg, vsz, res, true);
                }
            } else if (v_m == 2 && v_pp == 0 && vop == 0xF3) { // BLSR/BLSMSK/BLSI
                uint64_t src = ReadRM(s, m, vsz, true);
                uint64_t res = 0;
                uint8_t sub = m.reg & 7u;
                if (sub == 1) res = src & (src - 1);
                else if (sub == 2) res = src ^ (src - 1);
                else if (sub == 3) res = src & (0ULL - src);
                else return bail();
                res &= MaskBits(vsz);
                WriteReg(s, v_vvvv, vsz, res, true);
                f.zf = (res == 0);
                f.sf = (res & SignBit(vsz)) != 0;
                f.cf = (sub == 1 || sub == 2) ? (src == 0) : (src != 0);
                f.of = false;
            // --- VMASKMOVPS / VMASKMOVPD (the main reason units are marked dirty!) ---
            } else if (v_m == 2 && v_pp == 1 && (vop == 0x2C || vop == 0x2E)) { // VMASKMOVPS load (2C) / store (2E)
                uint64_t mask_raw[4];
                ReadYmm(s, v_vvvv, mask_raw);
                uint32_t mask[8];
                std::memcpy(mask, mask_raw, 32);
                const int lanes = is_256 ? 8 : 4;
                if (vop == 0x2C) {
                    uint32_t out[8] = {};
                    for (int i = 0; i < lanes; ++i) {
                        if (mask[i] & 0x80000000u) {
                            std::memcpy(&out[i], reinterpret_cast<const void*>(m.ea + static_cast<uint64_t>(i) * 4u), 4);
                        }
                    }
                    uint64_t out64[4];
                    std::memcpy(out64, out, 32);
                    WriteYmm(s, m.reg, out64, is_256);
                } else {
                    uint64_t src_raw[4];
                    ReadYmm(s, m.reg, src_raw);
                    uint32_t src32[8];
                    std::memcpy(src32, src_raw, 32);
                    for (int i = 0; i < lanes; ++i) {
                        if (mask[i] & 0x80000000u) {
                            std::memcpy(reinterpret_cast<void*>(m.ea + static_cast<uint64_t>(i) * 4u), &src32[i], 4);
                        }
                    }
                }
            } else if (v_m == 2 && v_pp == 1 && (vop == 0x2D || vop == 0x2F)) { // VMASKMOVPD load (2D) / store (2F)
                uint64_t mask[4];
                ReadYmm(s, v_vvvv, mask);
                const int lanes = is_256 ? 4 : 2;
                if (vop == 0x2D) {
                    uint64_t out[4] = {};
                    for (int i = 0; i < lanes; ++i) {
                        if (mask[i] & 0x8000000000000000ULL) {
                            std::memcpy(&out[i], reinterpret_cast<const void*>(m.ea + static_cast<uint64_t>(i) * 8u), 8);
                        }
                    }
                    WriteYmm(s, m.reg, out, is_256);
                } else {
                    uint64_t src64[4];
                    ReadYmm(s, m.reg, src64);
                    for (int i = 0; i < lanes; ++i) {
                        if (mask[i] & 0x8000000000000000ULL) {
                            std::memcpy(reinterpret_cast<void*>(m.ea + static_cast<uint64_t>(i) * 8u), &src64[i], 8);
                        }
                    }
                }
            // --- Scalar VMOVSS / VMOVSD ---
            } else if (v_m == 1 && !is_256 && (vop == 0x10 || vop == 0x11) && (v_pp == 2 || v_pp == 3)) {
                const int fsz = (v_pp == 2) ? 4 : 8;
                if (vop == 0x10) {
                    uint64_t dst[2] = {0, 0};
                    if (m.is_mem) {
                        dst[0] = ReadMem(m.ea, fsz);
                    } else {
                        ReadXmm(s, v_vvvv, dst);
                        uint64_t src[2];
                        ReadXmm(s, m.rm, src);
                        if (fsz == 4) dst[0] = (dst[0] & 0xFFFFFFFF00000000ULL) | (src[0] & 0xFFFFFFFFULL);
                        else dst[0] = src[0];
                    }
                    WriteXmm(s, m.reg, dst, true);
                } else {
                    uint64_t src[2];
                    ReadXmm(s, m.reg, src);
                    if (m.is_mem) WriteMem(m.ea, fsz, src[0]);
                    else {
                        uint64_t dst[2];
                        ReadXmm(s, v_vvvv, dst);
                        if (fsz == 4) dst[0] = (dst[0] & 0xFFFFFFFF00000000ULL) | (src[0] & 0xFFFFFFFFULL);
                        else dst[0] = src[0];
                        WriteXmm(s, m.rm, dst, true);
                    }
                }
            // --- 128/256-bit Vector Moves (VMOVUPS/VMOVAPS/VMOVUPD/VMOVAPD/VMOVDQA/VMOVDQU/VMOVSLDUP/VMOVSHDUP) ---
            } else if (v_m == 1 && (vop == 0x28 || vop == 0x10 || vop == 0x6F) && (v_pp == 0 || v_pp == 1 || v_pp == 2 || v_pp == 3)) {
                uint64_t v[4];
                ReadYmmMem(s, m, is_256, v);
                WriteYmm(s, m.reg, v, is_256);
            } else if (v_m == 1 && (vop == 0x29 || vop == 0x11 || vop == 0x7F || vop == 0x2B || vop == 0xE7)) {
                uint64_t v[4];
                ReadYmm(s, m.reg, v);
                if (m.is_mem) std::memcpy(reinterpret_cast<void*>(m.ea), v, is_256 ? 32u : 16u);
                else WriteYmm(s, m.rm, v, is_256);
            } else if (v_m == 1 && vop == 0x12 && v_pp == 2) { // VMOVSLDUP
                uint64_t src[4]; ReadYmmMem(s, m, is_256, src);
                uint32_t a[8], r[8] = {}; std::memcpy(a, src, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; i += 2) { r[i] = a[i]; r[i + 1] = a[i]; }
                uint64_t out[4]; std::memcpy(out, r, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && vop == 0x16 && v_pp == 2) { // VMOVSHDUP
                uint64_t src[4]; ReadYmmMem(s, m, is_256, src);
                uint32_t a[8], r[8] = {}; std::memcpy(a, src, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; i += 2) { r[i] = a[i + 1]; r[i + 1] = a[i + 1]; }
                uint64_t out[4]; std::memcpy(out, r, 32);
                WriteYmm(s, m.reg, out, is_256);
            // --- Bitwise Vector (VXORPS/PD/VPXOR, VANDPS/PD/VPAND, VORPS/PD/VPOR, VANDNPS/PD/VPANDN) ---
            } else if (v_m == 1 && (vop == 0x57 || vop == 0xEF || vop == 0x54 || vop == 0xDB ||
                                    vop == 0x56 || vop == 0xEB || vop == 0x55 || vop == 0xDF)) {
                uint64_t a[4], b[4], r[4] = {};
                ReadYmm(s, v_vvvv, a);
                ReadYmmMem(s, m, is_256, b);
                int q = is_256 ? 4 : 2;
                for (int i = 0; i < q; ++i) {
                    if (vop == 0x57 || vop == 0xEF) r[i] = a[i] ^ b[i];
                    else if (vop == 0x54 || vop == 0xDB) r[i] = a[i] & b[i];
                    else if (vop == 0x56 || vop == 0xEB) r[i] = a[i] | b[i];
                    else r[i] = (~a[i]) & b[i];
                }
                WriteYmm(s, m.reg, r, is_256);
            // --- VMOVD / VMOVQ ---
            } else if (v_m == 1 && v_pp == 1 && vop == 0x6E) {
                uint64_t v[2] = {ReadRM(s, m, vsz, true), 0};
                WriteXmm(s, m.reg, v, true);
            } else if (v_m == 1 && v_pp == 1 && vop == 0x7E) {
                uint64_t v[2]; ReadXmm(s, m.reg, v);
                WriteRM(s, m, vsz, v[0], true);
            } else if (v_m == 1 && v_pp == 2 && vop == 0x7E) { // VMOVQ xmm, xmm/m64
                uint64_t v[2] = {0, 0};
                if (m.is_mem) v[0] = ReadMem(m.ea, 8);
                else { uint64_t t[2]; ReadXmm(s, m.rm, t); v[0] = t[0]; }
                WriteXmm(s, m.reg, v, true);
            } else if (v_m == 1 && v_pp == 1 && vop == 0xD6) { // VMOVQ xmm/m64, xmm
                uint64_t v[2]; ReadXmm(s, m.reg, v);
                if (m.is_mem) WriteMem(m.ea, 8, v[0]);
                else { uint64_t z[2] = {v[0], 0}; WriteXmm(s, m.rm, z, true); }
            // --- Floating-Point Arithmetic (VADD/VSUB/VMUL/VDIV/VMIN/VMAX/VSQRT/VRSQRT/VRCP PS/PD/SS/SD) ---
            } else if (v_m == 1 && (vop == 0x58 || vop == 0x5C || vop == 0x59 || vop == 0x5E ||
                                    vop == 0x5D || vop == 0x5F || vop == 0x51 || vop == 0x52 || vop == 0x53)) {
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a);
                if (v_pp == 2) { // SS
                    float fa, fb, fr = 0;
                    uint32_t a32 = static_cast<uint32_t>(a[0]);
                    uint32_t b32 = m.is_mem ? static_cast<uint32_t>(ReadMem(m.ea, 4)) : static_cast<uint32_t>(s->xmm.sse.data[m.rm][0]);
                    std::memcpy(&fa, &a32, 4); std::memcpy(&fb, &b32, 4);
                    if (vop == 0x58) fr = fa + fb;
                    else if (vop == 0x5C) fr = fa - fb;
                    else if (vop == 0x59) fr = fa * fb;
                    else if (vop == 0x5E) fr = fa / fb;
                    else if (vop == 0x5D) fr = (fa < fb) ? fa : fb;
                    else if (vop == 0x5F) fr = (fa > fb) ? fa : fb;
                    else if (vop == 0x51) fr = std::sqrt(fb);
                    else if (vop == 0x52) fr = 1.0f / std::sqrt(fb);
                    else fr = 1.0f / fb;
                    uint32_t r32 = 0; std::memcpy(&r32, &fr, 4);
                    out[0] = (a[0] & 0xFFFFFFFF00000000ULL) | r32;
                    out[1] = a[1];
                    WriteYmm(s, m.reg, out, false);
                } else if (v_pp == 3) { // SD
                    double da, db, dr = 0;
                    uint64_t b64 = m.is_mem ? ReadMem(m.ea, 8) : s->xmm.sse.data[m.rm][0];
                    std::memcpy(&da, &a[0], 8); std::memcpy(&db, &b64, 8);
                    if (vop == 0x58) dr = da + db;
                    else if (vop == 0x5C) dr = da - db;
                    else if (vop == 0x59) dr = da * db;
                    else if (vop == 0x5E) dr = da / db;
                    else if (vop == 0x5D) dr = (da < db) ? da : db;
                    else if (vop == 0x5F) dr = (da > db) ? da : db;
                    else if (vop == 0x51) dr = std::sqrt(db);
                    else return bail();
                    std::memcpy(&out[0], &dr, 8);
                    out[1] = a[1];
                    WriteYmm(s, m.reg, out, false);
                } else if (v_pp == 0) { // PS (4 or 8 floats)
                    ReadYmmMem(s, m, is_256, b);
                    float fa[8], fb[8], fr[8] = {};
                    std::memcpy(fa, a, 32); std::memcpy(fb, b, 32);
                    int lanes = is_256 ? 8 : 4;
                    for (int i = 0; i < lanes; ++i) {
                        if (vop == 0x58) fr[i] = fa[i] + fb[i];
                        else if (vop == 0x5C) fr[i] = fa[i] - fb[i];
                        else if (vop == 0x59) fr[i] = fa[i] * fb[i];
                        else if (vop == 0x5E) fr[i] = fa[i] / fb[i];
                        else if (vop == 0x5D) fr[i] = (fa[i] < fb[i]) ? fa[i] : fb[i];
                        else if (vop == 0x5F) fr[i] = (fa[i] > fb[i]) ? fa[i] : fb[i];
                        else if (vop == 0x51) fr[i] = std::sqrt(fb[i]);
                        else if (vop == 0x52) fr[i] = 1.0f / std::sqrt(fb[i]);
                        else fr[i] = 1.0f / fb[i];
                    }
                    std::memcpy(out, fr, 32);
                    WriteYmm(s, m.reg, out, is_256);
                } else { // PD (2 or 4 doubles)
                    ReadYmmMem(s, m, is_256, b);
                    double da[4], db[4], dr[4] = {};
                    std::memcpy(da, a, 32); std::memcpy(db, b, 32);
                    int lanes = is_256 ? 4 : 2;
                    for (int i = 0; i < lanes; ++i) {
                        if (vop == 0x58) dr[i] = da[i] + db[i];
                        else if (vop == 0x5C) dr[i] = da[i] - db[i];
                        else if (vop == 0x59) dr[i] = da[i] * db[i];
                        else if (vop == 0x5E) dr[i] = da[i] / db[i];
                        else if (vop == 0x5D) dr[i] = (da[i] < db[i]) ? da[i] : db[i];
                        else if (vop == 0x5F) dr[i] = (da[i] > db[i]) ? da[i] : db[i];
                        else if (vop == 0x51) dr[i] = std::sqrt(db[i]);
                        else return bail();
                    }
                    std::memcpy(out, dr, 32);
                    WriteYmm(s, m.reg, out, is_256);
                }
            // --- VBROADCASTSS / VBROADCASTSD / VBROADCASTF128 ---
            } else if (v_m == 2 && v_pp == 1 && (vop == 0x18 || vop == 0x19 || vop == 0x1A)) {
                uint64_t out[4] = {};
                if (vop == 0x18) { // VBROADCASTSS
                    uint32_t val = m.is_mem ? static_cast<uint32_t>(ReadMem(m.ea, 4)) : static_cast<uint32_t>(s->xmm.sse.data[m.rm][0]);
                    uint32_t r[8]; for (int i = 0; i < 8; ++i) r[i] = val;
                    std::memcpy(out, r, 32);
                } else if (vop == 0x19) { // VBROADCASTSD
                    uint64_t val = m.is_mem ? ReadMem(m.ea, 8) : s->xmm.sse.data[m.rm][0];
                    for (int i = 0; i < 4; ++i) out[i] = val;
                } else { // VBROADCASTF128
                    uint64_t lo[2]; std::memcpy(lo, reinterpret_cast<const void*>(m.ea), 16);
                    out[0] = lo[0]; out[1] = lo[1]; out[2] = lo[0]; out[3] = lo[1];
                }
                WriteYmm(s, m.reg, out, is_256);
            // --- VCMPPS ---
            } else if (v_m == 1 && v_pp == 0 && vop == 0xC2) {
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                float fa[8], fb[8]; uint32_t r[8] = {};
                std::memcpy(fa, a, 32); std::memcpy(fb, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) r[i] = CmpFloat(fa[i], fb[i], imm) ? 0xFFFFFFFFu : 0u;
                std::memcpy(out, r, 32);
                WriteYmm(s, m.reg, out, is_256);
            // --- VSHUFPS ---
            } else if (v_m == 1 && v_pp == 0 && vop == 0xC6) {
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint32_t fa[8], fb[8], r[8] = {};
                std::memcpy(fa, a, 32); std::memcpy(fb, b, 32);
                int blocks = is_256 ? 2 : 1;
                for (int blk = 0; blk < blocks; ++blk) {
                    int base_i = blk * 4;
                    r[base_i + 0] = fa[base_i + (imm & 3u)];
                    r[base_i + 1] = fa[base_i + ((imm >> 2) & 3u)];
                    r[base_i + 2] = fb[base_i + ((imm >> 4) & 3u)];
                    r[base_i + 3] = fb[base_i + ((imm >> 6) & 3u)];
                }
                std::memcpy(out, r, 32);
                WriteYmm(s, m.reg, out, is_256);
            // --- VUNPCKLPS (0x14) / VUNPCKHPS (0x15) ---
            } else if (v_m == 1 && v_pp == 0 && (vop == 0x14 || vop == 0x15)) {
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint32_t fa[8], fb[8], r[8] = {};
                std::memcpy(fa, a, 32); std::memcpy(fb, b, 32);
                int blocks = is_256 ? 2 : 1;
                int off_i = (vop == 0x14) ? 0 : 2;
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 4;
                    r[bi + 0] = fa[bi + off_i + 0]; r[bi + 1] = fb[bi + off_i + 0];
                    r[bi + 2] = fa[bi + off_i + 1]; r[bi + 3] = fb[bi + off_i + 1];
                }
                std::memcpy(out, r, 32);
                WriteYmm(s, m.reg, out, is_256);
            // --- VPERMILPS imm8 (0F3A 0x04) / VPERM2F128 (0F3A 0x06) / VINSERTF128 (0F3A 0x18) / VEXTRACTF128 (0F3A 0x19) ---
            } else if (v_m == 3 && v_pp == 1 && vop == 0x04) { // VPERMILPS imm8
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t b[4], out[4] = {};
                ReadYmmMem(s, m, is_256, b);
                uint32_t fb[8], r[8] = {}; std::memcpy(fb, b, 32);
                int blocks = is_256 ? 2 : 1;
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 4;
                    for (int j = 0; j < 4; ++j) r[bi + j] = fb[bi + ((imm >> (j * 2)) & 3u)];
                }
                std::memcpy(out, r, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x18) { // VINSERTF128
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1)) & 1u;
                uint64_t a[4], b[2];
                ReadYmm(s, v_vvvv, a);
                if (m.is_mem) std::memcpy(b, reinterpret_cast<const void*>(m.ea), 16);
                else ReadXmm(s, m.rm, b);
                a[imm * 2 + 0] = b[0]; a[imm * 2 + 1] = b[1];
                WriteYmm(s, m.reg, a, true);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x19) { // VEXTRACTF128
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1)) & 1u;
                uint64_t a[4]; ReadYmm(s, m.reg, a);
                uint64_t lo[2] = {a[imm * 2 + 0], a[imm * 2 + 1]};
                if (m.is_mem) std::memcpy(reinterpret_cast<void*>(m.ea), lo, 16);
                else WriteXmm(s, m.rm, lo, true);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x4A) { // VBLENDVPS
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                unsigned mask_reg = (imm >> 4) & 0xFu;
                uint64_t a[4], b[4], mk[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b); ReadYmm(s, mask_reg, mk);
                uint32_t fa[8], fb[8], fm[8], r[8] = {};
                std::memcpy(fa, a, 32); std::memcpy(fb, b, 32); std::memcpy(fm, mk, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) r[i] = (fm[i] & 0x80000000u) ? fb[i] : fa[i];
                std::memcpy(out, r, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x0C) { // VBLENDPS imm8
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint32_t fa[8], fb[8], r[8] = {};
                std::memcpy(fa, a, 32); std::memcpy(fb, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) r[i] = ((imm >> i) & 1u) ? fb[i] : fa[i];
                std::memcpy(out, r, 32);
                WriteYmm(s, m.reg, out, is_256);
            // --- VUCOMISS / VUCOMISD / VCOMISS / VCOMISD ---
            } else if (v_m == 1 && (vop == 0x2E || vop == 0x2F) && (v_pp == 0 || v_pp == 1)) {
                uint64_t a[2]; ReadXmm(s, m.reg, a);
                uint64_t b = m.is_mem ? ReadMem(m.ea, v_pp ? 8 : 4) : s->xmm.sse.data[m.rm][0];
                f.of = f.af = f.sf = false;
                if (v_pp == 1) {
                    double da, db; std::memcpy(&da, &a[0], 8); std::memcpy(&db, &b, 8);
                    if (std::isnan(da) || std::isnan(db)) { f.zf = f.pf = f.cf = true; }
                    else { f.pf = false; f.zf = (da == db); f.cf = (da < db); }
                } else {
                    float fa, fb; uint32_t a32 = static_cast<uint32_t>(a[0]), b32 = static_cast<uint32_t>(b);
                    std::memcpy(&fa, &a32, 4); std::memcpy(&fb, &b32, 4);
                    if (std::isnan(fa) || std::isnan(fb)) { f.zf = f.pf = f.cf = true; }
                    else { f.pf = false; f.zf = (fa == fb); f.cf = (fa < fb); }
                }
            // --- VFMADD132/213/231 PS/SS & VFMSUB/VFNMADD/VFNMSUB (0F38 0x98..0xBF, v_pp=1, v_w=0) ---
            } else if (v_m == 2 && v_pp == 1 && v_w == 0 && (vop >= 0x98 && vop <= 0xBF)) {
                uint8_t kind = (vop >> 4) & 3u; // 1=132 (0x9x), 2=213 (0xAx), 3=231 (0xBx)
                uint8_t sub = vop & 0xFu;
                bool is_scalar = (sub & 1u) != 0;
                uint64_t d[4], v[4], mval[4], out[4] = {};
                ReadYmm(s, m.reg, d);
                ReadYmm(s, v_vvvv, v);
                if (is_scalar) {
                    mval[0] = m.is_mem ? ReadMem(m.ea, 4) : s->xmm.sse.data[m.rm][0];
                } else {
                    ReadYmmMem(s, m, is_256, mval);
                }
                float fd[8], fv[8], fm[8], fr[8] = {};
                std::memcpy(fd, d, 32); std::memcpy(fv, v, 32); std::memcpy(fm, mval, 32);
                int lanes = is_scalar ? 1 : (is_256 ? 8 : 4);
                for (int i = 0; i < lanes; ++i) {
                    float x = 0, y = 0, z = 0;
                    if (kind == 1) { x = fd[i]; y = fm[i]; z = fv[i]; }      // 132
                    else if (kind == 2) { x = fv[i]; y = fd[i]; z = fm[i]; } // 213
                    else { x = fv[i]; y = fm[i]; z = fd[i]; }                // 231
                    uint8_t op_base = sub & 0xEu;
                    if (op_base == 0x8) fr[i] = x * y + z;       // FMADD
                    else if (op_base == 0xA) fr[i] = x * y - z;  // FMSUB
                    else if (op_base == 0xC) fr[i] = -(x * y) + z; // FNMADD
                    else if (op_base == 0xE) fr[i] = -(x * y) - z; // FNMSUB
                    else return bail();
                }
                if (is_scalar) {
                    uint32_t r32 = 0; std::memcpy(&r32, &fr[0], 4);
                    out[0] = (d[0] & 0xFFFFFFFF00000000ULL) | r32;
                    out[1] = d[1];
                    WriteYmm(s, m.reg, out, false);
                } else {
                    std::memcpy(out, fr, 32);
                    WriteYmm(s, m.reg, out, is_256);
                }
            // --- Integer SIMD (VPADDD/VPSUBD/VPCMPEQD/VPCMPGTD/VPSHUFD/VPMULLD/VPSLLD/VPSRLD/VPSRAD) ---
            } else if (v_m == 1 && v_pp == 1 && (vop == 0xFE || vop == 0xFA || vop == 0x76 || vop == 0x66)) {
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int32_t ia[8], ib[8], ir[8] = {};
                std::memcpy(ia, a, 32); std::memcpy(ib, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) {
                    if (vop == 0xFE) ir[i] = ia[i] + ib[i];
                    else if (vop == 0xFA) ir[i] = ia[i] - ib[i];
                    else if (vop == 0x76) ir[i] = (ia[i] == ib[i]) ? -1 : 0;
                    else ir[i] = (ia[i] > ib[i]) ? -1 : 0;
                }
                std::memcpy(out, ir, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && v_pp == 1 && vop == 0x70) { // VPSHUFD
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t b[4], out[4] = {};
                ReadYmmMem(s, m, is_256, b);
                uint32_t ib[8], ir[8] = {}; std::memcpy(ib, b, 32);
                int blocks = is_256 ? 2 : 1;
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 4;
                    for (int j = 0; j < 4; ++j) ir[bi + j] = ib[bi + ((imm >> (j * 2)) & 3u)];
                }
                std::memcpy(out, ir, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && v_pp == 1 && vop == 0x72) { // VPSRLD (/2), VPSRAD (/4), VPSLLD (/6) imm8
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t b[4], out[4] = {};
                ReadYmm(s, m.rm, b);
                uint32_t ub[8], ur[8] = {}; int32_t sb[8];
                std::memcpy(ub, b, 32); std::memcpy(sb, b, 32);
                int lanes = is_256 ? 8 : 4;
                uint8_t sub = m.reg & 7u;
                for (int i = 0; i < lanes; ++i) {
                    if (sub == 2) ur[i] = (imm >= 32) ? 0u : (ub[i] >> imm);
                    else if (sub == 4) ur[i] = static_cast<uint32_t>((imm >= 32) ? (sb[i] < 0 ? -1 : 0) : (sb[i] >> imm));
                    else if (sub == 6) ur[i] = (imm >= 32) ? 0u : (ub[i] << imm);
                    else return bail();
                }
                std::memcpy(out, ur, 32);
                WriteYmm(s, v_vvvv, out, is_256);
            } else if (v_m == 1 && v_pp == 0 && vop == 0x5B) { // VCVTDQ2PS
                uint64_t b[4], out[4] = {};
                ReadYmmMem(s, m, is_256, b);
                int32_t ib[8]; float fr[8] = {};
                std::memcpy(ib, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) fr[i] = static_cast<float>(ib[i]);
                std::memcpy(out, fr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && (v_pp == 1 || v_pp == 2) && vop == 0x5B) { // VCVTPS2DQ / VCVTTPS2DQ
                uint64_t b[4], out[4] = {};
                ReadYmmMem(s, m, is_256, b);
                float fb[8]; int32_t ir[8] = {};
                std::memcpy(fb, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) ir[i] = (v_pp == 2) ? static_cast<int32_t>(fb[i]) : static_cast<int32_t>(std::nearbyint(fb[i]));
                std::memcpy(out, ir, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && (v_pp == 2 || v_pp == 3) && vop == 0x2A) { // VCVTSI2SS / VCVTSI2SD
                uint64_t a[2]; ReadXmm(s, v_vvvv, a);
                int64_t iv = SignExt(ReadRM(s, m, vsz, true), vsz);
                if (v_pp == 2) {
                    float fr = static_cast<float>(iv); uint32_t r32 = 0; std::memcpy(&r32, &fr, 4);
                    a[0] = (a[0] & 0xFFFFFFFF00000000ULL) | r32;
                } else {
                    double dr = static_cast<double>(iv); std::memcpy(&a[0], &dr, 8);
                }
                WriteXmm(s, m.reg, a, true);
            } else if (v_m == 1 && (v_pp == 2 || v_pp == 3) && (vop == 0x2C || vop == 0x2D)) { // VCVTTSS2SI / VCVTSD2SI
                uint64_t b = m.is_mem ? ReadMem(m.ea, (v_pp == 2) ? 4 : 8) : s->xmm.sse.data[m.rm][0];
                int64_t res = 0;
                if (v_pp == 2) {
                    float fb; uint32_t b32 = static_cast<uint32_t>(b); std::memcpy(&fb, &b32, 4);
                    res = (vop == 0x2C) ? static_cast<int64_t>(fb) : static_cast<int64_t>(std::nearbyint(fb));
                } else {
                    double db; std::memcpy(&db, &b, 8);
                    res = (vop == 0x2C) ? static_cast<int64_t>(db) : static_cast<int64_t>(std::nearbyint(db));
                }
                WriteReg(s, m.reg, vsz, static_cast<uint64_t>(res), true);
            } else if (v_m == 1 && (v_pp == 2 || v_pp == 3) && vop == 0x5A) { // VCVTSS2SD / VCVTSD2SS
                uint64_t a[2]; ReadXmm(s, v_vvvv, a);
                uint64_t b = m.is_mem ? ReadMem(m.ea, (v_pp == 2) ? 4 : 8) : s->xmm.sse.data[m.rm][0];
                if (v_pp == 2) {
                    float fb; uint32_t b32 = static_cast<uint32_t>(b); std::memcpy(&fb, &b32, 4);
                    double dr = static_cast<double>(fb); std::memcpy(&a[0], &dr, 8);
                } else {
                    double db; std::memcpy(&db, &b, 8);
                    float fr = static_cast<float>(db); uint32_t r32 = 0; std::memcpy(&r32, &fr, 4);
                    a[0] = (a[0] & 0xFFFFFFFF00000000ULL) | r32;
                }
                WriteXmm(s, m.reg, a, true);
            } else if (v_m == 1 && v_pp == 0 && vop == 0x50) { // VMOVMSKPS
                uint64_t b[4]; ReadYmm(s, m.rm, b);
                uint32_t fb[8]; std::memcpy(fb, b, 32);
                uint32_t msk = 0;
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) if (fb[i] & 0x80000000u) msk |= (1u << i);
                WriteReg(s, m.reg, 4, msk, true);
            // --- Extended AVX/AVX2 integer & float SIMD ---
            } else if (v_m == 1 && v_pp == 1 && vop == 0x73) { // VPSRLQ (/2), VPSRLDQ (/3), VPSLLQ (/6), VPSLLDQ (/7)
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t b[4], out[4] = {};
                ReadYmm(s, m.rm, b);
                uint8_t sub = m.reg & 7u;
                int blocks = is_256 ? 2 : 1;
                if (sub == 2 || sub == 6) {
                    int lanes = is_256 ? 4 : 2;
                    for (int i = 0; i < lanes; ++i) {
                        if (imm >= 64) out[i] = 0;
                        else out[i] = (sub == 2) ? (b[i] >> imm) : (b[i] << imm);
                    }
                } else if (sub == 3 || sub == 7) {
                    uint8_t sb[32], dr[32] = {};
                    std::memcpy(sb, b, 32);
                    int sh = (imm > 16) ? 16 : imm;
                    for (int blk = 0; blk < blocks; ++blk) {
                        int off_b = blk * 16;
                        if (sub == 3) { // VPSRLDQ
                            for (int j = 0; j + sh < 16; ++j) dr[off_b + j] = sb[off_b + j + sh];
                        } else { // VPSLLDQ
                            for (int j = sh; j < 16; ++j) dr[off_b + j] = sb[off_b + j - sh];
                        }
                    }
                    std::memcpy(out, dr, 32);
                } else {
                    return bail();
                }
                WriteYmm(s, v_vvvv, out, is_256);
            } else if (v_m == 1 && v_pp == 1 && vop == 0x71) { // VPSRLW (/2), VPSRAW (/4), VPSLLW (/6)
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t b[4], out[4] = {};
                ReadYmm(s, m.rm, b);
                uint16_t ub[16], ur[16] = {}; int16_t sb[16];
                std::memcpy(ub, b, 32); std::memcpy(sb, b, 32);
                int lanes = is_256 ? 16 : 8;
                uint8_t sub = m.reg & 7u;
                for (int i = 0; i < lanes; ++i) {
                    if (sub == 2) ur[i] = (imm >= 16) ? 0u : static_cast<uint16_t>(ub[i] >> imm);
                    else if (sub == 4) ur[i] = static_cast<uint16_t>((imm >= 16) ? (sb[i] < 0 ? -1 : 0) : (sb[i] >> imm));
                    else if (sub == 6) ur[i] = (imm >= 16) ? 0u : static_cast<uint16_t>(ub[i] << imm);
                    else return bail();
                }
                std::memcpy(out, ur, 32);
                WriteYmm(s, v_vvvv, out, is_256);
            } else if (v_m == 1 && v_pp == 1 && (vop == 0xFC || vop == 0xF8 || vop == 0x74 || vop == 0x64 || vop == 0xDA || vop == 0xDE)) {
                // Byte SIMD: VPADDB/VPSUBB/VPCMPEQB/VPCMPGTB/VPMINUB/VPMAXUB
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint8_t ua[32], ub[32], ur[32] = {}; int8_t sa[32], sb[32];
                std::memcpy(ua, a, 32); std::memcpy(ub, b, 32);
                std::memcpy(sa, a, 32); std::memcpy(sb, b, 32);
                int lanes = is_256 ? 32 : 16;
                for (int i = 0; i < lanes; ++i) {
                    if (vop == 0xFC) ur[i] = static_cast<uint8_t>(ua[i] + ub[i]);
                    else if (vop == 0xF8) ur[i] = static_cast<uint8_t>(ua[i] - ub[i]);
                    else if (vop == 0x74) ur[i] = (ua[i] == ub[i]) ? 0xFFu : 0u;
                    else if (vop == 0x64) ur[i] = (sa[i] > sb[i]) ? 0xFFu : 0u;
                    else if (vop == 0xDA) ur[i] = (ua[i] < ub[i]) ? ua[i] : ub[i];
                    else ur[i] = (ua[i] > ub[i]) ? ua[i] : ub[i];
                }
                std::memcpy(out, ur, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && v_pp == 1 && (vop == 0xFD || vop == 0xF9 || vop == 0x75 || vop == 0x65 || vop == 0xD5 || vop == 0xEA || vop == 0xEE)) {
                // Word SIMD: VPADDW/VPSUBW/VPCMPEQW/VPCMPGTW/VPMULLW/VPMINSW/VPMAXSW
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int16_t sa[16], sb[16], sr[16] = {};
                std::memcpy(sa, a, 32); std::memcpy(sb, b, 32);
                int lanes = is_256 ? 16 : 8;
                for (int i = 0; i < lanes; ++i) {
                    if (vop == 0xFD) sr[i] = static_cast<int16_t>(sa[i] + sb[i]);
                    else if (vop == 0xF9) sr[i] = static_cast<int16_t>(sa[i] - sb[i]);
                    else if (vop == 0x75) sr[i] = (sa[i] == sb[i]) ? static_cast<int16_t>(-1) : 0;
                    else if (vop == 0x65) sr[i] = (sa[i] > sb[i]) ? static_cast<int16_t>(-1) : 0;
                    else if (vop == 0xD5) sr[i] = static_cast<int16_t>(sa[i] * sb[i]);
                    else if (vop == 0xEA) sr[i] = (sa[i] < sb[i]) ? sa[i] : sb[i];
                    else sr[i] = (sa[i] > sb[i]) ? sa[i] : sb[i];
                }
                std::memcpy(out, sr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && v_pp == 1 && (vop == 0xD4 || vop == 0xFB || vop == 0xF4)) {
                // Qword SIMD: VPADDQ / VPSUBQ / VPMULUDQ
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int lanes = is_256 ? 4 : 2;
                for (int i = 0; i < lanes; ++i) {
                    if (vop == 0xD4) out[i] = a[i] + b[i];
                    else if (vop == 0xFB) out[i] = a[i] - b[i];
                    else out[i] = static_cast<uint64_t>(static_cast<uint32_t>(a[i])) * static_cast<uint64_t>(static_cast<uint32_t>(b[i]));
                }
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && v_pp == 1 && vop == 0xD7) { // VPMOVMSKB
                uint64_t b[4]; ReadYmm(s, m.rm, b);
                uint8_t sb[32]; std::memcpy(sb, b, 32);
                uint32_t msk = 0;
                int lanes = is_256 ? 32 : 16;
                for (int i = 0; i < lanes; ++i) if (sb[i] & 0x80u) msk |= (1u << i);
                WriteReg(s, m.reg, 4, msk, true);
            } else if (v_m == 1 && v_pp == 1 && (vop == 0x60 || vop == 0x61 || vop == 0x62 || vop == 0x68 || vop == 0x69 || vop == 0x6A || vop == 0x6C || vop == 0x6D)) {
                // VPUNPCKL/H BW/WD/DQ/QDQ
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint8_t sa[32], sb[32], sr[32] = {};
                std::memcpy(sa, a, 32); std::memcpy(sb, b, 32);
                int esz = (vop == 0x60 || vop == 0x68) ? 1 : (vop == 0x61 || vop == 0x69) ? 2 : (vop == 0x62 || vop == 0x6A) ? 4 : 8;
                bool hi = (vop == 0x68 || vop == 0x69 || vop == 0x6A || vop == 0x6D);
                int blocks = is_256 ? 2 : 1;
                int pairs = 8 / esz;
                for (int blk = 0; blk < blocks; ++blk) {
                    int base_b = blk * 16;
                    int src_off = hi ? 8 : 0;
                    for (int j = 0; j < pairs; ++j) {
                        std::memcpy(sr + base_b + (2 * j) * esz, sa + base_b + src_off + j * esz, static_cast<size_t>(esz));
                        std::memcpy(sr + base_b + (2 * j + 1) * esz, sb + base_b + src_off + j * esz, static_cast<size_t>(esz));
                    }
                }
                std::memcpy(out, sr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 2 && v_pp == 1 && vop == 0x00) { // VPSHUFB
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint8_t sa[32], sb[32], sr[32] = {};
                std::memcpy(sa, a, 32); std::memcpy(sb, b, 32);
                int blocks = is_256 ? 2 : 1;
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 16;
                    for (int j = 0; j < 16; ++j) sr[bi + j] = (sb[bi + j] & 0x80u) ? 0u : sa[bi + (sb[bi + j] & 0xFu)];
                }
                std::memcpy(out, sr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 2 && v_pp == 1 && vop == 0x40) { // VPMULLD
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int32_t ia[8], ib[8], ir[8] = {};
                std::memcpy(ia, a, 32); std::memcpy(ib, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) ir[i] = static_cast<int32_t>(static_cast<int64_t>(ia[i]) * ib[i]);
                std::memcpy(out, ir, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 2 && v_pp == 1 && (vop == 0x39 || vop == 0x3D || vop == 0x3B || vop == 0x3F)) {
                // VPMINSD / VPMAXSD / VPMINUD / VPMAXUD
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int32_t sa[8], sb[8]; uint32_t ua[8], ub[8], ur[8] = {};
                std::memcpy(sa, a, 32); std::memcpy(sb, b, 32);
                std::memcpy(ua, a, 32); std::memcpy(ub, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) {
                    if (vop == 0x39) ur[i] = static_cast<uint32_t>(sa[i] < sb[i] ? sa[i] : sb[i]);
                    else if (vop == 0x3D) ur[i] = static_cast<uint32_t>(sa[i] > sb[i] ? sa[i] : sb[i]);
                    else if (vop == 0x3B) ur[i] = ua[i] < ub[i] ? ua[i] : ub[i];
                    else ur[i] = ua[i] > ub[i] ? ua[i] : ub[i];
                }
                std::memcpy(out, ur, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 2 && v_pp == 1 && (vop == 0x58 || vop == 0x59 || vop == 0x78 || vop == 0x79)) {
                // VPBROADCASTD (58) / Q (59) / B (78) / W (79)
                uint64_t out[4] = {};
                if (vop == 0x58) {
                    uint32_t val = m.is_mem ? static_cast<uint32_t>(ReadMem(m.ea, 4)) : static_cast<uint32_t>(s->xmm.sse.data[m.rm][0]);
                    uint32_t r[8]; for (int i = 0; i < 8; ++i) r[i] = val;
                    std::memcpy(out, r, 32);
                } else if (vop == 0x59) {
                    uint64_t val = m.is_mem ? ReadMem(m.ea, 8) : s->xmm.sse.data[m.rm][0];
                    for (int i = 0; i < 4; ++i) out[i] = val;
                } else if (vop == 0x78) {
                    uint8_t val = m.is_mem ? static_cast<uint8_t>(ReadMem(m.ea, 1)) : static_cast<uint8_t>(s->xmm.sse.data[m.rm][0]);
                    std::memset(out, val, 32);
                } else {
                    uint16_t val = m.is_mem ? static_cast<uint16_t>(ReadMem(m.ea, 2)) : static_cast<uint16_t>(s->xmm.sse.data[m.rm][0]);
                    uint16_t r[16]; for (int i = 0; i < 16; ++i) r[i] = val;
                    std::memcpy(out, r, 32);
                }
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 2 && v_pp == 1 && vop == 0x17) { // VPTEST
                uint64_t a[4], b[4];
                ReadYmm(s, m.reg, a); ReadYmmMem(s, m, is_256, b);
                int q = is_256 ? 4 : 2;
                uint64_t zacc = 0, cacc = 0;
                for (int i = 0; i < q; ++i) { zacc |= (a[i] & b[i]); cacc |= ((~a[i]) & b[i]); }
                f.zf = (zacc == 0); f.cf = (cacc == 0);
                f.of = f.sf = f.pf = f.af = false;
            } else if (v_m == 3 && v_pp == 1 && (vop == 0x06 || vop == 0x46)) { // VPERM2F128 / VPERM2I128
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, true, b);
                auto pick = [&](uint8_t sel, uint64_t dst[2]) {
                    if (sel & 8u) { dst[0] = 0; dst[1] = 0; return; }
                    switch (sel & 3u) {
                        case 0: dst[0] = a[0]; dst[1] = a[1]; break;
                        case 1: dst[0] = a[2]; dst[1] = a[3]; break;
                        case 2: dst[0] = b[0]; dst[1] = b[1]; break;
                        default: dst[0] = b[2]; dst[1] = b[3]; break;
                    }
                };
                pick(imm & 0xFu, &out[0]);
                pick((imm >> 4) & 0xFu, &out[2]);
                WriteYmm(s, m.reg, out, true);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x38) { // VINSERTI128
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1)) & 1u;
                uint64_t a[4], b[2];
                ReadYmm(s, v_vvvv, a);
                if (m.is_mem) std::memcpy(b, reinterpret_cast<const void*>(m.ea), 16);
                else ReadXmm(s, m.rm, b);
                a[imm * 2 + 0] = b[0]; a[imm * 2 + 1] = b[1];
                WriteYmm(s, m.reg, a, true);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x39) { // VEXTRACTI128
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1)) & 1u;
                uint64_t a[4]; ReadYmm(s, m.reg, a);
                uint64_t lo[2] = {a[imm * 2 + 0], a[imm * 2 + 1]};
                if (m.is_mem) std::memcpy(reinterpret_cast<void*>(m.ea), lo, 16);
                else WriteXmm(s, m.rm, lo, true);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x0F) { // VPALIGNR
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint8_t sa[32], sb[32], sr[32] = {};
                std::memcpy(sa, a, 32); std::memcpy(sb, b, 32);
                int blocks = is_256 ? 2 : 1;
                for (int blk = 0; blk < blocks; ++blk) {
                    uint8_t cat[32];
                    std::memcpy(cat, sb + blk * 16, 16);
                    std::memcpy(cat + 16, sa + blk * 16, 16);
                    for (int j = 0; j < 16; ++j) sr[blk * 16 + j] = (imm + j < 32) ? cat[imm + j] : 0u;
                }
                std::memcpy(out, sr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 3 && v_pp == 1 && (vop == 0x14 || vop == 0x15 || vop == 0x16 || vop == 0x17)) {
                // VPEXTRB/W/D/Q, VEXTRACTPS
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[2]; ReadXmm(s, m.reg, a);
                uint8_t ab[16]; std::memcpy(ab, a, 16);
                if (vop == 0x14) { WriteRM(s, m, m.is_mem ? 1 : 4, ab[imm & 15u], true); }
                else if (vop == 0x15) { uint16_t v = 0; std::memcpy(&v, ab + (imm & 7u) * 2, 2); WriteRM(s, m, m.is_mem ? 2 : 4, v, true); }
                else if (vop == 0x16) {
                    if (v_w) { uint64_t v = a[imm & 1u]; WriteRM(s, m, 8, v, true); }
                    else { uint32_t v = 0; std::memcpy(&v, ab + (imm & 3u) * 4, 4); WriteRM(s, m, 4, v, true); }
                } else { uint32_t v = 0; std::memcpy(&v, ab + (imm & 3u) * 4, 4); WriteRM(s, m, 4, v, true); }
            } else if (v_m == 3 && v_pp == 1 && (vop == 0x20 || vop == 0x22)) { // VPINSRB / VPINSRD / VPINSRQ
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[2]; ReadXmm(s, v_vvvv, a);
                uint8_t ab[16]; std::memcpy(ab, a, 16);
                if (vop == 0x20) {
                    ab[imm & 15u] = static_cast<uint8_t>(ReadRM(s, m, 1, true));
                } else if (v_w) {
                    uint64_t v = ReadRM(s, m, 8, true);
                    std::memcpy(ab + (imm & 1u) * 8, &v, 8);
                } else {
                    uint32_t v = static_cast<uint32_t>(ReadRM(s, m, 4, true));
                    std::memcpy(ab + (imm & 3u) * 4, &v, 4);
                }
                std::memcpy(a, ab, 16);
                WriteXmm(s, m.reg, a, true);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x02) { // VPBLENDD imm8
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint32_t ia[8], ib[8], ir[8] = {};
                std::memcpy(ia, a, 32); std::memcpy(ib, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) ir[i] = ((imm >> i) & 1u) ? ib[i] : ia[i];
                std::memcpy(out, ir, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x08) { // VROUNDPS imm8
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1)) & 3u;
                uint64_t b[4], out[4] = {}; ReadYmmMem(s, m, is_256, b);
                float fb[8], fr[8] = {}; std::memcpy(fb, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) {
                    if (imm == 0) fr[i] = std::nearbyint(fb[i]);
                    else if (imm == 1) fr[i] = std::floor(fb[i]);
                    else if (imm == 2) fr[i] = std::ceil(fb[i]);
                    else fr[i] = std::trunc(fb[i]);
                }
                std::memcpy(out, fr, 32);
                WriteYmm(s, m.reg, out, is_256);
            // --- Complete remaining 100% coverage of all 16 dirty Sekiro units ---
            } else if (v_m == 3 && v_pp == 1 && vop == 0x21) { // VINSERTPS
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint32_t tmp = 0;
                if (m.is_mem) {
                    tmp = static_cast<uint32_t>(ReadMem(m.ea, 4));
                } else {
                    uint64_t src2[2]; ReadXmm(s, m.rm, src2);
                    uint32_t f2[4]; std::memcpy(f2, src2, 16);
                    tmp = f2[(imm >> 6) & 3u];
                }
                uint64_t src1[2]; ReadXmm(s, v_vvvv, src1);
                uint32_t dst[4]; std::memcpy(dst, src1, 16);
                dst[(imm >> 4) & 3u] = tmp;
                for (int i = 0; i < 4; ++i) if ((imm >> i) & 1u) dst[i] = 0;
                uint64_t out[2]; std::memcpy(out, dst, 16);
                WriteXmm(s, m.reg, out, true);
            } else if (v_m == 1 && v_pp == 2 && vop == 0xC2) { // VCMPSS
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[2]; ReadXmm(s, v_vvvv, a);
                uint32_t a32 = static_cast<uint32_t>(a[0]);
                uint32_t b32 = m.is_mem ? static_cast<uint32_t>(ReadMem(m.ea, 4)) : static_cast<uint32_t>(s->xmm.sse.data[m.rm][0]);
                float fa, fb; std::memcpy(&fa, &a32, 4); std::memcpy(&fb, &b32, 4);
                uint32_t res = CmpFloat(fa, fb, imm) ? 0xFFFFFFFFu : 0u;
                a[0] = (a[0] & 0xFFFFFFFF00000000ULL) | res;
                WriteXmm(s, m.reg, a, true);
            } else if (v_m == 1 && v_pp == 3 && vop == 0xD0) { // VADDSUBPS
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                float fa[8], fb[8], fr[8] = {};
                std::memcpy(fa, a, 32); std::memcpy(fb, b, 32);
                int lanes = is_256 ? 8 : 4;
                for (int i = 0; i < lanes; ++i) fr[i] = (i & 1) ? (fa[i] + fb[i]) : (fa[i] - fb[i]);
                std::memcpy(out, fr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && v_pp == 3 && vop == 0x7C) { // VHADDPS
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                float fa[8], fb[8], fr[8] = {};
                std::memcpy(fa, a, 32); std::memcpy(fb, b, 32);
                int blocks = is_256 ? 2 : 1;
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 4;
                    fr[bi + 0] = fa[bi + 0] + fa[bi + 1];
                    fr[bi + 1] = fa[bi + 2] + fa[bi + 3];
                    fr[bi + 2] = fb[bi + 0] + fb[bi + 1];
                    fr[bi + 3] = fb[bi + 2] + fb[bi + 3];
                }
                std::memcpy(out, fr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x40) { // VDPPS
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                float fa[8], fb[8], fr[8] = {};
                std::memcpy(fa, a, 32); std::memcpy(fb, b, 32);
                int blocks = is_256 ? 2 : 1;
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 4;
                    float sum = 0.0f;
                    for (int j = 0; j < 4; ++j) if ((imm >> (4 + j)) & 1u) sum += fa[bi + j] * fb[bi + j];
                    for (int j = 0; j < 4; ++j) fr[bi + j] = ((imm >> j) & 1u) ? sum : 0.0f;
                }
                std::memcpy(out, fr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x0D) { // VBLENDPD
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int lanes = is_256 ? 4 : 2;
                for (int i = 0; i < lanes; ++i) out[i] = ((imm >> i) & 1u) ? b[i] : a[i];
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x0E) { // VPBLENDW
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint16_t wa[16], wb[16], wr[16] = {};
                std::memcpy(wa, a, 32); std::memcpy(wb, b, 32);
                int blocks = is_256 ? 2 : 1;
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 8;
                    for (int j = 0; j < 8; ++j) wr[bi + j] = ((imm >> j) & 1u) ? wb[bi + j] : wa[bi + j];
                }
                std::memcpy(out, wr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && v_pp == 0 && (vop == 0x12 || vop == 0x13)) { // VMOVLPS / VMOVHLPS
                if (vop == 0x12) {
                    uint64_t a[2]; ReadXmm(s, v_vvvv, a);
                    if (m.is_mem) a[0] = ReadMem(m.ea, 8);
                    else { uint64_t b[2]; ReadXmm(s, m.rm, b); a[0] = b[1]; } // VMOVHLPS
                    WriteXmm(s, m.reg, a, true);
                } else {
                    uint64_t a[2]; ReadXmm(s, m.reg, a);
                    WriteMem(m.ea, 8, a[0]);
                }
            } else if (v_m == 1 && v_pp == 1 && (vop == 0x16 || vop == 0x17)) { // VMOVHPD
                if (vop == 0x16) {
                    uint64_t a[2]; ReadXmm(s, v_vvvv, a);
                    a[1] = ReadMem(m.ea, 8);
                    WriteXmm(s, m.reg, a, true);
                } else {
                    uint64_t a[2]; ReadXmm(s, m.reg, a);
                    WriteMem(m.ea, 8, a[1]);
                }
            } else if (v_m == 1 && v_pp == 1 && (vop == 0x14 || vop == 0x15)) { // VUNPCKLPD / VUNPCKHPD
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int idx = (vop == 0x14) ? 0 : 1;
                out[0] = a[idx]; out[1] = b[idx];
                if (is_256) { out[2] = a[2 + idx]; out[3] = b[2 + idx]; }
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 3 && v_pp == 1 && vop == 0x05) { // VPERMILPD imm8
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t b[4], out[4] = {}; ReadYmmMem(s, m, is_256, b);
                out[0] = b[imm & 1u]; out[1] = b[(imm >> 1) & 1u];
                if (is_256) { out[2] = b[2 + ((imm >> 2) & 1u)]; out[3] = b[2 + ((imm >> 3) & 1u)]; }
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 2 && v_pp == 1 && (vop == 0x0C || vop == 0x0D)) { // VPERMILPS / VPERMILPD reg
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                if (vop == 0x0C) {
                    uint32_t fa[8], fb[8], fr[8] = {}; std::memcpy(fa, a, 32); std::memcpy(fb, b, 32);
                    int blocks = is_256 ? 2 : 1;
                    for (int blk = 0; blk < blocks; ++blk) {
                        int bi = blk * 4;
                        for (int j = 0; j < 4; ++j) fr[bi + j] = fa[bi + (fb[bi + j] & 3u)];
                    }
                    std::memcpy(out, fr, 32);
                } else {
                    out[0] = a[(b[0] >> 1) & 1u]; out[1] = a[(b[1] >> 1) & 1u];
                    if (is_256) { out[2] = a[2 + ((b[2] >> 1) & 1u)]; out[3] = a[2 + ((b[3] >> 1) & 1u)]; }
                }
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && v_pp == 1 && (vop == 0x63 || vop == 0x67)) { // VPACKSSWB / VPACKUSWB
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int16_t wa[16], wb[16]; uint8_t rb[32] = {};
                std::memcpy(wa, a, 32); std::memcpy(wb, b, 32);
                int blocks = is_256 ? 2 : 1;
                auto sat = [&](int16_t v) -> uint8_t {
                    if (vop == 0x63) return static_cast<uint8_t>(v < -128 ? -128 : (v > 127 ? 127 : v));
                    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
                };
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 8, bo = blk * 16;
                    for (int j = 0; j < 8; ++j) { rb[bo + j] = sat(wa[bi + j]); rb[bo + 8 + j] = sat(wb[bi + j]); }
                }
                std::memcpy(out, rb, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 2 && v_pp == 1 && (vop == 0x29 || vop == 0x37)) { // VPCMPEQQ / VPCMPGTQ
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int lanes = is_256 ? 4 : 2;
                for (int i = 0; i < lanes; ++i) {
                    bool cond = (vop == 0x29) ? (a[i] == b[i]) : (static_cast<int64_t>(a[i]) > static_cast<int64_t>(b[i]));
                    out[i] = cond ? ~0ULL : 0ULL;
                }
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 2 && v_pp == 1 && vop == 0x02) { // VPHADDD
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                int32_t ia[8], ib[8], ir[8] = {};
                std::memcpy(ia, a, 32); std::memcpy(ib, b, 32);
                int blocks = is_256 ? 2 : 1;
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 4;
                    ir[bi + 0] = ia[bi + 0] + ia[bi + 1];
                    ir[bi + 1] = ia[bi + 2] + ia[bi + 3];
                    ir[bi + 2] = ib[bi + 0] + ib[bi + 1];
                    ir[bi + 3] = ib[bi + 2] + ib[bi + 3];
                }
                std::memcpy(out, ir, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 2 && v_pp == 1 && (vop == 0x21 || vop == 0x25 || vop == 0x33 || vop == 0x35)) {
                // VPMOVSXBD (21), VPMOVSXDQ (25), VPMOVZXWD (33), VPMOVZXDQ (35)
                uint8_t sb[16] = {};
                if (m.is_mem) {
                    size_t nbytes = (vop == 0x21) ? (is_256 ? 8u : 4u) : (is_256 ? 16u : 8u);
                    std::memcpy(sb, reinterpret_cast<const void*>(m.ea), nbytes);
                } else {
                    uint64_t t[2]; ReadXmm(s, m.rm, t); std::memcpy(sb, t, 16);
                }
                uint64_t out[4] = {};
                if (vop == 0x21) { // sxbd
                    int32_t r[8] = {}; int lanes = is_256 ? 8 : 4;
                    for (int i = 0; i < lanes; ++i) r[i] = static_cast<int8_t>(sb[i]);
                    std::memcpy(out, r, 32);
                } else if (vop == 0x25) { // sxdq
                    int32_t w[4]; std::memcpy(w, sb, 16); int lanes = is_256 ? 4 : 2;
                    for (int i = 0; i < lanes; ++i) out[i] = static_cast<uint64_t>(static_cast<int64_t>(w[i]));
                } else if (vop == 0x33) { // zxwd
                    uint16_t w[8]; std::memcpy(w, sb, 16); uint32_t r[8] = {}; int lanes = is_256 ? 8 : 4;
                    for (int i = 0; i < lanes; ++i) r[i] = w[i];
                    std::memcpy(out, r, 32);
                } else { // zxdq
                    uint32_t w[4]; std::memcpy(w, sb, 16); int lanes = is_256 ? 4 : 2;
                    for (int i = 0; i < lanes; ++i) out[i] = w[i];
                }
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && v_pp == 1 && vop == 0xF6) { // VPSADBW
                uint64_t a[4], b[4], out[4] = {};
                ReadYmm(s, v_vvvv, a); ReadYmmMem(s, m, is_256, b);
                uint8_t ua[32], ub[32]; std::memcpy(ua, a, 32); std::memcpy(ub, b, 32);
                int q = is_256 ? 4 : 2;
                for (int i = 0; i < q; ++i) {
                    uint64_t sum = 0;
                    for (int j = 0; j < 8; ++j) {
                        int d = static_cast<int>(ua[i * 8 + j]) - static_cast<int>(ub[i * 8 + j]);
                        sum += static_cast<uint64_t>(d < 0 ? -d : d);
                    }
                    out[i] = sum;
                }
                WriteYmm(s, m.reg, out, is_256);
            } else if (v_m == 1 && (v_pp == 2 || v_pp == 3) && vop == 0x70) { // VPSHUFHW (pp=2) / VPSHUFLW (pp=3)
                if (IsRipRel(m)) m.ea += 1;
                uint8_t imm = static_cast<uint8_t>(ReadImm(p, 1));
                uint64_t b[4], out[4] = {}; ReadYmmMem(s, m, is_256, b);
                uint16_t wb[16], wr[16] = {}; std::memcpy(wb, b, 32);
                std::memcpy(wr, wb, 32);
                int blocks = is_256 ? 2 : 1;
                int half = (v_pp == 2) ? 4 : 0;
                for (int blk = 0; blk < blocks; ++blk) {
                    int bi = blk * 8 + half;
                    for (int j = 0; j < 4; ++j) wr[bi + j] = wb[bi + ((imm >> (j * 2)) & 3u)];
                }
                std::memcpy(out, wr, 32);
                WriteYmm(s, m.reg, out, is_256);
            } else {
                return bail();
            }
            rip += static_cast<uint64_t>(p - insn_start);
            continue;
        }

        // 0x0F two-byte opcodes
        if (op == 0x0F) {
            uint8_t op2 = *p++;
            if (op2 >= 0x80 && op2 <= 0x8F) { // Jcc rel32
                int32_t rel = static_cast<int32_t>(ReadImm(p, 4));
                uint64_t next_rip = rip + static_cast<uint64_t>(p - insn_start);
                if (f.Cond(op2 & 0xFu)) {
                    uint64_t dest = next_rip + static_cast<uint64_t>(static_cast<int64_t>(rel));
                    int h = handoff_jump(dest);
                    if (h == 1) return true;
                } else {
                    rip = next_rip;
                }
                continue;
            }
            if (op2 >= 0x40 && op2 <= 0x4F) { // CMOVcc
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t src = ReadRM(s, m, op_sz, has_rex);
                if (f.Cond(op2 & 0xFu)) WriteReg(s, m.reg, op_sz, src, has_rex);
                else if (op_sz == 4) WriteReg(s, m.reg, 4, ReadReg(s, m.reg, 4, has_rex), has_rex); // still zero-extends 32-bit
            } else if (op2 >= 0x90 && op2 <= 0x9F) { // SETcc
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                WriteRM(s, m, 1, f.Cond(op2 & 0xFu) ? 1ULL : 0ULL, has_rex);
            } else if (op2 == 0xB6 || op2 == 0xB7) { // MOVZX
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t v = ReadRM(s, m, (op2 == 0xB6) ? 1 : 2, has_rex);
                WriteReg(s, m.reg, op_sz, v, has_rex);
            } else if (op2 == 0xBE || op2 == 0xBF) { // MOVSX
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                int ssz = (op2 == 0xBE) ? 1 : 2;
                int64_t sv = SignExt(ReadRM(s, m, ssz, has_rex), ssz);
                WriteReg(s, m.reg, op_sz, static_cast<uint64_t>(sv), has_rex);
            } else if (op2 == 0xAF) { // IMUL r, r/m
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                __int128 a = SignExt(ReadReg(s, m.reg, op_sz, has_rex), op_sz);
                __int128 b = SignExt(ReadRM(s, m, op_sz, has_rex), op_sz);
                __int128 prod = a * b;
                uint64_t res = static_cast<uint64_t>(prod) & MaskBits(op_sz);
                WriteReg(s, m.reg, op_sz, res, has_rex);
                bool ov = (prod != static_cast<__int128>(SignExt(res, op_sz)));
                f.cf = ov; f.of = ov;
            } else if (op2 == 0x1F) { // multi-byte NOP
                (void)DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            } else if (op2 == 0x31) { // RDTSC
                static uint64_t tsc_ctr = 0x1000000ULL;
                uint64_t tval = __atomic_add_fetch(&tsc_ctr, 64ULL, __ATOMIC_RELAXED);
                WriteReg(s, bbaot::RAX, 4, static_cast<uint32_t>(tval), false);
                WriteReg(s, bbaot::RDX, 4, static_cast<uint32_t>(tval >> 32), false);
            } else if (op2 >= 0xC8 && op2 <= 0xCF) { // BSWAP
                unsigned r = static_cast<unsigned>((op2 & 7u) | (rex_b ? 8u : 0u));
                if (op_sz == 8) WriteReg(s, r, 8, __builtin_bswap64(s->gregs[r]), has_rex);
                else WriteReg(s, r, 4, __builtin_bswap32(static_cast<uint32_t>(s->gregs[r])), has_rex);
            } else if (op2 == 0xBC || op2 == 0xBD) { // BSF/TZCNT, BSR/LZCNT
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t v = ReadRM(s, m, op_sz, has_rex);
                unsigned bits = static_cast<unsigned>(op_sz * 8);
                if (pf3) { // TZCNT (0xBC) / LZCNT (0xBD)
                    uint64_t res = (v == 0) ? bits : ((op2 == 0xBC) ? static_cast<uint64_t>(__builtin_ctzll(v))
                                                                    : static_cast<uint64_t>(__builtin_clzll(v) - (64u - bits)));
                    WriteReg(s, m.reg, op_sz, res, has_rex);
                    f.cf = (v == 0);
                    f.zf = (res == 0);
                } else {
                    f.zf = (v == 0);
                    if (v != 0) {
                        uint64_t res = (op2 == 0xBC) ? static_cast<uint64_t>(__builtin_ctzll(v))
                                                     : static_cast<uint64_t>(63 - __builtin_clzll(v));
                        WriteReg(s, m.reg, op_sz, res, has_rex);
                    }
                }
            } else if (op2 == 0xB8 && pf3) { // POPCNT
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t v = ReadRM(s, m, op_sz, has_rex);
                uint64_t res = static_cast<uint64_t>(__builtin_popcountll(v));
                WriteReg(s, m.reg, op_sz, res, has_rex);
                f.cf = f.of = f.sf = f.af = f.pf = false;
                f.zf = (v == 0);
            } else if (op2 == 0xA3 || op2 == 0xAB || op2 == 0xB3 || op2 == 0xBB) { // BT/BTS/BTR/BTC r/m, r
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t bit = ReadReg(s, m.reg, op_sz, has_rex) & static_cast<uint64_t>(op_sz * 8 - 1);
                uint64_t v = ReadRM(s, m, op_sz, has_rex);
                f.cf = ((v >> bit) & 1u) != 0;
                if (op2 == 0xAB) WriteRM(s, m, op_sz, v | (1ULL << bit), has_rex);
                else if (op2 == 0xB3) WriteRM(s, m, op_sz, v & ~(1ULL << bit), has_rex);
                else if (op2 == 0xBB) WriteRM(s, m, op_sz, v ^ (1ULL << bit), has_rex);
            } else if (op2 == 0xBA) { // BT/BTS/BTR/BTC r/m, imm8
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                if (IsRipRel(m)) m.ea += 1;
                uint64_t bit = ReadImm(p, 1) & static_cast<uint64_t>(op_sz * 8 - 1);
                uint64_t v = ReadRM(s, m, op_sz, has_rex);
                f.cf = ((v >> bit) & 1u) != 0;
                uint8_t sub = m.reg & 7u;
                if (sub == 5) WriteRM(s, m, op_sz, v | (1ULL << bit), has_rex);
                else if (sub == 6) WriteRM(s, m, op_sz, v & ~(1ULL << bit), has_rex);
                else if (sub == 7) WriteRM(s, m, op_sz, v ^ (1ULL << bit), has_rex);
            } else if (op2 == 0xB0 || op2 == 0xB1) { // CMPXCHG
                int sz = (op2 == 0xB0) ? 1 : op_sz;
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t acc = ReadReg(s, bbaot::RAX, sz, has_rex);
                uint64_t dst = ReadRM(s, m, sz, has_rex);
                (void)AluOp(f, 7, acc, dst, sz);
                if (acc == dst) WriteRM(s, m, sz, ReadReg(s, m.reg, sz, has_rex), has_rex);
                else WriteReg(s, bbaot::RAX, sz, dst, has_rex);
            } else if (op2 == 0xC0 || op2 == 0xC1) { // XADD
                int sz = (op2 == 0xC0) ? 1 : op_sz;
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t dst = ReadRM(s, m, sz, has_rex);
                uint64_t src = ReadReg(s, m.reg, sz, has_rex);
                uint64_t sum = AluOp(f, 0, dst, src, sz);
                WriteRM(s, m, sz, sum, has_rex);
                WriteReg(s, m.reg, sz, dst, has_rex);
            } else if (op2 == 0x10 || op2 == 0x11 || op2 == 0x28 || op2 == 0x29 || op2 == 0x6F || op2 == 0x7F) {
                // SSE MOVSS/MOVSD/MOVUPS/MOVAPS/MOVDQA/MOVDQU
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                bool is_store = (op2 == 0x11 || op2 == 0x29 || op2 == 0x7F);
                if ((op2 == 0x10 || op2 == 0x11) && (pf2 || pf3)) {
                    int fsz = pf3 ? 4 : 8;
                    if (!is_store) {
                        uint64_t dst[2];
                        if (m.is_mem) { dst[0] = ReadMem(m.ea, fsz); dst[1] = 0; }
                        else {
                            ReadXmm(s, m.reg, dst);
                            uint64_t src[2]; ReadXmm(s, m.rm, src);
                            if (fsz == 4) dst[0] = (dst[0] & 0xFFFFFFFF00000000ULL) | (src[0] & 0xFFFFFFFFULL);
                            else dst[0] = src[0];
                        }
                        WriteXmm(s, m.reg, dst);
                    } else {
                        uint64_t src[2]; ReadXmm(s, m.reg, src);
                        if (m.is_mem) WriteMem(m.ea, fsz, src[0]);
                        else {
                            uint64_t dst[2]; ReadXmm(s, m.rm, dst);
                            if (fsz == 4) dst[0] = (dst[0] & 0xFFFFFFFF00000000ULL) | (src[0] & 0xFFFFFFFFULL);
                            else dst[0] = src[0];
                            WriteXmm(s, m.rm, dst);
                        }
                    }
                } else {
                    if (!is_store) {
                        uint64_t v[2];
                        if (m.is_mem) std::memcpy(v, reinterpret_cast<const void*>(m.ea), 16);
                        else ReadXmm(s, m.rm, v);
                        WriteXmm(s, m.reg, v);
                    } else {
                        uint64_t v[2]; ReadXmm(s, m.reg, v);
                        if (m.is_mem) std::memcpy(reinterpret_cast<void*>(m.ea), v, 16);
                        else WriteXmm(s, m.rm, v);
                    }
                }
            } else if (op2 == 0x57 || op2 == 0xEF) { // XORPS/XORPD/PXOR
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t a[2], b[2], r[2];
                ReadXmm(s, m.reg, a);
                if (m.is_mem) std::memcpy(b, reinterpret_cast<const void*>(m.ea), 16);
                else ReadXmm(s, m.rm, b);
                r[0] = a[0] ^ b[0]; r[1] = a[1] ^ b[1];
                WriteXmm(s, m.reg, r);
            } else if (op2 == 0x6E || op2 == 0x7E) { // MOVD/MOVQ
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                if (op2 == 0x6E) {
                    uint64_t v[2] = {ReadRM(s, m, rex_w ? 8 : 4, has_rex), 0};
                    WriteXmm(s, m.reg, v);
                } else if (pf3) { // MOVQ xmm, xmm/m64
                    uint64_t v[2] = {0, 0};
                    if (m.is_mem) v[0] = ReadMem(m.ea, 8);
                    else { uint64_t t[2]; ReadXmm(s, m.rm, t); v[0] = t[0]; }
                    WriteXmm(s, m.reg, v);
                } else {
                    uint64_t v[2]; ReadXmm(s, m.reg, v);
                    WriteRM(s, m, rex_w ? 8 : 4, v[0], has_rex);
                }
            } else if (op2 == 0xD6 && p66) { // MOVQ xmm/m64, xmm
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t v[2]; ReadXmm(s, m.reg, v);
                if (m.is_mem) WriteMem(m.ea, 8, v[0]);
                else { uint64_t z[2] = {v[0], 0}; WriteXmm(s, m.rm, z); }
            } else if ((op2 == 0x2E || op2 == 0x2F) && !pf2 && !pf3) { // UCOMISS/UCOMISD/COMISS/COMISD
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t a[2]; ReadXmm(s, m.reg, a);
                uint64_t b = m.is_mem ? ReadMem(m.ea, p66 ? 8 : 4) : s->xmm.sse.data[m.rm][0];
                f.of = f.af = f.sf = false;
                if (p66) {
                    double da, db;
                    std::memcpy(&da, &a[0], 8); std::memcpy(&db, &b, 8);
                    if (std::isnan(da) || std::isnan(db)) { f.zf = f.pf = f.cf = true; }
                    else { f.pf = false; f.zf = (da == db); f.cf = (da < db); }
                } else {
                    float fa, fb;
                    uint32_t a32 = static_cast<uint32_t>(a[0]), b32 = static_cast<uint32_t>(b);
                    std::memcpy(&fa, &a32, 4); std::memcpy(&fb, &b32, 4);
                    if (std::isnan(fa) || std::isnan(fb)) { f.zf = f.pf = f.cf = true; }
                    else { f.pf = false; f.zf = (fa == fb); f.cf = (fa < fb); }
                }
            } else if ((op2 == 0x58 || op2 == 0x5C || op2 == 0x59 || op2 == 0x5E) && (pf2 || pf3)) {
                // ADDSS/SUBSS/MULSS/DIVSS & SD
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t a[2]; ReadXmm(s, m.reg, a);
                uint64_t b = m.is_mem ? ReadMem(m.ea, pf2 ? 8 : 4) : s->xmm.sse.data[m.rm][0];
                if (pf2) {
                    double da, db, dr = 0;
                    std::memcpy(&da, &a[0], 8); std::memcpy(&db, &b, 8);
                    if (op2 == 0x58) dr = da + db;
                    else if (op2 == 0x5C) dr = da - db;
                    else if (op2 == 0x59) dr = da * db;
                    else dr = da / db;
                    std::memcpy(&a[0], &dr, 8);
                } else {
                    float fa, fb, fr = 0;
                    uint32_t a32 = static_cast<uint32_t>(a[0]), b32 = static_cast<uint32_t>(b), r32 = 0;
                    std::memcpy(&fa, &a32, 4); std::memcpy(&fb, &b32, 4);
                    if (op2 == 0x58) fr = fa + fb;
                    else if (op2 == 0x5C) fr = fa - fb;
                    else if (op2 == 0x59) fr = fa * fb;
                    else fr = fa / fb;
                    std::memcpy(&r32, &fr, 4);
                    a[0] = (a[0] & 0xFFFFFFFF00000000ULL) | r32;
                }
                WriteXmm(s, m.reg, a);
            } else {
                return bail();
            }
            rip += static_cast<uint64_t>(p - insn_start);
            continue;
        }

        // Primary 1-byte opcodes
        if (op <= 0x3D && (op & 7u) <= 5u) { // ALU: ADD/OR/ADC/SBB/AND/SUB/XOR/CMP
            uint8_t alu = (op >> 3) & 7u;
            uint8_t mode = op & 7u;
            if (mode == 0 || mode == 1) { // r/m, r
                int sz = (mode == 0) ? 1 : op_sz;
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t res = AluOp(f, alu, ReadRM(s, m, sz, has_rex), ReadReg(s, m.reg, sz, has_rex), sz);
                if (alu != 7) WriteRM(s, m, sz, res, has_rex);
            } else if (mode == 2 || mode == 3) { // r, r/m
                int sz = (mode == 2) ? 1 : op_sz;
                ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
                uint64_t res = AluOp(f, alu, ReadReg(s, m.reg, sz, has_rex), ReadRM(s, m, sz, has_rex), sz);
                if (alu != 7) WriteReg(s, m.reg, sz, res, has_rex);
            } else if (mode == 4) { // AL, imm8
                uint64_t imm = ReadImm(p, 1);
                uint64_t res = AluOp(f, alu, ReadReg(s, bbaot::RAX, 1, has_rex), imm, 1);
                if (alu != 7) WriteReg(s, bbaot::RAX, 1, res, has_rex);
            } else { // rAX, imm16/32
                uint64_t imm = static_cast<uint64_t>(ReadSImm(p, imm_sz));
                uint64_t res = AluOp(f, alu, ReadReg(s, bbaot::RAX, op_sz, has_rex), imm, op_sz);
                if (alu != 7) WriteReg(s, bbaot::RAX, op_sz, res, has_rex);
            }
        } else if (op >= 0x50 && op <= 0x57) { // PUSH r64
            unsigned r = static_cast<unsigned>((op & 7u) | (rex_b ? 8u : 0u));
            uint64_t v = s->gregs[r];
            s->gregs[bbaot::RSP] -= 8;
            WriteMem(s->gregs[bbaot::RSP], 8, v);
        } else if (op >= 0x58 && op <= 0x5F) { // POP r64
            unsigned r = static_cast<unsigned>((op & 7u) | (rex_b ? 8u : 0u));
            uint64_t v = ReadMem(s->gregs[bbaot::RSP], 8);
            s->gregs[bbaot::RSP] += 8;
            s->gregs[r] = v;
        } else if (op == 0x63) { // MOVSXD
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            uint64_t v = ReadRM(s, m, 4, has_rex);
            WriteReg(s, m.reg, op_sz, static_cast<uint64_t>(SignExt(v, 4)), has_rex);
        } else if (op == 0x68 || op == 0x6A) { // PUSH imm32 / imm8
            uint64_t v = static_cast<uint64_t>(ReadSImm(p, (op == 0x6A) ? 1 : 4));
            s->gregs[bbaot::RSP] -= 8;
            WriteMem(s->gregs[bbaot::RSP], 8, v);
        } else if (op == 0x69 || op == 0x6B) { // IMUL r, r/m, imm
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            int isz = (op == 0x6B) ? 1 : imm_sz;
            if (IsRipRel(m)) m.ea += static_cast<uint64_t>(isz);
            __int128 a = SignExt(ReadRM(s, m, op_sz, has_rex), op_sz);
            __int128 b = ReadSImm(p, isz);
            __int128 prod = a * b;
            uint64_t res = static_cast<uint64_t>(prod) & MaskBits(op_sz);
            WriteReg(s, m.reg, op_sz, res, has_rex);
            bool ov = (prod != static_cast<__int128>(SignExt(res, op_sz)));
            f.cf = ov; f.of = ov;
        } else if (op >= 0x70 && op <= 0x7F) { // Jcc rel8
            int8_t rel = static_cast<int8_t>(*p++);
            uint64_t next_rip = rip + static_cast<uint64_t>(p - insn_start);
            if (f.Cond(op & 0xFu)) {
                uint64_t dest = next_rip + static_cast<uint64_t>(static_cast<int64_t>(rel));
                int h = handoff_jump(dest);
                if (h == 1) return true;
            } else {
                rip = next_rip;
            }
            continue;
        } else if (op == 0x80 || op == 0x81 || op == 0x83) { // ALU r/m, imm
            int sz = (op == 0x80) ? 1 : op_sz;
            int isz = (op == 0x81) ? imm_sz : 1;
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            if (IsRipRel(m)) m.ea += static_cast<uint64_t>(isz);
            uint64_t imm = (op == 0x80) ? ReadImm(p, 1) : static_cast<uint64_t>(ReadSImm(p, isz));
            uint8_t alu = m.reg & 7u;
            uint64_t res = AluOp(f, alu, ReadRM(s, m, sz, has_rex), imm, sz);
            if (alu != 7) WriteRM(s, m, sz, res, has_rex);
        } else if (op == 0x84 || op == 0x85) { // TEST r/m, r
            int sz = (op == 0x84) ? 1 : op_sz;
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            SetLogicFlags(f, ReadRM(s, m, sz, has_rex) & ReadReg(s, m.reg, sz, has_rex), sz);
        } else if (op == 0x86 || op == 0x87) { // XCHG r/m, r
            int sz = (op == 0x86) ? 1 : op_sz;
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            uint64_t a = ReadRM(s, m, sz, has_rex);
            uint64_t b = ReadReg(s, m.reg, sz, has_rex);
            WriteRM(s, m, sz, b, has_rex);
            WriteReg(s, m.reg, sz, a, has_rex);
        } else if (op == 0x88 || op == 0x89) { // MOV r/m, r
            int sz = (op == 0x88) ? 1 : op_sz;
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            WriteRM(s, m, sz, ReadReg(s, m.reg, sz, has_rex), has_rex);
        } else if (op == 0x8A || op == 0x8B) { // MOV r, r/m
            int sz = (op == 0x8A) ? 1 : op_sz;
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            WriteReg(s, m.reg, sz, ReadRM(s, m, sz, has_rex), has_rex);
        } else if (op == 0x8D) { // LEA
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            WriteReg(s, m.reg, op_sz, m.ea, has_rex);
        } else if (op == 0x8F) { // POP r/m64
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            uint64_t v = ReadMem(s->gregs[bbaot::RSP], 8);
            s->gregs[bbaot::RSP] += 8;
            WriteRM(s, m, 8, v, has_rex);
        } else if (op >= 0x90 && op <= 0x97) { // NOP / XCHG rAX, r
            unsigned r = static_cast<unsigned>((op & 7u) | (rex_b ? 8u : 0u));
            if (r != 0) {
                uint64_t a = ReadReg(s, bbaot::RAX, op_sz, has_rex);
                uint64_t b = ReadReg(s, r, op_sz, has_rex);
                WriteReg(s, bbaot::RAX, op_sz, b, has_rex);
                WriteReg(s, r, op_sz, a, has_rex);
            }
        } else if (op == 0x98) { // CBW / CWDE / CDQE
            int ssz = op_sz / 2;
            WriteReg(s, bbaot::RAX, op_sz, static_cast<uint64_t>(SignExt(ReadReg(s, bbaot::RAX, ssz, has_rex), ssz)), has_rex);
        } else if (op == 0x99) { // CWD / CDQ / CQO
            int64_t sv = SignExt(ReadReg(s, bbaot::RAX, op_sz, has_rex), op_sz);
            WriteReg(s, bbaot::RDX, op_sz, (sv < 0) ? ~0ULL : 0ULL, has_rex);
        } else if (op == 0xA4 || op == 0xA5 || op == 0xAA || op == 0xAB) { // MOVS/STOS (with optional REP)
            int sz = (op == 0xA4 || op == 0xAA) ? 1 : op_sz;
            uint64_t cnt = pf3 ? s->gregs[bbaot::RCX] : 1ULL;
            int64_t delta = f.df ? -sz : sz;
            while (cnt--) {
                if (op == 0xA4 || op == 0xA5) {
                    WriteMem(s->gregs[bbaot::RDI], sz, ReadMem(s->gregs[bbaot::RSI], sz));
                    s->gregs[bbaot::RSI] += static_cast<uint64_t>(delta);
                } else {
                    WriteMem(s->gregs[bbaot::RDI], sz, ReadReg(s, bbaot::RAX, sz, has_rex));
                }
                s->gregs[bbaot::RDI] += static_cast<uint64_t>(delta);
            }
            if (pf3) s->gregs[bbaot::RCX] = 0;
        } else if (op == 0xA8 || op == 0xA9) { // TEST AL/rAX, imm
            int sz = (op == 0xA8) ? 1 : op_sz;
            uint64_t imm = (op == 0xA8) ? ReadImm(p, 1) : static_cast<uint64_t>(ReadSImm(p, imm_sz));
            SetLogicFlags(f, ReadReg(s, bbaot::RAX, sz, has_rex) & imm, sz);
        } else if (op >= 0xB0 && op <= 0xB7) { // MOV r8, imm8
            unsigned r = static_cast<unsigned>((op & 7u) | (rex_b ? 8u : 0u));
            WriteReg(s, r, 1, ReadImm(p, 1), has_rex);
        } else if (op >= 0xB8 && op <= 0xBF) { // MOV r16/32/64, imm16/32/64
            unsigned r = static_cast<unsigned>((op & 7u) | (rex_b ? 8u : 0u));
            WriteReg(s, r, op_sz, ReadImm(p, op_sz), has_rex);
        } else if (op == 0xC0 || op == 0xC1 || op == 0xD0 || op == 0xD1 || op == 0xD2 || op == 0xD3) {
            int sz = (op == 0xC0 || op == 0xD0 || op == 0xD2) ? 1 : op_sz;
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            uint8_t cnt = 1;
            if (op == 0xC0 || op == 0xC1) {
                if (IsRipRel(m)) m.ea += 1;
                cnt = static_cast<uint8_t>(ReadImm(p, 1));
            } else if (op == 0xD2 || op == 0xD3) {
                cnt = static_cast<uint8_t>(s->gregs[bbaot::RCX] & 0xFFu);
            }
            uint64_t res = ShiftOp(f, m.reg & 7u, ReadRM(s, m, sz, has_rex), cnt, sz);
            WriteRM(s, m, sz, res, has_rex);
        } else if (op == 0xC2 || op == 0xC3) { // RET [imm16]
            uint16_t extra = (op == 0xC2) ? static_cast<uint16_t>(ReadImm(p, 2)) : 0u;
            uint64_t ret_rip = ReadMem(s->gregs[bbaot::RSP], 8);
            s->gregs[bbaot::RSP] += 8ULL + extra;
            s->rip = ret_rip;
            f.StoreTo(s);
            if (call_depth == 0) return true;
            --call_depth;
            rip = ret_rip;
            continue;
        } else if (op == 0xC6 || op == 0xC7) { // MOV r/m, imm
            int sz = (op == 0xC6) ? 1 : op_sz;
            int isz = (op == 0xC6) ? 1 : imm_sz;
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            if (IsRipRel(m)) m.ea += static_cast<uint64_t>(isz);
            uint64_t imm = (op == 0xC6) ? ReadImm(p, 1) : static_cast<uint64_t>(ReadSImm(p, isz));
            WriteRM(s, m, sz, imm, has_rex);
        } else if (op == 0xC9) { // LEAVE
            s->gregs[bbaot::RSP] = s->gregs[bbaot::RBP];
            s->gregs[bbaot::RBP] = ReadMem(s->gregs[bbaot::RSP], 8);
            s->gregs[bbaot::RSP] += 8;
        } else if (op == 0xE8) { // CALL rel32
            int32_t rel = static_cast<int32_t>(ReadImm(p, 4));
            uint64_t next_rip = rip + static_cast<uint64_t>(p - insn_start);
            uint64_t callee = next_rip + static_cast<uint64_t>(static_cast<int64_t>(rel));
            s->gregs[bbaot::RSP] -= 8;
            WriteMem(s->gregs[bbaot::RSP], 8, next_rip);
            s->rip = callee;
            f.StoreTo(s);
            uint64_t t_call0 = ProfTable::NowNs();
            if (call_compiled(s, callee)) {
                prof_scope.native_ns += (ProfTable::NowNs() - t_call0);
                f.LoadFrom(s);
                rip = s->rip;
            } else {
                ++call_depth;
                rip = callee;
            }
            continue;
        } else if (op == 0xE9 || op == 0xEB) { // JMP rel32 / rel8
            int64_t rel = ReadSImm(p, (op == 0xEB) ? 1 : 4);
            uint64_t dest = rip + static_cast<uint64_t>(p - insn_start) + static_cast<uint64_t>(rel);
            int h = handoff_jump(dest);
            if (h == 1) return true;
            continue;
        } else if (op == 0xF6 || op == 0xF7) { // TEST/NOT/NEG/MUL/IMUL/DIV/IDIV
            int sz = (op == 0xF6) ? 1 : op_sz;
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            uint8_t sub = m.reg & 7u;
            if (sub == 0 || sub == 1) { // TEST r/m, imm
                int isz = (op == 0xF6) ? 1 : imm_sz;
                if (IsRipRel(m)) m.ea += static_cast<uint64_t>(isz);
                uint64_t imm = (op == 0xF6) ? ReadImm(p, 1) : static_cast<uint64_t>(ReadSImm(p, isz));
                SetLogicFlags(f, ReadRM(s, m, sz, has_rex) & imm, sz);
            } else if (sub == 2) { // NOT
                WriteRM(s, m, sz, ~ReadRM(s, m, sz, has_rex), has_rex);
            } else if (sub == 3) { // NEG
                uint64_t v = ReadRM(s, m, sz, has_rex);
                uint64_t res = AluOp(f, 5, 0, v, sz);
                f.cf = (v != 0);
                WriteRM(s, m, sz, res, has_rex);
            } else if (sub == 4) { // MUL
                unsigned __int128 a = ReadReg(s, bbaot::RAX, sz, has_rex);
                unsigned __int128 b = ReadRM(s, m, sz, has_rex);
                unsigned __int128 prod = a * b;
                if (sz == 1) {
                    WriteReg(s, bbaot::RAX, 2, static_cast<uint64_t>(prod), has_rex);
                    f.cf = f.of = ((prod >> 8) != 0);
                } else {
                    WriteReg(s, bbaot::RAX, sz, static_cast<uint64_t>(prod), has_rex);
                    uint64_t hi = static_cast<uint64_t>(prod >> (sz * 8));
                    WriteReg(s, bbaot::RDX, sz, hi, has_rex);
                    f.cf = f.of = (hi != 0);
                }
            } else if (sub == 5) { // IMUL
                __int128 a = SignExt(ReadReg(s, bbaot::RAX, sz, has_rex), sz);
                __int128 b = SignExt(ReadRM(s, m, sz, has_rex), sz);
                __int128 prod = a * b;
                if (sz == 1) {
                    WriteReg(s, bbaot::RAX, 2, static_cast<uint64_t>(prod), has_rex);
                    f.cf = f.of = (prod != static_cast<__int128>(static_cast<int8_t>(prod)));
                } else {
                    uint64_t lo = static_cast<uint64_t>(prod) & MaskBits(sz);
                    uint64_t hi = static_cast<uint64_t>(static_cast<unsigned __int128>(prod) >> (sz * 8)) & MaskBits(sz);
                    WriteReg(s, bbaot::RAX, sz, lo, has_rex);
                    WriteReg(s, bbaot::RDX, sz, hi, has_rex);
                    f.cf = f.of = (prod != static_cast<__int128>(SignExt(lo, sz)));
                }
            } else if (sub == 6) { // DIV
                uint64_t dv = ReadRM(s, m, sz, has_rex);
                if (dv == 0) return bail();
                unsigned __int128 num = (sz == 1) ? ReadReg(s, bbaot::RAX, 2, has_rex)
                                                  : ((static_cast<unsigned __int128>(ReadReg(s, bbaot::RDX, sz, has_rex)) << (sz * 8)) |
                                                     ReadReg(s, bbaot::RAX, sz, has_rex));
                uint64_t q = static_cast<uint64_t>(num / dv);
                uint64_t r = static_cast<uint64_t>(num % dv);
                if (sz == 1) WriteReg(s, bbaot::RAX, 2, (q & 0xFFu) | ((r & 0xFFu) << 8), has_rex);
                else { WriteReg(s, bbaot::RAX, sz, q, has_rex); WriteReg(s, bbaot::RDX, sz, r, has_rex); }
            } else if (sub == 7) { // IDIV
                int64_t dv = SignExt(ReadRM(s, m, sz, has_rex), sz);
                if (dv == 0) return bail();
                __int128 num = (sz == 1) ? static_cast<int16_t>(ReadReg(s, bbaot::RAX, 2, has_rex))
                                         : ((static_cast<__int128>(SignExt(ReadReg(s, bbaot::RDX, sz, has_rex), sz)) << (sz * 8)) |
                                            static_cast<__int128>(ReadReg(s, bbaot::RAX, sz, has_rex)));
                int64_t q = static_cast<int64_t>(num / dv);
                int64_t r = static_cast<int64_t>(num % dv);
                if (sz == 1) WriteReg(s, bbaot::RAX, 2, (static_cast<uint64_t>(q) & 0xFFu) | ((static_cast<uint64_t>(r) & 0xFFu) << 8), has_rex);
                else { WriteReg(s, bbaot::RAX, sz, static_cast<uint64_t>(q), has_rex); WriteReg(s, bbaot::RDX, sz, static_cast<uint64_t>(r), has_rex); }
            }
        } else if (op == 0xFE || op == 0xFF) { // INC/DEC/CALL/JMP/PUSH
            int sz = (op == 0xFE) ? 1 : op_sz;
            ModRM m = DecodeModRM(s, p, rip, insn_start, rex_r, rex_x, rex_b, seg, addr32);
            uint8_t sub = m.reg & 7u;
            if (sub == 0 || sub == 1) { // INC / DEC (preserves CF)
                bool saved_cf = f.cf;
                uint64_t res = AluOp(f, (sub == 0) ? 0 : 5, ReadRM(s, m, sz, has_rex), 1, sz);
                f.cf = saved_cf;
                WriteRM(s, m, sz, res, has_rex);
            } else if (op == 0xFF && sub == 2) { // CALL r/m64
                uint64_t next_rip = rip + static_cast<uint64_t>(p - insn_start);
                uint64_t callee = ReadRM(s, m, 8, has_rex);
                s->gregs[bbaot::RSP] -= 8;
                WriteMem(s->gregs[bbaot::RSP], 8, next_rip);
                s->rip = callee;
                f.StoreTo(s);
                if (call_compiled(s, callee)) {
                    f.LoadFrom(s);
                    rip = s->rip;
                } else {
                    ++call_depth;
                    rip = callee;
                }
                continue;
            } else if (op == 0xFF && sub == 4) { // JMP r/m64
                uint64_t dest = ReadRM(s, m, 8, has_rex);
                int h = handoff_jump(dest);
                if (h == 1) return true;
                continue;
            } else if (op == 0xFF && sub == 6) { // PUSH r/m64
                uint64_t v = ReadRM(s, m, 8, has_rex);
                s->gregs[bbaot::RSP] -= 8;
                WriteMem(s->gregs[bbaot::RSP], 8, v);
            } else {
                return bail();
            }
        } else {
            return bail();
        }

        rip += static_cast<uint64_t>(p - insn_start);
    }

    std::fprintf(stderr, "SekiroInterp: exceeded max steps at +0x%llx\n",
                 static_cast<unsigned long long>(rip - base));
    std::fflush(stderr);
    s->rip = rip;
    f.StoreTo(s);
    return false;
}

} // namespace sekiro_interp