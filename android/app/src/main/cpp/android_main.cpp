// Android frontend.
//
//   * one engine thread, paced by the display's vsync (AChoreographer): a 30 Hz tick runs the
//     game, then the 480x320 RGB565 screen is copied straight into the SurfaceView's buffer
//     (setFixedSize 480x320: the compositor scales it, no GPU or CPU scaling here)
//   * audio: AAudio callback (22050 Hz mono) pulling from the game's lock-free ring; the
//     engine thread tops the ring up after each tick
//   * input from the UI thread is queued by Game (thread-safe)
//   * paused activity: no callbacks posted, no audio stream running -> no CPU use
#include <jni.h>

#include <aaudio/AAudio.h>
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <android/choreographer.h>
#include <android/log.h>
#include <android/looper.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "game.h"

using namespace snails;

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "snails", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "snails", __VA_ARGS__)

namespace {

constexpr int64_t kPeriodNs = 33'333'333;   // 30 Hz
constexpr size_t kAudioTarget = 2400;       // samples queued after a tick (~109 ms)

int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

// ADPF performance hints (Android 13+), looked up at run time: the OS raises or lowers the
// engine thread's CPU clock from the reported tick durations instead of guessing.
struct Hints {
    void* (*get_manager)() = nullptr;
    void* (*create)(void*, const int32_t*, size_t, int64_t) = nullptr;
    int (*report)(void*, int64_t) = nullptr;
    void (*close)(void*) = nullptr;
    void* session = nullptr;
};

using FrameCallback64 = void (*)(int64_t, void*);
using PostCallback64 = void (*)(AChoreographer*, FrameCallback64, void*);

struct App {
    Game game;
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> paused{true};
    std::atomic<bool> muted{false};
    std::atomic<bool> audio_lost{false};
    int cmd_fd = -1;                 // eventfd: wakes the engine looper (resume / stop)

    std::mutex window_mutex;
    ANativeWindow* window = nullptr;   // guarded by window_mutex
    bool window_ready = false;
    int window_rot = -1;
    // Display rotation (Surface.ROTATION_*).  On a portrait-native panel the landscape image is
    // written pre-rotated with the inverse buffer transform, so the display hardware can show the
    // layer as is (an overlay) instead of the GPU rotating it every frame.
    std::atomic<int> rotation{0};

    AAudioStream* audio = nullptr;     // engine thread only
    int32_t audio_rate = Game::kSampleRate;
    double resample_pos = 0;           // used when the device refuses 22050 Hz
    int16_t resample_prev = 0, resample_next = 0;

    std::string save_path;
    JavaVM* vm = nullptr;
    jobject activity = nullptr;
    JNIEnv* env = nullptr;             // the engine thread's

    // engine thread state
    Hints hints;
    AChoreographer* choreographer = nullptr;
    PostCallback64 post64 = nullptr;
    bool callback_posted = false;
    int64_t next_due = 0;
    double ins_per_ns = 0.15;          // measured speed, for the long-command slice
    int busy_ticks = 0;
    bool reported = false;
    // stats (logcat "perf" line every 10 s)
    std::vector<float> tick_ms;
    int64_t stats_at = 0;
    uint64_t stats_instr = 0;
    uint32_t underruns = 0;
};

App* g_app = nullptr;

std::vector<uint8_t> read_asset(AAssetManager* mgr, const char* name) {
    std::vector<uint8_t> out;
    AAsset* a = AAssetManager_open(mgr, name, AASSET_MODE_BUFFER);
    if (!a) return out;
    const off_t len = AAsset_getLength(a);
    out.resize(size_t(len));
    if (len > 0 && AAsset_read(a, out.data(), size_t(len)) != len) out.clear();
    AAsset_close(a);
    return out;
}

std::vector<uint8_t> read_file(const std::string& path) {
    std::vector<uint8_t> out;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return out;
    std::fseek(f, 0, SEEK_END);
    const long n = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (n > 0 && n < (16 << 20)) {
        out.resize(size_t(n));
        if (std::fread(out.data(), 1, size_t(n), f) != size_t(n)) out.clear();
    }
    std::fclose(f);
    return out;
}

void write_save(App* a, const std::vector<uint8_t>& blob) {
    const std::string tmp = a->save_path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return;
    const bool ok = std::fwrite(blob.data(), 1, blob.size(), f) == blob.size();
    std::fflush(f);
    fsync(fileno(f));
    std::fclose(f);
    if (ok) std::rename(tmp.c_str(), a->save_path.c_str());
    LOGI("saved %zu bytes", blob.size());
}

void call_activity(App* a, const char* method, const char* message) {
    if (!a->env || !a->activity) return;
    jclass cls = a->env->GetObjectClass(a->activity);
    if (message) {
        jmethodID m = a->env->GetMethodID(cls, method, "(Ljava/lang/String;)V");
        jstring s = a->env->NewStringUTF(message);
        if (m) a->env->CallVoidMethod(a->activity, m, s);
        a->env->DeleteLocalRef(s);
    } else {
        jmethodID m = a->env->GetMethodID(cls, method, "()V");
        if (m) a->env->CallVoidMethod(a->activity, m);
    }
    a->env->DeleteLocalRef(cls);
    if (a->env->ExceptionCheck()) a->env->ExceptionClear();
}

// ------------------------------------------------------------------------------- audio ------

aaudio_data_callback_result_t audio_callback(AAudioStream*, void* user, void* data, int32_t frames) {
    App* a = static_cast<App*>(user);
    int16_t* out = static_cast<int16_t*>(data);
    if (a->audio_rate == Game::kSampleRate) {
        const size_t got = a->game.take_audio(out, size_t(frames));
        if (got < size_t(frames)) {
            std::memset(out + got, 0, (size_t(frames) - got) * 2);
            if (got) ++a->underruns;
        }
    } else {   // linear resampling from 22050 Hz
        const double step = double(Game::kSampleRate) / a->audio_rate;
        for (int32_t i = 0; i < frames; ++i) {
            while (a->resample_pos >= 1.0) {
                a->resample_prev = a->resample_next;
                int16_t s = 0;
                a->game.take_audio(&s, 1);
                a->resample_next = s;
                a->resample_pos -= 1.0;
            }
            out[i] = int16_t(a->resample_prev + (a->resample_next - a->resample_prev) * a->resample_pos);
            a->resample_pos += step;
        }
    }
    if (a->muted) std::memset(out, 0, size_t(frames) * 2);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void audio_error(AAudioStream*, void* user, aaudio_result_t err) {
    LOGW("audio stream error %d", err);
    static_cast<App*>(user)->audio_lost = true;   // reopened on the engine thread
}

void close_audio(App* a) {
    if (!a->audio) return;
    AAudioStream_requestStop(a->audio);
    aaudio_stream_state_t state = AAUDIO_STREAM_STATE_UNKNOWN;
    AAudioStream_waitForStateChange(a->audio, AAUDIO_STREAM_STATE_STOPPING, &state, 200'000'000);
    AAudioStream_close(a->audio);
    a->audio = nullptr;
}

void open_audio(App* a) {
    close_audio(a);
    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return;
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setChannelCount(b, 1);
    AAudioStreamBuilder_setSampleRate(b, Game::kSampleRate);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_NONE);
    AAudioStreamBuilder_setDataCallback(b, &audio_callback, a);
    AAudioStreamBuilder_setErrorCallback(b, &audio_error, a);
    AAudioStream* s = nullptr;
    const aaudio_result_t r = AAudioStreamBuilder_openStream(b, &s);
    AAudioStreamBuilder_delete(b);
    if (r != AAUDIO_OK || !s) {
        LOGW("AAudio open failed: %d", r);
        return;
    }
    a->audio_rate = AAudioStream_getSampleRate(s);
    a->resample_pos = 1.0;
    a->audio = s;
    a->audio_lost = false;
    AAudioStream_requestStart(s);
    LOGI("audio: %d Hz, burst %d", a->audio_rate, AAudioStream_getFramesPerBurst(s));
}

// ------------------------------------------------------------------------------- video ------

void present(App* a) {
    std::lock_guard<std::mutex> lock(a->window_mutex);
    ANativeWindow* w = a->window;
    if (!w) return;
    const int rot = a->rotation.load();
    const bool turned = rot == 1 || rot == 3;
    if (!a->window_ready || a->window_rot != rot) {
        if (turned) {
            ANativeWindow_setBuffersGeometry(w, Game::kHeight, Game::kWidth, WINDOW_FORMAT_RGB_565);
            ANativeWindow_setBuffersTransform(w, rot == 1 ? ANATIVEWINDOW_TRANSFORM_ROTATE_270
                                                          : ANATIVEWINDOW_TRANSFORM_ROTATE_90);
        } else {
            ANativeWindow_setBuffersGeometry(w, Game::kWidth, Game::kHeight, WINDOW_FORMAT_RGB_565);
            ANativeWindow_setBuffersTransform(w, ANATIVEWINDOW_TRANSFORM_IDENTITY);
        }
        a->window_ready = true;
        a->window_rot = rot;
    }
    ANativeWindow_Buffer buf;
    if (ANativeWindow_lock(w, &buf, nullptr) != 0) return;
    const uint16_t* src = a->game.pixels();
    uint16_t* dst = static_cast<uint16_t*>(buf.bits);
    const int W = Game::kWidth, H = Game::kHeight;
    if (buf.format == WINDOW_FORMAT_RGB_565) {
        if (!turned && buf.width >= W && buf.height >= H) {
            if (buf.stride == W) {
                std::memcpy(dst, src, size_t(W) * H * 2);
            } else {
                for (int y = 0; y < H; ++y) std::memcpy(dst + size_t(y) * buf.stride, src + y * W, W * 2);
            }
        } else if (turned && buf.width >= H && buf.height >= W) {
            // 8x8 tiles keep the transpose in cache.
            for (int ty = 0; ty < H; ty += 8)
                for (int tx = 0; tx < W; tx += 8)
                    for (int y = ty; y < ty + 8; ++y)
                        for (int x = tx; x < tx + 8; ++x) {
                            const uint16_t px = src[y * W + x];
                            if (rot == 1) dst[size_t(x) * buf.stride + (H - 1 - y)] = px;   // 90 cw
                            else dst[size_t(W - 1 - x) * buf.stride + y] = px;              // 90 ccw
                        }
        }
    }
    ANativeWindow_unlockAndPost(w);
}

// ------------------------------------------------------------------------------- engine -----

void report_stats(App* a, int64_t now) {
    if (!a->stats_at) a->stats_at = now;
    if (now - a->stats_at < 10'000'000'000LL || a->tick_ms.empty()) return;
    std::vector<float> v = a->tick_ms;
    std::sort(v.begin(), v.end());
    auto pct = [&](double p) { return v[std::min(v.size() - 1, size_t(p * double(v.size() - 1)))]; };
    const uint64_t instr = a->game.machine().cpu().retired;
    LOGI("perf ticks=%zu tick ms p50=%.2f p95=%.2f p99=%.2f max=%.2f instr/tick=%llu speed=%.0fM/s underruns=%u",
         v.size(), pct(0.5), pct(0.95), pct(0.99), v.back(),
         (unsigned long long)((instr - a->stats_instr) / v.size()), a->ins_per_ns * 1000.0, a->underruns);
    a->stats_instr = instr;
    a->tick_ms.clear();
    a->underruns = 0;
    a->stats_at = now;
}

void do_tick(App* a) {
    Game& g = a->game;
    if (g.failed()) {
        if (!a->reported) {
            a->reported = true;
            LOGW("engine fault: %s", g.error().c_str());
            call_activity(a, "onGameError", g.error().c_str());
        }
        return;
    }
    if (a->audio_lost) open_audio(a);
    // A long command (level load) gets ~18 ms per tick so the app stays responsive.
    const int64_t budget = std::clamp<int64_t>(int64_t(a->ins_per_ns * 18e6), 2'000'000, 100'000'000);
    const uint64_t r0 = g.machine().cpu().retired;
    const int64_t t0 = now_ns();
    const bool frame = g.tick(budget);
    const int64_t dt = now_ns() - t0;
    const uint64_t dr = g.machine().cpu().retired - r0;
    if (dt > 3'000'000 && dr > 1'000'000) a->ins_per_ns = 0.8 * a->ins_per_ns + 0.2 * double(dr) / double(dt);
    a->tick_ms.push_back(float(dt) / 1e6f);
    if (a->hints.session) a->hints.report(a->hints.session, dt);
    if (!g.busy()) g.make_audio(kAudioTarget);
    // A split frame is half drawn: show completed frames, and keep a long load's screen live.
    a->busy_ticks = g.busy() ? a->busy_ticks + 1 : 0;
    if (frame || a->busy_ticks > 3) present(a);
    if (g.save_pending()) write_save(a, g.take_save());
    if (g.quit()) {
        g.shutdown(false);
        if (g.save_pending()) write_save(a, g.take_save());
        a->paused = true;
        call_activity(a, "onGameQuit", nullptr);
    }
    report_stats(a, now_ns());
}

void post_frame(App* a);

void on_vsync(App* a) {
    a->callback_posted = false;
    if (!a->running || a->paused) return;
    const int64_t now = now_ns();
    if (a->next_due == 0 || now - a->next_due > 2 * kPeriodNs) a->next_due = now;   // resync after a stall
    if (now >= a->next_due - 4'000'000) {   // the vsync nearest the 30 Hz grid
        a->next_due += kPeriodNs;
        do_tick(a);
    }
    post_frame(a);
}

void vsync64(int64_t, void* data) { on_vsync(static_cast<App*>(data)); }
void vsync32(long, void* data) { on_vsync(static_cast<App*>(data)); }

void post_frame(App* a) {
    if (a->callback_posted || !a->running || a->paused || !a->choreographer) return;
    a->callback_posted = true;
    if (a->post64) a->post64(a->choreographer, &vsync64, a);
    else AChoreographer_postFrameCallback(a->choreographer, &vsync32, a);
}

int on_command(int fd, int, void* data) {
    uint64_t v;
    (void)read(fd, &v, sizeof(v));
    App* a = static_cast<App*>(data);
    if (a->paused) {
        close_audio(a);
        a->next_due = 0;
    } else {
        if (!a->audio) open_audio(a);
        post_frame(a);
    }
    return 1;
}

// Keep the engine on the fastest cluster: the interpreter's frame cost is bursty and a little
// core at low clock turns a 3 ms frame into 15+ ms.
void prefer_big_cores() {
    long best = 0;
    long freq[32] = {};
    for (int i = 0; i < 32; ++i) {
        char path[96];
        std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE* f = std::fopen(path, "r");
        if (!f) continue;
        if (std::fscanf(f, "%ld", &freq[i]) != 1) freq[i] = 0;
        std::fclose(f);
        best = std::max(best, freq[i]);
    }
    if (!best) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    int n = 0;
    for (int i = 0; i < 32; ++i)
        if (freq[i] == best) {
            CPU_SET(i, &set);
            ++n;
        }
    const int r = sched_setaffinity(0, sizeof(set), &set);
    LOGI("engine thread on %d fastest core(s) (%ld kHz): %s", n, best, r == 0 ? "ok" : "refused");
}

void open_hints(App* a) {
    Hints& h = a->hints;
    h.get_manager = reinterpret_cast<void* (*)()>(dlsym(RTLD_DEFAULT, "APerformanceHint_getManager"));
    h.create = reinterpret_cast<void* (*)(void*, const int32_t*, size_t, int64_t)>(
        dlsym(RTLD_DEFAULT, "APerformanceHint_createSession"));
    h.report = reinterpret_cast<int (*)(void*, int64_t)>(dlsym(RTLD_DEFAULT, "APerformanceHint_reportActualWorkDuration"));
    h.close = reinterpret_cast<void (*)(void*)>(dlsym(RTLD_DEFAULT, "APerformanceHint_closeSession"));
    if (!h.get_manager || !h.create || !h.report) return;
    void* mgr = h.get_manager();
    const int32_t tid = int32_t(gettid());
    // Target: a tick done in 12 ms leaves the 33 ms frame most of its slack for the spikes.
    if (mgr) h.session = h.create(mgr, &tid, 1, 12'000'000);
    LOGI("performance hint session: %s", h.session ? "on" : "unavailable");
}

void engine_main(App* a) {
    a->vm->AttachCurrentThread(&a->env, nullptr);
    prefer_big_cores();
    open_hints(a);
    ALooper* looper = ALooper_prepare(0);
    a->choreographer = AChoreographer_getInstance();
    a->post64 = reinterpret_cast<PostCallback64>(dlsym(RTLD_DEFAULT, "AChoreographer_postFrameCallback64"));
    ALooper_addFd(looper, a->cmd_fd, ALOOPER_POLL_CALLBACK, ALOOPER_EVENT_INPUT, &on_command, a);
    if (!a->paused) {
        open_audio(a);
        post_frame(a);
    }
    while (a->running) ALooper_pollOnce(-1, nullptr, nullptr, nullptr);
    ALooper_removeFd(looper, a->cmd_fd);
    close_audio(a);
    if (a->hints.session && a->hints.close) a->hints.close(a->hints.session);
    // Leaving the app: the engine's exit command (it may write its files once more).
    if (!a->game.quit()) {
        a->game.shutdown(true);
        if (a->game.save_pending()) write_save(a, a->game.take_save());
    }
    a->vm->DetachCurrentThread();
}

void wake(App* a) {
    const uint64_t one = 1;
    (void)write(a->cmd_fd, &one, sizeof(one));
}

}  // namespace

extern "C" {

JNIEXPORT jstring JNICALL Java_com_mogul_snails_Native_create(JNIEnv* env, jclass, jobject activity,
                                                              jobject assets, jstring save_dir) {
    if (g_app) return nullptr;
    auto* a = new App();
    AAssetManager* mgr = AAssetManager_fromJava(env, assets);
    GameFiles files{read_asset(mgr, "Snails480x320.prc"), read_asset(mgr, "SnailsCDataDB480.pdb"),
                    read_asset(mgr, "SnailsDDataDB480x320.pdb")};
    const char* dir = env->GetStringUTFChars(save_dir, nullptr);
    a->save_path = std::string(dir) + "/snails.sav";
    env->ReleaseStringUTFChars(save_dir, dir);
    std::string err;
    if (files.prc.empty() || files.cdata.empty() || files.ddata.empty()) {
        err = "The game files are missing from this build.";
    } else {
        timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        // The extender's clock was the device's uptime in ms; any start value works.
        const uint32_t clock0 = 10000u + uint32_t(ts.tv_sec % 100000) * 7u;
        a->game.machine().jit = true;   // AArch64 hosts; others interpret
        if (!a->game.boot(files, read_file(a->save_path), clock0, err)) err = "Cannot start: " + err;
    }
    if (!err.empty()) {
        delete a;
        return env->NewStringUTF(err.c_str());
    }
    env->GetJavaVM(&a->vm);
    a->activity = env->NewGlobalRef(activity);
    a->cmd_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    a->running = true;
    g_app = a;
    a->thread = std::thread(engine_main, a);
    LOGI("engine thread started (%s)", a->game.machine().cpu().jit() ? "JIT" : "interpreter");
    return nullptr;
}

JNIEXPORT void JNICALL Java_com_mogul_snails_Native_setRotation(JNIEnv*, jclass, jint rotation) {
    if (g_app) g_app->rotation = rotation & 3;
}

JNIEXPORT void JNICALL Java_com_mogul_snails_Native_setSurface(JNIEnv* env, jclass, jobject surface) {
    App* a = g_app;
    if (!a) return;
    std::lock_guard<std::mutex> lock(a->window_mutex);
    if (a->window) ANativeWindow_release(a->window);
    a->window = surface ? ANativeWindow_fromSurface(env, surface) : nullptr;
    a->window_ready = false;
}

JNIEXPORT void JNICALL Java_com_mogul_snails_Native_resume(JNIEnv*, jclass) {
    if (!g_app) return;
    g_app->paused = false;
    wake(g_app);
}

JNIEXPORT void JNICALL Java_com_mogul_snails_Native_pause(JNIEnv*, jclass) {
    if (!g_app) return;
    g_app->paused = true;
    wake(g_app);
}

JNIEXPORT void JNICALL Java_com_mogul_snails_Native_destroy(JNIEnv* env, jclass) {
    App* a = g_app;
    if (!a) return;
    a->running = false;
    wake(a);
    if (a->thread.joinable()) a->thread.join();
    {
        std::lock_guard<std::mutex> lock(a->window_mutex);
        if (a->window) ANativeWindow_release(a->window);
        a->window = nullptr;
    }
    close(a->cmd_fd);
    env->DeleteGlobalRef(a->activity);
    g_app = nullptr;
    delete a;
}

JNIEXPORT void JNICALL Java_com_mogul_snails_Native_pen(JNIEnv*, jclass, jint x, jint y, jint kind) {
    if (g_app) g_app->game.pen(x, y, Game::Pen(kind));
}

JNIEXPORT void JNICALL Java_com_mogul_snails_Native_key(JNIEnv*, jclass, jint key, jboolean down) {
    if (g_app) g_app->game.key(key, down);
}

JNIEXPORT void JNICALL Java_com_mogul_snails_Native_setMuted(JNIEnv*, jclass, jboolean muted) {
    if (g_app) g_app->muted = muted;
}

}  // extern "C"
