/*
 * native_resolve.cpp -- an RCS draw's state, from the game's data.
 *
 * The native RCS interpreter (live_rcs.cpp) calls back into the game for each
 * draw, and the game writes the draw's state as RSX commands, which the walker
 * reads back. Here the same state is taken from the records the game reads
 * (docs/RENDERER.md, "Where an RCS draw's state comes from"): the render
 * context, material, technique, effect, parameter bindings and render-state
 * flags, turned into the registers they set by the rules the game's writers
 * follow (clean-room notes, not a translation of them).
 *
 * HDFURY_RESOLVE=verify: when the walker reaches the draw (native_render.cpp,
 * by its record's marker), each register, constant and program word the
 * resolver says the draw sets is compared with what the walker rebuilt.
 *
 * HDFURY_RESOLVE=mirror: the walker's whole state as a stream begins (a
 * marker live_rcs.cpp writes), plus what the resolver says each draw of the
 * stream sets, against the walker's whole state at every draw and at the
 * stream's end. What differs is state the stream's commands carry that the
 * resolver does not: before the commands can go, nothing a draw reads.
 *
 * Nothing draws from it yet.
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "ppu_recomp.h"
#include "rsx_dispatch.h"

extern "C" const rsx_dispatch* rsx_draw_engine_state(void);   /* patch 0040 */
extern "C" uint64_t rsx_fp_structure_key(const uint8_t* ucode, uint32_t max_bytes, uint64_t seed);   /* patch 0038 */
extern "C" uint32_t rsx_fp_program_size(const uint8_t* ucode, uint32_t max_bytes);
extern "C" uint32_t cellGcmResolveLocated(int is_local, uint32_t offset);

namespace {
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t rd16(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint16_t)(p[0] << 8 | p[1]); }
float rdf(uint32_t ea) { const uint32_t u = rd32(ea); float f; memcpy(&f, &u, 4); return f; }
bool ok_ea(uint32_t ea, uint32_t n) { return ea >= 0x10000u && (uint64_t)ea + n < 0xF0000000ull; }

using Regs = std::vector<std::pair<uint32_t, uint32_t>>;   /* (method, value), in the order written */

/* What one draw's records say it sets. */
struct Resolved {
    bool valid = false;
    uint32_t technique = 0;
    struct Const { uint32_t reg, count, first; };   /* `count` vec4s at values[first..] */
    std::vector<Const> consts;                      /* the program's own (when it was loaded), then the bindings' */
    std::vector<uint32_t> values;
    uint32_t vp_start = 0, vp_count = 0, vp_code = 0;   /* the effect's vertex program: slot, instructions, words */
    Regs regs;                                      /* program setup, fragment textures, render state */
    uint64_t fp_key = 0;                            /* the fragment program's structure (its constants aside) */
    bool fp_copied = false;                         /* the game copies it into a ring, constants patched in */
};
constexpr uint32_t kRing = 4096;
Resolved g_res[kRing];
std::atomic<uint32_t> g_next{1};
thread_local uint32_t t_current;   /* the draw being submitted on this thread */
thread_local bool t_vp_loaded;     /* an opcode 0x1C since the last draw loaded the effect */
thread_local Regs t_rs;            /* what the last render-state write (opcode 0x1D) of this stream set */
int g_mode = -1;

int mode()
{
    if (g_mode < 0) {
        const char* e = getenv("HDFURY_RESOLVE");
        g_mode = e && !strcmp(e, "verify") ? 1 : e && !strcmp(e, "mirror") ? 2 : 0;
        if (g_mode == 1) fprintf(stderr, "[resolve] verify: RCS draw state from the game's data, checked against the walker\n");
        if (g_mode == 2) fprintf(stderr, "[resolve] mirror: the walker's state at a stream's start plus the resolved state, against the walker\n");
    }
    return g_mode;
}

void add_consts(Resolved& r, uint32_t reg, uint32_t count, uint32_t data)
{
    r.consts.push_back({ reg, count, (uint32_t)r.values.size() });
    for (uint32_t k = 0; k < 4 * count; k++) r.values.push_back(rd32(data + 4 * k));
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

    /* The effect's vertex program record V: instruction count and start slot
     * (u16 +0, +2), input and output masks (+4, +8), 0x1EF8 (+0xC), the code
     * at V + u16(+0x12); its own constants, u16(+0x16) of them, register
     * numbers (u32) from +0x18 and their vec4s after, 16-byte aligned. */
    const uint32_t E = rd32(T + 0x10);
    if (ok_ea(E, 0x18)) {
        const uint32_t V = E + rd16(E + 0x16);
        if (ok_ea(V, 0x18)) {
            const uint32_t n = rd16(V + 0), start = rd16(V + 2), code = V + rd16(V + 0x12);
            if (n && start + n <= RSX_DSP_VP_INSTR && ok_ea(code, 16 * n)) { r.vp_start = start; r.vp_count = n; r.vp_code = code; }
            r.regs.push_back({ 0x1EA0, start });
            r.regs.push_back({ 0x1FF0, rd32(V + 4) });
            r.regs.push_back({ 0x1FF4, rd32(V + 8) });
            r.regs.push_back({ 0x1EF8, rd32(V + 0xC) });
            const uint32_t nc = rd16(V + 0x16), data = V + ((4 * nc + 39) & ~15u);
            if (t_vp_loaded && nc <= 512 && ok_ea(V + 0x18, 4 * nc) && ok_ea(data, 16 * nc))
                for (uint32_t k = 0; k < nc; k++) add_consts(r, rd32(V + 0x18 + 4 * k), 1, data + 16 * k);
        }
    }
    t_vp_loaded = false;

    /* The bindings: two u16 each, the first an entry (per-draw palette when
     * its top bits are 11, else the material's parameters; 32 bytes, data at
     * +0x18, count or texture object at +0x1C), the second a vertex constant
     * register or, top bit set, a texture unit. Vertex ones first (T+8 of
     * them), then fragment ones (T+0xC). */
    const uint32_t list = rd32(T + 0x28), nv = rd32(T + 8), nf = rd32(T + 0xC);
    const uint32_t palette = rd32(Rc + 0xD8), params = rd32(mat + 0x34);
    if (nv > 256 || nf > 256 || (nv + nf && !ok_ea(list, 4 * (nv + nf)))) return;
    static const uint32_t tex_reg[11] = { 0x1A00, 0x1A04, 0x1A08, 0x1A0C, 0x1A10, 0x1A14, 0x1A18, 0x1A1C, 0x1840, 0x0B00, 0x1D00 };
    for (uint32_t i = 0; i < nv + nf; i++) {
        const uint16_t a = rd16(list + 4 * i), b = rd16(list + 4 * i + 2);
        const uint32_t entry = ((a & 0xC000u) == 0xC000u ? palette : params) + 32u * (a & 0x3FFFu);
        if (!ok_ea(entry, 32)) continue;
        if (i < nv && !(b & 0x8000u)) {   /* vertex constants */
            const uint32_t data = rd32(entry + 0x18), count = rd32(entry + 0x1C);
            if (data && count && count <= 64 && ok_ea(data, 16 * count)) add_consts(r, b & 0x7FFFu, count, data);
        } else if (b & 0x8000u) {         /* a texture object (11 words: the unit's block, control3, 0x0B00, 0x1D00) */
            const uint32_t obj = rd32(entry + 0x1C), u = b & 0x7FFFu;
            if (i < nv || u >= 16 || !ok_ea(obj, 44)) continue;   /* vertex textures: none seen yet */
            for (int k = 0; k < 11; k++) r.regs.push_back({ k < 8 ? tex_reg[k] + 32 * u : tex_reg[k] + 4 * u, rd32(obj + 4 * k) });
        }
    }

    /* The fragment program record F: its header H = F + u16(F+0x16) has the
     * size (+0), texture-coordinate masks (u16 +4: bit 4 of each control, +6: bit 0), the shader control
     * word (+8) and the code at H + u32(+0x10). */
    const uint32_t F = rd32(T + 0x14);
    r.fp_copied = (rd32(Rc + 4) & 0x800u) != 0;
    if (ok_ea(F, 0x18)) {
        const uint32_t H = F + rd16(F + 0x16);
        if (ok_ea(H, 0x14)) {
            const uint32_t size = rd32(H), code = H + rd32(H + 0x10);
            if (size && size <= 0x8000 && ok_ea(code, size)) r.fp_key = rsx_fp_structure_key(vm_base + code, size, 0);
            r.regs.push_back({ 0x1D60, rd32(H + 8) });
            const uint32_t m4 = rd16(H + 4), m6 = rd16(H + 6);   /* bit 4 from +4, bit 0 from +6 */
            for (uint32_t i = 0; i < 10; i++) r.regs.push_back({ 0x0B40 + 4 * i, (m6 >> i & 1u) | (m4 >> i & 1u) << 4 });
        }
    }
    r.regs.insert(r.regs.end(), t_rs.begin(), t_rs.end());
    r.valid = true;
}

/* The render state the material's flag word f (+0x10) and the render
 * context's c (Rc+4) set: what 0x3A7D30 writes. */
void render_state(uint32_t Rc, uint32_t mat)
{
    t_rs.clear();
    const uint32_t c = rd32(Rc + 4), f = rd32(mat + 0x10);
    auto put = [](uint32_t m, uint32_t v) { t_rs.push_back({ m, v }); };
    auto b = [](uint32_t x, int bit) { return x >> bit & 1u; };
    put(0x183C, b(f, 4));
    put(0x0A74, b(f, 3) & b(c, 7));   /* depth test */
    uint32_t depth_write;
    if ((c & 0x8u) && (f & 0x80u)) {   /* the context masks this material's blending and alpha test */
        put(0x1D7C, 1u | 1u << 4 | b(c, 10) << 8 | 0xFFFFu << 16);
        put(0x0310, 0); put(0x0304, 0);
        depth_write = b(c, 6);
    } else {
        put(0x1D7C, (rd32(Rc + 0xB0) != 0 ? 1u : 0u) | b(c, 9) << 4 | b(c, 10) << 8 | 0xFFFFu << 16);
        put(0x0310, b(f, 0)); put(0x0304, b(f, 1));
        const uint32_t sf = rd16(mat + 0x14), df = rd16(mat + 0x16);
        put(0x0314, sf | sf << 16); put(0x0318, df | df << 16);
        put(0x0308, rd32(mat + 0x18)); put(0x030C, (uint32_t)(int64_t)(rdf(mat + 0x1C) * 255.0f));
        depth_write = (f & 0x4u) ? b(c, 6) : 0;
    }
    put(0x0A70, depth_write);
    const uint32_t rgb = (f & 0x20u) ? b(c, 4) : 0, al = (f & 0x40u) ? b(c, 5) : 0;
    put(0x0324, al << 24 | rgb << 16 | rgb << 8 | rgb);
    const uint32_t nib = rgb << 7 | rgb << 6 | rgb << 5 | al << 4;
    put(0x0370, nib | nib << 4 | nib << 8);
}

/* ---- verify ------------------------------------------------------------------- */
struct Tally { unsigned long long draws = 0, unresolved = 0, vec4 = 0, vec4_bad = 0, vp = 0, vp_bad = 0, regs = 0, regs_bad = 0, fp = 0, fp_bad = 0; };
Tally g_t;
std::map<uint32_t, unsigned long long> g_bad;   /* method, or 0x10000 + constant -> differing draws */
int g_logs;

std::string name(uint32_t k)
{
    char b[32];
    if (k >= 0x20000) snprintf(b, sizeof b, "vp%u+", k - 0x20000);
    else if (k >= 0x10000) snprintf(b, sizeof b, "c%u", k - 0x10000);
    else snprintf(b, sizeof b, "%04X", k);
    return b;
}
std::string top(const std::map<uint32_t, unsigned long long>& m, size_t n)
{
    std::vector<std::pair<unsigned long long, uint32_t>> v;
    for (auto& [k, c] : m) v.push_back({ c, k });
    std::sort(v.rbegin(), v.rend());
    std::string s;
    for (size_t i = 0; i < v.size() && i < n; i++) s += " " + name(v[i].second) + ":" + std::to_string(v[i].first);
    return s.empty() ? " none" : s;
}
bool due()
{
    static auto next = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (std::chrono::steady_clock::now() < next) return false;
    next += std::chrono::seconds(10);
    return true;
}

uint64_t walker_fp_key(const rsx_dispatch* w)
{
    const uint32_t fpv = rsx_dsp_reg(w, 0x08E4);
    const uint32_t ea = cellGcmResolveLocated((fpv & 3) == 1, fpv & ~3u);
    if (!ea || ea >= 0xF0000000u) return 0;
    const uint32_t size = rsx_fp_program_size(vm_base + ea, 0x8000);
    return size ? rsx_fp_structure_key(vm_base + ea, size, 0) : 0;
}

void verify(const Resolved& r)
{
    g_t.draws++;
    if (!r.valid) { g_t.unresolved++; return; }
    const rsx_dispatch* w = rsx_draw_engine_state();
    /* constants: the last write of each register is what the walker holds */
    std::map<uint32_t, const uint32_t*> last;
    for (const auto& c : r.consts)
        for (uint32_t k = 0; k < c.count && c.reg + k < RSX_DSP_NUM_CONSTANTS; k++) last[c.reg + k] = &r.values[c.first + 4 * k];
    for (auto& [reg, v] : last) {
        g_t.vec4++;
        if (memcmp(w->constants[reg], v, 16)) {
            g_t.vec4_bad++; g_bad[0x10000 + reg]++;
            if (g_logs < 6) {
                g_logs++;
                fprintf(stderr, "[resolve] c%u: resolved %08X %08X %08X %08X, walker %08X %08X %08X %08X\n", reg, v[0], v[1], v[2], v[3],
                        w->constants[reg][0], w->constants[reg][1], w->constants[reg][2], w->constants[reg][3]);
            }
        }
    }
    if (r.vp_code) {
        g_t.vp++;
        for (uint32_t i = 0; i < 4 * r.vp_count; i++)
            if (w->vp[4 * r.vp_start + i] != rd32(r.vp_code + 4 * i)) { g_t.vp_bad++; break; }
    }
    std::map<uint32_t, uint32_t> lastr;
    for (auto& [m, v] : r.regs) lastr[m] = v;
    for (auto& [m, v] : lastr) {
        g_t.regs++;
        if (rsx_dsp_reg(w, m) != v) {
            g_t.regs_bad++; g_bad[m]++;
            if (g_logs < 12) { g_logs++; fprintf(stderr, "[resolve] %04X: resolved %08X, walker %08X\n", m, v, rsx_dsp_reg(w, m)); }
        }
    }
    if (r.fp_key) { g_t.fp++; if (walker_fp_key(w) != r.fp_key) g_t.fp_bad++; }
    if (due())
        fprintf(stderr, "[resolve] %llu draws (%llu not resolved): constants %llu vec4, %llu differ; vertex programs %llu, %llu differ; "
                "registers %llu, %llu differ; fragment programs %llu, %llu differ; differing:%s\n",
                g_t.draws, g_t.unresolved, g_t.vec4, g_t.vec4_bad, g_t.vp, g_t.vp_bad, g_t.regs, g_t.regs_bad, g_t.fp, g_t.fp_bad,
                top(g_bad, 24).c_str());
}

/* ---- mirror ------------------------------------------------------------------- */
struct Mirror {
    bool on = false;
    uint32_t regs[0x800];   /* subchannel 0, methods below 0x2000 */
    uint32_t consts[RSX_DSP_NUM_CONSTANTS][4];
    uint32_t vp[RSX_DSP_VP_WORDS];
};
Mirror g_m;
struct MTally { unsigned long long streams = 0, draws = 0, unresolved = 0, unmarked = 0, clean = 0, ends = 0, ends_clean = 0,
                tainted = 0, tainted_bad = 0, ends_tainted = 0; };
bool g_taint;   /* this stream had a draw without a record */
std::map<uint32_t, unsigned long long> g_mreg_clean;   /* differences in streams without one */
MTally g_mt;
std::map<uint32_t, unsigned long long> g_mreg, g_mreg_end;
unsigned g_draws_in_stream;

/* The draw's own (the geometry and index array its record carries, the
 * program address of a copy), and upload data ports (the state is in vp[],
 * constants[]). */
bool skip(uint32_t m)
{
    return m == 0x0100 || m == 0x08E4 || (m >= 0x1680 && m < 0x1800) || m == 0x1800 || m == 0x1808 || m == 0x1814 ||
           m == 0x181C || m == 0x1820 || m == 0x1824 || m == 0x1EFC || m == 0x1E9C || (m >= 0x1C00 && m < 0x1D00) ||
           (m >= 0x0B80 && m < 0x0C00) || (m >= 0x1F00 && m < 0x1F80);
}
void apply(const Resolved& r)
{
    for (const auto& c : r.consts)
        for (uint32_t k = 0; k < c.count && c.reg + k < RSX_DSP_NUM_CONSTANTS; k++) memcpy(g_m.consts[c.reg + k], &r.values[c.first + 4 * k], 16);
    if (r.vp_code)
        for (uint32_t i = 0; i < 4 * r.vp_count; i++) g_m.vp[4 * r.vp_start + i] = rd32(r.vp_code + 4 * i);
    for (auto& [m, v] : r.regs) g_m.regs[m >> 2] = v;
}
bool mdiff(const rsx_dispatch* w, std::map<uint32_t, unsigned long long>& into)
{
    bool clean = true;
    for (uint32_t i = 0; i < 0x800; i++)
        if (g_m.regs[i] != w->regs[i] && !skip(4 * i)) { into[4 * i]++; clean = false; }
    for (uint32_t i = 0; i < RSX_DSP_NUM_CONSTANTS; i++)
        if (memcmp(g_m.consts[i], w->constants[i], 16)) { into[0x10000 + i]++; clean = false; }
    for (uint32_t i = 0; i < RSX_DSP_VP_INSTR; i++)
        if (memcmp(&g_m.vp[4 * i], &w->vp[4 * i], 16)) { into[0x20000 + i / 32 * 32]++; clean = false; }
    return clean;
}
void mirror(const Resolved* r)
{
    if (!g_m.on) return;
    g_mt.draws++;
    g_draws_in_stream++;
    if (!r) { g_mt.unmarked++; g_taint = true; }
    else if (!r->valid) g_mt.unresolved++;
    else apply(*r);
    if (g_taint) { g_mt.tainted++; if (!mdiff(rsx_draw_engine_state(), g_mreg)) g_mt.tainted_bad++; }
    else if (mdiff(rsx_draw_engine_state(), g_mreg_clean)) g_mt.clean++;
    if (due()) {
        fprintf(stderr, "[resolve] mirror: %llu streams, %llu draws (%llu not resolved, %llu without a record), %llu equal to the walker; "
                "stream ends %llu, %llu equal (%llu after a draw without a record); %llu draws after one, %llu of them differ\n", g_mt.streams, g_mt.draws, g_mt.unresolved, g_mt.unmarked, g_mt.clean, g_mt.ends, g_mt.ends_clean, g_mt.ends_tainted, g_mt.tainted, g_mt.tainted_bad);
        fprintf(stderr, "[resolve]   at draws in streams with every record, differ:%s\n", top(g_mreg_clean, 40).c_str());
        fprintf(stderr, "[resolve]   at draws differ:%s\n", top(g_mreg, 40).c_str());
        fprintf(stderr, "[resolve]   at ends differ:%s\n", top(g_mreg_end, 40).c_str());
    }
}
}  // namespace

/* ---- live_rcs.cpp (PPU, the stream's own thread) ------------------------------- */
/* A stream starts: what an earlier one wrote is no guide (streams run in
 * another order than they are built). */
extern "C" void hdfury_resolve_stream(void) { t_rs.clear(); t_vp_loaded = false; }
/* Opcode 0x1C, around its call: did it load the effect (Rc+0xEC changed)? */
extern "C" void hdfury_resolve_material(uint32_t Rc, int after)
{
    static thread_local uint32_t before;
    if (!mode()) return;
    if (!after) before = rd32(Rc + 0xEC);
    else if (rd32(Rc + 0xEC) != before) t_vp_loaded = true;
}
/* Opcode 0x1D: the render state is written from the current material when
 * its dirty bit (Rc+4 0x20000) is set and 0x100 is not. */
extern "C" void hdfury_resolve_rs(uint32_t Rc)
{
    if (!mode()) return;
    const uint32_t c = rd32(Rc + 4);
    if (!(c & 0x20000u) || (c & 0x100u)) return;
    const uint32_t table = rd32(Rc + 0xC4), index = rd32(Rc + 0xCC);
    if (!ok_ea(table, 4 * (index + 1))) return;
    const uint32_t mat = rd32(table + 4 * index);
    if (ok_ea(mat, 0x20)) render_state(Rc, mat);
}
/* Opcode 0x30, before the Edge builder: resolve this draw. */
extern "C" void hdfury_resolve_rcs(uint32_t Rc)
{
    if (!mode()) { t_current = 0; return; }
    const uint32_t id = g_next.fetch_add(1) % kRing;
    resolve(g_res[id], Rc);
    t_current = id;
}
extern "C" void hdfury_resolve_rcs_done(void) { t_current = 0; }
/* The marker word to write at a stream's start (end = 0) or end; 0: none. */
extern "C" uint32_t hdfury_resolve_stream_mark(int end)
{
    return mode() == 2 ? (end ? 0x45000000u : 0x53000000u) : 0;
}

/* ---- native_render.cpp (the walker's thread) ----------------------------------- */
/* The draw being recorded on this thread: its record keeps it. */
extern "C" uint32_t hdfury_resolve_current(void) { return t_current; }
/* At a draw: id is what its record kept (0: no record). */
extern "C" void hdfury_resolve_check(uint32_t id)
{
    if (!mode()) return;
    if (g_mode == 2) { mirror(id ? &g_res[id % kRing] : nullptr); return; }
    if (id) verify(g_res[id % kRing]);
}
/* At a stream marker. */
extern "C" void hdfury_resolve_marker(uint32_t v)
{
    if (mode() != 2) return;
    const rsx_dispatch* w = rsx_draw_engine_state();
    if ((v >> 24) == 0x53) {
        g_mt.streams++;
        memcpy(g_m.regs, w->regs, sizeof g_m.regs);
        memcpy(g_m.consts, w->constants, sizeof g_m.consts);
        memcpy(g_m.vp, w->vp, sizeof g_m.vp);
        g_m.on = true;
        g_draws_in_stream = 0;
        g_taint = false;
    } else if ((v >> 24) == 0x45 && g_m.on) {
        g_m.on = false;
        if (!g_draws_in_stream) return;
        g_mt.ends++;
        if (g_taint) g_mt.ends_tainted++;
        if (mdiff(w, g_mreg_end)) g_mt.ends_clean++;
    }
}
