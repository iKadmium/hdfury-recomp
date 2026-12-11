/*
 * native_resolve.cpp -- an RCS draw's state, from the game's data.
 *
 * The native RCS interpreter (live_rcs.cpp) calls back into the game for each
 * draw, and the game writes the draw's state as RSX commands, which the walker
 * reads back. Here the same state is taken from the records the game reads
 * (docs/RENDERER.md, "Where an RCS draw's state comes from"): at the draw
 * (opcode 0x30) the resolver reads the render context, material, technique,
 * effect and parameter bindings, and keeps what they say -- with copies of
 * the values, as the walker will see them.
 *
 * HDFURY_RESOLVE=verify: nothing uses it yet; when the walker reaches the
 * draw (native_render.cpp, by its marker), what was resolved is compared with
 * the registers the walker rebuilt, and the differences are counted. So far:
 * the vertex constants the parameter bindings set and the vertex program.
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "ppu_recomp.h"
#include "rsx_dispatch.h"

extern "C" const rsx_dispatch* rsx_draw_engine_state(void);   /* patch 0040 */

namespace {
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t rd16(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint16_t)(p[0] << 8 | p[1]); }
bool ok_ea(uint32_t ea, uint32_t n) { return ea >= 0x10000u && (uint64_t)ea + n < 0xF0000000ull; }

/* What one draw's records say. */
struct Resolved {
    bool valid = false;
    uint32_t technique = 0, effect = 0;
    struct Const { uint32_t reg, count, first; };   /* `count` vec4s at values[first..] */
    std::vector<Const> consts;
    std::vector<uint32_t> values;                   /* big-endian words as read, host order */
    uint32_t vp_start = 0, vp_count = 0, vp_hash = 0;   /* the effect's program: slot, instructions, FNV of its words */
    unsigned bindings = 0, vtex = 0, missing = 0;
};
constexpr uint32_t kRing = 4096;
Resolved g_res[kRing];
std::atomic<uint32_t> g_next{1};
thread_local uint32_t t_current;   /* the draw being submitted on this thread */
int g_mode = -1;

int mode()
{
    if (g_mode < 0) {
        const char* e = getenv("HDFURY_RESOLVE");
        g_mode = e && !strcmp(e, "verify") ? 1 : 0;
        if (g_mode) fprintf(stderr, "[resolve] verify: RCS draw state from the game's data, checked against the walker\n");
    }
    return g_mode;
}

uint32_t fnv(uint32_t ea, uint32_t words)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < words; i++) h = (h ^ rd32(ea + 4 * i)) * 16777619u;
    return h;
}

void resolve(Resolved& r, uint32_t Rc)
{
    r = Resolved{};
    const uint32_t table = rd32(Rc + 0xC4), index = rd32(Rc + 0xCC);
    if (!ok_ea(table, 4 * (index + 1))) return;
    const uint32_t mat = rd32(table + 4 * index);
    if (!ok_ea(mat, 0x40)) return;
    const uint32_t techs = rd32(mat + 0xC);
    if (!ok_ea(techs, 8)) return;
    const uint32_t T = rd32(techs + 4) + 64 * rd32(Rc + 0xE0);   /* the technique the pass selected */
    if (!ok_ea(T, 64)) return;
    r.technique = T;
    /* the effect's vertex program */
    const uint32_t E = rd32(T + 0x10);
    if (ok_ea(E, 0x18)) {
        r.effect = E;
        const uint32_t V = E + rd16(E + 0x16);
        if (ok_ea(V, 0x14)) {
            r.vp_count = rd16(V + 0);
            r.vp_start = rd16(V + 2);
            const uint32_t code = V + rd16(V + 0x12);
            if (r.vp_count && r.vp_count <= 512 && ok_ea(code, 16 * r.vp_count)) r.vp_hash = fnv(code, 4 * r.vp_count);
        }
    }
    /* the parameter bindings: (table and index, then a constant register or
     * a vertex texture unit), over the per-draw palette or the material's
     * parameters; entries are 32 bytes, data at +0x18, count at +0x1C */
    const uint32_t list = rd32(T + 0x28), n = rd32(T + 8);
    const uint32_t palette = rd32(Rc + 0xD8), params = rd32(mat + 0x34);
    if (n > 256 || (n && !ok_ea(list, 4 * n))) return;
    for (uint32_t i = 0; i < n; i++) {
        const uint16_t a = rd16(list + 4 * i), b = rd16(list + 4 * i + 2);
        const uint32_t entry = ((a & 0xC000u) == 0xC000u ? palette : params) + 32u * (a & 0x3FFFu);
        r.bindings++;
        if (b & 0x8000u) { r.vtex++; continue; }   /* a vertex texture */
        if (!ok_ea(entry, 32)) { r.missing++; continue; }
        const uint32_t data = rd32(entry + 0x18), count = rd32(entry + 0x1C);
        if (!data || !count || count > 64 || !ok_ea(data, 16 * count)) { r.missing++; continue; }
        r.consts.push_back({ b & 0x7FFFu, count, (uint32_t)r.values.size() });
        for (uint32_t k = 0; k < 4 * count; k++) r.values.push_back(rd32(data + 4 * k));
    }
    r.valid = true;
}

/* ---- the check ---------------------------------------------------------------- */
struct Tally { unsigned long long draws = 0, unresolved = 0, const_vec4 = 0, const_bad = 0, vp_draws = 0, vp_bad = 0, vp_slot_bad = 0; };
Tally g_t;
std::map<uint32_t, unsigned> g_bad_regs;   /* register -> mismatching draws */
int g_logs;

void report()
{
    static auto next = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (std::chrono::steady_clock::now() < next) return;
    next += std::chrono::seconds(10);
    fprintf(stderr, "[resolve] %llu draws checked (%llu not resolved): vertex constants %llu vec4, %llu differ; "
            "vertex program %llu, %llu differ (%llu at another slot)\n",
            g_t.draws, g_t.unresolved, g_t.const_vec4, g_t.const_bad, g_t.vp_draws, g_t.vp_bad, g_t.vp_slot_bad);
    std::vector<std::pair<unsigned, uint32_t>> v;
    for (auto& [reg, c] : g_bad_regs) v.push_back({ c, reg });
    std::sort(v.rbegin(), v.rend());
    if (!v.empty()) {
        fprintf(stderr, "[resolve]   constant registers that differ most:");
        for (size_t i = 0; i < v.size() && i < 12; i++) fprintf(stderr, " c%u:%u", v[i].second, v[i].first);
        fputc('\n', stderr);
    }
}
}  // namespace

/* live_rcs.cpp, at opcode 0x30, before the Edge builder: resolve this draw. */
extern "C" void hdfury_resolve_rcs(uint32_t Rc)
{
    if (!mode()) { t_current = 0; return; }
    const uint32_t id = g_next.fetch_add(1) % kRing;
    resolve(g_res[id], Rc);
    t_current = id ? id : 0;
}
/* ... and after it: nothing more to attach. */
extern "C" void hdfury_resolve_rcs_done(void) { t_current = 0; }
/* native_render.cpp: the draw being submitted on this thread (its records keep it). */
extern "C" uint32_t hdfury_resolve_current(void) { return t_current; }

/* native_render.cpp, at the walker's draw with that record. */
extern "C" void hdfury_resolve_check(uint32_t id)
{
    if (!mode() || !id) return;
    const Resolved& r = g_res[id % kRing];
    g_t.draws++;
    if (!r.valid) { g_t.unresolved++; report(); return; }
    const rsx_dispatch* w = rsx_draw_engine_state();
    for (const auto& c : r.consts) {
        for (uint32_t k = 0; k < c.count; k++) {
            const uint32_t reg = c.reg + k;
            if (reg >= RSX_DSP_NUM_CONSTANTS) break;
            g_t.const_vec4++;
            if (memcmp(w->constants[reg], &r.values[c.first + 4 * k], 16)) {
                g_t.const_bad++;
                g_bad_regs[reg]++;
                if (g_logs < 6) {
                    g_logs++;
                    const uint32_t* v = &r.values[c.first + 4 * k];
                    fprintf(stderr, "[resolve] c%u: resolved %08X %08X %08X %08X, walker %08X %08X %08X %08X (technique %08X)\n",
                            reg, v[0], v[1], v[2], v[3], w->constants[reg][0], w->constants[reg][1], w->constants[reg][2],
                            w->constants[reg][3], r.technique);
                }
            }
        }
    }
    if (r.vp_hash) {
        g_t.vp_draws++;
        const uint32_t start = rsx_dsp_vp_start(w);
        uint32_t h = 2166136261u;
        if (r.vp_start + r.vp_count <= RSX_DSP_VP_INSTR)
            for (uint32_t i = 0; i < 4 * r.vp_count; i++) h = (h ^ w->vp[4 * r.vp_start + i]) * 16777619u;
        if (h != r.vp_hash) g_t.vp_bad++;
        else if (start != r.vp_start) g_t.vp_slot_bad++;
    }
    report();
}
