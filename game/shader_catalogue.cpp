// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * shader_catalogue.cpp -- every world pipeline the game can build, found in
 * its own files (shader_catalogue.h; docs/RENDERER.md, "The game's files").
 *
 * For each model's material instances (.rcsmodel), each technique of the
 * material they use (.rcsmaterial) whose pass is one of the passes the
 * native renderer draws: the GPU state a draw of it sets is made up as the
 * draw would set it (the programs, the pass's targets and render state, the
 * texture units from the .gtf headers), translated as the engine translates
 * a live draw (rsx_engine_translate_state), and described as the native
 * renderer would build it (its own code, run against the pipeline list's
 * stand-in device). The result is a pipeline list (rsx_vk_pipeline_list.h)
 * for building ahead of time. Nothing of the game's is kept: the list is
 * made on the player's machine from the player's files, each time.
 */
#include "shader_catalogue.h"

#include "rsx_dispatch.h"
#include "rsx_draw_engine.h"
#include "rsx_fp_decompiler.h"

#include <miniz.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

extern "C" int hdfury_native_catalogue_begin(int live);
extern "C" void hdfury_native_catalogue_own(void);
extern "C" uint8_t* vm_base;
extern "C" int hdfury_native_catalogue_pipeline(const rsx_engine_state_translation* t, unsigned term_attr, int gpu);
extern "C" uint64_t rsx_vkpl_capture_last(void);   /* patch 0068 */
extern "C" const void* hdfury_native_catalogue_end(size_t* size, unsigned* pipelines);

namespace {

uint32_t be32(const uint8_t* p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t be16(const uint8_t* p) { return (uint16_t)(p[0] << 8 | p[1]); }
uint64_t fnv(const void* d, size_t n, uint64_t h = 0xcbf29ce484222325ull)
{
    const uint8_t* b = static_cast<const uint8_t*>(d);
    for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 0x100000001b3ull; }
    return h;
}
uint32_t crc_key(const std::string& s)   /* a pass key word: CRC-32, no final inversion */
{
    return (uint32_t)mz_crc32(MZ_CRC32_INIT, (const unsigned char*)s.data(), s.size()) ^ 0xFFFFFFFFu;
}

/* ---- PSARC (the format as PSDevWiki describes it; zlib blocks) ------------ */
struct Psarc {
    FILE* f = nullptr;
    uint32_t block = 0;
    struct Entry { uint32_t bi; uint64_t size, off; };
    std::vector<Entry> ents;
    std::vector<uint32_t> zs;
    ~Psarc() { if (f) fclose(f); }

    bool open(const std::string& path, std::vector<std::string>* names)
    {
        f = fopen(path.c_str(), "rb");
        if (!f) return false;
        uint8_t h[32];
        if (fread(h, 1, 32, f) != 32 || memcmp(h, "PSAR", 4) || memcmp(h + 8, "zlib", 4)) return false;
        const uint32_t toc = be32(h + 12), es = be32(h + 16), n = be32(h + 20);
        block = be32(h + 24);
        if (toc < 32 || es < 30 || block == 0) return false;
        std::vector<uint8_t> t(toc - 32);
        if (fread(t.data(), 1, t.size(), f) != t.size() || (uint64_t)n * es > t.size()) return false;
        for (uint32_t i = 0; i < n; i++) {
            const uint8_t* e = t.data() + (size_t)i * es;
            Entry x;
            x.bi = be32(e + 16);
            x.size = (uint64_t)e[20] << 32 | be32(e + 21);
            x.off = (uint64_t)e[25] << 32 | be32(e + 26);
            ents.push_back(x);
        }
        const unsigned bs = block <= 0x10000 ? 2 : block <= 0x1000000 ? 3 : 4;
        for (size_t o = (size_t)n * es; o + bs <= t.size(); o += bs) {
            uint32_t v = 0;
            for (unsigned k = 0; k < bs; k++) v = v << 8 | t[o + k];
            zs.push_back(v);
        }
        if (ents.empty()) return false;
        const std::vector<uint8_t> man = read(ents[0]);
        std::string s(man.begin(), man.end());
        size_t a = 0;
        while (a <= s.size()) {
            size_t b = s.find('\n', a);
            if (b == std::string::npos) b = s.size();
            std::string name = s.substr(a, b - a);
            while (!name.empty() && (name[0] == '/' || name[0] == '\\')) name.erase(0, 1);
            for (char& c : name) c = c == '\\' ? '/' : (char)std::tolower((unsigned char)c);
            names->push_back(name);
            a = b + 1;
        }
        return true;
    }

    /* The entry's bytes, up to `max` of them. */
    std::vector<uint8_t> read(const Entry& e, uint64_t max = ~0ull)
    {
        std::vector<uint8_t> out;
        const uint64_t want = std::min(e.size, max);
        out.reserve((size_t)want);
        if (fseek(f, (long)e.off, SEEK_SET) != 0) return {};
        std::vector<uint8_t> raw, dec(block);
        for (uint32_t bi = e.bi; out.size() < want && bi < zs.size(); bi++) {
            const uint32_t z = zs[bi];
            const uint64_t left = e.size - out.size();
            const uint32_t full = (uint32_t)std::min<uint64_t>(block, left);
            raw.resize(z ? z : block);
            if (fread(raw.data(), 1, raw.size(), f) != raw.size()) break;
            mz_ulong n = block;
            if (z && z != full && mz_uncompress(dec.data(), &n, raw.data(), (mz_ulong)raw.size()) == MZ_OK)
                out.insert(out.end(), dec.begin(), dec.begin() + n);
            else
                out.insert(out.end(), raw.begin(), raw.begin() + std::min<size_t>(raw.size(), full));
        }
        if (out.size() > want) out.resize((size_t)want);
        return out;
    }
};

/* The disc's archives and an index of their files. */
struct Archives {
    std::vector<std::unique_ptr<Psarc>> arcs;
    std::vector<int> numbers;                                             /* dataNN.psarc's NN, per archive */
    std::unordered_map<std::string, std::pair<size_t, size_t>> files;   /* name -> (archive, entry) */
    std::unordered_map<std::string, std::vector<std::pair<size_t, size_t>>> copies;   /* the other copies of a name that is in several archives */
    std::vector<std::vector<std::pair<uint64_t, std::string>>> starts;  /* per archive: (data offset, name), sorted */

    bool open(const std::string& usrdir)
    {
        for (int i = 0; i < 100; i++) {
            char name[32];
            snprintf(name, sizeof name, "/data%02d.psarc", i);
            auto a = std::make_unique<Psarc>();
            std::vector<std::string> names;
            if (!a->open(usrdir + name, &names)) { if (i >= 10) break; continue; }
            std::vector<std::pair<uint64_t, std::string>> st;
            for (size_t k = 1; k < a->ents.size() && k - 1 < names.size(); k++) {
                const std::pair<size_t, size_t> at{ arcs.size(), k };
                if (const auto [f, first] = files.emplace(names[k - 1], at); !first) { copies[names[k - 1]].push_back(f->second); f->second = at; }
                st.push_back({ a->ents[k].off, names[k - 1] });
            }
            std::sort(st.begin(), st.end());
            starts.push_back(std::move(st));
            numbers.push_back(i);
            arcs.push_back(std::move(a));
        }
        return !arcs.empty();
    }
    std::vector<uint8_t> read(const std::string& n, uint64_t max = ~0ull) const
    {
        const auto it = files.find(n);
        if (it == files.end()) return {};
        return arcs[it->second.first]->read(arcs[it->second.first]->ents[it->second.second], max);
    }
    /* Every copy: some 20 models and materials are in two archives and differ
     * (hd_muzzleflash's in data00 is the one a race draws, not data02's). */
    std::vector<std::vector<uint8_t>> read_all(const std::string& n) const
    {
        std::vector<std::vector<uint8_t>> out;
        out.push_back(read(n));
        if (const auto it = copies.find(n); it != copies.end())
            for (const auto& [a, e] : it->second) {
                std::vector<uint8_t> b = arcs[a]->read(arcs[a]->ents[e]);
                if (std::find(out.begin(), out.end(), b) == out.end()) out.push_back(std::move(b));
            }
        return out;
    }
    /* The file whose data holds byte `off` of archive dataNN, or nullptr. */
    const std::string* file_at(int nn, uint64_t off, bool* start = nullptr) const   /* start: at the file's first byte */
    {
        for (size_t i = 0; i < numbers.size(); i++) {
            if (numbers[i] != nn) continue;
            const auto& st = starts[i];
            auto it = std::upper_bound(st.begin(), st.end(), std::make_pair(off, std::string("\xff")));
            if (it == st.begin()) return nullptr;
            if (start) *start = std::prev(it)->first == off;
            return &std::prev(it)->second;
        }
        return nullptr;
    }
};

/* ---- the game's files (docs/RENDERER.md) ---------------------------------- */
struct Technique {
    uint32_t family, pass;
    std::vector<uint8_t> vp, fp;   /* the programs' code */
    uint32_t vp_n = 0, vp_in = 0, vp_out = 0, vp_1ef8 = 0, vp_start = 0;
    uint32_t fp_ctrl = 0, tc4 = 0, tc6 = 0;
    std::vector<std::pair<uint32_t, uint32_t>> inputs;   /* (attribute id, slot) */
    std::vector<std::pair<uint16_t, uint16_t>> binds;
    std::vector<uint32_t> names;   /* each binding's name key (T+0x2C) */
    uint32_t nv = 0;
};

bool parse_material(const std::vector<uint8_t>& b, std::vector<Technique>* out)
{
    auto ok = [&](uint64_t o, uint64_t n) { return o + n <= b.size(); };
    if (!ok(0, 8)) return false;
    const uint32_t n = be32(&b[0]), arr = be32(&b[4]);
    if (n > 4096 || !ok(arr, 64ull * n)) return false;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t T = arr + 64 * i;
        Technique t;
        t.family = be32(&b[T]); t.pass = be32(&b[T + 4]);
        t.nv = be32(&b[T + 8]);
        const uint32_t nf = be32(&b[T + 12]), E = be32(&b[T + 0x10]), F = be32(&b[T + 0x14]), BL = be32(&b[T + 0x28]);
        if (!ok(E, 0x18) || memcmp(&b[E], "SHO", 3) != 0 || !ok(F, 0x18)) return false;
        const uint32_t ni = be16(&b[E + 0xA]), pairs = E + be16(&b[E + 0x10]);
        if (!ok(pairs, 8ull * ni)) return false;
        for (uint32_t k = 0; k < ni; k++) t.inputs.push_back({ be32(&b[pairs + 8 * k]), be32(&b[pairs + 8 * k + 4]) });
        const uint32_t V = E + be16(&b[E + 0x16]);
        if (!ok(V, 0x18)) return false;
        t.vp_n = be16(&b[V]); t.vp_start = be16(&b[V + 2]);
        t.vp_in = be32(&b[V + 4]); t.vp_out = be32(&b[V + 8]); t.vp_1ef8 = be32(&b[V + 0xC]);
        const uint32_t code = V + be16(&b[V + 0x12]);
        if (!t.vp_n || t.vp_n > 512 || !ok(code, 16ull * t.vp_n)) return false;
        /* as the engine's transform program slots hold it: host-order words */
        t.vp.resize(16 * t.vp_n);
        for (uint32_t w = 0; w < 4 * t.vp_n; w++) {
            const uint32_t v = be32(&b[code + 4 * w]);
            memcpy(&t.vp[4 * w], &v, 4);
        }
        const uint32_t H = F + be16(&b[F + 0x16]);
        if (!ok(H, 0x14)) return false;
        const uint32_t size = be32(&b[H]), fcode = H + be32(&b[H + 0x10]);
        if (!size || size > 0x8000 || !ok(fcode, size)) return false;
        t.fp.assign(b.begin() + fcode, b.begin() + fcode + size);
        t.fp_ctrl = be32(&b[H + 8]); t.tc4 = be16(&b[H + 4]); t.tc6 = be16(&b[H + 6]);
        const uint32_t nb = t.nv + nf;
        if (nb > 256 || !ok(BL, 4ull * nb)) return false;
        for (uint32_t k = 0; k < nb; k++) t.binds.push_back({ be16(&b[BL + 4 * k]), be16(&b[BL + 4 * k + 2]) });
        const uint32_t NL = be32(&b[T + 0x2C]);
        if (ok(NL, 4ull * nb))
            for (uint32_t k = 0; k < nb; k++) t.names.push_back(be32(&b[NL + 4 * k]));
        out->push_back(std::move(t));
    }
    return true;
}

struct Param { uint32_t name, flags, sampler; std::string tex; };
/* How a mesh is lit, by what its vertices carry. */
enum class Lighting { None, Ambient, Ibl, Lightmap, Vertex };
struct Instance {
    std::string material;
    uint32_t lighting = 0;   /* its meshes', a bit each */
    uint32_t flags, factors, afunc, aref;
    std::vector<Param> params;
};

std::string cstr(const std::vector<uint8_t>& b, uint32_t o)
{
    std::string s;
    while (o < b.size() && b[o] && s.size() < 256) s += (char)b[o++];
    return s;
}

bool parse_model(const std::vector<uint8_t>& b, std::vector<Instance>* out)
{
    auto ok = [&](uint64_t o, uint64_t n) { return o + n <= b.size(); };
    if (!ok(0x34, 0)) return false;
    const uint32_t n = be32(&b[0x2C]), lst = be32(&b[0x30]);
    if (n > 65536 || !ok(lst, 4ull * n)) return false;
    for (uint32_t i = 0; i < n; i++) {
        const uint32_t m = be32(&b[lst + 4 * i]);
        if (!ok(m, 0x38)) return false;
        Instance in;
        in.material = cstr(b, be32(&b[m + 4]));
        for (char& c : in.material) c = c == '\\' ? '/' : (char)std::tolower((unsigned char)c);
        in.flags = be32(&b[m + 0x10]); in.factors = be32(&b[m + 0x14]);
        in.afunc = be32(&b[m + 0x18]); in.aref = be32(&b[m + 0x1C]);
        const uint32_t np = be32(&b[m + 0x30]), ps = be32(&b[m + 0x34]);
        if (np > 1024 || !ok(ps, 32ull * np)) return false;
        for (uint32_t k = 0; k < np; k++) {
            const uint32_t p = ps + 32 * k;
            Param q{ be32(&b[p]), be32(&b[p + 4]), be32(&b[p + 0xC]), std::string() };
            const uint32_t d = be32(&b[p + 0x18]);
            if (d && d < b.size()) {
                std::string s = cstr(b, d);
                std::string l = s;
                for (char& c : l) c = c == '\\' ? '/' : (char)std::tolower((unsigned char)c);
                if (l.size() > 4 && l.compare(l.size() - 4, 4, ".gtf") == 0) q.tex = l;
            }
            in.params.push_back(q);
        }
        out->push_back(std::move(in));
    }
    /* The meshes: a list at +0x20 (+0x1C of them), each with its submeshes'
     * list at +0x18 (u16 +0x10 of them); a submesh's material is at +0 and
     * its vertex format at +0x38: a count (u8), then from +4 an attribute's
     * id (as an effect's inputs) every 8 bytes. */
    constexpr uint32_t kLightmapUv = 0x26A7B665u, kVertexLight = 0x1AAF7631u;
    const uint32_t nm = be32(&b[0x1C]), ml = be32(&b[0x20]);
    if (nm > 65536 || !ok(ml, 4ull * nm)) return false;
    for (uint32_t i = 0; i < nm; i++) {
        const uint32_t m = be32(&b[ml + 4 * i]);
        if (!ok(m, 0x1C)) return false;
        const uint32_t ns = be16(&b[m + 0x10]), sl = be32(&b[m + 0x18]);
        if (!ok(sl, 4ull * ns)) return false;
        for (uint32_t k = 0; k < ns; k++) {
            const uint32_t s = be32(&b[sl + 4 * k]);
            if (!ok(s, 0x3C)) return false;
            const uint32_t mat = be32(&b[s]), vf = be32(&b[s + 0x38]);
            if (mat >= out->size() || !ok(vf, 4) || !ok(vf, 4 + 8ull * b[vf])) return false;
            Lighting l = Lighting::Ambient;
            for (uint32_t a = 0; a < b[vf]; a++) {
                const uint32_t id = be32(&b[vf + 4 + 8 * a]);
                if (id == kLightmapUv) l = Lighting::Lightmap;
                else if (id == kVertexLight && l != Lighting::Lightmap) l = Lighting::Vertex;
            }
            (*out)[mat].lighting |= 1u << (int)l;
        }
    }
    for (Instance& in : *out) if (!in.lighting) in.lighting = 1u << (int)Lighting::Ambient;   /* on no mesh (12 on the disc) */
    return true;
}

struct Gtf { uint32_t fmt = 0, mip = 1, dim = 2, cube = 0, remap = 0xAAE4, w = 1, h = 1, d = 1, pitch = 0; bool ok = false; };
Gtf parse_gtf(const std::vector<uint8_t>& b)
{
    Gtf g;
    if (b.size() < 12 + 36 || be32(&b[8]) == 0) return g;
    const uint8_t* a = &b[12];
    g.fmt = a[12]; g.mip = a[13]; g.dim = a[14]; g.cube = a[15];
    g.remap = be32(a + 16); g.w = be16(a + 20); g.h = be16(a + 22); g.d = be16(a + 24);
    g.pitch = be32(a + 28);
    g.ok = true;
    return g;
}

/* ---- passes (docs/RENDERER.md, "Pass keys") -------------------------------- */
/* Plain: the pass "Ambient" by itself. The trails (family StaticUncompressed)
 * are drawn with it into the scene, everything reflected (RigidBody) into the
 * reflection maps. */
enum class Kind { None, Lit, ShadowToAlpha, SunOcclusion, Plain, Reflection };
struct Pass { Kind kind = Kind::None; Lighting lit = Lighting::None; bool zone = false, spots = false, shadow = false, term = false; };
std::unordered_map<uint32_t, Pass> pass_kinds()
{
    std::unordered_map<uint32_t, Pass> m;
    const char* A[] = { "", "ShadowToAlpha", "HalfBright" };
    const char* B[] = { "", "ZoneMode", "ZoneTrans" };
    const char* C[] = { "", "Ambient", "IBL", "IleLightmap", "IleVertex" };
    const char* S[] = { "", "Sun" };
    const char* M[] = { "", "ShadowMap" };
    const char* SP[] = { "", "Spot0", "Spot1", "Spot2", "Spot3" };
    const char* SV[] = { "", "SVC0", "SVC1" };
    for (const char* a : A) for (const char* b : B) for (const char* cc : C) for (const char* s : S)
        for (const char* mm : M) for (const char* sp : SP) for (const char* sv : SV) {
            const std::string n = std::string(a) + b + cc + s + mm + sp + sv;
            if (n.empty()) continue;
            m[crc_key(n)] = { !strcmp(a, "HalfBright") ? Kind::Lit : !strcmp(a, "ShadowToAlpha") ? Kind::ShadowToAlpha : Kind::None,
                                 !strcmp(cc, "Ambient") ? Lighting::Ambient : !strcmp(cc, "IBL") ? Lighting::Ibl : !strcmp(cc, "IleLightmap") ? Lighting::Lightmap
                                 : !strcmp(cc, "IleVertex") ? Lighting::Vertex : Lighting::None,
                                 *b != 0, strcmp(sp, "Spot0") != 0, *mm != 0, !strcmp(sv, "SVC1") };
        }
    m[crc_key("Ambient")] = { Kind::Plain, Lighting::Ambient };
    m[crc_key("SunOcclusionLightmap")] = { Kind::SunOcclusion, Lighting::Lightmap };
    m[crc_key("SunOcclusionVertex")] = { Kind::SunOcclusion, Lighting::Vertex };
    return m;
}

/* What decides a draw's pass (docs/RENDERER.md): the tier of the pipeline a
 * material instance would have in a pass. gpu: with the light term computed
 * in the shader. */
enum class Family { Other, Static, Quake, Rigid, Trail };
CataloguePasses tier_of(const std::string& model, const std::string& material, uint32_t lighting, Family f, const Pass& p, bool gpu)
{
    using T = CataloguePasses;
    if (p.kind == Kind::Plain)   /* the billboards are reflected by their Static technique too */
        return f == Family::Trail || f == Family::Rigid || (f == Family::Static && model.compare(0, 16, "data/billboards/") == 0) ? T::Race : T::Never;
    const CatalogueGroup g = hdfury_catalogue_group(model);
    const bool track = g == CatalogueGroup::Track, ship = model.compare(0, 11, "data/ships/") == 0;
    const bool lit = lighting >> (int)p.lit & 1u;   /* the way its mesh is */
    if (p.kind == Kind::SunOcclusion) return track && (f == Family::Static || f == Family::Quake) && lit ? T::Race : T::Never;
    /* the dynamic lights (SVC1) are the light term's: a draw has both or
     * neither. The pass without the shader's term is a fallback. */
    if (gpu && !p.term) return T::Never;
    const bool fallback = p.term && !gpu;
    T t = T::Never;
    if (p.zone) {   /* lit simply, whatever the mesh has */
        if (p.lit == Lighting::Ambient && !p.spots && !p.shadow) t = T::Zone;
    } else if (track && f == Family::Rigid && p.kind == Kind::ShadowToAlpha) {   /* its moving parts, in shadow */
        if (p.lit == Lighting::Ambient && !p.spots && !p.shadow) t = T::Race;
    } else if (track && f != Family::Rigid) {
        /* A track's own spot lights: on what has baked light (Anulpha Pass
         * draws dozens in its first lap), quakes included, and on some lit
         * plainly (Ubermall's signs). */
        const bool baked = p.lit == Lighting::Lightmap || p.lit == Lighting::Vertex;
        const bool race = !p.shadow && (!p.spots || f == Family::Static || (baked && f == Family::Quake));
        if (lit) t = race ? T::Race : f == Family::Static ? T::Rare : T::Never;
        /* in a Zone event the pads keep their ordinary pass, lit simply */
        else if (race && f == Family::Static && p.kind == Kind::Lit && p.lit == Lighting::Ambient
                 && (material.find("/speedup_material.") != std::string::npos || material.find("/weapon_pads.") != std::string::npos)) t = T::Zone;
    } else if (f == Family::Rigid && p.kind == Kind::Lit && p.spots) {   /* a ship in a track's spot lights: always with its shadow */
        if (ship && p.shadow && (p.lit == Lighting::Ambient || p.lit == Lighting::Ibl)) t = T::Race;
    } else if (f == Family::Rigid && p.kind == Kind::Lit) {
        if (p.lit == Lighting::Ambient) t = !p.shadow || ship ? T::Race : T::Never;
        else if (p.lit == Lighting::Ibl) t = ship ? T::Race : T::Never;
    }
    return t != T::Never && fallback ? T::Rare : t;
}

/* The palette's textures by name: a binding the file leaves open (0xFFFF)
 * is given, when the material is loaded, the instance's parameter of its
 * name, else the palette entry of its name (docs/RENDERER.md). */
/* What the game binds there, as races bind them (HDFURY_PASS_TARGETS):
 * Depth the Z24S8 shadow-map layout; OneChannel a one-channel target, no
 * gamma; Paraboloid one of the reflection maps (three layouts); Colour an
 * A8R8G8B8 target, gamma-decoded; Linear a colour that is not: the Zone
 * events' (DXT5), the refraction's copy of the scene (R5G6B5). Not seen
 * bound yet, so guesses: screenSpaceReflectionTex, the zoneAnisoPalettes,
 * ambientShadowTex. */
enum class PalKind { Depth, OneChannel, Paraboloid, Colour, Linear };
struct PaletteTex { const char* name; uint32_t index; PalKind kind; };
const PaletteTex kPaletteTex[] = {
    { "paraboloidReflectionTex", 0x08, PalKind::Paraboloid }, { "paraboloidIblTex", 0x09, PalKind::Paraboloid },
    { "directionalLight0ShadowTex", 0x11, PalKind::Depth }, { "directionalLight0LightmapTex", 0x12, PalKind::OneChannel },
    { "textureSpot0Tex", 0x18, PalKind::Colour }, { "textureSpot0ShadowTex", 0x19, PalKind::Depth },
    { "textureSpot1Tex", 0x1E, PalKind::Colour }, { "textureSpot1ShadowTex", 0x1F, PalKind::Depth },
    { "textureSpot2Tex", 0x24, PalKind::Colour }, { "textureSpot2ShadowTex", 0x25, PalKind::Depth },
    { "shadowMapTex", 0x29, PalKind::Depth },
    { "screenSpaceRefractionTex", 0x32, PalKind::Linear }, { "screenSpaceReflectionTex", 0x33, PalKind::Linear },
    { "zoneTexInner", 0x3C, PalKind::Linear }, { "zoneTexOuter", 0x3D, PalKind::Linear },
    { "zoneTexInnerNearest", 0x3E, PalKind::Linear }, { "zoneTexOuterNearest", 0x3F, PalKind::Linear },
    { "zoneTexVis", 0x40, PalKind::Colour },
    { "zoneAnisoPalette", 0x41, PalKind::Linear }, { "zoneAnisoPaletteOuter", 0x42, PalKind::Linear },
    { "ambientShadowTex", 0x4B, PalKind::Depth },
};

constexpr uint32_t kTermAttr = 0x868F8229u;   /* the attribute Edge's light term arrives in (HDFURY_EDGE_TERM_LOG) */

/* ---- the state a draw sets ------------------------------------------------ */
void put(rsx_dispatch* st, uint32_t method, uint32_t v) { st->regs[method >> 2] = v; }

/* The pass's targets: one colour target (format 8 for the lit passes, 9 for
 * sun occlusion), Z24S8 depth, no antialiasing. */
void put_surface(rsx_dispatch* st, Kind k)
{
    const uint32_t color = k == Kind::SunOcclusion ? 9u : 8u;
    if (k == Kind::Reflection) put(st, 0x0208, 0x0123u);   /* R5G6B5, Z16 */
    else
    put(st, 0x0208, color | 2u << 5 | 1u << 8 | 11u << 16 | 11u << 24);
    put(st, 0x0220, 1);
}

/* Render state. The lit passes: the material's, as the game's 0x3A7D30 writes
 * it (native_resolve.cpp, render_state()) with the pass's context flags
 * 0x38F8, on the pass's own depth test, cull and stencil. The others: fixed by
 * their pass, whatever the material (docs/RENDERER.md). */
void put_render_state(rsx_dispatch* st, Kind k, const Instance& in)
{
    put(st, 0x0320, 0x80068006u);       /* blend equation: add */
    put(st, 0x0A6C, 0x0203u);           /* depth func LEQUAL */
    put(st, 0x1830, 0x0405u);           /* cull back faces */
    put(st, 0x1834, 0x0901u);           /* front face CCW */
    put(st, 0x0328, 0);                 /* stencil off */
    if (k == Kind::ShadowToAlpha) {
        put(st, 0x0304, 1); put(st, 0x0308, 0x0204u); put(st, 0x030C, 0x7Fu);
        put(st, 0x0310, 1); put(st, 0x0314, 0x03020302u); put(st, 0x0318, 0x03030303u);
        put(st, 0x0A74, 1); put(st, 0x0A70, 1); put(st, 0x183C, 1);
        put(st, 0x0324, 0x00010101u); put(st, 0x0370, 0xEEE0u);
        put(st, 0x0328, 1); put(st, 0x0348, 1);
        put(st, 0x0330, 0x0205u); put(st, 0x0334, 0); put(st, 0x0338, 0xFFu);   /* func, ref, compare mask */
        put(st, 0x033C, 0x1E00u); put(st, 0x0340, 0x8508u); put(st, 0x0344, 0x1E00u);
        put(st, 0x0350, 0x0205u); put(st, 0x0358, 0xFFu); put(st, 0x035C, 0x1E00u); put(st, 0x0360, 0x8507u); put(st, 0x0364, 0x1E00u);
        return;
    }
    if (k == Kind::SunOcclusion) {
        put(st, 0x0304, 0); put(st, 0x0310, 0); put(st, 0x0A74, 0); put(st, 0x0A70, 0); put(st, 0x183C, 1);
        put(st, 0x0324, 0x00000001u); put(st, 0x0370, 0x8880u);
        return;
    }
    const uint32_t c = 0x38F8u, f = in.flags;
    auto bit = [](uint32_t x, int i) { return x >> i & 1u; };
    put(st, 0x183C, bit(f, 4));
    put(st, 0x0A74, bit(f, 3) & bit(c, 7));
    uint32_t depth_write;
    if ((c & 0x8u) && (f & 0x80u)) {
        put(st, 0x0310, 0); put(st, 0x0304, 0);
        depth_write = bit(c, 6);
    } else {
        put(st, 0x0310, bit(f, 0)); put(st, 0x0304, bit(f, 1));
        const uint32_t sf = in.factors >> 16, df = in.factors & 0xFFFFu;
        put(st, 0x0314, sf | sf << 16); put(st, 0x0318, df | df << 16);
        put(st, 0x0308, in.afunc);
        float ref; memcpy(&ref, &in.aref, 4);
        put(st, 0x030C, (uint32_t)(int64_t)(ref * 255.0f));
        depth_write = (f & 0x4u) ? bit(c, 6) : 0;
    }
    put(st, 0x0A70, depth_write);
    const uint32_t rgb = (f & 0x20u) ? bit(c, 4) : 0, al = (f & 0x40u) ? bit(c, 5) : 0;
    put(st, 0x0324, al << 24 | rgb << 16 | rgb << 8 | rgb);
    const uint32_t nib = rgb << 7 | rgb << 6 | rgb << 5 | al << 4;
    put(st, 0x0370, nib | nib << 4 | nib << 8);
}

/* A texture unit's 11 words, as the game's texture object for it (docs/
 * RENDERER.md, "Texture objects"): the unit's block, control3, 0x0B00's. */
struct TexWords { uint32_t w[8]; uint32_t c3; };
/* the palette's render targets, by kind (PalKind) */
const TexWords kPalDepth = { { 0x00100000u, 0x0001B229u, 0x60030303u, 0x80078000u, 0x0000A900u, 0x02022000u, 512u << 16 | 512u, 0 }, 0x00100400u };
const TexWords kPalOneChannel = { { 0x00100000u, 0x0001A129u, 0x60030303u, 0x80078000u, 0x0000A9FFu, 0x02022000u, 512u << 16 | 512u, 0 }, 0x00100200u };
const TexWords kPalColour = { { 0x00100000u, 0x00018529u, 0x60730303u, 0x80078000u, 0x0000AAE4u, 0x02062000u, 512u << 16 | 256u, 0 }, 0x00100000u };
const TexWords kPalLinear = { { 0x00100000u, 0x00018529u, 0x60030303u, 0x80078000u, 0x0000AAE4u, 0x02062000u, 512u << 16 | 256u, 0 }, 0x00100000u };
/* (the last: a picture from a file, not gamma, which the medals reflect) */
const TexWords kPalParaboloid[4] = {
    kPalColour,
    { { 0x00100000u, 0x000A8629u, 0x60710101u, 0x80078000u, 0x0000AAE4u, 0x02063E80u, 512u << 16 | 256u, 0 }, 0x00100000u },
    { { 0x00100000u, 0x0001A52Au, 0x60730303u, 0x80078000u, 0x0000AAE4u, 0x02062000u, 512u << 16 | 256u, 0 }, 0x00100000u },
    { { 0x00100000u, 0x00018629u, 0x60010101u, 0x80078000u, 0x0000AAE4u, 0x02063E80u, 256u << 16 | 128u, 0 }, 0x00100000u },
};
/* a track's billboard: the game swaps these at runtime, with texture objects
 * of its own (as a race binds them). Where it does not, and on the billboards'
 * own models, the file's texture is drawn: a material with one has both. */
bool swapped_texture(const std::string& tex)
{
    if (tex.compare(0, 18, "data/environments/") != 0) return false;
    const std::string n = tex.substr(tex.rfind('/') + 1);
    size_t i = 9;
    if (n.compare(0, 9, "billboard") != 0) return false;
    while (i < n.size() && (isdigit((unsigned char)n[i]) || n[i] == '_')) i++;
    return n.compare(i, std::string::npos, ".gtf") == 0;
}
const TexWords kBillboard = { { 0x00100000u, 0x0001A429u, 0x60010101u, 0x80078000u, 0x0000A9E4u, 0x02062000u, 512u << 16 | 256u, 0 }, 0x00100000u };

/* a texture loaded from a .gtf, with the binding's sampler word folded in */
TexWords file_texture(const Gtf& g, uint32_t flags, uint32_t s)
{
    uint32_t a = 0x60010101u, c0 = 0x80078000u;
    if (flags & 1u) {
        a = 0x60000000u | ((s & 7u) + 1) | ((s >> 3 & 7u) + 1) << 8 | ((s >> 6 & 7u) + 1) << 16;
        const uint32_t aniso = s >> 9 & 7u;
        c0 = (c0 & ~0x70u) | aniso << 4;
        if (aniso) a |= 0x20u;
        const bool plain = (g.remap & 0x1FFFFu) == 0xAAE4u && (g.fmt & 0x1Fu) == 0x1Au;
        a |= plain ? 0u : (s >> 13 & 0xFu) << 20;
    }
    TexWords t = { { 0x00100000u, 1u | g.cube << 2 | 8u | g.dim << 4 | g.fmt << 8 | g.mip << 16, a, c0, g.remap, 0x02063E80u,
                     g.w << 16 | g.h, 0 }, (g.d ? g.d : 1u) << 20 | g.pitch };
    return t;
}

void put_texture(rsx_dispatch* st, uint32_t u, const TexWords& t)
{
    for (int k = 0; k < 8; k++) put(st, 0x1A00 + 32 * u + 4 * k, t.w[k]);
    put(st, 0x1840 + 4 * u, t.c3);
    put(st, 0x0B00 + 4 * u, 0x2DC4u);
    put(st, 0x1D00 + 4 * u, 0);
}

/* ---- the executable's own effects -------------------------------------------
 * `SHO` records in its data, a vertex or a fragment program each, laid out as
 * the materials' (docs/RENDERER.md). Its code pairs them and sets their
 * state: the table has the pairs' addresses and registers. */
struct Builtin { uint32_t vertex, fragment; std::vector<std::pair<uint16_t, uint32_t>> regs; };
#include "shader_builtin.inc"

struct BuiltinPrograms { std::vector<uint8_t> vp, fp; uint32_t vp_n = 0; };
bool builtin_programs(const Builtin& b, BuiltinPrograms* out)
{
    const uint8_t* E = vm_base + b.vertex, *F = vm_base + b.fragment;
    if (memcmp(E, "SHO", 3) != 0 || memcmp(F, "SHO", 3) != 0) return false;   /* another build of the game */
    const uint8_t* V = E + be16(E + 0x16), *H = F + be16(F + 0x16);
    out->vp_n = be16(V);
    const uint32_t size = be32(H);
    if (!out->vp_n || out->vp_n > 512 || !size || size > 0x8000) return false;
    const uint8_t* code = V + be16(V + 0x12);
    out->vp.resize(16 * out->vp_n);
    for (uint32_t w = 0; w < 4 * out->vp_n; w++) { const uint32_t v = be32(code + 4 * w); memcpy(&out->vp[4 * w], &v, 4); }
    const uint8_t* f = H + be32(H + 0x10);
    out->fp.assign(f, f + size);
    return true;
}

}  // namespace

const char* const kCatalogueBuiltin = "(built in)";

CatalogueGroup hdfury_catalogue_group(const std::string& model)
{
    auto under = [&](const char* d) { return model.compare(0, strlen(d), d) == 0; };
    if (under("data/environments/")) return CatalogueGroup::Track;
    if (under("data/ships/") && !under("data/ships/ship_damage") && !under("data/ships/drone/") && !under("data/ships/zone/"))
        return CatalogueGroup::Ship;
    return CatalogueGroup::Shared;
}

bool hdfury_catalogue_zone_file(const std::string& name)
{
    /* its ship and arena models only: other events borrow an arena's
     * textures and the Zone ship's effect models */
    if (name.size() < 9 || name.compare(name.size() - 9, 9, ".rcsmodel") != 0) return false;
    for (const char* d : { "data/ships/zone/ship", "data/environments/zone_" })
        if (name.compare(0, strlen(d), d) == 0) return true;
    return false;
}

bool hdfury_shader_catalogue(const std::string& usrdir, const std::function<bool(const std::string&)>& want,
                             std::vector<uint8_t>* list, ShaderCatalogueStats* stats, bool live, CataloguePasses passes,
                             const std::function<bool()>& cancel)
{
    ShaderCatalogueStats st_{};
    ShaderCatalogueStats& S = stats ? *stats : st_;
    const auto f0 = std::chrono::steady_clock::now();
    Archives ar;
    if (!ar.open(usrdir)) return false;
    S.files_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - f0).count();
    const auto& files = ar.files;
    auto read = [&](const std::string& n, uint64_t max = ~0ull) { return ar.read(n, max); };

    const auto kinds = pass_kinds();
    const uint32_t family_trail = crc_key("StaticUncompressed"), family_rigid = crc_key("RigidBody"), family_static = crc_key("Static"),
                   family_quake = crc_key("StaticQuake");
    std::unordered_map<uint32_t, uint32_t> palette;   /* name key -> palette entry */
    for (const PaletteTex& p : kPaletteTex) palette[crc_key(p.name)] = p.index;
    auto pal_kind = [](uint32_t idx) { for (const PaletteTex& p : kPaletteTex) if (p.index == idx) return p.kind; return PalKind::Colour; };
    std::unordered_map<std::string, std::vector<Technique>> mats;
    std::unordered_map<std::string, Gtf> gtfs;
    std::unordered_set<uint64_t> done;
    std::unordered_map<uint64_t, uint64_t> made;   /* for the log: a state's pipeline */
    std::unordered_set<uint64_t> logged;
    std::unique_ptr<rsx_dispatch> st(new rsx_dispatch);
    static thread_local char vs[256 * 1024], ps[256 * 1024];

    FILE* log = nullptr;
    if (const char* e = std::getenv("HDFURY_CATALOGUE_LOG"); e && *e) log = std::fopen(e, "w");
    if (hdfury_native_catalogue_begin(live ? 1 : 0) != 0) { if (log) std::fclose(log); return false; }
    if (live && vm_base && (passes == CataloguePasses::All || passes == CataloguePasses::Race) && (!want || want(kCatalogueBuiltin))) {
        hdfury_native_catalogue_own();
        for (const Builtin& b : kBuiltins) {
            BuiltinPrograms p;
            if (!builtin_programs(b, &p)) { S.bad_files++; continue; }
            rsx_dispatch_init(st.get(), nullptr);
            for (const auto& [r, v] : kBuiltinCommon) put(st.get(), r, v);
            for (const auto& [r, v] : b.regs) put(st.get(), r, v);
            rsx_engine_state_translation tr{};
            tr.vs_hlsl = vs; tr.vs_size = sizeof vs; tr.ps_hlsl = ps; tr.ps_size = sizeof ps;
            if (rsx_engine_translate_state(st.get(), p.vp.data(), p.vp_n, p.fp.data(), (uint32_t)p.fp.size(), 1, 1, &tr) != 0) { S.untranslated++; continue; }
            S.translated++;
            if (hdfury_native_catalogue_pipeline(&tr, 0xFFu, 0) != 0) S.failed++;
        }
    }
    std::vector<std::string> models;
    for (const auto& [n, at] : files)
        if (n.size() > 9 && n.compare(n.size() - 9, 9, ".rcsmodel") == 0 && (!want || want(n))) models.push_back(n);
    std::sort(models.begin(), models.end());
    for (const std::string& mn : models) {
        if (cancel && cancel()) break;
        std::vector<Instance> insts;
        bool parsed = false;
        for (const std::vector<uint8_t>& b : ar.read_all(mn)) {
            std::vector<Instance> more;
            if (!parse_model(b, &more)) continue;
            parsed = true;
            insts.insert(insts.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
        }
        if (!parsed) { S.bad_files++; continue; }
        S.models++;
        for (const Instance& in : insts) {
            if (cancel && cancel()) break;
            S.instances++;
            auto mit = mats.find(in.material);
            if (mit == mats.end()) {
                std::vector<Technique> ts;
                for (const std::vector<uint8_t>& b : ar.read_all(in.material)) {
                    std::vector<Technique> more;
                    if (!parse_material(b, &more)) { S.bad_files++; continue; }
                    ts.insert(ts.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
                }
                mit = mats.emplace(in.material, std::move(ts)).first;
            }
            for (const Technique& t : mit->second) {
                const auto kit = kinds.find(t.pass);
                Kind k = kit == kinds.end() ? Kind::None : kit->second.kind;
                const Family fam = t.family == family_static ? Family::Static : t.family == family_quake ? Family::Quake
                                   : t.family == family_rigid ? Family::Rigid : t.family == family_trail ? Family::Trail : Family::Other;
                if (k == Kind::Plain)
                    k = t.family == family_trail ? Kind::Lit
                        : t.family == family_rigid || (t.family == family_static && mn.compare(0, 16, "data/billboards/") == 0) ? Kind::Reflection : Kind::None;
                if (k == Kind::None) { S.skipped++; continue; }
                /* which of its two forms (below) are wanted */
                bool form[2];
                for (int v = 0; v < 2; v++) {
                    const CataloguePasses tier = tier_of(mn, in.material, in.lighting, fam, kit->second, v == 1);
                    form[v] = passes == CataloguePasses::All ? log || tier != CataloguePasses::Never : tier == passes;
                }
                if (!form[0] && !form[1]) continue;
                /* the light term's slot, if the effect has the attribute it arrives in */
                uint32_t term = 0xFFu;
                for (const auto& [attr, slot] : t.inputs) if (attr == kTermAttr && slot < 16) term = slot;
                /* the bindings as loaded: open ones by name */
                std::vector<uint16_t> bound(t.binds.size());
                bool para = false;   /* a reflection map: one of three layouts */
                bool swaps = false;  /* a billboard: as its file has it, and as the game swaps it */
                for (size_t i = 0; i < t.binds.size(); i++) {
                    uint16_t a = t.binds[i].first;
                    if (a == 0xFFFFu && i < t.names.size()) {
                        for (size_t k = 0; k < in.params.size() && a == 0xFFFFu; k++)
                            if (in.params[k].name == t.names[i]) a = (uint16_t)k;
                        if (a == 0xFFFFu)
                            if (const auto pit = palette.find(t.names[i]); pit != palette.end()) a = (uint16_t)(0xC000u | pit->second);
                    }
                    bound[i] = a;
                    if (i >= t.nv && (t.binds[i].second & 0x8000u) && (a & 0xC000u) == 0xC000u && pal_kind(a & 0x3FFFu) == PalKind::Paraboloid) para = true;
                    if (i >= t.nv && (t.binds[i].second & 0x8000u) && a < in.params.size() && swapped_texture(in.params[a].tex)) swaps = true;
                }
                const int npv = !para ? 1 : mn.compare(0, 17, "data/fe/trophies/") == 0 ? 4 : 3;
                for (int form_of = 0; form_of < npv * (swaps ? 2 : 1); form_of++) {
                    const int pv = form_of % npv;
                    const bool as_swapped = form_of >= npv;
                    /* the registers this draw sets */
                    rsx_dispatch_init(st.get(), nullptr);
                    put_surface(st.get(), k);
                    put_render_state(st.get(), k, in);
                    put(st.get(), 0x1FEC, k == Kind::Reflection ? 0 : 1);   /* as every draw into the scene has it */
                    put(st.get(), 0x1D60, t.fp_ctrl);
                    for (uint32_t i = 0; i < 10; i++) put(st.get(), 0x0B40 + 4 * i, (t.tc6 >> i & 1u) | (t.tc4 >> i & 1u) << 4);
                    put(st.get(), 0x1EA0, t.vp_start); put(st.get(), 0x1FF0, t.vp_in); put(st.get(), 0x1FF4, t.vp_out); put(st.get(), 0x1EF8, t.vp_1ef8);
                    uint64_t texkey = 0;
                    for (size_t i = t.nv; i < t.binds.size(); i++) {
                        const uint16_t a = bound[i], b = t.binds[i].second;
                        if (!(b & 0x8000u) || (b & 0x7FFFu) >= 16 || a == 0xFFFFu) continue;   /* open: no texture */
                        const uint32_t u = b & 0x7FFFu;
                        TexWords tw;
                        if ((a & 0xC000u) == 0xC000u) {   /* a palette texture: the game's render targets */
                            const uint32_t idx = a & 0x3FFFu;
                            switch (pal_kind(idx)) {
                            case PalKind::Depth: tw = kPalDepth; break;
                            case PalKind::OneChannel: tw = kPalOneChannel; break;
                            case PalKind::Paraboloid: tw = kPalParaboloid[pv]; break;
                            case PalKind::Linear: tw = kPalLinear; break;
                            default: tw = kPalColour; break;
                            }
                        } else {
                            Gtf g;
                            uint32_t flags = 0, s = 0;
                            bool billboard = false;
                            if ((a & 0x3FFFu) < in.params.size()) {
                                const Param& p = in.params[a & 0x3FFFu];
                                flags = p.flags; s = p.sampler;
                                /* a file has one texture object, and each binding writes its
                                 * sampler there: a file bound twice (6 materials, a normal map
                                 * drawn as colour too) is sampled both times as the last says */
                                if (!p.tex.empty())
                                    for (size_t j = i + 1; j < t.binds.size(); j++) {
                                        if (!(t.binds[j].second & 0x8000u) || (bound[j] & 0xC000u)) continue;
                                        const size_t q = bound[j] & 0x3FFFu;
                                        if (q < in.params.size() && in.params[q].tex == p.tex) { flags = in.params[q].flags; s = in.params[q].sampler; }
                                    }
                                billboard = as_swapped && swapped_texture(p.tex);
                                if (!p.tex.empty() && !billboard) {
                                    auto git = gtfs.find(p.tex);
                                    if (git == gtfs.end()) git = gtfs.emplace(p.tex, parse_gtf(read(p.tex, 64))).first;
                                    g = git->second;
                                }
                            }
                            if (!g.ok) {   /* no file: a texture the game makes (A8R8G8B8), sampled as the binding says */
                                g.fmt = 0x85; g.mip = 1; g.w = 512; g.h = 256; g.pitch = 0; g.ok = true;
                            }
                            tw = billboard ? kBillboard : file_texture(g, flags, s);
                        }
                        put_texture(st.get(), u, tw);
                        texkey = fnv(&u, sizeof u, texkey);
                        texkey = fnv(&tw, sizeof tw, texkey);
                    }
                    /* dedupe before translating: the programs' code (the fragment
                     * program by structure), the registers written, the term */
                    uint64_t key = fnv(t.vp.data(), t.vp.size());
                    key = rsx_fp_structure_key(t.fp.data(), (uint32_t)t.fp.size(), key);
                    const uint32_t rsw[24] = { st->regs[0x0208 >> 2], st->regs[0x0304 >> 2], st->regs[0x0308 >> 2], st->regs[0x030C >> 2],
                                               st->regs[0x0310 >> 2], st->regs[0x0314 >> 2], st->regs[0x0318 >> 2], st->regs[0x0324 >> 2],
                                               st->regs[0x0370 >> 2], st->regs[0x0A70 >> 2], st->regs[0x0A74 >> 2], st->regs[0x183C >> 2],
                                               st->regs[0x0328 >> 2], t.fp_ctrl, t.tc4, t.tc6, t.vp_in, t.vp_out, t.vp_1ef8, t.vp_start, (uint32_t)k, 0, 0, 0 };
                    key = fnv(rsw, sizeof rsw, key ^ texkey);
                    /* two forms: the light term computed in the shader (the
                     * native world draws), and one vertex buffer (the draws
                     * the engine decodes, late_draw). The third, the term
                     * from the CPU in a buffer of its own, is only for
                     * HDFURY_NATIVE_GPU_TERM=0: not worth building ahead. */
                    for (int variant = 0; variant < 2; variant++) {
                        const bool gpu = variant == 1;
                        if (!form[variant] || (gpu && term == 0xFFu)) continue;
                        const uint64_t vkey = key * 31u + (gpu ? 2u : 1u);
                        /* HDFURY_CATALOGUE_LOG: each pipeline with every model and pass it is for */
                        auto note = [&](uint64_t pipe) {
                            uint64_t h = fnv(mn.data(), mn.size(), pipe);
                            h = fnv(&t.family, 4, h); h = fnv(&t.pass, 4, h);
                            if (logged.insert(h).second)
                                fprintf(log, "%016llx\t%s\t%08x\t%08x\t%d\t%s\n", (unsigned long long)pipe, mn.c_str(), t.family, t.pass, gpu ? 1 : 0, in.material.c_str());
                        };
                        if (!done.insert(vkey).second) { S.duplicates++; if (log) note(made[vkey]); continue; }
                        rsx_engine_state_translation tr{};
                        tr.vs_hlsl = vs; tr.vs_size = sizeof vs; tr.ps_hlsl = ps; tr.ps_size = sizeof ps;
                        const auto c0 = std::chrono::steady_clock::now();
                        const int trc = rsx_engine_translate_state(st.get(), t.vp.data(), t.vp_n, t.fp.data(), (uint32_t)t.fp.size(), 1, 1, &tr);
                        S.translate_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - c0).count();
                        if (trc != 0) {
                            S.untranslated++;
                            continue;
                        }
                        S.translated++;
                        const auto c1 = std::chrono::steady_clock::now();
                        if (hdfury_native_catalogue_pipeline(&tr, gpu ? term : 0xFFu, gpu ? 1 : 0) != 0) S.failed++;
                        if (log) note(made[vkey] = rsx_vkpl_capture_last());
                        S.describe_s += std::chrono::duration<double>(std::chrono::steady_clock::now() - c1).count();
                    }
                }
            }
        }
    }
    size_t size = 0;
    unsigned n = 0;
    if (log) std::fclose(log);
    const void* l = hdfury_native_catalogue_end(&size, &n);
    S.pipelines = n;
    if (list) list->assign((const uint8_t*)l, (const uint8_t*)l + size);
    return true;
}

/* ---- what the game loads ---------------------------------------------------
 * The game reads its files out of the archives itself; the file layer tells
 * us each read (patch 0064), and a read's offset says which file it is in. */
extern "C" unsigned long long hdfury_native_world_draws(void);
extern "C" void ppu_fs_set_read_observer(void (*fn)(const char* path, uint64_t offset, uint64_t bytes));
namespace {
std::atomic<unsigned> g_tracks_read{0};
std::mutex g_watch_mu;
Archives* g_watch_ar;
std::vector<std::string> g_watch_models;
std::function<void(const std::string&)> g_watch_hook;
std::unordered_set<std::string> g_watch_seen;
void on_read(const char* path, uint64_t offset, uint64_t bytes)
{
    (void)bytes;
    const char* p = strstr(path, "data");
    const size_t n = strlen(path);
    if (n < 12 || strcmp(path + n - 6, ".psarc") != 0) return;
    const char* d = path + n - 12;   /* "dataNN.psarc" */
    if (strncmp(d, "data", 4) != 0 || !isdigit((unsigned char)d[4]) || !isdigit((unsigned char)d[5])) return;
    (void)p;
    std::unique_lock<std::mutex> lk(g_watch_mu);
    if (!g_watch_ar) return;
    bool start = false;
    const std::string* f = g_watch_ar->file_at((d[4] - '0') * 10 + (d[5] - '0'), offset, &start);
    if (!f || f->size() < 9 || f->compare(f->size() - 9, 9, ".rcsmodel") != 0) return;
    if (start && f->size() > 15 && f->compare(f->size() - 15, 15, "/track.rcsmodel") == 0) g_tracks_read++;
    const std::string model = *f;
    const bool first = g_watch_seen.insert(model).second;
    if (first) g_watch_models.push_back(model);
    auto hook = g_watch_hook;
    static const bool log = [] { const char* e = std::getenv("HDFURY_MODEL_LOG"); return e && *e == '1'; }();
    lk.unlock();
    if (log && first) fprintf(stderr, "[shaders] the game loads %s (world draws so far %llu)\n", model.c_str(), hdfury_native_world_draws());
    if (hook) hook(model);   /* on the reading thread: it may hold the read (shader_job.cpp) */
}
}  // namespace

extern "C" unsigned hdfury_tracks_read(void) { return g_tracks_read.load(); }

bool hdfury_catalogue_watch(const std::string& usrdir, std::function<void(const std::string&)> hook)
{
    auto ar = std::make_unique<Archives>();
    if (!ar->open(usrdir)) return false;
    {
        std::lock_guard<std::mutex> lk(g_watch_mu);
        delete g_watch_ar;
        g_watch_ar = ar.release();
        g_watch_hook = std::move(hook);
    }
    ppu_fs_set_read_observer(on_read);
    return true;
}

std::vector<std::string> hdfury_catalogue_loaded_models()
{
    std::lock_guard<std::mutex> lk(g_watch_mu);
    std::vector<std::string> out;
    out.swap(g_watch_models);
    return out;
}

std::vector<std::string> hdfury_catalogue_models(const std::string& usrdir)
{
    Archives ar;
    std::vector<std::string> out;
    if (!ar.open(usrdir)) return out;
    for (const auto& [n, at] : ar.files)
        if (n.size() > 9 && n.compare(n.size() - 9, 9, ".rcsmodel") == 0) out.push_back(n);
    std::sort(out.begin(), out.end());
    return out;
}
