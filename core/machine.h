// The Palm side of the game: what the 68k "Firefly / PalmGOS Extender v2.0" in
// Snails480x320.prc did for the ARM engine, re-implemented natively (docs/abi.md).
//
//   * loads the engine PE (SnailsCDataDB480.pdb) and the data archive (SnailsDDataDB480x320.pdb)
//   * builds the 0x299C-byte shared `gos` block the engine runs against
//   * services the engine's call68k requests (Palm memory semaphores, file reads)
//   * keeps the engine's writable file table, which the extender stored in a 'FFFS' database:
//     settings.ini and the mission progress files live there
//   * runs engine commands (0 ping, 1 init, 2 frame, 3 input, 4 exit, 5 release, 6 reload) and
//     pulls audio from the engine's own FMOD "Palm GOS Output" driver
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "cpu.h"
#include "palm.h"

namespace snails {

namespace layout {
constexpr uint32_t kImageBase = 0x00100000;
constexpr uint32_t kGos = 0x00200000;          // the shared block (0x299C bytes used)
constexpr uint32_t kDisplayRecord = kGos + 0x3000;   // PD02 #1190, the device/registration record
constexpr uint32_t kStackBase = 0x00300000;
constexpr uint32_t kStackSize = 0x00040000;
constexpr uint32_t kCtx = 0x00400000;          // the 20-byte command block
constexpr uint32_t kEmulState = 0x00400800;
constexpr uint32_t kFb = 0x00440000;           // the 480x320 RGB565 screen (*(gos+4))
constexpr uint32_t kFbW = 480, kFbH = 320;
constexpr uint32_t kStub = 0x00500000;         // call68KFuncP: leaving the code range here = a request
constexpr uint32_t kScratch = 0x005E0000;      // read-service buffer (gos+0x298C)
constexpr uint32_t kScratchSize = 0x00010000;
constexpr uint32_t kAudioOut = 0x005F0000;     // one mixed block
constexpr uint32_t kAudioStack = 0x00610000;
constexpr uint32_t kAudioStackSize = 0x00010000;
constexpr uint32_t kReq = 0x00700000;          // display/sound request block (unused in mode 2)
constexpr uint32_t kFileArena = 0x00800000;    // saved files as the extender's DB records
constexpr uint32_t kFileArenaSize = 0x00100000;
constexpr uint32_t kHeap = 0x01800000;         // engine heap chunks
constexpr uint32_t kZipPages = 0x03800000;     // data.zip (SnailsDDataDB records, 32 KiB each)
constexpr uint32_t kExePages = 0x03C00000;     // firefly.exe (SnailsCDataDB records)

// gos fields (little-endian as the ARM reads them).
constexpr uint32_t kGosScreen = 0x04, kGosWidth = 0x08, kGosHeight = 0x0C, kGosStack = 0x24;
constexpr uint32_t kGosTicksPerSec = 0x28, kGosNow = 0x2C, kGosReq = 0x30, kGosChunks = 0x34;
constexpr uint32_t kGosMode = 0x178, kGosExeFile = 0x17C, kGosZipFile = 0x86C;
constexpr uint32_t kGosDisplayRecord = 0xF5C, kGosFiles = 0xF64;
constexpr uint32_t kGosUserName = 0x2968, kGosPixelBytes = 0x296C, kGosRowBytes = 0x2970;
constexpr uint32_t kGosDisplayFlags = 0x2974, kGosDevice = 0x2978, kGosKeys = 0x297C;
constexpr uint32_t kGosStopped = 0x2980, kGosReadSvc = 0x2984, kGosPageSvc = 0x2988;
constexpr uint32_t kGosSvcBuf = 0x298C, kGosSvcOffset = 0x2990, kGosSvcCount = 0x2994;
constexpr uint32_t kGosSvcRef = 0x2998;
constexpr uint32_t kFileSlots = 128, kFileSlotSize = 0x34;

// Engine addresses.
constexpr uint32_t kAudioDriver = 0x00114B20;   // FMOD "Palm GOS Output": (dest, frames)
constexpr uint32_t kAudioBlock = 0x800;         // samples per mix (FSOUND_Update's fixed block)
}  // namespace layout

// One file in the engine's writable file system (a record of the 'FFFS' database).
struct SavedFile {
    uint32_t slot = 0;
    std::string name;
    std::vector<uint8_t> data;
};

class Machine {
public:
    enum class State { Idle, Busy, Fault };
    // Command results the extender acts on (ctx[0] after a command).
    static constexpr uint32_t kResultQuit = 0x10001;   // the game asked to exit
    static constexpr uint32_t kResultSync = 0x10002;   // the file table changed: persist it

    Machine();

    bool load(const GameFiles& files, const std::vector<SavedFile>& saves, std::string& err);

    void begin(uint32_t cmd, uint32_t arg);
    State run(int64_t budget);   // continues the current command
    State state() const { return state_; }
    uint32_t result() const { return r32(layout::kCtx); }

    void set_clock(uint32_t ms) { w32(layout::kGos + layout::kGosNow, ms); }
    void set_keys(uint32_t bits) { w32(layout::kGos + layout::kGosKeys, bits); }
    void set_stopped(bool by_system) { w32(layout::kGos + layout::kGosStopped, by_system ? ~0u : 0u); }

    // One block of the engine's mix (22050 Hz mono), only between commands.
    bool mix(int16_t* out);
    std::vector<SavedFile> files() const;
    const uint16_t* framebuffer() const {
        return reinterpret_cast<const uint16_t*>(mem_.get() + layout::kFb);
    }

    Cpu& cpu() { return cpu_; }
    uint8_t* mem() { return mem_.get(); }
    uint32_t r32(uint32_t a) const {
        uint32_t v;
        std::memcpy(&v, mem_.get() + a, 4);
        return v;
    }
    static constexpr uint32_t kSvcRead = 0x534E5201u;   // installed at gos+0x2984
    static constexpr uint32_t kSvcPage = 0x534E5202u;   // installed at gos+0x2988
    void w32(uint32_t a, uint32_t v) { std::memcpy(mem_.get() + a, &v, 4); }

    bool reference = false;   // interpret every instruction (verification runs)
    bool natives = true;      // native C runtime helpers (natives.cpp); set before load()
    bool jit = false;         // AArch64 JIT where available; set before load()
    std::string error;
    uint64_t services = 0;
    std::map<uint32_t, uint32_t> unknown_services;   // selector -> count

private:
    void service();
    void install_file(uint32_t gos_offset, uint32_t pages_at, const std::vector<uint8_t>& bytes);

    struct Free {
        void operator()(uint8_t* p) const { std::free(p); }
    };
    std::unique_ptr<uint8_t, Free> mem_;   // calloc: untouched pages stay unbacked
    Cpu cpu_;
    uint32_t entry_ = 0;
    State state_ = State::Idle;
    std::vector<uint8_t> zip_;
};

}  // namespace snails
