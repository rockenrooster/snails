// Minimal PE/COFF loader: enough for the Snails engine (a Windows-CE ARM
// executable linked at 0x100000 with HIGHLOW relocations and no imports).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace snails {

struct PeImage {
    std::vector<uint8_t> bytes;      // SizeOfImage bytes, sections at RVAs
    uint32_t image_base = 0;
    uint32_t entry_rva = 0;
    uint32_t size_image = 0;
    uint32_t size_of_headers = 0;
    int sections = 0;
    uint32_t code_lo = 0, code_hi = 0;   // the executable section, as virtual addresses

    // Loads `file` at `load_base`, applying HIGHLOW relocations for the delta.
    bool load(const uint8_t* file, size_t size, uint32_t load_base, std::string& err);
};

}  // namespace snails
