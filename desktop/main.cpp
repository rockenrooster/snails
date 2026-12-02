// Desktop player (Windows; any SDL2 platform).
//
//   * the three original game files are read from the executable's folder (or the current one)
//   * 30 Hz engine ticks; the window only redraws when a frame is new (or the window changed)
//     and the loop sleeps in SDL_WaitEventTimeout in between, so an idle frame costs nothing
//   * scaling: nearest to the largest integer multiple, then linear to the window ("sharp
//     bilinear"), letterboxed to 3:2
//   * mouse = stylus, arrows/WASD = rocker, Enter/Space = select, 1-4 = hard buttons,
//     F11 or Alt+Enter = full screen
//   * saves (the engine's settings and mission progress) go to %APPDATA%/Snails/snails.sav
#include <SDL.h>

#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "game.h"

using namespace snails;

namespace {

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    SDL_RWops* f = SDL_RWFromFile(path.c_str(), "rb");
    if (!f) return false;
    const Sint64 n = SDL_RWsize(f);
    out.resize(n > 0 ? size_t(n) : 0);
    const bool ok = n > 0 && SDL_RWread(f, out.data(), 1, size_t(n)) == size_t(n);
    SDL_RWclose(f);
    return ok;
}

bool write_file_atomic(const std::string& path, const std::vector<uint8_t>& data) {
    const std::string tmp = path + ".tmp";
    SDL_RWops* f = SDL_RWFromFile(tmp.c_str(), "wb");
    if (!f) return false;
    const bool ok = SDL_RWwrite(f, data.data(), 1, data.size()) == data.size();
    SDL_RWclose(f);
    if (!ok) return false;
    std::remove(path.c_str());
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool load_files(GameFiles& files, std::string& where) {
    std::vector<std::string> dirs;
    if (char* base = SDL_GetBasePath()) {
        dirs.push_back(base);
        SDL_free(base);
    }
    dirs.push_back("");
    for (const std::string& d : dirs) {
        if (read_file(d + "Snails480x320.prc", files.prc) && read_file(d + "SnailsCDataDB480.pdb", files.cdata) &&
            read_file(d + "SnailsDDataDB480x320.pdb", files.ddata)) {
            where = d;
            return true;
        }
    }
    return false;
}

int game_key(SDL_Keycode k) {
    switch (k) {
        case SDLK_UP: case SDLK_w: return kKeyUp;
        case SDLK_DOWN: case SDLK_s: return kKeyDown;
        case SDLK_LEFT: case SDLK_a: return kKeyLeft;
        case SDLK_RIGHT: case SDLK_d: return kKeyRight;
        case SDLK_RETURN: case SDLK_SPACE: case SDLK_KP_ENTER: return kKeySelect;
        case SDLK_1: return kKeyHard1;
        case SDLK_2: return kKeyHard2;
        case SDLK_3: return kKeyHard3;
        case SDLK_4: return kKeyHard4;
        default: return 0;
    }
}

struct Player {
    Game game;
    SDL_Window* window = nullptr;
    SDL_Renderer* renderer = nullptr;
    SDL_Texture* screen = nullptr;   // 480x320, the engine's pixels
    SDL_Texture* scaled = nullptr;   // integer-scaled copy (nearest)
    int scale = 0;
    SDL_Rect dst{};                  // letterboxed area in window pixels
    std::string save_path;
    bool pen_down = false;

    void layout() {
        int w = 0, h = 0;
        SDL_GetRendererOutputSize(renderer, &w, &h);
        if (w * Game::kHeight <= h * Game::kWidth) {
            dst.w = w;
            dst.h = w * Game::kHeight / Game::kWidth;
        } else {
            dst.h = h;
            dst.w = h * Game::kWidth / Game::kHeight;
        }
        dst.x = (w - dst.w) / 2;
        dst.y = (h - dst.h) / 2;
        const int k = std::max(1, std::min(dst.w / Game::kWidth, dst.h / Game::kHeight));
        if (k != scale) {
            if (scaled) SDL_DestroyTexture(scaled);
            scaled = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_TARGET,
                                       Game::kWidth * k, Game::kHeight * k);
            SDL_SetTextureScaleMode(scaled, SDL_ScaleModeLinear);
            scale = k;
        }
    }

    void draw() {
        SDL_SetRenderTarget(renderer, scaled);
        SDL_RenderCopy(renderer, screen, nullptr, nullptr);   // nearest: crisp integer scale
        SDL_SetRenderTarget(renderer, nullptr);
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
        SDL_RenderClear(renderer);
        SDL_RenderCopy(renderer, scaled, nullptr, &dst);      // linear: the fractional rest
        SDL_RenderPresent(renderer);
    }

    void upload() {
        SDL_UpdateTexture(screen, nullptr, game.pixels(), Game::kWidth * 2);
    }

    // Window pixels -> 480x320 game coordinates.
    bool to_game(int wx, int wy, int& gx, int& gy) {
        int ww = 0, wh = 0, ow = 0, oh = 0;
        SDL_GetWindowSize(window, &ww, &wh);
        SDL_GetRendererOutputSize(renderer, &ow, &oh);
        const float sx = ww ? float(ow) / float(ww) : 1.f, sy = wh ? float(oh) / float(wh) : 1.f;
        const float px = float(wx) * sx - float(dst.x), py = float(wy) * sy - float(dst.y);
        gx = int(px * Game::kWidth / float(dst.w));
        gy = int(py * Game::kHeight / float(dst.h));
        return gx >= 0 && gy >= 0 && gx < Game::kWidth && gy < Game::kHeight;
    }

    void save() {
        if (game.save_pending() && !save_path.empty()) write_file_atomic(save_path, game.take_save());
    }
};

void SDLCALL audio_callback(void* user, Uint8* stream, int len) {
    auto* g = static_cast<Game*>(user);
    auto* out = reinterpret_cast<int16_t*>(stream);
    const size_t n = size_t(len) / 2;
    const size_t got = g->take_audio(out, n);
    if (got < n) std::memset(out + got, 0, (n - got) * 2);
}

}  // namespace

// Test switches (silent, scriptable): --mute, --hidden, --seconds N, --click t:x:y (seconds,
// game coordinates; sent as real mouse events through the window mapping), --shot path.bmp.
struct Options {
    bool mute = false, hidden = false;
    double seconds = 0;
    std::string shot;
    struct Click { double t; int x, y; bool sent_down = false, sent_up = false; };
    std::vector<Click> clicks;
};

int main(int argc, char** argv) {
    Options opt;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--mute") opt.mute = true;
        else if (a == "--hidden") opt.hidden = true;
        else if (a == "--seconds" && i + 1 < argc) opt.seconds = std::atof(argv[++i]);
        else if (a == "--shot" && i + 1 < argc) opt.shot = argv[++i];
        else if (a == "--click" && i + 1 < argc) {
            Options::Click c{};
            if (std::sscanf(argv[++i], "%lf:%d:%d", &c.t, &c.x, &c.y) == 3) opt.clicks.push_back(c);
        }
    }
    SDL_SetHint(SDL_HINT_WINDOWS_DPI_AWARENESS, "permonitorv2");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "nearest");
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) != 0) {
        std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    Player p;
    GameFiles files;
    std::string where;
    if (!load_files(files, where)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Snails",
                                 "Put the three original Snails files next to Snails.exe:\n\n"
                                 "  Snails480x320.prc\n  SnailsCDataDB480.pdb\n  SnailsDDataDB480x320.pdb",
                                 nullptr);
        return 1;
    }
    if (char* pref = SDL_GetPrefPath("", "Snails")) {
        p.save_path = std::string(pref) + "snails.sav";
        SDL_free(pref);
    }
    std::vector<uint8_t> saves;
    if (!p.save_path.empty()) read_file(p.save_path, saves);
    std::string err;
    const uint32_t clock0 = 10000u + uint32_t(std::time(nullptr) % 100000) * 7u;
    if (!p.game.boot(files, saves, clock0, err)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Snails", ("Cannot start: " + err).c_str(), nullptr);
        return 1;
    }

    p.window = SDL_CreateWindow("Snails", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 960, 640,
                                SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI |
                                    (opt.hidden ? SDL_WINDOW_HIDDEN : 0));
    p.renderer = p.window ? SDL_CreateRenderer(p.window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC |
                                                                 SDL_RENDERER_TARGETTEXTURE)
                          : nullptr;
    if (!p.renderer) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Snails", SDL_GetError(), nullptr);
        return 1;
    }
    SDL_SetWindowMinimumSize(p.window, Game::kWidth, Game::kHeight);
    p.screen = SDL_CreateTexture(p.renderer, SDL_PIXELFORMAT_RGB565, SDL_TEXTUREACCESS_STREAMING,
                                 Game::kWidth, Game::kHeight);
    SDL_SetTextureScaleMode(p.screen, SDL_ScaleModeNearest);
    p.layout();

    SDL_AudioSpec want{}, have{};
    want.freq = Game::kSampleRate;
    want.format = AUDIO_S16SYS;
    want.channels = 1;
    want.samples = 512;
    want.callback = audio_callback;
    want.userdata = &p.game;
    const SDL_AudioDeviceID audio = opt.mute ? 0 : SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
    if (audio) SDL_PauseAudioDevice(audio, 0);

    const Uint64 freq = SDL_GetPerformanceFrequency();
    const Uint64 period = freq / 30;
    Uint64 next = SDL_GetPerformanceCounter();
    const Uint64 started = next;
    bool running = true, dirty = true;
    while (running) {
        // Sleep until the next tick, waking for input.
        const Uint64 now = SDL_GetPerformanceCounter();
        int wait_ms = now >= next ? 0 : int((next - now) * 1000 / freq);
        SDL_Event e;
        bool have_event = SDL_WaitEventTimeout(&e, std::max(wait_ms, 1)) != 0;
        while (have_event) {
            switch (e.type) {
                case SDL_QUIT:
                    running = false;
                    break;
                case SDL_WINDOWEVENT:
                    if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED || e.window.event == SDL_WINDOWEVENT_EXPOSED) {
                        p.layout();
                        dirty = true;
                    }
                    break;
                case SDL_MOUSEBUTTONDOWN:
                case SDL_MOUSEBUTTONUP:
                    if (e.button.button == SDL_BUTTON_LEFT) {
                        int gx, gy;
                        const bool inside = p.to_game(e.button.x, e.button.y, gx, gy);
                        if (e.type == SDL_MOUSEBUTTONDOWN && inside) {
                            p.game.pen(gx, gy, Game::kPenDown);
                            p.pen_down = true;
                        } else if (e.type == SDL_MOUSEBUTTONUP && p.pen_down) {
                            p.game.pen(gx, gy, Game::kPenUp);
                            p.pen_down = false;
                        }
                    }
                    break;
                case SDL_MOUSEMOTION:
                    if (p.pen_down) {
                        int gx, gy;
                        p.to_game(e.motion.x, e.motion.y, gx, gy);
                        p.game.pen(gx, gy, Game::kPenMove);
                    }
                    break;
                case SDL_KEYDOWN:
                    if (e.key.keysym.sym == SDLK_F11 ||
                        (e.key.keysym.sym == SDLK_RETURN && (e.key.keysym.mod & KMOD_ALT))) {
                        const bool full = SDL_GetWindowFlags(p.window) & SDL_WINDOW_FULLSCREEN_DESKTOP;
                        SDL_SetWindowFullscreen(p.window, full ? 0 : SDL_WINDOW_FULLSCREEN_DESKTOP);
                    } else if (int k = game_key(e.key.keysym.sym)) {
                        if (!e.key.repeat) p.game.key(k, true);
                    }
                    break;
                case SDL_KEYUP:
                    if (int k = game_key(e.key.keysym.sym)) p.game.key(k, false);
                    break;
                default:
                    break;
            }
            have_event = SDL_PollEvent(&e) != 0;
        }
        if (!running) break;
        const Uint64 t = SDL_GetPerformanceCounter();
        const double elapsed = double(t - started) / double(freq);
        for (Options::Click& c : opt.clicks) {   // scripted clicks go through the real mouse path
            if (c.sent_up || elapsed < c.t || !p.game.booted()) continue;
            int ww = 0, wh = 0, ow = 0, oh = 0;
            SDL_GetWindowSize(p.window, &ww, &wh);
            SDL_GetRendererOutputSize(p.renderer, &ow, &oh);
            SDL_Event m{};
            m.type = c.sent_down ? SDL_MOUSEBUTTONUP : SDL_MOUSEBUTTONDOWN;
            m.button.button = SDL_BUTTON_LEFT;
            m.button.x = int((p.dst.x + (c.x + 0.5f) * p.dst.w / Game::kWidth) * ww / std::max(ow, 1));
            m.button.y = int((p.dst.y + (c.y + 0.5f) * p.dst.h / Game::kHeight) * wh / std::max(oh, 1));
            SDL_PushEvent(&m);
            if (c.sent_down) c.sent_up = true;
            else c.sent_down = true;
        }
        if (opt.seconds > 0 && elapsed >= opt.seconds) {
            if (!opt.shot.empty()) {
                int ow = 0, oh = 0;
                SDL_GetRendererOutputSize(p.renderer, &ow, &oh);
                p.draw();
                SDL_Surface* shot = SDL_CreateRGBSurfaceWithFormat(0, ow, oh, 24, SDL_PIXELFORMAT_BGR24);
                if (shot && SDL_RenderReadPixels(p.renderer, nullptr, SDL_PIXELFORMAT_BGR24, shot->pixels, shot->pitch) == 0)
                    SDL_SaveBMP(shot, opt.shot.c_str());
                if (shot) SDL_FreeSurface(shot);
            }
            break;
        }
        if (t + freq / 500 >= next) {   // within 2 ms of the tick
            next += period;
            if (t > next + 2 * period) next = t + period;   // resync after a stall
            const bool frame = p.game.tick();
            if (frame || p.game.busy()) {
                p.upload();
                dirty = true;
            }
            if (audio) p.game.make_audio(2400);   // lock-free ring; the callback drains it
            p.save();
            if (p.game.quit() || p.game.failed()) {
                if (p.game.failed())
                    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Snails",
                                             ("The engine stopped: " + p.game.error()).c_str(), p.window);
                running = false;
            }
        }
        if (dirty) {
            p.draw();
            dirty = false;
        }
    }
    if (audio) SDL_CloseAudioDevice(audio);
    if (!p.game.quit()) p.game.shutdown(true);
    p.save();
    SDL_Quit();
    return 0;
}
