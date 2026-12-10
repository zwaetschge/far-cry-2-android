/* JNI host for the lifted game: runs tm_run on a big-stack thread, mirrors
 * the runtime log into logcat and a ring the UI polls, reports fatal signals
 * with the guest state of the faulting thread, hands the activity's Surface to
 * the DXVK window-system glue and forwards gamepad/keyboard input. */
#define _GNU_SOURCE
#include "tmrt.h"
#ifdef AC_LAZY_JIT
#include "ac_jit.h"
#endif
#include <jni.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <pthread.h>
#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_status[512] = "";
#define TAIL_LINES 60
static char g_tail[TAIL_LINES][256];
static int g_tail_n;
static char g_paths[4][1024];
static FILE *g_logfile;

static void log_sink(int level, const char *line) {
    int prio = level == TM_LOG_ERR ? ANDROID_LOG_ERROR : level == TM_LOG_WARN ? ANDROID_LOG_WARN : ANDROID_LOG_INFO;
    __android_log_print(prio, "FC2Recomp", "[%u] %s", tm_thread_id(), line);
    pthread_mutex_lock(&g_mu);
    snprintf(g_tail[g_tail_n % TAIL_LINES], 256, "%s", line);
    g_tail_n++;
    if (g_logfile) { fprintf(g_logfile, "[%u] %s\n", tm_thread_id(), line); fflush(g_logfile); }
    pthread_mutex_unlock(&g_mu);
}
static void status_sink(const char *line) {
    pthread_mutex_lock(&g_mu);
    snprintf(g_status, sizeof g_status, "%s", line);
    pthread_mutex_unlock(&g_mu);
}

static void on_signal(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    uintptr_t a = (uintptr_t)si->si_addr, b = (uintptr_t)g_mem_base;
    char msg[256];
    uint32_t fn = tm_cpu_bound() ? g_cur_func : 0;      /* host-only threads have no guest state */
    if (a >= b && a < b + 0x100000000ull)
        snprintf(msg, sizeof msg, "signal %d at guest address %08X in guest function %08X", sig, (unsigned)(a - b), fn);
    else
        snprintf(msg, sizeof msg, "signal %d at host address %p in guest function %08X", sig, si->si_addr, fn);
    status_sink(msg);
    TM_ERR("CRASH: %s", msg);
    tm_dump_state(msg);
    sleep(30);   /* keep the process (and status) visible for the UI poll */
    _exit(128 + sig);
}

static void fatal_hold(const char *why) {
    (void)why;
    /* keep the activity alive with the stop reason on screen */
    for (;;) pause();
}

extern const char *acGetVulkanDriverSummary(void);

static void *boot(void *arg) {
    (void)arg;
    tm_path_set_roots(g_paths[1], g_paths[2], g_paths[3]);
    char lp[1100]; snprintf(lp, sizeof lp, "%s/fc2recomp.log", g_paths[2]);
    g_logfile = fopen(lp, "w");
    TM_INFO("%s", acGetVulkanDriverSummary());
    int r = tm_run(g_paths[0]);
    tm_status("Guest entry returned %d", r);
    return NULL;
}

static void rumble_init(JNIEnv *env, jclass c);
extern void acLoadCustomVulkanDriver(const char *tempDir);
extern void tm_user32_set_screen(int w, int h);
extern void dxvkAndroidSetPreferredSize(uint32_t width, uint32_t height);

/* Patch ResolutionX="..." / ResolutionY="..." (when rw/rh > 0) and always enforce
 * AlphaToCoverage="0" in Far Cry 2's GamerProfile.xml before FarCry2.exe starts so
 * Dunia sizes its internal 3D render targets to match the Launcher resolution and
 * never renders opaque "paper" tree foliage cards under MSAA/ATOC (Issues #2 & #10). */
static void sync_gamer_profile(const char *userDir, unsigned rw, unsigned rh) {
    char path[1200], tmpPath[1216];
    snprintf(path, sizeof path, "%s/Users/Player/Documents/My Games/Far Cry 2/GamerProfile.xml", userDir);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    long sz = ftell(f);
    if (sz <= 0 || sz > (1 << 20)) { fclose(f); return; }
    rewind(f);
    char *in = (char *)malloc((size_t)sz + 1);
    if (!in) { fclose(f); return; }
    size_t nread = fread(in, 1, (size_t)sz, f);
    fclose(f);
    in[nread] = '\0';

    size_t outCap = nread + 512;
    char *out = (char *)malloc(outCap);
    if (!out) { free(in); return; }
    size_t o = 0;
    int changed = 0;
    const char *p = in;
    while (*p) {
        if (rw > 0 && rh > 0 && (strncmp(p, "ResolutionX=\"", 13) == 0 || strncmp(p, "ResolutionY=\"", 13) == 0)) {
            int isX = (p[10] == 'X');
            const char *q = p + 13;
            while (*q >= '0' && *q <= '9') q++;
            if (*q == '"') {
                char rep[64];
                int rlen = snprintf(rep, sizeof rep, "Resolution%c=\"%u\"", isX ? 'X' : 'Y', isX ? rw : rh);
                if (o + (size_t)rlen + 2 >= outCap) {
                    outCap = (o + (size_t)rlen + 512) * 2;
                    char *nb = (char *)realloc(out, outCap);
                    if (!nb) { free(out); free(in); return; }
                    out = nb;
                }
                if ((size_t)(q + 1 - p) != (size_t)rlen || memcmp(p, rep, (size_t)rlen) != 0)
                    changed = 1;
                memcpy(out + o, rep, (size_t)rlen);
                o += (size_t)rlen;
                p = q + 1;
                continue;
            }
        }
        if (strncmp(p, "AlphaToCoverage=\"", 17) == 0) {
            const char *q = p + 17;
            while (*q >= '0' && *q <= '9') q++;
            if (*q == '"') {
                const char *rep = "AlphaToCoverage=\"0\"";
                size_t rlen = 19;
                if (o + rlen + 2 >= outCap) {
                    outCap = (o + rlen + 512) * 2;
                    char *nb = (char *)realloc(out, outCap);
                    if (!nb) { free(out); free(in); return; }
                    out = nb;
                }
                if ((size_t)(q + 1 - p) != rlen || memcmp(p, rep, rlen) != 0)
                    changed = 1;
                memcpy(out + o, rep, rlen);
                o += rlen;
                p = q + 1;
                continue;
            }
        }
        if (o + 2 >= outCap) {
            outCap *= 2;
            char *nb = (char *)realloc(out, outCap);
            if (!nb) { free(out); free(in); return; }
            out = nb;
        }
        out[o++] = *p++;
    }
    out[o] = '\0';
    if (changed) {
        snprintf(tmpPath, sizeof tmpPath, "%s.tmp", path);
        FILE *wf = fopen(tmpPath, "wb");
        if (wf) {
            size_t nw = fwrite(out, 1, o, wf);
            fclose(wf);
            if (nw == o && rename(tmpPath, path) == 0) {
                __android_log_print(ANDROID_LOG_INFO, "FC2Recomp",
                    "GamerProfile.xml synced (res=%ux%u, AlphaToCoverage=0)", rw, rh);
            } else {
                unlink(tmpPath);
            }
        }
    }
    free(out);
    free(in);
}

JNIEXPORT void JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeStart(JNIEnv *env, jclass c, jstring exe, jstring game, jstring user, jstring temp) {
    (void)c;
    jstring s[4] = { exe, game, user, temp };
    for (int i = 0; i < 4; i++) { const char *u = (*env)->GetStringUTFChars(env, s[i], NULL); snprintf(g_paths[i], 1024, "%s", u); (*env)->ReleaseStringUTFChars(env, s[i], u); }
    /* Apply AC_RENDER_RES here as well as in nativeSetSurface: surfaceChanged()
     * fires while the launcher is visible (before AC_RENDER_RES is set), so
     * preferred display mode, user32 metrics and GamerProfile.xml must be synced
     * right before the game thread starts (Issues #2 & #10). */
    {
        const char *resEnv = getenv("AC_RENDER_RES");
        unsigned rw = 0, rh = 0;
        if (resEnv && sscanf(resEnv, "%ux%u", &rw, &rh) == 2 && rw >= 640 && rh >= 360) {
            /* Far Cry 2's Dunia engine rejects display modes smaller than 800x600. */
            if (rw < 800 || rh < 600) {
                __android_log_print(ANDROID_LOG_WARN, "FC2Recomp",
                    "AC_RENDER_RES %ux%u below Dunia 800x600 minimum, clamping to 1066x600", rw, rh);
                rw = 1066; rh = 600;
                setenv("AC_RENDER_RES", "1066x600", 1);
            }
            tm_user32_set_screen((int)rw, (int)rh);
            dxvkAndroidSetPreferredSize(rw, rh);
            sync_gamer_profile(g_paths[2], rw, rh);
            __android_log_print(ANDROID_LOG_INFO, "FC2Recomp",
                "render resolution applied at start: %ux%u", rw, rh);
        } else {
            dxvkAndroidSetPreferredSize(0, 0);
            sync_gamer_profile(g_paths[2], 0, 0);
        }
    }
    acLoadCustomVulkanDriver(g_paths[3]);
    /* DXVK writes its log and pipeline state cache next to the user data
     * (the process working directory is not writable on Android). */
    setenv("DXVK_LOG_PATH", g_paths[2], 1);
    setenv("DXVK_STATE_CACHE_PATH", g_paths[2], 1);
    /* Image quality on top of the game's own maximum settings: 16x anisotropic filtering (cheap on
     * mobile GPUs). A dxvk.conf given for development (DXVK_CONFIG_FILE) takes its place. */
    if (!getenv("DXVK_CONFIG_FILE")) {
        char cp[1100]; snprintf(cp, sizeof cp, "%s/dxvk-fc2.conf", g_paths[2]);
        FILE *cf = fopen(cp, "w");
        if (cf) { fputs("d3d9.samplerAnisotropy = 4\nd3d9.invariantPosition = True\nd3d9.maxFrameLatency = 2\nd3d9.floatEmulation = True\n", cf); fclose(cf); setenv("DXVK_CONFIG_FILE", cp, 1); }
    }
    /* DXVK, OpenAL Soft and the C++ runtime report on stderr, which goes nowhere
     * on Android: keep it next to the runtime log. */
    { char ep[1100]; snprintf(ep, sizeof ep, "%s/stderr.log", g_paths[2]);
      if (freopen(ep, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0); }
    tm_log_sink = log_sink;
    tm_status_sink = status_sink;
    rumble_init(env, c);
    tm_fatal_hook = fatal_hold;
    if (getenv("TM_TRACE")) tm_log_level = TM_LOG_TRACE;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = on_signal; sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGFPE, &sa, NULL);
    pthread_attr_t a; pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 256u << 20);
    pthread_t t; pthread_create(&t, &a, boot, NULL);
    pthread_attr_destroy(&a);
}

JNIEXPORT jstring JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeStatus(JNIEnv *env, jclass c) {
    (void)c;
    pthread_mutex_lock(&g_mu);
    jstring r = (*env)->NewStringUTF(env, g_status);
    pthread_mutex_unlock(&g_mu);
    return r;
}

JNIEXPORT jstring JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeLogTail(JNIEnv *env, jclass c) {
    (void)c;
    static char buf[TAIL_LINES * 258];
    pthread_mutex_lock(&g_mu);
    size_t k = 0;
    int start = g_tail_n > TAIL_LINES ? g_tail_n - TAIL_LINES : 0;
    for (int i = start; i < g_tail_n; i++) k += (size_t)snprintf(buf + k, sizeof buf - k, "%s\n", g_tail[i % TAIL_LINES]);
    buf[k] = 0;
    pthread_mutex_unlock(&g_mu);
    return (*env)->NewStringUTF(env, buf);
}

/* ---- presentation target + input ---- */
void ac_d3d9_set_window(void *window, int available); /* gfx/d3d9/d3d9_glue.cpp */
uint32_t tm_gfx_present_count(void);                /* gfx/d3d9/d3d9_glue.cpp */
void tm_user32_set_fill(int on);

JNIEXPORT void JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeSetSurface(JNIEnv *env, jclass c, jobject surface) {
    (void)c;
    ANativeWindow *w = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    if (w) {
        int ww = ANativeWindow_getWidth(w), hh = ANativeWindow_getHeight(w);
        int effW = ww, effH = hh;
        const char *resEnv = getenv("AC_RENDER_RES");
        if (resEnv && *resEnv) {
            unsigned rw = 0, rh = 0;
            if (sscanf(resEnv, "%ux%u", &rw, &rh) == 2 && rw >= 640 && rh >= 360) {
                if (rw < 800 || rh < 600) { rw = 1066; rh = 600; }
                effW = (int)rw; effH = (int)rh;
            }
        }
        tm_user32_set_screen(effW, effH);
        tm_user32_set_fill(1);          /* the game window is the whole surface */
        __android_log_print(ANDROID_LOG_INFO, "FC2Recomp", "surface %dx%d (effective %dx%d)", ww, hh, effW, effH);
        /* Ask for a steady 60 Hz (TM_REFRESH_HZ to change, 0 = leave it to the system):
         * in motion the game renders 60-75 frames per second on this class of device,
         * which a 120 Hz mode would show with uneven pacing. API 30+, looked up at run time. */
        int32_t (*set_rate)(ANativeWindow *, float, int8_t) = (int32_t (*)(ANativeWindow *, float, int8_t))dlsym(RTLD_DEFAULT, "ANativeWindow_setFrameRate");
        const char *hz = getenv("TM_REFRESH_HZ");
        float rate = hz && *hz ? (float)atof(hz) : 60.0f;
        if (set_rate && rate > 0) set_rate(w, rate, 0 /* ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT */);
    }
    ac_d3d9_set_window(w, w != NULL);               /* the DXVK window glue takes its own reference */
    if (w) {
        const char *resEnv = getenv("AC_RENDER_RES");
        unsigned rw = 0, rh = 0;
        if (resEnv && sscanf(resEnv, "%ux%u", &rw, &rh) == 2 && rw >= 640 && rh >= 360) {
            if (rw < 800 || rh < 600) { rw = 1066; rh = 600; }
            dxvkAndroidSetPreferredSize(rw, rh);
        }
        ANativeWindow_release(w);
    }
}

JNIEXPORT jint JNICALL Java_ch_plum_fc2recomp_MainActivity_nativePresentCount(JNIEnv *env, jclass c) {
    (void)env; (void)c;
    return (jint)tm_gfx_present_count();
}

JNIEXPORT void JNICALL Java_ch_plum_fc2recomp_MainActivity_nativePad(JNIEnv *env, jclass c, jint index, jboolean connected, jint buttons, jint lt, jint rt, jint lx, jint ly, jint rx, jint ry) {
    (void)env; (void)c;
    tm_input_pad_slot(index, connected ? 1 : 0, (uint32_t)buttons, lt, rt, lx, ly, rx, ry);
}

/* Vibration: XInputSetState runs on a game thread; MainActivity.onRumble(slot, low, high)
   is called on it (attached to the VM once, detached when the thread ends). */
static JavaVM *g_vm;
static jclass g_activity_class;
static jmethodID g_on_rumble;
static pthread_key_t g_jni_key;
static void jni_detach(void *p) { (void)p; if (g_vm) (*g_vm)->DetachCurrentThread(g_vm); }
static void rumble_sink(int pad, int low, int high) {
    if (!g_vm || !g_on_rumble) return;
    JNIEnv *e = NULL;
    if ((*g_vm)->GetEnv(g_vm, (void **)&e, JNI_VERSION_1_6) != JNI_OK) {
        if ((*g_vm)->AttachCurrentThread(g_vm, &e, NULL) != JNI_OK) return;
        pthread_setspecific(g_jni_key, (void *)1);
    }
    (*e)->CallStaticVoidMethod(e, g_activity_class, g_on_rumble, pad, low, high);
    if ((*e)->ExceptionCheck(e)) (*e)->ExceptionClear(e);
}
static void rumble_init(JNIEnv *env, jclass c) {
    if (g_vm) return;
    (*env)->GetJavaVM(env, &g_vm);
    g_activity_class = (jclass)(*env)->NewGlobalRef(env, c);
    g_on_rumble = (*env)->GetStaticMethodID(env, c, "onRumble", "(III)V");
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); g_on_rumble = NULL; }
    pthread_key_create(&g_jni_key, jni_detach);
    tm_rumble_sink = rumble_sink;
}

void tm_gfx_set_max_fps(int fps);   /* gfx/d3d9/d3d9_glue.cpp */
JNIEXPORT void JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeSetMaxFps(JNIEnv *env, jclass c, jint fps) {
    (void)env; (void)c;
    tm_gfx_set_max_fps(fps);
}

JNIEXPORT void JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeMouse(JNIEnv *env, jclass c, jfloat nx, jfloat ny, jint buttons, jint wheel) {
    (void)env; (void)c;
    tm_input_mouse(nx, ny, buttons, wheel);
}

JNIEXPORT void JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeKey(JNIEnv *env, jclass c, jint vk, jboolean down) {
    (void)env; (void)c;
    tm_input_key(vk, down ? 1 : 0);
}

/* Development switches (TM_WATCHDOG, TM_TRACE, DXVK_HUD, ...) passed as intent
 * extras: must be set before nativeStart. */
/* Activity paused / resumed: hold the game at its next frame and silence the audio
 * device, so the surface can be destroyed and replaced under a running game. */
void tm_wsi_pause(int paused, int wait_ms);
void tm_audio_pause(int paused);
JNIEXPORT void JNICALL Java_ch_plum_fc2recomp_MainActivity_nativePause(JNIEnv *env, jclass c, jboolean paused) {
    (void)env; (void)c;
    __android_log_print(ANDROID_LOG_INFO, "FC2Recomp", "%s", paused ? "pause" : "resume");
    tm_wsi_pause(paused ? 1 : 0, 500);
    tm_audio_pause(paused ? 1 : 0);
}

JNIEXPORT void JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeSetEnv(JNIEnv *env, jclass c, jstring k, jstring v) {
    (void)c;
    const char *ks = (*env)->GetStringUTFChars(env, k, NULL), *vs = (*env)->GetStringUTFChars(env, v, NULL);
    setenv(ks, vs, 1);
    __android_log_print(ANDROID_LOG_INFO, "FC2Recomp", "env %s=%s", ks, vs);
    (*env)->ReleaseStringUTFChars(env, k, ks); (*env)->ReleaseStringUTFChars(env, v, vs);
}

JNIEXPORT jboolean JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeIsLazyJit(JNIEnv *env, jclass c) {
    (void)env; (void)c;
#if defined(AC_LAZY_JIT) && !defined(AC_AOT_BUNDLE)
    return JNI_TRUE;
#else
    return JNI_FALSE;
#endif
}

JNIEXPORT jlongArray JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeJitStats(JNIEnv *env, jclass c) {
    (void)c;
    jlong vals[2] = { 0, 0 };
#ifdef AC_LAZY_JIT
    uint64_t comp = 0, cached = 0;
    ac_jit_stats(&comp, &cached);
    vals[0] = (jlong)comp;
    vals[1] = (jlong)cached;
#endif
    jlongArray arr = (*env)->NewLongArray(env, 2);
    if (arr) (*env)->SetLongArrayRegion(env, arr, 0, 2, vals);
    return arr;
}

JNIEXPORT jint JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeClearJitCache(JNIEnv *env, jclass c, jstring dir) {
    (void)c;
#ifdef AC_LAZY_JIT
    const char *ds = (*env)->GetStringUTFChars(env, dir, NULL);
    int n = ac_jit_clear_cache(ds);
    (*env)->ReleaseStringUTFChars(env, dir, ds);
    return (jint)n;
#else
    (void)env; (void)dir;
    return 0;
#endif
}

JNIEXPORT jstring JNICALL Java_ch_plum_fc2recomp_MainActivity_nativeVulkanDriverSummary(JNIEnv *env, jclass c) {
    (void)c;
    return (*env)->NewStringUTF(env, acGetVulkanDriverSummary());
}
