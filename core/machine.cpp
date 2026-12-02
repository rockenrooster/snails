#include "machine.h"

#include <algorithm>
#include <cstdio>

#include "natives.h"
#include "pe.h"

namespace snails {
using namespace layout;

namespace {
uint32_t bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
}
constexpr uint32_t kPage = 0x8000;           // DB record size the engine's paged reader assumes
constexpr uint32_t kHeapChunks = 16;
constexpr uint32_t kHeapChunkSize = 0x00200000;
}  // namespace

Machine::Machine()
    : mem_(static_cast<uint8_t*>(std::calloc(kMemSize + 16, 1))), cpu_(mem_.get()) {}

// The extender's 0x311B: a DB opened as a paged in-memory file.  +0 page count, +4 byte count,
// +8 file reference (0: in RAM), +0xC open DB, +0x10.. page pointers, +0x380.. record handles.
void Machine::install_file(uint32_t gos_offset, uint32_t at, const std::vector<uint8_t>& bytes) {
    const uint32_t rec = kGos + gos_offset;
    const uint32_t pages = uint32_t((bytes.size() + kPage - 1) / kPage);
    std::memcpy(mem_.get() + at, bytes.data(), bytes.size());
    w32(rec + 0x00, pages);
    w32(rec + 0x04, uint32_t(bytes.size()));
    w32(rec + 0x08, 0);
    w32(rec + 0x0C, 1);
    for (uint32_t i = 0; i < pages; ++i) {
        w32(rec + 0x10 + i * 4, at + i * kPage);
        w32(rec + 0x380 + i * 4, at + i * kPage);
    }
}

bool Machine::load(const GameFiles& files, const std::vector<SavedFile>& saves, std::string& err) {
    if (!mem_) {
        err = "cannot allocate the 64 MiB guest memory";
        return false;
    }
    PalmDb prc, cdata, ddata;
    std::string e;
    if (!prc.parse(files.prc.data(), files.prc.size(), e)) {
        err = "Snails480x320.prc: " + e;
        return false;
    }
    if (!cdata.parse(files.cdata.data(), files.cdata.size(), e)) {
        err = "SnailsCDataDB480.pdb: " + e;
        return false;
    }
    if (!ddata.parse(files.ddata.data(), files.ddata.size(), e)) {
        err = "SnailsDDataDB480x320.pdb: " + e;
        return false;
    }
    const PalmDb::Entry* device = prc.find(fourcc("PD02"), 1190);
    if (!device || device->data.size() < 0x40) {
        err = "Snails480x320.prc has no PD02 #1190 record";
        return false;
    }
    const std::vector<uint8_t> exe = cdata.joined();
    zip_ = ddata.joined();
    if (zip_.size() > (kExePages - kZipPages) || exe.size() > 0x00400000 ||
        zip_.size() > 220u * kPage || exe.size() > 220u * kPage) {
        err = "the data files are larger than this build expects";
        return false;
    }
    PeImage img;
    if (!img.load(exe.data(), exe.size(), kImageBase, err)) {
        err = "SnailsCDataDB480.pdb: " + err;
        return false;
    }
    if (img.size_image > kGos - kImageBase || !img.code_hi) {
        err = "SnailsCDataDB480.pdb: unexpected engine layout";
        return false;
    }
    std::memcpy(mem_.get() + kImageBase, img.bytes.data(), img.size_image);
    entry_ = kImageBase + img.entry_rva;
    cpu_.set_code(img.code_lo, img.code_hi);
    if (natives) install_natives(cpu_);
    if (jit) cpu_.enable_jit(true);

    const uint32_t g = kGos;
    w32(kCtx + 0x10, g);
    // Screen: the validator at 0x1432A4 takes the landscape path for a 'L' record with
    // width 480 and builds {480, height, 16 bpp, 2, 960, *(gos+4)}.
    w32(g + kGosScreen, kFb);
    w32(g + kGosWidth, kFbW);
    w32(g + kGosHeight, kFbH);
    w32(g + kGosStack, kStackBase + kStackSize - 0x100);   // below the entry frame
    w32(g + kGosTicksPerSec, 100);
    w32(g + kGosReq, kReq);
    // Heap: 16-byte records from gos+0x3C {base, committed, size}, all 68k (big-endian) longs.
    w32(g + kGosChunks, bswap32(kHeapChunks));
    for (uint32_t i = 0; i < kHeapChunks; ++i) {
        const uint32_t base = kHeap + i * kHeapChunkSize;
        w32(g + 0x3C + i * 16, bswap32(base));
        w32(g + 0x40 + i * 16, bswap32(1));
        w32(g + 0x44 + i * 16, bswap32(kHeapChunkSize));
    }
    // Mode 2: one command-2 call drains all queued messages and runs every due timer, and the
    // engine brackets storage writes with MemSemaphoreReserve/Release itself.
    w32(g + kGosMode, 2);
    install_file(kGosExeFile, kExePages, exe);    // "firefly.exe"
    install_file(kGosZipFile, kZipPages, zip_);   // "data.zip"
    std::memcpy(mem_.get() + kDisplayRecord, device->data.data(),
                std::min<size_t>(device->data.size(), 0x400));
    w32(g + kGosDisplayRecord, kDisplayRecord);
    w32(g + kGosPixelBytes, 2);
    w32(g + kGosRowBytes, 0x280);   // the extender's value for every non-'6' device
    w32(g + kGosDisplayFlags, 1);
    std::memcpy(mem_.get() + g + kGosDevice, "D051", 4);   // stored as the 68k wrote it
    w32(g + kGosReadSvc, kSvcRead);
    w32(g + kGosPageSvc, kSvcPage);
    w32(g + kGosSvcBuf, kScratch);

    // Saved files: the extender's 0x3919 puts every FFFS record in its slot (name, record
    // pointer); the engine's init (0x101AA8) allocates and copies the data itself.
    uint32_t pos = 0;
    for (const SavedFile& f : saves) {
        if (f.slot >= kFileSlots || f.name.empty() || f.name.size() > 31) continue;
        const uint32_t need = (0x24 + uint32_t(f.data.size()) + 3u) & ~3u;
        if (f.data.size() > kFileArenaSize || pos + need > kFileArenaSize) break;
        const uint32_t rec = kFileArena + pos;
        std::memset(mem_.get() + rec, 0, 0x20);
        std::memcpy(mem_.get() + rec, f.name.data(), f.name.size());
        w32(rec + 0x20, bswap32(uint32_t(f.data.size())));
        if (!f.data.empty()) std::memcpy(mem_.get() + rec + 0x24, f.data.data(), f.data.size());
        const uint32_t slot = g + kGosFiles + f.slot * kFileSlotSize;
        std::memcpy(mem_.get() + slot, mem_.get() + rec, 0x20);
        w32(slot + 0x20, 0);
        w32(slot + 0x24, 0);
        w32(slot + 0x28, rec);
        w32(slot + 0x2C, 0);
        w32(slot + 0x30, 0);
        pos += need;
    }
    state_ = State::Idle;
    return true;
}

std::vector<SavedFile> Machine::files() const {
    std::vector<SavedFile> out;
    for (uint32_t i = 0; i < kFileSlots; ++i) {
        const uint32_t slot = kGos + kGosFiles + i * kFileSlotSize;
        const uint8_t* p = mem_.get() + slot;
        if (!p[0]) continue;
        SavedFile f;
        f.slot = i;
        f.name.assign(reinterpret_cast<const char*>(p), ::strnlen(reinterpret_cast<const char*>(p), 31));
        const uint32_t size = r32(slot + 0x20), data = r32(slot + 0x2C);
        if (size && data && data < kMemSize && size <= kMemSize - data)
            f.data.assign(mem_.get() + data, mem_.get() + data + size);
        out.push_back(std::move(f));
    }
    return out;
}

void Machine::begin(uint32_t cmd, uint32_t arg) {
    w32(kCtx + 0, cmd);
    w32(kCtx + 4, arg);
    std::memset(cpu_.r, 0, sizeof(cpu_.r));
    cpu_.r[0] = kEmulState;
    cpu_.r[1] = kCtx;
    cpu_.r[2] = kStub;
    cpu_.r[13] = kStackBase + kStackSize - 16;
    cpu_.r[14] = 0;   // returning to 0 ends the command
    cpu_.r[15] = entry_;
    cpu_.cpsr = (cpu_.cpsr & 0xF0000000u) | 0x13;
    state_ = State::Busy;
}

Machine::State Machine::run(int64_t budget) {
    if (state_ != State::Busy) return state_;
    while (budget > 0) {
        const Cpu::Exit e = reference ? cpu_.step(budget) : cpu_.run(budget);
        if (e == Cpu::Exit::Fault) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), " (pc 0x%06X)", cpu_.fault_pc);
            error = cpu_.fault_what + buf;
            state_ = State::Fault;
            return state_;
        }
        if (e == Cpu::Exit::Budget) return state_;
        const uint32_t pc = cpu_.r[15];
        if (pc == 0) {
            state_ = State::Idle;
            return state_;
        }
        if (pc == kStub) {
            service();
            continue;
        }
        char buf[96];
        std::snprintf(buf, sizeof(buf), "execution left the engine code: pc 0x%08X lr 0x%08X", pc,
                      cpu_.r[14]);
        error = buf;
        state_ = State::Fault;
        return state_;
    }
    return state_;
}

// call68KFuncP(emulState, trapOrFunction, args, argBytes): r1 is a Palm trap index
// (sysTrapBase-relative) or one of the extender routines the host installed in gos.
void Machine::service() {
    ++services;
    const uint32_t sel = cpu_.r[1];
    uint32_t ret = 0;
    switch (sel) {
        case 0x03C:   // MemSemaphoreReserve(writeAccess)
        case 0x03D:   // MemSemaphoreRelease(writeAccess)
            break;
        case kSvcRead:
        case 0x21C: {   // read `count` bytes at `offset` of file `ref` into gos+0x298C
            const uint32_t offset = bswap32(r32(kGos + kGosSvcOffset));
            const uint32_t count = std::min(bswap32(r32(kGos + kGosSvcCount)), kScratchSize);
            const uint32_t ref = r32(kGos + kGosSvcRef);
            std::memset(mem_.get() + kScratch, 0, kScratchSize);
            if ((ref == 0 || ref == 1) && offset < zip_.size())
                std::memcpy(mem_.get() + kScratch, zip_.data() + offset,
                            std::min<size_t>(count, zip_.size() - offset));
            w32(kGos + kGosSvcBuf, kScratch);
            ++unknown_services[sel];   // never expected with the files paged in; counted
            break;
        }
        case kSvcPage: {   // copy from a record handle (only for unpaged records)
            const uint32_t offset = bswap32(r32(kGos + kGosSvcOffset));
            const uint32_t count = std::min(bswap32(r32(kGos + kGosSvcCount)), kScratchSize);
            const uint32_t handle = r32(kGos + kGosSvcRef);
            std::memset(mem_.get() + kScratch, 0, kScratchSize);
            if (handle < kMemSize && offset < kMemSize - handle &&
                count <= kMemSize - handle - offset)
                std::memcpy(mem_.get() + kScratch, mem_.get() + handle + offset, count);
            w32(kGos + kGosSvcBuf, kScratch);
            ++unknown_services[sel];
            break;
        }
        default:
            ++unknown_services[sel];
            break;
    }
    cpu_.r[0] = ret;
    cpu_.r[15] = cpu_.r[14];
}

bool Machine::mix(int16_t* out) {
    if (state_ != State::Idle) return false;
    const uint32_t saved_r[16] = {cpu_.r[0], cpu_.r[1], cpu_.r[2],  cpu_.r[3],  cpu_.r[4],  cpu_.r[5],
                                  cpu_.r[6], cpu_.r[7], cpu_.r[8],  cpu_.r[9],  cpu_.r[10], cpu_.r[11],
                                  cpu_.r[12], cpu_.r[13], cpu_.r[14], cpu_.r[15]};
    const uint32_t saved_cpsr = cpu_.cpsr;
    cpu_.r[0] = kAudioOut;
    cpu_.r[1] = kAudioBlock;
    cpu_.r[13] = kAudioStack + kAudioStackSize - 0x100;
    cpu_.r[14] = 0;
    cpu_.r[15] = kAudioDriver;
    state_ = State::Busy;
    const State s = run(8'000'000);
    if (s == State::Busy) {
        error = "the audio driver did not return";
        state_ = State::Fault;
    }
    std::memcpy(cpu_.r, saved_r, sizeof(saved_r));
    cpu_.cpsr = saved_cpsr;
    if (state_ != State::Idle) return false;
    std::memcpy(out, mem_.get() + kAudioOut, kAudioBlock * 2);
    return true;
}

}  // namespace snails
