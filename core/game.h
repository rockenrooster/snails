// What a frontend (Android, desktop, web, the test CLI) drives: one engine thread calls tick()
// at 30 Hz and presents pixels(); input may arrive from any thread; audio is produced on the
// engine thread into a lock-free ring that any one consumer thread drains.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "machine.h"

namespace snails {

// Game keys as the extender numbered them for this device class (command 3 key events).
enum GameKey : int {
    kKeyUp = 1, kKeyDown = 2, kKeyLeft = 3, kKeyRight = 4, kKeySelect = 5,
    kKeyHard1 = 7, kKeyHard2 = 8, kKeyHard3 = 9, kKeyHard4 = 10,
};

class Game {
public:
    static constexpr int kWidth = 480, kHeight = 320;
    static constexpr int kSampleRate = 22050;      // mono, 16-bit
    static constexpr uint32_t kFrameMs = 33;       // the engine's frame timer interval
    static constexpr int64_t kSliceBudget = 60'000'000;   // instructions per tick for long loads

    // `saves` is what take_save() returned last session (empty on first run); `clock` seeds the
    // millisecond clock the extender derived from TimGetTicks.
    bool boot(const GameFiles& files, const std::vector<uint8_t>& saves, uint32_t clock,
              std::string& err);

    enum Pen : uint32_t { kPenDown = 1, kPenUp = 2, kPenMove = 4 };
    void pen(int x, int y, Pen kind);   // 480x320 coordinates; any thread
    void key(int key, bool down);       // GameKey; any thread

    // One tick: finishes a command in flight, delivers input, then runs one frame (clock += 33).
    // Returns true when a frame command completed.  A long command (level load) is spread over
    // ticks within `budget` instructions each.
    bool tick(int64_t budget = kSliceBudget);
    bool busy() const { return m_.state() == Machine::State::Busy; }
    bool booted() const { return booted_; }
    const uint16_t* pixels() const { return m_.framebuffer(); }

    // Audio: keep at least `want` samples queued (engine thread, between ticks).
    void make_audio(size_t want);
    size_t take_audio(int16_t* out, size_t n);   // consumer thread
    size_t audio_queued() const;

    bool quit() const { return quit_; }
    bool failed() const { return m_.state() == Machine::State::Fault; }
    const std::string& error() const { return m_.error; }

    // The engine's file table changed (it asked for a sync): write take_save() to disk.
    bool save_pending() const { return save_pending_; }
    std::vector<uint8_t> take_save();
    // App exit: command 4 (the engine may sync once more).
    void shutdown(bool by_system);

    Machine& machine() { return m_; }
    uint32_t clock() const { return clock_; }
    uint64_t frames() const { return frames_; }

    static std::vector<uint8_t> encode_saves(const std::vector<SavedFile>& files);
    static bool decode_saves(const std::vector<uint8_t>& blob, std::vector<SavedFile>& out);

private:
    struct Event {
        uint32_t arg;    // command 3 argument
        uint32_t pos;    // (y << 16) | x
    };
    bool run_command(uint32_t cmd, uint32_t arg, int64_t budget);
    void finished();

    Machine m_;
    std::mutex input_mutex_;
    std::vector<Event> input_;
    uint32_t held_keys_ = 0;      // Palm KeyCurrentState bits
    uint32_t key_bits_shared_ = 0;
    uint32_t clock_ = 0;
    uint64_t frames_ = 0;
    int stage_ = 0;               // 0 ping, 1 init, 2 running
    bool booted_ = false;
    bool frame_in_flight_ = false;
    bool quit_ = false;
    bool save_pending_ = false;

    static constexpr size_t kRing = 16384;   // samples (~0.74 s)
    std::vector<int16_t> ring_ = std::vector<int16_t>(kRing);
    std::atomic<size_t> ring_head_{0}, ring_tail_{0};   // head: next write, tail: next read
};

}  // namespace snails
