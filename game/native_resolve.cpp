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
 * HDFURY_RESOLVE=native (the default with the native renderer; =0 or off
 * keeps the game's commands): the state is used. The game's calls for
 * opcodes 0x1C and 0x1D are done here (HDFURY_RESOLVE_CALLS=game runs the
 * game's, writing into a scratch buffer), and at each draw's marker the
 * walker is given the resolved state -- only the values that differ from
 * what it holds.
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <tuple>
#include <mutex>
#include <string>
#include <utility>
#include <set>
#include <vector>

#include "draw_timing.h"
#include "ppu_recomp.h"
#include "rsx_dispatch.h"

extern "C" unsigned cellGcm_flip_request_count(void);

extern "C" const rsx_dispatch* rsx_draw_engine_state(void);   /* patch 0040 */
extern "C" uint64_t rsx_fp_structure_key(const uint8_t* ucode, uint32_t max_bytes, uint64_t seed);   /* patch 0038 */
extern "C" uint32_t rsx_fp_program_size(const uint8_t* ucode, uint32_t max_bytes);
extern "C" uint32_t cellGcmResolveLocated(int is_local, uint32_t offset);
extern "C" void rsx_draw_engine_method(uint32_t method, uint32_t arg);
extern "C" const uint8_t* volatile g_gcm_method_bits;   /* patch 0043 */
extern "C" uint8_t g_gcm_method_dirty;

namespace {
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t rd16(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint16_t)(p[0] << 8 | p[1]); }
float rdf(uint32_t ea) { const uint32_t u = rd32(ea); float f; memcpy(&f, &u, 4); return f; }
bool ok_ea(uint32_t ea, uint32_t n) { return ea >= 0x10000u && (uint64_t)ea + n < 0xF0000000ull; }

using Regs = std::vector<std::pair<uint32_t, uint32_t>>;   /* (method, value), in the order written */

/* What one draw's records say it sets. */
struct Resolved {
    uint32_t id = 0;                                /* the sequence number it was resolved under */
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
constexpr uint32_t kRing = 16384;   /* divides 2^24: markers carry 24 bits of the id */
Resolved g_res[kRing];
std::atomic<uint32_t> g_next{1};
thread_local uint32_t t_current;   /* the draw being submitted on this thread */
thread_local bool t_vp_loaded;
uint64_t clk_ms_pd() { return (uint64_t)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

/* HDFURY_TEXOBJ_DUMP=<file> (diagnostic): each texture object a material
 * binds, once: its .gtf path (the binding's +0x18 still points at it), the
 * binding's flags (+4) and sampler word (+0xC), and the object's 11 words
 * as they are -- for working out how the game builds them from the GTF
 * header (the shader catalogue, docs/RENDERER.md). */
/* HDFURY_PASS_DUMP=<file> (diagnostic): each distinct (pass key words
 * Rc+0xD0/+0xD4, render context flags Rc+4 less its dirty bits, the selected
 * technique's key words, the technique's index of how many), with a count,
 * written every 5 s -- for the shader catalogue's pass table. */
void pass_dump(uint32_t Rc, uint32_t mat, uint32_t T, uint32_t tech)
{
    static FILE* f = [] { const char* e = getenv("HDFURY_PASS_DUMP"); return e && *e ? fopen(e, "w") : nullptr; }();
    if (!f) return;
    struct K { uint32_t d0, d4, c, t0, t4, n; bool operator<(const K& o) const {
        return std::tie(d0, d4, c, t0, t4, n) < std::tie(o.d0, o.d4, o.c, o.t0, o.t4, o.n); } };
    static std::mutex m;
    static std::map<K, uint64_t> seen;
    static uint64_t next = 0;
    const K k{ rd32(Rc + 0xD0), rd32(Rc + 0xD4), rd32(Rc + 4) & ~0x1F0000u, rd32(T), rd32(T + 4), rd32(rd32(mat + 0xC)) };
    std::lock_guard<std::mutex> l(m);
    seen[k]++;
    const uint64_t now = clk_ms_pd();
    if (now < next) return;
    next = now + 5000;
    std::rewind(f);
    for (const auto& [x, n] : seen)
        fprintf(f, "%08x\t%08x\t%08x\t%08x\t%08x\t%u\t%llu\n", x.d0, x.d4, x.c, x.t0, x.t4, x.n, (unsigned long long)n);
    fflush(f);
}

void texobj_dump(uint32_t entry, uint32_t obj, uint32_t bind, uint32_t unit)
{
    static FILE* f = [] { const char* e = getenv("HDFURY_TEXOBJ_DUMP"); return e && *e ? fopen(e, "w") : nullptr; }();
    if (!f) return;
    static std::mutex m;
    static std::set<uint64_t> seen;
    const uint32_t path = rd32(entry + 0x18);
    std::lock_guard<std::mutex> l(m);
    if (!seen.insert(((uint64_t)obj << 32 | rd32(entry + 0xC)) ^ (uint64_t)bind << 48 ^ (uint64_t)unit << 44).second) return;
    char name[128] = "";
    if (path && ok_ea(path, 1)) {
        for (int i = 0; i < 127 && ok_ea(path + i, 1); i++) { name[i] = (char)vm_base[path + i]; if (!name[i]) break; }
        name[127] = 0;
    }
    fprintf(f, "%s\t%04x\t%u\t%08x\t%08x\t%08x", name, bind, unit, obj, rd32(entry + 4), rd32(entry + 0xC));
    for (int k = 0; k < 11; k++) fprintf(f, "\t%08x", rd32(obj + 4 * k));
    fprintf(f, "\n");
    fflush(f);
}     /* an opcode 0x1C since the last draw loaded the effect */
thread_local Regs t_rs;            /* what the last render-state write (opcode 0x1D) of this stream set */
thread_local Regs t_cap;           /* native: what this stream's redirected output set that the resolver does not model */
int g_mode = -1;

int mode()
{
    if (g_mode < 0) {
        const char* e = getenv("HDFURY_RESOLVE");
        /* native unless told otherwise (it needs the native renderer:
         * hdfury_resolve_native); HDFURY_RESOLVE=0 or off: the game's commands */
        if (!e) e = "native";
        g_mode = !strcmp(e, "verify") ? 1 : !strcmp(e, "mirror") ? 2 : !strcmp(e, "native") ? 3 : 0;
        if (g_mode == 1) fprintf(stderr, "[resolve] verify: RCS draw state from the game's data, checked against the walker\n");
        if (g_mode == 3) fprintf(stderr, "[resolve] native: RCS material and render state from the game's data, not its commands\n");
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
    r.valid = false; r.technique = 0;
    r.consts.clear(); r.values.clear(); r.regs.clear();
    r.vp_start = r.vp_count = r.vp_code = 0;
    r.fp_key = 0; r.fp_copied = false;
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
            texobj_dump(entry, obj, a, u);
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
            if (g_mode == 1 && size && size <= 0x8000 && ok_ea(code, size)) r.fp_key = rsx_fp_structure_key(vm_base + code, size, 0);
            r.regs.push_back({ 0x1D60, rd32(H + 8) });
            const uint32_t m4 = rd16(H + 4), m6 = rd16(H + 6);   /* bit 4 from +4, bit 0 from +6 */
            for (uint32_t i = 0; i < 10; i++) r.regs.push_back({ 0x0B40 + 4 * i, (m6 >> i & 1u) | (m4 >> i & 1u) << 4 });
        }
    }
    r.regs.insert(r.regs.end(), t_rs.begin(), t_rs.end());
    r.regs.insert(r.regs.end(), t_cap.begin(), t_cap.end());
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
/* ---- native: give the walker the resolved state ------------------------------- */
struct NTally { unsigned long long draws = 0, lost = 0, invalid = 0, words = 0, regs = 0, vec4 = 0, vp = 0, out_words = 0, unknown = 0; };
NTally g_nt;
/* time spent here, ns: resolving (PPU threads), reading the redirected output (PPU), giving the walker the state */
std::atomic<unsigned long long> g_ns_resolve{0}, g_ns_output{0};
unsigned long long g_ns_inject;
std::atomic<unsigned long long> g_ns_game[4], g_n_game[4];   /* opcodes 0x1C, 0x1D: the game's calls; then the same, native */
std::map<uint32_t, unsigned long long> g_unknown;   /* redirected output the resolver does not account for, by method */
std::atomic<unsigned long long> g_out_words{0}, g_unknown_n{0};
std::mutex g_unknown_mu;

void put(uint32_t m, uint32_t v)   /* as the walker would apply it from the stream */
{
    if (const uint8_t* bits = g_gcm_method_bits) g_gcm_method_dirty |= (uint8_t)(bits[(m >> 2) & 0x7FFu] & 0x7Fu);
    rsx_draw_engine_method(m, v);
    g_nt.words++;
}
bool all_writes() { static const bool a = getenv("HDFURY_RESOLVE_ALL") != nullptr; return a; }   /* diagnostics: every value, changed or not */
void inject(const Resolved& r)
{
    const rsx_dispatch* w = rsx_draw_engine_state();
    if (r.vp_code) {
        bool same = true;
        for (uint32_t i = 0; i < 4 * r.vp_count && same; i++) same = w->vp[4 * r.vp_start + i] == rd32(r.vp_code + 4 * i);
        if (!same || all_writes()) {
            g_nt.vp++;
            put(0x1E9C, r.vp_start);
            for (uint32_t i = 0; i < 4 * r.vp_count; i++) put(0x0B80 + 4 * (i & 31), rd32(r.vp_code + 4 * i));
        }
    }
    /* the last write of each constant and register wins: walked backwards,
     * a stamp marks what a later write already decided */
    static uint32_t cstamp[RSX_DSP_NUM_CONSTANTS], rstamp[0x800], gen;
    if (++gen == 0) { memset(cstamp, 0, sizeof cstamp); memset(rstamp, 0, sizeof rstamp); gen = 1; }
    for (size_t i = r.consts.size(); i-- > 0;) {
        const auto& c = r.consts[i];
        for (uint32_t k = c.count; k-- > 0;) {
            const uint32_t reg = c.reg + k;
            if (reg >= RSX_DSP_NUM_CONSTANTS || cstamp[reg] == gen) continue;
            cstamp[reg] = gen;
            const uint32_t* v = &r.values[c.first + 4 * k];
            if (!all_writes() && !memcmp(w->constants[reg], v, 16)) continue;
            g_nt.vec4++;
            put(0x1EFC, reg);
            for (int q = 0; q < 4; q++) put(0x1F00 + 4 * q, v[q]);
        }
    }
    for (size_t i = r.regs.size(); i-- > 0;) {
        const auto& [m, v] = r.regs[i];
        if (rstamp[(m >> 2) & 0x7FF] == gen) continue;
        rstamp[(m >> 2) & 0x7FF] = gen;
        if (!all_writes() && rsx_dsp_reg(w, m) == v) continue;
        g_nt.regs++;
        put(m, v);
    }
}
}  // namespace

/* ---- the native RCS state -------------------------------------------------------
 * The state an RCS draw reads, kept here rather than in the walker: the
 * walker's register file, transform program and constants as a stream starts
 * (its 'S' marker), then each draw's resolved state written in directly. The
 * mirror proved that in a stream it is what the walker holds at every draw
 * but for the registers skip() names (the draw's own geometry, which native
 * draws take from their record). Native draws are to read it instead of the
 * walker (hdfury_rcs_state), so that the walker no longer needs it given.
 * HDFURY_RESOLVE_STATE=check: compared with the walker at every draw. */
namespace {
rsx_dispatch* g_ns;     /* the walker's thread only */
bool g_ns_on;           /* inside a stream, every draw so far resolved */
uint64_t g_ns_gen[2];   /* changes when the vertex program [0] or the transform block's inputs [1] may have */
/* Lazy (HDFURY_RESOLVE_LAZY, on unless 0): the walker is not given each
 * draw's state, only the stream's at its last draw (an 'L' marker), and
 * before anything else reads it (hdfury_rcs_sync: a native draw declining, a
 * draw not offered to it, a draw whose state is not resolved). What the
 * stream wrote since the walker was last given it: */
bool g_behind;
uint32_t g_tgen = 1, g_rtouch[0x800], g_ctouch[RSX_DSP_NUM_CONSTANTS];
std::vector<uint16_t> g_treg, g_tcon;
uint32_t g_tvp_lo = ~0u, g_tvp_hi = 0;   /* program instructions [lo, hi) */
bool lazy() { static const bool l = !(getenv("HDFURY_RESOLVE_LAZY") && *getenv("HDFURY_RESOLVE_LAZY") == '0'); return l; }
struct NSTally { unsigned long long streams = 0, draws = 0, broken = 0, checked = 0, clean = 0; uint64_t ns_begin = 0, ns_apply = 0;
                 unsigned long long lazy = 0, syncs = 0, at_last = 0, on_demand = 0, at_mark = 0, sync_regs = 0, sync_vec4 = 0, sync_vp = 0; };
NSTally g_nst;
std::map<uint32_t, unsigned long long> g_nsdiff;
bool ns_check_on() { static const bool c = getenv("HDFURY_RESOLVE_STATE") && !strcmp(getenv("HDFURY_RESOLVE_STATE"), "check"); return c; }
void touched_clear()
{
    if (++g_tgen == 0) { memset(g_rtouch, 0, sizeof g_rtouch); memset(g_ctouch, 0, sizeof g_ctouch); g_tgen = 1; }
    g_treg.clear(); g_tcon.clear();
    g_tvp_lo = ~0u; g_tvp_hi = 0;
}
/* Give the walker what the stream wrote since it was last given it: the
 * values that differ (program instructions in runs, constants, registers). */
void ns_sync()
{
    if (!g_behind) return;
    const uint64_t t0 = draw_ns();
    const rsx_dispatch* w = rsx_draw_engine_state();
    g_nst.syncs++;
    for (uint32_t i = g_tvp_lo; i < g_tvp_hi;) {
        if (!memcmp(&w->vp[4 * i], &g_ns->vp[4 * i], 16)) { i++; continue; }
        uint32_t e = i + 1;
        while (e < g_tvp_hi && memcmp(&w->vp[4 * e], &g_ns->vp[4 * e], 16)) e++;
        put(0x1E9C, i);
        for (uint32_t k = 0; k < 4 * (e - i); k++) put(0x0B80 + 4 * (k & 31), g_ns->vp[4 * i + k]);
        g_nst.sync_vp += e - i;
        i = e;
    }
    for (const uint16_t c : g_tcon) {
        if (!memcmp(w->constants[c], g_ns->constants[c], 16)) continue;
        put(0x1EFC, c);
        for (int q = 0; q < 4; q++) put(0x1F00 + 4 * q, g_ns->constants[c][q]);
        g_nst.sync_vec4++;
    }
    for (const uint16_t i : g_treg) {
        if (w->regs[i] == g_ns->regs[i]) continue;
        put(4u * i, g_ns->regs[i]);
        g_nst.sync_regs++;
    }
    touched_clear();
    g_behind = false;
    g_ns_inject += draw_ns() - t0;
}
void ns_begin(const rsx_dispatch* w)
{
    const uint64_t t0 = draw_ns();
    if (!g_ns) {
        g_ns = (rsx_dispatch*)calloc(1, sizeof *g_ns);
        memcpy(g_ns->regs, w->regs, sizeof g_ns->regs);
    } else {
        memcpy(g_ns->regs, w->regs, 0x800 * 4);   /* NV4097 methods: all a draw's state */
    }
    memcpy(g_ns->vp, w->vp, sizeof g_ns->vp);
    memcpy(g_ns->constants, w->constants, sizeof g_ns->constants);
    g_ns_gen[0]++; g_ns_gen[1]++;
    touched_clear();
    g_ns_on = true;
    g_nst.streams++;
    g_nst.ns_begin += draw_ns() - t0;
}
void ns_apply(const Resolved& r)
{
    const uint64_t t0 = draw_ns();
    for (const auto& c : r.consts)
        for (uint32_t k = 0; k < c.count && c.reg + k < RSX_DSP_NUM_CONSTANTS; k++) {
            memcpy(g_ns->constants[c.reg + k], &r.values[c.first + 4 * k], 16);
            if (g_ctouch[c.reg + k] != g_tgen) { g_ctouch[c.reg + k] = g_tgen; g_tcon.push_back((uint16_t)(c.reg + k)); }
        }
    if (r.vp_code && r.vp_start + r.vp_count <= RSX_DSP_VP_INSTR) {
        for (uint32_t i = 0; i < 4 * r.vp_count; i++) g_ns->vp[4 * r.vp_start + i] = rd32(r.vp_code + 4 * i);
        g_tvp_lo = std::min(g_tvp_lo, r.vp_start);
        g_tvp_hi = std::max(g_tvp_hi, r.vp_start + r.vp_count);
    }
    bool vp = r.vp_code != 0, vc = !r.consts.empty();
    for (auto& [m, v] : r.regs) {
        const uint32_t i = (m >> 2) & 0x7FF;
        uint32_t& reg = g_ns->regs[i];
        if (reg == v) continue;
        reg = v;
        if (m >= 0x1740 && m < 0x1780) continue;       /* the walker has it already (formats_now) */
        if (g_rtouch[i] != g_tgen) { g_rtouch[i] = g_tgen; g_treg.push_back((uint16_t)i); }
        if (m == 0x1EA0) vp = true;                    /* the program's start */
        if (m == 0x1EE0 || m == 0x1FF4) vc = true;     /* in the transform block: point state, outputs */
    }
    if (vp) g_ns_gen[0]++;
    if (vc) g_ns_gen[1]++;
    g_nst.ns_apply += draw_ns() - t0;
}
/* The vertex inputs a draw's effect turns off, given to the walker at the
 * draw's marker even when lazy: the Edge builder's words after it set the
 * formats of the mesh's own, so given later they turned those off too, and a
 * mesh first fetched then kept (0, 0, 0, 1) for its lightmap coordinates. */
void formats_now(const Resolved& r)
{
    const rsx_dispatch* w = rsx_draw_engine_state();
    for (auto& [m, v] : r.regs)
        if (m >= 0x1740 && m < 0x1780 && w->regs[(m >> 2) & 0x7FF] != v) put(m, v);
}
void ns_check()
{
    const rsx_dispatch* w = rsx_draw_engine_state();
    g_nst.checked++;
    bool clean = true;
    for (uint32_t i = 0; i < 0x800; i++)
        if (g_ns->regs[i] != w->regs[i] && !skip(4 * i)) { g_nsdiff[4 * i]++; clean = false; }
    for (uint32_t i = 0; i < RSX_DSP_NUM_CONSTANTS; i++)
        if (memcmp(g_ns->constants[i], w->constants[i], 16)) { g_nsdiff[0x10000 + i]++; clean = false; }
    for (uint32_t i = 0; i < RSX_DSP_VP_INSTR; i++)
        if (memcmp(&g_ns->vp[4 * i], &w->vp[4 * i], 16)) { g_nsdiff[0x20000 + i / 32 * 32]++; clean = false; }
    if (clean) g_nst.clean++;
}
}  // namespace

/* For native draws: the RCS state of the stream the walker is in, or null
 * outside one (or when it cannot be trusted: a draw in it went unresolved). */
extern "C" const rsx_dispatch* hdfury_rcs_state(void) { return g_ns_on ? g_ns : nullptr; }
/* Changes whenever its vertex program (which 0) or what the transform
 * constant block is built from (1) may have. */
extern "C" uint64_t hdfury_rcs_state_gen(int which) { return g_ns_gen[which & 1]; }
/* Is the walker behind the native state (lazy)? Then hdfury_rcs_sync gives
 * it the state before something of the walker's reads it. */
extern "C" int hdfury_rcs_behind(void) { return g_behind; }
extern "C" void hdfury_rcs_sync(void) { if (g_behind) { g_nst.on_demand++; ns_sync(); } }

/* native_render.cpp, at a draw's marker (the walker's thread): the draw's
 * state, before the walker reaches the draw. */
extern "C" void hdfury_resolve_apply_at(uint32_t id, int last)
{
    if (mode() != 3) return;
    const Resolved& r = g_res[id % kRing];
    g_nt.draws++;
    g_nst.draws++;
    const bool ok = (r.id & 0xFFFFFFu) == (id & 0xFFFFFFu) && r.valid;
    if (!ok) {
        if ((r.id & 0xFFFFFFu) != (id & 0xFFFFFFu)) g_nt.lost++;   /* overwritten: the walker is too far behind */
        else g_nt.invalid++;
        ns_sync();
        if (g_ns_on) { g_ns_on = false; g_nst.broken++; }
    } else if (g_ns_on && lazy()) {   /* kept here; the walker given it later */
        formats_now(r);
        ns_apply(r);
        g_behind = true;
        g_nst.lazy++;
        if (last) { g_nst.at_last++; ns_sync(); }
    } else {
        const uint64_t t0 = draw_ns(); inject(r); g_ns_inject += draw_ns() - t0;
        if (g_ns_on) ns_apply(r);
    }
    static unsigned due_flip = ~0u;   /* the clock once a frame, not every draw */
    const unsigned flip = cellGcm_flip_request_count();
    if (flip != due_flip && (due_flip = flip, due())) {
        const double d = (double)std::max(1ull, g_nt.draws);
        if (draw_timing()) {
            fprintf(stderr, "[resolve] native: per draw, %.2f us resolving, %.2f us reading the game's output (PPU), %.2f us giving the walker its state\n",
                    g_ns_resolve.load() / d / 1000.0, g_ns_output.load() / d / 1000.0, g_ns_inject / d / 1000.0);
            fprintf(stderr, "[resolve] native: the game's own calls, per draw: material (0x1C) %.2f us in %.2f calls, render state (0x1D) %.2f us in %.2f calls\n",
                    g_ns_game[0].load() / d / 1000.0, g_n_game[0].load() / d, g_ns_game[1].load() / d / 1000.0, g_n_game[1].load() / d);
            fprintf(stderr, "[resolve] native: the same done here, per draw: material %.2f us in %.2f calls, render state %.2f us in %.2f calls\n",
                    g_ns_game[2].load() / d / 1000.0, g_n_game[2].load() / d, g_ns_game[3].load() / d / 1000.0, g_n_game[3].load() / d);
        }
        std::string u;
        {
            std::lock_guard<std::mutex> lk(g_unknown_mu);
            u = top(g_unknown, 16);
        }
        fprintf(stderr, "[resolve] native: %llu draws given their state (%llu lost, %llu not resolved): %.1f words a draw "
                "(%.2f registers, %.2f constants, %.3f programs) instead of %.1f; output not accounted for: %llu words:%s\n",
                g_nt.draws, g_nt.lost, g_nt.invalid, (double)g_nt.words / std::max(1ull, g_nt.draws), (double)g_nt.regs / std::max(1ull, g_nt.draws),
                (double)g_nt.vec4 / std::max(1ull, g_nt.draws), (double)g_nt.vp / std::max(1ull, g_nt.draws),
                (double)g_out_words.load() / std::max(1ull, g_nt.draws), g_unknown_n.load(), u.c_str());
        const double s = (double)std::max(1ull, g_nst.streams);
        fprintf(stderr, "[resolve] state: %llu streams (%.1f draws each, %llu with one unresolved)\n", g_nst.streams, g_nst.draws / s, g_nst.broken);
        if (draw_timing())
            fprintf(stderr, "[resolve] state: %.2f us taking the walker's at a stream's start, %.2f us a draw writing the resolved in\n",
                    g_nst.ns_begin / s / 1000.0, g_nst.ns_apply / d / 1000.0);
        fprintf(stderr, "[resolve] state: %llu draws kept here, the walker given the state %llu times (%llu at a stream's last draw, "
                "%llu on demand, %llu at a marker): %.2f registers, %.2f constants, %.2f program instructions each\n",
                g_nst.lazy, g_nst.syncs, g_nst.at_last, g_nst.on_demand, g_nst.at_mark, (double)g_nst.sync_regs / std::max(1ull, g_nst.syncs),
                (double)g_nst.sync_vec4 / std::max(1ull, g_nst.syncs), (double)g_nst.sync_vp / std::max(1ull, g_nst.syncs));
        if (ns_check_on())
            fprintf(stderr, "[resolve] state check: %llu draws, %llu equal to the walker; differing:%s\n", g_nst.checked, g_nst.clean, top(g_nsdiff, 40).c_str());
    }
}

/* ---- live_rcs.cpp (PPU, the stream's own thread) ------------------------------- */
/* A stream starts: what an earlier one wrote is no guide (streams run in
 * another order than they are built). */
extern "C" void hdfury_resolve_stream(void) { t_rs.clear(); t_cap.clear(); t_vp_loaded = false; }
extern "C" int hdfury_native_on(void);   /* native_render.cpp: the markers need it */
extern "C" int hdfury_resolve_native(void) { return mode() == 3 && hdfury_native_on(); }
/* What a redirected call wrote (begin..end): the methods the resolver does
 * not model yet are kept for the draw; anything else unexpected is counted. */
extern "C" void hdfury_resolve_output(uint32_t begin, uint32_t end)
{
    auto known = [](uint32_t m) {
        return m == 0x1EFC || (m >= 0x1F00 && m < 0x1F80) || m == 0x1E9C || (m >= 0x0B80 && m < 0x0C00) || m == 0x1EA0 || m == 0x1FF0 ||
               m == 0x1FF4 || m == 0x1EF8 || (m >= 0x1A00 && m < 0x1C00) || (m >= 0x1840 && m < 0x1880) || (m >= 0x0B00 && m < 0x0B40) ||
               (m >= 0x1D00 && m < 0x1D40) || m == 0x1D60 || (m >= 0x0B40 && m < 0x0B68) || m == 0x183C || m == 0x0A74 || m == 0x1D7C ||
               m == 0x0310 || m == 0x0304 || m == 0x0314 || m == 0x0318 || m == 0x0308 || m == 0x030C || m == 0x0A70 || m == 0x0324 ||
               m == 0x0370;
    };
    const uint64_t t0 = draw_ns();
    uint32_t words = 0;
    for (uint32_t pc = begin; pc < end;) {
        const uint32_t h = rd32(pc);
        const uint32_t count = h >> 18 & 0x7FFu, method = h & 0xFFFCu;
        const bool ni = (h & 0x40000000u) != 0;
        if ((h & 0xA0000003u) || (h >> 13 & 7u)) { g_unknown_n++; break; }   /* a jump, a call, another subchannel: not expected */
        for (uint32_t k = 0; k < count; k++) {
            const uint32_t m = ni ? method : method + 4 * k, v = rd32(pc + 4 + 4 * k);
            if (m == 0x08E4 || (m >= 0x1740 && m < 0x1780)) {
                bool found = false;
                for (auto& [cm, cv] : t_cap) if (cm == m) { cv = v; found = true; }
                if (!found) t_cap.push_back({ m, v });
            } else if (!known(m)) {
                g_unknown_n++;
                std::lock_guard<std::mutex> lk(g_unknown_mu);
                g_unknown[m]++;
            }
        }
        words += 1 + count;
        pc += 4 + 4 * count;
    }
    g_out_words += words;
    g_ns_output += draw_ns() - t0;
}
extern "C" void hdfury_resolve_game_ns(int op, uint64_t ns)
{
    if (mode() != 3) return;
    const int i = ((op & 0xFF) == 0x1D) + ((op & 0x100) ? 2 : 0);
    g_ns_game[i] += ns;
    g_n_game[i]++;
}
/* live_rcs.cpp, at opcode 0x30 (native only): the marker that gives the walker the draw's state. */
extern "C" uint32_t hdfury_resolve_mark(int last)
{
    return mode() == 3 && t_current ? (last ? 0x4C000000u : 0x52000000u) | (t_current & 0xFFFFFFu) : 0;
}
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
    uint32_t id = g_next.fetch_add(1);
    if (!(id & 0xFFFFFFu)) id = g_next.fetch_add(1);   /* a marker's 24 bits are never 0 */
    Resolved& r = g_res[id % kRing];
    r.id = id;
    const uint64_t t0 = draw_ns();
    resolve(r, Rc);
    g_ns_resolve += draw_ns() - t0;
    t_current = id;
}
extern "C" void hdfury_resolve_rcs_done(void) { t_current = 0; }
/* The marker word to write at a stream's start (end = 0) or end; 0: none. */
extern "C" uint32_t hdfury_resolve_stream_mark(int end)
{
    return mode() == 2 || mode() == 3 ? (end ? 0x45000000u : 0x53000000u) : 0;
}

/* ---- native_render.cpp (the walker's thread) ----------------------------------- */
/* The draw being recorded on this thread: its record keeps it. */
extern "C" uint32_t hdfury_resolve_current(void) { return t_current; }
/* The technique a resolved draw selected (its guest address), or 0. */
extern "C" uint32_t hdfury_resolve_technique(uint32_t id) { return id ? g_res[id % kRing].technique : 0; }
/* At a draw: id is what its record kept (0: no record). */
extern "C" void hdfury_resolve_check(uint32_t id)
{
    if (!mode()) return;
    if (g_mode == 2) { mirror(id ? &g_res[id % kRing] : nullptr); return; }
    if (g_mode == 1 && id) verify(g_res[id % kRing]);
    if (g_mode == 3 && g_ns_on && !g_behind && ns_check_on()) ns_check();
}
/* At a stream marker. */
extern "C" void hdfury_resolve_marker(uint32_t v)
{
    const rsx_dispatch* w = rsx_draw_engine_state();
    if (mode() == 3) {
        if (g_behind) { g_nst.at_mark++; ns_sync(); }   /* a stream without its last draw's marker */
        if ((v >> 24) == 0x53) ns_begin(w);
        else g_ns_on = false;
        return;
    }
    if (mode() != 2) return;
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

/* ---- the game's material and render-state calls, native ----------------------
 * What opcodes 0x1C and 0x1D do besides writing commands (notes in
 * docs/RENDERER.md): select the technique for the pass, keep the effect's
 * vertex inputs in the render context, copy the fragment program into a ring
 * with the material's constants patched in, fold the bindings' sampler words
 * into their texture objects, clear the context's dirty flags. Done here from
 * the same data, so the calls need not run.
 *
 * HDFURY_RESOLVE_CALLS (with HDFURY_RESOLVE=native): unset, native; "game",
 * the game's calls into the scratch buffer; "check", both: the native version
 * dry (on a copy of the render context, the program into a host buffer),
 * then the game's, and the two compared. */
extern "C" uint32_t sys_memory_host_allocate(uint32_t size);
namespace {
uint32_t calls_mode()   /* 0 native, 1 game, 2 check */
{
    static const uint32_t m = [] {
        const char* e = getenv("HDFURY_RESOLVE_CALLS");
        const uint32_t v = e && !strcmp(e, "game") ? 1 : e && !strcmp(e, "check") ? 2 : 0;
        if (mode() == 3) fprintf(stderr, "[resolve] the game's material and render-state calls: %s\n", v == 0 ? "native" : v == 1 ? "the game's" : "both, compared");
        return v;
    }();
    return m;
}
void wr32(uint32_t ea, uint32_t v) { uint8_t* p = vm_base + ea; p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }

/* The technique of the material for the pass (Rc+0xD0, +0xD4): the one whose
 * two key words (+0, +4) sum as the pass's do; the last hit (Rc+0xE4) first.
 * ~0u if none. */
uint32_t select_technique(uint32_t Rc, uint32_t mat, bool dry, uint32_t* hint_out)
{
    const uint32_t list = rd32(mat + 0xC), n = rd32(list), arr = rd32(list + 4);
    const uint32_t want = rd32(Rc + 0xD0) + rd32(Rc + 0xD4), hint = rd32(Rc + 0xE4);
    auto key = [&](uint32_t j) { return rd32(arr + 64 * j) + rd32(arr + 64 * j + 4); };
    *hint_out = hint;
    if (hint < n && key(hint) == want) return hint;
    for (uint32_t j = 0; j < n; j++)
        if (key(j) == want) { *hint_out = j; if (!dry) wr32(Rc + 0xE4, j); return j; }
    return ~0u;
}

/* A bump allocation from the ring whose descriptor is at D (its first word
 * the next free address), as atomic as the game's own. */
uint32_t ring_alloc(uint32_t D, uint32_t size, uint32_t align)
{
    uint64_t* p = (uint64_t*)(vm_base + D);
    uint64_t old = __atomic_load_n(p, __ATOMIC_ACQUIRE);
    for (;;) {
        uint64_t be;   /* guest order: the first word is the high one */
        memcpy(&be, &old, 8);
        const uint8_t* b = (const uint8_t*)&old;
        const uint32_t cur = (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
        const uint32_t at = (cur + align - 1) & ~(align - 1), next = at + size;
        uint64_t nw = old;
        uint8_t* q = (uint8_t*)&nw;
        q[0] = (uint8_t)(next >> 24); q[1] = (uint8_t)(next >> 16); q[2] = (uint8_t)(next >> 8); q[3] = (uint8_t)next;
        if (__atomic_compare_exchange_n(p, &old, nw, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return at;
    }
}

/* A texture object with its binding's sampler word s folded in (the binding
 * entry's word +4 bit 0 set: the object takes its addressing from it): wrap S/T/R are
 * s's 3-bit fields + 1, max anisotropy bits 9..11 (with an on flag), gamma
 * bits 13..16 -- except for format 0x1A.. with the default remap and no
 * signed channels, which keeps gamma 0. Words 2 and 3, or nothing. */
bool texture_fold(uint32_t entry, uint32_t obj, uint32_t s, uint32_t* w2, uint32_t* w3)
{
    if (!(rd32(entry + 4) & 1u)) return false;
    uint32_t a = rd32(obj + 8), c0 = rd32(obj + 0xC);
    a = (a & ~0xFu) | ((s & 7u) + 1);
    a = (a & ~0xF00u) | ((s >> 3 & 7u) + 1) << 8;
    a = (a & ~0xF0000u) | ((s >> 6 & 7u) + 1) << 16;
    const uint32_t aniso = s >> 9 & 7u;
    c0 = (c0 & ~0x70u) | aniso << 4;
    a = (a & ~0x20u) | (aniso ? 0x20u : 0u);
    const bool plain = (rd32(obj + 0x10) & 0x1FFFFu) == 0xAAE4u && (rd32(obj + 4) >> 8 & 0x1Fu) == 0x1Au && (rd32(obj + 0x14) >> 28) == 0;
    a = (a & ~0xF00000u) | (plain ? 0u : (s >> 13 & 0xFu) << 20);
    *w2 = a; *w3 = c0;
    return true;
}

struct Dry {   /* check mode: what the native version would have done */
    std::vector<uint8_t> fp;                       /* the patched program */
    uint32_t fp_size = 0;
    std::vector<std::pair<uint32_t, uint32_t>> obj; /* texture object word address, value */
    std::vector<uint32_t> disabled;                 /* input slots */
    bool fp_made = false, disables = false;
};
thread_local uint32_t t_rc_copy;   /* check mode: a guest copy of the render context */

/* Opcode 0x1C, natively. false: not handled (the caller runs the game's). */
bool material_call(uint32_t Rc, uint32_t toc, Dry* dry)
{
    const uint32_t c = rd32(Rc + 4);
    if (!(c & 0x1D0000u)) return true;
    const uint32_t table = rd32(Rc + 0xC4), index = rd32(Rc + 0xCC);
    if (!ok_ea(table, 4 * (index + 1))) return false;
    const uint32_t mat = rd32(table + 4 * index);
    if (!ok_ea(mat, 0x40) || !ok_ea(rd32(mat + 0xC), 8)) return false;
    if (!(c & 0x800u)) return false;   /* the program patched in place: not native yet */
    uint32_t mask = (c & 0x40000u) ? 3u : 0u;
    if (c & 0x180000u) mask |= 0xCu;
    uint32_t tech = rd32(Rc + 0xE0), hint = 0;
    if (c & 0x10000u) {
        tech = select_technique(Rc, mat, dry != nullptr, &hint);
        if (tech == ~0u) return false;
        mask = 15;
    }
    const uint32_t T = rd32(rd32(mat + 0xC) + 4) + 64 * tech;
    if (!ok_ea(T, 64)) return false;
    const uint32_t F = rd32(T + 0x14), E = rd32(T + 0x10);
    if (!ok_ea(E, 0x18) || !ok_ea(F, 0x18)) return false;
    const uint32_t H = F + rd16(F + 0x16);
    pass_dump(Rc, mat, T, tech);
    if (!ok_ea(toc - 0x38EC, 4) || !ok_ea(rd32(toc - 0x38EC), 4)) return false;
    const uint32_t local = rd32(rd32(toc - 0x38EC));   /* the local memory base the program offset is from */
    const uint32_t list = rd32(T + 0x28), nv = rd32(T + 8), nf = rd32(T + 0xC);
    const uint32_t palette = rd32(Rc + 0xD8), params = rd32(mat + 0x34);
    if (nv + nf > 512 || (nv + nf && !ok_ea(list, 4 * (nv + nf)))) return false;
    const uint32_t size = (rd32(H) + 63) & ~63u, code = H + rd32(H + 0x10);
    if ((mask & 4u) && (!size || size > 0x8000 || !ok_ea(code, size))) return false;
    const uint32_t R = dry ? t_rc_copy : Rc;   /* where the context's bookkeeping goes */

    if (c & 0x10000u) wr32(R + 0xE0, tech);
    if (dry && (c & 0x10000u)) wr32(R + 0xE4, hint);
    /* a new effect: its vertex inputs into the context, the other slots off */
    if (rd32(T + 0x20) != rd32(Rc + 0xEC)) {
        const uint32_t n = rd16(E + 0xA), pairs = E + rd16(E + 0x10);
        for (uint32_t k = 0; k < 16; k++) wr32(R + 0xF0 + 4 * k, 0);
        uint32_t used = 0;
        for (uint32_t k = 0; k < n; k++) {
            const uint32_t id = rd32(pairs + 8 * k), slot = rd32(pairs + 8 * k + 4);
            if (slot < 16) { wr32(R + 0xF0 + 4 * slot, id); used |= 1u << slot; }
        }
        for (uint32_t k = 0; k < 16; k++)
            if (!(used >> k & 1u)) {
                if (dry) dry->disabled.push_back(k);
                else {
                    bool found = false;
                    for (auto& [m, v] : t_cap) if (m == 0x1740 + 4 * k) { v = 2; found = true; }
                    if (!found) t_cap.push_back({ 0x1740 + 4 * k, 2 });
                }
            }
        if (dry) dry->disables = true;
        wr32(R + 0xEC, rd32(T + 0x20));
        wr32(R + 0x130, n);
        if (!dry) t_vp_loaded = true;
    }
    /* the fragment program, and the fragment bindings' sampler words */
    if (mask & 4u) {
        std::vector<uint8_t> host;
        uint8_t* buf;
        uint32_t dst = 0;
        if (dry) { dry->fp.assign(vm_base + code, vm_base + code + size); buf = dry->fp.data(); dry->fp_size = size; dry->fp_made = true; }
        else {
            dst = ring_alloc(rd32(Rc + 0xE8), size, 64);
            memcpy(vm_base + dst, vm_base + code, size);
            buf = vm_base + dst;
        }
        const uint32_t descs = F + rd16(F + 0x12);
        for (uint32_t i = nv; i < nv + nf; i++) {
            const uint16_t a = rd16(list + 4 * i), b = rd16(list + 4 * i + 2);
            const uint32_t entry = ((a & 0xC000u) == 0xC000u ? palette : params) + 32u * (a & 0x3FFFu);
            if (b & 0x8000u) {   /* a texture */
                const uint32_t obj = rd32(entry + 0x1C);
                uint32_t w2, w3;
                if (ok_ea(obj, 44) && texture_fold(entry, obj, rd32(entry + 0xC), &w2, &w3)) {
                    if (dry) { dry->obj.push_back({ obj + 8, w2 }); dry->obj.push_back({ obj + 0xC, w3 }); }
                    else { wr32(obj + 8, w2); wr32(obj + 0xC, w3); }
                }
                continue;
            }
            /* constants: each vec4 has a patch id (0xFFFF: none); an id lists
             * the program's instruction slots that take it, halves swapped */
            const uint32_t count = rd32(entry + 0x1C), data = rd32(entry + 0x18);
            if (!count) continue;
            const uint32_t ids = F + rd16(descs + 12u * (b & 0x7FFFu) + 0xA);
            for (uint32_t j = 0; j < count; j++) {
                const uint32_t id = rd16(ids + 2 * j);
                if (id == 0xFFFFu) continue;
                const uint32_t slots = H + rd32(H + 24 + 4 * id), ns = rd16(slots);
                for (uint32_t q = 1; q <= ns; q++) {
                    const uint32_t at = 16u * rd16(slots + 2 * q);
                    if (at + 16 > size) return false;   /* (nothing written yet that matters: the copy is ours) */
                    for (int w = 0; w < 4; w++) {
                        const uint32_t v = rd32(data + 16 * j + 4 * w), sw = v << 16 | v >> 16;
                        buf[at + 4 * w] = (uint8_t)(sw >> 24); buf[at + 4 * w + 1] = (uint8_t)(sw >> 16);
                        buf[at + 4 * w + 2] = (uint8_t)(sw >> 8); buf[at + 4 * w + 3] = (uint8_t)sw;
                    }
                }
            }
        }
        if (!dry) {
            const uint32_t fpv = (dst - local) | 1u;
            bool found = false;
            for (auto& [m, v] : t_cap) if (m == 0x08E4) { v = fpv; found = true; }
            if (!found) t_cap.push_back({ 0x08E4, fpv });
        }
    }
    wr32(R + 4, rd32(Rc + 4) & 0xFFE2FFFFu);
    return true;
}

/* ---- check mode ---- */
struct CTally { unsigned long long calls = 0, declined = 0, rc_bad = 0, fp = 0, fp_bad = 0, obj = 0, obj_bad = 0, dis = 0, dis_bad = 0; };
CTally g_ct;
std::mutex g_ct_mu;
thread_local Dry t_dry;
thread_local bool t_dry_ok;
}  // namespace

/* live_rcs.cpp, opcode 0x1C or 0x1D before a draw (native only): 1 if done
 * here, 0 if the game's call is to run (redirected). */
extern "C" int hdfury_resolve_call(int op, uint32_t Rc, uint32_t toc)
{
    const uint32_t m = calls_mode();
    if (m == 1) return 0;
    if (op == 0x1D) {   /* its render state is resolved already (hdfury_resolve_rs): the dirty bit */
        if (m == 2) return 0;
        const uint32_t c = rd32(Rc + 4);
        if (c & 0x20000u) wr32(Rc + 4, c & ~0x20000u);
        return 1;
    }
    if (m == 0) return material_call(Rc, toc, nullptr) ? 1 : 0;
    /* check: the native version dry first, on a copy of the context */
    if (!t_rc_copy) t_rc_copy = sys_memory_host_allocate(0x200);
    memcpy(vm_base + t_rc_copy, vm_base + Rc, 0x160);
    t_dry = Dry{};
    t_dry_ok = material_call(Rc, toc, &t_dry);
    return 0;
}
/* ... and, in check mode, after the game's call: compare. */
extern "C" void hdfury_resolve_call_after(int op, uint32_t Rc, uint32_t toc, uint32_t out_begin, uint32_t out_end)
{
    if (calls_mode() != 2 || op != 0x1C) return;
    std::lock_guard<std::mutex> lk(g_ct_mu);
    g_ct.calls++;
    if (!t_dry_ok) { g_ct.declined++; return; }
    static int logs;
    for (uint32_t o = 4; o < 0x160; o += 4) {
        if (o == 0x154) continue;
        if (rd32(t_rc_copy + o) != rd32(Rc + o)) {
            g_ct.rc_bad++;
            if (logs++ < 8) fprintf(stderr, "[resolve] check: context +0x%X native %08X, game %08X\n", o, rd32(t_rc_copy + o), rd32(Rc + o));
            break;
        }
    }
    /* the game's output: its program address and the inputs it disabled */
    uint32_t fpv = 0;
    std::vector<uint32_t> dis;
    for (uint32_t pc = out_begin; pc < out_end;) {
        const uint32_t h = rd32(pc), count = h >> 18 & 0x7FFu, method = h & 0xFFFCu;
        if (h & 0xA0000003u) break;
        for (uint32_t k = 0; k < count; k++) {
            const uint32_t mm = (h & 0x40000000u) ? method : method + 4 * k, v = rd32(pc + 4 + 4 * k);
            if (mm == 0x08E4) fpv = v;
            if (mm >= 0x1740 && mm < 0x1780 && v == 2) dis.push_back((mm - 0x1740) / 4);
        }
        pc += 4 + 4 * count;
    }
    if (t_dry.fp_made) {
        g_ct.fp++;
        const uint32_t local = rd32(rd32(toc - 0x38EC));
        const uint32_t ea = local + (fpv & ~3u);
        if (!fpv || memcmp(vm_base + ea, t_dry.fp.data(), t_dry.fp_size)) {
            g_ct.fp_bad++;
            if (logs++ < 8) {
                uint32_t at = 0;
                if (fpv) while (at < t_dry.fp_size && vm_base[ea + at] == t_dry.fp[at]) at++;
                fprintf(stderr, "[resolve] check: fragment program (0x8E4 %08X) differs at byte %u of %u\n", fpv, at, t_dry.fp_size);
            }
        }
    }
    for (size_t i = 0; i < t_dry.obj.size(); i++) {
        const auto& [ea, v] = t_dry.obj[i];
        bool later = false;   /* an object bound twice: the last binding's sampler wins */
        for (size_t j = i + 1; j < t_dry.obj.size() && !later; j++) later = t_dry.obj[j].first == ea;
        if (later) continue;
        g_ct.obj++;
        if (rd32(ea) != v) {
            g_ct.obj_bad++;
            if (logs++ < 8) fprintf(stderr, "[resolve] check: texture object word %08X native %08X, game %08X\n", ea, v, rd32(ea));
        }
    }
    if (t_dry.disables) {
        g_ct.dis++;
        if (dis != t_dry.disabled) g_ct.dis_bad++;
    }
    if (due())
        fprintf(stderr, "[resolve] check: %llu material calls (%llu not native); context differs %llu; programs %llu, %llu differ; "
                "texture object words %llu, %llu differ; input disables %llu, %llu differ\n",
                g_ct.calls, g_ct.declined, g_ct.rc_bad, g_ct.fp, g_ct.fp_bad, g_ct.obj, g_ct.obj_bad, g_ct.dis, g_ct.dis_bad);
}
