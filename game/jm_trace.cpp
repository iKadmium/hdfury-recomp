/*
 * jm_trace.cpp -- what the Wws job manager does, event by event (diagnostic).
 *
 * HDFURY_JM_TRACE=<file>,<delay s>,<seconds>: from <delay> seconds in, for
 * <seconds> seconds, every SPU thread that runs the job manager's image
 * (360460871) is followed: every DMA GET and PUT (ea, size, lsa) and every
 * indirect branch the lifted code takes (target, link register), each with a
 * host timestamp and the thread's index. Then all of it is written to <file>,
 * one event per line: "<ns> <thread> <kind> ...".
 *
 * HDFURY_JM_TRACE_BYTES=<code ea hex>,<jobs> also keeps the bytes: for the
 * first <jobs> jobs whose code GET is from <code ea>, every later GET and PUT
 * of that job (until the next code GET on the thread) is appended to
 * <file>.bin and its line ends "data <offset>". Game data: keep it out of
 * the repo. The hooks are installed at
 * the delay and chain to whatever was installed before (native audio and
 * native Edge use the same ones). Nothing here changes what the game does.
 */
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "spu_context.h"

extern "C" void (*volatile g_audio_get_hook)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_spu_get_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" void (*volatile g_spu_put_observer)(spu_context*, uint32_t, const uint8_t*, uint32_t);
extern "C" int (*volatile g_spu_branch_hook)(spu_context*);

namespace {
constexpr int kJmImage = 360460871;
struct Ev { char kind; int image; uint32_t a, b, c; long long ns; long long data = -1; };
struct Buf { int index; std::vector<Ev> ev; };

std::mutex g_mu;
std::vector<Buf*> g_bufs;
std::atomic<int> g_state{0};   /* 0 waiting, 1 recording, 2 done */
long long g_end_ns = 0;
std::string g_path;
thread_local Buf* t_buf = nullptr;
thread_local bool t_following = false;
thread_local bool t_capturing = false;      /* HDFURY_JM_TRACE_BYTES: inside a captured job */
uint32_t g_cap_code = 0;
std::atomic<int> g_cap_left{0};
FILE* g_cap_file = nullptr;
long long g_cap_off = 0;
void (*g_prev_get)(spu_context*, uint32_t, const uint8_t*, uint32_t) = nullptr;
void (*g_prev_put)(spu_context*, uint32_t, const uint8_t*, uint32_t) = nullptr;
int (*g_prev_branch)(spu_context*) = nullptr;
const auto g_t0 = std::chrono::steady_clock::now();

long long now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_t0).count(); }

void flush()
{
    std::lock_guard<std::mutex> lock(g_mu);
    FILE* f = fopen(g_path.c_str(), "w");
    if (!f) return;
    size_t total = 0;
    /* on the clock of HDFURY_TIMELINE (off Windows), so the two can be laid side by side */
    const long long t0 = std::chrono::duration_cast<std::chrono::nanoseconds>(g_t0.time_since_epoch()).count();
    for (Buf* b : g_bufs) {
        total += b->ev.size();
        for (const Ev& e : b->ev) {
            if (e.kind == 'B') fprintf(f, "%lld %d B img=%d to 0x%05X lr 0x%05X\n", e.ns + t0, b->index, e.image, e.a, e.b);
            else if (e.data >= 0) fprintf(f, "%lld %d %c img=%d ea 0x%08X size %u lsa 0x%05X data %lld\n", e.ns + t0, b->index, e.kind, e.image, e.a, e.b, e.c, e.data);
            else fprintf(f, "%lld %d %c img=%d ea 0x%08X size %u lsa 0x%05X\n", e.ns + t0, b->index, e.kind, e.image, e.a, e.b, e.c);
        }
    }
    fclose(f);
    if (g_cap_file) { fclose(g_cap_file); g_cap_file = nullptr; }
    fprintf(stderr, "[jm-trace] %zu events from %zu threads -> %s\n", total, g_bufs.size(), g_path.c_str());
}

/* Follow this thread? Once a thread has run the job manager it is followed
 * (jobs run under the job manager's context, and their events belong to it). */
bool mine(const spu_context* ctx)
{
    if (g_state.load(std::memory_order_relaxed) != 1) return false;
    if (!t_following) {
        if (ctx->image_id != kJmImage) return false;
        t_following = true;
        t_buf = new Buf;
        t_buf->ev.reserve(1 << 20);
        std::lock_guard<std::mutex> lock(g_mu);
        t_buf->index = (int)g_bufs.size();
        g_bufs.push_back(t_buf);
    }
    const long long t = now_ns();
    if (t > g_end_ns) {
        int one = 1;
        if (g_state.compare_exchange_strong(one, 2)) flush();
        return false;
    }
    return true;
}

void record(char kind, const spu_context* ctx, uint32_t a, uint32_t b, uint32_t c)
{
    t_buf->ev.push_back({ kind, ctx->image_id, a, b, c, now_ns() });
}

/* HDFURY_JM_TRACE_BYTES: a job's DMA bytes, appended to <file>.bin. */
void keep_bytes(const uint8_t* p, uint32_t size)
{
    std::lock_guard<std::mutex> lock(g_mu);
    if (!g_cap_file) return;
    t_buf->ev.back().data = g_cap_off;
    fwrite(p, 1, size, g_cap_file);
    g_cap_off += size;
}

void on_get(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    if (mine(ctx)) {
        record('G', ctx, ea, size, (uint32_t)(ls - ctx->ls));
        if (g_cap_code && (uint32_t)(ls - ctx->ls) == 0x4000u) {   /* a job's code: is it one to keep? */
            t_capturing = ea == g_cap_code && g_cap_left.fetch_sub(1) > 0;
        } else if (t_capturing) {
            keep_bytes(ls, size);
        }
    }
    if (g_prev_get) g_prev_get(ctx, ea, ls, size);
}
void on_put(spu_context* ctx, uint32_t ea, const uint8_t* ls, uint32_t size)
{
    if (mine(ctx)) {
        record('P', ctx, ea, size, (uint32_t)(ls - ctx->ls));
        if (t_capturing) keep_bytes(ls, size);
    }
    if (g_prev_put) g_prev_put(ctx, ea, ls, size);
}
int on_branch(spu_context* ctx)
{
    if (mine(ctx)) record('B', ctx, ctx->pc, ctx->gpr[0]._u32[0], 0);
    return g_prev_branch ? g_prev_branch(ctx) : 0;
}

}  // namespace

/* From main(), not as the program loads: Android's switches come from
 * env.txt, which main() reads. */
void hdfury_jm_trace_start()
{
    const char* e = getenv("HDFURY_JM_TRACE");
    if (!e) return;
    std::string s(e);
    const size_t c1 = s.find(','), c2 = c1 == std::string::npos ? c1 : s.find(',', c1 + 1);
    if (c2 == std::string::npos) return;
    g_path = s.substr(0, c1);
    const double delay = atof(s.c_str() + c1 + 1), secs = atof(s.c_str() + c2 + 1);
    if (secs <= 0) return;
    if (const char* b = getenv("HDFURY_JM_TRACE_BYTES"); b && *b) {
        unsigned code = 0; int jobs = 0;
        if (sscanf(b, "%x,%d", &code, &jobs) == 2 && code && jobs > 0) {
            g_cap_file = fopen((g_path + ".bin").c_str(), "wb");
            if (g_cap_file) { g_cap_code = code; g_cap_left = jobs; }
        }
    }
    std::thread([delay, secs] {
        std::this_thread::sleep_for(std::chrono::duration<double>(delay));
        /* The GET path: native Edge owns g_spu_get_observer and forwards
         * to g_audio_get_hook, so chain there when it is in use. */
        if (g_spu_get_observer) { g_prev_get = g_audio_get_hook; g_audio_get_hook = on_get; }
        else g_spu_get_observer = on_get;
        g_prev_put = g_spu_put_observer; g_spu_put_observer = on_put;
        g_prev_branch = g_spu_branch_hook; g_spu_branch_hook = on_branch;
        g_end_ns = now_ns() + (long long)(secs * 1e9);
        g_state.store(1);
        fprintf(stderr, "[jm-trace] following every job-manager thread for %.1f s -> %s\n", secs, g_path.c_str());
        /* If no event arrives after the window closes, flush anyway. */
        std::this_thread::sleep_for(std::chrono::duration<double>(secs + 2.0));
        int one = 1;
        if (g_state.compare_exchange_strong(one, 2)) flush();
    }).detach();
}
