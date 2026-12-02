// Palm OS database files: the three files the game ships as.
//
//   Snails480x320.prc         resource database (10-byte entries): the 68k extender plus the
//                             'PD02' #1190 registration/device record the engine checks.
//   SnailsCDataDB480.pdb      record database: 32 KiB records that concatenate into the ARM PE.
//   SnailsDDataDB480x320.pdb  record database: 32 KiB records that concatenate into data.zip.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace snails {

struct PalmDb {
    std::string name;
    uint32_t type = 0, creator = 0;
    bool resources = false;
    struct Entry {
        uint32_t type = 0;   // resource type (0 for records)
        uint16_t id = 0;     // resource id, or the record index
        std::vector<uint8_t> data;
    };
    std::vector<Entry> entries;

    bool parse(const uint8_t* p, size_t n, std::string& err);
    const Entry* find(uint32_t type, uint16_t id) const;
    std::vector<uint8_t> joined() const;   // all records back to back
};

constexpr uint32_t fourcc(const char (&s)[5]) {
    return (uint32_t(uint8_t(s[0])) << 24) | (uint32_t(uint8_t(s[1])) << 16) |
           (uint32_t(uint8_t(s[2])) << 8) | uint32_t(uint8_t(s[3]));
}

// The original files as the user supplies them.
struct GameFiles {
    std::vector<uint8_t> prc, cdata, ddata;
};

}  // namespace snails
