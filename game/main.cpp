/*
 * hdfury-recomp entry point. Adapted from ps3recomp's templates/project/main.cpp
 * (MIT, Copyright (c) 2026 Ned Heller / sp00nznet); changes: Vulkan backend
 * selected first on every platform, window title.
 *
 * ps3recomp game project -- entry point template.
 *
 * This is the runner. It boots a lifted title through the toolkit's PPU
 * scaffold: allocate the flat guest VM, load the PPU ELF named on the command
 * line, register the lifted function table and the HLE NID handlers, start a
 * frame clock, and dispatch the entry OPD.
 *
 * The scaffold does the work; nothing below reimplements it. ppu_load_elf,
 * ppu_recomp_register, ppu_hle_init, ppu_sysprx_register, ppu_fs_register,
 * lv2_init_syscalls and ppu_run all come from the toolkit, compiled into this
 * project from PS3RECOMP_DIR (see CMakeLists.txt). What is left here is the
 * part a port owns: which backend to present through, how the frame clock is
 * paced, and whatever diagnostics the title turns out to need.
 *
 * runtime/ppu/tests/boot_main.cpp in the toolkit is the same boot in its
 * fully-instrumented form -- crash filter, hang watchdog, guest-PC sampling
 * profiler. Read it when a boot goes wrong; copy from it what the title
 * needs. It is deliberately not what a fresh project starts with.
 *
 * The one part that IS duplicated from it is the frame clock below, because a
 * port is expected to change its pacing and a shared one would be the wrong
 * shape for that. It was copied faithfully, comments and all. If a pacing bug
 * is fixed in one of the two, look at the other.
 *
 * This builds on Windows, macOS and Linux. CI builds and runs it against the
 * boot smoke title on the last two, and compile-checks it against clang-cl on
 * the first (tools/check_ppu_scaffold.py).
 */

/* The lifter's generated header, which declares ppu_context and the function
 * table. It comes first: everything below is written against that struct. */
#include "ppu_recomp.h"
#include "frame_pacing.h"

/* The Win32 names -- Sleep, GetTickCount64, CreateThread, InterlockedIncrement,
 * VirtualAlloc, the scalar typedefs -- from one place. On Windows this is a
 * passthrough to <windows.h>; off Windows the toolkit's shim supplies the same
 * names over pthreads and mmap, so the call sites below are written once. */
#include "win32_compat.h"

#include "ps3emu/guest_host_thread.h"
#include "port_extension.h"   /* optional build extensions (PORT_EXTENSIONS) */
#include "data_paths.h"       /* where the game's files are */
#include "shader_prep.h"
#include "shader_job.h"
#include "rsx_render_scale.h"        /* display-sized targets at another size */
#include "game_screen.h"      /* preparing the shaders ahead of time */
#include "hdfury/ui/shell.h"   /* the window and the menus */
#include "hdfury/ui/game_menu.h"   /* the menu over the game */
#include "hdfury/ui/settings.h"    /* the player's settings */
#include "hdfury/ui/dev_script.h"   /* scripted input (developer aid) */
extern "C" void cellPad_hold_input(int hold);
extern "C" void cellPad_mask_buttons(unsigned mask);
extern "C" void cellAudio_host_mute(int mute);
extern "C" void cellAudioOut_host_stereo_only(int on);
extern "C" void cellAudio_host_volume(float volume);
extern "C" void cellPad_rumble_enable(int on);
#include <chrono>
#include <thread>
#include <SDL3/SDL.h>
#ifdef __ANDROID__
/* main() below becomes SDL_main, exported from libmain.so: SDL's Java
 * activity calls it on its own thread once the window exists. */
#include <SDL3/SDL_main.h>
void hdfury_android_init();   /* android_host.cpp: folders and the log */
/* android_saves.cpp: the save mirror */
#include <string>
void hdfury_android_saves_start(const std::string& local_dir, const std::string& chosen);
void hdfury_android_saves_folder(const std::string& chosen);
void hdfury_android_saves_flush();
#endif

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <functional>
#include <string>
#include <system_error>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include "guest_arena.h"   /* the 4 GB aligned guest arena, see alloc_guest_vm */
#endif

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>   /* the main thread's run loop, see run_guest */
#include <pthread.h>
#endif

#ifdef _WIN32
/* timeBeginPeriod: <windows.h> arrives with WIN32_LEAN_AND_MEAN set, which
 * excludes the multimedia timer API, so it is asked for by name -- and after
 * windows.h, since timeapi.h uses UINT. No shim exists off Windows because
 * there is nothing to shim: the 15.6 ms default timer granularity this works
 * around is a Windows problem. */
#include <timeapi.h>
#endif

/* ---------------------------------------------------------------------------
 * What the scaffold gives this file
 * -----------------------------------------------------------------------*/
extern "C" {
uint32_t ppu_load_elf(const char* path);      /* ELF -> guest RAM, returns entry OPD */
void     ppu_recomp_register(void);           /* generated: lifted table -> address map */
void     ppu_hle_init(void);                  /* firmware import NID -> HLE handler */
void     ppu_sysprx_register(void);           /* boot-critical CRT (sys_initialize_tls, ...) */
void     ppu_fs_register(void);               /* cellFs over the real game directory */
void     lv2_init_syscalls(void);             /* the lv2 syscall table */
int      ppu_run(uint32_t entry_opd, uint32_t stack_top);

/* This project's own: load whatever real system PRX modules the title needs
 * into guest RAM and register their exports. stubs.cpp has the empty version
 * a game with no lifted PRX wants. */
void     ps3_load_prx_modules(void);

extern const char* ppu_vfs_root;              /* host dir the PS3 mount points map into */
void     ps3_host_quit(const char* why);      /* cellSysutil.c: REQUEST_EXITGAME, then exit 0 */

/* sys_ppu_thread.c: the main thread's stack, as sys_ppu_thread_get_stack_information
 * reports it. Left at 0 it names VM_STACK_BASE, the first created thread's stack. */
extern uint32_t g_ppu_main_stack_addr;
extern uint32_t g_ppu_main_stack_size;

/* The status the guest handed to sys_process_exit. A title that exits that way
 * never returns through ppu_run, so this is only read on the path where the
 * entry function unwound instead. */
extern int     g_sys_process_exit_called;
extern int32_t g_sys_process_exit_code;

/* Host-provided symbols the runtime and the HLE libraries link against. */
uint8_t* vm_base = nullptr;
extern uint32_t ppu_vm_size;                  /* ppu_loader.cpp: the OOB guard */

/* Guest-callback dispatch. g_ps3_guest_caller is the hook the HLE runtime
 * calls back into recompiled code through -- cellSysutil events and the GCM
 * vblank/flip handlers. ppu_guest_call does the OPD -> dispatch. */
typedef void (*ps3_guest_caller_fn)(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                    uint64_t, uint64_t, uint64_t, uint64_t);
extern ps3_guest_caller_fn g_ps3_guest_caller;
uint64_t ppu_guest_call(uint32_t, uint64_t, uint64_t, uint64_t, uint64_t,
                        uint64_t, uint64_t, uint64_t, uint64_t);

/* The GCM half of the frame clock. */
void     cellGcmTickVBlank(void);
void     cellGcmTickFlip(void);
int      cellGcm_take_flip_pending(void);
void     cellGcm_rsx_process_fifo(void);      /* drain get -> put */
void     cellGcm_fifo_kick_wait(unsigned ms); /* idle wait, woken by a kick */
unsigned cellGcm_flip_request_count(void);
}

/* ---------------------------------------------------------------------------
 * RSX present backend
 * -----------------------------------------------------------------------*/
/* hdfury-recomp: Vulkan on every platform (docs/PLAN.md). The template's
 * D3D12 / Metal / null selection is kept behind it, so a build without
 * PS3RECOMP_RSX_VULKAN (e.g. to A/B a rendering bug against D3D12) still works.
 * All backends expose the same three entry points, so the frame clock below is
 * backend-agnostic. */
#if defined(PS3RECOMP_RSX_VULKAN)
extern "C" int  rsx_vulkan_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_vulkan_backend_present(void);
extern "C" int  rsx_vulkan_backend_pump_messages(void);
#  define rsx_backend_init    rsx_vulkan_backend_init
#  define rsx_backend_present rsx_vulkan_backend_present
#  define rsx_backend_pump    rsx_vulkan_backend_pump_messages
#  define RSX_BACKEND_NAME    "Vulkan"
#elif defined(_WIN32)
extern "C" int  rsx_d3d12_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_d3d12_backend_present(void);
extern "C" int  rsx_d3d12_backend_pump_messages(void);
#  define rsx_backend_init    rsx_d3d12_backend_init
#  define rsx_backend_present rsx_d3d12_backend_present
#  define rsx_backend_pump    rsx_d3d12_backend_pump_messages
#  define RSX_BACKEND_NAME    "D3D12"
#elif defined(__APPLE__)
extern "C" int  rsx_metal_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_metal_backend_present(void);
extern "C" int  rsx_metal_backend_pump_messages(void);
#  define rsx_backend_init    rsx_metal_backend_init
#  define rsx_backend_present rsx_metal_backend_present
#  define rsx_backend_pump    rsx_metal_backend_pump_messages
#  define RSX_BACKEND_NAME    "Metal"
#else
extern "C" int  rsx_null_backend_init(uint32_t w, uint32_t h, const char* title);
extern "C" void rsx_null_backend_present(void);
extern "C" int  rsx_null_backend_pump_messages(void);
#  define rsx_backend_init    rsx_null_backend_init
#  define rsx_backend_present rsx_null_backend_present
#  define rsx_backend_pump    rsx_null_backend_pump_messages
#  define RSX_BACKEND_NAME    "null (headless software)"
#endif

/* ---------------------------------------------------------------------------
 * Configuration
 * -----------------------------------------------------------------------*/
/* The flat VM must span every region the PS3 memory map uses, not just the
 * game image: sys_ppu_thread_create puts thread stacks at 0xD0000000, so a
 * smaller arena makes every spawned thread's stack access out of bounds. */
#define VM_SIZE       0x100010000ull   /* the full 32-bit guest space + a 64K guard */
#define STACK_TOP     0x0FF00000u      /* main-thread stack, below the 0x10000000 segment */
#define STACK_SIZE    0x00100000u      /* what the main thread is told it has */
/* The picture's size and shape (Settings, Display: Resolution and Aspect
 * ratio; docs/RENDERER.md, "Resolution and aspect ratio"), from
 * HDFURY_RESOLUTION -- 720, 1080 (the default), 1440, 2160 or any line
 * count, "display" (the screen's), or <w>x<h> -- and HDFURY_ASPECT: 16:9
 * (the default), 16:10, 21:9, any <a>:<b> or number, or "display".
 *
 * The game renders for the display mode the console reports: 720p for 720
 * lines or fewer, else 1080p (also the window's first size). Its
 * display-shaped targets are drawn at the chosen size instead
 * (rsx_render_scale.h), and the race camera follows the shape. */
extern "C" void cellVideoOut_set_resolution(uint8_t resolutionId);   /* cellVideoOut.c */
struct RenderShape {
    bool game_1080 = true;
    uint32_t w = 1920, h = 1080;   /* the host size of the display-shaped targets */
    float aspect = 16.0f / 9.0f;   /* the race camera's */
};

/* The primary display's desktop size in pixels; false without one. */
static bool display_pixels(uint32_t* w, uint32_t* h)
{
    const bool was = SDL_WasInit(SDL_INIT_VIDEO) != 0;
    if (!was && !SDL_InitSubSystem(SDL_INIT_VIDEO)) return false;
    const SDL_DisplayID d = SDL_GetPrimaryDisplay();
    const SDL_DisplayMode* m = d ? SDL_GetDesktopDisplayMode(d) : nullptr;
    bool ok = false;
    if (m && m->w > 0 && m->h > 0) {
        const float pd = m->pixel_density > 0 ? m->pixel_density : 1.0f;
        *w = (uint32_t)lroundf((float)m->w * pd);
        *h = (uint32_t)lroundf((float)m->h * pd);
        if (*w < *h) std::swap(*w, *h);   /* a handheld that reports itself upright */
        ok = true;
    }
    if (!was) SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return ok;
}

static const RenderShape& render_shape()
{
    static const RenderShape shape = [] {
        RenderShape r;
        const char* res = getenv("HDFURY_RESOLUTION");
        const char* asp = getenv("HDFURY_ASPECT");
        const bool want_display = (res && !strcmp(res, "display")) || (asp && !strcmp(asp, "display"));
        uint32_t dw = 0, dh = 0;
        const bool have_display = want_display && display_pixels(&dw, &dh);
        if (want_display && !have_display) fprintf(stderr, "[boot] render: no display to match; 1080 lines, 16:9\n");

        double aspect = 16.0 / 9.0;
        if (asp && !strcmp(asp, "display")) {
            if (have_display) aspect = (double)dw / (double)dh;
        } else if (asp && *asp) {
            double a = 0, b = 0;
            if (sscanf(asp, "%lf:%lf", &a, &b) == 2 && a > 0 && b > 0) aspect = a / b;
            else if (atof(asp) > 0) aspect = atof(asp);
            if (a == 21 && b == 9) aspect = 64.0 / 27.0;   /* 21:9 as screens have it: 2560x1080, 5120x2160 */
        }
        aspect = (std::min)((std::max)(aspect, 1.25), 3.6);   /* 5:4 to 32:9 */

        uint32_t w = 0, h = 1080;
        unsigned ew = 0, eh = 0;
        if (res && sscanf(res, "%ux%u", &ew, &eh) == 2 && ew > 0 && eh > 0) {
            w = ew;   /* a size given outright: its own shape */
            h = eh;
            aspect = (double)ew / (double)eh;
        } else if (res && !strcmp(res, "display")) {
            if (have_display) h = dh;
        } else if (res && atoi(res) > 0) {
            h = (uint32_t)atoi(res);
        }
        h = (std::min)((std::max)(h, 360u), 4320u);
        if (!w) w = (uint32_t)lround((double)h * aspect / 2.0) * 2;   /* even */
        w = (std::min)((std::max)(w, 320u), 16384u);
        r.game_1080 = h > 720;
        r.w = w;
        r.h = h;
        r.aspect = (float)aspect;
        return r;
    }();
    return shape;
}
static bool display_1080() { return render_shape().game_1080; }

/* ---------------------------------------------------------------------------
 * Frame clock
 * -----------------------------------------------------------------------*/
/* On real hardware the RSX raises a vblank interrupt about 60 times a second
 * and that is what drives the game's frame loop. With no RSX it is synthesized
 * here: a host thread calls cellGcmTickVBlank/TickFlip, which invoke the
 * handlers the guest registered, and drains the GCM FIFO. Without this the
 * title initialises, registers its handlers and then waits forever.
 *
 * The ticks are driven off real elapsed time rather than off how long present()
 * took. A hidden or occluded window makes present block hard, and pacing the
 * ticks behind it paces the whole game behind it. */
static volatile LONG g_frames_presented = 0;

/* Frames handed to the backend at a guest FLIP boundary -- one per frame the
 * guest actually finished. The presents made before the guest's first flip, so
 * a fresh window is not left blank through a long boot, carry no guest frame
 * and are deliberately not counted. */
extern "C" unsigned ppu_boot_frames_presented(void)
{
    return (unsigned)g_frames_presented;
}

/* HDFURY_FPS=1: once a second, presents per second and how much of that second
 * the present call itself took (it blocks on the GPU and the swapchain). */
static ULONGLONG g_present_ms_total = 0;
static volatile LONGLONG g_last_present_qpc;

extern "C" void hdfury_tl(char kind, uint32_t a, uint32_t b);   /* frame_timeline.cpp */
void hdfury_jm_trace_start();   /* jm_trace.cpp */
extern "C" const char* volatile g_gcm_drain_why;   /* the last drain pass: why it stopped */
extern "C" volatile uint32_t g_gcm_drain_bytes;    /* and how far it got */
/* A drain pass, on the frame timeline. */
static void drain_fifo(void)
{
    hdfury_tl('D', cellGcm_flip_request_count(), 0);
    cellGcm_rsx_process_fifo();
    /* b: the stop reason's first letter (caught-up, flip, parked, early...)
     * in the top byte, the bytes consumed below it. */
    hdfury_tl('d', cellGcm_flip_request_count(), (uint32_t)(unsigned char)g_gcm_drain_why[0] << 24 | (g_gcm_drain_bytes & 0xFFFFFFu));
}

static void present_guest_frame(void)
{
    const ULONGLONG t0 = GetTickCount64();
    /* HDFURY_PRESENT_LOG=1: every present: when (us), how long it blocked (us)
     * and the guest flip it shows. */
    static int plog = -1;
    if (plog < 0) plog = getenv("HDFURY_PRESENT_LOG") ? 1 : 0;
    static LARGE_INTEGER freq; LARGE_INTEGER a, b;
    if (plog) { if (!freq.QuadPart) QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&a); }
    hdfury_tl('P', cellGcm_flip_request_count(), 0);
    rsx_backend_present();
    hdfury_tl('p', cellGcm_flip_request_count(), 0);
    if (plog) {
        QueryPerformanceCounter(&b);
        fprintf(stderr, "[present] t=%lld dur=%lld flip=%u\n", (long long)(a.QuadPart * 1000000 / freq.QuadPart),
                (long long)((b.QuadPart - a.QuadPart) * 1000000 / freq.QuadPart), (unsigned)cellGcm_flip_request_count());
    }
    g_present_ms_total += GetTickCount64() - t0;
    { LARGE_INTEGER q; QueryPerformanceCounter(&q); g_last_present_qpc = q.QuadPart; }
    /* This thread increments and guest threads read, so interlocked rather
     * than a volatile ++, which on arm64 is neither atomic nor a fence. */
    InterlockedIncrement(&g_frames_presented);
}

/* HDFURY_HITCH=1: where this thread (it drains the RSX queue and presents) is
 * when more than 20 ms pass without a present: its call stack every ms, as
 * RVAs in hdfury.exe, innermost first ("[hitch] <ms since present> <module> <rvas>");
 * symbolize offline. Windows only (it walks the x64 unwind tables). */
#ifdef _WIN32
static HANDLE g_frame_thread = NULL;
static DWORD WINAPI hitch_sampler(LPVOID)
{
    LARGE_INTEGER f; QueryPerformanceFrequency(&f);
    const uintptr_t base = (uintptr_t)GetModuleHandleA(NULL);
    for (;;) {
        Sleep(1);
        LARGE_INTEGER n; QueryPerformanceCounter(&n);
        const LONGLONG last = g_last_present_qpc;
        const double ms = last ? (n.QuadPart - last) * 1000.0 / f.QuadPart : 0;
        if (ms < 20) continue;
        DWORD64 fr[10]; int nf = 0; DWORD64 top = 0;
        if (SuspendThread(g_frame_thread) == (DWORD)-1) continue;
        CONTEXT u; memset(&u, 0, sizeof u); u.ContextFlags = CONTEXT_FULL;
        if (GetThreadContext(g_frame_thread, &u)) {   /* nothing here may allocate: the thread may hold the heap lock */
            top = u.Rip;
            for (int k = 0; k < 40 && u.Rip && nf < 10; k++) {
                if (u.Rip >= base && u.Rip < base + 0x10000000ull) fr[nf++] = u.Rip - base;
                DWORD64 ib = 0; PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(u.Rip, &ib, NULL);
                if (!fe) { if (!u.Rsp) break; u.Rip = *(DWORD64*)u.Rsp; u.Rsp += 8; }
                else { PVOID hd = NULL; DWORD64 est = 0; RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, u.Rip, fe, &u, &hd, &est, NULL); }
            }
        }
        ResumeThread(g_frame_thread);
        char path[MAX_PATH] = "?"; HMODULE m = NULL;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)top, &m);
        if (m) GetModuleFileNameA(m, path, sizeof path);
        const char* sl = strrchr(path, 92);
        char line[400]; int o = snprintf(line, sizeof line, "[hitch] %.0f %s", ms, sl ? sl + 1 : path);
        for (int k = 0; k < nf; k++) o += snprintf(line + o, sizeof line - o, " %llx", (unsigned long long)fr[k]);
        fprintf(stderr, "%s\n", line);
    }
}
#endif

/* The vblank (HDFURY_VBLANK_THREAD, on unless 0). WipEout HD paces itself from
 * its vblank handler: it counts vblanks, releases the label its next flip
 * waits on, and stamps the time it uses as the frame's duration. Ticked from
 * the drain-and-present loop (every 16 ms by a 15.6 ms clock, from a thread
 * that blocks in present) and delivered whenever a guest thread next reached
 * an HLE call, the handler ran several ms early or late each frame, and the
 * game's physics took that as uneven frame times: the ships jittered. Here a
 * thread of its own ticks on an exact 60 Hz grid (high-resolution timer, then
 * a short spin) and runs the handler itself at once, as the PS3's interrupt
 * thread does. */
extern "C" void ppu_gcm_pump(void);
extern "C" void* cellGcm_fifo_kick_event(void);
static volatile LONG g_vblank_thread = 0;

/* The menu over the game is open (run_windowed): no vblanks, no flips, no
 * FIFO drain, so the game waits where it is, as it would for a stalled RSX;
 * the frame clock shows the last frame again with the menu on it. */
static std::atomic<int> g_menu_paused{0};
/* The vblank rate: the PS3's 60 Hz, or the display's (Settings, Display,
 * Frame rate limit: HDFURY_REFRESH=display), or HDFURY_VBLANK_HZ. The game
 * steps its world by the vblanks since its last frame, capped near 1/30 s
 * (docs/PLAN.md, phase 6), so a faster clock gives more frames of the same
 * real-time race. Set by frame_pacing.cpp, from the main loop. */
static std::atomic<double> g_vblank_hz{60.0};
extern "C" void cellGcm_set_refresh_hz(double hz);   /* patch 0065: flips may complete that often */
extern "C" void cellGcm_set_flip_min_vblanks(unsigned n);   /* patch 0080 */
extern "C" int cellGcm_flip_gate_armed(void);                 /* patch 0086 */
extern "C" void (*volatile g_gcm_flip_gate_hook)(void);
static std::atomic<unsigned> g_vblank_min{1};
static HANDLE g_gate_event;      /* the walker has come to a flip */
void hdfury_set_vblank(double hz, unsigned min_vblanks)   /* frame_pacing.h */
{
    g_vblank_hz = hz;
    g_vblank_min = min_vblanks ? min_vblanks : 1;
    cellGcm_set_refresh_hz(hz);
    cellGcm_set_flip_min_vblanks(min_vblanks);
}
extern "C" int rsx_vulkan_backend_present_again(void);
static void vblank_clock(void*)
{
    SetThreadDescription(GetCurrentThread(), L"vblank");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
#ifdef _WIN32
    HANDLE t = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
#else
    HANDLE t = CreateWaitableTimerW(NULL, FALSE, NULL);   /* the compat timer is already fine-grained */
#endif
    LARGE_INTEGER f, n; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&n);
    /* How long before the tick to stop sleeping and spin, in seconds. Off
     * Windows the timer is good to well under 0.1 ms, and a millisecond of
     * spinning before each tick was a tenth of a core at 120 Hz. */
#ifdef _WIN32
    const double spin = 0.001;
#else
    const double spin = 0.0002;
#endif
    /* A frame that has had its least time gets its tick as the walker comes to
     * its flip, and the clock goes on from there; one that is early waits for
     * the grid as before, so the rate is still the limit. On the grid alone a
     * frame of 12.4 ms waited for 18.2 at 165 Hz: 3.9 ms a frame of the
     * drawing thread. The game's step is the time its handler stamps, so a
     * tick off the grid gives the frame its true length.
     * HDFURY_FRAME_HOLD=1: the grid alone. */
    const char* hold = getenv("HDFURY_FRAME_HOLD");
    const bool follow = !(hold && *hold == '1');
    if (follow) {
        g_gate_event = CreateEventW(NULL, FALSE, FALSE, NULL);
        g_gcm_flip_gate_hook = [] { SetEvent(g_gate_event); };
    }
    double period = (double)f.QuadPart / g_vblank_hz.load();
    double next = (double)n.QuadPart + period, opened = 0;   /* opened: the last tick a held walker went on at */
    for (;;) {
        period = (double)f.QuadPart / g_vblank_hz.load();   /* the rate may change (the display's, the menus') */
        QueryPerformanceCounter(&n);
        double at = next;
        if (follow && cellGcm_flip_gate_armed()) {
            const double least = opened + g_vblank_min.load() * period;
            if (least < at) at = least;
        }
        const double left = at - (double)n.QuadPart;
        if (left > f.QuadPart * spin * 1.5 && t) {   /* sleep to just before, then spin */
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)((left - f.QuadPart * spin) * 1e7 / f.QuadPart);
            if (SetWaitableTimer(t, &due, 0, NULL, NULL, FALSE)) {
                const HANDLE h[2] = { t, g_gate_event };
                /* woken for a flip: look again, it may be due sooner */
                if (follow && WaitForMultipleObjects(2, h, FALSE, INFINITE) == WAIT_OBJECT_0 + 1) continue;
                if (!follow) WaitForSingleObject(t, INFINITE);
            }
        }
        for (;;) { QueryPerformanceCounter(&n); if ((double)n.QuadPart >= at) break; YieldProcessor(); }
        const bool early = at < next;
        if (g_menu_paused.load(std::memory_order_acquire)) { next = (early ? (double)n.QuadPart : next) + period; if (early) Sleep(1); continue; }   /* paused: no vblank */
        if (cellGcm_flip_gate_armed()) opened = (double)n.QuadPart;
        hdfury_tl('V', early, 0);
        cellGcmTickVBlank();
        cellGcmTickFlip();
        ppu_gcm_pump();
        SetEvent((HANDLE)cellGcm_fifo_kick_event());   /* a walker held at a flip goes on now */
        next = (early ? (double)n.QuadPart : next) + period;
        if ((double)n.QuadPart - next > 4 * period) next = (double)n.QuadPart + period;   /* stalled: resync */
    }
}

/* HDFURY_VBL_PROBE=1 (diagnostic): the time stamp WipEout's vblank handler
 * stores for its frame (struct at *(0x733B4C), u64 timebase at +0), logged
 * each time it changes: "[vblstamp] <delta ms>". */
static void vbl_probe(void*)
{
    extern uint8_t* vm_base;
    uint64_t last = 0;
    for (;;) {
        Sleep(1);
        const uint8_t* q = vm_base + 0x733B4C;
        const uint32_t sp = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3];
        if (!sp || sp >= 0x40000000u) continue;
        const uint8_t* b = vm_base + sp;
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v = v << 8 | b[i];
        if (v != last) { if (last && v > last) fprintf(stderr, "[vblstamp] %.2f\n", (double)(v - last) / 79800.0); last = v; }
    }
}

static DWORD WINAPI frame_clock(LPVOID)
{
    SetThreadDescription(GetCurrentThread(), L"rsx frame");   /* drains the FIFO, presents */
    if (getenv("HDFURY_VBL_PROBE")) ps3_guest_host_thread_start(vbl_probe, NULL);
    {
        const char* e = getenv("HDFURY_VBLANK_THREAD");
        if (!(e && *e == '0')) {
            g_vblank_thread = 1;
            ps3_guest_host_thread_start(vblank_clock, NULL);
            fprintf(stderr, "[vblank] own thread, exact 60 Hz, handler delivered at the tick\n");
        }
    }
#ifdef _WIN32
    if (getenv("HDFURY_HITCH")) {
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_frame_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
        CloseHandle(CreateThread(NULL, 0, hitch_sampler, NULL, 0, NULL));
    }
#endif
    const char* title = getenv("PS3_TITLE");
    if (!title || !*title) title = "WipEout HD Fury (recomp)";

    const bool hd = display_1080();
    int rsx_ok = (rsx_backend_init(hd ? 1920 : 1280, hd ? 1080 : 720, title) == 0);
    fprintf(stderr, "[rsx] %s backend init %s\n", RSX_BACKEND_NAME, rsx_ok ? "OK" : "FAILED");

    unsigned  last_flip = 0;
    ULONGLONG next_tick = GetTickCount64();

    for (;;) {
        /* Wait on the FIFO kick event, not a flat Sleep(4): the runtime
         * signals it when the guest needs the walker now (a dry fence queue,
         * a ring recycle, and, opted in, an SPU write of put). Nothing kicks:
         * the same 4 ms. GCM_FIFO_KICK=0 restores the plain sleep. */
        cellGcm_fifo_kick_wait(4);
        if (g_menu_paused.load(std::memory_order_acquire)) {
            /* The menu is open: the last frame again, with the menu on it, ~60 Hz
             * (the window's own pace), and the close request still heard. */
            if (rsx_ok) {
                rsx_vulkan_backend_present_again();
                if (rsx_backend_pump() != 0) { rsx_ok = 0; ps3_host_quit("window closed"); }
            }
            Sleep(12);
            next_tick = GetTickCount64();
            continue;
        }
        ULONGLONG now = GetTickCount64();

        int fired = 0;
        while ((long long)(now - next_tick) >= 0 && fired < 240) {
            if (!g_vblank_thread) { cellGcmTickVBlank(); cellGcmTickFlip(); }
            /* Present a pending flip BEFORE draining any further. The flip
             * fires at a get==put frame boundary on the guest thread, so the
             * batch held right now is exactly the completed frame; presenting
             * after the drain races the guest's next-frame writes and shows a
             * mixed one. */
            if (rsx_ok && cellGcm_take_flip_pending()) {
                present_guest_frame();
                last_flip = cellGcm_flip_request_count();
            }
            /* Drain the FIFO every tick. This is what writes the RSX sync-fence
             * labels the game's per-frame logic blocks on, so it has to keep
             * advancing at 60 Hz even while present() throttles. */
            if (rsx_ok) drain_fifo();
            next_tick += 16;             /* ~60 Hz */
            fired++;
        }
        if (fired >= 240) next_tick = now;   /* fell too far behind -- resync */
        if (auto poll = port_extension()->frame_poll) poll();

        /* Drain at the outer cadence too, not only on the 16 ms tick: titles
         * fence every render pass on a label the drain writes, and one wave of
         * those at 16 ms apiece paces the guest into single-figure frame rates.
         * The real RSX writes them in microseconds. */
        if (rsx_ok) {
            if (cellGcm_take_flip_pending()) {
                present_guest_frame();
                last_flip = cellGcm_flip_request_count();
            }
            drain_fifo();

            if (rsx_backend_pump() != 0) {
                rsx_ok = 0;              /* window closed */
                /* ...so quit, as the console's Quit Game does, instead of
                 * leaving the game running with no window. */
                ps3_host_quit("window closed");
                continue;
            }
            /* Present on a guest flip. A present on a fixed clock can catch the
             * drain mid-frame and flash a partial one. Before the first flip
             * present freely, so the window is not blank during boot. */
            unsigned fc = cellGcm_flip_request_count();
            if (fc != last_flip) {
                /* This flip is also the pending one: left set, the next pass
                 * would present it a second time. HDFURY_PRESENT_TWICE=1
                 * keeps the old behaviour. */
                static int twice = -1;
                if (twice < 0) { const char* e = getenv("HDFURY_PRESENT_TWICE"); twice = e && *e == '1'; }
                if (!twice) cellGcm_take_flip_pending();
                present_guest_frame();
                last_flip = fc;
            } else if (fc == 0) {
                rsx_backend_present();
            }
        }

        static int fps_on = -1;
        if (fps_on < 0) fps_on = getenv("HDFURY_FPS") ? 1 : 0;
        if (fps_on) {
            static ULONGLONG last_ms = 0; static LONG last_frames = 0; static ULONGLONG last_present_ms = 0;
            const ULONGLONG t = GetTickCount64();
            if (!last_ms) last_ms = t;
            if (t - last_ms >= 1000) {
                const LONG f = g_frames_presented;
                fprintf(stderr, "[fps] %.1f presents/s, %.0f%% of the time inside present\n",
                        (f - last_frames) * 1000.0 / (double)(t - last_ms),
                        100.0 * (double)(g_present_ms_total - last_present_ms) / (double)(t - last_ms));
                last_ms = t; last_frames = f; last_present_ms = g_present_ms_total;
            }
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------------
 * VFS root
 * -----------------------------------------------------------------------*/
/* Derive the directory holding PS3_GAME from the EBOOT path
 * <root>/PS3_GAME/USRDIR/EBOOT.elf -> <root>. $PS3_VFS_ROOT overrides. */
static char s_vfs_root[1024];

static void derive_vfs_root(const char* eboot)
{
    const char* env = getenv("PS3_VFS_ROOT");
    if (env && *env) { ppu_vfs_root = env; return; }

    strncpy(s_vfs_root, eboot, sizeof s_vfs_root - 1);
    for (char* p = s_vfs_root; *p; p++) if (*p == '\\') *p = '/';
    /* strip EBOOT.elf, USRDIR and PS3_GAME */
    for (int i = 0; i < 3; i++) { char* s = strrchr(s_vfs_root, '/'); if (s) *s = 0; }
    if (!s_vfs_root[0]) strcpy(s_vfs_root, ".");
    ppu_vfs_root = s_vfs_root;
}

/* ---------------------------------------------------------------------------
 * Guest VM
 * -----------------------------------------------------------------------*/
#ifdef _WIN32
/* Demand-paging for the flat VM: reserve the whole 4 GB guest space, which
 * costs no commit, and commit each 64 KB page on first access. Every 32-bit
 * guest offset is then valid, so a garbage guest pointer reads zero instead of
 * killing the process. Faults outside the arena fall through untouched. */
static LONG WINAPI vm_commit_veh(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
        ULONG_PTR fault = ep->ExceptionRecord->ExceptionInformation[1];
        uintptr_t base  = (uintptr_t)vm_base;
        if (vm_base && fault >= base && fault < base + VM_SIZE) {
            void* page = (void*)(fault & ~(uintptr_t)0xFFFF);
            if (VirtualAlloc(page, 0x10000, MEM_COMMIT, PAGE_READWRITE))
                return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
#endif

static bool alloc_guest_vm(void)
{
#ifdef _WIN32
    AddVectoredExceptionHandler(1, vm_commit_veh);
    vm_base = (uint8_t*)VirtualAlloc(NULL, VM_SIZE, MEM_RESERVE, PAGE_READWRITE);
    ppu_vm_size = 0;              /* the whole space is backed; no OOB guard needed */
#else
    /* No vectored exception handlers off Windows, so the arena is mapped up
     * front and lazily backed by the OS: only pages the title touches cost
     * anything. It spans the whole 32-bit space plus the guard, as on Windows.
     * It used to stop below 0xE0000000, but the raw SPU windows (local store
     * and problem-state registers, runtime/spu/spu_raw.c) live from there up.
     * Every load and store a title made into one was reported as an
     * out-of-bounds access and dropped, so a raw SPU was never loaded or
     * started, and sys_raw_spu_create, which clears the registers through
     * vm_base directly, wrote past the end of the mapping. With the whole
     * space backed, ppu_vm_size 0 also gives the loader's bounds check the
     * one-compare fast path Windows already has.
     *
     * mmap, not calloc: vm_commit() hands vm_base + addr to mprotect, which
     * takes page-aligned addresses only. glibc serves an allocation this big
     * from its own mmap chunk and returns a pointer 16 bytes past the page
     * start, so every commit failed with EINVAL and sys_memory_allocate
     * answered ENOMEM to every call. And 4 GB aligned, not merely page
     * aligned: the HLE recovers guest addresses by truncating host pointers
     * to 32 bits, as vm_init() guarantees for the toolkit's own arena (see
     * guest_arena.h). */
    vm_base = guest_arena_map(VM_SIZE);
    ppu_vm_size = 0;              /* the whole space is backed; no OOB guard needed */
    if (vm_base && ((uintptr_t)vm_base & 0xFFFFFFFFu)) {
        fprintf(stderr, "guest arena at %p is not 4 GB aligned\n", (void*)vm_base);
        guest_arena_unmap(vm_base, VM_SIZE);
        vm_base = nullptr;
    }
#endif
    return vm_base != nullptr;
}

/* ---------------------------------------------------------------------------
 * Main
 * -----------------------------------------------------------------------*/
static void harness_guest_caller(uint32_t opd, uint64_t a0, uint64_t a1,
                                 uint64_t a2, uint64_t a3, uint64_t a4,
                                 uint64_t a5, uint64_t a6, uint64_t a7)
{
    ppu_guest_call(opd, a0, a1, a2, a3, a4, a5, a6, a7);
}

/* ---------------------------------------------------------------------------
 * Running the guest
 * -----------------------------------------------------------------------*/
#if defined(__APPLE__)
/* AppKit only runs on the process's main thread. The Metal backend creates
 * its window and pumps its events with dispatch_sync onto the main queue
 * when it is called from any other thread, as it is from the frame clock.
 * With the guest on the main thread nothing ever serviced that queue: the
 * frame clock blocked in its first rsx_backend_init, no vblank or flip was
 * ever delivered and the FIFO never drained. A title that waits for a flip
 * hangs there. So the guest runs on a thread of its own, with the same
 * 256 MB host stack every guest thread gets (sys_ppu_thread.c), and the
 * main thread turns the run loop until ppu_run returns. Headless runs never
 * touch the main queue, which is why CI does not see the difference. */
struct guest_run { uint32_t entry, stack_top; int rc; volatile int done; };

static void* guest_thread(void* arg)
{
    guest_run* g = (guest_run*)arg;
    g->rc = ppu_run(g->entry, g->stack_top);
    __atomic_store_n(&g->done, 1, __ATOMIC_RELEASE);
    CFRunLoopStop(CFRunLoopGetMain());
    return nullptr;
}

static int run_guest(uint32_t entry, uint32_t stack_top)
{
    static guest_run g;
    g.entry = entry; g.stack_top = stack_top; g.rc = 0; g.done = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256u * 1024u * 1024u);
    pthread_t th;
    int err = pthread_create(&th, &attr, guest_thread, &g);
    pthread_attr_destroy(&attr);
    if (err != 0) {
        fprintf(stderr, "[boot] could not start the guest thread (%d)\n", err);
        return -1;
    }
    /* Short slices: CFRunLoopStop only ends a run that is already going. */
    while (!__atomic_load_n(&g.done, __ATOMIC_ACQUIRE))
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    pthread_join(th, nullptr);
    return g.rc;
}
#else
static int run_guest(uint32_t entry, uint32_t stack_top) { return ppu_run(entry, stack_top); }
#endif

/* Registered with atexit when an extension has a stop callback; the flag keeps
 * it to one call even if exit is reached twice. */
static void port_extension_stop_once(void)
{
    static std::atomic<bool> stopped{false};
    if (stopped.exchange(true)) return;
    if (auto stop = port_extension()->stop) stop();
}

extern "C" void cellGame_init_from_paramsfo(const char* sfo_path);  /* libs/system/cellGame.c */

#ifdef _WIN32
#include <tlhelp32.h>
#include <intrin.h>
#include <map>
#include <vector>
#include <algorithm>
#include <filesystem>
#include <string>
/* HDFURY_THREAD_CPU=<seconds>: every <seconds>, the busiest threads of this
 * process by CPU time over the interval, with their names. Reads thread times
 * only (nothing is suspended), so it does not disturb the game. Two figures:
 * GetThreadTimes (charged per clock tick: a thread that runs in short bursts
 * many times a second can be over- or under-charged a lot) and, in brackets,
 * QueryThreadCycleTime against the TSC (cycles actually run). */
/* Audio threads at high host priority (HDFURY_AUDIO_PRIO=0 turns it off). The
 * game's MultiStream mixer keeps only 2-4 blocks (~10-20 ms) ahead of the
 * output in its 8-block port ring; on a busy desktop a stall that long left
 * the ring empty when playback reached it -- a click or gap, ~60 late blocks
 * a second in a race. On the PS3 that chain is real-time; here the threads
 * that make up the chain (the SPU mixer and the PPU "Audio MS Update Thread")
 * get the scheduler's priority instead. Threads are found by name, so this
 * re-scans every 2 s to catch them as they start. */
static DWORD WINAPI hdfury_audio_prio(LPVOID)
{
    const DWORD pid = GetCurrentProcessId();
    std::map<DWORD, bool> done;
    for (;;) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap != INVALID_HANDLE_VALUE) {
            THREADENTRY32 te; te.dwSize = sizeof te;
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                if (te.th32OwnerProcessID != pid || done.count(te.th32ThreadID)) continue;
                HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION | THREAD_SET_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
                if (!h) continue;
                PWSTR w = NULL; std::string name;
                if (SUCCEEDED(GetThreadDescription(h, &w)) && w) {
                    for (PWSTR q = w; *q && name.size() < 64; q++) name += (char)(*q < 128 ? *q : '?');
                    LocalFree(w);
                }
                if (name == "spu job" || name == "ppu Audio MS Update Thread") {
                    if (SetThreadPriority(h, THREAD_PRIORITY_HIGHEST)) {
                        done[te.th32ThreadID] = true;
                        fprintf(stderr, "[audio-prio] %s (tid %lu) -> highest\n", name.c_str(), (unsigned long)te.th32ThreadID);
                    }
                }
                CloseHandle(h);
            }
            CloseHandle(snap);
        }
        Sleep(2000);
    }
    return 0;
}

static DWORD WINAPI hdfury_thread_cpu(LPVOID arg)
{
    const int secs = atoi((const char*)arg) > 0 ? atoi((const char*)arg) : 10;
    std::map<DWORD, unsigned long long> prev, prevc;
    unsigned long long tsc0 = __rdtsc();
    const DWORD pid = GetCurrentProcessId();
    for (;;) {
        Sleep((DWORD)secs * 1000u);
        struct Row { double pct, cyc; DWORD tid; std::string name; };
        std::vector<Row> rows;
        std::map<DWORD, unsigned long long> now, nowc;
        const unsigned long long tsc1 = __rdtsc(), dtsc = tsc1 - tsc0; tsc0 = tsc1;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) continue;
        THREADENTRY32 te; te.dwSize = sizeof te;
        for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
            if (te.th32OwnerProcessID != pid) continue;
            HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
            if (!h) continue;
            FILETIME c, e, k, u;
            if (GetThreadTimes(h, &c, &e, &k, &u)) {
                const unsigned long long t =
                    ((unsigned long long)k.dwHighDateTime << 32 | k.dwLowDateTime) +
                    ((unsigned long long)u.dwHighDateTime << 32 | u.dwLowDateTime);
                now[te.th32ThreadID] = t;
                ULONG64 cy = 0; QueryThreadCycleTime(h, &cy); nowc[te.th32ThreadID] = cy;
                auto itc = prevc.find(te.th32ThreadID);
                const double cyc = itc != prevc.end() && cy > itc->second && dtsc ? 100.0 * (double)(cy - itc->second) / (double)dtsc : 0.0;
                auto it = prev.find(te.th32ThreadID);
                if (it != prev.end() && t > it->second) {
                    std::string name;
                    PWSTR w = NULL;
                    if (SUCCEEDED(GetThreadDescription(h, &w)) && w) {
                        for (PWSTR q = w; *q && name.size() < 40; q++) name += (char)(*q < 128 ? *q : '?');
                        LocalFree(w);
                    }
                    rows.push_back({100.0 * (double)(t - it->second) / ((double)secs * 1e7), cyc, te.th32ThreadID, name});
                }
            }
            CloseHandle(h);
        }
        CloseHandle(snap);
        prev.swap(now); prevc.swap(nowc);
        std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.pct > b.pct; });
        double total = 0, totalc = 0; for (auto& r : rows) { total += r.pct; totalc += r.cyc; }
        fprintf(stderr, "[thread-cpu] %ds: total %.0f%% of one core (cycles %.0f%%)\n", secs, total, totalc);
        for (size_t i = 0; i < rows.size() && i < 14; i++)
            if (rows[i].pct >= 1.0)
                fprintf(stderr, "[thread-cpu]   %5.1f%%  tid %-6lu %s  (cycles %.1f%%)\n", rows[i].pct, (unsigned long)rows[i].tid,
                        rows[i].name.empty() ? "(unnamed)" : rows[i].name.c_str(), rows[i].cyc);
        /* HDFURY_THREAD_RIP=1: also sample the busiest thread that is not a
         * guest PPU/SPU thread (the RSX side), ~2000 times, and print its host
         * RIPs as RVAs (symbolize offline against hdfury.exe). */
        if (getenv("HDFURY_THREAD_RIP")) {
            const Row* pick = NULL;
            /* HDFURY_THREAD_RIP_NAME=<name>: sample the busiest thread with that name instead. */
            const char* want = getenv("HDFURY_THREAD_RIP_NAME");
            for (auto& r : rows)
                if (want ? r.name == want
                         : (r.name.rfind("ppu", 0) != 0 && r.name.rfind("spu", 0) != 0 && r.name.rfind("spurs", 0) != 0)) { pick = &r; break; }
            HANDLE th = pick ? OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, pick->tid) : NULL;
            if (th) {
                const HMODULE self = GetModuleHandleA(NULL);
                const uintptr_t base = (uintptr_t)self;
                std::map<unsigned long long, unsigned> hist;
                std::map<std::string, unsigned> mods;   /* samples outside the exe, by module */
                std::map<std::string, unsigned> modrva; /* ... and by module offset */
                std::map<unsigned long long, unsigned> callers;   /* ... and by the first exe frame up the stack */
                for (int k = 0; k < 2000; k++) {
                    DWORD64 rip = 0, caller = 0;
                    if (SuspendThread(th) != (DWORD)-1) {
                        CONTEXT cx; memset(&cx, 0, sizeof cx); cx.ContextFlags = CONTEXT_FULL;
                        if (GetThreadContext(th, &cx)) {
                            rip = cx.Rip;
                            /* Unwind (the thread is suspended; its stack is ours to
                             * read) to the first frame inside the exe. */
                            CONTEXT u = cx;
                            for (int f = 0; f < 24; f++) {
                                const DWORD64 pc = u.Rip;
                                if (pc >= base && pc < base + 0x10000000ull) { if (f) caller = pc - base; break; }
                                DWORD64 ib = 0;
                                PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(pc, &ib, NULL);
                                if (!fe) { if (!u.Rsp) break; u.Rip = *(DWORD64*)u.Rsp; u.Rsp += 8; }
                                else {
                                    PVOID hd = NULL; DWORD64 est = 0;
                                    RtlVirtualUnwind(UNW_FLAG_NHANDLER, ib, pc, fe, &u, &hd, &est, NULL);
                                }
                                if (!u.Rip) break;
                            }
                        }
                        ResumeThread(th);
                    }
                    if (caller) callers[caller]++;
                    if (rip) {
                        HMODULE m = NULL;
                        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                           (LPCSTR)(uintptr_t)rip, &m);
                        if (m == self) hist[(unsigned long long)(rip - base)]++;
                        else {
                            char path[MAX_PATH] = "?";
                            if (m) GetModuleFileNameA(m, path, sizeof path);
                            const char* slash = strrchr(path, '\\');
                            mods[slash ? slash + 1 : path]++;
                            if (m) modrva[std::string(slash ? slash + 1 : path) + " " + std::to_string((unsigned long long)(rip - (uintptr_t)m))]++;
                        }
                    }
                    Sleep(1);
                }
                CloseHandle(th);
                fprintf(stderr, "[thread-rip] tid %lu (%s):\n", (unsigned long)pick->tid, pick->name.empty() ? "unnamed" : pick->name.c_str());
                for (auto& kv : mods) fprintf(stderr, "[thread-mod] %-28s %u\n", kv.first.c_str(), kv.second);
                for (auto& kv : modrva) if (kv.second >= 3) fprintf(stderr, "[thread-modrva] %s %u\n", kv.first.c_str(), kv.second);
                for (auto& kv : hist) if (kv.second >= 3) fprintf(stderr, "[thread-rip] %llx %u\n", kv.first, kv.second);
                for (auto& kv : callers) if (kv.second >= 3) fprintf(stderr, "[thread-caller] %llx %u\n", kv.first, kv.second);
            }
        }
        fflush(stderr);
    }
    return 0;
}
#endif

/* HDFURY_WATCHDOG=<seconds>[,<seconds>...]: at each time, report where every
 * guest thread is parked -- the HLE call it is inside (ppu_hle.cpp keeps
 * g_hle_inflight per guest thread) and its last guest return address. A
 * lightweight version of the hang watchdog in ps3recomp's boot harness. */
extern "C" const char* g_hle_inflight[];   /* ppu_hle.cpp; 64 entries */
extern "C" void ppu_report_guest_lrs(void); /* ppu_loader.cpp */

static DWORD WINAPI hdfury_watchdog(LPVOID param)
{
    const char* spec = (const char*)param;
    unsigned elapsed = 0;
    while (spec && *spec) {
        unsigned at = (unsigned)strtoul(spec, (char**)&spec, 10);
        if (*spec == ',') spec++;
        if (at > elapsed) { Sleep((at - elapsed) * 1000u); elapsed = at; }
        fprintf(stderr, "[watchdog] %us: guest threads inside an HLE call:\n", elapsed);
        for (unsigned t = 0; t < 64u; t++)
            if (g_hle_inflight[t]) fprintf(stderr, "[watchdog]   guest tid %-3u in %s\n", t, g_hle_inflight[t]);
        fprintf(stderr, "[watchdog] guest threads by last guest lr:\n");
        ppu_report_guest_lrs();
        fflush(stderr);
    }
    return 0;
}

static void set_env(const char* name, const char* value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

static void usage(const char* argv0, const std::string& searched)
{
    printf("usage: %s [<data root> | <EBOOT.elf> [disc root] [hdd0 root]]\n"
           "  data root: elf/EBOOT.elf, extracted/disc/PS3_GAME, hdd0/game/BCES00664\n"
           "             (hdfury-setup install makes one); with none named, one is\n"
           "             looked for in $HDFURY_DATA, data/ next to the executable (or\n"
           "             the AppImage), then the per-user data directory\n"
           "  disc root: directory holding PS3_GAME (/dev_bdvd, /app_home)\n"
           "  hdd0 root: directory holding game/<title id>/ (/dev_hdd0: patch, saves)\n"
           "  ($PS3_VFS_ROOT / $PS3_HDD0_ROOT do the same)\n", argv0);
    if (!searched.empty()) printf("No game data found. Looked in:\n%s", searched.c_str());
}

static int boot_game(const std::string& eboot);

/* ---------------------------------------------------------------------------
 * The window, the menus and the game's thread (docs/MENUS.md)
 *
 * With a window, the main thread owns it and its events (SDL on Windows
 * needs one thread for both). The launcher runs first; on Play the menus let
 * go of the GPU, the runtime adopts the window, the game boots on a thread
 * of its own (the 256 MB host stack every guest thread gets), and the main
 * thread goes on pumping the window's events, passing resizes and close
 * requests to the runtime. The process ends when the game does (exit).
 * HDFURY_LAUNCHER=0 boots straight into the game in that window; headless
 * runs (PS3RECOMP_VK_WINDOW=0) boot on the main thread as before.
 * -----------------------------------------------------------------------*/
extern "C" void rsx_vulkan_backend_adopt_window(void* sdl_window);
extern "C" void rsx_vulkan_backend_window_changed(void);
extern "C" void rsx_vulkan_backend_surface_lost(void);
extern "C" unsigned rsx_vulkan_backend_pipeline_cache_pending(void);
extern "C" void rsx_vulkan_backend_pipeline_cache_save(void);
extern "C" void rsx_vulkan_backend_window_close(void);

static std::string g_boot_eboot;
static bool g_first_run = false;   /* no game data found: first run installs it (run_windowed) */

/* A data root's paths into the environment the runtime reads (unless the
 * environment already says). */
static void use_game_data(const GameData& gd)
{
    const char* v = getenv("PS3_VFS_ROOT");
    if (!(v && *v)) set_env("PS3_VFS_ROOT", gd.disc.c_str());
    const char* h = getenv("PS3_HDD0_ROOT");
    if (!(h && *h)) set_env("PS3_HDD0_ROOT", gd.hdd0.c_str());
}
static void boot_thread(void*)
{
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), L"ppu boot");
#endif
    hdfury_jm_trace_start();
    /* the shaders: built ahead of their first use, never during a race */
    if (const char* root = getenv("PS3_VFS_ROOT"); root && *root)
        hdfury_shader_job_start(std::string(root) + "/PS3_GAME/USRDIR", [](unsigned done, unsigned total, bool quiet) {
            hdfury::ui::GameMenu::get().set_progress(done, total, quiet);   /* "Building shaders, x of n" over the game */
            /* HDFURY_NOTICE_SHOT=<file> (developer aid): one frame with it on, a third of the way */
            static std::atomic<bool> shot{false};
            if (const char* e = getenv("HDFURY_NOTICE_SHOT"); e && *e && (quiet ? total > 10 : total > 300) && done * 3 > total &&
                                                                 !shot.exchange(true))
                hdfury::ui::GameMenu::get().save_next_frame(e);
        });
    const int rc = boot_game(g_boot_eboot);
    fflush(stdout);
    std::exit(rc);
}

static int run_windowed(std::string eboot)
{
    hdfury::ui::Shell shell;
    std::string err;
    const char* title = getenv("PS3_TITLE");
    if (!shell.open(title && *title ? title : "WipEout HD Fury (recomp)", &err, (int)render_shape().w, (int)render_shape().h)) {
        fprintf(stderr, "[menus] no window (%s): running headless\n", err.c_str());
        if (g_first_run) {
            std::string report;
            hdfury_find_game_data(nullptr, &report);
            fprintf(stderr, "No game data found, and no window for first run. Looked in:\n%s", report.c_str());
            return 2;
        }
        set_env("PS3RECOMP_VK_WINDOW", "0");
        return boot_game(eboot);
    }
    bool show_launcher = true;
    if (g_first_run) {
        /* First run (docs/MENUS.md): the player's disc and the updates into
         * the data root, then on as if it had been there all along. */
        const std::string root = hdfury_install_data_root();
        const auto r = shell.run_first_run({root, hdfury_save_dir()}, &err);
        if (r == hdfury::ui::FirstRunChoice::Quit) {
            if (!err.empty()) fprintf(stderr, "[first-run] %s\n", err.c_str());
            return err.empty() ? 0 : 1;
        }
        GameData gd;
        std::string report;
        if (!hdfury_game_data_at(root, &gd, &report)) {
            fprintf(stderr, "[first-run] the install in %s is not complete (%s)\n", root.c_str(), report.c_str());
            return 1;
        }
        printf("[boot] game data: %s (just installed)\n", gd.root.c_str());
        eboot = gd.elf;
        use_game_data(gd);
        show_launcher = r == hdfury::ui::FirstRunChoice::Launcher;
    }
    const char* l = getenv("HDFURY_LAUNCHER");
    if (show_launcher && !(l && *l == '0')) {
        const auto choice = shell.run_launcher({"Europe \xC2\xB7 02.51", "hdfury-recomp (development build)", hdfury_save_dir()});
        if (choice == hdfury::ui::LauncherChoice::Quit) return 0;
    }
    shell.release_gpu();
    rsx_vulkan_backend_adopt_window(shell.window());

    g_boot_eboot = eboot;
    if (ps3_guest_host_thread_start(boot_thread, nullptr) != 0) {
        fprintf(stderr, "ERROR: could not start the game's thread\n");
        return 1;
    }
    SDL_Window* w = shell.window();
    /* Closing always ends the game: the window (or SIGTERM/SIGINT, which SDL
     * turns into a quit request) asks the runtime to quit, and if the game
     * has not exited 2 s later, this thread ends the process. */
    Uint64 quit_by = 0;
    auto request_quit = [&] {
        rsx_vulkan_backend_pipeline_cache_save();   /* the pipelines built this run, kept */
        rsx_vulkan_backend_window_close();
        if (!quit_by) quit_by = SDL_GetTicks() + 2000;
    };

    /* The menu over the game (docs/MENUS.md): Select opens it (Select is the
     * menu's alone: the game never sees it), Esc too. While it is open the
     * game is paused: no frames, its sound muted, its pads at rest. */
    hdfury::ui::GameMenu& menu = hdfury::ui::GameMenu::get();
    menu.install();
    menu.set_save_dir(hdfury_save_dir());
    cellPad_mask_buttons(1u << 0);   /* CELL_PAD_CTRL_SELECT */
    auto set_paused = [&](bool on) {
        if (on) menu.open(); else menu.close();
        g_menu_paused.store(on ? 1 : 0, std::memory_order_release);
        cellPad_hold_input(on ? 1 : 0);
        cellAudio_host_mute(on ? 1 : 0);
        fprintf(stderr, "[menus] game %s\n", on ? "paused (menu open)" : "resumed");
    };
    /* Android: the app is leaving the screen, and its window's surface goes
     * with it. The game waits under the menu over it (no flips, no sound)
     * until the player is back, and the renderer lets the surface go and
     * makes a new one for the window it gets then. SDL never queues this
     * event: it calls its watchers, on this thread (the one pumping events),
     * just before the app blocks. */
    static std::function<void()> on_background;
    on_background = [&] {
        if (!menu.is_open()) set_paused(true);
        rsx_vulkan_backend_surface_lost();
#ifdef __ANDROID__
        hdfury_android_saves_flush();   /* the saves out to the chosen folder, now */
        rsx_vulkan_backend_pipeline_cache_save();   /* Android may end the app from here */
#endif
    };
    SDL_AddEventWatch([](void*, SDL_Event* ev) {
        if (ev->type == SDL_EVENT_WILL_ENTER_BACKGROUND && on_background) on_background();
        return true;
    }, nullptr);
    {
        int n = 0;   /* pads report events to this thread once opened (the launcher may have) */
        if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
            for (int i = 0; i < n; i++) SDL_OpenGamepad(ids[i]);
            SDL_free(ids);
        }
    }
    /* Steam's desktop configuration sends a key along with each pad button
     * (B is also Esc): a key within this long of a pad press is that echo. */
    Uint64 last_pad_ms = 0;
    uint64_t seen_settings = hdfury::ui::Settings::get().generation();
    const float density = SDL_GetWindowPixelDensity(w);

    /* HDFURY_GAME_SCRIPT (developer aid): steps once the game runs, one a
     * second -- wait=<s>, shot=<file.ppm> (the menu's next frame), and the
     * input steps of HDFURY_MENUS_SCRIPT (pad-select opens the menu). */
    const std::vector<std::string> script = hdfury::ui::menu_script_steps("HDFURY_GAME_SCRIPT");
    size_t script_at = 0;
    Uint64 script_next = SDL_GetTicks() + 1000;

    Uint64 cache_save_at = 0;
    for (;;) {
        SDL_Event e;
        /* The pipeline cache to disk (rsx_vulkan_backend.h) when pipelines were
         * built since, at most every 10 s; on this thread, not the renderer's. */
        if (SDL_GetTicks() >= cache_save_at) {
            cache_save_at = SDL_GetTicks() + 10000;
            if (rsx_vulkan_backend_pipeline_cache_pending()) rsx_vulkan_backend_pipeline_cache_save();
        }
        if (quit_by && SDL_GetTicks() >= quit_by) {
            fprintf(stderr, "[boot] the game did not quit within 2 s of the close request: ending it\n");
            fflush(stdout);
            fflush(stderr);
            _exit(0);
        }
        hdfury_pacing_tick(w);   /* the vblank clock (frame_pacing.cpp) */
        /* until=<screen>: the script waits for that screen of the game's (game_screen.h) */
        if (script_at < script.size() && script[script_at].rfind("until=", 0) == 0 && hdfury_screen() == script[script_at].substr(6)) {
            fprintf(stderr, "[menus] game script: %s reached\n", script[script_at].c_str());
            script_at++;
            script_next = SDL_GetTicks();
        }
        if (script_at < script.size() && script[script_at].rfind("until=", 0) != 0 && SDL_GetTicks() >= script_next) {
            const std::string& st = script[script_at++];
            fprintf(stderr, "[menus] game script: %s\n", st.c_str());
            script_next = SDL_GetTicks() + 1000;
            if (st.rfind("wait=", 0) == 0) script_next = SDL_GetTicks() + (Uint64)(atof(st.c_str() + 5) * 1000);
            else if (st.rfind("shot=", 0) == 0) menu.save_next_frame(st.substr(5));
            else hdfury::ui::push_script_input(st);
        }
        {
            const std::string choice = menu.take_choice();
            if (choice == "resume") set_paused(false);
            else if (choice == "quit") { set_paused(false); request_quit(); }
        }
        /* Live settings (Settings, from the menu over the game). */
        if (const uint64_t g = hdfury::ui::Settings::get().generation(); g != seen_settings) {
            seen_settings = g;
            const hdfury::ui::Settings& s = hdfury::ui::Settings::get();
            cellAudio_host_volume(s.volume / 100.0f);
            cellPad_rumble_enable(s.vibration ? 1 : 0);
            const bool full = (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) != 0;
            if (full != s.fullscreen) {
                if (SDL_SetWindowFullscreen(w, s.fullscreen)) { if (s.fullscreen) SDL_HideCursor(); else SDL_ShowCursor(); }
                rsx_vulkan_backend_window_changed();
            }
        }
        if (!SDL_WaitEventTimeout(&e, menu.is_open() ? 8 : 50)) continue;
        do {
            const bool open = menu.is_open();
            switch (e.type) {
            case SDL_EVENT_QUIT:
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
                if (open) set_paused(false);
                request_quit();
                break;
            case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            case SDL_EVENT_WINDOW_RESTORED:
            case SDL_EVENT_WINDOW_MAXIMIZED: rsx_vulkan_backend_window_changed(); break;
            case SDL_EVENT_GAMEPAD_ADDED: SDL_OpenGamepad(e.gdevice.which); break;
            case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
                last_pad_ms = SDL_GetTicks();
                if (!open && e.gbutton.button == SDL_GAMEPAD_BUTTON_BACK) set_paused(true);
                else if (open) menu.input(e);
                break;
            case SDL_EVENT_GAMEPAD_BUTTON_UP:   /* releases too: the menu's held-direction repeat stops on them */
            case SDL_EVENT_GAMEPAD_AXIS_MOTION:
                if (open) menu.input(e);
                break;
            case SDL_EVENT_KEY_DOWN:
                if (!e.key.repeat && (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)))) {
                    /* The setting follows F11; the loop above applies it. */
                    hdfury::ui::Settings::get().fullscreen = (SDL_GetWindowFlags(w) & SDL_WINDOW_FULLSCREEN) == 0;
                    hdfury::ui::Settings::get().changed();
                    break;
                }
                if (last_pad_ms && SDL_GetTicks() - last_pad_ms < 150) break;   /* a pad button's key echo */
                if (!open && !e.key.repeat && e.key.key == SDLK_ESCAPE) set_paused(true);
                else if (open) menu.input(e);
                break;
            case SDL_EVENT_MOUSE_MOTION:
                if (open) { SDL_Event m = e; m.motion.x *= density; m.motion.y *= density; menu.input(m); }
                break;
            case SDL_EVENT_MOUSE_BUTTON_DOWN:
            case SDL_EVENT_MOUSE_BUTTON_UP:
                if (open) { SDL_Event m = e; m.button.x *= density; m.button.y *= density; menu.input(m); }
                break;
            default: break;
            }
        } while (SDL_PollEvent(&e));
    }
}

int main(int argc, char** argv)
{
#ifdef __ANDROID__
    hdfury_android_init();
#endif
    /* The game's files: an EBOOT (and optionally the disc and hdd0 roots) on
     * the command line, a data root on it, or a data root found in the usual
     * places (data_paths.h). Command-line roots win over the environment, and
     * the environment over a root found; the runtime reads both lazily, so
     * they must be in place before anything touches the VFS. */
    std::string eboot;
    {
        std::error_code ec;
        const bool named_root = argc >= 2 && std::filesystem::is_directory(argv[1], ec);
        if (argc >= 2 && !named_root) {
            eboot = argv[1];
            if (argc > 2) set_env("PS3_VFS_ROOT", argv[2]);
            if (argc > 3) set_env("PS3_HDD0_ROOT", argv[3]);
        } else {
            GameData gd;
            std::string report;
            const bool ok = named_root ? hdfury_game_data_at(argv[1], &gd, &report) : hdfury_find_game_data(&gd, &report);
            const char* win = getenv("PS3RECOMP_VK_WINDOW");
            const bool windowed = !(win && *win == '0');
            if (!ok && !named_root && windowed && !hdfury_install_data_root().empty()) {
                /* None anywhere: first run sets it up (run_windowed). */
                printf("[boot] no game data yet: first run\n%s", report.c_str());
                g_first_run = true;
            } else if (!ok) {
                usage(argv[0], named_root ? std::string("  ") + argv[1] + ": " + report + "\n" : report);
                return 2;
            } else {
                if (!named_root) printf("[boot] game data: %s\n", report.c_str());
                eboot = gd.elf;
                use_game_data(gd);
            }
        }
    }
    /* The player's settings (settings.h): those read at start go into the
     * environment unless it already says (developer runs win); the live ones
     * are set now and again whenever they change (run_windowed). */
    {
        hdfury::ui::Settings& s = hdfury::ui::Settings::get();
        std::string note;
        s.load(&note);
        printf("[boot] %s\n", note.c_str());
        s.apply_at_start();
        cellAudio_host_volume(s.volume / 100.0f);
        cellPad_rumble_enable(s.vibration ? 1 : 0);
    }
    /* The player's saves and trophies: their own folder (data_paths.h), not
     * the working directory -- read before anything touches a save. A folder
     * chosen in Settings since the last start gets the saves copied across. */
    {
        hdfury::ui::Settings& s = hdfury::ui::Settings::get();
        /* where they were: recorded, or (a settings file from before the
         * choice existed) the default, which is what this gives until a
         * choice is registered */
        const std::string before = s.save_dir_used.empty() ? hdfury_save_dir() : s.save_dir_used;
        hdfury_choose_save_dir(s.save_dir);
        std::string note;
        hdfury_use_save_dir(&note, before);
        printf("[boot] %s\n", note.c_str());
        if (!getenv("HDFURY_SAVES") && s.save_dir_used != hdfury_save_dir()) {
            s.save_dir_used = hdfury_save_dir();
            s.save();
        }
#ifdef __ANDROID__
        /* The chosen folder in shared storage (a content:// folder): newer
         * saves read in from it now, before the game reads any, and the
         * saves mirrored to it from then on. */
        hdfury_android_saves_start(hdfury_save_dir(), s.save_dir);
        hdfury::ui::Settings::save_dir_chosen = hdfury_android_saves_folder;
#endif
    }
    if (display_1080()) cellVideoOut_set_resolution(1);   /* CELL_VIDEO_OUT_RESOLUTION_1080 */
    /* The game still renders for its display mode; its display-sized targets
     * are drawn at the chosen size (render_shape; rsx_render_scale.h). */
    {
        const RenderShape& r = render_shape();
        const uint32_t dw = r.game_1080 ? 1920u : 1280u, dh = r.game_1080 ? 1080u : 720u;
        if (r.w != dw || r.h != dh) rsx_render_scale_set((float)r.w / (float)dw, (float)r.h / (float)dh, dw, dh);
        printf("[boot] render: %ux%u (aspect %.3f), the game at %s\n", r.w, r.h, (double)r.aspect, r.game_1080 ? "1080p" : "720p");
    }
    /* The audio mixer SPU task relocates DSP plugins into local store at run
     * time and calls them (LS 0x37xxx-0x39xxx). No lift can exist for those,
     * so run them in the SPU interpreter, which hands back to the lifted mixer
     * when the plugin returns. Without it the mixer ends on its first plugin
     * call and never sets the event flag the main thread waits on. */
    if (!getenv("SPU_INTERP_UNLIFTED")) set_env("SPU_INTERP_UNLIFTED", "1");
    /* Run the title's own RSX vertex/fragment programs (HLSL -> SPIR-V through
     * glslang) instead of the Vulkan backend's fixed-function fallback, which
     * draws nothing recognisable for this game. Still opt-in upstream. */
    if (!getenv("PS3RECOMP_VK_GUEST_PROGRAMS")) set_env("PS3RECOMP_VK_GUEST_PROGRAMS", "1");
    /* Keep the translated shaders between runs (the SPIR-V cache): glslang
     * takes 1-3 ms a shader, ~0.2 s of the renderer thread as a race starts.
     * In the user's local cache directory; PS3RECOMP_SPIRV_CACHE overrides it,
     * and an empty value turns it off. */
    if (!getenv("PS3RECOMP_SPIRV_CACHE")) {
        std::string dir;
#ifdef _WIN32
        if (const char* b = getenv("LOCALAPPDATA")) dir = std::string(b) + "\\hdfury-recomp\\spirv-cache";
#else
        if (const char* b = getenv("XDG_CACHE_HOME")) dir = std::string(b) + "/hdfury-recomp/spirv-cache";
        else if (const char* h = getenv("HOME")) dir = std::string(h) + "/.cache/hdfury-recomp/spirv-cache";
#endif
        if (!dir.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);   /* false, no error, if it exists */
            if (!ec) set_env("PS3RECOMP_SPIRV_CACHE", dir.c_str());
        }
    }
    /* Keep the driver's builds of the pipelines between runs (the pipeline
     * cache, rsx_vulkan_backend.h): beside the SPIR-V cache;
     * PS3RECOMP_PIPELINE_CACHE overrides it, and an empty value turns it off. */
    if (!getenv("PS3RECOMP_PIPELINE_CACHE")) {
        if (const char* d = getenv("PS3RECOMP_SPIRV_CACHE"); d && *d) {
            const std::filesystem::path f = std::filesystem::path(d).parent_path() / "pipeline-cache.bin";
            set_env("PS3RECOMP_PIPELINE_CACHE", f.string().c_str());
        }
    }
    /* The player's pipeline list (shader_prep.h): every pipeline built,
     * recorded beside the cache, so preparing the shaders can build them
     * again ahead of time (after a driver update, say).
     * PS3RECOMP_PIPELINE_LIST overrides it, and an empty value turns it off. */
    if (!getenv("PS3RECOMP_PIPELINE_LIST")) {
        if (const char* c = getenv("PS3RECOMP_PIPELINE_CACHE"); c && *c) {
            const std::filesystem::path f = std::filesystem::path(c).parent_path() / "pipelines.hdpl";
            set_env("PS3RECOMP_PIPELINE_LIST", f.string().c_str());
        }
    }
    /* HDFURY_PREPARE_SHADERS=1: prepare the shaders, report, and stop
     * (the launcher and first run do it with a screen). */
    if (const char* e = getenv("HDFURY_PREPARE_SHADERS"); e && *e == '1') {
        ShaderPrepProgress p;
        unsigned built = 0;
        printf("[shaders] preparing %u pipelines\n", hdfury_shader_prep_count());
        const Uint64 t0 = SDL_GetTicks();
        const bool ok = hdfury_shader_prep_run(&p, &built);
        printf("[shaders] %s: %u of %u pipelines built in %.1f s\n", ok ? "done" : "no Vulkan device",
               built, p.total.load(), (SDL_GetTicks() - t0) / 1000.0);
        fflush(stdout);
        return ok ? 0 : 1;
    }
    /* Open a window. The Vulkan backend renders offscreen and only blits to a
     * swapchain when this is set (PS3RECOMP_VK_WINDOW=0 for headless runs). */
    if (!getenv("PS3RECOMP_VK_WINDOW")) set_env("PS3RECOMP_VK_WINDOW", "1");
    /* In a race, Edge geometry SPU jobs fill command-buffer holes the PPU
     * reserves as self-JUMPs. The RSX would simply wait for the patch; the
     * runtime's walker gives up after GCM_PARK_GRACE_MS (default 50 ms) and
     * resyncs to put, dropping the frame's geometry and its fence -- the race
     * froze right after loading. The jobs currently run in the SPU interpreter
     * and take longer than that, so wait like the hardware does (10 s is only
     * a backstop for a hole that is never patched). */
    if (!getenv("GCM_PARK_GRACE_MS")) set_env("GCM_PARK_GRACE_MS", "10000");
    /* SPURS admission as the real kernel does it: a workload runs when its
     * ready count exceeds the SPUs it already has, or on a signal or the
     * workload flag, and the kernel leaves the ready count alone. ps3recomp's
     * default instead also probes idle workloads and decrements the ready
     * count on every admission. Under that, ~60-100 s into a race a Wws job
     * that fills an Edge command-buffer hole never ran: the RSX parked on the
     * hole, the PPU waited for a reference value behind it, and the game froze.
     * (The game runs that race flawlessly on RPCS3-based emulators.) */
    if (!getenv("SPURS_IDLE_PROBE")) set_env("SPURS_IDLE_PROBE", "0");
    /* A dispatch wakes the worker it is for, not all of them: the others
     * queued for the scheduler's lock, found nothing and slept again. */
    if (!getenv("PS3RECOMP_SPURS_WORKER_WAKE")) set_env("PS3RECOMP_SPURS_WORKER_WAKE", "1");
    /* Sub-millisecond usleeps wait on a high-resolution timer instead of
     * spinning to their deadline (ps3recomp's PS3_USLEEP_WAIT_US, opt-in
     * upstream). LoadingScreenThread polls with 30 us sleeps all race long
     * (~14k a second) and Audio MS Update with ~800 us ones; spinning kept a
     * core busy for nothing. A-B-B-A x2: race CPU ~45 points lower, the audio
     * thread 9% -> 3%, race fps and load time unchanged. 0 restores the spin. */
    if (!getenv("PS3_USLEEP_WAIT_US")) set_env("PS3_USLEEP_WAIT_US", "20");
    /* Remember each host thread's last MFC engine (ps3recomp's
     * SPU_MFC_LOOKUP_CACHE, a thread-local cache invalidated by generation,
     * opt-in upstream). Off, every MFC channel access takes a process-wide SRW
     * lock to find its engine; with eight SPU threads that lock's line bounced
     * between cores and showed as a fifth of the SPURS workers' ntdll time.
     * A-B-B-A x2: race CPU ~35-45 points lower (SPURS workers ~360% -> ~320%
     * by cycles), fps unchanged. 0 turns it off. */
    if (!getenv("SPU_MFC_LOOKUP_CACHE")) set_env("SPU_MFC_LOOKUP_CACHE", "1");
    /* Flips complete no more often than 60 Hz (ps3recomp's adaptive pacing,
     * opt-in upstream). By default the present thread completes a flip on
     * every display refresh, so on a 120 Hz screen the game ran up to 120
     * game frames a second -- and its logic is tied to frames, so it ran fast.
     * With SPURS self-admission the race can exceed 60 in places; uncapped,
     * one frame in 16 sampled at 100+ fps was corrupted, none in 40 paced.
     * PS3RECOMP_GCM_FLIP_PACING=beat restores the old behaviour. */
    if (!getenv("PS3RECOMP_GCM_FLIP_PACING")) set_env("PS3RECOMP_GCM_FLIP_PACING", "adaptive");
    /* Zero-copy vertices (patch 0021) off until they are safe. The RSX thread
     * writes the game's labels when it records draws, but the host GPU runs
     * them a frame or more later; a vertex buffer read in place can be
     * rewritten by the game in between (it was told the RSX is done with it).
     * Copies snapshot the data at record time. The menus rebuild UI geometry
     * every frame and showed it worst (spiky streaks on ship select, at
     * slowdowns most). PS3RECOMP_VK_ZERO_COPY=1 turns it back on. */
    if (!getenv("PS3RECOMP_VK_ZERO_COPY")) set_env("PS3RECOMP_VK_ZERO_COPY", "0");
    /* Small colour targets in main memory are written back for the CPUs (local
     * patch 0027). The game averages each frame down to one (160x90, shrunk
     * further) for its automatic exposure; reading stale memory there, it
     * overexposed everything (RPCS3 as reference). 0 turns it off. */
    /* the exposure average: 160x90 at 720p, 240x135 at 1080p */
    if (!getenv("RSX_ENGINE_WRITEBACK")) set_env("RSX_ENGINE_WRITEBACK", "40000");
    if (!getenv("GCM_FLIP_VSYNC_STALL")) set_env("GCM_FLIP_VSYNC_STALL", "1");
    /* The guest write watch (ps3recomp's vm_watch, opt-in upstream): the draw
     * engine skips re-hashing a texture whose pages nobody wrote since its
     * last check (local patch 0037). In a race 93% of the checks; on the
     * Odin 3 (Balanced) 47.5-49.5 -> 54.2-55.7 fps. 0 turns it off. */
    if (!getenv("PS3RECOMP_VM_WRITE_WATCH")) set_env("PS3RECOMP_VM_WRITE_WATCH", "1");
    /* Batch Vulkan draws (ps3recomp's VK_DRAW_BATCH, opt-in upstream). Off,
     * every draw, clear and texture upload was its own submission followed by
     * a wait for the GPU: in the race the game waited on the RSX, which waited
     * on the GPU, and the race ran at ~7 fps. On, ~18 draws share a submission
     * and the race runs at 8-15 fps (intro ~55 -> ~100). */
    if (!getenv("VK_DRAW_BATCH")) set_env("VK_DRAW_BATCH", "1");
    /* Present straight to the swapchain (ps3recomp's PS3RECOMP_VK_DIRECT_PRESENT,
     * opt-in upstream): the flipped surface and the window blit go into one
     * command buffer that waits for the swapchain image on the GPU, so the CPU
     * waits for nothing. The default read-back present waited every frame for
     * the frame's GPU work, its copy and the window blit. Frames a
     * PS3RECOMP_VK_DUMP writes stay read-back presents. */
    if (!getenv("PS3RECOMP_VK_DIRECT_PRESENT")) set_env("PS3RECOMP_VK_DIRECT_PRESENT", "1");

#ifdef _WIN32
#pragma comment(lib, "winmm.lib")
    /* 1 ms timer resolution. The default granularity is about 15.6 ms, which
     * inflates every shorter wait the title makes and throttles the whole
     * thing. POSIX timers are already fine-grained. */
    timeBeginPeriod(1);
    setvbuf(stdout, NULL, _IONBF, 0);   /* unbuffered: do not lose prints on a kill */
#endif

    {
        const char* w = getenv("PS3RECOMP_VK_WINDOW");
        if (g_first_run || (w && *w && *w != '0')) return run_windowed(eboot);
    }
    return boot_game(eboot);
}

/* Everything from here on runs the game: on the main thread when headless,
 * on its own thread when windowed (run_windowed). */
static int boot_game(const std::string& eboot)
{
    printf("=== ps3recomp game runner ===\n");

    /* Build extensions (port_extension.h): null unless one is registered. */
    if (auto prepare = port_extension()->prepare) prepare(eboot.c_str());

    if (!alloc_guest_vm()) {
        fprintf(stderr, "ERROR: could not allocate the guest address space\n");
        return 1;
    }

    uint32_t entry = ppu_load_elf(eboot.c_str());
    /* The race camera's aspect ratio (render_shape): the float at 0x732878,
     * 16/9 in build 02.51. Another value keeps the vertical field of view and
     * widens or narrows the horizontal one. Only written over 16/9, so
     * another build's image is left alone. */
    if (entry && render_shape().aspect != 16.0f / 9.0f) {
        extern uint8_t* vm_base;
        uint8_t* p = vm_base + 0x732878u;
        const uint32_t was = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
        if (was == 0x3FE38E39u) {   /* 16/9 */
            const float a = render_shape().aspect;
            uint32_t bits;
            memcpy(&bits, &a, 4);
            p[0] = (uint8_t)(bits >> 24); p[1] = (uint8_t)(bits >> 16); p[2] = (uint8_t)(bits >> 8); p[3] = (uint8_t)bits;
        } else {
            fprintf(stderr, "[boot] render: the camera's aspect is not where build 02.51 has it (0x%08X); left at 16:9\n", was);
        }
    }
    /* HDFURY_POKE_F32=<addr>=<value>[,...] (developer aid): big-endian floats
     * written into the loaded image, e.g. to try a constant's effect. */
    if (const char* e = getenv("HDFURY_POKE_F32"); e && *e && entry) {
        extern uint8_t* vm_base;
        std::string all(e);
        size_t at = 0;
        while (at < all.size()) {
            size_t end = all.find(',', at);
            if (end == std::string::npos) end = all.size();
            const std::string item = all.substr(at, end - at);
            const size_t eq = item.find('=');
            if (eq != std::string::npos) {
                const uint32_t addr = (uint32_t)strtoul(item.substr(0, eq).c_str(), nullptr, 16);
                const float v = (float)atof(item.substr(eq + 1).c_str());
                uint32_t bits;
                memcpy(&bits, &v, 4);
                if (addr && addr < 0x40000000u) {
                    vm_base[addr] = (uint8_t)(bits >> 24); vm_base[addr + 1] = (uint8_t)(bits >> 16);
                    vm_base[addr + 2] = (uint8_t)(bits >> 8); vm_base[addr + 3] = (uint8_t)bits;
                    fprintf(stderr, "[poke] 0x%08X = %g\n", addr, (double)v);
                }
            }
            at = end + 1;
        }
    }
    /* The host plays stereo, and the game has a stereo and a surround file of
     * every tune: told of a surround system it played the surround ones, whose
     * stereo part is another mix. HDFURY_SURROUND=1: as before. */
    if (const char* e = getenv("HDFURY_SURROUND"); !e || *e != '1') cellAudioOut_host_stereo_only(1);
    /* The native renderer from the first frame (native_render.cpp): it came on
     * with the first model submitted, and the Fury menu submits none, so the
     * menus before the first race were the engine's. */
    { extern int hdfury_native_on_boot(void); hdfury_native_on_boot(); }
    /* HDFURY_PEEK_F32=[*]<addr>[:<count>[:<stride>]][,...] (developer aid):
     * big-endian floats in guest memory, printed every second; with * the
     * address is that of a pointer to them. */
    if (const char* e = getenv("HDFURY_PEEK_F32"); e && *e && entry) {
        std::thread([all = std::string(e)] {
            extern uint8_t* vm_base;
            auto rd = [](uint32_t a) { const uint8_t* p = vm_base + a; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; };
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                for (size_t at = 0; at < all.size();) {
                    size_t end = all.find(',', at);
                    if (end == std::string::npos) end = all.size();
                    std::string item = all.substr(at, end - at), line = "[peek] " + item + ":";
                    at = end + 1;
                    const bool via = !item.empty() && item[0] == '*';
                    unsigned addr = 0, count = 1, stride = 4;
                    if (sscanf(item.c_str() + (via ? 1 : 0), "%x:%u:%u", &addr, &count, &stride) < 1) continue;
                    if (via && addr < 0x40000000u) addr = rd(addr);
                    for (unsigned i = 0; i < count && addr >= 0x10000u && addr + i * stride < 0x40000000u; i++) {
                        const uint32_t bits = rd(addr + i * stride);
                        float v;
                        memcpy(&v, &bits, 4);
                        char s[32];
                        snprintf(s, sizeof s, " %.4g", (double)v);
                        line += s;
                    }
                    fprintf(stderr, "%s\n", line.c_str());
                }
            }
        }).detach();
    }
    if (!entry) {
        fprintf(stderr, "ERROR: could not load %s\n", eboot.c_str());
        return 1;
    }

    derive_vfs_root(eboot.c_str());
    printf("[boot] VFS root: %s\n", ppu_vfs_root);
    {
        const char* hdd0 = getenv("PS3_HDD0_ROOT");
        printf("[boot] HDD0 root: %s\n", hdd0 && *hdd0 ? hdd0 : "(under the VFS root)");
    }

    /* The real title id and category, from the disc's PARAM.SFO. cellGame,
     * cellSaveData and trophies build /dev_hdd0/game/<id> paths from it; the
     * template never called this, which left the BLES00000 placeholder.
     * (Same lookup as ps3recomp's runtime/ppu/tests/boot_main.cpp.) */
    {
        static const char* const kSfoLayouts[] = {
            "%s/PS3_GAME/PARAM.SFO",   /* vfs root = disc root  */
            "%s/../PARAM.SFO",         /* vfs root = .../USRDIR */
            "%s/PARAM.SFO",            /* vfs root = game dir   */
        };
        char sfo[1100];
        int found = 0;
        for (size_t i = 0; i < sizeof kSfoLayouts / sizeof kSfoLayouts[0] && !found; i++) {
            snprintf(sfo, sizeof sfo, kSfoLayouts[i], ppu_vfs_root);
            if (FILE* f = fopen(sfo, "rb")) { fclose(f); found = 1; }
        }
        if (!found) snprintf(sfo, sizeof sfo, "%s/PS3_GAME/PARAM.SFO", ppu_vfs_root);
        cellGame_init_from_paramsfo(sfo);
    }

    ppu_recomp_register();   /* lifted function table -> address map */
    ps3_load_prx_modules();  /* this game's lifted system PRX, if it has any */
    ppu_hle_init();          /* firmware import NID -> HLE handlers */
    ppu_sysprx_register();   /* boot-critical CRT */
    ppu_fs_register();       /* cellFs over the game directory */
    lv2_init_syscalls();     /* the lv2 syscall table */

    /* Install the guest-callback hook, then start the frame clock. It no-ops
     * until the title registers its vblank and flip handlers during init. */
    g_ps3_guest_caller = harness_guest_caller;
    if (auto start = port_extension()->start) start(eboot.c_str());
    /* stop runs once at process exit, whichever path ends the run. */
    if (port_extension()->stop) std::atexit(port_extension_stop_once);
    CreateThread(NULL, 4u * 1024 * 1024, frame_clock, NULL, 0, NULL);
#ifdef _WIN32
    if (const char* tc = getenv("HDFURY_THREAD_CPU"))
        CreateThread(NULL, 0, hdfury_thread_cpu, (LPVOID)tc, 0, NULL);
    { const char* ap = getenv("HDFURY_AUDIO_PRIO");
      if (!(ap && *ap == '0')) CreateThread(NULL, 0, hdfury_audio_prio, NULL, 0, NULL); }
#endif
    if (const char* wd = getenv("HDFURY_WATCHDOG"))
        CreateThread(NULL, 0, hdfury_watchdog, (LPVOID)wd, 0, NULL);
    /* PS3_SAMPLE=<ms>: guest-PC sampling profiler (ppu_loader.cpp); prints the
     * hottest lifted functions every few seconds. PS3_SAMPLE_MAIN=1 samples the
     * main guest thread only. Off unless PS3_SAMPLE is set. */
#ifdef _WIN32   /* ps3recomp builds the PPU sampler, stub included, only on Windows */
    { extern void ps3_sampler_start(void); ps3_sampler_start(); }
#endif

    printf("\n[boot] dispatching entry OPD 0x%08X (stack top 0x%08X)\n\n",
           entry, STACK_TOP);

    /* A title that reads its own stack bounds (to find data its parent left
     * below the top, say) gets the stack it really runs on. */
    g_ppu_main_stack_addr = STACK_TOP - STACK_SIZE;
    g_ppu_main_stack_size = STACK_SIZE;

    SetThreadDescription(GetCurrentThread(), L"ppu boot");   /* the game's main loop runs here */
    int rc = run_guest(entry, STACK_TOP);
    printf("\n[boot] ppu_run returned %d (entry function unwound)\n", rc);

    /* A title that called sys_process_exit never reaches this line: that path
     * ends in the host exit(). Getting here means the entry function returned
     * instead, so hand back the status the guest published if it published
     * one. Returning a hardcoded 0 would report success for a run that never
     * got anywhere. */
    return g_sys_process_exit_called ? (int)g_sys_process_exit_code : 0;
}
