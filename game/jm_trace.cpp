/*
 * jm_trace.cpp -- what the Wws job manager does, event by event (diagnostic).
 *
 * HDFURY_JM_TRACE=<file>,<delay s>,<events>: <delay> seconds in, the first SPU
 * thread that runs the job manager's image (360460871) is followed for
 * <events> events -- every DMA GET and PUT (ea, size, lsa) and every indirect
 * branch the lifted code takes (target, link register) -- each with a host
 * timestamp, then the list is written to <file>. The hooks are installed at
 * the delay and chain to whatever was installed before (native audio and
 * native Edge use the same ones). Nothing here changes what the game does.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "spu_context.h"

extern "C" void (*volatile g_audio_get_hook)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_spu_get_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_spu_put_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" int (*volatile g_spu_branch_hook)(spu_context*);
extern "C" uint8_t* vm_base;

namespace {
constexpr int kJmImage = 360460871;
struct Ev { char kind; int image; uint32_t a, b, c; long long ns; };
std::vector<Ev> g_ev;
std::atomic<std::thread::id> g_owner{};
std::atomic<int> g_state{0};   /* 0 waiting, 1 recording, 2 done */
size_t g_max = 0;
std::string g_path;
void (*g_prev_get)(spu_context*, uint32_t, const uint8_t*, uint32_t) = nullptr;
void (*g_prev_put)(spu_context*, uint32_t, const uint8_t*, uint32_t) = nullptr;
int (*g_prev_branch)(spu_context*) = nullptr;
const auto g_t0 = std::chrono::steady_clock::now();

long long now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_t0).count(); }

void flush()
{
    FILE* f = fopen(g_path.c_str(), "w");
    if (!f) return;
    for (const Ev& e : g_ev) {
        if (e.kind == 'B') fprintf(f, "%lld B img=%d to 0x%05X lr 0x%05X\n", e.ns, e.image, e.a, e.b);
        else fprintf(f, "%lld %c img=%d ea 0x%08X size %u lsa 0x%05X\n", e.ns, e.kind, e.image, e.a, e.b, e.c);
    }
    fclose(f);
    fprintf(stderr, "[jm-trace] %zu events -> %s\n", g_ev.size(), g_path.c_str());
}

bool mine(const spu_context* ctx)
{
    const int st = g_state.load(std::memory_order_relaxed);
    if (st == 2) return false;
    const auto me = std::this_thread::get_id();
    if (st == 0) {
        if (ctx->image_id != kJmImage) return false;
        std::thread::id none{};
        if (!g_owner.compare_exchange_strong(none, me)) return g_owner.load() == me;
        g_state.store(1);
        return true;
    }
    return g_owner.load(std::memory_order_relaxed) == me;
}

void record(char kind, const spu_context* ctx, uint32_t a, uint32_t b, uint32_t c)
{
    g_ev.push_back({ kind, ctx->image_id, a, b, c, now_ns() });
    if (g_ev.size() >= g_max) { g_state.store(2); flush(); }
}

void on_get(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    if (mine(ctx)) record('G', ctx, ea, size, (uint32_t)(ls - ctx->ls));
    if (g_prev_get) g_prev_get(ctx, ea, ls, size);
}
void on_put(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    if (mine(ctx)) record('P', ctx, ea, size, (uint32_t)(ls - ctx->ls));
    if (g_prev_put) g_prev_put(ctx, ea, ls, size);
}
int on_branch(spu_context* ctx)
{
    if (mine(ctx)) record('B', ctx, ctx->pc, ctx->gpr[0]._u32[0], 0);
    return g_prev_branch ? g_prev_branch(ctx) : 0;
}

struct Init {
    Init()
    {
        const char* e = getenv("HDFURY_JM_TRACE");
        if (!e) return;
        std::string s(e);
        const size_t c1 = s.find(','), c2 = c1 == std::string::npos ? c1 : s.find(',', c1 + 1);
        if (c2 == std::string::npos) return;
        g_path = s.substr(0, c1);
        const double delay = atof(s.c_str() + c1 + 1);
        g_max = (size_t)atoi(s.c_str() + c2 + 1);
        if (!g_max) return;
        g_ev.reserve(g_max);
        std::thread([delay] {
            std::this_thread::sleep_for(std::chrono::duration<double>(delay));
            /* The GET path: native Edge owns g_spu_get_observer and forwards
             * to g_audio_get_hook, so chain there when it is in use. */
            if (g_spu_get_observer) { g_prev_get = g_audio_get_hook; g_audio_get_hook = on_get; }
            else g_spu_get_observer = on_get;
            g_prev_put = g_spu_put_observer; g_spu_put_observer = on_put;
            g_prev_branch = g_spu_branch_hook; g_spu_branch_hook = on_branch;
            fprintf(stderr, "[jm-trace] following the job manager (%zu events) -> %s\n", g_max, g_path.c_str());
        }).detach();
    }
} g_init;
}  // namespace
