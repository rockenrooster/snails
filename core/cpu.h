// ARMv5TE interpreter for the Snails engine.
//
// The engine is a Windows-CE ARM PE that only uses integer ARM-state code (no Thumb, no
// coprocessors), so this is a user-mode-only core over one flat 64 MiB guest address space.
//
// Speed comes from decoding each instruction once: code inside [code_lo, code_hi) is compiled
// into basic blocks of pre-decoded ops (handlers specialised by template on opcode, operand
// shape, flag setting and condition), PC-relative literals are folded to constants, and hot
// library routines can be replaced by native functions (Cpu::add_native).  Rare encodings go
// through `interp`, the plain reference interpreter, which is also what `step` uses for
// verification runs (every instruction interpreted, no cache, no natives).
#pragma once

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "jit.h"

namespace snails {

constexpr uint32_t kMemSize = 0x04000000u;   // 64 MiB guest address space
constexpr uint32_t kFlagN = 1u << 31, kFlagZ = 1u << 30, kFlagC = 1u << 29, kFlagV = 1u << 28;

class Cpu;
struct Op;
using OpFn = void (*)(Cpu&, const Op*);

struct Op {
    OpFn fn;
    uint32_t pc;    // this instruction's address
    uint32_t imm;   // immediate, folded constant, branch target, register list or raw insn
    uint8_t rd, rn, rm, rs;
    uint8_t cond, shift, amount, flags;
};

class Cpu {
public:
    enum class Exit { Budget, Leave, Fault };

    explicit Cpu(uint8_t* mem) : mem(mem) {}
    ~Cpu();

    uint32_t r[16] = {};
    uint32_t cpsr = 0x13;   // NZCV in bits 31..28; the mode bits are not modelled
    uint8_t* const mem;

    // Instructions in [lo, hi) are compiled into blocks; leaving the range ends run() with
    // Exit::Leave (the host's call68k stub and the return-to-0 sentinel both live outside it).
    void set_code(uint32_t lo, uint32_t hi);
    // Runs until the budget (instructions) is spent, the PC leaves the code range, or a fault.
    Exit run(int64_t& budget);
    // Reference mode: one instruction at a time through `interp`; no blocks, no natives.
    Exit step(int64_t& budget);
    // Uses the JIT for run() where the host has one (AArch64, WebAssembly); false if unavailable.
    bool enable_jit(bool on);
    Jit* jit() { return jit_.get(); }
    // For JITs that interpret what they have not compiled: runs the interpreter's block at r[15]
    // (inside the code range, word aligned) and returns its op count (added to `retired`).
    uint32_t run_block();
    bool has_block(uint32_t pc) const;   // the interpreter has compiled a block starting at pc
    uint32_t code_lo() const { return lo_; }
    uint32_t code_hi() const { return hi_; }

    // A native replacement for the routine at `pc`: it must leave memory, the return registers
    // and the callee-saved registers exactly as the ARM routine does and set r15 (normally to
    // lr).  Returning false runs the ARM routine instead (by interpretation, via call_slow).
    using Native = bool (*)(Cpu&);
    // `kind` lets a JIT inline a native it knows (1: the 0x1463C0 signed-divide wrapper).
    void add_native(uint32_t pc, Native fn, uint32_t cost, uint32_t kind = 0);
    void clear_natives();

    bool faulted = false;
    std::string fault_what;
    uint32_t fault_pc = 0;
    uint64_t retired = 0;   // ARM instructions executed (natives count as their cost)
    uint64_t* profile = nullptr;   // SNAILS_PROFILE builds: per code word, instructions run
    uint64_t native_calls = 0;

    void fail(const std::string& what, uint32_t pc);

    // Guest memory access.  Out-of-range accesses fault (the sandbox is the whole space).
    uint32_t ld32(uint32_t a, uint32_t pc) {
        if (a > kMemSize - 4) return mem_fault(a, pc);
        uint32_t v;
        std::memcpy(&v, mem + (a & ~3u), 4);
        if (a & 3) {   // ARMv5: an unaligned LDR rotates the aligned word
            const unsigned k = (a & 3) * 8;
            v = (v >> k) | (v << (32 - k));
        }
        return v;
    }
    uint32_t ld16(uint32_t a, uint32_t pc) {
        if (a > kMemSize - 2) return mem_fault(a, pc);
        uint16_t v;
        std::memcpy(&v, mem + a, 2);
        return v;
    }
    uint32_t ld8(uint32_t a, uint32_t pc) {
        if (a >= kMemSize) return mem_fault(a, pc);
        return mem[a];
    }
    void st32(uint32_t a, uint32_t v, uint32_t pc) {
        if (a > kMemSize - 4) { mem_fault(a, pc); return; }
        std::memcpy(mem + (a & ~3u), &v, 4);
    }
    void st16(uint32_t a, uint32_t v, uint32_t pc) {
        if (a > kMemSize - 2) { mem_fault(a, pc); return; }
        const uint16_t h = static_cast<uint16_t>(v);
        std::memcpy(mem + a, &h, 2);
    }
    void st8(uint32_t a, uint32_t v, uint32_t pc) {
        if (a >= kMemSize) { mem_fault(a, pc); return; }
        mem[a] = static_cast<uint8_t>(v);
    }

    // The reference semantics of one instruction at `pc` (PC reads as pc+8); sets r[15].
    void interp(uint32_t pc, uint32_t insn);
    // Interprets the routine at r[15] until it returns to the current lr with sp restored.
    void call_slow();
    uint32_t mem_fault(uint32_t a, uint32_t pc);   // records the fault, returns 0

private:
    uint32_t exec_block(uint32_t off);
    uint32_t compile(uint32_t pc);
    bool decode(uint32_t pc, uint32_t insn, Op& o);
    int native_at(uint32_t pc) const;

    uint32_t lo_ = 0, hi_ = 0;
    std::vector<uint32_t> map_;   // per code word: (first op << 8) | op count, or kNone
    std::vector<Op> ops_;
    struct NativeRec {
        uint32_t pc;
        Native fn;
        uint32_t cost;
        uint32_t kind;
    };
    std::vector<NativeRec> natives_;

public:
    // Used by the native trampoline op and the JIT.
    const NativeRec& native(uint32_t i) const { return natives_[i]; }
    size_t native_count() const { return natives_.size(); }

private:
    std::unique_ptr<Jit> jit_;
};

}  // namespace snails
