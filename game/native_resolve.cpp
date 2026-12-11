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
 * the vertex constants the parameter bindings set, the vertex program, the
 * fragment textures and program, and the render state the material sets.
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
extern "C" uint64_t rsx_fp_structure_key(const uint8_t* ucode, uint32_t max_bytes, uint64_t seed);   /* patch 0038 */
extern "C" uint32_t rsx_fp_program_size(const uint8_t* ucode, uint32_t max_bytes);
extern "C" uint32_t cellGcmResolveLocated(int is_local, uint32_t offset);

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
    struct Tex { uint32_t unit, words[11]; };      /* a fragment texture object: 8 words of the unit's block, control3, 0x0B00, 0x1D00 */
    std::vector<Tex> tex;
    uint32_t fp = 0;                                /* the fragment program's SET_SHADER_PROGRAM word, when it is not copied */
    bool fp_copied = false;
    uint64_t fp_key = 0;                            /* its structure (constants aside), copied or not */
    bool rs = false;                                /* the material the render state was last written from */
    uint32_t rs_flags = 0, rs_blend = 0, rs_afunc = 0, rs_aref = 0;
    bool rs_masked = false;                         /* context bit 0x8 and material bit 0x80: blending and alpha test off */
};
constexpr uint32_t kRing = 4096;
Resolved g_res[kRing];
std::atomic<uint32_t> g_next{1};
thread_local uint32_t t_current;   /* the draw being submitted on this thread */
thread_local uint32_t t_rs_mat;    /* the material the last render-state write (opcode 0x1D) came from */
thread_local uint32_t t_rs_rc;     /* and the render context's flags then */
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
    if (t_rs_mat && ok_ea(t_rs_mat, 0x20)) {
        r.rs = true;
        r.rs_flags = rd32(t_rs_mat + 0x10); r.rs_blend = rd32(t_rs_mat + 0x14);
        r.rs_afunc = rd32(t_rs_mat + 0x18); r.rs_aref = rd32(t_rs_mat + 0x1C);
        r.rs_masked = (t_rs_rc & 0x8u) && (r.rs_flags & 0x80u);
    }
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
    /* the fragment bindings follow the vertex ones (count at T+0xC): textures
     * (a texture object, 11 words, onto a unit) or constants patched into the
     * program */
    const uint32_t fn = rd32(T + 0xC);
    if (fn <= 256 && (!fn || ok_ea(list + 4 * n, 4 * fn))) {
        for (uint32_t i = 0; i < fn; i++) {
            const uint16_t a = rd16(list + 4 * (n + i)), b = rd16(list + 4 * (n + i) + 2);
            if (!(b & 0x8000u)) continue;
            const uint32_t entry = ((a & 0xC000u) == 0xC000u ? palette : params) + 32u * (a & 0x3FFFu);
            if (!ok_ea(entry, 32)) { r.missing++; continue; }
            const uint32_t obj = rd32(entry + 0x1C);
            if (!ok_ea(obj, 44)) { r.missing++; continue; }
            Resolved::Tex t{ b & 0x7FFFu, {} };
            for (int k = 0; k < 11; k++) t.words[k] = rd32(obj + 4 * k);
            r.tex.push_back(t);
        }
    }
    /* the fragment program: the technique's record, or a copy in a ring
     * when the render context asks for one (Rc+4 bit 0x800) */
    const uint32_t F = rd32(T + 0x14);
    r.fp_copied = (rd32(Rc + 4) & 0x800u) != 0;
    if (!r.fp_copied && ok_ea(F, 4)) r.fp = rd32(F);
    if (ok_ea(F, 0x18)) {   /* the program's bytes: a header at F + u16(F+0x16), its size first, the code at + u32(+0x10) */
        const uint32_t H = F + rd16(F + 0x16);
        if (ok_ea(H, 0x14)) {
            const uint32_t size = rd32(H), code = H + rd32(H + 0x10);
            if (size && size <= 0x8000 && ok_ea(code, size)) r.fp_key = rsx_fp_structure_key(vm_base + code, size, 0);
        }
    }
    r.valid = true;
}

/* ---- the check ---------------------------------------------------------------- */
struct Tally { unsigned long long draws = 0, unresolved = 0, const_vec4 = 0, const_bad = 0, vp_draws = 0, vp_bad = 0, vp_slot_bad = 0,
               tex_units = 0, tex_bad = 0, fp_draws = 0, fp_bad = 0, fp_copied = 0, fp_addr_bad = 0, rs_draws = 0, rs_bad[6] = {}; };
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
    fprintf(stderr, "[resolve]   fragment textures %llu units, %llu differ; fragment program %llu, %llu differ (%llu copies; %llu addresses differ); "
            "render state %llu draws, differ: blend %llu, alpha test %llu, 0x183C %llu, blend factors %llu, alpha function %llu, alpha ref %llu\n",
            g_t.tex_units, g_t.tex_bad, g_t.fp_draws, g_t.fp_bad, g_t.fp_copied, g_t.fp_addr_bad, g_t.rs_draws,
            g_t.rs_bad[0], g_t.rs_bad[1], g_t.rs_bad[2], g_t.rs_bad[3], g_t.rs_bad[4], g_t.rs_bad[5]);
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
/* live_rcs.cpp, at opcode 0x1D: the render state is written from the current
 * material when its dirty bit (Rc+4 0x20000) is set. */
extern "C" void hdfury_resolve_rs(uint32_t Rc)
{
    if (!mode() || !(rd32(Rc + 4) & 0x20000u) || (rd32(Rc + 4) & 0x100u)) return;   /* not dirty, or the write is skipped */
    const uint32_t table = rd32(Rc + 0xC4), index = rd32(Rc + 0xCC);
    t_rs_mat = ok_ea(table, 4 * (index + 1)) ? rd32(table + 4 * index) : 0;
    t_rs_rc = rd32(Rc + 4);
}
/* live_rcs.cpp, at a stream's start: what an earlier stream wrote is no guide
 * (streams run in another order than they are built). */
extern "C" void hdfury_resolve_stream(void) { t_rs_mat = 0; }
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
    static const uint32_t tex_reg[11] = { 0x1A00, 0x1A04, 0x1A08, 0x1A0C, 0x1A10, 0x1A14, 0x1A18, 0x1A1C, 0x1840, 0x0B00, 0x1D00 };
    for (const auto& t : r.tex) {
        if (t.unit >= 16) continue;
        g_t.tex_units++;
        int bad = -1;
        for (int k = 0; k < 11 && bad < 0; k++) {
            const uint32_t reg = k < 8 ? tex_reg[k] + 32 * t.unit : tex_reg[k] + 4 * t.unit;
            if (rsx_dsp_reg(w, reg) != t.words[k]) bad = k;
        }
        if (bad >= 0) {
            g_t.tex_bad++;
            static int tl;
            if (tl++ < 6) {
                const uint32_t reg = bad < 8 ? tex_reg[bad] + 32 * t.unit : tex_reg[bad] + 4 * t.unit;
                fprintf(stderr, "[resolve] texture unit %u word %d (0x%04X): resolved %08X, walker %08X\n", t.unit, bad, reg,
                        t.words[bad], rsx_dsp_reg(w, reg));
            }
        }
    }
    if (r.fp_copied) g_t.fp_copied++;
    if (r.fp_key) {   /* the walker's program, by structure: a copy differs only in its patched constants */
        g_t.fp_draws++;
        const uint32_t fpv = rsx_dsp_reg(w, 0x08E4);
        const uint32_t ea = cellGcmResolveLocated((fpv & 3) == 1, fpv & ~3u);
        uint64_t k = 0;
        if (ea && ea < 0xF0000000u) {
            const uint32_t size = rsx_fp_program_size(vm_base + ea, 0x8000);
            if (size) k = rsx_fp_structure_key(vm_base + ea, size, 0);
        }
        if (k != r.fp_key) {
            g_t.fp_bad++;
            static int fl;
            if (fl++ < 4) fprintf(stderr, "[resolve] fragment program: resolved %016llX, walker %016llX (0x8E4 %08X)\n",
                                  (unsigned long long)r.fp_key, (unsigned long long)k, fpv);
        }
        if (!r.fp_copied && fpv != r.fp) g_t.fp_addr_bad++;
    }
    if (r.rs) {
        g_t.rs_draws++;
        const uint32_t f = r.rs_masked ? (r.rs_flags & ~3u) : r.rs_flags;
        if (rsx_dsp_reg(w, 0x0310) != (f & 1u)) g_t.rs_bad[0]++;
        if (rsx_dsp_reg(w, 0x0304) != (f >> 1 & 1u)) g_t.rs_bad[1]++;
        if (rsx_dsp_reg(w, 0x183C) != (f >> 3 & 1u)) g_t.rs_bad[2]++;
        static int rl;
        const uint32_t sf = r.rs_blend >> 16, df = r.rs_blend & 0xFFFFu;
        const uint32_t ws = rsx_dsp_reg(w, 0x0314), wd = rsx_dsp_reg(w, 0x0318);
        if ((f & 1u) && ((ws & 0xFFFFu) != sf || (wd & 0xFFFFu) != df)) {
            g_t.rs_bad[3]++;
            if (rl++ < 4) fprintf(stderr, "[resolve] blend factors: resolved %04X %04X, walker 0x314 %08X 0x318 %08X\n", sf, df, ws, wd);
        }
        if (f & 2u) {
            if (rsx_dsp_reg(w, 0x0308) != r.rs_afunc) {
                g_t.rs_bad[4]++;
                if (rl++ < 8) fprintf(stderr, "[resolve] alpha function: resolved %08X, walker %08X\n", r.rs_afunc, rsx_dsp_reg(w, 0x0308));
            }
            float ref; memcpy(&ref, &r.rs_aref, 4);
            const uint32_t want = (uint32_t)(int64_t)(ref * 255.0f);
            if (rsx_dsp_reg(w, 0x030C) != want) {
                g_t.rs_bad[5]++;
                if (rl++ < 12) fprintf(stderr, "[resolve] alpha ref: resolved %.3f -> %u, walker %08X\n", ref, want, rsx_dsp_reg(w, 0x030C));
            }
        }
    }
    report();
}
