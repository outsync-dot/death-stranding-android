/*
 * android_main.c - SDL3 entry on Android for Death Stranding (Decima, Win64, D3D12).
 * SDLActivity calls SDL_main on its SDLThread with <game dir> <user dir>.
 */
#define _GNU_SOURCE
#include "w64.h"
#include "game_profile.h"
#include <SDL3/SDL.h>
#include <android/log.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <stdio.h>
#include <sys/system_properties.h>
#include <ucontext.h>
#include <unistd.h>

void *hp_wsi_set_window(ANativeWindow *window);
int hp_wsi_has_window(void);
void hp_wsi_set_screen(uint32_t w, uint32_t h);
void hp_wsi_pause(int paused, int wait_ms);
void hp_dxvk_save_pipeline_cache(void) __attribute__((weak));
void wdLoadCustomVulkanDriver(const char *tempDir);
const char *wdGetVulkanDriverSummary(void);
const char *wdGetDetectedGpu(void);
void w64_user32_set_screen(int w, int h);
void w64_user32_post_input(uint32_t msg, uint64_t wp, uint64_t lp);
void w64_user32_key_state(int vk, int down);
void w64_user32_mouse_pos(int x, int y);
void w64_user32_raw_mouse(int dx, int dy, uint16_t buttons, int16_t wheel);
void w64_user32_key(int vk, int down);
void w64_user32_click(int x, int y);
void w64_user32_hold_frames(int n);
unsigned long hp_present_count(void);
void w64_xinput_set(int idx, int connected, uint16_t buttons, uint8_t lt, uint8_t rt,
                    int16_t lx, int16_t ly, int16_t rx, int16_t ry);

extern __thread uint8_t *w64_teb;
CPU *w64_cpu(void);
const char *w64_current_hostfn(void);
int w64_user32_mode(int i, int *w, int *h);

#ifdef W64_GAME_DS
int w64_arena_fault(const void *addr, int code);        /* runtime/src/k32_sync.c */
#endif
static void on_fault(int sig, siginfo_t *si, void *uc)
{
#ifdef W64_GAME_DS
    if (sig == SIGSEGV && w64_arena_fault(si->si_addr, si->si_code)) return;       /* idle memory that was in the file */
#endif
    void *hpc = NULL;
    unsigned long long lr = 0, sp = 0;
#if defined(__aarch64__)
    if (uc) {
        const mcontext_t *mc = &((ucontext_t *)uc)->uc_mcontext;
        hpc = (void *)(uintptr_t)mc->pc;
        lr = (unsigned long long)mc->regs[30];
        sp = (unsigned long long)mc->sp;
    }
#elif defined(__x86_64__)
    if (uc) hpc = (void *)((ucontext_t *)uc)->uc_mcontext.gregs[REG_RIP];
#endif
    Dl_info dli;
    memset(&dli, 0, sizeof dli);
    const char *hsym = (hpc && dladdr(hpc, &dli) && dli.dli_sname) ? dli.dli_sname : "?";
    const char *hobj = (hpc && dli.dli_fname) ? dli.dli_fname : "?";
    uint64_t gva = 0;
    size_t goff = 0;
#ifdef W64_LAZY_JIT
    extern uint64_t w64_jit_lookup_host_pc(size_t host_pc, size_t *off_out);
    if (hpc) gva = w64_jit_lookup_host_pc((size_t)(uintptr_t)hpc, &goff);
#endif
    w64_log("[CRASH] signal %d addr=%p host_pc=%p (%s in %s) lr=%#llx sp=%#llx guest_fn=%#llx+%#zx last_hostfn=%s",
            sig, si ? si->si_addr : NULL, hpc, hsym, hobj, lr, sp,
            (unsigned long long)gva, goff, w64_current_hostfn());
    if (lr) {
        /* the caller (a null or bad function pointer leaves host_pc useless) */
        Dl_info dl2;
        memset(&dl2, 0, sizeof dl2);
        if (dladdr((void *)(uintptr_t)lr, &dl2) && dl2.dli_fbase)
            w64_log("[CRASH] lr = %s+%#llx (%s, symbol %s)", dl2.dli_fname ? dl2.dli_fname : "?",
                    (unsigned long long)(lr - (uintptr_t)dl2.dli_fbase), dl2.dli_fname ? dl2.dli_fname : "?",
                    dl2.dli_sname ? dl2.dli_sname : "?");
#ifdef W64_LAZY_JIT
        size_t lo = 0;
        uint64_t lg = w64_jit_lookup_host_pc((size_t)lr, &lo);
        if (lg) w64_log("[CRASH] lr is JIT code for guest %#llx+%#zx", (unsigned long long)lg, lo);
#endif
    }
#if defined(__aarch64__)
    if (uc) {
        /* registers, and what on the stack points into a library: the way here when the return address is gone */
        const mcontext_t *mc = &((ucontext_t *)uc)->uc_mcontext;
        for (int i = 0; i < 30; i += 6)
            w64_log("[CRASH] x%-2d %012llx %012llx %012llx %012llx %012llx %012llx", i, (unsigned long long)mc->regs[i], (unsigned long long)mc->regs[i + 1],
                    (unsigned long long)mc->regs[i + 2], (unsigned long long)mc->regs[i + 3], (unsigned long long)mc->regs[i + 4], (unsigned long long)mc->regs[i + 5]);
        int fd[2], shown = 0, zero = 0;
        if (sp && !(sp & 7) && !pipe(fd)) {
            for (int page = -1; page < 8 && shown < 40; page++) {       /* from 4 KB below: frames that just ended */
                uint64_t w[512], at = sp + (int64_t)page * 4096;
                if (write(fd[1], (void *)(uintptr_t)at, sizeof w) != (ssize_t)sizeof w || read(fd[0], w, sizeof w) != (ssize_t)sizeof w) continue;
                for (int i = 0; i < 512 && shown < 40; i++) {
                    Dl_info d;
                    if (!w[i]) { zero++; continue; }
                    if (w[i] < 0x10000 || !dladdr((void *)(uintptr_t)w[i], &d) || !d.dli_fname) continue;
                    const char *n = strrchr(d.dli_fname, '/');
                    w64_log("[CRASH]   sp%+lld: %s+%#llx %s", (long long)(at + i * 8 - sp), n ? n + 1 : d.dli_fname,
                            (unsigned long long)(w[i] - (uintptr_t)d.dli_fbase), d.dli_sname ? d.dli_sname : "");
                    shown++;
                }
            }
            w64_log("[CRASH]   (%d empty words on the stack)", zero);
        }
    }
#endif
#ifdef W64_LAZY_JIT
    { void w64_jit_sync_fault(CPU *c); if (w64_teb) w64_jit_sync_fault(w64_cpu()); }
#endif
    if (w64_teb) w64_backtrace(w64_cpu());
    fflush(stderr);
    _exit(128 + sig);
}

void w64_shutdown(int code)
{
    w64_log("[android] exit %d", code);
    _exit(code);
}

/* A property value holds at most 91 characters, so there are two: debug.wdrecomp.env, then .env2 */
static void env_from_property_named(const char *name)
{
    char v[PROP_VALUE_MAX] = "";
    __system_property_get(name, v);
    if (!v[0]) return;
    char *save = NULL;
    for (char *t = strtok_r(v, ";", &save); t; t = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(t, '=');
        if (!eq) continue;
        *eq = 0;
        setenv(t, eq + 1, 1);
        __android_log_print(ANDROID_LOG_INFO, "WDRecomp", "env %s=%s", t, eq + 1);
    }
}
static void env_from_property(void)
{
#ifdef W64_GAME_E33
    env_from_property_named("debug.e33.env");
    env_from_property_named("debug.e33.env2");
    setenv("HP_EXE_NAME", "SandFallGOG-Win64-Shipping.exe", 0);   /* vkd3d looks up its per-engine fixes by this name... */
    setenv("HP_UE", "5.4", 0);          /* ...and version; without them Nanite reads garbage lists and the GPU hangs */
    setenv("DS_PASSCLEAN", "1", 0); /* our Turnip: write the shader cache back at every render pass switch; without it the scene glows (measured; likely stale data on reused memory) */
    setenv("VKD3D_CONFIG", "adreno_7xx_extra_compat", 0);   /* also exact small half-floats; tested together with the two above */
    setenv("HP_FG", "0", 0);            /* no frame generation: its memory is needed for the level */
    setenv("HP_OPAQUE", "1", 0);         /* its picture has alpha 0: black on Android without this (vkd3d swapchain.c) */
    setenv("HP_SWAPOUT", "2", 0);       /* idle memory in a file (k32_sync.c) does this better; pushing out private memory every 3 s only makes the game read it back */
#else
    env_from_property_named("debug.wdrecomp.env");
    env_from_property_named("debug.wdrecomp.env2");
    setenv("HP_SWAPOUT", "0", 0);       /* vkd3d's own way waits before allocations while memory is short, which is always here; k32_sync.c does it in the background */
#endif
}

#ifdef W64_GAME_E33
#define APP_ID "ch.plum.e33recomp"
#else
#define APP_ID "ch.plum.dsrecomp"
#endif

static int g_rc = -1;
static void *game_thread(void *arg)
{
    (void)arg;
    if (w64_load(w64_gamedir)) { w64_log("[android] cannot load the game from %s", w64_gamedir); g_rc = 2; return NULL; }
    g_rc = w64_run_entry();
    w64_log("[android] game returned %d", g_rc);
    w64_shutdown(g_rc);
    return NULL;
}

static SDL_Window *g_win;
static SDL_AudioStream *g_astream;
static int g_ach = 2;
static pthread_mutex_t g_audio_mu = PTHREAD_MUTEX_INITIALIZER;

static void attach_surface(void)
{
    ANativeWindow *nw = SDL_GetPointerProperty(SDL_GetWindowProperties(g_win), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
    hp_wsi_set_window(nw);
    w64_log("[android] surface %p", (void *)nw);
}

#define WM_ACTIVATEAPP 0x001C

static bool SDLCALL app_lifecycle_watch(void *userdata, SDL_Event *e)
{
    (void)userdata;
    if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND) {
        if (g_astream) {
            SDL_PauseAudioStreamDevice(g_astream);
            SDL_ClearAudioStream(g_astream);
        }
        w64_user32_post_input(WM_ACTIVATEAPP, 0, 0);
        hp_wsi_pause(1, 2000);
        hp_wsi_set_window(NULL);
        if (hp_dxvk_save_pipeline_cache) hp_dxvk_save_pipeline_cache();
        w64_log("[android] paused (surface detached)");
    } else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND) {
        attach_surface();
        hp_wsi_pause(0, 0);
        if (g_astream) SDL_ResumeAudioStreamDevice(g_astream);
        w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
    }
    return true;
}

/* ---- audio: WASAPI -> single smooth SDL3 stereo float stream ---- */
static int g_dev_frames = 1024;
int w64_audio_sink_open(int rate, int channels)
{
    pthread_mutex_lock(&g_audio_mu);
    if (g_astream) {
        pthread_mutex_unlock(&g_audio_mu);
        return 0;
    }
    const char *ll_env = getenv("W64_AUDIO_LL");
    int low_latency = (ll_env && *ll_env) ? atoi(ll_env) : 1;
    SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, low_latency ? "1" : "0");
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, low_latency ? "512" : "1024");
    SDL_AudioSpec spec = { SDL_AUDIO_F32, channels, rate };
    g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    if (!g_astream && low_latency) {
        low_latency = 0;
        SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, "0");
        SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, "1024");
        g_astream = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
    }
    if (!g_astream) {
        w64_log("[android] audio: %s", SDL_GetError());
        pthread_mutex_unlock(&g_audio_mu);
        return -1;
    }
    g_ach = channels;
    SDL_AudioSpec dev_spec = { 0 };
    int dev_frames = 0;
    SDL_AudioDeviceID dev_id = SDL_GetAudioStreamDevice(g_astream);
    if (dev_id && SDL_GetAudioDeviceFormat(dev_id, &dev_spec, &dev_frames) && dev_frames > 0)
        g_dev_frames = dev_frames;
    w64_log("[android] audio opened: driver=%s dev=%dHz %dch frames=%d (req=%dHz %dch) ll=%d",
            SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
            dev_spec.freq, dev_spec.channels, g_dev_frames, rate, channels, low_latency);
    SDL_ResumeAudioStreamDevice(g_astream);
    pthread_mutex_unlock(&g_audio_mu);
    return 0;
}
void w64_audio_sink_write(const float *frames, int n) { if (g_astream) SDL_PutAudioStreamData(g_astream, frames, n * g_ach * (int)sizeof(float)); }
int w64_audio_sink_queued(void) { return g_astream ? SDL_GetAudioStreamQueued(g_astream) / (g_ach * (int)sizeof(float)) : 0; }
int w64_audio_sink_dev_frames(void) { return g_dev_frames; }

/* ---- gamepads -> XInput pad 0 (SDL hardware gamepad + on-screen PadView) ---- */
static SDL_Gamepad *g_pad;
static struct { uint16_t buttons; uint8_t lt, rt; int16_t lx, ly, rx, ry; } g_hw, g_vpad;
static pthread_mutex_t g_pad_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_sw, g_sh;

static void pad_publish(void)
{
    pthread_mutex_lock(&g_pad_mu);
    #define PICK(f) (g_vpad.f ? g_vpad.f : g_hw.f)
    w64_xinput_set(0, 1, g_hw.buttons | g_vpad.buttons,
                   g_hw.lt > g_vpad.lt ? g_hw.lt : g_vpad.lt,
                   g_hw.rt > g_vpad.rt ? g_hw.rt : g_vpad.rt,
                   PICK(lx), PICK(ly), PICK(rx), PICK(ry));
    #undef PICK
    pthread_mutex_unlock(&g_pad_mu);
}

static uint16_t xbutton(int b)
{
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return 0x1000; case SDL_GAMEPAD_BUTTON_EAST: return 0x2000;
    case SDL_GAMEPAD_BUTTON_WEST: return 0x4000; case SDL_GAMEPAD_BUTTON_NORTH: return 0x8000;
    case SDL_GAMEPAD_BUTTON_BACK: return 0x20; case SDL_GAMEPAD_BUTTON_START: return 0x10;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return 0x40; case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return 0x80;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return 0x100; case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return 0x200;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return 0x1; case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return 0x2;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return 0x4; case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return 0x8;
    }
    return 0;
}

static int16_t inv(int16_t v) { return v == -32768 ? 32767 : (int16_t)-v; }

static void gamepad_event(const SDL_Event *e)
{
    switch (e->type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        if (!g_pad) { g_pad = SDL_OpenGamepad(e->gdevice.which); w64_log("[android] gamepad %s", g_pad ? SDL_GetGamepadName(g_pad) : "?"); }
        break;
    case SDL_EVENT_GAMEPAD_REMOVED:
        if (g_pad && SDL_GetGamepadID(g_pad) == e->gdevice.which) { SDL_CloseGamepad(g_pad); g_pad = NULL; memset(&g_hw, 0, sizeof g_hw); }
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        uint16_t m = xbutton(e->gbutton.button);
        if (e->gbutton.down) g_hw.buttons |= m; else g_hw.buttons &= (uint16_t)~m;
        break;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        int16_t v = e->gaxis.value;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX: g_hw.lx = v; break;
        case SDL_GAMEPAD_AXIS_LEFTY: g_hw.ly = inv(v); break;
        case SDL_GAMEPAD_AXIS_RIGHTX: g_hw.rx = v; break;
        case SDL_GAMEPAD_AXIS_RIGHTY: g_hw.ry = inv(v); break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: g_hw.lt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: g_hw.rt = (uint8_t)(v > 0 ? v >> 7 : 0); break;
        }
        break;
    }
    default: return;
    }
    pad_publish();
}

JNIEXPORT void JNICALL Java_ch_plum_wdrecomp_WdActivity_nativeSetPad(JNIEnv *env, jclass cls, jint buttons, jint lt, jint rt,
                                                                       jint lx, jint ly, jint rx, jint ry)
{
    (void)env; (void)cls;
    pthread_mutex_lock(&g_pad_mu);
    g_vpad.buttons = (uint16_t)buttons; g_vpad.lt = (uint8_t)lt; g_vpad.rt = (uint8_t)rt;
    g_vpad.lx = (int16_t)lx; g_vpad.ly = (int16_t)ly; g_vpad.rx = (int16_t)rx; g_vpad.ry = (int16_t)ry;
    pthread_mutex_unlock(&g_pad_mu);
    pad_publish();
}

static void *tap_thread(void *arg)
{
    uint64_t packed = (uint64_t)(uintptr_t)arg;
    int px = (int)(uint32_t)(packed & 0xFFFFFFFFu);
    int py = (int)(uint32_t)(packed >> 32);
    w64_user32_click(px, py);
    return NULL;
}

/* "Check graphics driver" (DriverCheck.java, process ":check"): gfx/hp_drvcheck.c writes the report */
extern void hp_driver_check(const char *path, const char *gpu, const char *driver) __attribute__((weak));
JNIEXPORT void JNICALL Java_ch_plum_wdrecomp_DriverCheck_nativeRun(JNIEnv *env, jclass cls, jstring juser, jstring jtmp)
{
    (void)cls;
    char tmp[1024] = "", p[1200];
    const char *u = (*env)->GetStringUTFChars(env, juser, NULL), *t = (*env)->GetStringUTFChars(env, jtmp, NULL);
    if (u) { snprintf(w64_userdir, 1024, "%s", u); (*env)->ReleaseStringUTFChars(env, juser, u); }
    if (t) { snprintf(tmp, sizeof tmp, "%s", t); (*env)->ReleaseStringUTFChars(env, jtmp, t); }
    snprintf(p, sizeof p, "%s/driver_check.log", w64_userdir);
    unlink(p);
    setenv("W64_LOGFILE", p, 1);
    snprintf(p, sizeof p, "%s/driver_check_vkd3d.log", w64_userdir);
    unlink(p);
    setenv("VKD3D_LOG_FILE", p, 1);
    setenv("VKD3D_DEBUG", "warn", 1);
    setenv("VKD3D_SHADER_CACHE_PATH", "0", 1);   /* leave the game's shader cache alone */
    static uint8_t altstack[1 << 16];
    stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack };
    sigaltstack(&ss, NULL);
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_fault;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    wdLoadCustomVulkanDriver(tmp);
    snprintf(p, sizeof p, "%s/driver_report.txt", w64_userdir);
    if (hp_driver_check) hp_driver_check(p, wdGetDetectedGpu(), wdGetVulkanDriverSummary());
}

JNIEXPORT void JNICALL Java_ch_plum_wdrecomp_WdActivity_nativeTap(JNIEnv *env, jclass cls, jfloat x, jfloat y)
{
    (void)env; (void)cls;
    int px = (int)(x * (float)(g_sw > 0 ? g_sw : 1280));
    int py = (int)(y * (float)(g_sh > 0 ? g_sh : 720));
    uint64_t packed = (uint64_t)(uint32_t)px | ((uint64_t)(uint32_t)py << 32);
    pthread_t th;
    if (pthread_create(&th, NULL, tap_thread, (void *)(uintptr_t)packed) == 0) pthread_detach(th);
}

JNIEXPORT void JNICALL Java_ch_plum_wdrecomp_WdActivity_nativeLook(JNIEnv *env, jclass cls, jfloat dx, jfloat dy)
{
    (void)env; (void)cls;
    int mx = (int)(dx * (float)(g_sw > 0 ? g_sw : 1280) * 1.2f);
    int my = (int)(dy * (float)(g_sh > 0 ? g_sh : 720) * 1.2f);
    if (mx || my) w64_user32_raw_mouse(mx, my, 0, 0);
}

extern void w64_jit_stats(uint64_t *compiled_out, uint64_t *cached_out) __attribute__((weak));
extern uint64_t hp_native_present_count(void) __attribute__((weak));
extern void hp_d3d12_stats(uint64_t *pso, uint64_t *rt) __attribute__((weak));

JNIEXPORT jlongArray JNICALL Java_ch_plum_wdrecomp_WdActivity_nativeBootStats(JNIEnv *env, jclass cls)
{
    (void)cls;
    uint64_t comp = 0, cached = 0;
    if (w64_jit_stats) w64_jit_stats(&comp, &cached);
    uint64_t presents = hp_native_present_count ? hp_native_present_count() : 0;
    /* D3D12 (Death Stranding): pipelines compiled, render-target binds, and the pipeline count of
     * an earlier launch (saved once the game starts drawing) for a percentage */
    uint64_t pso = 0, rt = 0;
    static long long total = -1;
    static int saved;
    if (hp_d3d12_stats) hp_d3d12_stats(&pso, &rt);
    char tp[1100];
    snprintf(tp, sizeof tp, "%s/shader_pipeline_total.txt", w64_userdir);
    if (total < 0) {
        FILE *f = fopen(tp, "r");
        total = 0;
        if (f) { if (fscanf(f, "%lld", &total) != 1) total = 0; fclose(f); }
    }
    /* the warm-up is over once the game draws and no pipeline has been created for 15 s */
    static uint64_t last_pso;
    static struct timespec last_change;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (pso != last_pso || !last_change.tv_sec) { last_pso = pso; last_change = now; }
    long long quiet_ms = (now.tv_sec - last_change.tv_sec) * 1000LL + (now.tv_nsec - last_change.tv_nsec) / 1000000;
    if (!saved && rt >= 30 && pso > 0 && quiet_ms >= 15000) {
        /* keep the largest count seen: a launch that stops early (debug switches) must not shrink it */
        FILE *f = (long long)pso > total ? fopen(tp, "w") : NULL;
        if (f) { fprintf(f, "%llu\n", (unsigned long long)pso); fclose(f); }
        w64_log("[shaders] warm-up finished: %llu pipelines (saved as the total for the next launch)", (unsigned long long)pso);
        saved = 1;
    }
    jlong vals[7] = { (jlong)comp, (jlong)cached, (jlong)presents, (jlong)pso, (jlong)rt, (jlong)total, (jlong)quiet_ms };
    jlongArray out = (*env)->NewLongArray(env, 7);
    if (out) (*env)->SetLongArrayRegion(env, out, 0, 7, vals);
    return out;
}

JNIEXPORT void JNICALL Java_ch_plum_wdrecomp_WdActivity_nativeKey(JNIEnv *env, jclass cls, jint vk, jboolean down)
{
    (void)env; (void)cls;
    if (vk) w64_user32_key((int)vk, down ? 1 : 0);
}

static int vk_from_scancode(int sc)
{
    if (sc >= 4 && sc <= 29) return 'A' + (sc - 4);
    if (sc >= 30 && sc <= 38) return '1' + (sc - 30);
    if (sc == 39) return '0';
    if (sc >= 58 && sc <= 69) return 0x70 + (sc - 58);
    switch (sc) {
    case 40: return 0x0D; case 41: return 0x1B; case 42: return 0x08; case 43: return 0x09; case 44: return 0x20;
    case 45: return 0xBD; case 46: return 0xBB; case 47: return 0xDB; case 48: return 0xDD; case 49: return 0xDC;
    case 51: return 0xBA; case 52: return 0xDE; case 53: return 0xC0; case 54: return 0xBC; case 55: return 0xBE;
    case 56: return 0xBF; case 57: return 0x14;
    case 73: return 0x2D; case 74: return 0x24; case 75: return 0x21; case 76: return 0x2E; case 77: return 0x23;
    case 78: return 0x22; case 79: return 0x27; case 80: return 0x25; case 81: return 0x28; case 82: return 0x26;
    case 224: case 228: return 0x11;
    case 225: case 229: return 0x10;
    case 226: case 230: return 0x12;
    }
    return 0;
}

static void key(const SDL_KeyboardEvent *k)
{
    int vk = vk_from_scancode(k->scancode);
    if (vk) w64_user32_key(vk, k->type == SDL_EVENT_KEY_DOWN);
}

static void mkdirs(const char *path)
{
    char buf[1400];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; mkdir(buf, 0777); *p = '/'; }
    }
    mkdir(buf, 0777);
}

#ifdef W64_GAME_E33
/* Engine switches that save memory. The game removes this file, so it is written
 * at every start; an Engine.ini whose first line starts with ";keep" is left alone.
 *  - used upload buffers are freed after 100 MB instead of 1 GB, large uploads get a buffer of their own size
 *  - the shadow page pool as one texture: vkd3d cannot map tiles to it here and would allocate it twice (512 MB)
 *  - descriptor heap: 400000 slots instead of 1000000 (about 93000 used)
 * The last three, only on devices with less than 9 GB of RAM, do cost quality (half the memory for 3D models, virtual textures and Lumen lighting; about 700 MB). */
static void e33_engine_ini(void)
{
    static const char *sub[] = { "C", "Users", "Player", "AppData", "Local", "Sandfall", "Saved", "Config", "Windows" };
    char p[1400], first[8] = ""; size_t i; FILE *f;
    snprintf(p, sizeof p, "%s", w64_userdir);
    for (i = 0; i < sizeof sub / sizeof *sub; i++)
    { size_t n = strlen(p); snprintf(p + n, sizeof p - n, "/%s", sub[i]); mkdir(p, 0777); }
    { size_t n = strlen(p); snprintf(p + n, sizeof p - n, "/Engine.ini"); }
    if ((f = fopen(p, "r"))) { if (!fgets(first, 6, f)) first[0] = 0; fclose(f); if (!strcmp(first, ";keep")) return; }
    if (!(f = fopen(p, "w"))) return;
    fputs("[SystemSettings]\n"
          "d3d12.UploadHeap.BigBlock.MaxAllocationSize=2097152\n"
          "d3d12.UploadAllocator.PendingDeleteSizeForceFlushInGB=0.1\n"
          "r.Shadow.Virtual.AllocatePagePoolAsReservedResource=0\n"
          "D3D12.GlobalResourceDescriptorHeapSize=400000\n"
          "D3D12.OnlineDescriptorHeapSize=200000\n"
          "RHI.TransientAllocator.MinimumHeapSize=32\n", f);
    if ((long long)sysconf(_SC_PHYS_PAGES) * sysconf(_SC_PAGESIZE) < 9ll << 30)     /* 8 GB devices only */
        fputs("r.Nanite.Streaming.StreamingPoolSize=256\n"
              "r.VT.PoolSizeScale=0.5\n"
              "r.LumenScene.SurfaceCache.AtlasSize=2048\n", f);
    fclose(f);
}
#endif

__attribute__((visibility("default"))) int SDL_main(int argc, char *argv[])
{
    env_from_property();
    snprintf(w64_gamedir, sizeof w64_gamedir, "%s", argc > 1 ? argv[1] : "/sdcard/Android/data/" APP_ID "/files/game");
    snprintf(w64_userdir, sizeof w64_userdir, "%s", argc > 2 ? argv[2] : "/sdcard/Android/data/" APP_ID "/files/user");
    mkdir(w64_userdir, 0777);
    setenv("DXVK_STATE_CACHE_PATH", w64_userdir, 0);
    setenv("DXVK_LOG_PATH", w64_userdir, 0);
    {
        const char *mcache_env = getenv("WD_MESA_CACHE_DIR");
        char mcache[1200];
        if (mcache_env && *mcache_env)
            snprintf(mcache, sizeof mcache, "%s", mcache_env);
        else
            snprintf(mcache, sizeof mcache, "%s/mesa_cache", w64_userdir);
        mkdirs(mcache);
        setenv("MESA_SHADER_CACHE_DIR", mcache, 0);
        /* Mesa keeps its disk cache OFF by default on Android (util/disk_cache_os.c:
         * disk_cache_enabled), so without this Turnip recompiles every pipeline on every launch:
         * vkd3d-proton's own cache only holds DXIL->SPIR-V and leaves the GPU code to the driver */
        setenv("MESA_SHADER_CACHE_DISABLE", "false", 0);
        setenv("MESA_SHADER_CACHE_MAX_SIZE", "4G", 0);
        setenv("XDG_CACHE_HOME", mcache, 0);
    }
    /* Enable hardware robustBufferAccess/robustness2 for D3D11 out-of-bounds read safety.
     * Keep full DXVK render-pass barriers & store ops (disable RE2-specific RP_OPT/TBDR_OPT
     * shortcuts) so the engine's deferred/shadow/readback passes never corrupt GMEM tiles. */
    setenv("HP_DXVK_NO_ROBUST", "0", 0);
    setenv("HP_DXVK_RP_OPT", "0", 0);
    setenv("HP_DXVK_TBDR_OPT", "0", 0);
    setenv("HP_DXVK_NO_INVPOS", "0", 0);
    /* vkd3d: back only 256K slots of a shader-visible CBV/SRV/UAV heap (Death Stranding asks for two 1M-slot heaps,
     * 183 MB of GPU memory each, and uses ~6K); HP_DESC_HEAP_CAP=0 in debug.wdrecomp.env turns it off */
#ifndef W64_GAME_E33
    setenv("HP_DESC_HEAP_CAP", "262144", 0);
#endif
    /* Frame generation (vkd3d swapchain.c, libbloodframe.so): the MAKO-FG model (MAKO FG by Eugenio Segala,
     * CC BY-NC 4.0, non-commercial use only) ships in the APK's assets; Bloodframe reads it from a directory,
     * so copy it out to <userdir>/mako-fg. HP_FG=0 in debug.wdrecomp.env turns frame generation off. */
    {
        static const char *const files[] = { "weights.bin", "transport.spv", "LICENSE-MAKO-FG.txt" };
        char dir[1100], path[1200], src[64];
        int ok = 1;
        snprintf(dir, sizeof dir, "%s/mako-fg", w64_userdir);
        mkdir(dir, 0777);
        for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
            size_t n = 0;
            void *data;
            struct stat st;
            snprintf(src, sizeof src, "mako-fg/%s", files[i]);
            snprintf(path, sizeof path, "%s/%s", dir, files[i]);
            if (!(data = SDL_LoadFile(src, &n))) { if (i < 2) ok = 0; continue; }
            if (stat(path, &st) != 0 || (size_t)st.st_size != n) {
                FILE *f = fopen(path, "wb");
                if (!f || fwrite(data, 1, n, f) != n) ok = 0;
                if (f) fclose(f);
            }
            SDL_free(data);
        }
        if (ok) setenv("HP_FG_MODEL", dir, 0);
        /* Lossless Scaling frame generation: the player's own Lossless.dll, copied from their Steam
         * install into <userdir>. Bloodframe then runs the real LSFG 3.1 shaders instead of MAKO-FG. */
        {
            char dllp[1200];
            snprintf(dllp, sizeof dllp, "%s/Lossless.dll", w64_userdir);
            if (access(dllp, R_OK) == 0) setenv("HP_FG_DLL", dllp, 0);
        }
    }
    {
        char errp[1200];
        snprintf(errp, sizeof errp, "%s/stderr.log", w64_userdir);
        if (freopen(errp, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);
    }
    {
        static uint8_t altstack[1 << 16];
        stack_t ss = { .ss_sp = altstack, .ss_size = sizeof altstack };
        sigaltstack(&ss, NULL);
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sa.sa_sigaction = on_fault;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigaction(SIGSEGV, &sa, NULL);
        sigaction(SIGBUS, &sa, NULL);
        sigaction(SIGILL, &sa, NULL);
        sigaction(SIGFPE, &sa, NULL);
        sigaction(SIGABRT, &sa, NULL);
    }
    if (!getenv("DXVK_CONFIG_FILE")) {
        const char *fe0 = getenv("W64_FPS_CAP");
        int fcap0 = (fe0 && atoi(fe0) == 30) ? 30 : 60;
        char confp[1200];
        snprintf(confp, sizeof confp, "%s/dxvk.conf", w64_userdir);
        FILE *cf = fopen(confp, "w");
        if (cf) {
            fprintf(cf,
                "d3d11.disableMsaa = True\n"
                "d3d11.relaxedBarriers = False\n"
                "d3d11.floatControls = False\n"
                "dxvk.numCompilerThreads = %d\n"
                "dxgi.maxFrameLatency = %d\n",
                (fcap0 <= 30) ? 2 : 3,
                (fcap0 <= 30) ? 2 : 3);
            fclose(cf);
            setenv("DXVK_CONFIG_FILE", confp, 0);
        }
    }
    char logp[1200];
    snprintf(logp, sizeof logp, "%s/runtime.log", w64_userdir);
    {   /* keep the log of the run before: people often start the game again before they export the log */
        char prev[1200];
        snprintf(prev, sizeof prev, "%s/runtime.prev.log", w64_userdir);
        if (rename(logp, prev)) unlink(logp);
    }
    setenv("W64_LOGFILE", logp, 0);
    if (getenv("W64_TRACE")) w64_trace = atoi(getenv("W64_TRACE"));
    { extern int g_eh_trace; if (getenv("W64_EH_TRACE")) g_eh_trace = 1; }
#ifdef W64_GAME_E33
    e33_engine_ini();
#endif
    if (chdir(w64_gamedir)) {}

    /* Load selected Vulkan driver (Auto Adreno-6xx/legacy-7xx Turnip / System / Custom user .zip/.so) BEFORE DXVK init. */
    const char *vk_tmp = getenv("WD_VK_TEMP_DIR");
    wdLoadCustomVulkanDriver(vk_tmp ? vk_tmp : w64_userdir);

    SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeLeft LandscapeRight");
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) { w64_log("[android] SDL_Init: %s", SDL_GetError()); return 1; }
    g_win = SDL_CreateWindow(W64_GAME_TITLE, 0, 0, SDL_WINDOW_FULLSCREEN);
    if (!g_win) { w64_log("[android] SDL_CreateWindow: %s", SDL_GetError()); return 1; }
    SDL_GetWindowSizeInPixels(g_win, &g_sw, &g_sh);
    const char *rs = getenv("W64_RENDER_SIZE");
    if (rs) sscanf(rs, "%dx%d", &g_sw, &g_sh);
    if (g_sw < g_sh) { int t = g_sw; g_sw = g_sh; g_sh = t; }
    const char *fps_env = getenv("W64_FPS_CAP");
    int fps_cap = (fps_env && atoi(fps_env) == 30) ? 30 : 60;
    const char *preset = getenv("W64_GFX_PRESET");
    if (!preset || !*preset) preset = "balanced";
    w64_user32_set_screen(g_sw, g_sh);
    hp_wsi_set_screen((uint32_t)g_sw, (uint32_t)g_sh);
    char scr[32];
    snprintf(scr, sizeof scr, "%dx%d", g_sw, g_sh);
    setenv("W64_SCREEN", scr, 1);

    /* Self-describing startup diagnostic header (also persisted for 1-Tap Copy Log). */
    w64_log("[diag] GPU: %s", wdGetDetectedGpu());
    w64_log("[diag] %s", wdGetVulkanDriverSummary());
    w64_log("[diag] Render: %dx%d | Preset: %s | FPS cap: %d | JIT: wdjit-v1", g_sw, g_sh, preset, fps_cap);
    w64_log("[diag] Game: %s | User: %s | Saves: %s", w64_gamedir, w64_userdir,
            getenv("W64_SAVEDIR") ? getenv("W64_SAVEDIR") : "(default)");
    {
        char diagp[1200];
        snprintf(diagp, sizeof diagp, "%s/last_diag.txt", w64_userdir);
        FILE *df = fopen(diagp, "w");
        if (df) {
            fprintf(df, "GPU: %s\n%s\nRender: %dx%d | Preset: %s | FPS: %d | JIT: wdjit-v1\n",
                    wdGetDetectedGpu(), wdGetVulkanDriverSummary(), g_sw, g_sh, preset, fps_cap);
            fclose(df);
        }
    }
    attach_surface();
    SDL_AddEventWatch(app_lifecycle_watch, NULL);
    pad_publish();

    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);
    pthread_t th;
    if (pthread_create(&th, &at, game_thread, NULL)) { w64_log("[android] pthread_create failed"); return 1; }

    for (;;) {
        SDL_Event e;
        if (!SDL_WaitEvent(&e)) break;
        switch (e.type) {
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP:
            key(&e.key);
            break;
        case SDL_EVENT_GAMEPAD_ADDED: case SDL_EVENT_GAMEPAD_REMOVED: case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP: case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            gamepad_event(&e);
            break;
        case SDL_EVENT_WINDOW_RESTORED:
        case SDL_EVENT_WINDOW_SHOWN:
        case SDL_EVENT_WINDOW_EXPOSED:
            if (!hp_wsi_has_window()) {
                attach_surface();
                if (hp_wsi_has_window()) {
                    hp_wsi_pause(0, 0);
                    w64_user32_post_input(WM_ACTIVATEAPP, 1, 0);
                }
            }
            break;
        case SDL_EVENT_TERMINATING:
        case SDL_EVENT_QUIT:
            w64_shutdown(0);
            break;
        default:
            break;
        }
    }
    return 0;
}
