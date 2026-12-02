// AArch64 JIT for the engine's ARM code (Android arm64, Apple/Linux arm64).
//
// Guest r0-r14 live in host w0-w14 while JIT code runs and the guest NZCV lives in the host NZCV
// register (same bit positions and condition codes), so most ARM instructions become one or two
// host instructions.  Blocks are formed exactly like the interpreter's; instructions the JIT
// does not translate call Cpu::interp, natives are called as helpers, and every indirect jump
// goes through one lookup stub.  On other hosts make_jit() returns null and Cpu::run interprets.
#pragma once

#include <cstdint>
#include <memory>

namespace snails {

class Cpu;

class Jit {
public:
    virtual ~Jit() = default;
    // Runs like Cpu::run: until the budget is spent, PC leaves the code range, or a fault.
    virtual int run(int64_t& budget) = 0;   // returns int(Cpu::Exit)
    virtual void flush() = 0;               // natives changed: drop all code
    uint64_t blocks_compiled = 0, helper_calls = 0;
    uint64_t entries = 0, misses = 0;   // WebAssembly: window function calls, calls without a block
};

std::unique_ptr<Jit> make_jit(Cpu& cpu, uint32_t code_lo, uint32_t code_hi);

}  // namespace snails
