// Native versions of the engine's hottest C runtime helpers (the ARM compiler's library linked
// at 0x146258..0x146C00).
//
// They are transliterations, not just equivalents: besides the memory a routine writes, each
// one reproduces the words its pushes leave below sp and the final values of the scratch
// registers, because the engine copies uninitialised stack words into its heap and even
// branches on them.  With that, a run with natives is bit-identical (whole 64 MiB, stack
// included) to the pure interpreter -- tools/cli.cpp --memhash checks it.  Cases left to the
// ARM code (overlapping copies, division by zero) return false or continue in ARM.
//
// Profile of 850 level frames before this: the signed divide was 36% of all instructions,
// memcpy's unaligned loops 7%, strncpy's zero padding 1.5%.
#include "natives.h"

#include <cstdlib>
#include <cstring>

namespace snails {
namespace {

inline bool span_ok(uint32_t a, uint32_t n) { return n <= kMemSize && a <= kMemSize - n; }
inline uint32_t rd(const Cpu& c, uint32_t a) {
    uint32_t v;
    std::memcpy(&v, c.mem + a, 4);
    return v;
}
inline void wr(Cpu& c, uint32_t a, uint32_t v) { std::memcpy(c.mem + a, &v, 4); }
inline bool overlap(uint32_t d, uint32_t s, uint32_t n) { return d != s && d < s + n && s < d + n; }
inline bool stack_ok(const Cpu& c, uint32_t bytes) {
    return c.r[13] >= bytes && c.r[13] <= kMemSize;
}

// 0x1463C0, reached through the pointer at 0x1463BC: push {r2-r12, lr}; bl 0x1463CC;
// pop {r2-r12, pc}.  r0 = divisor, r1 = dividend -> r0 = quotient (truncated toward zero),
// r1 = remainder (sign of the dividend).
bool sdiv(Cpu& c) {
    if (!stack_ok(c, 48)) return false;
    const uint32_t sp = c.r[13];
    for (int i = 0; i < 11; ++i) wr(c, sp - 48 + 4 * i, c.r[2 + i]);
    wr(c, sp - 4, c.r[14]);
    const uint32_t divisor = c.r[0], dividend = c.r[1];
    if (divisor == 0) {   // the core raises the engine's fatal error 0x4D: run it as ARM
        c.r[13] = sp - 48;
        c.r[14] = 0x1463C8;
        c.r[15] = 0x1463CC;
        return true;
    }
    const uint32_t ua = (dividend >> 31) ? 0u - dividend : dividend;
    const uint32_t ub = (divisor >> 31) ? 0u - divisor : divisor;
    uint32_t q = ua / ub, r = ua % ub;
    if ((dividend ^ divisor) >> 31) q = 0u - q;
    if (dividend >> 31) r = 0u - r;
    c.r[0] = q;
    c.r[1] = r;
    c.r[15] = c.r[14];
    c.r[14] = 0x1463C8;
    return true;
}

// The memcpy core at 0x146610 (r0 dst, r1 src, r2 count, lr = its caller), after the copy
// itself has been done: replays the register flow and the one push of the aligned path.
// `sp` is the stack pointer at the core's entry.
void memcpy_core_regs(Cpu& c, uint32_t sp, uint32_t lr_in) {
    uint32_t r0 = c.r[0], r1 = c.r[1], r2 = c.r[2], r3 = c.r[3], ip = c.r[12];
    uint32_t r4 = c.r[4], lr = lr_in;
    auto byte = [&](uint32_t a) { return uint32_t(c.mem[a]); };
    bool tail = r2 <= 3;
    if (!tail) {
        ip = r0 & 3;
        if (ip) {   // align the destination with 1..3 byte copies
            const uint32_t k = ip;
            r3 = byte(r1++);
            r2 += ip;
            if (k <= 2) ip = byte(r1++);
            ++r0;
            if (k < 2) r3 = byte(r1++);
            r2 -= 4;
            if (k <= 2) ++r0;
            if (k < 2) ++r0;
        }
        r3 = r1 & 3;
        if (r3 == 0) {   // 0x146AE8: push {r4, lr}; 32-byte blocks; pop {r4, lr}
            wr(c, sp - 8, r4);
            wr(c, sp - 4, lr);
            const uint32_t saved_r4 = r4, saved_lr = lr;
            bool more = r2 >= 32;
            r2 -= 32;
            while (more) {
                r3 = rd(c, r1 + 16), r4 = rd(c, r1 + 20), ip = rd(c, r1 + 24), lr = rd(c, r1 + 28);
                r1 += 32;
                r0 += 32;
                more = r2 >= 32;
                r2 -= 32;
            }
            ip = r2 << 28;
            if ((r2 >> 4) & 1) {
                r3 = rd(c, r1), r4 = rd(c, r1 + 4), ip = rd(c, r1 + 8), lr = rd(c, r1 + 12);
                r1 += 16;
                r0 += 16;
            }
            if ((r2 >> 3) & 1) {
                r3 = rd(c, r1), r4 = rd(c, r1 + 4);
                r1 += 8;
                r0 += 8;
            }
            r4 = saved_r4;
            lr = saved_lr;
            ip = r2 << 30;
            if ((r2 >> 2) & 1) {
                r3 = rd(c, r1);
                r1 += 4;
                r0 += 4;
            }
            if ((r2 & 3) == 0) {
                c.r[1] = r1, c.r[2] = r2, c.r[3] = r3, c.r[12] = ip, c.r[14] = lr;
                c.r[0] = r0;
                return;
            }
            tail = true;
        } else {   // unaligned source: shift-and-merge words
            const bool more0 = r2 >= 4;
            r2 -= 4;
            if (more0) {
                const uint32_t mis = r3;
                r1 -= mis;
                ip = rd(c, r1);
                const unsigned lo = 8 * mis, hi = 32 - lo;
                bool more = true;
                while (more) {
                    r3 = ip >> lo;
                    r1 += 4;
                    ip = rd(c, r1);
                    more = r2 >= 4;
                    r2 -= 4;
                    r3 |= ip << hi;
                    r0 += 4;
                }
                r1 += mis;
            }
            tail = true;
        }
    }
    if (tail) {   // 0x146B34: up to three trailing bytes
        const bool n0 = r2 & 1, n1 = (r2 >> 1) & 1;
        r2 <<= 31;
        if (n0) r2 = byte(r1++);
        if (n1) {
            r3 = byte(r1++);
            ip = byte(r1++);
        }
        r0 += (n0 ? 1 : 0) + (n1 ? 2 : 0);
    }
    c.r[0] = r0, c.r[1] = r1, c.r[2] = r2, c.r[3] = r3, c.r[12] = ip, c.r[14] = lr;
}

// 0x146258 memcpy: push {r0, lr}; bl 0x146610; pop {r0, pc}.
bool memcpy_(Cpu& c) {
    const uint32_t d = c.r[0], s = c.r[1], n = c.r[2];
    if (!span_ok(d, n) || !span_ok(s, n + 4) || overlap(d, s, n) || !stack_ok(c, 16)) return false;
    std::memcpy(c.mem + d, c.mem + s, n);
    const uint32_t sp = c.r[13], ret = c.r[14];
    wr(c, sp - 8, d);
    wr(c, sp - 4, ret);
    memcpy_core_regs(c, sp - 8, 0x146260);
    c.r[0] = d;
    c.r[15] = ret;
    return true;
}

// 0x14658C memset: push {r0, lr}; r3 = c & 0xFF; r1 = n; r2 = c * 0x01010101;
// bl 0x1466C8; pop {r0, pc}.
bool memset_(Cpu& c) {
    const uint32_t d = c.r[0], n = c.r[2];
    if (!span_ok(d, n) || !stack_ok(c, 12)) return false;
    const uint32_t sp = c.r[13], ret = c.r[14];
    wr(c, sp - 8, d);
    wr(c, sp - 4, ret);
    uint32_t r3 = c.r[1] & 0xFF, r1 = n, r2 = r3 | (r3 << 8), ip = c.r[12];
    r2 |= r2 << 16;
    std::memset(c.mem + d, int(r3), n);
    if (r1 < 4) {   // 0x1466F4
        ip = r1 << 31;
    } else {
        if (d & 3) r1 -= 4 - (d & 3);   // byte stores up to alignment
        wr(c, sp - 12, 0x1465A4);       // 0x146B58: stmdb sp!, {lr}
        r3 = r2;
        ip = r2;
        const uint32_t t = (r1 & 31) - 32;   // what the 32-byte loop leaves in r1
        r1 = t << 28;
        r1 <<= 2;
    }
    c.r[1] = r1, c.r[2] = r2, c.r[3] = r3, c.r[12] = ip;
    c.r[14] = 0x1465A4;
    c.r[0] = d;
    c.r[15] = ret;
    return true;
}

// 0x146264 strncpy(dst, src, n): word copy while no NUL, then bytes, then zero padding.
bool strncpy_(Cpu& c) {
    const uint32_t d = c.r[0], s = c.r[1], n = c.r[2];
    if (!span_ok(d, n) || !span_ok(s, n + 4) || overlap(d, s, n + 4) || !stack_ok(c, 8)) return false;
    const uint32_t sp = c.r[13];
    wr(c, sp - 8, c.r[4]);   // push {r4, lr}
    wr(c, sp - 4, c.r[14]);
    const uint32_t ret = c.r[14];
    uint32_t r1 = s, r2 = n, r3 = d, ip = d | s, lr = c.r[14];
    if (!(ip & 3)) {
        lr = 0x01010101;
        while (r2 >= 4) {
            ip = rd(c, r1);
            if (((ip - lr) & ~ip) & (lr << 7)) break;   // the word holds a NUL
            r1 += 4;
            r2 -= 4;
            wr(c, r3, ip);
            r3 += 4;
        }
    }
    if (r2 != 0) {
        for (;;) {
            ip = c.mem[r1++];
            c.mem[r3++] = uint8_t(ip);
            if (ip == 0) {
                if (r2 > 1) {
                    r1 = r2 - 1;
                    std::memset(c.mem + r3, 0, r1);
                    r3 += r1;
                    r1 = 0;
                    r2 = 0;
                }
                break;
            }
            if (--r2 == 0) break;
        }
    }
    c.r[1] = r1, c.r[2] = r2, c.r[3] = r3, c.r[12] = ip, c.r[14] = lr;
    c.r[15] = ret;
    return true;
}

inline uint32_t sub_flags(uint32_t cpsr, uint32_t a, uint32_t b) {   // flags of `cmp a, b`
    const uint32_t r = a - b;
    return (cpsr & 0x0FFFFFFFu) | (r & kFlagN) | (r == 0 ? kFlagZ : 0) | (a >= b ? kFlagC : 0) |
           ((((a ^ b) & (a ^ r)) >> 31) << 28);
}
inline uint32_t sign(uint32_t v) { return v == 0 ? 0u : (int32_t(v) < 0 ? ~0u : 1u); }

// 0x12BE48..0x12BF70, the terrain probe of the object physics update (spikes during big
// explosions are 70% this loop).  For x from r0 to clamp(cx + 7, 0, lr) step 2 and
// y from clamp(cy - 7, 0, 539) to clamp(cy + 7, 0, 539) step 2: if the terrain mask byte
// map->rows[y][x] is set, ++[sp+8], sb += sign(x - cx), sl += sign(y - cy).  r3 = cy,
// r5 = x - cx, r6 = cx + 7; [sp+0x10] holds cy for the next column.  Exits at 0x12BF74.
bool terrain_probe(Cpu& c) {
    uint32_t r0 = c.r[0], r1 = c.r[1], r2 = c.r[2], r3 = c.r[3], r5 = c.r[5];
    uint32_t sb = c.r[9], sl = c.r[10], fp = c.r[11], lr = c.r[14];
    const uint32_t r4 = c.r[4], r6 = c.r[6], sp = c.r[13];
    if (sp > kMemSize - 0x14 || r4 > kMemSize - 8) return false;
    const uint32_t map = rd(c, r4 + 4);
    for (;;) {
        r1 = int32_t(r6) <= 0 ? 0u : r6;
        if (int32_t(r1) >= int32_t(lr)) r1 = lr;
        else r1 = int32_t(r6) > 0 ? r6 : 0u;
        if (int32_t(r0) > int32_t(r1)) break;
        r2 = r3 - 7;
        lr = 539;
        r1 = int32_t(r2) <= 0 ? 0u : r2;
        if (int32_t(r1) >= int32_t(lr)) r2 = lr;
        else if (int32_t(r2) <= 0) r2 = 0;
        lr = r3 + 7;
        r3 = r2 - r3;
        for (;;) {
            fp = 539;
            r1 = int32_t(lr) <= 0 ? 0u : lr;
            if (int32_t(r1) >= int32_t(fp)) r1 = 539;
            else r1 = int32_t(lr) > 0 ? lr : 0u;
            if (int32_t(r2) > int32_t(r1)) break;
            const uint32_t slot = map + (r2 << 2) + 0x35C;
            if (slot > kMemSize - 4) return c.mem_fault(slot, 0x12BF00), true;
            const uint32_t at = rd(c, slot) + r0;
            if (at >= kMemSize) return c.mem_fault(at, 0x12BF04), true;
            r1 = c.mem[at];
            if (r1) {
                wr(c, sp + 8, rd(c, sp + 8) + 1);
                sb += sign(r5);
                r1 = sign(r3);
                sl += r1;
            }
            r2 += 2;
            r3 += 2;
        }
        fp = 0xFFFF;
        r3 = rd(c, sp + 0x10);
        r0 += 2;
        r5 += 2;
        lr = 0x3B0;
    }
    c.cpsr = sub_flags(c.cpsr, r0, r1);
    c.r[0] = r0, c.r[1] = r1, c.r[2] = r2, c.r[3] = r3, c.r[5] = r5;
    c.r[9] = sb, c.r[10] = sl, c.r[11] = fp, c.r[14] = lr;
    c.r[15] = 0x12BF74;
    return true;
}

}  // namespace

void install_natives(Cpu& cpu) {
    const char* sel = std::getenv("SNAILS_NATIVES");   // test builds: bitmask of natives to install
    const unsigned mask = sel ? unsigned(std::strtoul(sel, nullptr, 0)) : ~0u;
    if (mask & 1) cpu.add_native(0x1463C0, &sdiv, 40, 1);
    if (mask & 2) cpu.add_native(0x146258, &memcpy_, 40);
    if (mask & 8) cpu.add_native(0x14658C, &memset_, 40);
    if (mask & 16) cpu.add_native(0x146264, &strncpy_, 40);
    if (mask & 32) cpu.add_native(0x12BE48, &terrain_probe, 1000);
}

}  // namespace snails
