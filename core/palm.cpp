#include "palm.h"

#include <algorithm>
#include <cstring>

namespace snails {
namespace {
uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
uint16_t be16(const uint8_t* p) { return uint16_t((p[0] << 8) | p[1]); }
}  // namespace

bool PalmDb::parse(const uint8_t* p, size_t n, std::string& err) {
    entries.clear();
    if (n < 78) {
        err = "not a Palm database (too short)";
        return false;
    }
    name.assign(reinterpret_cast<const char*>(p), ::strnlen(reinterpret_cast<const char*>(p), 32));
    resources = (be16(p + 32) & 0x0001) != 0;   // dmHdrAttrResDB
    type = be32(p + 60);
    creator = be32(p + 64);
    const uint32_t count = be16(p + 76);
    const size_t entry = resources ? 10 : 8;
    if (78 + count * entry > n) {
        err = "Palm database entry table is truncated";
        return false;
    }
    struct Raw {
        uint32_t type;
        uint16_t id;
        uint32_t offset;
    };
    std::vector<Raw> raw(count);
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t* e = p + 78 + i * entry;
        raw[i] = resources ? Raw{be32(e), be16(e + 4), be32(e + 6)} : Raw{0, uint16_t(i), be32(e)};
        if (raw[i].offset > n) {
            err = "Palm database entry points past the end of the file";
            return false;
        }
    }
    // An entry runs to the next entry's data (in file order) or to the end of the file.
    std::vector<uint32_t> order(count);
    for (uint32_t i = 0; i < count; ++i) order[i] = i;
    std::sort(order.begin(), order.end(),
              [&](uint32_t a, uint32_t b) { return raw[a].offset < raw[b].offset; });
    entries.resize(count);
    for (uint32_t k = 0; k < count; ++k) {
        const Raw& r = raw[order[k]];
        const size_t end = k + 1 < count ? raw[order[k + 1]].offset : n;
        Entry& e = entries[order[k]];
        e.type = r.type;
        e.id = r.id;
        e.data.assign(p + r.offset, p + end);
    }
    return true;
}

const PalmDb::Entry* PalmDb::find(uint32_t t, uint16_t id) const {
    for (const Entry& e : entries)
        if (e.type == t && e.id == id) return &e;
    return nullptr;
}

std::vector<uint8_t> PalmDb::joined() const {
    std::vector<uint8_t> out;
    for (const Entry& e : entries) out.insert(out.end(), e.data.begin(), e.data.end());
    return out;
}

}  // namespace snails
