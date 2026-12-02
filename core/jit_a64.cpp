// AArch64 JIT (see jit.h).  Register model while JIT code runs:
//
//   w0-w14   guest r0-r14          NZCV   guest flags (identical layout and conditions)
//   x15      next guest pc         x16, x17, x24-x26, x28   scratch
//   x19      &cpu.r[0] (cpsr at +64)        x20  guest memory base
//   x21      instruction budget (signed)    x22  JitState
//   x23      code table (one host pointer per guest code word)        x27  code_lo
//
// Every host instruction used between guest flag-setting instructions is flag-neutral (no cmp,
// tst or flag-setting arithmetic) except where the guest flags are saved and rebuilt.
#include "jit.h"

#include "cpu.h"

#if defined(__aarch64__)

#include <sys/mman.h>
#include <unistd.h>

#include <cstddef>
#include <cstring>
#include <vector>

namespace snails {
namespace {

constexpr uint32_t kMaxBlock = 64;      // must match the interpreter's block rule
constexpr uint32_t kWindowShift = 19;   // the code table covers 512 KiB of guest code
constexpr size_t kCodeBytes = 32u << 20;

constexpr int TPC = 15, T0 = 16, T1 = 17, T3 = 24, T4 = 25, T5 = 26, T6 = 28;
constexpr int XREGS = 19, XMEM = 20, XBUDGET = 21, XSTATE = 22, XTABLE = 23, XLO = 27, ZR = 31;

struct JitState {
    Cpu* cpu;            // +0
    int64_t budget;      // +8
    uint64_t reason;     // +16
    void* h_interp;      // +24  uint32_t (JitState*, uint32_t pc, uint32_t insn)
    void* h_native;      // +32  uint32_t (JitState*, uint32_t index, uint32_t pc)
    void* h_fault;       // +40  uint32_t (JitState*, uint32_t addr, uint32_t pc)
    void* h_thumb;       // +48  uint32_t (JitState*, uint32_t target, uint32_t pc)
    uint32_t* regs;      // +56
    void** table;        // +64
    uint64_t code_lo;    // +72
    uint8_t* mem;        // +80
    uint64_t helpers;    // +88  count
    void* h_hang;        // +96  uint32_t (JitState*, uint32_t, uint32_t pc)
};
static_assert(offsetof(JitState, mem) == 80, "layout");

enum Reason : uint64_t { kBudget = 0, kLeave = 1, kCompile = 2, kFault = 3 };

uint32_t helper_interp(JitState* st, uint32_t pc, uint32_t insn) {
    ++st->helpers;
    st->cpu->interp(pc, insn);
    return st->cpu->faulted;
}
uint32_t helper_native(JitState* st, uint32_t index, uint32_t pc) {
    ++st->helpers;
    Cpu& c = *st->cpu;
    c.r[15] = pc;   // a native that returns false is interpreted from r[15] (call_slow)
    ++c.native_calls;
    if (!c.native(index).fn(c)) c.call_slow();
    return c.faulted;
}
uint32_t helper_fault(JitState* st, uint32_t addr, uint32_t pc) {
    st->cpu->mem_fault(addr, pc);
    return 1;
}
uint32_t helper_hang(JitState* st, uint32_t, uint32_t pc) {
    st->cpu->fail("the engine stopped in its fatal error loop", pc);
    return 1;
}
uint32_t helper_thumb(JitState* st, uint32_t, uint32_t pc) {
    st->cpu->fail("Thumb state entered (unsupported)", pc);
    return 1;
}

inline uint32_t ror32(uint32_t v, unsigned k) { return k ? (v >> k) | (v << (32 - k)) : v; }

// ------------------------------------------------------------------------- assembler ---------

struct Asm {
    uint32_t* base = nullptr;   // start of the buffer
    uint32_t* p = nullptr;      // write position
    uint32_t* end = nullptr;

    void w(uint32_t insn) { *p++ = insn; }
    uint32_t* here() const { return p; }
    static int32_t off(const uint32_t* from, const void* to) {
        return int32_t((reinterpret_cast<const uint8_t*>(to) - reinterpret_cast<const uint8_t*>(from)) / 4);
    }
    // Branches (targets may be patched later through these helpers).
    void b(const void* to) { w(0x14000000u | (uint32_t(off(p, to)) & 0x3FFFFFFu)); }
    void bl(const void* to) { w(0x94000000u | (uint32_t(off(p, to)) & 0x3FFFFFFu)); }
    void bcond(unsigned cond, const void* to) { w(0x54000000u | ((uint32_t(off(p, to)) & 0x7FFFFu) << 5) | cond); }
    void cbz(int rt, const void* to, bool x = false) {
        w((x ? 0xB4000000u : 0x34000000u) | ((uint32_t(off(p, to)) & 0x7FFFFu) << 5) | uint32_t(rt));
    }
    void cbnz(int rt, const void* to, bool x = false) {
        w((x ? 0xB5000000u : 0x35000000u) | ((uint32_t(off(p, to)) & 0x7FFFFu) << 5) | uint32_t(rt));
    }
    void tbnz(int rt, unsigned bit, const void* to) {
        w(0x37000000u | ((bit >> 5) << 31) | ((bit & 31) << 19) | ((uint32_t(off(p, to)) & 0x3FFFu) << 5) | uint32_t(rt));
    }
    static void patch(uint32_t* at, const void* to) {
        const uint32_t insn = *at;
        const int32_t o = off(at, to);
        if ((insn & 0x7C000000u) == 0x14000000u) *at = (insn & 0xFC000000u) | (uint32_t(o) & 0x3FFFFFFu);
        else if ((insn & 0x7E000000u) == 0x36000000u) *at = (insn & 0xFFF8001Fu) | ((uint32_t(o) & 0x3FFFu) << 5);
        else *at = (insn & 0xFF00001Fu) | ((uint32_t(o) & 0x7FFFFu) << 5);   // b.cond, cbz/cbnz
    }
    void br(int rn) { w(0xD61F0000u | (uint32_t(rn) << 5)); }
    void blr(int rn) { w(0xD63F0000u | (uint32_t(rn) << 5)); }
    void ret() { w(0xD65F03C0u); }

    // Data processing, 32-bit.
    void add(int rd, int rn, int rm, int sh = 0, int amt = 0, bool s = false) {
        w(0x0B000000u | (s ? 0x20000000u : 0) | (uint32_t(sh) << 22) | (uint32_t(rm) << 16) | (uint32_t(amt) << 10) | (uint32_t(rn) << 5) | uint32_t(rd));
    }
    void sub(int rd, int rn, int rm, int sh = 0, int amt = 0, bool s = false) {
        w(0x4B000000u | (s ? 0x20000000u : 0) | (uint32_t(sh) << 22) | (uint32_t(rm) << 16) | (uint32_t(amt) << 10) | (uint32_t(rn) << 5) | uint32_t(rd));
    }
    void addi(int rd, int rn, uint32_t imm12, bool s = false, bool lsl12 = false) {
        w(0x11000000u | (s ? 0x20000000u : 0) | (lsl12 ? 1u << 22 : 0) | (imm12 << 10) | (uint32_t(rn) << 5) | uint32_t(rd));
    }
    void subi(int rd, int rn, uint32_t imm12, bool s = false, bool lsl12 = false) {
        w(0x51000000u | (s ? 0x20000000u : 0) | (lsl12 ? 1u << 22 : 0) | (imm12 << 10) | (uint32_t(rn) << 5) | uint32_t(rd));
    }
    void addxi(int rd, int rn, uint32_t imm12) { w(0x91000000u | (imm12 << 10) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void subxi(int rd, int rn, uint32_t imm12) { w(0xD1000000u | (imm12 << 10) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void addx_uxtw(int rd, int rn, int rm) {   // add xd, xn, wm, uxtw
        w(0x8B204000u | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | uint32_t(rd));
    }
    // logical: opc 0 AND, 1 ORR, 2 EOR, 3 ANDS; n = invert operand (BIC/ORN/EON/BICS)
    void logic(int opc, bool n, int rd, int rn, int rm, int sh = 0, int amt = 0) {
        w((uint32_t(opc) << 29) | 0x0A000000u | (uint32_t(sh) << 22) | (n ? 1u << 21 : 0) | (uint32_t(rm) << 16) | (uint32_t(amt) << 10) | (uint32_t(rn) << 5) | uint32_t(rd));
    }
    void mov(int rd, int rm) { logic(1, false, rd, ZR, rm); }
    void movx(int rd, int rm) { w(0xAA0003E0u | (uint32_t(rm) << 16) | uint32_t(rd)); }
    void adc(int rd, int rn, int rm, bool s) { w((s ? 0x3A000000u : 0x1A000000u) | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void sbc(int rd, int rn, int rm, bool s) { w((s ? 0x7A000000u : 0x5A000000u) | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void lsli(int rd, int rn, unsigned n) { w(0x53000000u | (((32 - n) & 31) << 16) | ((31 - n) << 10) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void lsri(int rd, int rn, unsigned n) { w(0x53000000u | (n << 16) | (31u << 10) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void asri(int rd, int rn, unsigned n) { w(0x13000000u | (n << 16) | (31u << 10) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void rori(int rd, int rn, unsigned n) { w(0x13800000u | (uint32_t(rn) << 16) | (n << 10) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void ubfx(int rd, int rn, unsigned lsb, unsigned width) {
        w(0x53000000u | (lsb << 16) | ((lsb + width - 1) << 10) | (uint32_t(rn) << 5) | uint32_t(rd));
    }
    void lsrxi(int rd, int rn, unsigned n) { w(0xD340FC00u | (n << 16) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void lslv(int rd, int rn, int rm) { w(0x1AC02000u | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void lsrv(int rd, int rn, int rm) { w(0x1AC02400u | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void asrv(int rd, int rn, int rm) { w(0x1AC02800u | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void rorv(int rd, int rn, int rm) { w(0x1AC02C00u | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void madd(int rd, int rn, int rm, int ra) { w(0x1B000000u | (uint32_t(rm) << 16) | (uint32_t(ra) << 10) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void umaddl(int rd, int rn, int rm, int ra) { w(0x9BA00000u | (uint32_t(rm) << 16) | (uint32_t(ra) << 10) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void smaddl(int rd, int rn, int rm, int ra) { w(0x9B200000u | (uint32_t(rm) << 16) | (uint32_t(ra) << 10) | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void clz(int rd, int rn) { w(0x5AC01000u | (uint32_t(rn) << 5) | uint32_t(rd)); }
    void cset(int rd, unsigned cond) { w(0x1A9F07E0u | ((cond ^ 1) << 12) | uint32_t(rd)); }
    void mrs_nzcv(int rt) { w(0xD53B4200u | uint32_t(rt)); }
    void msr_nzcv(int rt) { w(0xD51B4200u | uint32_t(rt)); }
    void and_imm(int rd, int rn, uint32_t immr, uint32_t imms) {   // 32-bit bitmask immediate (N = 0)
        w(0x12000000u | (immr << 16) | (imms << 10) | (uint32_t(rn) << 5) | uint32_t(rd));
    }
    void and3(int rd, int rn) { and_imm(rd, rn, 0, 1); }          // #3
    void and_not3(int rd, int rn) { and_imm(rd, rn, 30, 29); }    // #0xFFFFFFFC
    void and_not1(int rd, int rn) { and_imm(rd, rn, 31, 30); }    // #0xFFFFFFFE
    void and1(int rd, int rn) { and_imm(rd, rn, 0, 0); }          // #1
    void andff(int rd, int rn) { and_imm(rd, rn, 0, 7); }         // #0xFF
    void movz(int rd, uint32_t imm16, unsigned hw = 0) { w(0x52800000u | (hw << 21) | (imm16 << 5) | uint32_t(rd)); }
    void movk(int rd, uint32_t imm16, unsigned hw) { w(0x72800000u | (hw << 21) | (imm16 << 5) | uint32_t(rd)); }
    void movn(int rd, uint32_t imm16) { w(0x12800000u | (imm16 << 5) | uint32_t(rd)); }
    void movx64(int rd, uint64_t v) {
        w(0xD2800000u | (uint32_t(v & 0xFFFF) << 5) | uint32_t(rd));
        for (unsigned hw = 1; hw < 4; ++hw)
            if ((v >> (16 * hw)) & 0xFFFF) w(0xF2800000u | (hw << 21) | (uint32_t((v >> (16 * hw)) & 0xFFFF) << 5) | uint32_t(rd));
    }
    void mov32(int rd, uint32_t v) {
        if ((v >> 16) == 0xFFFF) {
            movn(rd, (~v) & 0xFFFF);
        } else {
            movz(rd, v & 0xFFFF);
            if (v >> 16) movk(rd, v >> 16, 1);
        }
    }
    // Memory: [x20 + w(addr), uxtw].
    void ldr_mem(int rt, int ra) { w(0xB8604800u | (uint32_t(ra) << 16) | (uint32_t(XMEM) << 5) | uint32_t(rt)); }
    void str_mem(int rt, int ra) { w(0xB8204800u | (uint32_t(ra) << 16) | (uint32_t(XMEM) << 5) | uint32_t(rt)); }
    void ldrb_mem(int rt, int ra) { w(0x38604800u | (uint32_t(ra) << 16) | (uint32_t(XMEM) << 5) | uint32_t(rt)); }
    void strb_mem(int rt, int ra) { w(0x38204800u | (uint32_t(ra) << 16) | (uint32_t(XMEM) << 5) | uint32_t(rt)); }
    void ldrh_mem(int rt, int ra) { w(0x78604800u | (uint32_t(ra) << 16) | (uint32_t(XMEM) << 5) | uint32_t(rt)); }
    void strh_mem(int rt, int ra) { w(0x78204800u | (uint32_t(ra) << 16) | (uint32_t(XMEM) << 5) | uint32_t(rt)); }
    void ldrsb_mem(int rt, int ra) { w(0x38E04800u | (uint32_t(ra) << 16) | (uint32_t(XMEM) << 5) | uint32_t(rt)); }
    void ldrsh_mem(int rt, int ra) { w(0x78E04800u | (uint32_t(ra) << 16) | (uint32_t(XMEM) << 5) | uint32_t(rt)); }
    void ldrw(int rt, int rn, uint32_t off) { w(0xB9400000u | ((off / 4) << 10) | (uint32_t(rn) << 5) | uint32_t(rt)); }
    void strw(int rt, int rn, uint32_t off) { w(0xB9000000u | ((off / 4) << 10) | (uint32_t(rn) << 5) | uint32_t(rt)); }
    void ldrx(int rt, int rn, uint32_t off) { w(0xF9400000u | ((off / 8) << 10) | (uint32_t(rn) << 5) | uint32_t(rt)); }
    void strx(int rt, int rn, uint32_t off) { w(0xF9000000u | ((off / 8) << 10) | (uint32_t(rn) << 5) | uint32_t(rt)); }
    void ldrx_idx3(int rt, int rn, int rm) { w(0xF8607800u | (uint32_t(rm) << 16) | (uint32_t(rn) << 5) | uint32_t(rt)); }
    void stpw(int a, int b2, int rn, int off) { w(0x29000000u | ((uint32_t(off / 4) & 0x7F) << 15) | (uint32_t(b2) << 10) | (uint32_t(rn) << 5) | uint32_t(a)); }
    void ldpw(int a, int b2, int rn, int off) { w(0x29400000u | ((uint32_t(off / 4) & 0x7F) << 15) | (uint32_t(b2) << 10) | (uint32_t(rn) << 5) | uint32_t(a)); }
    void stpx_pre(int a, int b2, int rn, int off) { w(0xA9800000u | ((uint32_t(off / 8) & 0x7F) << 15) | (uint32_t(b2) << 10) | (uint32_t(rn) << 5) | uint32_t(a)); }
    void stpx(int a, int b2, int rn, int off) { w(0xA9000000u | ((uint32_t(off / 8) & 0x7F) << 15) | (uint32_t(b2) << 10) | (uint32_t(rn) << 5) | uint32_t(a)); }
    void ldpx(int a, int b2, int rn, int off) { w(0xA9400000u | ((uint32_t(off / 8) & 0x7F) << 15) | (uint32_t(b2) << 10) | (uint32_t(rn) << 5) | uint32_t(a)); }
    void ldpx_post(int a, int b2, int rn, int off) { w(0xA8C00000u | ((uint32_t(off / 8) & 0x7F) << 15) | (uint32_t(b2) << 10) | (uint32_t(rn) << 5) | uint32_t(a)); }
    void ldrw_off(int rt, int xn, uint32_t off) { ldrw(rt, xn, off); }
};

// ---------------------------------------------------------------------------- JIT -----------

class A64Jit final : public Jit {
public:
    A64Jit(Cpu& cpu, uint32_t lo, uint32_t hi) : cpu_(cpu), lo_(lo), hi_(hi) {}
    ~A64Jit() override {
        if (buf_) munmap(buf_, kCodeBytes);
    }

    bool init() {
        if (reinterpret_cast<uint8_t*>(&cpu_.cpsr) != reinterpret_cast<uint8_t*>(&cpu_.r[0]) + 64) return false;
        if (hi_ - lo_ > (1u << kWindowShift)) return false;
        void* m = mmap(nullptr, kCodeBytes, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (m == MAP_FAILED) {
            m = mmap(nullptr, kCodeBytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (m == MAP_FAILED) return false;
            toggle_ = true;
        }
        buf_ = static_cast<uint32_t*>(m);
        table_.assign(size_t(1) << (kWindowShift - 2), nullptr);
        st_.cpu = &cpu_;
        st_.h_interp = reinterpret_cast<void*>(&helper_interp);
        st_.h_native = reinterpret_cast<void*>(&helper_native);
        st_.h_fault = reinterpret_cast<void*>(&helper_fault);
        st_.h_thumb = reinterpret_cast<void*>(&helper_thumb);
        st_.h_hang = reinterpret_cast<void*>(&helper_hang);
        st_.regs = cpu_.r;
        st_.table = table_.data();
        st_.code_lo = lo_;
        st_.mem = cpu_.mem;
        writable(true);
        emit_stubs();
        writable(false);
        return true;
    }

    int run(int64_t& budget) override {
        for (;;) {
            const uint32_t pc = cpu_.r[15];
            if (pc - lo_ >= hi_ - lo_ || (pc & 3)) return int(Cpu::Exit::Leave);
            if (budget <= 0) return int(Cpu::Exit::Budget);
            void* code = table_[(pc - lo_) >> 2];
            if (!code) {
                code = compile(pc);
                if (!code) return int(Cpu::Exit::Fault);
            }
            st_.budget = budget;
            const uint64_t reason = enter_(&st_, code);
            cpu_.retired += uint64_t(budget - st_.budget);
            budget = st_.budget;
            helper_calls = st_.helpers;
            if (cpu_.faulted) return int(Cpu::Exit::Fault);
            if (reason == kBudget) return int(Cpu::Exit::Budget);
            if (reason == kLeave) return int(Cpu::Exit::Leave);
            if (reason == kFault) return int(Cpu::Exit::Fault);
            // kCompile: loop, compile the block at r15
        }
    }

    void flush() override {
        std::fill(table_.begin(), table_.end(), nullptr);
        writable(true);
        a_.p = code_start_;
        writable(false);
    }

private:
    void writable(bool on) {
        if (!toggle_) return;
        mprotect(buf_, kCodeBytes, on ? PROT_READ | PROT_WRITE : PROT_READ | PROT_EXEC);
    }

    // ------------------------------------------------------------------- shared stubs -----
    void emit_stubs() {
        a_.base = a_.p = buf_;
        a_.end = buf_ + kCodeBytes / 4 - 4096;
        Asm& a = a_;
        // spill: w0-w14 and NZCV -> cpu.r / cpu.cpsr (clobbers x16, x17)
        spill_ = a.here();
        for (int r = 0; r < 14; r += 2) a.stpw(r, r + 1, XREGS, r * 4);
        a.strw(14, XREGS, 56);
        a.mrs_nzcv(T0);
        a.ldrw(T1, XREGS, 64);
        a.and_imm(T1, T1, 0, 27);   // & 0x0FFFFFFF
        a.logic(1, false, T1, T1, T0);
        a.strw(T1, XREGS, 64);
        a.ret();
        // reload: cpu.r / cpu.cpsr -> w0-w14 and NZCV (clobbers x16)
        reload_ = a.here();
        for (int r = 0; r < 14; r += 2) a.ldpw(r, r + 1, XREGS, r * 4);
        a.ldrw(14, XREGS, 56);
        a.ldrw(T0, XREGS, 64);
        a.and_imm(T0, T0, 4, 3);    // & 0xF0000000
        a.msr_nzcv(T0);
        a.ret();
        // exits (w15 = guest pc)
        uint32_t* common = nullptr;
        uint32_t* fix_common[4];
        exit_budget_ = a.here(); a.movz(T1, kBudget); fix_common[0] = a.here(); a.b(a.here());
        exit_leave_ = a.here(); a.movz(T1, kLeave); fix_common[1] = a.here(); a.b(a.here());
        exit_compile_ = a.here(); a.movz(T1, kCompile); fix_common[2] = a.here(); a.b(a.here());
        exit_fault_ = a.here(); a.movz(T1, kFault); fix_common[3] = a.here(); a.b(a.here());
        common = a.here();
        for (uint32_t* f : fix_common) Asm::patch(f, common);
        a.strx(T1, XSTATE, 16);     // reason
        a.strw(TPC, XREGS, 60);     // guest pc
        a.bl(spill_);
        a.strx(XBUDGET, XSTATE, 8);
        a.ldrx(0, XSTATE, 16);      // return the reason
        a.ldpx(27, 28, 31, 80);
        a.ldpx(25, 26, 31, 64);
        a.ldpx(23, 24, 31, 48);
        a.ldpx(21, 22, 31, 32);
        a.ldpx(19, 20, 31, 16);
        a.ldpx_post(29, 30, 31, 112);
        a.ret();
        // dispatch: w15 = guest pc
        dispatch_ = a.here();
        a.sub(T0, TPC, XLO);
        a.lsri(T1, T0, kWindowShift);
        a.cbnz(T1, exit_leave_);
        a.and3(T1, TPC);
        a.cbnz(T1, exit_leave_);
        a.lsri(T0, T0, 2);
        a.ldrx_idx3(T1, XTABLE, T0);
        a.cbz(T1, exit_compile_, true);
        a.br(T1);
        // enter(JitState* x0, code x1) -> reason
        enter_code_ = a.here();
        a.stpx_pre(29, 30, 31, -112);
        a.stpx(19, 20, 31, 16);
        a.stpx(21, 22, 31, 32);
        a.stpx(23, 24, 31, 48);
        a.stpx(25, 26, 31, 64);
        a.stpx(27, 28, 31, 80);
        a.movx(XSTATE, 0);
        a.movx(T6, 1);
        a.ldrx(XREGS, XSTATE, 56);
        a.ldrx(XMEM, XSTATE, 80);
        a.ldrx(XBUDGET, XSTATE, 8);
        a.ldrx(XTABLE, XSTATE, 64);
        a.ldrx(XLO, XSTATE, 72);
        a.bl(reload_);
        a.br(T6);
        // Shifts by register with ARM semantics: in w16 value, w17 amount (0..255), w26 old C;
        // out w16 result, w26 carry.  Host flags clobbered (callers save guest NZCV).
        for (int t = 0; t < 4; ++t) emit_shift_sub(t);
        code_start_ = a.here();
        enter_ = reinterpret_cast<uint64_t (*)(JitState*, void*)>(enter_code_);
        flush_icache(buf_, a.here());
    }

    // in: w16 value, w17 amount (0..255), w26 old C.  out: w16 result, w26 carry (ARM rules).
    void emit_shift_sub(int type) {
        Asm& a = a_;
        shift_sub_[type] = a.here();
        uint32_t* zero = a.here();
        a.cbz(T1, a.here());                        // amount 0: value and carry unchanged
        if (type == 3) {                            // ROR: k = n & 31
            a.and_imm(T1, T1, 0, 4);
            uint32_t* k0 = a.here();
            a.cbz(T1, a.here());
            a.subi(T5, T1, 1);
            a.lsrv(T5, T0, T5);
            a.and1(T5, T5);
            a.rorv(T0, T0, T1);
            a.ret();
            Asm::patch(k0, a.here());               // n a multiple of 32: carry = bit 31
            a.lsri(T5, T0, 31);
            a.ret();
            Asm::patch(zero, a.here());
            a.ret();
            return;
        }
        a.subi(ZR, T1, 32, true);                   // cmp w17, #32
        uint32_t* ge32 = a.here();
        a.bcond(2, a.here());                       // b.hs
        if (type == 0) {                            // LSL 1..31: carry = bit(32-n)
            a.movz(T5, 32);
            a.sub(T5, T5, T1);
            a.lsrv(T5, T0, T5);
            a.and1(T5, T5);
            a.lslv(T0, T0, T1);
        } else {                                    // LSR/ASR 1..31: carry = bit(n-1)
            a.subi(T5, T1, 1);
            a.lsrv(T5, T0, T5);
            a.and1(T5, T5);
            if (type == 1) a.lsrv(T0, T0, T1);
            else a.asrv(T0, T0, T1);
        }
        a.ret();
        Asm::patch(ge32, a.here());
        if (type == 2) {                            // ASR >= 32: sign fill, carry = bit 31
            a.lsri(T5, T0, 31);
            a.asri(T0, T0, 31);
        } else {                                    // LSL/LSR >= 32: 0; carry only for exactly 32
            if (type == 0) a.and1(T5, T0);
            else a.lsri(T5, T0, 31);
            a.cset(T6, 0);                          // eq (flags still from cmp n, #32)
            a.logic(0, false, T5, T5, T6);
            a.movz(T0, 0);
        }
        a.ret();
        Asm::patch(zero, a.here());
        a.ret();
    }

    static void flush_icache(void* from, void* to) {
        __builtin___clear_cache(static_cast<char*>(from), static_cast<char*>(to));
    }

    // ------------------------------------------------------------------- translation ------
    struct Fixup {
        uint32_t* at;
        enum Kind { Budget, Fault, Slow } kind;
        uint32_t pc, insn, addr_reg;
        uint32_t* resume;   // Slow: continue here after the helper
        bool term = false;  // Slow: the instruction writes pc -> dispatch on r15 instead
    };

    // Same block rule as the interpreter (Cpu::compile/decode).
    static bool ends_block(uint32_t insn) {
        const uint32_t cond = insn >> 28;
        if (cond == 0xF) return false;
        if ((insn & 0x0FFFFFD0u) == 0x012FFF10u) return true;   // BX/BLX
        const uint32_t cls = (insn >> 25) & 7;
        if (cls == 5) return true;
        if (cls == 4) return (insn & (1u << 20)) && (insn & 0x8000);
        if (cls == 2 || cls == 3) {
            if (cls == 3 && (insn & 0x10)) return false;
            return (insn & (1u << 20)) && ((insn >> 12) & 15) == 15;
        }
        if (cls == 0 || cls == 1) {
            if (cls == 0) {
                if ((insn & 0x0FC000F0u) == 0x00000090u) return false;
                if ((insn & 0x0F8000F0u) == 0x00800090u) return false;
                if ((insn & 0x0FFF0FF0u) == 0x016F0F10u) return false;
                if ((insn & 0x0E000090u) == 0x00000090u) return false;
                if ((insn & 0x0F900000u) == 0x01000000u) return false;
            } else if ((insn & 0x0FB00000u) == 0x03200000u || (insn & 0x0F900000u) == 0x03000000u) {
                return false;
            }
            const uint32_t opc = (insn >> 21) & 15;
            const bool s = insn & (1u << 20);
            if (!s && opc >= 8 && opc <= 11) return false;
            const bool writes = opc < 8 || opc > 11;
            return writes && ((insn >> 12) & 15) == 15;
        }
        return false;
    }

    static unsigned flags_read(uint32_t insn) {   // NZCV bits (8,4,2,1) an instruction reads
        unsigned m = 0;
        switch (insn >> 28) {
            case 0x0: case 0x1: m |= 4; break;
            case 0x2: case 0x3: m |= 2; break;
            case 0x4: case 0x5: m |= 8; break;
            case 0x6: case 0x7: m |= 1; break;
            case 0x8: case 0x9: m |= 6; break;
            case 0xA: case 0xB: m |= 9; break;
            case 0xC: case 0xD: m |= 13; break;
            default: break;
        }
        return m;
    }

    uint32_t* compile(uint32_t pc) {
        if (a_.p > a_.end) flush();   // full: start over (rare)
        writable(true);
        Asm& a = a_;
        uint32_t* entry = a.here();
        std::vector<Fixup> fix;
        // Gather the block.
        std::vector<uint32_t> insns;
        int native = -1;
        for (size_t i = 0; i < cpu_.native_count(); ++i)
            if (cpu_.native(uint32_t(i)).pc == pc) native = int(i);
        bool synthetic_goto = false;
        if (native < 0) {
            uint32_t at = pc;
            for (;;) {
                uint32_t insn;
                std::memcpy(&insn, cpu_.mem + at, 4);
                insns.push_back(insn);
                at += 4;
                if (ends_block(insn)) break;
                if (insns.size() >= kMaxBlock || at >= hi_ || native_at(at)) {
                    synthetic_goto = true;
                    break;
                }
            }
        }
        const uint32_t nops = native >= 0 ? 1 : uint32_t(insns.size()) + (synthetic_goto ? 1 : 0);
        // Prologue: stop before the block when the budget is spent; then pay for it.
        a.subxi(T0, XBUDGET, 1);
        fix.push_back({a.here(), Fixup::Budget, pc, 0, 0, nullptr});
        a.tbnz(T0, 63, a.here());
        a.subxi(XBUDGET, XBUDGET, nops);
        if (native >= 0 && cpu_.native(uint32_t(native)).kind == 1) {
            emit_sdiv(uint32_t(native), pc);
        } else if (native >= 0) {
            call_helper(st_off(32), uint32_t(native), pc);
            a.ldrw(TPC, XREGS, 60);
            a.b(dispatch_);
        } else {
            // Which flags each instruction must leave exact: all, unless a later instruction in
            // the block defines all four flags before anything reads them.
            std::vector<bool> live(insns.size(), true);
            bool after_defined = false;   // walking backwards: a full definer follows with no reader between
            for (size_t i = insns.size(); i-- > 0;) {
                live[i] = !after_defined;
                const uint32_t in = insns[i];
                if (reads_flags(in)) after_defined = false;
                else if (defines_all_flags(in)) after_defined = true;
            }
            uint32_t at = pc;
            for (size_t i = 0; i < insns.size(); ++i, at += 4) {
                const bool last = i + 1 == insns.size();
                translate(insns[i], at, live[i], last && !synthetic_goto, fix);
            }
            if (synthetic_goto) {
                a.mov32(TPC, at);
                a.b(dispatch_);
            }
        }
        // Out-of-line stubs.
        for (const Fixup& f : fix) {
            Asm::patch(f.at, a.here());
            if (f.kind == Fixup::Budget) {
                a.mov32(TPC, f.pc);
                a.b(exit_budget_);
            } else if (f.kind == Fixup::Fault) {
                call_helper_reg(st_off(40), int(f.addr_reg), f.pc);   // never returns normally
                a.mov32(TPC, f.pc);
                a.b(exit_fault_);
            } else {   // Slow: the whole instruction through the interpreter, then resume
                call_helper(st_off(24), f.pc, f.insn);
                if (f.term) {
                    a.ldrw(TPC, XREGS, 60);
                    a.b(dispatch_);
                } else {
                    a.b(f.resume);
                }
            }
        }
        flush_icache(entry, a.here());
        writable(false);
        table_[(pc - lo_) >> 2] = entry;
        ++blocks_compiled;
        return entry;
    }

    // The engine's divide wrapper (push {r2-r12, lr}; bl core; pop {r2-r12, pc}) inline:
    // the same stack words, r0 = r1 / r0, r1 = r1 % r0, lr = pc + 8.  Division by zero runs the
    // ARM core (which raises the engine's fatal error), exactly like natives.cpp.
    void emit_sdiv(uint32_t native, uint32_t pc) {
        Asm& a = a_;
        a.subi(T0, 13, 48);
        a.lsri(T1, T0, 26);
        uint32_t* slow = a.here();
        a.cbnz(T1, a.here());
        a.addx_uxtw(T0, XMEM, T0);
        for (int r = 2; r < 12; r += 2) a.stpw(r, r + 1, T0, (r - 2) * 4);
        a.stpw(12, 14, T0, 40);
        uint32_t* zero = a.here();
        a.cbz(0, a.here());
        a.w(0x1AC00C00u | (0u << 16) | (1u << 5) | uint32_t(T0));               // sdiv w16, w1, w0
        a.w(0x1B008000u | (0u << 16) | (1u << 10) | (uint32_t(T0) << 5) | T1);  // msub w17, w16, w0, w1
        a.mov(0, T0);
        a.mov(1, T1);
        a.mov(TPC, 14);
        a.mov32(14, pc + 8);
        a.b(dispatch_);
        Asm::patch(zero, a.here());
        a.subi(13, 13, 48);
        a.mov32(14, pc + 8);
        a.mov32(TPC, pc + 12);
        a.b(dispatch_);
        Asm::patch(slow, a.here());
        call_helper(st_off(32), native, pc);
        a.ldrw(TPC, XREGS, 60);
        a.b(dispatch_);
    }

    bool native_at(uint32_t pc) const {
        for (size_t i = 0; i < cpu_.native_count(); ++i)
            if (cpu_.native(uint32_t(i)).pc == pc) return true;
        return false;
    }

    static constexpr uint32_t st_off(uint32_t o) { return o; }

    static bool is_logical(uint32_t opc) { return opc <= 1 || (opc >= 8 && opc <= 9) || opc >= 12; }

    static bool reads_flags(uint32_t insn) {
        if (insn >> 28 != 0xE) return true;
        const uint32_t cls = (insn >> 25) & 7;
        if (cls <= 1) {
            if (cls == 0 && (insn & 0x90) == 0x90)   // MULS & co keep C/V (read them); transfers don't
                return (insn & 0x0F0000F0u) < 0x01000000u && (insn & 0xF0) == 0x90 && (insn & (1u << 20));
            const uint32_t opc = (insn >> 21) & 15;
            if (opc == 5 || opc == 6 || opc == 7) return true;     // ADC/SBC/RSC
            if (!(insn & (1u << 25)) && !(insn & 0x10) && ((insn >> 5) & 3) == 3 && ((insn >> 7) & 31) == 0)
                return true;                                         // RRX
            if ((insn & (1u << 20)) && is_logical(opc)) return true;   // keeps V (and maybe C)
            if (cls == 0 && (insn & 0x0F900000u) == 0x01000000u) return true;   // MRS/MSR space
        }
        if (cls >= 6) return true;
        return false;
    }

    static bool defines_all_flags(uint32_t insn) {
        if (insn >> 28 != 0xE) return false;
        const uint32_t cls = (insn >> 25) & 7;
        if (cls > 1) return false;
        if (cls == 0 && (insn & 0x90) == 0x90) return false;
        if (cls == 0 && (insn & 0x0F900000u) == 0x01000000u) return false;
        if (cls == 1 && ((insn & 0x0FB00000u) == 0x03200000u || (insn & 0x0F900000u) == 0x03000000u)) return false;
        if (!(insn & (1u << 20))) return false;
        const uint32_t opc = (insn >> 21) & 15;
        if (is_logical(opc)) return false;
        if (((insn >> 12) & 15) == 15 && !(opc >= 8 && opc <= 11)) return false;   // writes pc: ends the block anyway
        return true;
    }

    // Calls a C helper (x0 = JitState, w1, w2) with the guest state spilled; on a fault exits.
    void call_helper(uint32_t state_off, uint32_t a1, uint32_t a2) {
        Asm& a = a_;
        a.bl(spill_);
        a.movx(0, XSTATE);
        a.mov32(1, a1);
        a.mov32(2, a2);
        a.ldrx(T0, XSTATE, state_off);
        a.blr(T0);
        a.mov(T3, 0);
        a.bl(reload_);
        a.cbnz(T3, fault_exit_here());
    }
    void call_helper_reg(uint32_t state_off, int reg, uint32_t a2) {
        Asm& a = a_;
        a.mov(T4, reg);   // the address register may be a guest register spill overwrites
        a.bl(spill_);
        a.movx(0, XSTATE);
        a.mov(1, T4);
        a.mov32(2, a2);
        a.ldrx(T0, XSTATE, state_off);
        a.blr(T0);
        a.bl(reload_);
    }
    // A shared "fault already recorded" exit: pc is in cpu.r[15]? No: keep w15 meaningful.
    uint32_t* fault_exit_here() { return exit_fault_; }

    // ------------------------------------------------------------- per instruction ---------

    // Guest register as a host register; r15 reads as pc + 8 (materialised in `tmp`).
    int reg(unsigned g, uint32_t pc, int tmp) {
        if (g == 15) {
            a_.mov32(tmp, pc + 8);
            return tmp;
        }
        return int(g);
    }

    void slow(uint32_t pc, uint32_t insn, bool term) {
        Asm& a = a_;
        call_helper(st_off(24), pc, insn);
        if (term) {
            a.ldrw(TPC, XREGS, 60);
            a.b(dispatch_);
        }
    }

    void translate(uint32_t insn, uint32_t pc, bool flags_live, bool last, std::vector<Fixup>& fix) {
        Asm& a = a_;
        const unsigned cond = insn >> 28;
        const bool term = ends_block(insn);
        if (cond == 0xF) return;   // NV: never executes (the interpreter's behaviour)
        // Branches handle their own condition.
        const uint32_t cls = (insn >> 25) & 7;
        if (cls == 5) {
            const int32_t off = int32_t(insn << 8) >> 6;
            const uint32_t target = pc + 8 + uint32_t(off);
            const bool link = insn & (1u << 24);
            if (target == pc && cond == 0xE && !link) {   // b . : the engine's fatal loop
                slow_fail(pc, "the engine stopped in its fatal error loop");
                return;
            }
            uint32_t* skip = nullptr;
            if (cond != 0xE) {
                skip = a.here();
                a.bcond(cond ^ 1, a.here());
            }
            if (link) a.mov32(14, pc + 4);
            jump_const(target);
            if (skip) {
                Asm::patch(skip, a.here());
                jump_const(pc + 4);
            }
            return;
        }
        uint32_t* skip = nullptr;
        if (cond != 0xE) {
            skip = a.here();
            a.bcond(cond ^ 1, a.here());
        }
        if (!emit(insn, pc, flags_live, fix)) slow(pc, insn, term);
        if (skip) Asm::patch(skip, a.here());
        if (term && cond != 0xE) jump_const(pc + 4);   // condition failed: fall through
        (void)last;
    }

    void jump_const(uint32_t target) {
        Asm& a = a_;
        void* code = (target - lo_ < hi_ - lo_) ? table_[(target - lo_) >> 2] : nullptr;
        if (code) {
            a.b(code);   // already compiled: chain directly (the target checks the budget)
        } else {
            a.mov32(TPC, target);
            a.b(dispatch_);
        }
    }

    void slow_fail(uint32_t pc, const char*) {
        // The interpreter's hang op: record a fault through interp of a never-returning branch.
        Asm& a = a_;
        a.mov32(TPC, pc);
        call_helper(st_off(96), 0, pc);
        a.b(exit_fault_);
    }

    // Native translation of one instruction (condition already handled).  Returns false to use
    // the interpreter for it.
    bool emit(uint32_t insn, uint32_t pc, bool flags_live, std::vector<Fixup>& fix) {
        const uint32_t cls = (insn >> 25) & 7;
        if (cls <= 1) {
            if ((insn & 0x0FFFFFD0u) == 0x012FFF10u) return emit_bx(insn, pc, fix);
            if (cls == 0) {
                if ((insn & 0x0FC000F0u) == 0x00000090u) return emit_mul(insn);
                if ((insn & 0x0F8000F0u) == 0x00800090u) return emit_mull(insn);
                if ((insn & 0x0FFF0FF0u) == 0x016F0F10u) return emit_clz(insn);
                if ((insn & 0x0E000090u) == 0x00000090u) return emit_half(insn, pc, fix);
                if ((insn & 0x0F900000u) == 0x01000000u) return false;
            } else if ((insn & 0x0FB00000u) == 0x03200000u || (insn & 0x0F900000u) == 0x03000000u) {
                return false;
            }
            return emit_dp(insn, pc, flags_live);
        }
        if (cls == 2 || cls == 3) {
            if (cls == 3 && (insn & 0x10)) return false;
            return emit_ldst(insn, pc, fix);
        }
        if (cls == 4) return emit_ldm(insn, pc, fix);
        return false;
    }

    bool emit_bx(uint32_t insn, uint32_t pc, std::vector<Fixup>&) {
        Asm& a = a_;
        const unsigned rm = insn & 15;
        if (rm == 15) return false;
        a.mov(TPC, int(rm));
        if (insn & 0x20) a.mov32(14, pc + 4);
        // bit 0 set: Thumb -> fault
        uint32_t* ok = a.here();
        a.w(0x36000000u | uint32_t(TPC));   // tbz w15, #0, ok (patched)
        call_helper(st_off(48), 0, pc);
        a.b(exit_fault_);
        Asm::patch(ok, a.here());
        a.b(dispatch_);
        return true;
    }

    bool emit_clz(uint32_t insn) {
        const unsigned rd = (insn >> 12) & 15, rm = insn & 15;
        if (rd == 15 || rm == 15) return false;
        a_.clz(int(rd), int(rm));
        return true;
    }

    bool emit_mul(uint32_t insn) {
        Asm& a = a_;
        const unsigned d = (insn >> 16) & 15, acc = (insn >> 12) & 15, rs = (insn >> 8) & 15, rm = insn & 15;
        const bool accum = insn & (1u << 21), s = insn & (1u << 20);
        if (d == 15 || rm == 15 || rs == 15 || (accum && acc == 15)) return false;
        a.madd(T0, int(rm), int(rs), accum ? int(acc) : ZR);
        if (s) set_nz_keep_cv(T0);
        a.mov(int(d), T0);
        return true;
    }

    bool emit_mull(uint32_t insn) {
        Asm& a = a_;
        const unsigned hi = (insn >> 16) & 15, lo = (insn >> 12) & 15, rs = (insn >> 8) & 15, rm = insn & 15;
        const bool sg = insn & (1u << 22), accum = insn & (1u << 21), s = insn & (1u << 20);
        if (hi == 15 || lo == 15 || rm == 15 || rs == 15 || hi == lo) return false;
        if (accum) {   // x16 = hi:lo
            a.mov(T0, int(lo));
            a.w(0xB3607C00u | (uint32_t(hi) << 5) | uint32_t(T0));   // bfi x16, x(hi), #32, #32
        }
        if (sg) a.smaddl(T0, int(rm), int(rs), accum ? T0 : ZR);
        else a.umaddl(T0, int(rm), int(rs), accum ? T0 : ZR);
        a.mov(int(lo), T0);
        a.lsrxi(int(hi), T0, 32);
        if (s) {   // N from bit 63, Z from the 64-bit result; C, V kept
            a.mrs_nzcv(T3);
            a.w(0xEA10021Fu);           // tst x16, x16  (ands xzr, x16, x16)
            a.mrs_nzcv(T4);
            a.and_imm(T4, T4, 2, 1);    // keep N,Z (0xC0000000)
            a.and_imm(T3, T3, 4, 1);    // keep C,V (0x30000000)
            a.logic(1, false, T4, T4, T3);
            a.msr_nzcv(T4);
        }
        return true;
    }

    // NZ from `r`, C and V kept (MULS).
    void set_nz_keep_cv(int r) {
        Asm& a = a_;
        a.mrs_nzcv(T3);
        a.logic(3, false, ZR, r, r);   // tst
        a.mrs_nzcv(T4);
        a.and_imm(T4, T4, 2, 1);       // 0xC0000000
        a.and_imm(T3, T3, 4, 1);       // 0x30000000
        a.logic(1, false, T4, T4, T3);
        a.msr_nzcv(T4);
    }

    // Data processing.
    bool emit_dp(uint32_t insn, uint32_t pc, bool flags_live) {
        Asm& a = a_;
        const unsigned opc = (insn >> 21) & 15, rn = (insn >> 16) & 15, rd = (insn >> 12) & 15;
        const bool s = insn & (1u << 20);
        if (!s && opc >= 8 && opc <= 11) return false;
        const bool logical = is_logical(opc);
        const bool writes = opc < 8 || opc > 11;
        const bool to_pc = writes && rd == 15;
        if (to_pc && s) return false;   // exception return form
        const bool need_carry = s && logical && flags_live;
        // ---- operand 2 into a register (or immediate / shifted-register form) -----------
        int b = -1;                 // host register with the full operand value
        int sh = 0, amt = 0;        // usable as a shifted-register operand of b0
        int b0 = -1;
        bool carry_known = false, carry_const = false;   // shifter carry (when need_carry)
        bool carry_in_reg = false;                        // carry computed in w26
        if (insn & (1u << 25)) {
            const unsigned rot = ((insn >> 8) & 15) * 2;
            const uint32_t imm = ror32(insn & 0xFF, rot);
            if (rot) {
                carry_known = true;
                carry_const = imm >> 31;
            }
            // arithmetic with small immediates uses the immediate forms
            if (!logical && opc != 3 && opc != 5 && opc != 6 && opc != 7 && rn != 15 && imm < 4096) {
                emit_arith_imm(opc, s, to_pc ? TPC : int(rd), int(rn), imm);
                if (to_pc) finish_pc_write();
                return true;
            }
            a.mov32(T0, imm);
            b = T0;
        } else {
            const unsigned rm = insn & 15, type = (insn >> 5) & 3;
            if (insn & 0x10) {   // shift by register
                const unsigned rs = (insn >> 8) & 15;
                const int vm = reg(rm, pc, T0);
                if (vm != T0) a.mov(T0, vm);
                const int vs = reg(rs, pc, T1);
                a.andff(T1, vs);
                {
                    // value in w16, amount in w17; old C in w26 (only used when amount == 0)
                    a.mrs_nzcv(T3);            // guest flags (the subroutine clobbers NZCV)
                    a.ubfx(T5, T3, 29, 1);
                    a.bl(shift_sub_[type]);
                    a.msr_nzcv(T3);
                    carry_in_reg = true;
                }
                b = T0;
            } else {
                unsigned n = (insn >> 7) & 31;
                const int vm = reg(rm, pc, T0);
                if (n == 0 && type == 0) {
                    b = vm;
                } else if (n == 0 && type == 3) {   // RRX
                    a.cset(T1, 2);                  // C
                    if (need_carry) {
                        a.and1(T5, vm);
                        carry_in_reg = true;
                    }
                    a.lsri(T0, vm, 1);
                    a.logic(1, false, T0, T0, T1, 0, 31);
                    b = T0;
                } else {
                    if (n == 0) n = 32;   // LSR/ASR #32
                    if (need_carry) {
                        unsigned bit = type == 0 ? 32 - n : n - 1;
                        if (n == 32) bit = 31;   // LSR/ASR #32: bit 31
                        a.ubfx(T5, vm, bit, 1);
                        carry_in_reg = true;
                    }
                    if (n == 32) {
                        if (type == 1) a.movz(T0, 0);
                        else a.asri(T0, vm, 31);
                        b = T0;
                    } else if (type == 3 && !logical) {
                        a.rori(T0, vm, n);
                        b = T0;
                    } else {
                        b0 = vm;
                        sh = int(type);
                        amt = int(n);
                    }
                }
            }
        }
        auto opnd = [&]() -> int {   // materialise a shifted operand when the op cannot take it
            if (b >= 0) return b;
            switch (sh) {
                case 0: a.lsli(T0, b0, unsigned(amt)); break;
                case 1: a.lsri(T0, b0, unsigned(amt)); break;
                case 2: a.asri(T0, b0, unsigned(amt)); break;
                default: a.rori(T0, b0, unsigned(amt)); break;
            }
            b = T0;
            return b;
        };
        const int dst = to_pc ? TPC : (writes ? int(rd) : ZR);
        const int vn = (opc == 13 || opc == 15) ? ZR : reg(rn, pc, T1);
        // ---- the operation -------------------------------------------------------------
        if (logical) {
            if (s && flags_live) a.mrs_nzcv(T3);   // old C/V
            const int src = b >= 0 ? b : b0;
            const int s2 = b >= 0 ? 0 : sh, a2 = b >= 0 ? 0 : amt;
            const int res = (dst == ZR) ? T4 : dst;
            switch (opc) {
                case 0: case 8: a.logic(0, false, res, vn, src, s2, a2); break;   // AND/TST
                case 1: case 9: a.logic(2, false, res, vn, src, s2, a2); break;   // EOR/TEQ
                case 12: a.logic(1, false, res, vn, src, s2, a2); break;          // ORR
                case 13: a.logic(1, false, res, ZR, src, s2, a2); break;          // MOV
                case 14: a.logic(0, true, res, vn, src, s2, a2); break;           // BIC
                default: a.logic(1, true, res, ZR, src, s2, a2); break;           // MVN
            }
            if (s && flags_live) {
                a.logic(3, false, ZR, res, res);   // N, Z from the result
                a.mrs_nzcv(T4);
                a.and_imm(T4, T4, 2, 1);           // N, Z
                if (carry_known) {
                    a.and_imm(T3, T3, 4, 0);       // V (0x10000000)
                    if (carry_const) a.w(0x32030000u | (uint32_t(T4) << 5) | uint32_t(T4));   // orr w25, w25, #0x20000000
                } else if (carry_in_reg) {
                    a.and_imm(T3, T3, 4, 0);       // V
                    a.logic(1, false, T4, T4, T5, 0, 29);
                } else {
                    a.and_imm(T3, T3, 4, 1);       // C, V
                }
                a.logic(1, false, T4, T4, T3);
                a.msr_nzcv(T4);
            }
        } else {
            switch (opc) {
                case 2: case 10:   // SUB/CMP
                    if (b >= 0) a.sub(dst, vn, b, 0, 0, s);
                    else a.sub(dst, vn, b0, sh, amt, s);
                    break;
                case 4: case 11:   // ADD/CMN
                    if (b >= 0) a.add(dst, vn, b, 0, 0, s);
                    else a.add(dst, vn, b0, sh, amt, s);
                    break;
                case 3:            // RSB: op2 - rn
                    a.sub(dst, opnd(), vn, 0, 0, s);
                    break;
                case 5:            // ADC
                    a.adc(dst, vn, opnd(), s);
                    break;
                case 6:            // SBC
                    a.sbc(dst, vn, opnd(), s);
                    break;
                default:           // RSC: op2 - rn - !C
                    a.sbc(dst, opnd(), vn, s);
                    break;
            }
        }
        if (to_pc) finish_pc_write();
        return true;
    }

    // add/sub with an immediate operand < 4096.
    void emit_arith_imm(unsigned opc, bool s, int dst, int rn, uint32_t imm) {
        Asm& a = a_;
        if (opc == 10 || opc == 11) dst = ZR;
        switch (opc) {
            case 2: case 10: a.subi(dst, rn, imm, s); break;
            default: a.addi(dst, rn, imm, s); break;
        }
    }

    // A data-processing result went to r15: r15 = value & ~1, then jump.
    void finish_pc_write() {
        a_.and_not1(TPC, TPC);
        a_.b(dispatch_);
    }

    // Bounds check of the address in `ra` (< 64 MiB) -> fault stub.
    void check_addr(int ra, uint32_t pc, std::vector<Fixup>& fix) {
        Asm& a = a_;
        a.lsri(T1, ra, 26);
        fix.push_back({a.here(), Fixup::Fault, pc, 0, uint32_t(ra), nullptr});
        a.cbnz(T1, a.here());
    }

    bool emit_ldst(uint32_t insn, uint32_t pc, std::vector<Fixup>& fix) {
        Asm& a = a_;
        const bool regoff = insn & (1u << 25);
        const bool p = insn & (1u << 24), u = insn & (1u << 23), byte = insn & (1u << 22);
        const bool wb = insn & (1u << 21), load = insn & (1u << 20);
        const unsigned rn = (insn >> 16) & 15, rd = (insn >> 12) & 15;
        if (!load && rd == 15) return false;      // STR pc
        if ((wb || !p) && rn == 15) return false;
        // offset
        int off = -1;
        uint32_t imm = 0;
        if (!regoff) {
            imm = insn & 0xFFF;
        } else {
            const unsigned rm = insn & 15, type = (insn >> 5) & 3;
            unsigned n = (insn >> 7) & 31;
            const int vm = reg(rm, pc, T0);
            if (n == 0 && type == 0) {
                off = vm;
            } else if (n == 0 && type == 3) {
                return false;   // RRX offset: rare
            } else {
                if (n == 0) n = 32;
                if (n == 32) {
                    if (type == 1) a.movz(T0, 0);
                    else a.asri(T0, vm, 31);
                } else {
                    switch (type) {
                        case 0: a.lsli(T0, vm, n); break;
                        case 1: a.lsri(T0, vm, n); break;
                        case 2: a.asri(T0, vm, n); break;
                        default: a.rori(T0, vm, n); break;
                    }
                }
                off = T0;
            }
        }
        const int base = reg(rn, pc, T1);
        // T5 = base +/- offset (the pre/post address), T6 = effective address
        auto apply = [&](int dst) {
            if (off < 0) {
                if (u) a.addi(dst, base, imm);
                else a.subi(dst, base, imm);
            } else {
                if (u) a.add(dst, base, off);
                else a.sub(dst, base, off);
            }
        };
        int ea;
        if (p) {
            apply(T5);
            ea = T5;
        } else {
            a.mov(T6, base);
            ea = T6;
            apply(T5);
        }
        check_addr(ea, pc, fix);
        if (!byte) {   // unaligned word accesses go to the interpreter (exact ARMv5 rules)
            a.and3(T1, ea);
            fix.push_back({a.here(), Fixup::Slow, pc, insn, 0, nullptr});
            a.cbnz(T1, a.here());
        }
        if (load) {
            const int dst = rd == 15 ? TPC : T4;
            if (byte) a.ldrb_mem(dst, ea);
            else a.ldr_mem(dst, ea);
            if (rd != 15) a.mov(int(rd), T4);
        } else {
            if (byte) a.strb_mem(int(rd), ea);
            else a.str_mem(int(rd), ea);
        }
        if (wb || !p) a.mov(int(rn), T5);
        if (!byte) {   // the slow path rejoins after the access (or dispatches for LDR pc)
            fix.back().resume = a.here();
            fix.back().term = load && rd == 15;
        }
        if (load && rd == 15) finish_pc_write();
        return true;
    }

    bool emit_half(uint32_t insn, uint32_t pc, std::vector<Fixup>& fix) {
        Asm& a = a_;
        const unsigned op = (insn >> 5) & 3;
        const bool p = insn & (1u << 24), u = insn & (1u << 23), imm = insn & (1u << 22);
        const bool wb = insn & (1u << 21), load = insn & (1u << 20);
        const unsigned rn = (insn >> 16) & 15, rd = (insn >> 12) & 15, rm = insn & 15;
        if (op == 0 || (!load && op >= 2)) return false;   // SWP, LDRD/STRD
        if (rd == 15 || rn == 15 || (!imm && rm == 15)) return false;
        const uint32_t ofs = ((insn >> 4) & 0xF0) | (insn & 0xF);
        auto apply = [&](int dst) {
            if (imm) {
                if (u) a.addi(dst, int(rn), ofs);
                else a.subi(dst, int(rn), ofs);
            } else {
                if (u) a.add(dst, int(rn), int(rm));
                else a.sub(dst, int(rn), int(rm));
            }
        };
        int ea;
        if (p) {
            apply(T5);
            ea = T5;
        } else {
            a.mov(T6, int(rn));
            ea = T6;
            apply(T5);
        }
        check_addr(ea, pc, fix);
        if (load) {
            if (op == 1) a.ldrh_mem(T4, ea);
            else if (op == 2) a.ldrsb_mem(T4, ea);
            else a.ldrsh_mem(T4, ea);
            a.mov(int(rd), T4);
        } else {
            a.strh_mem(int(rd), ea);
        }
        if (wb || !p) a.mov(int(rn), T5);
        return true;
    }

    bool emit_ldm(uint32_t insn, uint32_t pc, std::vector<Fixup>& fix) {
        Asm& a = a_;
        const bool p = insn & (1u << 24), u = insn & (1u << 23), sbit = insn & (1u << 22);
        const bool wb = insn & (1u << 21), load = insn & (1u << 20);
        const unsigned rn = (insn >> 16) & 15;
        const uint32_t list = insn & 0xFFFF;
        if (sbit || rn == 15 || list == 0) return false;
        if (!load && (list & 0x8000)) return false;
        const unsigned n = unsigned(__builtin_popcount(list));
        // start address in T5, new base in T6
        if (u) {
            if (p) a.addi(T5, int(rn), 4);
            else a.mov(T5, int(rn));
            a.addi(T6, int(rn), 4 * n);
        } else {
            a.subi(T5, int(rn), 4 * n - (p ? 0 : 4));
            a.subi(T6, int(rn), 4 * n);
        }
        check_addr(T5, pc, fix);
        a.addi(T1, T5, 4 * n - 4);
        a.lsri(T1, T1, 26);
        fix.push_back({a.here(), Fixup::Fault, pc, 0, uint32_t(T5), nullptr});
        a.cbnz(T1, a.here());
        a.addx_uxtw(T0, XMEM, T5);   // host address of the first word
        unsigned k = 0;
        for (unsigned i = 0; i < 16; ++i) {
            if (!(list & (1u << i))) continue;
            if (load) a.ldrw(i == 15 ? TPC : int(i), T0, 4 * k);
            else a.strw(int(i), T0, 4 * k);
            ++k;
        }
        if (wb) a.mov(int(rn), T6);
        if (load && (list & 0x8000)) finish_pc_write();
        return true;
    }

    Cpu& cpu_;
    uint32_t lo_, hi_;
    uint32_t* buf_ = nullptr;
    bool toggle_ = false;
    Asm a_;
    JitState st_{};
    std::vector<void*> table_;
    uint32_t *spill_ = nullptr, *reload_ = nullptr, *dispatch_ = nullptr, *enter_code_ = nullptr;
    uint32_t *exit_budget_ = nullptr, *exit_leave_ = nullptr, *exit_compile_ = nullptr, *exit_fault_ = nullptr;
    uint32_t* shift_sub_[4] = {};
    uint32_t* code_start_ = nullptr;
    uint64_t (*enter_)(JitState*, void*) = nullptr;
};

}  // namespace

std::unique_ptr<Jit> make_jit(Cpu& cpu, uint32_t lo, uint32_t hi) {
    auto j = std::make_unique<A64Jit>(cpu, lo, hi);
    if (!j->init()) return nullptr;
    return j;
}

}  // namespace snails

#elif !defined(__EMSCRIPTEN__)   // WebAssembly: jit_wasm.cpp

namespace snails {
std::unique_ptr<Jit> make_jit(Cpu&, uint32_t, uint32_t) { return nullptr; }
}  // namespace snails

#endif
