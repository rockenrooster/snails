#include "game.h"

#include <algorithm>

namespace snails {

namespace {
// KeyCurrentState bits the extender reported for each game key (Tungsten-class rocker).
uint32_t key_bit(int key) {
    switch (key) {
        case kKeyUp: return 0x00000002;      // keyBitPageUp
        case kKeyDown: return 0x00000004;    // keyBitPageDown
        case kKeyLeft: return 0x00040000;    // rocker left
        case kKeyRight: return 0x00080000;   // rocker right
        case kKeySelect: return 0x00100000;  // rocker centre
        case kKeyHard1: return 0x00000008;
        case kKeyHard2: return 0x00000010;
        case kKeyHard3: return 0x00000020;
        case kKeyHard4: return 0x00000040;
        default: return 0;
    }
}
void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(uint8_t(x >> (8 * i)));
}
bool get32(const std::vector<uint8_t>& v, size_t& at, uint32_t& x) {
    if (at + 4 > v.size()) return false;
    x = uint32_t(v[at]) | (uint32_t(v[at + 1]) << 8) | (uint32_t(v[at + 2]) << 16) |
        (uint32_t(v[at + 3]) << 24);
    at += 4;
    return true;
}
}  // namespace

bool Game::boot(const GameFiles& files, const std::vector<uint8_t>& saves, uint32_t clock,
                std::string& err) {
    std::vector<SavedFile> table;
    if (!saves.empty() && !decode_saves(saves, table)) table.clear();   // unreadable: start fresh
    if (!m_.load(files, table, err)) return false;
    clock_ = clock;
    m_.set_clock(clock_);
    stage_ = 0;
    return true;
}

void Game::pen(int x, int y, Pen kind) {
    x = std::clamp(x, 0, kWidth - 1);
    y = std::clamp(y, 0, kHeight - 1);
    const Event e{0x10000u | kind, (uint32_t(y) << 16) | uint32_t(x)};
    std::lock_guard<std::mutex> lock(input_mutex_);
    // Moves between two ticks only matter as the latest position.
    if (kind == kPenMove && !input_.empty() && input_.back().arg == (0x10000u | kPenMove)) {
        input_.back() = e;
        return;
    }
    input_.push_back(e);
}

void Game::key(int key, bool down) {
    const uint32_t bit = key_bit(key);
    if (!bit) return;
    std::lock_guard<std::mutex> lock(input_mutex_);
    const bool was = key_bits_shared_ & bit;
    if (was == down) return;   // auto-repeat: the extender latched keys the same way
    key_bits_shared_ = down ? (key_bits_shared_ | bit) : (key_bits_shared_ & ~bit);
    input_.push_back({0x20000u | (down ? 0x8000u : 0u) | uint32_t(key), 0});
}

void Game::finished() {
    const uint32_t r = m_.result();
    if (r == Machine::kResultQuit) quit_ = true;
    if (r == Machine::kResultSync) save_pending_ = true;
}

bool Game::run_command(uint32_t cmd, uint32_t arg, int64_t budget) {
    m_.begin(cmd, arg);
    if (m_.run(budget) != Machine::State::Idle) return false;
    finished();
    return true;
}

bool Game::tick(int64_t budget) {
    if (failed() || quit_) return false;
    if (busy()) {
        if (m_.run(budget) != Machine::State::Idle) return false;
        finished();
        if (frame_in_flight_) {
            frame_in_flight_ = false;
            ++frames_;
            return true;
        }
        if (stage_ < 2) ++stage_;
    }
    // Boot: ping (0), then init (1), as the extender did before its event loop.
    while (stage_ < 2) {
        if (!run_command(stage_ == 0 ? 0u : 1u, 0, budget)) return false;
        ++stage_;
    }
    if (!booted_) {   // the first frame runs on the next tick
        booted_ = true;
        return false;
    }
    // Input, in arrival order.  Each event is one short command 3.
    std::vector<Event> events;
    {
        std::lock_guard<std::mutex> lock(input_mutex_);
        events.swap(input_);
        held_keys_ = key_bits_shared_;
    }
    m_.set_keys(held_keys_);
    for (size_t i = 0; i < events.size(); ++i) {
        m_.w32(layout::kCtx + 8, events[i].pos);
        if (!run_command(3, events[i].arg, budget)) {
            // Rare: an input command outlived the slice.  Keep the rest for the next tick.
            std::lock_guard<std::mutex> lock(input_mutex_);
            input_.insert(input_.begin(), events.begin() + long(i) + 1, events.end());
            return false;
        }
        if (failed() || quit_) return false;
    }
    clock_ += kFrameMs;
    m_.set_clock(clock_);
    if (!run_command(2, 0, budget)) {
        frame_in_flight_ = busy();
        return false;
    }
    ++frames_;
    return true;
}

void Game::make_audio(size_t want) {
    want = std::min(want, kRing - layout::kAudioBlock);
    while (!busy() && !failed() && audio_queued() < want) {
        int16_t block[layout::kAudioBlock];
        if (!m_.mix(block)) return;
        size_t head = ring_head_.load(std::memory_order_relaxed);
        for (uint32_t i = 0; i < layout::kAudioBlock; ++i) ring_[(head + i) % kRing] = block[i];
        ring_head_.store(head + layout::kAudioBlock, std::memory_order_release);
    }
}

size_t Game::audio_queued() const {
    return ring_head_.load(std::memory_order_acquire) - ring_tail_.load(std::memory_order_acquire);
}

size_t Game::take_audio(int16_t* out, size_t n) {
    const size_t head = ring_head_.load(std::memory_order_acquire);
    size_t tail = ring_tail_.load(std::memory_order_relaxed);
    const size_t got = std::min(n, head - tail);
    for (size_t i = 0; i < got; ++i) out[i] = ring_[(tail + i) % kRing];
    ring_tail_.store(tail + got, std::memory_order_release);
    return got;
}

std::vector<uint8_t> Game::take_save() {
    save_pending_ = false;
    return encode_saves(m_.files());
}

void Game::shutdown(bool by_system) {
    if (!booted_ || busy() || failed()) return;   // the last sync already wrote the files
    m_.set_stopped(by_system);
    run_command(4, 0, 2'000'000'000);
}

std::vector<uint8_t> Game::encode_saves(const std::vector<SavedFile>& files) {
    std::vector<uint8_t> v = {'S', 'N', 'S', 'V'};
    put32(v, 1);
    put32(v, uint32_t(files.size()));
    for (const SavedFile& f : files) {
        put32(v, f.slot);
        put32(v, uint32_t(f.name.size()));
        v.insert(v.end(), f.name.begin(), f.name.end());
        put32(v, uint32_t(f.data.size()));
        v.insert(v.end(), f.data.begin(), f.data.end());
    }
    return v;
}

bool Game::decode_saves(const std::vector<uint8_t>& v, std::vector<SavedFile>& out) {
    out.clear();
    if (v.size() < 12 || v[0] != 'S' || v[1] != 'N' || v[2] != 'S' || v[3] != 'V') return false;
    size_t at = 4;
    uint32_t version = 0, count = 0;
    if (!get32(v, at, version) || version != 1 || !get32(v, at, count) || count > 128) return false;
    for (uint32_t i = 0; i < count; ++i) {
        SavedFile f;
        uint32_t len = 0;
        if (!get32(v, at, f.slot) || !get32(v, at, len) || len > 31 || at + len > v.size()) return false;
        f.name.assign(reinterpret_cast<const char*>(v.data() + at), len);
        at += len;
        if (!get32(v, at, len) || len > 0x100000 || at + len > v.size()) return false;
        f.data.assign(v.begin() + long(at), v.begin() + long(at + len));
        at += len;
        out.push_back(std::move(f));
    }
    return true;
}

}  // namespace snails
