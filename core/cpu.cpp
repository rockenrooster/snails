#include "cpu.h"

#include <array>
#include <cstdio>
#include <utility>

namespace snails {
namespace {

constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr uint32_t kMaxBlock = 64;   // ops per block (the op count lives in 8 bits)

// kCond[c] bit k: condition c passes when NZCV == k.
struct CondTable {
    uint16_t t[16] = {};
    constexpr CondTable() {
        for (unsigned c = 0; c < 16; ++c) {
            for (unsigned k = 0; k < 16; ++k) {
                const bool n = k & 8, z = k & 4, cf = k & 2, v = k & 1;
                bool ok = false;
                switch (c) {
                    case 0x0: ok = z; break;
                    case 0x1: ok = !z; break;
                    case 0x2: ok = cf; break;
                    case 0x3: ok = !cf; break;
                    case 0x4: ok = n; break;
                    case 0x5: ok = !n; break;
                    case 0x6: ok = v; break;
                    case 0x7: ok = !v; break;
                    case 0x8: ok = cf && !z; break;
                    case 0x9: ok = !cf || z; break;
                    case 0xA: ok = n == v; break;
                    case 0xB: ok = n != v; break;
                    case 0xC: ok = !z && n == v; break;
                    case 0xD: ok = z || n != v; break;
                    case 0xE: ok = true; break;
                    default: ok = false; break;   // NV: never (the old core's behaviour)
                }
                if (ok) t[c] |= uint16_t(1u << k);
            }
        }
    }
};
constexpr CondTable kCond;

inline bool pass(uint32_t cpsr, unsigned cond) { return (kCond.t[cond] >> (cpsr >> 28)) & 1; }
inline uint32_t ror(uint32_t v, unsigned k) { return k ? (v >> k) | (v << (32 - k)) : v; }
inline uint32_t carry_of(uint32_t cpsr) { return (cpsr >> 29) & 1; }

inline void set_nz(Cpu& c, uint32_t res) {
    c.cpsr = (c.cpsr & ~(kFlagN | kFlagZ)) | (res & kFlagN) | (res == 0 ? kFlagZ : 0);
}
inline void set_nzc(Cpu& c, uint32_t res, uint32_t carry) {
    c.cpsr = (c.cpsr & ~(kFlagN | kFlagZ | kFlagC)) | (res & kFlagN) | (res == 0 ? kFlagZ : 0) |
             (carry << 29);
}
inline void set_nzcv(Cpu& c, uint32_t res, uint32_t carry, uint32_t ovf) {
    c.cpsr = (c.cpsr & 0x0FFFFFFFu) | (res & kFlagN) | (res == 0 ? kFlagZ : 0) | (carry << 29) |
             (ovf << 28);
}

// Shift by an immediate: type 0..3 = LSL/LSR/ASR/ROR with amount 1..32 (already normalised:
// LSR/ASR #0 mean #32), type 4 = RRX.  `carry` is only written when S.
template <bool S>
inline uint32_t shift_imm(uint32_t cpsr, uint32_t v, unsigned type, unsigned n, uint32_t& carry) {
    switch (type) {
        case 0:
            if (S) carry = (v >> (32 - n)) & 1;
            return v << n;
        case 1:
            if (n >= 32) {
                if (S) carry = v >> 31;
                return 0;
            }
            if (S) carry = (v >> (n - 1)) & 1;
            return v >> n;
        case 2:
            if (n >= 32) {
                if (S) carry = v >> 31;
                return uint32_t(int32_t(v) >> 31);
            }
            if (S) carry = (v >> (n - 1)) & 1;
            return uint32_t(int32_t(v) >> n);
        case 3:
            if (S) carry = (v >> (n - 1)) & 1;
            return (v >> n) | (v << (32 - n));
        default: {
            const uint32_t out = (v >> 1) | ((cpsr & kFlagC) << 2);
            if (S) carry = v & 1;
            return out;
        }
    }
}

// Shift by a register amount (0..255); amount 0 leaves value and carry alone.
template <bool S>
inline uint32_t shift_reg(uint32_t v, unsigned type, uint32_t n, uint32_t& carry) {
    if (n == 0) return v;
    switch (type) {
        case 0:
            if (n < 32) {
                if (S) carry = (v >> (32 - n)) & 1;
                return v << n;
            }
            if (S) carry = n == 32 ? (v & 1) : 0;
            return 0;
        case 1:
            if (n < 32) {
                if (S) carry = (v >> (n - 1)) & 1;
                return v >> n;
            }
            if (S) carry = n == 32 ? (v >> 31) : 0;
            return 0;
        case 2:
            if (n < 32) {
                if (S) carry = (v >> (n - 1)) & 1;
                return uint32_t(int32_t(v) >> n);
            }
            if (S) carry = v >> 31;
            return uint32_t(int32_t(v) >> 31);
        default: {
            const unsigned k = n & 31;
            if (k == 0) {
                if (S) carry = v >> 31;
                return v;
            }
            if (S) carry = (v >> (k - 1)) & 1;
            return (v >> k) | (v << (32 - k));
        }
    }
}

// ------------------------------------------------------------------ fast handlers -------------

enum : unsigned { AND, EOR, SUB, RSB, ADD, ADC, SBC, RSC, TST, TEQ, CMP, CMN, ORR, MOV, BIC, MVN };
enum : int { F_IMM, F_REG, F_SHI, F_SHR };
constexpr bool logical(unsigned o) {
    return o == AND || o == EOR || o == TST || o == TEQ || o == ORR || o == MOV || o == BIC ||
           o == MVN;
}
constexpr bool writes(unsigned o) { return o < TST || o > CMN; }

template <int F, bool S>
inline uint32_t operand2(const Cpu& c, const Op& o, uint32_t& carry) {
    if constexpr (F == F_IMM) {
        if (S && (o.flags & 1)) carry = o.imm >> 31;
        return o.imm;
    } else if constexpr (F == F_REG) {
        return c.r[o.rm];
    } else if constexpr (F == F_SHI) {
        return shift_imm<S>(c.cpsr, c.r[o.rm], o.shift, o.amount, carry);
    } else {
        return shift_reg<S>(c.r[o.rm], o.shift, c.r[o.rs] & 0xFF, carry);
    }
}

template <unsigned OPC, int F, bool S, bool CC>
void dp(Cpu& c, const Op& o) {
    if constexpr (CC)
        if (!pass(c.cpsr, o.cond)) return;
    uint32_t carry = 0;
    if constexpr (S) carry = carry_of(c.cpsr);
    const uint32_t b = operand2<F, S>(c, o, carry);
    const uint32_t a = c.r[o.rn];
    uint32_t res;
    if constexpr (OPC == AND || OPC == TST) {
        res = a & b;
    } else if constexpr (OPC == EOR || OPC == TEQ) {
        res = a ^ b;
    } else if constexpr (OPC == ORR) {
        res = a | b;
    } else if constexpr (OPC == MOV) {
        res = b;
    } else if constexpr (OPC == BIC) {
        res = a & ~b;
    } else if constexpr (OPC == MVN) {
        res = ~b;
    } else if constexpr (OPC == SUB || OPC == CMP) {
        res = a - b;
        if (S) set_nzcv(c, res, a >= b, ((a ^ b) & (a ^ res)) >> 31);
    } else if constexpr (OPC == RSB) {
        res = b - a;
        if (S) set_nzcv(c, res, b >= a, ((b ^ a) & (b ^ res)) >> 31);
    } else if constexpr (OPC == ADD || OPC == CMN) {
        res = a + b;
        if (S) set_nzcv(c, res, res < a, (~(a ^ b) & (a ^ res)) >> 31);
    } else if constexpr (OPC == ADC) {
        const uint64_t s = uint64_t(a) + b + carry_of(c.cpsr);
        res = uint32_t(s);
        if (S) set_nzcv(c, res, uint32_t(s >> 32), (~(a ^ b) & (a ^ res)) >> 31);
    } else if constexpr (OPC == SBC) {
        const uint64_t s = uint64_t(a) + uint32_t(~b) + carry_of(c.cpsr);
        res = uint32_t(s);
        if (S) set_nzcv(c, res, uint32_t(s >> 32), ((a ^ b) & (a ^ res)) >> 31);
    } else {   // RSC
        const uint64_t s = uint64_t(b) + uint32_t(~a) + carry_of(c.cpsr);
        res = uint32_t(s);
        if (S) set_nzcv(c, res, uint32_t(s >> 32), ((b ^ a) & (b ^ res)) >> 31);
    }
    if constexpr (S && logical(OPC)) set_nzc(c, res, carry);
    if constexpr (writes(OPC)) c.r[o.rd] = res;
}

// rd = constant (folded ADR / literal-pool loads).
template <bool CC>
void mov_const(Cpu& c, const Op& o) {
    if constexpr (CC)
        if (!pass(c.cpsr, o.cond)) return;
    c.r[o.rd] = o.imm;
}

enum : int { M_OFF, M_PRE, M_POST };

template <bool LOAD, bool BYTE, bool REG, int MODE, bool CC>
void ldst(Cpu& c, const Op& o) {
    if constexpr (CC)
        if (!pass(c.cpsr, o.cond)) return;
    uint32_t off;
    if constexpr (REG) {
        uint32_t unused = 0;
        off = o.shift == 5 ? c.r[o.rm] : shift_imm<false>(c.cpsr, c.r[o.rm], o.shift, o.amount, unused);
        if (!(o.flags & 1)) off = 0u - off;
    } else {
        off = o.imm;
    }
    const uint32_t base = c.r[o.rn];
    const uint32_t addr = base + off;
    const uint32_t ea = MODE == M_POST ? base : addr;
    if constexpr (LOAD) {
        c.r[o.rd] = BYTE ? c.ld8(ea, o.pc) : c.ld32(ea, o.pc);
    } else {
        if constexpr (BYTE) c.st8(ea, c.r[o.rd], o.pc);
        else c.st32(ea, c.r[o.rd], o.pc);
    }
    if constexpr (MODE != M_OFF) c.r[o.rn] = addr;
}

template <bool BYTE, bool CC>
void ld_abs(Cpu& c, const Op& o) {
    if constexpr (CC)
        if (!pass(c.cpsr, o.cond)) return;
    c.r[o.rd] = BYTE ? c.ld8(o.imm, o.pc) : c.ld32(o.imm, o.pc);
}

enum : int { H_LDRH, H_STRH, H_LDRSB, H_LDRSH };

template <int KIND, bool REG, int MODE, bool CC>
void ldsth(Cpu& c, const Op& o) {
    if constexpr (CC)
        if (!pass(c.cpsr, o.cond)) return;
    uint32_t off = REG ? c.r[o.rm] : o.imm;
    if (REG && !(o.flags & 1)) off = 0u - off;
    const uint32_t base = c.r[o.rn];
    const uint32_t addr = base + off;
    const uint32_t ea = MODE == M_POST ? base : addr;
    if constexpr (KIND == H_LDRH) c.r[o.rd] = c.ld16(ea, o.pc);
    else if constexpr (KIND == H_LDRSB) c.r[o.rd] = uint32_t(int32_t(int8_t(c.ld8(ea, o.pc))));
    else if constexpr (KIND == H_LDRSH) c.r[o.rd] = uint32_t(int32_t(int16_t(c.ld16(ea, o.pc))));
    else c.st16(ea, c.r[o.rd], o.pc);
    if constexpr (MODE != M_OFF) c.r[o.rn] = addr;
}

// LDM/STM: imm = register list, amount = count, flags = W | U<<1 | P<<2.
template <bool LOAD, bool PCBIT, bool CC>
void ldstm(Cpu& c, const Op& o) {
    if constexpr (CC) {
        if (!pass(c.cpsr, o.cond)) {
            if constexpr (PCBIT) c.r[15] = o.pc + 4;
            return;
        }
    }
    const uint32_t n = o.amount;
    const bool up = o.flags & 2, pre = o.flags & 4;
    const uint32_t base = c.r[o.rn];
    uint32_t a = up ? base + (pre ? 4u : 0u) : base - 4 * n + (pre ? 0u : 4u);
    const uint32_t nb = up ? base + 4 * n : base - 4 * n;
    if (a > kMemSize - 4 * n) {
        c.mem_fault(a, o.pc);
        return;
    }
    uint32_t list = o.imm;
    uint32_t pcv = 0;
    if constexpr (LOAD) {
        while (list) {
            const unsigned i = unsigned(__builtin_ctz(list));
            list &= list - 1;
            uint32_t v;
            std::memcpy(&v, c.mem + a, 4);
            if (PCBIT && i == 15) pcv = v;
            else c.r[i] = v;
            a += 4;
        }
    } else {
        while (list) {
            const unsigned i = unsigned(__builtin_ctz(list));
            list &= list - 1;
            std::memcpy(c.mem + a, &c.r[i], 4);
            a += 4;
        }
    }
    if (o.flags & 1) c.r[o.rn] = nb;
    if constexpr (PCBIT) c.r[15] = pcv & ~1u;   // the old core cleared bit 0 without faulting
}

template <bool LINK, bool CC>
void branch(Cpu& c, const Op& o) {
    if constexpr (CC) {
        if (!pass(c.cpsr, o.cond)) {
            c.r[15] = o.pc + 4;
            return;
        }
    }
    if constexpr (LINK) c.r[14] = o.pc + 4;
    c.r[15] = o.imm;
}

template <bool LINK, bool CC>
void bx(Cpu& c, const Op& o) {
    if constexpr (CC) {
        if (!pass(c.cpsr, o.cond)) {
            c.r[15] = o.pc + 4;
            return;
        }
    }
    const uint32_t t = c.r[o.rm];
    if constexpr (LINK) c.r[14] = o.pc + 4;
    if (t & 1) c.fail("Thumb state entered (unsupported)", o.pc);
    c.r[15] = t & ~1u;
}

template <bool ACC, bool S, bool CC>
void mul(Cpu& c, const Op& o) {
    if constexpr (CC)
        if (!pass(c.cpsr, o.cond)) return;
    uint32_t res = c.r[o.rm] * c.r[o.rs];
    if constexpr (ACC) res += c.r[o.rn];
    if constexpr (S) set_nz(c, res);
    c.r[o.rd] = res;
}

// rd = RdHi, rn = RdLo.
template <bool SIGNED, bool ACC, bool S, bool CC>
void mull(Cpu& c, const Op& o) {
    if constexpr (CC)
        if (!pass(c.cpsr, o.cond)) return;
    uint64_t res;
    if constexpr (SIGNED)
        res = uint64_t(int64_t(int32_t(c.r[o.rm])) * int64_t(int32_t(c.r[o.rs])));
    else
        res = uint64_t(c.r[o.rm]) * c.r[o.rs];
    if constexpr (ACC) res += (uint64_t(c.r[o.rd]) << 32) | c.r[o.rn];
    c.r[o.rn] = uint32_t(res);
    c.r[o.rd] = uint32_t(res >> 32);
    if constexpr (S) {
        c.cpsr = (c.cpsr & ~(kFlagN | kFlagZ)) | (uint32_t(res >> 32) & kFlagN) |
                 (res == 0 ? kFlagZ : 0);
    }
}

template <bool CC>
void clz(Cpu& c, const Op& o) {
    if constexpr (CC)
        if (!pass(c.cpsr, o.cond)) return;
    const uint32_t v = c.r[o.rm];
    c.r[o.rd] = v ? uint32_t(__builtin_clz(v)) : 32u;
}

void slow_op(Cpu& c, const Op& o) { c.interp(o.pc, o.imm); }
void goto_op(Cpu& c, const Op& o) { c.r[15] = o.imm; }
void native_op(Cpu& c, const Op& o) {
    ++c.native_calls;
    if (!c.native(o.imm).fn(c)) c.call_slow();
}
// `b .`: the engine's fatal handler parks here (0x102808) after its error report.
void hang_op(Cpu& c, const Op& o) { c.fail("the engine stopped in its fatal error loop", o.pc); }

// --------------------------------------------------------------------- threading -------------
//
// Every op is a body (above) wrapped in one of two handlers.  With guaranteed tail calls the
// non-terminating handler jumps straight into the next op's handler, so a block runs as one chain
// of indirect jumps (each with its own branch-predictor slot) and returns to Cpu::run only at
// its terminator.  Without them (compilers lacking musttail) the run loop iterates the ops.
#if defined(SNAILS_NO_TAILCALL)
#elif defined(__clang__) && defined(__has_cpp_attribute)
#if __has_cpp_attribute(clang::musttail) && (!defined(__wasm__) || defined(__wasm_tail_call__))
#define SNAILS_MUSTTAIL [[clang::musttail]]
#endif
#elif defined(__GNUC__) && __GNUC__ >= 15
#define SNAILS_MUSTTAIL [[gnu::musttail]]
#endif

template <void (*BODY)(Cpu&, const Op&)>
void next_op(Cpu& c, const Op* o) {
    BODY(c, *o);
#ifdef SNAILS_MUSTTAIL
    SNAILS_MUSTTAIL return o[1].fn(c, o + 1);
#endif
}

template <void (*BODY)(Cpu&, const Op&)>
void last_op(Cpu& c, const Op* o) {
    BODY(c, *o);
}

// ------------------------------------------------------------------ dispatch tables -----------

template <size_t I>
constexpr OpFn dp_at() {
    return &next_op<&dp<unsigned(I >> 4), int((I >> 2) & 3), bool((I >> 1) & 1), bool(I & 1)>>;
}
template <size_t... I>
constexpr std::array<OpFn, sizeof...(I)> dp_table(std::index_sequence<I...>) {
    return {dp_at<I>()...};
}
constexpr auto kDp = dp_table(std::make_index_sequence<256>{});
OpFn dp_fn(unsigned opc, int form, bool s, bool cc) {
    return kDp[(opc << 4) | (unsigned(form) << 2) | (s ? 2u : 0u) | (cc ? 1u : 0u)];
}

// index = (((load*2 + byte)*2 + reg)*3 + mode)*2 + cc
template <size_t I>
constexpr OpFn ldst_at() {
    return &next_op<&ldst<bool(I / 24), bool((I / 12) & 1), bool((I / 6) & 1), int((I / 2) % 3), bool(I & 1)>>;
}
template <size_t... I>
constexpr std::array<OpFn, sizeof...(I)> ldst_table(std::index_sequence<I...>) {
    return {ldst_at<I>()...};
}
constexpr auto kLdst = ldst_table(std::make_index_sequence<48>{});
OpFn ldst_fn(bool load, bool byte, bool reg, int mode, bool cc) {
    return kLdst[((((load ? 1 : 0) * 2 + (byte ? 1 : 0)) * 2 + (reg ? 1 : 0)) * 3 + mode) * 2 +
                 (cc ? 1 : 0)];
}

// index = ((kind*2 + reg)*3 + mode)*2 + cc
template <size_t I>
constexpr OpFn ldsth_at() {
    return &next_op<&ldsth<int(I / 12), bool((I / 6) & 1), int((I / 2) % 3), bool(I & 1)>>;
}
template <size_t... I>
constexpr std::array<OpFn, sizeof...(I)> ldsth_table(std::index_sequence<I...>) {
    return {ldsth_at<I>()...};
}
constexpr auto kLdsth = ldsth_table(std::make_index_sequence<48>{});
OpFn ldsth_fn(int kind, bool reg, int mode, bool cc) {
    return kLdsth[((kind * 2 + (reg ? 1 : 0)) * 3 + mode) * 2 + (cc ? 1 : 0)];
}

}  // namespace

// ---------------------------------------------------------------------- Cpu -------------------

void Cpu::fail(const std::string& what, uint32_t pc) {
    if (faulted) return;
    faulted = true;
    fault_what = what;
    fault_pc = pc;
}

uint32_t Cpu::mem_fault(uint32_t a, uint32_t pc) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "guest access outside the sandbox: 0x%08X", a);
    fail(buf, pc);
    return 0;
}

Cpu::~Cpu() = default;

void Cpu::set_code(uint32_t lo, uint32_t hi) {
    lo_ = lo;
    hi_ = hi;
    map_.assign((hi - lo) / 4, kNone);
    ops_.clear();
    ops_.reserve(1 << 16);
    if (jit_) jit_->flush();
}

bool Cpu::enable_jit(bool on) {
    if (!on) {
        jit_.reset();
        return false;
    }
    if (!jit_ && hi_ > lo_) jit_ = make_jit(*this, lo_, hi_);
    return jit_ != nullptr;
}

void Cpu::add_native(uint32_t pc, Native fn, uint32_t cost, uint32_t kind) {
    natives_.push_back({pc, fn, cost, kind});
    set_code(lo_, hi_);   // drop compiled blocks so the entry is picked up
}

void Cpu::clear_natives() {
    natives_.clear();
    set_code(lo_, hi_);
}

int Cpu::native_at(uint32_t pc) const {
    for (size_t i = 0; i < natives_.size(); ++i)
        if (natives_[i].pc == pc) return int(i);
    return -1;
}

uint32_t Cpu::compile(uint32_t pc) {
    const uint32_t first = uint32_t(ops_.size());
    uint32_t n = 0;
    const int nat = native_at(pc);
    if (nat >= 0) {
        Op o{};
        o.fn = &last_op<&native_op>;
        o.pc = pc;
        o.imm = uint32_t(nat);
        ops_.push_back(o);
        n = 1;
    } else {
        uint32_t at = pc;
        for (;;) {
            Op o{};
            uint32_t insn;
            std::memcpy(&insn, mem + at, 4);
            const bool term = decode(at, insn, o);
            ops_.push_back(o);
            ++n;
            at += 4;
            if (term) break;
            if (n >= kMaxBlock || at >= hi_ || native_at(at) >= 0) {
                Op g{};
                g.fn = &last_op<&goto_op>;
                g.pc = at;
                g.imm = at;
                ops_.push_back(g);
                ++n;
                break;
            }
        }
    }
    const uint32_t e = (first << 8) | n;
    map_[(pc - lo_) >> 2] = e;
    return e;
}

inline uint32_t Cpu::exec_block(uint32_t off) {
    uint32_t e = map_[off >> 2];
    if (e == kNone) e = compile(lo_ + off);
    const Op* op = ops_.data() + (e >> 8);
    const uint32_t n = e & 0xFF;
    retired += n;
#ifdef SNAILS_PROFILE
    if (profile) profile[off >> 2] += n;
#endif
#ifdef SNAILS_MUSTTAIL
    op->fn(*this, op);   // the block runs as one chain of tail calls
#else
    for (const Op* end = op + n; op != end; ++op) op->fn(*this, op);
#endif
    return n;
}

Cpu::Exit Cpu::run(int64_t& budget) {
    if (jit_) return Exit(jit_->run(budget));
    const uint32_t size = hi_ - lo_;
    while (budget > 0) {
        const uint32_t off = r[15] - lo_;
        if (off >= size || (off & 3)) return Exit::Leave;
        budget -= exec_block(off);
        if (faulted) return Exit::Fault;
    }
    return Exit::Budget;
}

uint32_t Cpu::run_block() { return exec_block(r[15] - lo_); }

bool Cpu::has_block(uint32_t pc) const { return pc - lo_ < hi_ - lo_ && !(pc & 3) && map_[(pc - lo_) >> 2] != kNone; }

void Cpu::call_slow() {
    const uint32_t ret = r[14], sp = r[13], entry = r[15];
    for (uint32_t n = 0; n < 200'000'000u; ++n) {
        const uint32_t at = r[15];
        if (at == ret && r[13] == sp && n) return;
        if (at - lo_ >= hi_ - lo_ || (at & 3)) {
            fail("a native fallback left the engine code", at);
            return;
        }
        uint32_t insn;
        std::memcpy(&insn, mem + at, 4);
        interp(at, insn);
        if (faulted) return;
    }
    fail("a native fallback did not return", entry);
}

Cpu::Exit Cpu::step(int64_t& budget) {
    const uint32_t size = hi_ - lo_;
    while (budget > 0) {
        const uint32_t pc = r[15];
        if (pc - lo_ >= size || (pc & 3)) return Exit::Leave;
        --budget;
        ++retired;
        uint32_t insn;
        std::memcpy(&insn, mem + pc, 4);
        interp(pc, insn);
        if (faulted) return Exit::Fault;
    }
    return Exit::Budget;
}

// Decodes one instruction into a fast op.  Returns true if it ends the block (may write PC).
bool Cpu::decode(uint32_t pc, uint32_t insn, Op& o) {
    o.pc = pc;
    o.cond = uint8_t(insn >> 28);
    const bool cc = o.cond != 0xE;
    auto slow = [&](bool term) {
        o.fn = term ? &last_op<&slow_op> : &next_op<&slow_op>;
        o.imm = insn;
        return term;
    };
    if (o.cond == 0xF) return slow(false);   // NV space: never executes (as in the old core)
    const unsigned rd = (insn >> 12) & 15, rn = (insn >> 16) & 15, rm = insn & 15, rs = (insn >> 8) & 15;
    const bool b25 = (insn >> 25) & 1;
    switch ((insn >> 25) & 7) {
        case 0:
        case 1: {
            if ((insn & 0x0FFFFFD0u) == 0x012FFF10u) {   // BX / BLX register
                if (rm == 15) return slow(true);
                o.rm = uint8_t(rm);
                const bool link = insn & 0x20;
                o.fn = link ? (cc ? &last_op<&bx<true, true>> : &last_op<&bx<true, false>>)
                            : (cc ? &last_op<&bx<false, true>> : &last_op<&bx<false, false>>);
                return true;
            }
            if (!b25) {
                if ((insn & 0x0FC000F0u) == 0x00000090u) {   // MUL / MLA
                    const unsigned d = (insn >> 16) & 15, acc = (insn >> 12) & 15;
                    const bool a = insn & (1u << 21), s = insn & (1u << 20);
                    if (d == 15 || rm == 15 || rs == 15 || (a && acc == 15)) return slow(false);
                    o.rd = uint8_t(d);
                    o.rn = uint8_t(acc);
                    o.rm = uint8_t(rm);
                    o.rs = uint8_t(rs);
                    static constexpr OpFn t[8] = {
                        &next_op<&mul<false, false, false>>, &next_op<&mul<false, false, true>>,
                        &next_op<&mul<false, true, false>>,  &next_op<&mul<false, true, true>>,
                        &next_op<&mul<true, false, false>>,  &next_op<&mul<true, false, true>>,
                        &next_op<&mul<true, true, false>>,   &next_op<&mul<true, true, true>>};
                    o.fn = t[(a ? 4 : 0) | (s ? 2 : 0) | (cc ? 1 : 0)];
                    return false;
                }
                if ((insn & 0x0F8000F0u) == 0x00800090u) {   // UMULL/UMLAL/SMULL/SMLAL
                    const unsigned hi = (insn >> 16) & 15, lo = (insn >> 12) & 15;
                    const bool sg = insn & (1u << 22), a = insn & (1u << 21), s = insn & (1u << 20);
                    if (hi == 15 || lo == 15 || rm == 15 || rs == 15 || hi == lo) return slow(false);
                    o.rd = uint8_t(hi);
                    o.rn = uint8_t(lo);
                    o.rm = uint8_t(rm);
                    o.rs = uint8_t(rs);
                    static constexpr OpFn t[16] = {
                        &next_op<&mull<false, false, false, false>>, &next_op<&mull<false, false, false, true>>,
                        &next_op<&mull<false, false, true, false>>,  &next_op<&mull<false, false, true, true>>,
                        &next_op<&mull<false, true, false, false>>,  &next_op<&mull<false, true, false, true>>,
                        &next_op<&mull<false, true, true, false>>,   &next_op<&mull<false, true, true, true>>,
                        &next_op<&mull<true, false, false, false>>,  &next_op<&mull<true, false, false, true>>,
                        &next_op<&mull<true, false, true, false>>,   &next_op<&mull<true, false, true, true>>,
                        &next_op<&mull<true, true, false, false>>,   &next_op<&mull<true, true, false, true>>,
                        &next_op<&mull<true, true, true, false>>,    &next_op<&mull<true, true, true, true>>};
                    o.fn = t[(sg ? 8 : 0) | (a ? 4 : 0) | (s ? 2 : 0) | (cc ? 1 : 0)];
                    return false;
                }
                if ((insn & 0x0FFF0FF0u) == 0x016F0F10u) {   // CLZ
                    if (rd == 15 || rm == 15) return slow(false);
                    o.rd = uint8_t(rd);
                    o.rm = uint8_t(rm);
                    o.fn = cc ? &next_op<&clz<true>> : &next_op<&clz<false>>;
                    return false;
                }
                if ((insn & 0x0E000090u) == 0x00000090u) {   // halfword / signed / doubleword
                    const unsigned op = (insn >> 5) & 3;
                    const bool l = insn & (1u << 20), imm = insn & (1u << 22);
                    const bool p = insn & (1u << 24), u = insn & (1u << 23), w = insn & (1u << 21);
                    if (op == 0 || (!l && op >= 2)) return slow(false);   // SWP, LDRD/STRD
                    if (rd == 15 || rn == 15 || (!imm && rm == 15)) return slow(false);
                    const int kind = l ? (op == 1 ? H_LDRH : op == 2 ? H_LDRSB : H_LDRSH) : H_STRH;
                    const int mode = p ? (w ? M_PRE : M_OFF) : M_POST;
                    o.rd = uint8_t(rd);
                    o.rn = uint8_t(rn);
                    if (imm) {
                        const uint32_t v = ((insn >> 4) & 0xF0) | (insn & 0xF);
                        o.imm = u ? v : 0u - v;
                    } else {
                        o.rm = uint8_t(rm);
                        o.flags = u ? 1 : 0;
                    }
                    o.fn = ldsth_fn(kind, !imm, mode, cc);
                    return false;
                }
                if ((insn & 0x0F900000u) == 0x01000000u) return slow(false);   // MRS/MSR/DSP space
            } else if ((insn & 0x0FB00000u) == 0x03200000u || (insn & 0x0F900000u) == 0x03000000u) {
                return slow(false);   // MSR immediate / undefined
            }
            // Data processing.
            const unsigned opc = (insn >> 21) & 15;
            const bool s = insn & (1u << 20);
            const bool uses_rn = opc != MOV && opc != MVN;
            const bool writes_rd = writes(opc);
            if (writes_rd && rd == 15) return slow(true);
            if (!s && opc >= TST && opc <= CMN) return slow(false);
            int form;
            if (b25) {
                const unsigned rot = ((insn >> 8) & 15) * 2;
                o.imm = ror(insn & 0xFF, rot);
                o.flags = rot ? 1 : 0;
                form = F_IMM;
                if (uses_rn && rn == 15) {
                    // ADR: add/sub rd, pc, #imm folds to a constant.
                    if (!s && (opc == ADD || opc == SUB)) {
                        o.rd = uint8_t(rd);
                        o.imm = opc == ADD ? pc + 8 + o.imm : pc + 8 - o.imm;
                        o.flags = 0;
                        o.fn = cc ? &next_op<&mov_const<true>> : &next_op<&mov_const<false>>;
                        return false;
                    }
                    return slow(false);
                }
            } else {
                if (rm == 15 || (uses_rn && rn == 15)) return slow(false);
                const unsigned type = (insn >> 5) & 3;
                o.rm = uint8_t(rm);
                if (insn & 0x10) {
                    if (rs == 15) return slow(false);
                    o.rs = uint8_t(rs);
                    o.shift = uint8_t(type);
                    form = F_SHR;
                } else {
                    unsigned amount = (insn >> 7) & 31;
                    if (amount == 0 && type == 0) {
                        form = F_REG;
                    } else {
                        unsigned t = type;
                        if (amount == 0) {
                            if (type == 3) t = 4;   // RRX
                            else amount = 32;       // LSR/ASR #32
                        }
                        o.shift = uint8_t(t);
                        o.amount = uint8_t(amount);
                        form = F_SHI;
                    }
                }
            }
            o.rd = uint8_t(rd);
            o.rn = uint8_t(rn);
            o.fn = dp_fn(opc, form, s, cc);
            return false;
        }
        case 2:
        case 3: {   // LDR / STR / LDRB / STRB
            if (b25 && (insn & 0x10)) return slow(false);   // media / undefined space
            const bool l = insn & (1u << 20), byte = insn & (1u << 22);
            const bool p = insn & (1u << 24), u = insn & (1u << 23), w = insn & (1u << 21);
            if (rd == 15) return slow(l);
            if (rn == 15) {
                if (!b25 && p && !w && l) {
                    const uint32_t off = insn & 0xFFF;
                    const uint32_t addr = u ? pc + 8 + off : pc + 8 - off;
                    o.rd = uint8_t(rd);
                    if (!byte && !(addr & 3) && addr >= lo_ && addr + 4 <= hi_) {
                        // Literal pool inside the (read-only) code: fold the constant.
                        std::memcpy(&o.imm, mem + addr, 4);
                        o.fn = cc ? &next_op<&mov_const<true>> : &next_op<&mov_const<false>>;
                    } else {
                        o.imm = addr;
                        o.fn = byte ? (cc ? &next_op<&ld_abs<true, true>> : &next_op<&ld_abs<true, false>>)
                                    : (cc ? &next_op<&ld_abs<false, true>> : &next_op<&ld_abs<false, false>>);
                    }
                    return false;
                }
                return slow(false);
            }
            const int mode = p ? (w ? M_PRE : M_OFF) : M_POST;
            o.rd = uint8_t(rd);
            o.rn = uint8_t(rn);
            if (b25) {
                if (rm == 15) return slow(false);
                o.rm = uint8_t(rm);
                o.flags = u ? 1 : 0;
                const unsigned type = (insn >> 5) & 3;
                unsigned amount = (insn >> 7) & 31;
                if (amount == 0 && type == 0) {
                    o.shift = 5;   // plain register
                } else {
                    unsigned t = type;
                    if (amount == 0) {
                        if (type == 3) t = 4;
                        else amount = 32;
                    }
                    o.shift = uint8_t(t);
                    o.amount = uint8_t(amount);
                }
            } else {
                const uint32_t off = insn & 0xFFF;
                o.imm = u ? off : 0u - off;
            }
            o.fn = ldst_fn(l, byte, b25, mode, cc);
            return false;
        }
        case 4: {   // LDM / STM
            const bool l = insn & (1u << 20), sbit = insn & (1u << 22);
            const uint32_t list = insn & 0xFFFF;
            const bool pcbit = list & 0x8000;
            if (sbit || rn == 15 || list == 0 || (!l && pcbit)) return slow(l && pcbit);
            o.rn = uint8_t(rn);
            o.imm = list;
            o.amount = uint8_t(__builtin_popcount(list));
            o.flags = uint8_t(((insn >> 21) & 1) | (((insn >> 23) & 1) << 1) | (((insn >> 24) & 1) << 2));
            if (l && pcbit) {
                o.fn = cc ? &last_op<&ldstm<true, true, true>> : &last_op<&ldstm<true, true, false>>;
                return true;
            }
            o.fn = l ? (cc ? &next_op<&ldstm<true, false, true>> : &next_op<&ldstm<true, false, false>>)
                     : (cc ? &next_op<&ldstm<false, false, true>> : &next_op<&ldstm<false, false, false>>);
            return false;
        }
        case 5: {   // B / BL
            int32_t off = int32_t(insn << 8) >> 6;   // sign-extended imm24 * 4
            o.imm = pc + 8 + uint32_t(off);
            if (o.imm == pc && !cc && !(insn & (1u << 24))) {
                o.fn = &last_op<&hang_op>;
                return true;
            }
            const bool link = insn & (1u << 24);
            o.fn = link ? (cc ? &last_op<&branch<true, true>> : &last_op<&branch<true, false>>)
                        : (cc ? &last_op<&branch<false, true>> : &last_op<&branch<false, false>>);
            return true;
        }
        default:
            return slow(false);   // coprocessor / SWI: faults in interp
    }
}

// ------------------------------------------------------------- reference interpreter ----------
//
// A straight port of the core that was checked instruction by instruction against Unicorn
// (harness/boot.py, tools/compare_state.py), adapted to flat memory.  PC reads as pc+8.

void Cpu::interp(uint32_t pc, uint32_t insn) {
    const uint32_t next = pc + 4;
    auto R = [&](unsigned i) -> uint32_t { return i == 15 ? pc + 8 : r[i]; };
    r[15] = next;
    if (!pass(cpsr, insn >> 28)) return;

    auto operand2 = [&](uint32_t& carry, bool& shifted) -> uint32_t {
        shifted = false;
        if (insn & (1u << 25)) {
            const uint32_t imm = insn & 0xFF;
            const uint32_t rot = ((insn >> 8) & 0xF) * 2;
            if (rot == 0) return imm;
            shifted = true;
            carry = (imm >> (rot - 1)) & 1;
            return ror(imm, rot);
        }
        const uint32_t value = R(insn & 0xF);
        const unsigned type = (insn >> 5) & 3;
        if (insn & 0x10) {
            shifted = true;
            return shift_reg<true>(value, type, R((insn >> 8) & 0xF) & 0xFF, carry);
        }
        unsigned amount = (insn >> 7) & 0x1F;
        if (amount == 0) {
            if (type == 0) return value;
            if (type == 3) {
                shifted = true;
                return shift_imm<true>(cpsr, value, 4, 0, carry);
            }
            amount = 32;
        }
        shifted = true;
        return shift_imm<true>(cpsr, value, type, amount, carry);
    };

    auto set_pc = [&](uint32_t v, bool thumb_check) {
        if (thumb_check && (v & 1)) fail("Thumb state entered (unsupported)", pc);
        r[15] = v & ~1u;
    };

    switch ((insn >> 25) & 7) {
        case 0:
        case 1: {
            if ((insn & 0x0FFFFFD0u) == 0x012FFF10u) {   // BX / BLX register
                const uint32_t t = R(insn & 0xF);
                if (insn & 0x20) r[14] = next;
                set_pc(t, true);
                return;
            }
            if (!(insn & (1u << 25))) {
                if ((insn & 0x0FC000F0u) == 0x00000090u) {   // MUL/MLA
                    const unsigned d = (insn >> 16) & 15;
                    uint32_t res = R(insn & 15) * R((insn >> 8) & 15);
                    if (insn & (1u << 21)) res += R((insn >> 12) & 15);
                    if (insn & (1u << 20)) set_nz(*this, res);
                    if (d != 15) r[d] = res;
                    return;
                }
                if ((insn & 0x0F8000F0u) == 0x00800090u) {   // long multiply
                    const unsigned hi = (insn >> 16) & 15, lo = (insn >> 12) & 15;
                    uint64_t res;
                    if (insn & (1u << 22))
                        res = uint64_t(int64_t(int32_t(R(insn & 15))) * int64_t(int32_t(R((insn >> 8) & 15))));
                    else
                        res = uint64_t(R(insn & 15)) * R((insn >> 8) & 15);
                    if (insn & (1u << 21)) res += (uint64_t(R(hi)) << 32) | R(lo);
                    if (lo != 15) r[lo] = uint32_t(res);
                    if (hi != 15) r[hi] = uint32_t(res >> 32);
                    if (insn & (1u << 20))
                        cpsr = (cpsr & ~(kFlagN | kFlagZ)) | (uint32_t(res >> 32) & kFlagN) |
                               (res == 0 ? kFlagZ : 0);
                    return;
                }
                if ((insn & 0x0FBF0FFFu) == 0x010F0000u) {   // MRS
                    const unsigned d = (insn >> 12) & 15;
                    if (d != 15) r[d] = cpsr;
                    return;
                }
                if ((insn & 0x0FB0FFF0u) == 0x0120F000u) {   // MSR register
                    uint32_t mask = 0;
                    if (insn & (1u << 19)) mask |= 0xFF000000u;
                    if (insn & (1u << 18)) mask |= 0x00FF0000u;
                    if (insn & (1u << 17)) mask |= 0x0000FF00u;
                    if (insn & (1u << 16)) mask |= 0x000000FFu;
                    if (!(insn & (1u << 22))) cpsr = (cpsr & ~mask) | (R(insn & 15) & mask);
                    return;
                }
                if ((insn & 0x0FFF0FF0u) == 0x016F0F10u) {   // CLZ
                    const unsigned d = (insn >> 12) & 15;
                    const uint32_t v = R(insn & 0xF);
                    if (d != 15) r[d] = v ? uint32_t(__builtin_clz(v)) : 32u;
                    return;
                }
                if ((insn & 0x0E000090u) == 0x00000090u) {   // halfword / signed / dword (+ SWP as the old core did)
                    const bool p = (insn >> 24) & 1, up = (insn >> 23) & 1, imm = (insn >> 22) & 1;
                    const bool wb = (insn >> 21) & 1, load = (insn >> 20) & 1;
                    const unsigned n = (insn >> 16) & 15, d = (insn >> 12) & 15;
                    const unsigned op = (insn >> 5) & 3;
                    const bool dword = !load && (op == 2 || op == 3);
                    const uint32_t offset = imm ? (((insn >> 4) & 0xF0) | (insn & 0xF)) : R(insn & 0xF);
                    const uint32_t base = R(n);
                    const uint32_t addr = up ? base + offset : base - offset;
                    const uint32_t eff = p ? addr : base;
                    if (dword) {
                        if (op == 2) {
                            const uint32_t lo = ld32(eff, pc), hi = ld32(eff + 4, pc);
                            if (d != 15) r[d] = lo;
                            if (d + 1 < 15) r[d + 1] = hi;
                        } else {
                            st32(eff, R(d), pc);
                            st32(eff + 4, R((d + 1) & 15), pc);
                        }
                    } else if (load) {
                        uint32_t v;
                        if (op == 1) v = ld16(eff, pc);
                        else if (op == 2) v = uint32_t(int32_t(int8_t(ld8(eff, pc))));
                        else v = uint32_t(int32_t(int16_t(ld16(eff, pc))));
                        if (d != 15) r[d] = v;
                    } else {
                        st16(eff, R(d), pc);
                    }
                    if ((wb || !p) && n != 15) r[n] = addr;
                    return;
                }
                if ((insn & 0x0F900000u) == 0x01000000u) {   // DSP / misc: not ARMv5 integer core
                    char buf[80];
                    std::snprintf(buf, sizeof(buf), "unsupported ARM instruction 0x%08X", insn);
                    fail(buf, pc);
                    return;
                }
            } else if ((insn & 0x0FB00000u) == 0x03200000u) {   // MSR immediate
                const uint32_t value = ror(insn & 0xFF, ((insn >> 8) & 0xF) * 2);
                uint32_t mask = 0;
                if (insn & (1u << 19)) mask |= 0xFF000000u;
                if (insn & (1u << 18)) mask |= 0x00FF0000u;
                if (insn & (1u << 17)) mask |= 0x0000FF00u;
                if (insn & (1u << 16)) mask |= 0x000000FFu;
                if (!(insn & (1u << 22))) cpsr = (cpsr & ~mask) | (value & mask);
                return;
            } else if ((insn & 0x0F900000u) == 0x03000000u) {
                char buf[80];
                std::snprintf(buf, sizeof(buf), "undefined ARM instruction 0x%08X", insn);
                fail(buf, pc);
                return;
            }
            // Data processing.
            const unsigned opcode = (insn >> 21) & 0xF;
            const unsigned n = (insn >> 16) & 0xF, d = (insn >> 12) & 0xF;
            const bool s = (insn >> 20) & 1;
            if (!s && opcode >= TST && opcode <= CMN) return;   // the old core: a no-op
            uint32_t carry = carry_of(cpsr);
            bool shifted = false;
            const uint32_t b = operand2(carry, shifted);
            const uint32_t a = R(n);
            uint32_t res = 0;
            bool arith = false;
            uint32_t c_out = 0, v_out = 0;
            switch (opcode) {
                case AND: case TST: res = a & b; break;
                case EOR: case TEQ: res = a ^ b; break;
                case ORR: res = a | b; break;
                case MOV: res = b; break;
                case BIC: res = a & ~b; break;
                case MVN: res = ~b; break;
                case SUB: case CMP:
                    res = a - b; arith = true; c_out = a >= b; v_out = ((a ^ b) & (a ^ res)) >> 31;
                    break;
                case RSB:
                    res = b - a; arith = true; c_out = b >= a; v_out = ((b ^ a) & (b ^ res)) >> 31;
                    break;
                case ADD: case CMN:
                    res = a + b; arith = true; c_out = res < a; v_out = (~(a ^ b) & (a ^ res)) >> 31;
                    break;
                case ADC: {
                    const uint64_t t = uint64_t(a) + b + carry_of(cpsr);
                    res = uint32_t(t); arith = true; c_out = uint32_t(t >> 32);
                    v_out = (~(a ^ b) & (a ^ res)) >> 31;
                    break;
                }
                case SBC: {
                    const uint64_t t = uint64_t(a) + uint32_t(~b) + carry_of(cpsr);
                    res = uint32_t(t); arith = true; c_out = uint32_t(t >> 32);
                    v_out = ((a ^ b) & (a ^ res)) >> 31;
                    break;
                }
                default: {   // RSC
                    const uint64_t t = uint64_t(b) + uint32_t(~a) + carry_of(cpsr);
                    res = uint32_t(t); arith = true; c_out = uint32_t(t >> 32);
                    v_out = ((b ^ a) & (b ^ res)) >> 31;
                    break;
                }
            }
            if (s) {
                if (arith) set_nzcv(*this, res, c_out, v_out);
                else set_nzc(*this, res, shifted ? carry : carry_of(cpsr));
            }
            if (!writes(opcode)) return;
            if (d == 15) set_pc(res, false);
            else r[d] = res;
            return;
        }
        case 2:
        case 3: {
            if ((insn & (1u << 25)) && (insn & 0x10)) {   // the old core ran these as halfword ops
                char buf[80];
                std::snprintf(buf, sizeof(buf), "undefined ARM instruction 0x%08X", insn);
                fail(buf, pc);
                return;
            }
            const bool imm = !(insn & (1u << 25));
            const bool p = (insn >> 24) & 1, up = (insn >> 23) & 1, byte = (insn >> 22) & 1;
            const bool wb = (insn >> 21) & 1, load = (insn >> 20) & 1;
            const unsigned n = (insn >> 16) & 0xF, d = (insn >> 12) & 0xF;
            const uint32_t base = R(n);
            uint32_t offset;
            if (imm) {
                offset = insn & 0xFFF;
            } else {
                uint32_t carry = carry_of(cpsr);
                const uint32_t value = R(insn & 0xF);
                const unsigned type = (insn >> 5) & 3;
                unsigned amount = (insn >> 7) & 0x1F;
                if (amount == 0 && type == 0) offset = value;
                else if (amount == 0 && type == 3) offset = shift_imm<false>(cpsr, value, 4, 0, carry);
                else offset = shift_imm<false>(cpsr, value, type, amount ? amount : 32, carry);
            }
            const uint32_t addr = up ? base + offset : base - offset;
            const uint32_t eff = p ? addr : base;
            if (load) {
                const uint32_t v = byte ? ld8(eff, pc) : ld32(eff, pc);
                if (d == 15) set_pc(v, false);
                else r[d] = v;
            } else {
                const uint32_t v = R(d);
                if (byte) st8(eff, v, pc);
                else st32(eff, v, pc);
            }
            if ((wb || !p) && n != 15) r[n] = addr;
            return;
        }
        case 4: {
            const bool p = (insn >> 24) & 1, up = (insn >> 23) & 1, wb = (insn >> 21) & 1;
            const bool load = (insn >> 20) & 1;
            const unsigned n = (insn >> 16) & 0xF;
            const uint32_t list = insn & 0xFFFF;
            const uint32_t count = uint32_t(__builtin_popcount(list));
            if (!count) return;
            const uint32_t base = R(n);
            uint32_t addr = up ? base : base - count * 4;
            if (p) addr += up ? 4 : 0;
            if (!p && !up) addr += 4;
            const uint32_t new_base = up ? base + count * 4 : base - count * 4;
            uint32_t load_pc = 0;
            bool have_pc = false;
            for (unsigned i = 0; i < 16; ++i) {
                if (!(list & (1u << i))) continue;
                if (load) {
                    const uint32_t v = ld32(addr, pc);
                    if (i == 15) {
                        load_pc = v;
                        have_pc = true;
                    } else {
                        r[i] = v;
                    }
                } else {
                    st32(addr, R(i), pc);
                }
                addr += 4;
            }
            if (wb && n != 15) r[n] = new_base;
            if (have_pc) set_pc(load_pc, false);
            return;
        }
        case 5: {
            const int32_t off = int32_t(insn << 8) >> 6;
            if (insn & (1u << 24)) r[14] = next;
            r[15] = pc + 8 + uint32_t(off);
            return;
        }
        case 7:
            if (insn & (1u << 24)) {
                fail("SWI inside the engine (no Palm OS here)", pc);
                return;
            }
            [[fallthrough]];
        default: {
            char buf[80];
            std::snprintf(buf, sizeof(buf), "undefined ARM instruction 0x%08X", insn);
            fail(buf, pc);
            return;
        }
    }
}

}  // namespace snails
