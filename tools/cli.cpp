// snails_cli: headless driver for the Snails runtime (tests, benchmarks, screenshots).
//
//   snails_cli --dir . --frames 300 --tap 7:178:239 --shot 60:build/s.bmp --hash --stats
//   snails_cli --ref ...        interpret every instruction (verification against the fast path)
//   snails_cli --script f.txt   lines: "<frame> tap x y" | "<frame> drag x0 y0 x1 y1 n" |
//                                      "<frame> key k [hold]" | "<frame> shot path.bmp"
// All runs are silent; --wav writes the engine's audio to a file instead.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include <time.h>

#include "game.h"

using namespace snails;

namespace {

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}
void write_file(const std::string& path, const std::vector<uint8_t>& data) {
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
}

uint64_t fnv(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}
// The whole guest memory, stacks included.
uint64_t mem_hash(const uint8_t* p, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull;
    for (size_t i = 0; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    return h;
}

void write_bmp(const uint16_t* px, const std::string& path) {
    const uint32_t w = 480, h = 320, stride = w * 3, img = stride * h, size = 54 + img;
    std::vector<uint8_t> b(size, 0);
    auto p32 = [&](size_t at, uint32_t v) { std::memcpy(&b[at], &v, 4); };
    b[0] = 'B';
    b[1] = 'M';
    p32(2, size);
    p32(10, 54);
    p32(14, 40);
    p32(18, w);
    p32(22, h);
    b[26] = 1;
    b[28] = 24;
    p32(34, img);
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* row = &b[54 + (h - 1 - y) * stride];
        for (uint32_t x = 0; x < w; ++x) {
            const uint32_t c = px[y * w + x];
            row[x * 3 + 0] = uint8_t((c & 0x1F) * 255 / 31);
            row[x * 3 + 1] = uint8_t(((c >> 5) & 0x3F) * 255 / 63);
            row[x * 3 + 2] = uint8_t(((c >> 11) & 0x1F) * 255 / 31);
        }
    }
    write_file(path, b);
}

void write_wav(const std::string& path, const std::vector<int16_t>& pcm) {
    std::vector<uint8_t> v;
    auto u32 = [&](uint32_t x) { for (int i = 0; i < 4; ++i) v.push_back(uint8_t(x >> (8 * i))); };
    auto u16 = [&](uint16_t x) { v.push_back(uint8_t(x)); v.push_back(uint8_t(x >> 8)); };
    const uint32_t bytes = uint32_t(pcm.size() * 2);
    v.insert(v.end(), {'R', 'I', 'F', 'F'});
    u32(36 + bytes);
    v.insert(v.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    u32(16); u16(1); u16(1); u32(22050); u32(44100); u16(2); u16(16);
    v.insert(v.end(), {'d', 'a', 't', 'a'});
    u32(bytes);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(pcm.data());
    v.insert(v.end(), p, p + bytes);
    write_file(path, v);
}

struct Action {
    enum Kind { Down, Move, Up, KeyDown, KeyUp, Shot, Dump } kind;
    int a = 0, b = 0;
    std::string path;
};

double pct(std::vector<double> v, double p) {
    if (v.empty()) return 0;
    std::sort(v.begin(), v.end());
    return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1) + 0.5))];
}

}  // namespace

int main(int argc, char** argv) {
    std::string dir = ".", saves_path, wav_path;
    uint64_t frames = 0;
    uint32_t clock0 = 5000;
    int64_t budget = Game::kSliceBudget;
    bool hash = false, memhash = false, ref = false, stats = false, quiet = false, no_natives = false;
    bool use_jit = false, pace = false;
    std::multimap<uint64_t, Action> script;

    auto add_tap = [&](uint64_t f, int x, int y) {
        script.insert({f, {Action::Down, x, y, {}}});
        script.insert({f + 1, {Action::Up, x, y, {}}});
    };
    auto add_drag = [&](uint64_t f, int x0, int y0, int x1, int y1, int n) {
        n = std::max(n, 1);
        script.insert({f, {Action::Down, x0, y0, {}}});
        for (int i = 1; i <= n; ++i)
            script.insert({f + uint64_t(i), {Action::Move, x0 + (x1 - x0) * i / n, y0 + (y1 - y0) * i / n, {}}});
        script.insert({f + uint64_t(n) + 1, {Action::Up, x1, y1, {}}});
    };
    auto add_key = [&](uint64_t f, int k, int hold) {
        script.insert({f, {Action::KeyDown, k, 0, {}}});
        script.insert({f + uint64_t(std::max(hold, 1)), {Action::KeyUp, k, 0, {}}});
    };
    auto parse_line = [&](const std::string& line) {
        std::istringstream in(line);
        uint64_t f;
        std::string what;
        if (!(in >> f >> what)) return;
        if (what == "tap") { int x, y; in >> x >> y; add_tap(f, x, y); }
        else if (what == "down") { int x, y; in >> x >> y; script.insert({f, {Action::Down, x, y, {}}}); }
        else if (what == "move") { int x, y; in >> x >> y; script.insert({f, {Action::Move, x, y, {}}}); }
        else if (what == "up") { int x, y; in >> x >> y; script.insert({f, {Action::Up, x, y, {}}}); }
        else if (what == "drag") { int a, b, c, d, n; in >> a >> b >> c >> d >> n; add_drag(f, a, b, c, d, n); }
        else if (what == "key") { int k, h = 1; in >> k; if (!(in >> h)) h = 1; add_key(f, k, h); }
        else if (what == "shot") { std::string p; in >> p; script.insert({f, {Action::Shot, 0, 0, p}}); }
    };

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", a.c_str()); std::exit(2); }
            return argv[++i];
        };
        auto nums = [&](const std::string& s) {
            std::vector<long long> v;
            std::stringstream ss(s);
            std::string t;
            while (std::getline(ss, t, ':')) v.push_back(std::strtoll(t.c_str(), nullptr, 0));
            return v;
        };
        if (a == "--dir") dir = next();
        else if (a == "--frames") frames = std::strtoull(next().c_str(), nullptr, 0);
        else if (a == "--clock") clock0 = uint32_t(std::strtoul(next().c_str(), nullptr, 0));
        else if (a == "--budget") budget = std::strtoll(next().c_str(), nullptr, 0);
        else if (a == "--hash") hash = true;
        else if (a == "--memhash") memhash = true;
        else if (a == "--ref") ref = true;
        else if (a == "--no-natives") no_natives = true;
        else if (a == "--jit") use_jit = true;
        else if (a == "--pace") pace = true;   // real time: one frame per 33.3 ms, like the apps
        else if (a == "--stats") stats = true;
        else if (a == "--quiet") quiet = true;
        else if (a == "--saves") saves_path = next();
        else if (a == "--wav") wav_path = next();
        else if (a == "--tap") { auto v = nums(next()); if (v.size() == 3) add_tap(uint64_t(v[0]), int(v[1]), int(v[2])); }
        else if (a == "--drag") { auto v = nums(next()); if (v.size() == 6) add_drag(uint64_t(v[0]), int(v[1]), int(v[2]), int(v[3]), int(v[4]), int(v[5])); }
        else if (a == "--key") { auto v = nums(next()); if (v.size() >= 2) add_key(uint64_t(v[0]), int(v[1]), v.size() > 2 ? int(v[2]) : 1); }
        else if (a == "--dump") {
            const std::string v = next();
            const size_t c = v.find(':');
            script.insert({std::strtoull(v.substr(0, c).c_str(), nullptr, 0), {Action::Dump, 0, 0, v.substr(c + 1)}});
        } else if (a == "--shot") {
            const std::string v = next();
            const size_t c = v.find(':');
            script.insert({std::strtoull(v.substr(0, c).c_str(), nullptr, 0), {Action::Shot, 0, 0, v.substr(c + 1)}});
        } else if (a == "--script") {
            std::ifstream in(next());
            std::string line;
            while (std::getline(in, line)) parse_line(line);
        } else {
            std::fprintf(stderr, "unknown option %s\n", a.c_str());
            return 2;
        }
    }

    GameFiles files;
    if (!read_file(dir + "/Snails480x320.prc", files.prc) ||
        !read_file(dir + "/SnailsCDataDB480.pdb", files.cdata) ||
        !read_file(dir + "/SnailsDDataDB480x320.pdb", files.ddata)) {
        std::fprintf(stderr, "cannot read the three game files in %s\n", dir.c_str());
        return 1;
    }
    std::vector<uint8_t> saves;
    if (!saves_path.empty()) read_file(saves_path, saves);

    Game game;
    game.machine().natives = !no_natives;
    game.machine().jit = use_jit;
    std::string err;
    if (!game.boot(files, saves, clock0, err)) {
        std::fprintf(stderr, "boot failed: %s\n", err.c_str());
        return 1;
    }
    game.machine().reference = ref;
#ifdef SNAILS_PROFILE
    std::vector<uint64_t> prof(0x60000 / 4, 0);
    uint64_t prof_from = std::getenv("PROF_FROM") ? std::strtoull(std::getenv("PROF_FROM"), nullptr, 0) : 0;
#endif

    using clk = std::chrono::steady_clock;
    std::vector<double> tick_ms;
    std::vector<int16_t> pcm;
    uint64_t boot_instr = 0;
    double boot_ms = 0;
    const auto t_start = clk::now();
    // Boot ticks (ping + init) until the first frame can run.
    while (!game.booted()) {
        game.tick(budget);
        if (game.failed()) break;
    }
    boot_ms = std::chrono::duration<double, std::milli>(clk::now() - t_start).count();
    boot_instr = game.machine().cpu().retired;
    if (!quiet)
        std::printf("boot: %.1f ms, %llu instructions%s\n", boot_ms,
                    (unsigned long long)boot_instr, game.save_pending() ? " (sync requested)" : "");
    if (game.save_pending()) {
        auto blob = game.take_save();
        if (!saves_path.empty()) write_file(saves_path, blob);
    }

    uint64_t f = 0;
    const auto paced_start = clk::now();
    timespec cpu0{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu0);
    for (; f < frames && !game.failed() && !game.quit(); ++f) {
        if (pace) {
            const auto due = paced_start + std::chrono::microseconds(int64_t(f) * 33333);
            std::this_thread::sleep_until(due);
        }
        auto range = script.equal_range(f + 1);
        for (auto it = range.first; it != range.second; ++it) {
            const Action& act = it->second;
            switch (act.kind) {
                case Action::Down: game.pen(act.a, act.b, Game::kPenDown); break;
                case Action::Move: game.pen(act.a, act.b, Game::kPenMove); break;
                case Action::Up: game.pen(act.a, act.b, Game::kPenUp); break;
                case Action::KeyDown: game.key(act.a, true); break;
                case Action::KeyUp: game.key(act.a, false); break;
                case Action::Shot: break;
                case Action::Dump: break;
            }
        }
#ifdef SNAILS_PROFILE
        if (f == prof_from) game.machine().cpu().profile = prof.data();
        if (std::getenv("PROF_TO") && f == std::strtoull(std::getenv("PROF_TO"), nullptr, 0))
            game.machine().cpu().profile = nullptr;
#endif
        const uint64_t before = game.machine().cpu().retired;
        const auto t0 = clk::now();
        // One completed frame per line, however many ticks a long command needs.
        bool done = game.tick(budget);
        while (!done && game.busy() && !game.failed() && !game.quit()) done = game.tick(budget);
        if (!wav_path.empty()) {
            game.make_audio(3072);
            int16_t buf[735];
            const size_t got = game.take_audio(buf, 735);
            pcm.insert(pcm.end(), buf, buf + got);
            pcm.insert(pcm.end(), 735 - got, 0);
        }
        const double ms = std::chrono::duration<double, std::milli>(clk::now() - t0).count();
        tick_ms.push_back(ms);
        const uint64_t ins = game.machine().cpu().retired - before;
        if (game.save_pending()) {
            auto blob = game.take_save();
            if (!saves_path.empty()) write_file(saves_path, blob);
            if (!quiet) std::printf("frame %llu: sync (%zu bytes)\n", (unsigned long long)(f + 1), blob.size());
        }
        if (hash || memhash || !quiet) {
            std::printf("frame %llu %s instr=%llu ms=%.2f", (unsigned long long)(f + 1), done ? "done" : "busy",
                        (unsigned long long)ins, ms);
            if (hash)
                std::printf(" fb=%016llx", (unsigned long long)fnv(reinterpret_cast<const uint8_t*>(game.pixels()), 480 * 320 * 2));
            if (memhash)
                std::printf(" mem=%016llx", (unsigned long long)mem_hash(game.machine().mem(), kMemSize));
            std::printf("\n");
        }
        for (auto it = range.first; it != range.second; ++it)
            if (it->second.kind == Action::Shot) write_bmp(game.pixels(), it->second.path);
            else if (it->second.kind == Action::Dump)
                write_file(it->second.path, std::vector<uint8_t>(game.machine().mem(), game.machine().mem() + kMemSize));
    }
    {
        timespec cpu1{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu1);
        const double cpu_ms = double(cpu1.tv_sec - cpu0.tv_sec) * 1e3 + double(cpu1.tv_nsec - cpu0.tv_nsec) / 1e6;
        const double wall_ms = std::chrono::duration<double, std::milli>(clk::now() - paced_start).count();
        if (stats)
            std::printf("cpu %.0f ms over %.0f ms wall (%.1f%% of one core)\n", cpu_ms, wall_ms,
                        100.0 * cpu_ms / wall_ms);
    }
    if (game.failed()) std::printf("FAULT at frame %llu: %s\n", (unsigned long long)f, game.error().c_str());
    if (game.quit()) std::printf("quit requested at frame %llu\n", (unsigned long long)f);
    game.shutdown(true);
    if (game.save_pending()) {
        auto blob = game.take_save();
        if (!saves_path.empty()) write_file(saves_path, blob);
    }
    if (!wav_path.empty()) write_wav(wav_path, pcm);
    if (stats) {
        std::vector<double> run(tick_ms);
        double total = 0;
        for (double v : run) total += v;
        std::printf("ticks %zu: mean %.3f p50 %.3f p95 %.3f p99 %.3f max %.3f ms; total %.0f ms; instr %llu\n",
                    run.size(), run.empty() ? 0 : total / double(run.size()), pct(run, 0.5), pct(run, 0.95),
                    pct(run, 0.99), pct(run, 1.0), total, (unsigned long long)game.machine().cpu().retired);
        if (Jit* j = game.machine().cpu().jit())
            std::printf("jit: %llu blocks compiled, %llu helper calls, %llu entries, %llu misses\n",
                        (unsigned long long)j->blocks_compiled, (unsigned long long)j->helper_calls,
                        (unsigned long long)j->entries, (unsigned long long)j->misses);
        std::printf("natives: %llu calls; services: %llu\n",
                    (unsigned long long)game.machine().cpu().native_calls,
                    (unsigned long long)game.machine().services);
    }
#ifdef SNAILS_PROFILE
    {
        std::vector<std::pair<uint64_t, uint32_t>> top;
        uint64_t total = 0;
        for (size_t i = 0; i < prof.size(); ++i)
            if (prof[i]) { top.push_back({prof[i], uint32_t(0x101000 + i * 4)}); total += prof[i]; }
        std::sort(top.rbegin(), top.rend());
        FILE* pf = std::fopen("build/new/profile.txt", "w");
        for (auto& kv : top)
            std::fprintf(pf, "%08X %llu %.3f\n", kv.second, (unsigned long long)kv.first,
                         100.0 * double(kv.first) / double(total));
        std::fclose(pf);
        std::printf("profile: %llu instructions in %zu blocks -> build/new/profile.txt\n",
                    (unsigned long long)total, top.size());
    }
#endif
    for (const auto& kv : game.machine().unknown_services)
        std::printf("service 0x%X called %u times\n", kv.first, kv.second);
    return game.failed() ? 3 : 0;
}
