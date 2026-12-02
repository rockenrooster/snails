// WebAssembly JIT for the browser build (see jit.h).
//
// The engine's code is cut into 4 KiB windows.  Once the interpreter has run kHeat instructions
// in a window, the window's blocks (every block the interpreter has started there, plus their
// static successors) are translated into one WebAssembly function: guest r0-r14 live in locals,
// N and Z as the last result (Z when it is 0), C and V as 0/1.  A br_table over the window's
// words picks the block to run; jumps to blocks further down branch to them directly, a block
// that branches back to its own start is a wasm loop, other jumps go back through the br_table.
// Blocks are exactly the interpreter's (same ends, same op counts, so `retired` matches); the
// budget is checked only where control goes backwards, so a command may pause a few blocks later
// than in the interpreter, which does not change its result (runs stay bit-identical).  The
// function returns to the loop in run() when the pc leaves the window or has no block there, the
// budget runs out, or a fault is recorded.  Instructions it does not translate go through
// Cpu::interp, natives through their C++ functions (the signed divide inline, also at the call
// sites that reach it through the code's function pointers).
//
// Modules are compiled asynchronously in the browser (the interpreter carries on meanwhile) and
// synchronously under Node (tools/cli.cpp checks).  They import the main module's memory and
// three helpers, and are called through the function table.
#include "jit.h"

#include "cpu.h"

#if defined(__EMSCRIPTEN__)

#include <emscripten/emscripten.h>

#include <cstring>
#include <vector>

EM_JS_DEPS(snails_jit, "$addFunction,$removeFunction,$getWasmTableEntry");

EM_JS(void, snails_jit_js_setup, (int rest, int native, int fail, int ready), {
    Module["snailsJit"] = {
        imports: {e: {m: wasmMemory, r: getWasmTableEntry(rest), n: getWasmTableEntry(native),
                      h: getWasmTableEntry(fail)}},
        ready: getWasmTableEntry(ready),
        sync: typeof process == "object" && typeof process.versions == "object" && !!process.versions.node,
        warned: false
    };
});

// Compiles `len` bytes at `p` and reports the function's table index (0: failed) to ready().
EM_JS(void, snails_jit_js_compile, (const uint8_t* p, int len, int win, int gen), {
    var J = Module["snailsJit"];
    var bytes = HEAPU8.slice(p, p + len);
    if (J.sync && process.env.SNAILS_JIT_DUMP)   // Node: keep every module for wasm-dis
        require("fs").writeFileSync(process.env.SNAILS_JIT_DUMP + "/w" + win.toString(16) + "_" + (J.n = (J.n | 0) + 1) + ".wasm", bytes);
    var done = function(inst) { J.ready(win, gen, addFunction(inst.exports["f"], "ii")); };
    var fail = function(e) {
        if (!J.warned) {
            J.warned = true;
            console.error("snails jit: window " + win + ": " + e);
            if (J.sync) require("fs").writeFileSync("jit_fail.wasm", bytes);
        }
        J.ready(win, gen, 0);
    };
    if (J.sync) {
        var inst;
        try {
            inst = new WebAssembly.Instance(new WebAssembly.Module(bytes), J.imports);
        } catch (e) {
            fail(e);
            return;
        }
        done(inst);
    } else {
        WebAssembly.instantiate(bytes, J.imports).then(function(r) { done(r.instance); }, fail);
    }
});

EM_JS(void, snails_jit_js_free, (int index), { removeFunction(index); });

namespace snails {
namespace {

constexpr uint32_t kWinShift = 12;                      // 4 KiB windows
constexpr uint32_t kWinWords = 1u << (kWinShift - 2);
constexpr uint32_t kMaxBlock = 64;                      // the interpreter's block rule
constexpr uint32_t kHeat = 20000;                       // interpreted instructions before a compile
constexpr uint32_t kMissHeat = 4000;                    // ... a recompile (blocks the last one lacked)
constexpr uint32_t kMaxCompiles = 24;                   // per window
constexpr uint8_t FN = 8, FZ = 4, FC = 2, FV = 1;

// Locals: 0 the budget (param), r0-r14, the dispatch pc, the flags, the budget left, scratch.
enum : uint32_t {
    L_BUDGET = 0, L_R0 = 1, L_PC = 16, L_N = 17, L_Z = 18, L_C = 19, L_V = 20, L_LEFT = 21,
    T_A = 22, T_B = 23, T_C = 24, T_N = 25, T_R = 26, T_F = 27,
    kI32Locals = 27,   // locals 1..27
    L_Q0 = 28,         // i64
};
enum : uint32_t { F_REST = 0, F_NATIVE = 1, F_FAIL = 2, F_SELF = 3 };

enum : uint8_t {
    UNREACHABLE = 0x00, BLOCK = 0x02, LOOP = 0x03, IF = 0x04, ELSE = 0x05, END = 0x0B, BR = 0x0C,
    BR_IF = 0x0D, BR_TABLE = 0x0E, RETURN = 0x0F, CALL = 0x10, DROP = 0x1A, SELECT = 0x1B,
    LGET = 0x20, LSET = 0x21, LTEE = 0x22,
    I32_LOAD = 0x28, I32_LOAD8_S = 0x2C, I32_LOAD8_U = 0x2D, I32_LOAD16_S = 0x2E, I32_LOAD16_U = 0x2F,
    I32_STORE = 0x36, I32_STORE8 = 0x3A, I32_STORE16 = 0x3B,
    I32_CONST = 0x41, I64_CONST = 0x42,
    I32_EQZ = 0x45, I32_EQ, I32_NE, I32_LT_S, I32_LT_U, I32_GT_S, I32_GT_U, I32_LE_S, I32_LE_U,
    I32_GE_S, I32_GE_U,
    I32_CLZ = 0x67, I32_ADD = 0x6A, I32_SUB, I32_MUL, I32_DIV_S, I32_DIV_U, I32_REM_S, I32_REM_U,
    I32_AND, I32_OR, I32_XOR, I32_SHL, I32_SHR_S, I32_SHR_U, I32_ROTL, I32_ROTR,
    I64_ADD = 0x7C, I64_MUL = 0x7E, I64_OR = 0x84, I64_SHL = 0x86, I64_SHR_U = 0x88,
    I32_WRAP_I64 = 0xA7, I64_EXTEND_I32_S = 0xAC, I64_EXTEND_I32_U = 0xAD,
};

enum : unsigned { AND, EOR, SUB, RSB, ADD, ADC, SBC, RSC, TST, TEQ, CMP, CMN, ORR, MOV, BIC, MVN };
constexpr bool logical(unsigned o) { return o <= EOR || o == TST || o == TEQ || o >= ORR; }
constexpr bool writes(unsigned o) { return o < TST || o > CMN; }

// How an instruction is translated.  The SLOW kinds (and everything the interpreter's decoder
// sends to Cpu::interp, mirrored here) call the interpreter.
enum Kind : uint8_t { K_NOP, K_SLOW, K_SLOW_TERM, K_DP, K_MUL, K_MULL, K_CLZ, K_HALF, K_LDST, K_LIT, K_LDM, K_B, K_BX, K_HANG };

// Same block rule as Cpu::decode: true if the instruction ends a block.
bool ends_block(uint32_t insn) {
    if (insn >> 28 == 0xF) return false;
    if ((insn & 0x0FFFFFD0u) == 0x012FFF10u) return true;   // BX/BLX
    const uint32_t cls = (insn >> 25) & 7;
    if (cls == 5) return true;
    if (cls == 4) return (insn & (1u << 20)) && (insn & 0x8000);
    if (cls == 2 || cls == 3) {
        if (cls == 3 && (insn & 0x10)) return false;
        return (insn & (1u << 20)) && ((insn >> 12) & 15) == 15;
    }
    if (cls <= 1) {
        if (cls == 0) {
            if ((insn & 0x0FC000F0u) == 0x00000090u || (insn & 0x0F8000F0u) == 0x00800090u ||
                (insn & 0x0FFF0FF0u) == 0x016F0F10u || (insn & 0x0E000090u) == 0x00000090u ||
                (insn & 0x0F900000u) == 0x01000000u)
                return false;
        } else if ((insn & 0x0FB00000u) == 0x03200000u || (insn & 0x0F900000u) == 0x03000000u) {
            return false;
        }
        const uint32_t opc = (insn >> 21) & 15;
        if (!(insn & (1u << 20)) && opc >= TST && opc <= CMN) return false;
        return writes(opc) && ((insn >> 12) & 15) == 15;
    }
    return false;
}

Kind classify(uint32_t insn, uint32_t pc) {
    const unsigned cond = insn >> 28;
    if (cond == 0xF) return K_NOP;   // NV: never executes
    const unsigned rd = (insn >> 12) & 15, rn = (insn >> 16) & 15, rm = insn & 15, rs = (insn >> 8) & 15;
    const bool b25 = (insn >> 25) & 1;
    switch ((insn >> 25) & 7) {
        case 0:
        case 1: {
            if ((insn & 0x0FFFFFD0u) == 0x012FFF10u) return rm == 15 ? K_SLOW_TERM : K_BX;
            if (!b25) {
                if ((insn & 0x0FC000F0u) == 0x00000090u) {
                    const unsigned d = (insn >> 16) & 15, acc = (insn >> 12) & 15;
                    const bool a = insn & (1u << 21);
                    return d == 15 || rm == 15 || rs == 15 || (a && acc == 15) ? K_SLOW : K_MUL;
                }
                if ((insn & 0x0F8000F0u) == 0x00800090u) {
                    const unsigned hi = (insn >> 16) & 15, lo = (insn >> 12) & 15;
                    return hi == 15 || lo == 15 || rm == 15 || rs == 15 || hi == lo ? K_SLOW : K_MULL;
                }
                if ((insn & 0x0FFF0FF0u) == 0x016F0F10u) return rd == 15 || rm == 15 ? K_SLOW : K_CLZ;
                if ((insn & 0x0E000090u) == 0x00000090u) {
                    const unsigned op = (insn >> 5) & 3;
                    const bool l = insn & (1u << 20), imm = insn & (1u << 22);
                    if (op == 0 || (!l && op >= 2)) return K_SLOW;   // SWP, LDRD/STRD
                    if (rd == 15 || rn == 15 || (!imm && rm == 15)) return K_SLOW;
                    return K_HALF;
                }
                if ((insn & 0x0F900000u) == 0x01000000u) return K_SLOW;   // MRS/MSR/DSP space
            } else if ((insn & 0x0FB00000u) == 0x03200000u || (insn & 0x0F900000u) == 0x03000000u) {
                return K_SLOW;
            }
            const unsigned opc = (insn >> 21) & 15;
            if (!(insn & (1u << 20)) && opc >= TST && opc <= CMN) return K_SLOW;
            return K_DP;   // r15 operands read as pc + 8; rd = 15 jumps
        }
        case 2:
        case 3: {
            if (b25 && (insn & 0x10)) return K_SLOW;
            const bool l = insn & (1u << 20), p = insn & (1u << 24), w = insn & (1u << 21);
            if (rd == 15 && !l) return K_SLOW;   // STR pc
            if (rn == 15) {
                if (!b25 && p && !w && l && rd != 15) return K_LIT;
                return l && rd == 15 ? K_SLOW_TERM : K_SLOW;
            }
            if (b25 && rm == 15) return l && rd == 15 ? K_SLOW_TERM : K_SLOW;
            return K_LDST;   // LDR pc jumps
        }
        case 4: {
            const bool l = insn & (1u << 20), sbit = insn & (1u << 22);
            const uint32_t list = insn & 0xFFFF;
            const bool pcbit = list & 0x8000;
            if (sbit || rn == 15 || list == 0 || (!l && pcbit)) return l && pcbit ? K_SLOW_TERM : K_SLOW;
            return K_LDM;
        }
        case 5: {
            const int32_t off = int32_t(insn << 8) >> 6;
            if (pc + 8 + uint32_t(off) == pc && cond == 0xE && !(insn & (1u << 24))) return K_HANG;
            return K_B;
        }
        default:
            return K_SLOW;   // coprocessor / SWI
    }
}

uint8_t cond_flags(unsigned cond) {
    switch (cond) {
        case 0x0: case 0x1: return FZ;
        case 0x2: case 0x3: return FC;
        case 0x4: case 0x5: return FN;
        case 0x6: case 0x7: return FV;
        case 0x8: case 0x9: return FC | FZ;
        case 0xA: case 0xB: return FN | FV;
        case 0xC: case 0xD: return FN | FZ | FV;
        default: return 0;
    }
}

// Flags an instruction reads (`use`) and may write (`may`).
struct FlagUse {
    uint8_t use, may;
};
FlagUse flag_use(uint32_t insn, Kind k) {
    FlagUse f{cond_flags(insn >> 28), 0};
    switch (k) {
        case K_NOP: return {0, 0};
        case K_SLOW: case K_SLOW_TERM: return {0xF, 0xF};   // interp: anything
        case K_DP: {
            const unsigned opc = (insn >> 21) & 15;
            const bool regform = !(insn & (1u << 25)), shreg = regform && (insn & 0x10);
            const unsigned type = (insn >> 5) & 3, amount = (insn >> 7) & 31;
            const bool rrx = regform && !shreg && type == 3 && amount == 0;
            if (opc == ADC || opc == SBC || opc == RSC || rrx) f.use |= FC;
            if (insn & (1u << 20)) {
                if (!logical(opc)) {
                    f.may = 0xF;
                } else {
                    f.may = FN | FZ;
                    bool sets_c;
                    if (!regform) sets_c = ((insn >> 8) & 15) != 0;
                    else if (shreg) sets_c = true, f.use |= FC;   // amount 0 keeps C
                    else sets_c = !(amount == 0 && type == 0);
                    if (sets_c) f.may |= FC;
                }
            }
            return f;
        }
        case K_MUL:
        case K_MULL:
            if (insn & (1u << 20)) f.may = FN | FZ;
            return f;
        case K_LDST:
            if ((insn & (1u << 25)) && ((insn >> 5) & 3) == 3 && ((insn >> 7) & 31) == 0) f.use |= FC;   // RRX
            return f;
        default:
            return f;
    }
}

struct Block {
    uint32_t pc = 0, end = 0, n = 0;   // entry, address after the last instruction, ops charged
    int native = -1;                   // native routine at pc
    bool synthetic = false;            // ends with the interpreter's goto (length cap, native, code end)
    std::vector<uint32_t> insns;
    std::vector<Kind> kinds;
    std::vector<uint8_t> need;         // per instruction: flags it must produce
};

struct Code {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void op(uint8_t v) { b.push_back(v); }
    void uleb(uint32_t v) {
        do {
            uint8_t x = v & 0x7F;
            v >>= 7;
            if (v) x |= 0x80;
            b.push_back(x);
        } while (v);
    }
    void sleb(int64_t v) {
        for (;;) {
            uint8_t x = uint8_t(v & 0x7F);
            v >>= 7;
            const bool done = (v == 0 && !(x & 0x40)) || (v == -1 && (x & 0x40));
            if (!done) x |= 0x80;
            b.push_back(x);
            if (done) return;
        }
    }
    void name(const char* s) {
        const size_t n = std::strlen(s);
        uleb(uint32_t(n));
        b.insert(b.end(), s, s + n);
    }
    void bytes(const std::vector<uint8_t>& v) { b.insert(b.end(), v.begin(), v.end()); }
    void get(uint32_t l) { op(LGET); uleb(l); }
    void set(uint32_t l) { op(LSET); uleb(l); }
    void tee(uint32_t l) { op(LTEE); uleb(l); }
    void i32(uint32_t v) { op(I32_CONST); sleb(int32_t(v)); }
    void mem(uint8_t o, uint32_t align, uint32_t offset) { op(o); uleb(align); uleb(offset); }
};

// ------------------------------------------------------------------- window -> module -------

struct Opnd {
    bool k;       // constant
    uint32_t v;   // value or local
};
inline Opnd K(uint32_t v) { return {true, v}; }
inline Opnd Lc(uint32_t l) { return {false, l}; }

class Gen {
public:
    Gen(const Cpu& cpu, uint32_t base, const std::vector<Block>& blocks, const std::vector<int>& entry_of)
        : cpu_(cpu), blocks_(blocks), entry_of_(entry_of), base_(base),
          R_(uint32_t(reinterpret_cast<uintptr_t>(cpu.r))), MEM_(uint32_t(reinterpret_cast<uintptr_t>(cpu.mem))) {}

    std::vector<uint8_t> module() {
        Code& c = c_;
        K2_ = 2 * int(blocks_.size());
        c.get(L_BUDGET);
        c.set(L_LEFT);
        reload(true);
        c.i32(0);
        c.mem(I32_LOAD, 2, R_ + 60);
        c.set(L_PC);
        c.op(LOOP);
        c.u8(0x40);
        for (int s = 0; s < 3; ++s) {     // the exit, the native handler, the rest-of-block handler
            c.op(BLOCK);
            c.u8(0x40);
        }
        for (int s = 0; s < K2_; ++s) {   // one block per segment: entry j's head 2j, body 2j + 1
            c.op(BLOCK);
            c.u8(0x40);
        }
        // Every way back to an earlier block comes through here (or a self-loop's back edge):
        // the budget is checked here, blocks only pay for themselves.  Where a command pauses
        // does not change its result, so stopping at a later block than the interpreter is fine.
        c.get(L_LEFT);
        c.i32(0);
        c.op(I32_LE_S);
        c.op(BR_IF);
        c.uleb(uint32_t(K2_ + 2));
        c.get(L_PC);
        c.i32(base_);
        c.op(I32_SUB);
        c.i32(2);
        c.op(I32_ROTR);   // misaligned or outside the window: >= kWinWords
        c.op(BR_TABLE);
        c.uleb(kWinWords);
        for (uint32_t i = 0; i < kWinWords; ++i) c.uleb(entry_of_[i] >= 0 ? uint32_t(2 * entry_of_[i]) : uint32_t(K2_ + 2));
        c.uleb(uint32_t(K2_ + 2));
        for (int s = 0; s < K2_; ++s) {
            c.op(END);
            seg_ = s;
            nest_ = 0;
            if (s & 1) body(s >> 1);
            else head(s >> 1);
        }
        // Shared out-of-line paths (T_A, T_B are their arguments), then the exit.
        c.op(END);
        seg_ = K2_;
        nest_ = 0;
        call_out(F_REST);    // rest(pc, end): Cpu::interp from pc to the end of the block
        c.op(END);
        seg_ = K2_ + 1;
        call_out(F_NATIVE);  // native(index, pc)
        c.op(END);
        // exit: guest state back to the Cpu, return the instructions used
        spill(true);
        c.i32(0);
        c.get(L_PC);
        c.mem(I32_STORE, 2, R_ + 60);
        c.get(L_BUDGET);
        c.get(L_LEFT);
        c.op(I32_SUB);
        c.op(RETURN);
        c.op(END);
        c.op(UNREACHABLE);
        c.op(END);

        Code m;
        m.bytes({0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00});
        Code t;   // types: 0 (i32) -> i32, 1 (i32, i32) -> i32
        t.uleb(2);
        t.bytes({0x60, 0x01, 0x7F, 0x01, 0x7F, 0x60, 0x02, 0x7F, 0x7F, 0x01, 0x7F});
        section(m, 1, t);
        Code im;
        im.uleb(4);
        im.name("e"); im.name("m"); im.u8(0x02); im.u8(0x00); im.uleb(0);   // memory, no maximum
        im.name("e"); im.name("r"); im.u8(0x00); im.uleb(1);
        im.name("e"); im.name("n"); im.u8(0x00); im.uleb(1);
        im.name("e"); im.name("h"); im.u8(0x00); im.uleb(1);
        section(m, 2, im);
        Code fs;
        fs.uleb(1);
        fs.uleb(0);
        section(m, 3, fs);
        Code ex;
        ex.uleb(1);
        ex.name("f");
        ex.u8(0x00);
        ex.uleb(F_SELF);
        section(m, 7, ex);
        Code fb;
        fb.uleb(2);
        fb.uleb(kI32Locals);
        fb.u8(0x7F);
        fb.uleb(1);
        fb.u8(0x7E);
        fb.bytes(c.b);
        Code cs;
        cs.uleb(1);
        cs.uleb(uint32_t(fb.b.size()));
        cs.bytes(fb.b);
        section(m, 10, cs);
        return std::move(m.b);
    }

private:
    static void section(Code& m, uint8_t id, const Code& s) {
        m.u8(id);
        m.uleb(uint32_t(s.b.size()));
        m.bytes(s.b);
    }

    // ---- structure ---------------------------------------------------------------------
    uint32_t d_rest() const { return uint32_t(K2_ - 1 - seg_ + nest_); }
    uint32_t d_native() const { return uint32_t(K2_ - seg_ + nest_); }
    uint32_t d_exit() const { return uint32_t(K2_ + 1 - seg_ + nest_); }
    uint32_t d_loop() const { return uint32_t(K2_ + 2 - seg_ + nest_); }
    uint32_t d_seg(int t) const { return uint32_t(t - seg_ - 1 + nest_); }
    void br(uint32_t d) { c_.op(BR); c_.uleb(d); }
    void br_if(uint32_t d) { c_.op(BR_IF); c_.uleb(d); }
    void if_() { c_.op(IF); c_.u8(0x40); ++nest_; }
    void else_() { c_.op(ELSE); }
    void end_() { c_.op(END); --nest_; }

    int entry(uint32_t t) const {
        const uint32_t off = t - base_;
        if (off >= (kWinWords << 2) || (off & 3)) return -1;
        return entry_of_[off >> 2];
    }
    int native_at(uint32_t pc) const {
        for (size_t i = 0; i < cpu_.native_count(); ++i)
            if (cpu_.native(uint32_t(i)).pc == pc) return int(i);
        return -1;
    }
    // Continues at guest address t: a block further down directly, a native routine inline (its
    // own one-op block: the engine calls the divide through a pointer from everywhere), a block
    // of this window through the br_table, anything else by returning.
    void jump(uint32_t t) {
        const int m = entry(t);
        if (m >= 0 && 2 * m > seg_) {
            br(d_seg(2 * m));
            return;
        }
        const int nat = native_at(t);
        if (nat >= 0 && !inlining_) {
            inlining_ = true;
            pay(1);
            native_body(nat, t);
            inlining_ = false;
            return;
        }
        c_.i32(t);
        c_.set(L_PC);
        br(m >= 0 ? d_loop() : d_exit());
    }
    void dispatch_r15() {
        c_.i32(0);
        c_.mem(I32_LOAD, 2, R_ + 60);
        c_.set(L_PC);
        br(d_loop());
    }

    // ---- guest state <-> Cpu -------------------------------------------------------------
    void spill(bool flags) {
        Code& c = c_;
        for (uint32_t r = 0; r < 15; ++r) {
            c.i32(0);
            c.get(L_R0 + r);
            c.mem(I32_STORE, 2, R_ + 4 * r);
        }
        if (!flags) return;
        c.i32(0);
        c.i32(0);
        c.mem(I32_LOAD, 2, R_ + 64);
        c.i32(0x0FFFFFFFu);
        c.op(I32_AND);
        c.get(L_N);
        c.i32(0x80000000u);
        c.op(I32_AND);
        c.op(I32_OR);
        c.get(L_Z);
        c.op(I32_EQZ);
        c.i32(30);
        c.op(I32_SHL);
        c.op(I32_OR);
        c.get(L_C);
        c.i32(29);
        c.op(I32_SHL);
        c.op(I32_OR);
        c.get(L_V);
        c.i32(28);
        c.op(I32_SHL);
        c.op(I32_OR);
        c.mem(I32_STORE, 2, R_ + 64);
    }
    void reload(bool flags) {
        Code& c = c_;
        for (uint32_t r = 0; r < 15; ++r) {
            c.i32(0);
            c.mem(I32_LOAD, 2, R_ + 4 * r);
            c.set(L_R0 + r);
        }
        if (!flags) return;
        c.i32(0);
        c.mem(I32_LOAD, 2, R_ + 64);
        c.tee(L_N);
        c.i32(0x40000000);
        c.op(I32_AND);
        c.op(I32_EQZ);
        c.set(L_Z);
        c.get(L_N);
        c.i32(29);
        c.op(I32_SHR_U);
        c.i32(1);
        c.op(I32_AND);
        c.set(L_C);
        c.get(L_N);
        c.i32(28);
        c.op(I32_SHR_U);
        c.i32(1);
        c.op(I32_AND);
        c.set(L_V);
    }
    // The rest of the block from the instruction at pc through Cpu::interp: for what the
    // translation does not handle (and memory accesses it cannot do: unaligned words, outside
    // the sandbox).  Flags the remaining instructions read are exact here (flag_use).
    void rest(uint32_t pc) {
        c_.i32(pc);
        c_.set(T_A);
        c_.i32(blk_end_);
        c_.set(T_B);
        br(d_rest());
    }
    // The shared tail of rest() and native_call(): helper(T_A, T_B) with the guest state in the
    // Cpu, then the fault check and a jump to r15.
    void call_out(uint32_t helper) {
        spill(true);
        c_.get(T_A);
        c_.get(T_B);
        c_.op(CALL);
        c_.uleb(helper);
        c_.set(T_F);
        reload(true);
        c_.get(T_F);
        br_if(d_exit());
        dispatch_r15();
    }
    void fail(uint32_t kind, uint32_t pc) {
        c_.i32(kind);
        c_.i32(pc);
        c_.op(CALL);
        c_.uleb(F_FAIL);
        c_.op(DROP);
        br(d_exit());
    }

    // ---- operands ------------------------------------------------------------------------
    void push(Opnd o) {
        if (o.k) c_.i32(o.v);
        else c_.get(o.v);
    }
    static Opnd reg(unsigned g, uint32_t pc) { return g == 15 ? K(pc + 8) : Lc(L_R0 + g); }
    void set_reg(unsigned g) { c_.set(L_R0 + g); }

    void cond(unsigned cc) {
        Code& c = c_;
        auto nv = [&] {   // N, V for the comparisons
            c.get(L_N);
            c.i32(31);
            c.op(I32_SHR_U);
            c.get(L_V);
        };
        switch (cc) {
            case 0x0: c.get(L_Z); c.op(I32_EQZ); break;
            case 0x1: c.get(L_Z); break;
            case 0x2: c.get(L_C); break;
            case 0x3: c.get(L_C); c.op(I32_EQZ); break;
            case 0x4: c.get(L_N); c.i32(0); c.op(I32_LT_S); break;
            case 0x5: c.get(L_N); c.i32(~0u); c.op(I32_GT_S); break;
            case 0x6: c.get(L_V); break;
            case 0x7: c.get(L_V); c.op(I32_EQZ); break;
            case 0x8: c.get(L_C); c.get(L_Z); c.i32(0); c.op(I32_NE); c.op(I32_AND); break;
            case 0x9: c.get(L_C); c.op(I32_EQZ); c.get(L_Z); c.op(I32_EQZ); c.op(I32_OR); break;
            case 0xA: nv(); c.op(I32_EQ); break;
            case 0xB: nv(); c.op(I32_NE); break;
            case 0xC: c.get(L_Z); c.i32(0); c.op(I32_NE); nv(); c.op(I32_EQ); c.op(I32_AND); break;
            default: c.get(L_Z); c.op(I32_EQZ); nv(); c.op(I32_NE); c.op(I32_OR); break;   // LE
        }
    }

    // Operand 2 of a data-processing instruction.  `carry`: -1 C unchanged, 0/1 constant, 2 in
    // T_C (computed only when want_c).
    Opnd operand2(uint32_t pc, uint32_t insn, bool want_c, int& carry) {
        Code& c = c_;
        carry = -1;
        if (insn & (1u << 25)) {
            const unsigned rot = ((insn >> 8) & 15) * 2;
            const uint32_t v = rot ? ((insn & 0xFF) >> rot) | ((insn & 0xFF) << (32 - rot)) : (insn & 0xFF);
            if (rot) carry = int(v >> 31);
            return K(v);
        }
        const Opnd m = reg(insn & 15, pc);
        const unsigned type = (insn >> 5) & 3;
        if (insn & 0x10) {   // shift by register: amount = rs & 0xFF
            push(reg((insn >> 8) & 15, pc));
            c.i32(0xFF);
            c.op(I32_AND);
            c.set(T_N);
            if (want_c) {
                switch (type) {
                    case 0:   // 1..32: bit 32 - n; more: 0
                        push(m); c.i32(32); c.get(T_N); c.op(I32_SUB); c.op(I32_SHR_U); c.i32(1); c.op(I32_AND);
                        c.i32(0); c.get(T_N); c.i32(33); c.op(I32_LT_U); c.op(SELECT);
                        break;
                    case 1:   // 1..32: bit n - 1; more: 0
                        push(m); c.get(T_N); c.i32(1); c.op(I32_SUB); c.op(I32_SHR_U); c.i32(1); c.op(I32_AND);
                        c.i32(0); c.get(T_N); c.i32(33); c.op(I32_LT_U); c.op(SELECT);
                        break;
                    case 2:   // bit min(n - 1, 31)
                        push(m); c.get(T_N); c.i32(1); c.op(I32_SUB); c.i32(31); c.get(T_N); c.i32(33); c.op(I32_LT_U);
                        c.op(SELECT); c.op(I32_SHR_U); c.i32(1); c.op(I32_AND);
                        break;
                    default:  // bit (n - 1) & 31
                        push(m); c.get(T_N); c.i32(1); c.op(I32_SUB); c.op(I32_SHR_U); c.i32(1); c.op(I32_AND);
                        break;
                }
                c.get(L_C);
                c.get(T_N);
                c.op(SELECT);   // amount 0: C unchanged
                c.set(T_C);
                carry = 2;
            }
            switch (type) {
                case 0: push(m); c.get(T_N); c.op(I32_SHL); c.i32(0); c.get(T_N); c.i32(32); c.op(I32_LT_U); c.op(SELECT); break;
                case 1: push(m); c.get(T_N); c.op(I32_SHR_U); c.i32(0); c.get(T_N); c.i32(32); c.op(I32_LT_U); c.op(SELECT); break;
                case 2: push(m); c.get(T_N); c.i32(31); c.get(T_N); c.i32(32); c.op(I32_LT_U); c.op(SELECT); c.op(I32_SHR_S); break;
                default: push(m); c.get(T_N); c.op(I32_ROTR); break;
            }
            c.set(T_B);
            return Lc(T_B);
        }
        unsigned n = (insn >> 7) & 31;
        if (n == 0 && type == 0) return m;
        if (n == 0 && type == 3) {   // RRX
            if (want_c) {
                push(m); c.i32(1); c.op(I32_AND); c.set(T_C);
                carry = 2;
            }
            push(m); c.i32(1); c.op(I32_SHR_U); c.get(L_C); c.i32(31); c.op(I32_SHL); c.op(I32_OR);
            c.set(T_B);
            return Lc(T_B);
        }
        if (n == 0) n = 32;   // LSR/ASR #32
        if (want_c) {
            const unsigned bit = type == 0 ? 32 - n : (n == 32 ? 31 : n - 1);
            push(m); c.i32(bit); c.op(I32_SHR_U); c.i32(1); c.op(I32_AND); c.set(T_C);
            carry = 2;
        }
        switch (type) {
            case 0: push(m); c.i32(n); c.op(I32_SHL); break;
            case 1: if (n == 32) c.i32(0); else { push(m); c.i32(n); c.op(I32_SHR_U); } break;
            case 2: push(m); c.i32(n == 32 ? 31 : n); c.op(I32_SHR_S); break;
            default: push(m); c.i32(n); c.op(I32_ROTR); break;
        }
        c.set(T_B);
        return Lc(T_B);
    }

    // ---- instructions --------------------------------------------------------------------
    void emit(uint32_t pc, uint32_t insn, Kind k, uint8_t need) {
        switch (k) {
            case K_NOP: return;
            case K_SLOW: case K_SLOW_TERM: rest(pc); return;
            case K_HANG: fail(0, pc); return;
            case K_B: branch(pc, insn); return;
            default: break;
        }
        const unsigned cc = insn >> 28;
        if (cc != 0xE) {
            cond(cc);
            if_();
        }
        switch (k) {
            case K_DP: dp(pc, insn, need); break;
            case K_MUL: mul(insn, need); break;
            case K_MULL: mull(insn, need); break;
            case K_CLZ: c_.get(L_R0 + (insn & 15)); c_.op(I32_CLZ); set_reg((insn >> 12) & 15); break;
            case K_HALF: half(pc, insn); break;
            case K_LDST: ldst(pc, insn); break;
            case K_LIT: lit(pc, insn); break;
            case K_LDM: ldm(pc, insn); break;
            case K_BX: bx(pc, insn); break;
            default: break;
        }
        if (cc != 0xE) {
            end_();
            if (ends_block(insn)) jump(pc + 4);   // condition failed: the next instruction
        }
    }

    // ---- registers with values known at compile time (within a block) ----------------------
    // Calls through function pointers in the read-only code (ldr r3, =ptr; ldr r3, [r3];
    // mov lr, pc; mov pc, r3) become direct jumps, so the natives they reach are inlined.
    void forget(unsigned r) {
        if (r < 15) kn_[r] = false;
    }
    void forget_all() {
        for (bool& k : kn_) k = false;
    }
    void learn(unsigned r, uint32_t v) {
        if (r >= 15) return;
        kn_[r] = true;
        kv_[r] = v;
    }
    bool known(unsigned r, uint32_t pc, uint32_t& v) const {
        if (r == 15) {
            v = pc + 8;
            return true;
        }
        v = kv_[r];
        return kn_[r];
    }
    bool in_code(uint32_t a) const { return !(a & 3) && a >= cpu_.code_lo() && a + 4 <= cpu_.code_hi(); }
    uint32_t code_word(uint32_t a) const {
        uint32_t v;
        std::memcpy(&v, cpu_.mem + a, 4);
        return v;
    }
    // The result of a data-processing instruction whose operands are all known.
    bool dp_const(uint32_t pc, uint32_t insn, uint32_t& out) const {
        const unsigned opc = (insn >> 21) & 15;
        uint32_t a = 0, b;
        if (insn & (1u << 25)) {
            const unsigned rot = ((insn >> 8) & 15) * 2;
            b = rot ? ((insn & 0xFF) >> rot) | ((insn & 0xFF) << (32 - rot)) : (insn & 0xFF);
        } else if ((insn & 0xFF0) || !known(insn & 15, pc, b)) {
            return false;   // shifted operands: not worth it
        }
        if (opc != MOV && opc != MVN && !known((insn >> 16) & 15, pc, a)) return false;
        switch (opc) {
            case AND: out = a & b; return true;
            case EOR: out = a ^ b; return true;
            case SUB: out = a - b; return true;
            case RSB: out = b - a; return true;
            case ADD: out = a + b; return true;
            case ORR: out = a | b; return true;
            case MOV: out = b; return true;
            case BIC: out = a & ~b; return true;
            case MVN: out = ~b; return true;
            default: return false;
        }
    }
    // LDR rd, [rn, #imm] from a known address in the code.
    bool code_load(uint32_t pc, uint32_t insn, uint32_t& out) const {
        if ((insn & ((1u << 25) | (1u << 24) | (1u << 22) | (1u << 21) | (1u << 20))) != ((1u << 24) | (1u << 20)))
            return false;   // must be: immediate offset, pre-indexed, word, no writeback, load
        uint32_t base;
        if (!known((insn >> 16) & 15, pc, base)) return false;
        const uint32_t a = (insn & (1u << 23)) ? base + (insn & 0xFFF) : base - (insn & 0xFFF);
        if (!in_code(a)) return false;
        out = code_word(a);
        return true;
    }
    void track(uint32_t pc, uint32_t insn, Kind k) {
        const bool al = insn >> 28 == 0xE;
        const unsigned rd = (insn >> 12) & 15, rn = (insn >> 16) & 15;
        const bool wb = !(insn & (1u << 24)) || (insn & (1u << 21));
        uint32_t v;
        switch (k) {
            case K_NOP: case K_B: case K_BX: case K_HANG: return;
            case K_DP:
                if (!writes((insn >> 21) & 15)) return;
                if (al && dp_const(pc, insn, v)) learn(rd, v);
                else forget(rd);
                return;
            case K_MUL: forget(rn); return;
            case K_MULL: forget(rn); forget(rd); return;
            case K_CLZ: forget(rd); return;
            case K_HALF:
                if (insn & (1u << 20)) forget(rd);
                if (wb) forget(rn);
                return;
            case K_LDST:
                if (insn & (1u << 20)) {
                    if (al && code_load(pc, insn, v)) learn(rd, v);
                    else forget(rd);
                }
                if (wb) forget(rn);
                return;
            case K_LIT: {
                const uint32_t off = insn & 0xFFF, a = (insn & (1u << 23)) ? pc + 8 + off : pc + 8 - off;
                if (al && !(insn & (1u << 22)) && in_code(a)) learn(rd, code_word(a));
                else forget(rd);
                return;
            }
            case K_LDM:
                if (insn & (1u << 20))
                    for (unsigned i = 0; i < 15; ++i)
                        if (insn & (1u << i)) forget(i);
                if (insn & (1u << 21)) forget(rn);
                return;
            default: forget_all(); return;   // the interpreter: anything
        }
    }

    void branch(uint32_t pc, uint32_t insn) {
        const int32_t off = int32_t(insn << 8) >> 6;
        const unsigned cc = insn >> 28;
        if (cc != 0xE) {
            cond(cc);
            if_();
        }
        const bool k14 = kn_[14];
        const uint32_t v14 = kv_[14];
        if (insn & (1u << 24)) {
            c_.i32(pc + 4);
            set_reg(14);
            learn(14, pc + 4);
        }
        const uint32_t target = pc + 8 + uint32_t(off);
        if (self_loop_ && target == cur_pc_ && !(insn & (1u << 24))) {   // back to this block's start
            check(target);
            pay(cur_n_);
            br(uint32_t(nest_ - self_nest_));
        } else {
            jump(target);
        }
        kn_[14] = k14;
        kv_[14] = v14;
        if (cc != 0xE) {
            end_();
            jump(pc + 4);
        }
    }

    void bx(uint32_t pc, uint32_t insn) {
        uint32_t t;
        if (known(insn & 15, pc, t) && !(t & 1)) {
            if (insn & 0x20) {
                c_.i32(pc + 4);
                set_reg(14);
                learn(14, pc + 4);
            }
            jump(t);
            return;
        }
        c_.get(L_R0 + (insn & 15));
        c_.set(T_B);
        if (insn & 0x20) {
            c_.i32(pc + 4);
            set_reg(14);
        }
        c_.get(T_B);
        c_.i32(1);
        c_.op(I32_AND);
        if_();
        fail(1, pc);   // Thumb
        end_();
        c_.get(T_B);
        c_.set(L_PC);
        br(d_loop());
    }

    void dp(uint32_t pc, uint32_t insn, uint8_t need) {
        Code& c = c_;
        const unsigned opc = (insn >> 21) & 15, rn = (insn >> 16) & 15, rd = (insn >> 12) & 15;
        const bool lg = logical(opc), wr = writes(opc);
        const uint8_t fl = (insn & (1u << 20)) ? need : 0;
        if (!wr && !fl) return;   // a comparison nobody reads
        uint32_t v;
        if (wr && !(insn & (1u << 20)) && dp_const(pc, insn, v)) {   // a known value (mov pc, r3 ...)
            if (rd == 15) {
                jump(v & ~1u);
            } else {
                c.i32(v);
                set_reg(rd);
            }
            return;
        }
        int carry;
        const Opnd b = operand2(pc, insn, lg && (fl & FC), carry);
        const Opnd a = (opc == MOV || opc == MVN) ? K(0) : reg(rn, pc);
        const bool wide = (opc == ADC || opc == SBC || opc == RSC) && (fl & FC);
        switch (opc) {
            case AND: case TST: push(a); push(b); c.op(I32_AND); break;
            case EOR: case TEQ: push(a); push(b); c.op(I32_XOR); break;
            case ORR: push(a); push(b); c.op(I32_OR); break;
            case MOV: push(b); break;
            case BIC: push(a); push(b); c.i32(~0u); c.op(I32_XOR); c.op(I32_AND); break;
            case MVN: push(b); c.i32(~0u); c.op(I32_XOR); break;
            case SUB: case CMP: push(a); push(b); c.op(I32_SUB); break;
            case RSB: push(b); push(a); c.op(I32_SUB); break;
            case ADD: case CMN: push(a); push(b); c.op(I32_ADD); break;
            default: {   // ADC: a + b + C, SBC: a + ~b + C, RSC: b + ~a + C
                const Opnd x = opc == RSC ? b : a, y = opc == RSC ? a : b;
                push(x);
                if (wide) c.op(I64_EXTEND_I32_U);
                push(y);
                if (opc != ADC) {
                    c.i32(~0u);
                    c.op(I32_XOR);
                }
                if (wide) c.op(I64_EXTEND_I32_U);
                c.op(wide ? I64_ADD : I32_ADD);
                c.get(L_C);
                if (wide) c.op(I64_EXTEND_I32_U);
                c.op(wide ? I64_ADD : I32_ADD);
                if (wide) {
                    c.tee(L_Q0);
                    c.op(I32_WRAP_I64);
                }
                break;
            }
        }
        if (!fl && rd != 15) {
            set_reg(rd);
            return;
        }
        c.set(T_R);
        if (fl & FN) { c.get(T_R); c.set(L_N); }
        if (fl & FZ) { c.get(T_R); c.set(L_Z); }
        if (lg) {
            if ((fl & FC) && carry >= 0) {
                if (carry == 2) c.get(T_C);
                else c.i32(uint32_t(carry));
                c.set(L_C);
            }
        } else {
            if (fl & FC) {
                switch (opc) {
                    case SUB: case CMP: push(a); push(b); c.op(I32_GE_U); break;
                    case RSB: push(b); push(a); c.op(I32_GE_U); break;
                    case ADD: case CMN: c.get(T_R); push(a); c.op(I32_LT_U); break;
                    default: c.get(L_Q0); c.op(I64_CONST); c.sleb(32); c.op(I64_SHR_U); c.op(I32_WRAP_I64); break;
                }
                c.set(L_C);
            }
            if (fl & FV) {
                switch (opc) {
                    case SUB: case CMP: case SBC:   // (a ^ b) & (a ^ res)
                        push(a); push(b); c.op(I32_XOR); push(a); c.get(T_R); c.op(I32_XOR); break;
                    case RSB: case RSC:             // (b ^ a) & (b ^ res)
                        push(b); push(a); c.op(I32_XOR); push(b); c.get(T_R); c.op(I32_XOR); break;
                    default:                        // ADD/CMN/ADC: (a ^ res) & (b ^ res)
                        push(a); c.get(T_R); c.op(I32_XOR); push(b); c.get(T_R); c.op(I32_XOR); break;
                }
                c.op(I32_AND);
                c.i32(31);
                c.op(I32_SHR_U);
                c.set(L_V);
            }
        }
        if (!wr) return;
        c.get(T_R);
        if (rd == 15) {   // r15 = result & ~1, then jump
            c.i32(~1u);
            c.op(I32_AND);
            c.set(L_PC);
            br(d_loop());
        } else {
            set_reg(rd);
        }
    }

    void mul(uint32_t insn, uint8_t need) {
        Code& c = c_;
        const unsigned d = (insn >> 16) & 15, acc = (insn >> 12) & 15, rs = (insn >> 8) & 15, rm = insn & 15;
        const uint8_t fl = (insn & (1u << 20)) ? need : 0;
        c.get(L_R0 + rm);
        c.get(L_R0 + rs);
        c.op(I32_MUL);
        if (insn & (1u << 21)) {
            c.get(L_R0 + acc);
            c.op(I32_ADD);
        }
        if (fl & (FN | FZ)) {
            c.tee(T_R);
            set_reg(d);
            if (fl & FN) { c.get(T_R); c.set(L_N); }
            if (fl & FZ) { c.get(T_R); c.set(L_Z); }
        } else {
            set_reg(d);
        }
    }

    void mull(uint32_t insn, uint8_t need) {
        Code& c = c_;
        const unsigned hi = (insn >> 16) & 15, lo = (insn >> 12) & 15, rs = (insn >> 8) & 15, rm = insn & 15;
        const bool sg = insn & (1u << 22);
        const uint8_t fl = (insn & (1u << 20)) ? need : 0;
        c.get(L_R0 + rm);
        c.op(sg ? I64_EXTEND_I32_S : I64_EXTEND_I32_U);
        c.get(L_R0 + rs);
        c.op(sg ? I64_EXTEND_I32_S : I64_EXTEND_I32_U);
        c.op(I64_MUL);
        if (insn & (1u << 21)) {   // + hi:lo
            c.get(L_R0 + hi);
            c.op(I64_EXTEND_I32_U);
            c.op(I64_CONST);
            c.sleb(32);
            c.op(I64_SHL);
            c.get(L_R0 + lo);
            c.op(I64_EXTEND_I32_U);
            c.op(I64_OR);
            c.op(I64_ADD);
        }
        c.tee(L_Q0);
        c.op(I32_WRAP_I64);
        set_reg(lo);
        c.get(L_Q0);
        c.op(I64_CONST);
        c.sleb(32);
        c.op(I64_SHR_U);
        c.op(I32_WRAP_I64);
        set_reg(hi);
        if (fl & FN) { c.get(L_R0 + hi); c.set(L_N); }
        if (fl & FZ) { c.get(L_R0 + lo); c.get(L_R0 + hi); c.op(I32_OR); c.set(L_Z); }
    }

    // LDRH / STRH / LDRSB / LDRSH (no r15 operands).
    void half(uint32_t pc, uint32_t insn) {
        Code& c = c_;
        const unsigned op = (insn >> 5) & 3, rn = (insn >> 16) & 15, rd = (insn >> 12) & 15;
        const bool p = insn & (1u << 24), u = insn & (1u << 23), imm = insn & (1u << 22);
        const bool w = insn & (1u << 21), l = insn & (1u << 20);
        c.get(L_R0 + rn);
        if (imm) c.i32(((insn >> 4) & 0xF0) | (insn & 0xF));
        else c.get(L_R0 + (insn & 15));
        c.op(u ? I32_ADD : I32_SUB);
        c.set(T_A);
        const uint32_t ea = p ? T_A : L_R0 + rn;
        const bool byte = l && op == 2;
        c.get(ea);
        c.i32(byte ? kMemSize - 1 : kMemSize - 2);
        c.op(I32_GT_U);
        if_();
        rest(pc);
        else_();
        c.get(ea);
        if (!l) {
            c.get(L_R0 + rd);
            c.mem(I32_STORE16, 1, MEM_);
        } else {
            c.mem(op == 1 ? I32_LOAD16_U : op == 2 ? I32_LOAD8_S : I32_LOAD16_S, op == 2 ? 0 : 1, MEM_);
            set_reg(rd);
        }
        if (!p || w) {
            c.get(T_A);
            set_reg(rn);
        }
        end_();
    }

    // LDR / STR / LDRB / STRB with a register base (LDR pc jumps).
    void ldst(uint32_t pc, uint32_t insn) {
        Code& c = c_;
        const bool regoff = insn & (1u << 25), p = insn & (1u << 24), u = insn & (1u << 23);
        const bool byte = insn & (1u << 22), w = insn & (1u << 21), l = insn & (1u << 20);
        const unsigned rn = (insn >> 16) & 15, rd = (insn >> 12) & 15;
        uint32_t v;
        if (code_load(pc, insn, v)) {   // a word of the read-only code at a known address
            if (rd == 15) {
                jump(v & ~1u);
            } else {
                c.i32(v);
                set_reg(rd);
            }
            return;
        }
        Opnd off = K(insn & 0xFFF);
        if (regoff) {
            const unsigned rm = insn & 15, type = (insn >> 5) & 3;
            unsigned n = (insn >> 7) & 31;
            off = Lc(L_R0 + rm);
            if (n || type) {
                c.get(L_R0 + rm);
                if (n == 0 && type == 3) {   // RRX
                    c.i32(1); c.op(I32_SHR_U); c.get(L_C); c.i32(31); c.op(I32_SHL); c.op(I32_OR);
                } else {
                    if (n == 0) n = 32;
                    switch (type) {
                        case 0: c.i32(n); c.op(I32_SHL); break;
                        case 1: if (n == 32) { c.op(DROP); c.i32(0); } else { c.i32(n); c.op(I32_SHR_U); } break;
                        case 2: c.i32(n == 32 ? 31 : n); c.op(I32_SHR_S); break;
                        default: c.i32(n); c.op(I32_ROTR); break;
                    }
                }
                c.set(T_B);
                off = Lc(T_B);
            }
        }
        c.get(L_R0 + rn);
        push(off);
        c.op(u ? I32_ADD : I32_SUB);
        c.set(T_A);
        const uint32_t ea = p ? T_A : L_R0 + rn;
        const bool jumps = l && rd == 15;
        c.get(ea);
        if (byte) {
            c.i32(kMemSize - 1);
            c.op(I32_GT_U);
        } else {   // unaligned or outside: rotr(ea, 2) >= kMemSize / 4
            c.i32(2);
            c.op(I32_ROTR);
            c.i32(kMemSize >> 2);
            c.op(I32_GE_U);
        }
        if_();
        rest(pc);
        else_();
        c.get(ea);
        if (l) {
            c.mem(byte ? I32_LOAD8_U : I32_LOAD, byte ? 0 : 2, MEM_);
            if (jumps) c.set(L_PC);
            else set_reg(rd);
        } else {
            c.get(L_R0 + rd);
            c.mem(byte ? I32_STORE8 : I32_STORE, byte ? 0 : 2, MEM_);
        }
        if (w || !p) {
            c.get(T_A);
            set_reg(rn);
        }
        if (jumps) {
            c.get(L_PC);
            c.i32(~1u);
            c.op(I32_AND);
            c.set(L_PC);
            br(d_loop());
        }
        end_();
    }

    // LDR rd, [pc, #imm]: a constant when the word is in the (read-only) code, else an absolute load.
    void lit(uint32_t pc, uint32_t insn) {
        const bool u = insn & (1u << 23), byte = insn & (1u << 22);
        const unsigned rd = (insn >> 12) & 15;
        const uint32_t off = insn & 0xFFF;
        const uint32_t addr = u ? pc + 8 + off : pc + 8 - off;
        if (!byte && !(addr & 3) && addr >= cpu_.code_lo() && addr + 4 <= cpu_.code_hi()) {
            uint32_t v;
            std::memcpy(&v, cpu_.mem + addr, 4);
            c_.i32(v);
            set_reg(rd);
            return;
        }
        const bool ok = byte ? addr < kMemSize : (!(addr & 3) && addr <= kMemSize - 4);
        if (!ok) {
            rest(pc);
            return;
        }
        c_.i32(0);
        c_.mem(byte ? I32_LOAD8_U : I32_LOAD, byte ? 0 : 2, MEM_ + addr);
        set_reg(rd);
    }

    void ldm(uint32_t pc, uint32_t insn) {
        Code& c = c_;
        const bool p = insn & (1u << 24), u = insn & (1u << 23), w = insn & (1u << 21), l = insn & (1u << 20);
        const unsigned rn = (insn >> 16) & 15;
        const uint32_t list = insn & 0xFFFF, n = uint32_t(__builtin_popcount(list));
        const bool jumps = l && (list & 0x8000);
        c.get(L_R0 + rn);
        if (u) {
            if (p) {
                c.i32(4);
                c.op(I32_ADD);
            }
        } else {
            c.i32(4 * n - (p ? 0 : 4));
            c.op(I32_SUB);
        }
        c.set(T_A);
        if (w) {
            c.get(L_R0 + rn);
            c.i32(4 * n);
            c.op(u ? I32_ADD : I32_SUB);
            c.set(T_N);
        }
        c.get(T_A);
        c.i32(kMemSize - 4 * n);
        c.op(I32_GT_U);
        if_();
        rest(pc);
        else_();
        uint32_t k = 0;
        for (unsigned i = 0; i < 16; ++i) {
            if (!(list & (1u << i))) continue;
            c.get(T_A);
            if (l) {
                c.mem(I32_LOAD, 2, MEM_ + 4 * k);
                c.set(i == 15 ? L_PC : L_R0 + i);
            } else {
                c.get(L_R0 + i);
                c.mem(I32_STORE, 2, MEM_ + 4 * k);
            }
            ++k;
        }
        if (w) {
            c.get(T_N);
            set_reg(rn);
        }
        if (jumps) {
            c.get(L_PC);
            c.i32(~1u);
            c.op(I32_AND);
            c.set(L_PC);
            br(d_loop());
        }
        end_();
    }

    // ---- natives ---------------------------------------------------------------------------
    void native_call(int index, uint32_t pc) {
        c_.i32(uint32_t(index));
        c_.set(T_A);
        c_.i32(pc);
        c_.set(T_B);
        br(d_native());
    }
    // The engine's divide wrapper (natives.cpp sdiv): the same stack words, r0 = r1 / r0,
    // r1 = r1 % r0, lr = pc + 8; a bad stack or a zero divisor as natives.cpp does.
    void sdiv(int index, uint32_t pc) {
        Code& c = c_;
        c.get(L_R0 + 13);
        c.i32(48);
        c.op(I32_SUB);
        c.tee(T_A);
        c.i32(kMemSize - 48);
        c.op(I32_GT_U);
        if_();
        native_call(index, pc);
        end_();
        for (uint32_t i = 0; i < 11; ++i) {
            c.get(T_A);
            c.get(L_R0 + 2 + i);
            c.mem(I32_STORE, 2, MEM_ + 4 * i);
        }
        c.get(T_A);
        c.get(L_R0 + 14);
        c.mem(I32_STORE, 2, MEM_ + 44);
        c.get(L_R0 + 0);
        c.op(I32_EQZ);
        if_();   // division by zero: the ARM core raises the engine's error
        c.get(T_A);
        set_reg(13);
        c.i32(pc + 8);
        set_reg(14);
        jump(pc + 12);
        end_();
        c.get(L_R0 + 0);
        c.i32(~0u);
        c.op(I32_EQ);
        if_();   // i32.div_s traps on INT_MIN / -1
        c.i32(0);
        c.get(L_R0 + 1);
        c.op(I32_SUB);
        c.set(T_B);
        c.i32(0);
        c.set(T_C);
        else_();
        c.get(L_R0 + 1);
        c.get(L_R0 + 0);
        c.op(I32_DIV_S);
        c.set(T_B);
        c.get(L_R0 + 1);
        c.get(L_R0 + 0);
        c.op(I32_REM_S);
        c.set(T_C);
        end_();
        c.get(T_B);
        set_reg(0);
        c.get(T_C);
        set_reg(1);
        if (kn_[14]) {   // inlined at a call site: the return address is known
            const uint32_t ret = kv_[14];
            c.i32(pc + 8);
            set_reg(14);
            jump(ret);
            return;
        }
        c.get(L_R0 + 14);
        c.set(L_PC);
        c.i32(pc + 8);
        set_reg(14);
        br(d_loop());
    }

    // ---- segments --------------------------------------------------------------------------
    void head(int j) { pay(blocks_[size_t(j)].n); }
    void pay(uint32_t n) {   // a block's op count
        c_.get(L_LEFT);
        c_.i32(n);
        c_.op(I32_SUB);
        c_.set(L_LEFT);
    }
    void check(uint32_t pc) {   // stop before the block at pc when the budget is spent
        c_.get(L_LEFT);
        c_.i32(0);
        c_.op(I32_LE_S);
        if_();
        c_.i32(pc);
        c_.set(L_PC);
        br(d_exit());
        end_();
    }
    void native_body(int index, uint32_t pc) {
        if (cpu_.native(uint32_t(index)).kind == 1) sdiv(index, pc);
        else native_call(index, pc);
    }

    void body(int j) {
        const Block& b = blocks_[size_t(j)];
        forget_all();
        if (b.native >= 0) {
            native_body(b.native, b.pc);
            return;
        }
        blk_end_ = b.end;
        cur_pc_ = b.pc;
        cur_n_ = b.n;
        // Shares a later entry's code (the rest of this block is that block, same end)?
        int share = -1;
        for (uint32_t at = b.pc + 4; at < b.end && share < 0; at += 4) {
            const int m = entry(at);
            if (m > j && blocks_[size_t(m)].native < 0 && blocks_[size_t(m)].end == b.end) share = m;
        }
        // A block ending in a branch to its own start (the engine's tight loops) runs as a wasm
        // loop: the back edge is a direct branch instead of a trip through the br_table.
        const uint32_t last = b.insns.back();
        self_loop_ = share < 0 && !b.synthetic && b.kinds.back() == K_B && !(last & (1u << 24)) &&
                     b.end - 4 + 8 + uint32_t(int32_t(last << 8) >> 6) == b.pc;
        if (self_loop_) {
            c_.op(LOOP);
            c_.u8(0x40);
            ++nest_;
            self_nest_ = nest_;
        }
        uint32_t at = b.pc;
        for (size_t i = 0; i < b.insns.size(); ++i, at += 4) {
            if (share >= 0 && at == blocks_[size_t(share)].pc) {   // continue in the later entry's code
                br(d_seg(2 * share + 1));
                break;
            }
            emit(at, b.insns[i], b.kinds[i], b.need[i]);
            if (b.kinds[i] == K_SLOW || b.kinds[i] == K_SLOW_TERM) break;   // the interpreter took over
            track(at, b.insns[i], b.kinds[i]);
            if (i + 1 == b.insns.size() && b.synthetic) jump(b.end);
        }
        if (self_loop_) {
            end_();
            self_loop_ = false;
        }
    }

    Code c_;
    const Cpu& cpu_;
    const std::vector<Block>& blocks_;
    const std::vector<int>& entry_of_;
    uint32_t base_, R_, MEM_;
    int K2_ = 0, seg_ = 0, nest_ = 0;
    bool inlining_ = false;
    bool self_loop_ = false;   // the block being translated is a self-loop (see body)
    int self_nest_ = 0;        // nest_ inside its loop
    uint32_t cur_pc_ = 0, cur_n_ = 0;   // entry and op count of the block being translated
    uint32_t blk_end_ = 0;   // end of the block being translated
    bool kn_[15] = {};
    uint32_t kv_[15] = {};
};

// ------------------------------------------------------------------------------ JIT --------

class WasmJit;
WasmJit* g_jit = nullptr;

int32_t helper_rest(int32_t pc, int32_t end);
int32_t helper_native(int32_t index, int32_t pc);
int32_t helper_fail(int32_t kind, int32_t pc);
void helper_ready(int32_t win, int32_t gen, int32_t index);

class WasmJit final : public Jit {
public:
    WasmJit(Cpu& cpu, uint32_t lo, uint32_t hi)
        : cpu_(cpu), lo_(lo), hi_(hi), wins_(((hi - lo) >> kWinShift) + 1) {
        g_jit = this;
        snails_jit_js_setup(int(reinterpret_cast<intptr_t>(&helper_rest)), int(reinterpret_cast<intptr_t>(&helper_native)),
                            int(reinterpret_cast<intptr_t>(&helper_fail)), int(reinterpret_cast<intptr_t>(&helper_ready)));
    }
    ~WasmJit() override {
        flush();
        g_jit = nullptr;
    }

    int run(int64_t& budget) override {
        const uint32_t size = hi_ - lo_;
        while (budget > 0) {
            const uint32_t off = cpu_.r[15] - lo_;
            if (off >= size || (off & 3)) return int(Cpu::Exit::Leave);
            Window& win = wins_[off >> kWinShift];
            if (win.fn) {
                const int32_t used = reinterpret_cast<int32_t (*)(int32_t)>(intptr_t(win.fn))(
                    budget > INT32_MAX ? INT32_MAX : int32_t(budget));
                budget -= used;
                cpu_.retired += uint64_t(used);
                ++entries;
                if (cpu_.faulted) return int(Cpu::Exit::Fault);
                if (used) continue;
                ++misses;
                // no block for this pc in the window: interpret it (a recompile adds it)
            }
            const uint32_t n = cpu_.run_block();
            budget -= n;
            if (cpu_.faulted) return int(Cpu::Exit::Fault);
            win.heat += n;
            if (win.heat >= (win.fn ? kMissHeat : kHeat) && !win.pending && !win.dead) compile(off >> kWinShift);
        }
        return int(Cpu::Exit::Budget);
    }

    void flush() override {
        ++gen_;
        for (Window& w : wins_) {
            if (w.fn) snails_jit_js_free(w.fn);
            w = Window{};
        }
    }

    void ready(int32_t w, int32_t gen, int32_t index) {
        if (gen != gen_ || uint32_t(w) >= wins_.size()) {
            if (index) snails_jit_js_free(index);
            return;
        }
        Window& win = wins_[size_t(w)];
        win.pending = false;
        if (!index) {   // the module did not compile: leave the window to the interpreter
            win.dead = true;
            return;
        }
        if (win.fn) snails_jit_js_free(win.fn);
        win.fn = index;
        win.heat = 0;   // from now on only blocks the new function lacks count
        ++blocks_compiled;
    }

    Cpu& cpu() { return cpu_; }

private:
    struct Window {
        int32_t fn = 0;          // table index of the window's function
        uint32_t heat = 0;       // instructions interpreted since the last compile
        uint32_t compiles = 0;
        bool pending = false, dead = false;
    };

    uint32_t word(uint32_t at) const {
        uint32_t v;
        std::memcpy(&v, cpu_.mem + at, 4);
        return v;
    }
    int native_at(uint32_t pc) const {
        for (size_t i = 0; i < cpu_.native_count(); ++i)
            if (cpu_.native(uint32_t(i)).pc == pc) return int(i);
        return -1;
    }

    // The interpreter's block at pc (Cpu::compile's rule) with the flags each instruction must
    // produce: all of them at the end, fewer where a later instruction redefines them first.
    Block form(uint32_t pc) const {
        Block b;
        b.pc = pc;
        b.native = native_at(pc);
        if (b.native >= 0) {
            b.n = 1;
            b.end = pc;
            return b;
        }
        uint32_t at = pc;
        for (;;) {
            const uint32_t insn = word(at);
            b.insns.push_back(insn);
            b.kinds.push_back(classify(insn, at));
            at += 4;
            if (ends_block(insn)) break;
            if (b.insns.size() >= kMaxBlock || at >= hi_ || native_at(at) >= 0) {
                b.synthetic = true;
                break;
            }
        }
        b.end = at;
        b.n = uint32_t(b.insns.size()) + (b.synthetic ? 1 : 0);
        b.need.assign(b.insns.size(), 0);
        uint8_t live = 0xF;
        for (size_t i = b.insns.size(); i-- > 0;) {
            const FlagUse f = flag_use(b.insns[i], b.kinds[i]);
            b.need[i] = live & f.may;
            const uint8_t def = (b.insns[i] >> 28) == 0xE ? f.may : 0;
            live = uint8_t((live & ~def) | f.use);
        }
        return b;
    }

    void compile(uint32_t w) {
        Window& win = wins_[w];
        win.heat = 0;
        if (win.compiles >= kMaxCompiles) return;
        ++win.compiles;
        const uint32_t base = lo_ + (w << kWinShift);
        std::vector<int> entry_of(kWinWords, -1);
        std::vector<uint8_t> mark(kWinWords, 0);
        auto add = [&](uint32_t t) {
            const uint32_t o = t - base;
            if (o < (kWinWords << 2) && !(o & 3) && t - lo_ < hi_ - lo_) mark[o >> 2] = 1;
        };
        for (uint32_t i = 0; i < kWinWords; ++i)
            if (cpu_.has_block(base + 4 * i)) mark[i] = 1;
        // static successors of the blocks met so far
        for (uint32_t i = 0; i < kWinWords; ++i) {
            if (!cpu_.has_block(base + 4 * i)) continue;
            const Block b = form(base + 4 * i);
            if (b.native >= 0) continue;
            if (b.synthetic) {
                add(b.end);
                continue;
            }
            const uint32_t last = b.insns.back(), at = b.end - 4;
            if ((last >> 28) != 0xE) add(b.end);   // condition failed
            if (((last >> 25) & 7) == 5) {
                add(at + 8 + uint32_t(int32_t(last << 8) >> 6));
                if (last & (1u << 24)) add(b.end);   // BL: the return address
            } else if ((last & 0x0FFFFFF0u) == 0x012FFF30u || b.kinds.back() == K_DP || b.kinds.back() == K_LDST ||
                       b.kinds.back() == K_SLOW_TERM) {
                add(b.end);   // BLX, mov pc / ldr pc: calls return there
            }
        }
        std::vector<Block> blocks;
        for (uint32_t i = 0; i < kWinWords; ++i) {
            if (!mark[i]) continue;
            entry_of[i] = int(blocks.size());
            blocks.push_back(form(base + 4 * i));
        }
        if (blocks.empty()) return;
        Gen gen(cpu_, base, blocks, entry_of);
        const std::vector<uint8_t> bytes = gen.module();
        win.pending = true;
        snails_jit_js_compile(bytes.data(), int(bytes.size()), int(w), gen_);
    }

    Cpu& cpu_;
    uint32_t lo_, hi_;
    std::vector<Window> wins_;
    int32_t gen_ = 1;
};

int32_t helper_rest(int32_t pc, int32_t end) {
    Cpu& c = g_jit->cpu();
    ++g_jit->helper_calls;
    for (uint32_t at = uint32_t(pc); at != uint32_t(end) && !c.faulted; at += 4) {
        uint32_t insn;
        std::memcpy(&insn, c.mem + at, 4);
        c.interp(at, insn);
    }
    return c.faulted;
}
int32_t helper_native(int32_t index, int32_t pc) {
    Cpu& c = g_jit->cpu();
    ++g_jit->helper_calls;
    c.r[15] = uint32_t(pc);   // a native that returns false is interpreted from r[15]
    ++c.native_calls;
    if (!c.native(uint32_t(index)).fn(c)) c.call_slow();
    return c.faulted;
}
int32_t helper_fail(int32_t kind, int32_t pc) {
    g_jit->cpu().fail(kind ? "Thumb state entered (unsupported)" : "the engine stopped in its fatal error loop",
                      uint32_t(pc));
    return 1;
}
void helper_ready(int32_t win, int32_t gen, int32_t index) {
    if (g_jit) g_jit->ready(win, gen, index);
    else if (index) snails_jit_js_free(index);
}

}  // namespace

std::unique_ptr<Jit> make_jit(Cpu& cpu, uint32_t lo, uint32_t hi) {
    if (reinterpret_cast<uint8_t*>(&cpu.cpsr) != reinterpret_cast<uint8_t*>(&cpu.r[0]) + 64) return nullptr;
    if (g_jit) return nullptr;   // one at a time (the helpers find it through g_jit)
    return std::make_unique<WasmJit>(cpu, lo, hi);
}

}  // namespace snails

#endif  // __EMSCRIPTEN__
