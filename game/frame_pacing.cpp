// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * frame_pacing.cpp -- the game's vblank clock against the display.
 *
 * The game waits for a vblank after each frame and steps its race by the
 * vblanks since the last one, so the clock's rate is its frame rate limit.
 *
 *   Frame rate limit 60    60 frames a second at the most. On an Android
 *       screen that has 120 Hz the clock runs at 120 and a frame shows for
 *       two vblanks or more: one that is a little late waits 1/120 s, not
 *       1/60 (Legion Tab: 200 frames of 29-40 ms in a race's last minute
 *       became 5 to 24).
 *   Frame rate limit Display    in a race, the display's own rate. Android
 *       runs a screen at 60 until it is asked for more, so its fastest mode
 *       is asked for.
 *
 * The clock is a least time a frame shows for, not a grid (vblank_clock,
 * main.cpp): a frame that has had it gets its vblank as it is done, and the
 * clock goes on from there.
 *
 * Outside a race the limit is always 60: the front end moves its screens by
 * the frame, not by time, and ran too fast above it.
 *
 * HDFURY_VBLANK_HZ=<hz> fixes the clock instead, everywhere, and
 * HDFURY_MIN_VBLANKS=<n> the least vblanks a frame shows for (developer aids).
 */
#include "frame_pacing.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "game_screen.h"

#ifdef __ANDROID__
#include <android/native_window.h>
#include <jni.h>
#endif

namespace {
#ifdef __ANDROID__
/* The display's rate now, then every rate it has at this resolution
 * (HdfuryActivity.displayRates). Empty if Android would not say. */
std::vector<float> display_rates()
{
    std::vector<float> out;
    JNIEnv* env = (JNIEnv*)SDL_GetAndroidJNIEnv();
    jobject act = env ? (jobject)SDL_GetAndroidActivity() : nullptr;
    if (!act) return out;
    jclass cls = env->GetObjectClass(act);
    if (jmethodID m = env->GetStaticMethodID(cls, "displayRates", "()[F")) {
        jfloatArray a = (jfloatArray)env->CallStaticObjectMethod(cls, m);
        if (a && !env->ExceptionCheck()) {
            out.resize((size_t)env->GetArrayLength(a));
            env->GetFloatArrayRegion(a, 0, (jsize)out.size(), out.data());
        }
        if (a) env->DeleteLocalRef(a);
    }
    if (env->ExceptionCheck()) { env->ExceptionClear(); out.clear(); }
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(act);
    return out;
}

/* The display's rate, having asked for the one wanted: the fastest, or 120.
 * Asked again for each new window (the app came back to the screen). Android
 * may refuse (battery saver), so what it runs at is what counts. */
double display_hz(SDL_Window* w, bool fastest)
{
    const std::vector<float> rates = display_rates();
    if (rates.empty()) return 60.0;
    float want = 0;
    for (size_t i = 1; i < rates.size(); i++)
        if (fastest ? rates[i] > want : std::fabs(rates[i] - 120.0f) < 1.0f) want = rates[i];
    static void* asked = nullptr;
    void* nw = SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
    if (nw && nw != asked && want > 0) {
        asked = nw;
        const int r = ANativeWindow_setFrameRateWithChangeStrategy((ANativeWindow*)nw, want,
            ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE, ANATIVEWINDOW_CHANGE_FRAME_RATE_ALWAYS);
        fprintf(stderr, "[pacing] asked the display for %.0f Hz (it runs at %.0f)%s\n", want, rates[0], r ? ": refused" : "");
    }
    return rates[0];
}
#else
double display_hz(SDL_Window* w, bool)
{
    SDL_DisplayID d = SDL_GetDisplayForWindow(w);
    if (!d) d = SDL_GetPrimaryDisplay();
    const SDL_DisplayMode* m = d ? SDL_GetCurrentDisplayMode(d) : nullptr;
    return m && m->refresh_rate > 0 ? m->refresh_rate : 60.0;
}
#endif
}  // namespace

void hdfury_pacing_tick(SDL_Window* w)
{
    static double set_hz = 0;
    static unsigned set_min = 0;
    double hz = 60.0;
    unsigned min_vblanks = 1;
    static const char* fixed = getenv("HDFURY_VBLANK_HZ");
    static const char* fixed_min = getenv("HDFURY_MIN_VBLANKS");
    static const char* limit = getenv("HDFURY_REFRESH");
    static const bool to_display = limit && !strcmp(limit, "display");
    if (fixed && atof(fixed) > 0) {
        hz = atof(fixed);
        if (fixed_min && atoi(fixed_min) > 0) min_vblanks = (unsigned)atoi(fixed_min);
    } else {
        static double display = 60.0;
        static Uint64 next = 0;
        if (SDL_GetTicks() >= next) {   /* it can change: a slow answer, battery saver, another screen */
            next = SDL_GetTicks() + 1000;
            display = display_hz(w, to_display);
        }
        if (to_display) {
            if (hdfury_racing()) hz = display;
        }
#ifdef __ANDROID__
        else if (std::fabs(display - 120.0) < 1.0) {
            hz = display;
            min_vblanks = 2;
        }
#endif
    }
    hz = std::min(std::max(hz, 30.0), 240.0);
    if (std::fabs(hz - set_hz) < 0.01 && min_vblanks == set_min) return;
    set_hz = hz;
    set_min = min_vblanks;
    hdfury_set_vblank(hz, min_vblanks);
    fprintf(stderr, "[pacing] vblank %.2f Hz, a frame for %u at the least\n", hz, min_vblanks);
}
