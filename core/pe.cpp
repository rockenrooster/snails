#include "pe.h"

#include <cstring>

namespace snails {
namespace {

uint16_t u16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }
uint32_t u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
void put32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

}  // namespace

bool PeImage::load(const uint8_t* file, size_t size, uint32_t load_base, std::string& err) {
    if (size < 0x100 || file[0] != 'M' || file[1] != 'Z') {
        err = "not a PE file";
        return false;
    }
    uint32_t pe = u32(file + 0x3C);
    if (pe + 24 > size || std::memcmp(file + pe, "PE\0\0", 4) != 0) {
        err = "bad PE header";
        return false;
    }
    const uint8_t* coff = file + pe + 4;
    sections = u16(coff + 2);
    uint16_t opt_size = u16(coff + 16);
    const uint8_t* opt = coff + 20;
    if (opt + opt_size > file + size) {
        err = "truncated optional header";
        return false;
    }
    entry_rva = u32(opt + 16);
    image_base = u32(opt + 28);
    size_image = u32(opt + 56);
    size_of_headers = u32(opt + 60);
    uint32_t num_dirs = u32(opt + 92);
    uint32_t reloc_rva = 0, reloc_size = 0;
    if (num_dirs > 5 && opt_size >= 96 + 6 * 8) {
        reloc_rva = u32(opt + 96 + 5 * 8);
        reloc_size = u32(opt + 96 + 5 * 8 + 4);
    }
    if (size_image == 0 || size_image > (16u << 20)) {
        err = "implausible SizeOfImage";
        return false;
    }
    bytes.assign(size_image, 0);
    uint32_t hdr = size_of_headers ? size_of_headers : 0x400;
    if (hdr > size) hdr = static_cast<uint32_t>(size);
    std::memcpy(bytes.data(), file, hdr);

    const uint8_t* sec = opt + opt_size;
    for (int i = 0; i < sections; ++i) {
        const uint8_t* s = sec + i * 40;
        if (s + 40 > file + size) {
            err = "truncated section table";
            return false;
        }
        uint32_t vsize = u32(s + 8);
        uint32_t va = u32(s + 12);
        uint32_t raw_size = u32(s + 16);
        uint32_t raw_ptr = u32(s + 20);
        const uint32_t flags = u32(s + 36);
        // IMAGE_SCN_MEM_EXECUTE without IMAGE_SCN_MEM_WRITE: code the CPU may compile.
        if ((flags & 0x20000000u) && !(flags & 0x80000000u) && !code_hi) {
            code_lo = load_base + va;
            code_hi = load_base + va + ((vsize ? vsize : raw_size) & ~3u);
        }
        uint32_t n = vsize ? (raw_size < vsize ? raw_size : vsize) : raw_size;
        if (va + n > size_image) n = size_image > va ? size_image - va : 0;
        if (raw_ptr + n > size) n = raw_ptr < size ? static_cast<uint32_t>(size) - raw_ptr : 0;
        if (n) std::memcpy(bytes.data() + va, file + raw_ptr, n);
    }

    // Relocations: only HIGHLOW (type 3) is used by the engine.
    uint32_t delta = load_base - image_base;
    if (delta && reloc_rva && reloc_size) {
        uint32_t p = reloc_rva;
        uint32_t end = reloc_rva + reloc_size;
        while (p + 8 <= end && p + 8 <= size_image) {
            uint32_t block = u32(bytes.data() + p);
            uint32_t bsize = u32(bytes.data() + p + 4);
            if (bsize < 8) break;
            for (uint32_t k = 8; k + 2 <= bsize; k += 2) {
                uint16_t e = u16(bytes.data() + p + k);
                if ((e >> 12) == 3) {
                    uint32_t at = block + (e & 0xFFF);
                    if (at + 4 <= size_image)
                        put32(bytes.data() + at, u32(bytes.data() + at) + delta);
                }
            }
            p += bsize;
        }
    }
    return true;
}

}  // namespace snails
