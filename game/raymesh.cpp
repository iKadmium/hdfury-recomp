// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * raymesh.cpp -- the RayMesh SPU job done natively (docs/SPU_JOBS.md,
 * "RayMesh"): a line segment against the track's collision mesh, nearest
 * hit. Each craft casts seven short rays down at the track every frame
 * (~3,300 jobs a second at 60 fps); the game's main thread waits for them at
 * the job queue's barrier.
 *
 * Worked out clean-room from the job's inputs and outputs (HDFURY_JM_TRACE_
 * BYTES) and its code's behaviour, then checked against the job: on 600
 * captured jobs every hit matched (distance, point and normal to ~1e-6) and
 * every miss.
 *
 * The job (its descriptor: 16-byte entries {LS, word, size, address}):
 *   entry 1 (+0x1C): the query -- segment start (x, y, z, 1) at +0, end at +16
 *   entry 2 (+0x2C): the node table -- 4096 u32 node addresses (0: none)
 *   entry 4 (+0x4C): the result, 176 bytes; the game resets it before every
 *                    submit (distance 100000, the rest 0 but +4), so a miss
 *                    writes nothing
 * A node: its box at +0x80 (min) and +0x90 (max); three (address, count)
 * runs at +0xA0: vertex floats (count = 3 x vertices), a float per vertex,
 * u16 index triples (count = triangles).
 * On a hit, nearest along the segment, the job writes:
 *   +8 0x01000000; +16, +32 the segment (the query's first 32 bytes);
 *   +48 the distance (t x length); +64 the hit point (x, y, z, 0);
 *   +80 the unit normal, (e1 x e2) normalised, and a near-zero w;
 *   +112 the node's index in the table; +116 the mean of the floats at
 *   (per-vertex run + 12 x index) for the three vertices -- a stride of 12
 *   over a 4-byte array, so a value past the run reads other data (the
 *   SPU flushes denormals to zero), times 1/3 truncated (0x3EAAAAAA);
 *   +120 1.
 *
 * HDFURY_RAYMESH: 1 (the default) casts natively and submits no job (the
 * queue's barrier wakes the workers itself: light_probes.cpp); check runs
 * the job and compares every result with the native cast at the barrier;
 * 0 is the game's job.
 */
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <thread>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "ppu_recomp.h"

extern uint8_t* vm_base;

namespace {
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t rd16(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint16_t)(p[0] << 8 | p[1]); }
float rdf(uint32_t ea) { const uint32_t w = rd32(ea); float f; memcpy(&f, &w, 4); return f; }
void wr32(uint32_t ea, uint32_t w) { uint8_t* p = vm_base + ea; p[0] = (uint8_t)(w >> 24); p[1] = (uint8_t)(w >> 16); p[2] = (uint8_t)(w >> 8); p[3] = (uint8_t)w; }
void wrf(uint32_t ea, float f) { uint32_t w; memcpy(&w, &f, 4); wr32(ea, w); }
bool plausible(uint32_t ea) { return ea >= 0x10000u && ea < 0x40000000u; }

constexpr uint32_t kCode = 0x006B1100;   /* the job's code (module 6a9bbdb29c7f) */
constexpr uint32_t kResultBytes = 176;

int mode()   /* 0 off, 1 native, 2 check */
{
    static const int m = [] {
        const char* e = getenv("HDFURY_RAYMESH");
        if (!e || !*e) return 1;
        if (!strcmp(e, "check")) return 2;
        return *e == '0' ? 0 : 1;
    }();
    return m;
}

struct V3 { double x, y, z; };
V3 sub(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
V3 cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
double dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 rdv(uint32_t ea) { return { rdf(ea), rdf(ea + 4), rdf(ea + 8) }; }

/* The segment A + t (B - A), t in [0, 1], against a box (slabs), a little
 * wider than the box: the job's own test is coarser, never narrower. */
bool crosses(V3 a, V3 d, V3 lo, V3 hi)
{
    const double pad = 1e-3, A[3] = { a.x, a.y, a.z }, D[3] = { d.x, d.y, d.z };
    const double L[3] = { lo.x - pad, lo.y - pad, lo.z - pad }, H[3] = { hi.x + pad, hi.y + pad, hi.z + pad };
    double t0 = 0.0, t1 = 1.0;
    for (int k = 0; k < 3; k++) {
        if (std::fabs(D[k]) < 1e-12) {
            if (A[k] < L[k] || A[k] > H[k]) return false;
            continue;
        }
        double u = (L[k] - A[k]) / D[k], v = (H[k] - A[k]) / D[k];
        if (u > v) std::swap(u, v);
        t0 = std::max(t0, u);
        t1 = std::min(t1, v);
        if (t0 > t1) return false;
    }
    return true;
}

float ftz(uint32_t w)   /* as the SPU reads a float: denormals are zero */
{
    if (((w >> 23) & 0xFF) == 0) return 0.0f;
    float f; memcpy(&f, &w, 4); return f;
}

std::atomic<unsigned long long> g_casts{0}, g_hits{0}, g_ns{0}, g_ok{0}, g_bad{0};

/* The table's nodes, with their boxes: read once a frame (rebuilt after
 * each barrier of the queue), not per ray. The track streams, so the table
 * changes between frames, not within one. */
struct Node { uint32_t ea, index; float lo[3], hi[3]; };
struct Nodes { uint32_t table = 0; bool stale = true; std::vector<Node> list; };
Nodes g_nodes;
std::mutex g_nodes_mu;

const std::vector<Node>& nodes_of(uint32_t table)
{
    std::lock_guard<std::mutex> lk(g_nodes_mu);
    if (g_nodes.stale || g_nodes.table != table) {
        g_nodes.list.clear();
        for (uint32_t i = 0; i < 4096; i++) {
            const uint32_t node = rd32(table + 4 * i);
            if (!plausible(node)) continue;
            Node n{ node, i, {}, {} };
            for (int k = 0; k < 3; k++) { n.lo[k] = rdf(node + 0x80 + 4 * k); n.hi[k] = rdf(node + 0x90 + 4 * k); }
            g_nodes.list.push_back(n);
        }
        g_nodes.table = table;
        g_nodes.stale = false;
    }
    return g_nodes.list;
}

/* One cast: the result slot as the job would leave it (starting from what is
 * in guest memory). */
struct Hit { bool hit = false; uint8_t bytes[kResultBytes]; };
Hit cast(uint32_t query, const std::vector<Node>& nodes, uint32_t result)
{
    Hit h;
    memcpy(h.bytes, vm_base + result, kResultBytes);
    auto put32 = [&](uint32_t off, uint32_t w) { h.bytes[off] = (uint8_t)(w >> 24); h.bytes[off + 1] = (uint8_t)(w >> 16); h.bytes[off + 2] = (uint8_t)(w >> 8); h.bytes[off + 3] = (uint8_t)w; };
    auto putf = [&](uint32_t off, float f) { uint32_t w; memcpy(&w, &f, 4); put32(off, w); };
    const V3 A = rdv(query), B = rdv(query + 16), D = sub(B, A);
    double best_t = 2.0;
    const Node* best_node = nullptr;
    uint32_t ia = 0, ib = 0, ic = 0, best_wrun = 0;
    V3 best_e1{}, best_e2{}, best_p0{};
    for (const Node& nd : nodes) {
        if (!crosses(A, D, { nd.lo[0], nd.lo[1], nd.lo[2] }, { nd.hi[0], nd.hi[1], nd.hi[2] })) continue;
        const uint32_t node = nd.ea;
        const uint32_t va = rd32(node + 0xA0), vn = rd32(node + 0xA4);
        const uint32_t wa = rd32(node + 0xA8);
        const uint32_t ta = rd32(node + 0xB0), tn = rd32(node + 0xB4);
        if (!plausible(va) || !plausible(ta) || vn > 3 * 65536 || tn > 65536) continue;
        const uint32_t nv = vn / 3;
        for (uint32_t k = 0; k < tn; k++) {
            const uint32_t a = rd16(ta + 6 * k), b = rd16(ta + 6 * k + 2), c = rd16(ta + 6 * k + 4);
            if (a >= nv || b >= nv || c >= nv) continue;
            const V3 p0 = rdv(va + 12 * a), p1 = rdv(va + 12 * b), p2 = rdv(va + 12 * c);
            const V3 e1 = sub(p1, p0), e2 = sub(p2, p0), hv = cross(D, e2);
            const double det = dot(e1, hv);
            if (std::fabs(det) < 1e-12) continue;
            const V3 s = sub(A, p0);
            const double u = dot(s, hv) / det;
            if (u < 0.0 || u > 1.0) continue;
            const V3 q = cross(s, e1);
            const double v = dot(D, q) / det;
            if (v < 0.0 || u + v > 1.0) continue;
            const double t = dot(e2, q) / det;
            if (t < 0.0 || t > 1.0 || t >= best_t) continue;
            best_t = t; best_node = &nd; ia = a; ib = b; ic = c; best_wrun = wa;
            best_e1 = e1; best_e2 = e2; best_p0 = p0;
        }
    }
    if (!best_node) {   /* a miss: the job's miss state (the slot's +4 kept) */
        for (uint32_t off = 8; off < kResultBytes; off += 4) put32(off, 0);
        put32(48, 0x47C35000u);   /* 100000.0 */
        return h;
    }
    h.hit = true;
    put32(8, 0x01000000u);
    memcpy(h.bytes + 16, vm_base + query, 32);
    putf(48, (float)(best_t * std::sqrt(dot(D, D))));
    const V3 p = { A.x + best_t * D.x, A.y + best_t * D.y, A.z + best_t * D.z };
    putf(64, (float)p.x); putf(68, (float)p.y); putf(72, (float)p.z); put32(76, 0);
    V3 n = cross(best_e1, best_e2);
    const double len = std::sqrt(dot(n, n));
    if (len > 0) n = { n.x / len, n.y / len, n.z / len };
    putf(80, (float)n.x); putf(84, (float)n.y); putf(88, (float)n.z);
    putf(92, (float)dot(n, sub(p, best_p0)));   /* the plane through the hit: ~0, as the job's */
    put32(112, best_node->index);
    float third; { const uint32_t w = 0x3EAAAAAAu; memcpy(&third, &w, 4); }
    const float sum = (ftz(rd32(best_wrun + 12 * ia)) + ftz(rd32(best_wrun + 12 * ib))) + ftz(rd32(best_wrun + 12 * ic));
    putf(116, sum * third);
    put32(120, 1);
    put32(124, 0);
    return h;
}

/* Native mode: casts on host worker threads, as the job ran on SPU workers.
 * The submit returns at once; the queue's barrier, where the game waits for
 * the jobs anyway, waits for them. */
struct Work { uint32_t query, table, result; };
std::mutex g_w_mu;
std::condition_variable g_w_cv, g_w_done;
std::deque<Work> g_work;
int g_inflight = 0;

void worker()
{
    for (;;) {
        Work w;
        {
            std::unique_lock<std::mutex> lk(g_w_mu);
            g_w_cv.wait(lk, [] { return !g_work.empty(); });
            w = g_work.front();
            g_work.pop_front();
        }
        const auto t0 = std::chrono::steady_clock::now();
        const Hit h = cast(w.query, nodes_of(w.table), w.result);
        memcpy(vm_base + w.result, h.bytes, kResultBytes);
        g_ns += (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        g_casts++;
        if (h.hit) g_hits++;
        std::lock_guard<std::mutex> lk(g_w_mu);
        if (--g_inflight == 0) g_w_done.notify_all();
    }
}

/* Check mode: the native answer per result slot, compared at the barrier. */
struct Pending { uint32_t result; Hit h; };
std::mutex g_mu;
std::vector<Pending> g_pending;
uint32_t g_queue = 0;
float g_max_err = 0;

void report()
{
    static auto next = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    const auto now = std::chrono::steady_clock::now();
    if (now < next) return;
    next = now + std::chrono::seconds(10);
    const unsigned long long n = g_casts.exchange(0), hits = g_hits.exchange(0), ns = g_ns.exchange(0);
    if (mode() == 2) {
        fprintf(stderr, "[raymesh] check: %llu casts, %llu hits, %.1f us each; %llu match, %llu differ, worst float diff %.3g\n", n, hits,
                n ? ns / 1000.0 / (double)n : 0.0, g_ok.exchange(0), g_bad.exchange(0), (double)g_max_err);
        g_max_err = 0;
    } else {
        fprintf(stderr, "[raymesh] native: %llu casts (%.0f/s), %llu hits, %.1f us each, no jobs\n", n, n / 10.0, hits,
                n ? ns / 1000.0 / (double)n : 0.0);
    }
}
}  // namespace

void hdfury_barrier_native_note(uint32_t queue);   /* light_probes.cpp: wake the workers at its barrier */

/* job_submit.cpp, for each submit: true when the job was done here and must
 * not be submitted. */
bool hdfury_raymesh_submit(uint32_t queue, uint32_t desc)
{
    const int m = mode();
    if (!m || !plausible(desc) || rd32(desc + 0x0C) != kCode) return false;
    const uint32_t query = rd32(desc + 0x1C), table = rd32(desc + 0x2C), result = rd32(desc + 0x4C);
    if (!plausible(query) || !plausible(table) || !plausible(result)) return false;
    if (m == 2) {
        const auto t0 = std::chrono::steady_clock::now();
        Hit h = cast(query, nodes_of(table), result);
        g_ns += (unsigned long long)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        g_casts++;
        if (h.hit) g_hits++;
        std::lock_guard<std::mutex> lk(g_mu);
        g_queue = queue;
        if (g_pending.size() < 4096) g_pending.push_back({ result, h });
        return false;
    }
    static const bool started = [] {
        const char* e = getenv("HDFURY_RAYMESH_THREADS");
        const int n = e && atoi(e) > 0 ? atoi(e) : 2;
        for (int i = 0; i < n; i++) std::thread(worker).detach();
        return true;
    }();
    (void)started;
    nodes_of(table);   /* built here, once a frame, before the workers read it */
    {
        std::lock_guard<std::mutex> lk(g_w_mu);
        g_work.push_back({ query, table, result });
        g_inflight++;
    }
    g_w_cv.notify_one();
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_queue = queue;
    }
    hdfury_barrier_native_note(queue);
    return true;
}

/* light_probes.cpp's barrier: before the game's, the native casts finish
 * (they are the queue's jobs); after it, in check mode, the jobs' results
 * against the native ones. */
void hdfury_raymesh_wait(uint32_t queue)
{
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (queue != g_queue) return;
    }
    {
        std::unique_lock<std::mutex> lk(g_w_mu);
        g_w_done.wait(lk, [] { return g_inflight == 0; });
    }
    {
        std::lock_guard<std::mutex> lk(g_nodes_mu);
        g_nodes.stale = true;   /* the next frame's casts read the table again */
    }
    if (mode() == 1) report();
}

void hdfury_raymesh_barrier(uint32_t queue)
{
    if (mode() != 2) return;
    std::lock_guard<std::mutex> lk(g_mu);
    if (queue != g_queue || g_pending.empty()) return;
    {
        std::lock_guard<std::mutex> lk2(g_nodes_mu);
        g_nodes.stale = true;
    }
    for (const Pending& p : g_pending) {
        const uint8_t* job = vm_base + p.result;
        bool same = true;
        for (uint32_t off = 0; off < kResultBytes && same; off += 4) {
            if (off == 92) continue;   /* the plane's w: rounding noise either way */
            uint32_t a, b;
            memcpy(&a, job + off, 4); memcpy(&b, p.h.bytes + off, 4);
            if (a == b) continue;
            const bool is_float = off == 48 || (off >= 64 && off < 76) || (off >= 80 && off < 92);
            if (!is_float) { same = false; break; }
            float fa, fb;
            const uint32_t ba = __builtin_bswap32(a), bb = __builtin_bswap32(b);
            memcpy(&fa, &ba, 4); memcpy(&fb, &bb, 4);
            const float err = std::fabs(fa - fb) / std::max(1.0f, std::fabs(fa));
            if (err > g_max_err) g_max_err = err;
            if (err > 1e-3f) same = false;
        }
        if (same) g_ok++;
        else {
            g_bad++;
            static int logs;
            if (logs++ < 6) {
                fprintf(stderr, "[raymesh] differs at result 0x%08X:\n  job   ", p.result);
                for (uint32_t off = 0; off < 128; off += 4) fprintf(stderr, "%08X ", rd32(p.result + off));
                fprintf(stderr, "\n  native ");
                for (uint32_t off = 0; off < 128; off += 4) fprintf(stderr, "%02X%02X%02X%02X ", p.h.bytes[off], p.h.bytes[off + 1], p.h.bytes[off + 2], p.h.bytes[off + 3]);
                fprintf(stderr, "\n");
            }
        }
    }
    g_pending.clear();
    report();
}
