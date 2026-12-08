/*
 * autosave_probe.cpp -- diagnostics for the intermittent stall on the
 * autosave warning screen (docs/PLAN.md).
 *
 * The port owns the game's two printf-style functions (guest 0x0051C9E4,
 * 0x0051C974) and its save manager's per-frame update (0x00172D6C), and
 * passes every call through. With HDFURY_PRESS_AFTER_PROFILE=<ms>:
 *   - when the game prints a message starting with HDFURY_PRESS_ON (default
 *     "auto load profile success"), CROSS is written to PAD_FILE <ms> later:
 *     a press at a chosen moment, which a driver outside the process cannot
 *     time;
 *   - from the profile message on, the save manager's state words (+0xE8 ..
 *     +0x104) are logged as they change, for 7.5 s;
 *   - screen switches are logged with the thread that makes them.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>

#include "ppu_recomp.h"

void func_0051C9E4_lifted(ppu_context* ctx);
void func_0051C974_lifted(ppu_context* ctx);
void func_00172D6C_lifted(ppu_context* ctx);

namespace {
const char* const g_ms = getenv("HDFURY_PRESS_AFTER_PROFILE");
std::atomic<size_t> g_savemgr_thread{0};
std::atomic<bool> g_pressed{false};

size_t tid_hash() { return std::hash<std::thread::id>()(std::this_thread::get_id()) % 100000; }

uint32_t be32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

void watch_save_manager(uint32_t obj)
{
    std::thread([obj] {
        const auto t0 = std::chrono::steady_clock::now();
        uint32_t last[8] = { ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u };
        static const uint32_t off[8] = { 0xE8, 0xEC, 0xF0, 0xF4, 0xF8, 0xFC, 0x100, 0x104 };
        for (int i = 0; i < 1500; i++) {
            for (int k = 0; k < 8; k++) {
                const uint32_t v = be32(obj + off[k]);
                if (v != last[k] && off[k] != 0xFC) {   /* +0xFC is the timer: every frame */
                    last[k] = v;
                    fprintf(stderr, "[autosave-probe] t=%lld ms save manager +0x%X = 0x%08X\n",
                            (long long)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count(), off[k], v);
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }).detach();
}

void on_print(const ppu_context* ctx)
{
    if (!g_ms) return;
    const uint32_t s = (uint32_t)ctx->gpr[3];
    if (!s || s >= 0x10000000u) return;
    const char* msg = (const char*)vm_base + s;
    if (!strncmp(msg, "Switching Screen", 16))
        fprintf(stderr, "[autosave-probe] thread %zu%s switches screen\n", tid_hash(),
                tid_hash() == g_savemgr_thread.load() ? " (the save manager's)" : "");
    if (!strncmp(msg, "auto load profile success", 25)) {
        fprintf(stderr, "[autosave-probe] profile loaded\n");
        watch_save_manager((uint32_t)ctx->gpr[31]);   /* the save manager: r31 at this print */
    }
    static const char* trig = getenv("HDFURY_PRESS_ON") ? getenv("HDFURY_PRESS_ON") : "auto load profile success";
    if (!strncmp(msg, trig, strlen(trig)) && !g_pressed.exchange(true)) {
        const int delay = atoi(g_ms);
        const char* pad = getenv("PAD_FILE");
        if (!pad) return;
        std::string path(pad), t(trig);
        std::thread([delay, path, t] {
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            if (FILE* f = fopen(path.c_str(), "wb")) { fputs("0x4000\n", f); fclose(f); }
            fprintf(stderr, "[autosave-probe] CROSS %d ms after \"%s\"\n", delay, t.c_str());
        }).detach();
    }
}
}  // namespace

void (func_0051C9E4)(ppu_context* ctx) { on_print(ctx); func_0051C9E4_lifted(ctx); }
void (func_0051C974)(ppu_context* ctx) { on_print(ctx); func_0051C974_lifted(ctx); }

void (func_00172D6C)(ppu_context* ctx)
{
    if (g_ms) {
        const size_t me = tid_hash();
        if (g_savemgr_thread.exchange(me) != me)
            fprintf(stderr, "[autosave-probe] save manager update on thread %zu\n", me);
    }
    func_00172D6C_lifted(ctx);
}

void func_00172D4C_lifted(ppu_context* ctx);
void func_00172D40_lifted(ppu_context* ctx);
void (func_00172D4C)(ppu_context* ctx)
{
    if (g_ms) fprintf(stderr, "[autosave-probe] dialog callback 0x172D4C: result %d, save manager 0x%08X, lr 0x%08X\n",
                      (int)(int32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr);
    func_00172D4C_lifted(ctx);
}
void (func_00172D40)(ppu_context* ctx)
{
    if (g_ms) fprintf(stderr, "[autosave-probe] dialog callback 0x172D40: result %d, save manager 0x%08X, lr 0x%08X\n",
                      (int)(int32_t)ctx->gpr[3], (uint32_t)ctx->gpr[4], (uint32_t)ctx->lr);
    func_00172D40_lifted(ctx);
}
