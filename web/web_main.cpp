// WebAssembly entry points for the browser build (web/index.html drives them).  The page runs
// everything on its main thread: it ticks the game at 30 Hz from requestAnimationFrame, draws
// snails_rgba() into a 480x320 canvas and schedules the audio blocks with WebAudio.
#include <emscripten/emscripten.h>

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

#include "game.h"

using namespace snails;

namespace {
Game* g = nullptr;
std::string error;
std::vector<uint8_t> save_blob;
std::vector<uint32_t> lut;      // RGB565 -> RGBA (little-endian bytes R, G, B, A)
std::vector<uint32_t> rgba(Game::kWidth * Game::kHeight);
std::vector<int16_t> pcm(4096);
bool use_jit = true;
}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE uint8_t* snails_alloc(uint32_t n) { return static_cast<uint8_t*>(std::malloc(n)); }
EMSCRIPTEN_KEEPALIVE void snails_free(uint8_t* p) { std::free(p); }

// Before snails_boot: 0 runs the interpreter only (the page's ?nojit).
EMSCRIPTEN_KEEPALIVE void snails_options(int jit) { use_jit = jit != 0; }

// Copies the three game files and the previous save; returns 1 on success.
EMSCRIPTEN_KEEPALIVE int snails_boot(const uint8_t* prc, uint32_t prc_n, const uint8_t* cd, uint32_t cd_n,
                                     const uint8_t* dd, uint32_t dd_n, const uint8_t* sav, uint32_t sav_n,
                                     uint32_t clock) {
    lut.resize(65536);
    for (uint32_t c = 0; c < 65536; ++c) {
        const uint32_t r = (c >> 11) & 31, gg = (c >> 5) & 63, b = c & 31;
        lut[c] = ((r << 3) | (r >> 2)) | (((gg << 2) | (gg >> 4)) << 8) | (((b << 3) | (b >> 2)) << 16) | 0xFF000000u;
    }
    g = new Game();
    g->machine().jit = use_jit;   // WebAssembly JIT (core/jit_wasm.cpp)
    GameFiles files{{prc, prc + prc_n}, {cd, cd + cd_n}, {dd, dd + dd_n}};
    std::vector<uint8_t> saves(sav, sav + sav_n);
    if (!g->boot(files, saves, clock, error)) return 0;
    return 1;
}

// One 30 Hz tick, at most about `ms` milliseconds of engine time: a frame that needs more (the
// game's heavy frames, level loads) carries on in the next tick instead of blocking the page.
// Returns 1 when a frame completed.
EMSCRIPTEN_KEEPALIVE int snails_tick(double ms) {
    if (!g) return 0;
    constexpr int64_t kSlice = 100000;   // instructions between clock checks (~1 ms)
    const double t0 = emscripten_get_now();
    bool done = g->tick(kSlice);
    while (!done && g->busy() && emscripten_get_now() - t0 < ms) done = g->tick(kSlice);
    return done ? 1 : 0;
}

// 1 busy (long command), 2 quit, 4 failed, 8 save pending, 16 booted.
EMSCRIPTEN_KEEPALIVE int snails_state() {
    if (!g) return 4;
    return (g->busy() ? 1 : 0) | (g->quit() ? 2 : 0) | (g->failed() ? 4 : 0) | (g->save_pending() ? 8 : 0) |
           (g->booted() ? 16 : 0);
}

EMSCRIPTEN_KEEPALIVE double snails_retired() { return g ? double(g->machine().cpu().retired) : 0.0; }

// JIT counters (-1 without a JIT): 0 code windows compiled, 1 calls into compiled code,
// 2 calls that found no block (interpreted instead), 3 helper calls.
EMSCRIPTEN_KEEPALIVE double snails_jit(int which) {
    Jit* j = g ? g->machine().cpu().jit() : nullptr;
    if (!j) return -1;
    switch (which) {
        case 1: return double(j->entries);
        case 2: return double(j->misses);
        case 3: return double(j->helper_calls);
        default: return double(j->blocks_compiled);
    }
}

EMSCRIPTEN_KEEPALIVE const uint32_t* snails_rgba() {
    const uint16_t* px = g->pixels();
    for (size_t i = 0; i < rgba.size(); ++i) rgba[i] = lut[px[i]];
    return rgba.data();
}

EMSCRIPTEN_KEEPALIVE void snails_pen(int x, int y, int kind) {
    if (g) g->pen(x, y, Game::Pen(kind));
}
EMSCRIPTEN_KEEPALIVE void snails_key(int key, int down) {
    if (g) g->key(key, down != 0);
}

// Mixes until `want` samples are queued; returns how many are queued.
EMSCRIPTEN_KEEPALIVE int snails_audio(int want) {
    if (!g) return 0;
    g->make_audio(size_t(want));
    return int(g->audio_queued());
}
// Moves up to n (<= 4096) samples into snails_pcm(); returns the count.
EMSCRIPTEN_KEEPALIVE int snails_take_audio(int n) {
    return g ? int(g->take_audio(pcm.data(), size_t(std::min(n, int(pcm.size()))))) : 0;
}
EMSCRIPTEN_KEEPALIVE const int16_t* snails_pcm() { return pcm.data(); }

EMSCRIPTEN_KEEPALIVE int snails_take_save() {
    save_blob = g->take_save();
    return int(save_blob.size());
}
EMSCRIPTEN_KEEPALIVE const uint8_t* snails_save_data() { return save_blob.data(); }

EMSCRIPTEN_KEEPALIVE const char* snails_error() { return g && g->failed() ? g->error().c_str() : error.c_str(); }

EMSCRIPTEN_KEEPALIVE void snails_shutdown() {
    if (g) g->shutdown(true);
}

}  // extern "C"
