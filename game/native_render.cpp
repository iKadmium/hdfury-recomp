// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The native renderer (docs/RENDERER.md, "Design"), first pass: the shadow
 * maps. HDFURY_NATIVE=shadow.
 *
 * How a draw becomes native:
 *  - The Edge builder (edge_submit.cpp) writes, before each job's draw, a
 *    marker -- NO_OPERATION (0x0100) with 'N' << 24 | record -- and files the
 *    job's identity under that record: where its positions and indices are.
 *  - The walker's method observer sees the marker with the walker's state
 *    complete, and arms the record for the next draw.
 *  - The backend, about to record that draw, calls us (patch 0041) with its
 *    command buffer, the bound depth target, the vertex constants and the
 *    viewport/scissor/depth bias the engine set. In a depth-only pass (no
 *    colour target) we draw the job's resident mesh with our own pipeline,
 *    and the backend skips its own recording; otherwise we decline.
 *
 * The meshes are read once: the job's big-endian positions and indices are
 * converted into host buffers kept for the run, keyed by their addresses (the
 * game's model data, which does not move). The shadow pass's vertex program
 * is p = a * c[466] + c[467]; world = p.x c[256] + p.y c[257] + p.z c[258] +
 * c[259]; clip = world.x c[260] + world.y c[261] + world.z c[262] + c[263]
 * (rsx output position); here that is one 4x4 matrix built per draw on the
 * CPU, then the engine's clip-space adjustment (vp_posscale/vp_posoffset).
 */
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <mutex>
#include <unordered_map>
#include <thread>
#include <tuple>
#include <vector>

#include <vulkan/vulkan.h>

#include "draw_timing.h"
#include "ppu_recomp.h"
#include "rsx_dispatch.h"
#include "rsx_draw_engine.h"
#include "rsx_shader_spirv.h"
#include "rsx_vk_pipeline_list.h"
#include "rsx_render_scale.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fp_decompiler.h"
#include "rsx_vulkan_backend.h"

extern uint8_t* vm_base;
extern "C" uint32_t cellGcm_io_to_ea(uint32_t io);                                     /* patch 0040 */
extern "C" uint32_t cellGcm_ea_to_io(uint32_t ea);                                     /* patch 0049 */
extern "C" const rsx_dispatch* rsx_draw_engine_state(void);                           /* patch 0040 */
extern "C" void (*volatile g_gcm_method_observer)(uint32_t ea, uint32_t m, uint32_t v); /* patch 0039 */
extern "C" const uint8_t* volatile g_gcm_method_bits;   /* patch 0043 */
extern "C" uint32_t hdfury_resolve_current(void);         /* native_resolve.cpp */
extern "C" void hdfury_resolve_check(uint32_t id);
extern "C" void hdfury_resolve_marker(uint32_t v);
extern "C" void hdfury_resolve_apply_at(uint32_t id, int last);
extern "C" int hdfury_rcs_behind(void);
extern "C" void hdfury_rcs_sync(void);
extern "C" const rsx_dispatch* hdfury_rcs_state(void);
extern "C" uint64_t hdfury_rcs_state_gen(int which);
extern "C" uint8_t g_gcm_method_dirty;

extern "C" int hdfury_native_on(void);
namespace {
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t rd16(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint16_t)(p[0] << 8 | p[1]); }

int g_mode = -1;   /* 0 off, 1 shadow */

/* ---- records: a job's identity, filed by the Edge builder ---------------- */
struct Record {
    uint32_t pos_ea, pos_fmt, idx_ea, nidx, mat_table, mat_index, variant, term_slot;
    uint32_t res;   /* native_resolve.cpp: what the game's data says about this draw (0: nothing) */
    uint32_t arr_mask, arr[16];   /* a job drawn from its record: its vertex arrays (0x1680 words), not the walker's */
    /* the light term's inputs, as the CPU path takes them at submission (lit: present) */
    bool lit; uint32_t edge_ea, edge_stride, edge_nv, light_ea, light_n; bool world; float sc[3], of[3], M[12];
};
constexpr uint32_t kRecords = 1u << 16;
Record g_rec[kRecords];
uint64_t clk_ns() { return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
/* first-use costs (cumulative ns, count, worst single): translation, HLSL to SPIR-V, pipeline creation */
struct Cost { uint64_t ns = 0, n = 0, worst = 0; void add(uint64_t d) { ns += d; n++; worst = std::max(worst, d); } };
Cost g_c_tr, g_c_spv, g_c_pipe, g_c_mesh, g_c_edge, g_c_tex, g_c_draw;
bool gpu_term_on() { static const bool on = !(getenv("HDFURY_NATIVE_GPU_TERM") && *getenv("HDFURY_NATIVE_GPU_TERM") == '0'); return on; }
std::atomic<uint32_t> g_rec_next{1};

/* ---- the marker, seen by the walker -------------------------------------- */
constexpr uint32_t kMarkerTag = 0x4E000000u;   /* 'N' */
bool g_vp_dirty = true;   /* the active vertex program changed since its identity was taken */
bool g_vc_dirty = true;   /* transform constants written since the native VPConst block was built */
/* The state the draw being drawn reads: in an RCS stream, the native RCS
 * state (native_resolve.cpp: the game's data, not the walker's registers;
 * HDFURY_NATIVE_STATE=0 the walker's, =check both, compared); else null and
 * the walker's. Its own geometry (vertex arrays, attribute constants) is
 * always the walker's: the Edge builder's words set it. */
const rsx_dispatch* g_ns_st;
const rsx_dispatch* st() { return g_ns_st ? g_ns_st : rsx_draw_engine_state(); }
int ns_mode() { static const int m = !getenv("HDFURY_NATIVE_STATE") ? 1 : !strcmp(getenv("HDFURY_NATIVE_STATE"), "check") ? 2 : *getenv("HDFURY_NATIVE_STATE") != '0'; return m; }
void (*g_prev_mobs)(uint32_t, uint32_t, uint32_t);
uint32_t g_armed;   /* record for the next draw (walker thread) */
void native_close();
void count_end();
/* A job the Edge builder wrote as a record (edge_submit.cpp, build_record):
 * drawn here, in the walker's current state; if it is not, the JUMP over its
 * commands (the word after this marker's) is cleared, and the walker draws
 * them. */
unsigned long long g_rec_drawn, g_rec_fallback;
void on_record(uint32_t ea, uint32_t id)
{
    static const bool fallback = getenv("HDFURY_NATIVE_RECORDS") && !strcmp(getenv("HDFURY_NATIVE_RECORDS"), "fallback");   /* diagnostics: every job through its commands */
    g_armed = id;
    if (!fallback && rsx_draw_engine_offer_native()) g_rec_drawn++;
    else {
        g_rec_fallback++;
        if (ea) memset(vm_base + ea + 8, 0, 4);   /* a NOP in place of the JUMP */
    }
    g_armed = 0;
}
void on_method(uint32_t ea, uint32_t m, uint32_t v)
{
    if (g_prev_mobs) g_prev_mobs(ea, m, v);
    if ((m & 0x1FFFCu) == 0x0100u && (v & 0xFF000000u) == kMarkerTag) g_armed = v & 0xFFFFFFu;
    if ((m & 0x1FFFCu) == 0x0100u && (v >> 24) == 0x44u) on_record(ea, v & 0xFFFFFFu);   /* a job with no commands */
    if ((m & 0x1FFFCu) == 0x0100u && ((v >> 24) == 0x52u || (v >> 24) == 0x4Cu)) hdfury_resolve_apply_at(v & 0xFFFFFFu, (v >> 24) == 0x4Cu);   /* HDFURY_RESOLVE=native: a draw's state ('L': the stream's last) */
    if ((m & 0x1FFFCu) == 0x0100u && ((v >> 24) == 0x53u || (v >> 24) == 0x45u)) hdfury_resolve_marker(v);   /* a stream's ends */
    {   /* the active vertex program changed: its identity is recomputed at the next draw */
        const uint32_t mm = m & 0x1FFFCu;
        if ((mm >= 0x0B80u && mm < 0x0C00u) || mm == 0x1E9Cu || mm == 0x1EA0u) g_vp_dirty = true;
        /* The pixel counter (about one enable span and two cleared reports a
         * frame, around ~140 scene draws, and more around the ships): a run
         * of counted native draws shares a query, which ends before the
         * counter is enabled, cleared or reported. The pass goes on. */
        if (mm == 0x17CCu || mm == 0x17C8u || mm == 0x1800u) count_end();
        /* transform constants (load slot, data) and point state: the VPConst block changes */
        if ((mm >= 0x1EFCu && mm < 0x1F80u) || mm == 0x1EE0u || mm == 0x1FF4u) g_vc_dirty = true;
    }
}

/* What on_method does, as the walker's table (patch 0043): the uploads, which
 * are nearly every method, set a flag without a call. */
constexpr uint8_t kCallM = 0x80, kVpM = 1, kVcM = 2;
void method_table()
{
    static uint8_t t[0x800];
    for (uint32_t mm = 0; mm < 0x2000u; mm += 4) {
        uint8_t b = 0;
        if (mm == 0x0100u || mm == 0x17CCu || mm == 0x17C8u || mm == 0x1800u) b |= kCallM;
        if ((mm >= 0x0B80u && mm < 0x0C00u) || mm == 0x1E9Cu || mm == 0x1EA0u) b |= kVpM;
        if ((mm >= 0x1EFCu && mm < 0x1F80u) || mm == 0x1EE0u || mm == 0x1FF4u) b |= kVcM;
        t[mm >> 2] = b;
    }
    g_gcm_method_bits = t;
}
/* Walker thread, at a draw. */
void take_method_flags()
{
    const uint8_t d = g_gcm_method_dirty;
    if (!d) return;
    g_gcm_method_dirty = 0;
    if (d & kVpM) g_vp_dirty = true;
    if (d & kVcM) g_vc_dirty = true;
}

/* ---- Vulkan -------------------------------------------------------------- */
struct Vk {
    bool ready = false, failed = false;
    VkDevice dev = VK_NULL_HANDLE;
    PFN_vkCreateShaderModule CreateShaderModule;
    PFN_vkCreatePipelineLayout CreatePipelineLayout;
    PFN_vkCreateGraphicsPipelines CreateGraphicsPipelines;
    PFN_vkCreateRenderPass CreateRenderPass;
    PFN_vkCreateFramebuffer CreateFramebuffer;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass;
    PFN_vkCmdEndRenderPass CmdEndRenderPass;
    PFN_vkCmdBindPipeline CmdBindPipeline;
    PFN_vkCmdBindVertexBuffers CmdBindVertexBuffers;
    PFN_vkCmdBindIndexBuffer CmdBindIndexBuffer;
    PFN_vkCmdPushConstants CmdPushConstants;
    PFN_vkCmdDrawIndexed CmdDrawIndexed;
    PFN_vkCmdSetViewport CmdSetViewport;
    PFN_vkCmdSetScissor CmdSetScissor;
    PFN_vkCmdSetDepthBias CmdSetDepthBias;
    /* compare mode */
    PFN_vkCreateImage CreateImage;
    PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkBindImageMemory BindImageMemory;
    PFN_vkCreateImageView CreateImageView;
    PFN_vkCmdCopyImage CmdCopyImage;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
    PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
    VkPhysicalDeviceMemoryProperties memprops{};
    VkShaderModule vs = VK_NULL_HANDLE;
    VkPipelineCache cache = VK_NULL_HANDLE;   /* rsx_vk_native_ctx::pipeline_cache */
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::map<VkFormat, VkRenderPass> passes;
    std::map<VkImageView, VkFramebuffer> fbs;
    std::map<uint64_t, VkPipeline> pipes;
} g_vk_live;
/* The device state code below uses: the live renderer's, except on a thread
 * describing pipelines for the shader catalogue (hdfury_native_catalogue_*),
 * which has its own and leaves the live renderer alone. */
thread_local Vk* t_vk = &g_vk_live;
#define g_vk (*t_vk)

const char* kShadowVS =
    "struct VSIn { float3 p : ATTR0; };\n"
    /* a cbuffer: glslang ignores vk::push_constant on a plain struct variable */
    "[[vk::push_constant]] cbuffer PC { float4 r0; float4 r1; float4 r2; float4 r3; float4 ps; float4 po; };\n"
    "float4 main(VSIn i) : SV_Position {\n"
    "    float4 a = float4(i.p, 1.0);\n"
    "    float4 c = float4(dot(r0, a), dot(r1, a), dot(r2, a), dot(r3, a));\n"
    "    return float4(c.xyz * ps.xyz + c.w * po.xyz, c.w);\n"
    "}\n";

bool vk_init(const rsx_vk_native_ctx* c)
{
    if (g_vk.ready || g_vk.failed) return g_vk.ready;
    g_vk.failed = true;
    auto gdpa = (PFN_vkGetDeviceProcAddr)c->get_instance_proc(c->instance, "vkGetDeviceProcAddr");
    if (!gdpa) return false;
    g_vk.dev = c->device;
    g_vk.cache = c->pipeline_cache;   /* the backend's, kept on disk */
#define LOAD(n) g_vk.n = (PFN_vk##n)gdpa(c->device, "vk" #n); if (!g_vk.n) { fprintf(stderr, "[native] no vk" #n "\n"); return false; }
    LOAD(CreateShaderModule) LOAD(CreatePipelineLayout) LOAD(CreateGraphicsPipelines) LOAD(CreateRenderPass)
    LOAD(CreateFramebuffer) LOAD(CmdBeginRenderPass) LOAD(CmdEndRenderPass) LOAD(CmdBindPipeline)
    LOAD(CmdBindVertexBuffers) LOAD(CmdBindIndexBuffer) LOAD(CmdPushConstants) LOAD(CmdDrawIndexed)
    LOAD(CmdSetViewport) LOAD(CmdSetScissor) LOAD(CmdSetDepthBias)
    LOAD(CreateImage) LOAD(GetImageMemoryRequirements) LOAD(AllocateMemory) LOAD(BindImageMemory)
    LOAD(CreateImageView) LOAD(CmdCopyImage) LOAD(CmdCopyImageToBuffer) LOAD(CmdPipelineBarrier)
#undef LOAD
    if (auto gpmp = (PFN_vkGetPhysicalDeviceMemoryProperties)c->get_instance_proc(c->instance, "vkGetPhysicalDeviceMemoryProperties"))
        gpmp(c->phys, &g_vk.memprops);
    std::vector<uint32_t> spv(16384);
    uint32_t n = 0;
    char log[512] = "";
    if (rsx_hlsl_to_spirv(kShadowVS, RSX_SHADER_STAGE_VERTEX, spv.data(), (uint32_t)spv.size(), &n, log, sizeof log) != 0) {
        fprintf(stderr, "[native] shadow vertex shader did not compile: %s\n", log);
        return false;
    }
    if (const char* dump = getenv("HDFURY_NATIVE_SPV")) {   /* diagnostics: the compiled shader */
        if (FILE* f = fopen(dump, "wb")) { fwrite(spv.data(), 4, n, f); fclose(f); }
    }
    VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smi.codeSize = n * 4; smi.pCode = spv.data();
    if (g_vk.CreateShaderModule(g_vk.dev, &smi, nullptr, &g_vk.vs) != VK_SUCCESS) return false;
    VkPushConstantRange pcr{ VK_SHADER_STAGE_VERTEX_BIT, 0, 96 };
    VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    if (g_vk.CreatePipelineLayout(g_vk.dev, &pli, nullptr, &g_vk.layout) != VK_SUCCESS) return false;
    g_vk.failed = false; g_vk.ready = true;
    fprintf(stderr, "[native] shadow maps: native\n");
    return true;
}

VkRenderPass depth_pass(VkFormat f)
{
    auto it = g_vk.passes.find(f);
    if (it != g_vk.passes.end()) return it->second;
    VkAttachmentDescription a{};
    a.format = f; a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.initialLayout = VK_IMAGE_LAYOUT_GENERAL; a.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkAttachmentReference ref{ 0, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.pDepthStencilAttachment = &ref;
    VkRenderPassCreateInfo rpi{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpi.attachmentCount = 1; rpi.pAttachments = &a; rpi.subpassCount = 1; rpi.pSubpasses = &sp;
    VkRenderPass rp = VK_NULL_HANDLE;
    if (g_vk.CreateRenderPass(g_vk.dev, &rpi, nullptr, &rp) != VK_SUCCESS) rp = VK_NULL_HANDLE;
    g_vk.passes[f] = rp;
    return rp;
}

VkFramebuffer framebuffer(VkRenderPass rp, VkImageView view, uint32_t w, uint32_t h)
{
    auto it = g_vk.fbs.find(view);
    if (it != g_vk.fbs.end()) return it->second;
    VkFramebufferCreateInfo fi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fi.renderPass = rp; fi.attachmentCount = 1; fi.pAttachments = &view; fi.width = w; fi.height = h; fi.layers = 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    if (g_vk.CreateFramebuffer(g_vk.dev, &fi, nullptr, &fb) != VK_SUCCESS) fb = VK_NULL_HANDLE;
    g_vk.fbs[view] = fb;
    return fb;
}

VkPipeline pipeline(VkRenderPass rp, const rsx_be_render_state& rs)
{
    const VkCullModeFlags cull = !rs.cull_enable ? VK_CULL_MODE_NONE
        : (rs.cull_face == 0x0404u || rs.cull_face == 0x0408u) ? VK_CULL_MODE_FRONT_BIT : VK_CULL_MODE_BACK_BIT;
    const VkFrontFace front = rs.front_face == 0x0901u ? VK_FRONT_FACE_COUNTER_CLOCKWISE : VK_FRONT_FACE_CLOCKWISE;
    const VkCompareOp cmp = (rs.depth_func >= 0x0200u && rs.depth_func <= 0x0206u) ? (VkCompareOp)(rs.depth_func - 0x0200u)
                                                                                 : VK_COMPARE_OP_ALWAYS;
    const bool test = rs.depth_test != 0, write = rs.depth_test && rs.depth_write;
    const uint64_t key = (uint64_t)(uintptr_t)rp << 16 ^ (uint64_t)cull << 12 ^ (uint64_t)front << 10 ^
                         (uint64_t)cmp << 4 ^ (uint64_t)test << 1 ^ (uint64_t)write;
    auto it = g_vk.pipes.find(key);
    if (it != g_vk.pipes.end()) return it->second;
    VkPipelineShaderStageCreateInfo st{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
    st.stage = VK_SHADER_STAGE_VERTEX_BIT; st.module = g_vk.vs; st.pName = "main";
    VkVertexInputBindingDescription vb{ 0, 12, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 };
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 1; vi.pVertexAttributeDescriptions = &va;
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo ras{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    ras.polygonMode = VK_POLYGON_MODE_FILL; ras.cullMode = cull; ras.frontFace = front;
    ras.depthBiasEnable = VK_TRUE; ras.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    ds.depthTestEnable = test; ds.depthWriteEnable = write; ds.depthCompareOp = cmp;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_DEPTH_BIAS };
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 3; dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gi.stageCount = 1; gi.pStages = &st; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vp; gi.pRasterizationState = &ras; gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &ds; gi.pColorBlendState = &cb; gi.pDynamicState = &dy;
    gi.layout = g_vk.layout; gi.renderPass = rp;
    VkPipeline p = VK_NULL_HANDLE;
    if (g_vk.CreateGraphicsPipelines(g_vk.dev, g_vk.cache, 1, &gi, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    rsx_vulkan_backend_pipeline_cache_built();   /* saved with the backend's */
    g_vk.pipes[key] = p;
    return p;
}

/* ---- resident meshes ------------------------------------------------------- */
struct Mesh { VkBuffer vb = VK_NULL_HANDLE, ib = VK_NULL_HANDLE; uint64_t vo = 0, io = 0; uint32_t nidx = 0; bool ok = false; };
bool arena_alloc(uint64_t n, VkBuffer* buf, uint64_t* off, uint8_t** p);
std::unordered_map<uint64_t, Mesh> g_meshes;
unsigned long long g_mesh_bytes;

const Mesh* mesh_for(const Record& r)
{
    const uint64_t key = (uint64_t)r.pos_ea << 32 | r.idx_ea;
    auto it = g_meshes.find(key);
    if (it != g_meshes.end()) return it->second.ok ? &it->second : nullptr;
    Mesh& m = g_meshes[key];
    const uint32_t type = r.pos_fmt & 0xF, size = (r.pos_fmt >> 4) & 0xF, stride = (r.pos_fmt >> 8) & 0xFF;
    if (size < 3 || !stride || (type != 5 && type != 2) || !r.nidx) return nullptr;
    uint32_t maxi = 0;
    for (uint32_t i = 0; i < r.nidx; i++) { const uint32_t x = rd16(r.idx_ea + 2 * i); if (x > maxi) maxi = x; }
    const uint32_t nv = maxi + 1;
    uint8_t* p = nullptr;
    if (!arena_alloc((uint64_t)nv * 12, &m.vb, &m.vo, &p)) return nullptr;
    float* v = (float*)p;
    for (uint32_t i = 0; i < nv; i++) {
        const uint32_t e = r.pos_ea + i * stride;
        for (int k = 0; k < 3; k++) {
            if (type == 5) v[3 * i + k] = (float)(int16_t)rd16(e + 2 * k);
            else { const uint32_t u = rd32(e + 4 * k); float f; memcpy(&f, &u, 4); v[3 * i + k] = f; }
        }
    }
    if (!arena_alloc((uint64_t)r.nidx * 2, &m.ib, &m.io, &p)) return nullptr;
    uint16_t* ix = (uint16_t*)p;
    for (uint32_t i = 0; i < r.nidx; i++) ix[i] = rd16(r.idx_ea + 2 * i);
    m.nidx = r.nidx; m.ok = true;
    g_mesh_bytes += (unsigned long long)nv * 12 + r.nidx * 2;
    return &m;
}

/* ---- compare mode (HDFURY_NATIVE=compare) -----------------------------------
 * The engine keeps drawing into the real target; native draws go into a
 * mirror image, which starts as a copy of the target at the pass's first
 * native draw. When the pass moves to another target both are copied to
 * host memory, and a few frames later (the GPU done with them) compared. */
extern "C" unsigned cellGcm_flip_request_count(void);
struct Mirror { VkImage img = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; };
std::map<VkImageView, Mirror> g_mirrors;
VkImageView g_cmp_view = VK_NULL_HANDLE;   /* the real target being compared now */
VkImage g_cmp_img = VK_NULL_HANDLE;
VkFormat g_cmp_fmt;
uint32_t g_cmp_w, g_cmp_h, g_cmp_draws;
struct Pending { void *a, *b; uint32_t w, h, draws; unsigned due; };
std::vector<Pending> g_pending;
std::chrono::steady_clock::time_point g_cmp_next;

bool has_stencil(VkFormat f) { return f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT; }

void barrier_all(VkCommandBuffer cb)
{
    VkMemoryBarrier mb{ VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    g_vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}

const Mirror* mirror_for(const rsx_vk_native_ctx* c)
{
    Mirror& m = g_mirrors[c->depth_view];
    if (m.view) return &m;
    VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = c->depth_format; ii.extent = { c->depth_w, c->depth_h, 1 };
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (g_vk.CreateImage(g_vk.dev, &ii, nullptr, &m.img) != VK_SUCCESS) return nullptr;
    VkMemoryRequirements req;
    g_vk.GetImageMemoryRequirements(g_vk.dev, m.img, &req);
    uint32_t type = ~0u;
    for (uint32_t i = 0; i < g_vk.memprops.memoryTypeCount; i++)
        if ((req.memoryTypeBits & (1u << i)) && (g_vk.memprops.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    if (type == ~0u) return nullptr;
    VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = req.size; mai.memoryTypeIndex = type;
    VkDeviceMemory mem;
    if (g_vk.AllocateMemory(g_vk.dev, &mai, nullptr, &mem) != VK_SUCCESS || g_vk.BindImageMemory(g_vk.dev, m.img, mem, 0) != VK_SUCCESS) return nullptr;
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = m.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = c->depth_format;
    vi.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
    if (g_vk.CreateImageView(g_vk.dev, &vi, nullptr, &m.view) != VK_SUCCESS) { m.view = VK_NULL_HANDLE; return nullptr; }
    VkImageMemoryBarrier ib{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; ib.image = m.img;
    ib.subresourceRange = { (VkImageAspectFlags)(VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(c->depth_format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0)), 0, 1, 0, 1 };
    g_vk.CmdPipelineBarrier(c->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    return &m;
}

/* The compared pass has ended: both images to host memory. */
void compare_end(VkCommandBuffer cb)
{
    const Mirror& m = g_mirrors[g_cmp_view];
    void *pa = nullptr, *pb = nullptr;
    VkBuffer ba, bb; VkDeviceMemory ma, mb;
    const unsigned long long bytes = (unsigned long long)g_cmp_w * g_cmp_h * 4;
    if (g_cmp_fmt == VK_FORMAT_D32_SFLOAT || g_cmp_fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) {
        if (!rsx_vk_native_host_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &ba, &ma, &pa) &&
            !rsx_vk_native_host_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &bb, &mb, &pb)) {
            barrier_all(cb);
            VkBufferImageCopy r{};
            r.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1 };
            r.imageExtent = { g_cmp_w, g_cmp_h, 1 };
            g_vk.CmdCopyImageToBuffer(cb, g_cmp_img, VK_IMAGE_LAYOUT_GENERAL, ba, 1, &r);
            g_vk.CmdCopyImageToBuffer(cb, m.img, VK_IMAGE_LAYOUT_GENERAL, bb, 1, &r);
            barrier_all(cb);
            g_pending.push_back({ pa, pb, g_cmp_w, g_cmp_h, g_cmp_draws, cellGcm_flip_request_count() + 6 });
        }
    }
    g_cmp_view = VK_NULL_HANDLE;
}

void compare_check()
{
    const unsigned flip = cellGcm_flip_request_count();
    for (size_t k = 0; k < g_pending.size();) {
        Pending& p = g_pending[k];
        if ((int)(flip - p.due) < 0) { k++; continue; }
        const float* a = (const float*)p.a; const float* b = (const float*)p.b;
        const size_t n = (size_t)p.w * p.h;
        size_t d5 = 0, d3 = 0; double mx = 0;
        for (size_t i = 0; i < n; i++) {
            const double d = std::fabs((double)a[i] - b[i]);
            if (d > 1e-5) d5++;
            if (d > 1e-3) d3++;
            if (d > mx) mx = d;
        }
        fprintf(stderr, "[native] compare %ux%u shadow map, %u native draws: max depth diff %.3g; texels off by >1e-5: %zu (%.3f%%), >1e-3: %zu\n",
                p.w, p.h, p.draws, mx, d5, 100.0 * d5 / n, d3);
        g_pending.erase(g_pending.begin() + k);   /* the buffers are leaked: diagnostic, a few a minute */
    }
}

/* ---- the draw -------------------------------------------------------------- */
std::atomic<unsigned long long> g_native_draws{0}, g_declined{0};
unsigned long long g_offered, g_armed_draws, g_not_depth_only, g_no_mesh;
void report()
{
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(10)) return;
    last = now;
    fprintf(stderr, "[native] draws offered %llu, with a record %llu: native %llu; declined: not depth-only %llu, "
            "no mesh %llu, other %llu; %zu meshes resident (%.1f MB)\n",
            g_offered, g_armed_draws, g_native_draws.load(), g_not_depth_only, g_no_mesh,
            g_declined.load() - g_not_depth_only - g_no_mesh, g_meshes.size(), g_mesh_bytes / 1048576.0);
}

/* ---- HDFURY_NATIVE_CENSUS=1: what the main scene draws ---------------------
 * Every draw into an antialiased colour target (the 1280x720 2x scene),
 * counted by its material class: vertex program (microcode hash), fragment
 * program (structure), vertex formats (0x1740 x 16), the texture units it
 * enables, and whether it carries an Edge marker (a job the native side can
 * identify). Every 10 s the commonest classes, per frame. */
extern "C" uint32_t cellGcmResolveLocated(int is_local, uint32_t offset);
extern "C" uint64_t rsx_fp_structure_key(const uint8_t* ucode, uint32_t max_bytes, uint64_t seed);
struct Klass { uint64_t vp, fp, fmt; uint32_t tex; bool edge; bool operator<(const Klass& o) const {
    return std::tie(vp, fp, fmt, tex, edge) < std::tie(o.vp, o.fp, o.fmt, o.tex, o.edge); } };
std::map<Klass, unsigned long long> g_census;
unsigned long long g_census_draws;
unsigned g_census_flip0;
void census(const rsx_engine_native_draw* d, bool edge)
{
    static const bool on = getenv("HDFURY_NATIVE_CENSUS") != nullptr || g_mode == 3;
    if (!on || d->sf->color_target == 0 || !d->sf->antialias) return;
    const rsx_dispatch* w = rsx_draw_engine_state();
    Klass k{};
    const uint32_t start = rsx_dsp_vp_start(w);
    if (start < RSX_DSP_VP_INSTR) {
        const uint8_t* vp = (const uint8_t*)(w->vp + start * 4);
        const uint32_t n = rsx_vp_program_size_instrs(vp, (RSX_DSP_VP_INSTR - start) * 16u);
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0; i < n * 4; i++) h = (h ^ w->vp[start * 4 + i]) * 1099511628211ull;
        k.vp = h;
    }
    const uint32_t fpv = rsx_dsp_reg(w, 0x08E4);
    const uint32_t ea = cellGcmResolveLocated((fpv & 3) == 1, fpv & ~3u);
    if (ea && ea < 0xF0000000u) {
        const uint8_t* p = vm_base + ea;
        const uint32_t size = rsx_fp_program_size(p, 0x8000);
        if (size) k.fp = rsx_fp_structure_key(p, size, 0);
    }
    uint64_t h = 1469598103934665603ull;
    for (int i = 0; i < 16; i++) h = (h ^ rsx_dsp_reg(w, 0x1740 + 4 * i)) * 1099511628211ull;
    k.fmt = h;
    for (int i = 0; i < 16; i++) if (rsx_dsp_reg(w, 0x1A0C + 32 * i) >> 31) k.tex |= 1u << i;
    k.edge = edge;
    g_census[k]++;
    g_census_draws++;
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(10)) return;
    last = now;
    const unsigned flips = cellGcm_flip_request_count() - g_census_flip0;
    g_census_flip0 += flips;
    std::vector<std::pair<unsigned long long, Klass>> v;
    std::map<uint64_t, int> vps, fps;
    for (auto& [kk, n] : g_census) { v.push_back({ n, kk }); vps[kk.vp]++; fps[kk.fp]++; }
    std::sort(v.rbegin(), v.rend(), [](auto& a, auto& b) { return a.first < b.first; });
    fprintf(stderr, "[census] main scene: %.0f draws/frame in %zu classes (%zu vertex programs, %zu fragment programs)\n",
            flips ? (double)g_census_draws / flips : 0.0, v.size(), vps.size(), fps.size());
    unsigned long long cum = 0;
    for (size_t i = 0; i < v.size() && i < 16; i++) {
        cum += v[i].first;
        fprintf(stderr, "[census]   %5.1f/frame (%3.0f%% cum) vp %016llx fp %016llx fmt %016llx tex %04x %s\n",
                flips ? (double)v[i].first / flips : 0.0, 100.0 * cum / g_census_draws,
                (unsigned long long)v[i].second.vp, (unsigned long long)v[i].second.fp,
                (unsigned long long)v[i].second.fmt, v[i].second.tex, v[i].second.edge ? "edge" : "-");
    }
    g_census.clear(); g_census_draws = 0;
}

/* ---- materials (HDFURY_NATIVE=materials): translation coverage --------------
 * The native material system's first piece. A material is identified at
 * submission (the material table at R+0xC4 and index at R+0xCC the Edge
 * builder sees) and per pass by its targets. On first sight its program pair
 * is generated by the engine's translator (rsx_draw_engine_translate: the
 * same decompile-and-rewrite as an engine pipeline, nothing created) and
 * compiled to SPIR-V; every 200th draw it is re-translated and the engine's
 * identity for the state compared, to catch a material whose class changes
 * under the same identity. Nothing is drawn natively yet. */
/* ---- native pipelines -------------------------------------------------------
 * In the translator's binding layout (set 0): the two constant buffers, the
 * textures from binding 16, the samplers from 48 -- as an array, or one
 * binding per unit when the program declares cube or volume textures one by
 * one. A render pass per (colour format, targets, depth format), loading and
 * storing in place (GENERAL), so it draws into the engine's own targets. */
struct NPipe {
    VkPipeline pipe = VK_NULL_HANDLE; VkPipelineLayout layout = VK_NULL_HANDLE; bool split = false;
    uint32_t cube = 0;      /* TextureCube units (the backend's rule: these need the split layout) */
    int term_s = -1;        /* the light term's input location (binding 1), -1 if the program has none */
    bool dbounds = false;   /* depth bounds is a dynamic state of this pipeline */
    bool gpu_term = false;  /* the light term computed in the vertex shader (binding 1: Edge's records) */
};
struct NVk {
    bool ready = false;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
    PFN_vkDestroyShaderModule DestroyShaderModule;
    PFN_vkDestroyPipeline DestroyPipeline;
    PFN_vkCreateDescriptorPool CreateDescriptorPool;
    PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
    PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
    PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
    PFN_vkCmdSetStencilReference CmdSetStencilReference;
    PFN_vkCmdSetBlendConstants CmdSetBlendConstants;
    PFN_vkCmdSetDepthBounds CmdSetDepthBounds;
    PFN_vkCmdBeginQuery CmdBeginQuery;
    PFN_vkCmdEndQuery CmdEndQuery;
    PFN_vkCmdDraw CmdDraw;
    PFN_vkFreeDescriptorSets FreeDescriptorSets;
    PFN_vkDestroyFramebuffer DestroyFramebuffer;
    VkDescriptorSetLayout set_array = VK_NULL_HANDLE, set_split = VK_NULL_HANDLE;
    VkPipelineLayout pl_array = VK_NULL_HANDLE, pl_split = VK_NULL_HANDLE;
    std::map<std::tuple<int, uint32_t, int>, VkRenderPass> passes;   /* colour format, targets, depth format */
} g_nvk_live;
thread_local NVk* t_nvk = &g_nvk_live;
#define g_nvk (*t_nvk)
unsigned long long g_np_built, g_np_failed;

bool nvk_init(const rsx_vk_native_ctx* c)
{
    if (g_nvk.ready) return true;
    if (!vk_init(c)) return false;
    auto gdpa = (PFN_vkGetDeviceProcAddr)c->get_instance_proc(c->instance, "vkGetDeviceProcAddr");
    g_nvk.CreateDescriptorSetLayout = (PFN_vkCreateDescriptorSetLayout)gdpa(c->device, "vkCreateDescriptorSetLayout");
    g_nvk.DestroyShaderModule = (PFN_vkDestroyShaderModule)gdpa(c->device, "vkDestroyShaderModule");
    g_nvk.DestroyPipeline = (PFN_vkDestroyPipeline)gdpa(c->device, "vkDestroyPipeline");
    if (!g_nvk.CreateDescriptorSetLayout || !g_nvk.DestroyShaderModule) return false;
#define NLOAD(n) g_nvk.n = (PFN_vk##n)gdpa(c->device, "vk" #n); if (!g_nvk.n) return false;
    NLOAD(CreateDescriptorPool) NLOAD(AllocateDescriptorSets) NLOAD(UpdateDescriptorSets) NLOAD(CmdBindDescriptorSets)
    NLOAD(CmdSetStencilReference) NLOAD(CmdSetBlendConstants) NLOAD(CmdSetDepthBounds) NLOAD(CmdBeginQuery) NLOAD(CmdEndQuery) NLOAD(FreeDescriptorSets) NLOAD(DestroyFramebuffer) NLOAD(CmdDraw)
#undef NLOAD
    /* the constant buffers are dynamic: one set serves every draw with the same
     * textures, each draw's constants at their own ring offsets */
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    {   /* textures as an array */
        VkDescriptorSetLayoutBinding b[5] = {
            { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, nullptr },
            { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, nullptr },
            { 16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr },
            { 48, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr },
            { 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr } };   /* the light block */
        VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        li.bindingCount = 5; li.pBindings = b;
        if (g_nvk.CreateDescriptorSetLayout(g_vk.dev, &li, nullptr, &g_nvk.set_array) != VK_SUCCESS) return false;
    }
    {   /* a binding per texture unit */
        VkDescriptorSetLayoutBinding b[4 + 16];
        b[0] = { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, nullptr };
        b[1] = { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, both, nullptr };
        b[2] = { 48, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
        b[3] = { 2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_VERTEX_BIT, nullptr };   /* the light block */
        for (uint32_t u = 0; u < 16; u++) b[4 + u] = { 16 + u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
        VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        li.bindingCount = 4 + 16; li.pBindings = b;
        if (g_nvk.CreateDescriptorSetLayout(g_vk.dev, &li, nullptr, &g_nvk.set_split) != VK_SUCCESS) return false;
    }
    VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &g_nvk.set_array;
    if (g_vk.CreatePipelineLayout(g_vk.dev, &pli, nullptr, &g_nvk.pl_array) != VK_SUCCESS) return false;
    pli.pSetLayouts = &g_nvk.set_split;
    if (g_vk.CreatePipelineLayout(g_vk.dev, &pli, nullptr, &g_nvk.pl_split) != VK_SUCCESS) return false;
    g_nvk.ready = true;
    return true;
}

VkRenderPass scene_pass(VkFormat cf, uint32_t n, VkFormat df)
{
    const auto key = std::make_tuple((int)cf, n, (int)df);
    auto it = g_nvk.passes.find(key);
    if (it != g_nvk.passes.end()) return it->second;
    VkAttachmentDescription a[5]{};
    VkAttachmentReference cr[4];
    for (uint32_t i = 0; i <= n; i++) {
        a[i].format = i < n ? cf : df; a[i].samples = VK_SAMPLE_COUNT_1_BIT;
        a[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD; a[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        a[i].initialLayout = a[i].finalLayout = VK_IMAGE_LAYOUT_GENERAL;
        if (i < n) cr[i] = { i, VK_IMAGE_LAYOUT_GENERAL };
    }
    VkAttachmentReference dr{ n, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = n; sp.pColorAttachments = cr; sp.pDepthStencilAttachment = &dr;
    VkRenderPassCreateInfo rpi{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpi.attachmentCount = n + 1; rpi.pAttachments = a; rpi.subpassCount = 1; rpi.pSubpasses = &sp;
    VkRenderPass rp = VK_NULL_HANDLE;
    if (g_vk.CreateRenderPass(g_vk.dev, &rpi, nullptr, &rp) != VK_SUCCESS) rp = VK_NULL_HANDLE;
    g_nvk.passes[key] = rp;
    return rp;
}

VkShaderModule module_from(const char* hlsl, int stage)
{
    /* HDFURY_NATIVE_SHADERS=<file> (diagnostic): the shaders the native
     * renderer builds, by a hash of their text (FNV-1a 64) */
    static FILE* shaders_log = [] { const char* e = getenv("HDFURY_NATIVE_SHADERS"); return e && *e ? fopen(e, "w") : nullptr; }();
    if (shaders_log) {
        uint64_t h = 0xcbf29ce484222325ull;
        for (const char* c = hlsl; *c; c++) { h ^= (uint8_t)*c; h *= 0x100000001b3ull; }
        fprintf(shaders_log, "%d %016llx\n", stage, (unsigned long long)h);
        fflush(shaders_log);
    }
    if (t_vk != &g_vk_live) {
        /* describing for the shader catalogue: the code is never run, and
         * the list keeps the HLSL; it is compiled when the list is built (on
         * its worker threads, through the SPIR-V cache). A stand-in, unique
         * to the text, that the recorder maps back to it. */
        uint64_t h = 0xcbf29ce484222325ull;
        for (const char* c = hlsl; *c; c++) { h ^= (uint8_t)*c; h *= 0x100000001b3ull; }
        const uint32_t code[4] = { 0x07230203u, (uint32_t)h, (uint32_t)(h >> 32), (uint32_t)stage };
        rsx_vkpl_note_hlsl(hlsl, stage, code, 4);
        VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        smi.codeSize = sizeof code;
        smi.pCode = code;
        VkShaderModule m = VK_NULL_HANDLE;
        if (g_vk.CreateShaderModule(g_vk.dev, &smi, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
        return m;
    }
    static thread_local std::vector<uint32_t> spv(1u << 18);
    uint32_t n = 0;
    char log[256] = "";
    const uint64_t t0 = clk_ns();
    const int rc = rsx_hlsl_to_spirv(hlsl, stage, spv.data(), (uint32_t)spv.size(), &n, log, sizeof log);
    g_c_spv.add(clk_ns() - t0);
    if (rc != 0) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smi.codeSize = n * 4; smi.pCode = spv.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (g_vk.CreateShaderModule(g_vk.dev, &smi, nullptr, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
    return m;
}

/* Edge's per-vertex point-light term in the vertex shader (the formula of
 * game/edge_inventory.cpp's hdfury_edge_light, reconstructed from the job
 * module), encoded as the CPU encodes it -- shared exponent, rgb in bytes,
 * a = exponent + 2, ff ff ff 00 when unlit -- and read as the program reads
 * its attribute (unsigned bytes / 255). The light block is binding 2. */
const char* kEdgeTermHLSL =
    "[[vk::binding(2, 0)]] cbuffer EdgeL { float4 el_m[3]; float4 el_info; float4 el_l[128]; };\n"
    "float4 edge_term(float4 P0, float4 N0) {\n"
    "    float3 P = P0.xyz, N = N0.xyz;\n"
    "    if (el_info.x != 0.0) {\n"
    "        float3 o, n;\n"
    "        [unroll] for (int r = 0; r < 3; r++) {\n"
    "            o[r] = el_m[r].x * P.x + el_m[r].y * P.y + el_m[r].z * P.z + el_m[r].w;\n"
    "            n[r] = el_m[r].x * N.x + el_m[r].y * N.y + el_m[r].z * N.z;\n"
    "        }\n"
    "        float l2 = n.x * n.x + n.y * n.y + n.z * n.z;\n"
    "        float k = l2 > 0.0 ? 1.0 / sqrt(l2) : 0.0;\n"
    "        P = o; N = n * k;\n"
    "    }\n"
    "    float3 acc = float3(0.0, 0.0, 0.0);\n"
    "    int nl = (int)el_info.y;\n"
    "    for (int i = 0; i < nl; i++) {\n"
    "        float4 L = el_l[2 * i], C = el_l[2 * i + 1];\n"
    "        float dx = L.x - P.x, dy = L.y - P.y, dz = L.z - P.z;\n"
    "        float d2 = dx * dx + dy * dy + dz * dz;\n"
    "        if (!(d2 > 0.0)) continue;\n"
    "        float d = sqrt(d2);\n"
    "        float att = 1.0 - C.w * d;\n"
    "        if (att <= 0.0) continue;\n"
    "        float ndl;\n"
    "        if (L.w == 1.0) {\n"
    "            ndl = (N.x * dx + N.y * dy + N.z * dz) / d;\n"
    "        } else {\n"
    "            float dw = L.w - 1.0, w2 = dw * dw;\n"
    "            float sx = dx * dx, sy = dy * dy, sz = dz * dz;\n"
    "            ndl = N.x * dx / sqrt(sx + sy + sz) + N.y * dy / sqrt(sy + sz + w2) + N.z * dz / sqrt(sz + w2 + sx);\n"
    "            att = pow(att, L.w);\n"
    "        }\n"
    "        if (ndl <= 0.0) continue;\n"
    "        acc += C.xyz * (ndl * att);\n"
    "    }\n"
    "    float m = max(acc.x, max(acc.y, acc.z));\n"
    "    if (!(m > 1e-10)) return float4(1.0, 1.0, 1.0, 0.0);\n"
    "    uint e = (asuint(m) >> 23) & 0xFFu;\n"
    "    float s = asfloat((261u - e) << 23);\n"   /* 256 * 2^(126 - e), exactly */
    "    float3 v = acc * s + 0.5;\n"
    "    float3 b = float3(v.x >= 255.0 ? 255.0 : (v.x <= 0.0 ? 0.0 : floor(v.x)),\n"
    "                      v.y >= 255.0 ? 255.0 : (v.y <= 0.0 ? 0.0 : floor(v.y)),\n"
    "                      v.z >= 255.0 ? 255.0 : (v.z <= 0.0 ? 0.0 : floor(v.z)));\n"
    "    return float4(b, (float)min(e + 2u, 255u)) / 255.0;\n"
    "}\n";

/* The translated vertex program with its light-term attribute T computed:
 * two inputs appended (Edge's position and normal: the next locations), and
 * `v[T]=input.aT;` reading edge_term instead. Empty if the program does not
 * read it that way. */
std::string with_edge_term(const char* vs, uint32_t T)
{
    std::string s(vs);
    const size_t a = s.find("struct VSInput {\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find("};\n", a);
    if (b == std::string::npos) return {};
    s.insert(b, "    float4 e_p:EDGEP;\n    float4 e_n:EDGEN;\n");
    const std::string from = "v[" + std::to_string(T) + "]=input.a" + std::to_string(T) + ";";
    const size_t p = s.find(from);
    if (p == std::string::npos) return {};
    s.replace(p, from.size(), "v[" + std::to_string(T) + "]=edge_term(input.e_p, input.e_n);");
    const size_t mp = s.find("VSOutput main(");
    if (mp == std::string::npos) return {};
    s.insert(mp, kEdgeTermHLSL);
    return s;
}

/* A native pipeline for a translated material (triangle lists, the engine's
 * float4 vertex layout: attribute s at s * 16). */
NPipe build_pipeline(const rsx_engine_translation& t, uint32_t term_attr, bool gpu)
{
    NPipe np;
    rsx_vk_native_pstate S;
    if (rsx_vk_native_pipeline_state(&t.rs, t.rt_fmt, t.rt_count, &S) != 0) return np;
    VkRenderPass rp = scene_pass(S.color_format, S.rt_count, S.depth_format);
    if (!rp || t.layout.count > 16 || !t.layout.stride) return np;
    std::string vsrc;
    if (gpu && term_attr < 16 && t.layout.slot_by_attr[term_attr] >= 0) vsrc = with_edge_term(t.vs_hlsl, term_attr);
    np.gpu_term = !vsrc.empty();
    VkShaderModule vs = module_from(np.gpu_term ? vsrc.c_str() : t.vs_hlsl, RSX_SHADER_STAGE_VERTEX), fs = module_from(t.ps_hlsl, RSX_SHADER_STAGE_FRAGMENT);
    if (!vs || !fs) {
        if (vs) g_nvk.DestroyShaderModule(g_vk.dev, vs, nullptr);
        if (fs) g_nvk.DestroyShaderModule(g_vk.dev, fs, nullptr);
        return np;
    }
    /* HDFURY_PIPELINE_DUMP=<file> (diagnostic): each pipeline's shaders are
     * written there before the driver builds it, replacing the last; after a
     * crash in the driver's compiler it holds the one that did it. */
    static const char* dump = getenv("HDFURY_PIPELINE_DUMP");
    if (dump && *dump) {
        if (FILE* f = fopen(dump, "w")) {
            fprintf(f, "// gpu_term %d, term_attr %u%s// ---- vertex ----%s%s%s// ---- fragment ----%s%s%s",
                    (int)np.gpu_term, term_attr, "\n", "\n", np.gpu_term ? vsrc.c_str() : t.vs_hlsl, "\n", "\n", t.ps_hlsl, "\n");
            fclose(f);
        }
    }
    np.split = strstr(t.ps_hlsl, "rsx_tex[16]") == nullptr && strstr(t.ps_hlsl, "rsx_tex[") == nullptr;
    np.layout = np.split ? g_nvk.pl_split : g_nvk.pl_array;
    for (uint32_t u = 0; u < 16; u++) {
        char decl[40];
        snprintf(decl, sizeof decl, "TextureCube rsx_tex%u ", u);
        if (strstr(t.ps_hlsl, decl)) np.cube |= 1u << u;
    }
    for (uint32_t i = 0; i < S.ndyn; i++) if (S.dyn[i] == VK_DYNAMIC_STATE_DEPTH_BOUNDS) np.dbounds = true;
    np.term_s = term_attr < 16 ? t.layout.slot_by_attr[term_attr] : -1;
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    /* binding 0: the resident mesh; binding 1: the light term, per draw */
    /* (with the term in the shader: binding 1 is Edge's decoded records, read
     * at the two locations after the program's own; the term attribute itself
     * reads the mesh, where it is zero, and is ignored) */
    VkVertexInputBindingDescription vb[2] = { { 0, t.layout.stride, VK_VERTEX_INPUT_RATE_VERTEX },
                                              { 1, np.gpu_term ? 32u : 4u, VK_VERTEX_INPUT_RATE_VERTEX } };
    VkVertexInputAttributeDescription va[18];
    uint32_t nva = 0;
    for (uint32_t s = 0; s < t.layout.count; s++)
        va[nva++] = (int)s == np.term_s && !np.gpu_term ? VkVertexInputAttributeDescription{ s, 1, VK_FORMAT_R8G8B8A8_UNORM, 0 }
                                                       : VkVertexInputAttributeDescription{ s, 0, VK_FORMAT_R32G32B32A32_SFLOAT, s * 16u };
    if (np.gpu_term) {
        va[nva++] = { (uint32_t)t.layout.count, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 0 };
        va[nva++] = { (uint32_t)t.layout.count + 1u, 1, VK_FORMAT_R32G32B32A32_SFLOAT, 16 };
    }
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = np.term_s >= 0 ? 2 : 1; vi.pVertexBindingDescriptions = vb;
    vi.vertexAttributeDescriptionCount = nva; vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = S.rt_count; cb.pAttachments = S.cba;
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = S.ndyn; dy.pDynamicStates = S.dyn;
    VkGraphicsPipelineCreateInfo gi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gi.stageCount = 2; gi.pStages = st; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia;
    gi.pViewportState = &vps; gi.pRasterizationState = &S.ras; gi.pMultisampleState = &ms;
    gi.pDepthStencilState = &S.ds; gi.pColorBlendState = &cb; gi.pDynamicState = &dy;
    gi.layout = np.layout; gi.renderPass = rp;
    { const uint64_t t0 = clk_ns();
      if (g_vk.CreateGraphicsPipelines(g_vk.dev, g_vk.cache, 1, &gi, nullptr, &np.pipe) != VK_SUCCESS) np.pipe = VK_NULL_HANDLE;
      rsx_vulkan_backend_pipeline_cache_built();   /* saved with the backend's */
      g_c_pipe.add(clk_ns() - t0); }
    g_nvk.DestroyShaderModule(g_vk.dev, vs, nullptr);
    g_nvk.DestroyShaderModule(g_vk.dev, fs, nullptr);
    return np;
}

/* The materials' pipelines by what they are made of. Each material, in each of
 * its passes, asks for its own, and most ask for one that is there: of the
 * 1,400 to 2,200 a cold race used to make, over 80% were copies, each its
 * modules and the driver's time again, many in one frame as scenery comes
 * into view. new_track lets go of them. */
std::unordered_map<uint64_t, NPipe> g_shared_pipes;
unsigned long long g_np_shared;
NPipe shared_pipeline(const rsx_engine_translation& t, uint32_t term_attr, bool gpu)
{
    rsx_vk_native_pstate S;
    memset(&S, 0, sizeof S);
    if (rsx_vk_native_pipeline_state(&t.rs, t.rt_fmt, t.rt_count, &S) != 0) return NPipe{};
    uint64_t h = 1469598103934665603ull;
    auto words = [&](const void* p, size_t n) {
        const uint8_t* b = (const uint8_t*)p;
        for (; n >= 8; n -= 8, b += 8) { uint64_t w; memcpy(&w, b, 8); h = (h ^ w) * 0x9E3779B97F4A7C15ull; h ^= h >> 32; }
        uint64_t w = n;
        memcpy(&w, b, n);
        h = (h ^ w ^ (uint64_t)n << 56) * 0x9E3779B97F4A7C15ull; h ^= h >> 32;
    };
    words(t.vs_hlsl, strlen(t.vs_hlsl));
    words(t.ps_hlsl, strlen(t.ps_hlsl));
    words(&S, sizeof S);
    const uint32_t rest[4] = { t.layout.mask, t.layout.stride, term_attr, gpu ? 1u : 0u };
    words(rest, sizeof rest);
    if (const auto it = g_shared_pipes.find(h); it != g_shared_pipes.end()) { g_np_shared++; return it->second; }
    const NPipe np = build_pipeline(t, term_attr, gpu);
    if (np.pipe) { g_shared_pipes.emplace(h, np); g_np_built++; }
    return np;
}

/* The active vertex program's identity, recomputed only after the game has
 * written program words (the method observer flags it). */

uint64_t g_vp_hash;
uint64_t vp_hash(const rsx_dispatch* w);
uint64_t active_vp()
{
    if (g_ns_st) {   /* the native state's: recomputed when it says its program may have changed */
        static uint64_t gen = ~0ull, h;
        const uint64_t g = hdfury_rcs_state_gen(0);
        if (g != gen) { gen = g; h = vp_hash(g_ns_st); }
        return h;
    }
    if (!g_vp_dirty) return g_vp_hash;
    g_vp_dirty = false;
    return g_vp_hash = vp_hash(rsx_draw_engine_state());
}
uint64_t vp_hash(const rsx_dispatch* w)
{
    const uint32_t start = rsx_dsp_vp_start(w);
    uint64_t h = 1469598103934665603ull ^ start;
    if (start < RSX_DSP_VP_INSTR) {
        const uint32_t n = rsx_vp_program_size_instrs((const uint8_t*)(w->vp + start * 4), (RSX_DSP_VP_INSTR - start) * 16u);
        for (uint32_t i = 0; i < n * 4; i++) h = (h ^ w->vp[start * 4 + i]) * 1099511628211ull;
    }
    return h;
}

bool stale_check_on() { static const bool on = [] { const char* e = getenv("HDFURY_STALE_CHECK"); return e && *e == '1'; }(); return on; }
/* The fragment program bound now, by structure (its constants are patched per draw). */
extern "C" uint32_t rsx_fp_program_size(const uint8_t* ucode, uint32_t max_bytes);
extern "C" uint64_t rsx_fp_structure_key(const uint8_t* ucode, uint32_t max_bytes, uint64_t seed);
uint64_t active_fp()
{
    const uint32_t pr = rsx_dsp_reg(st(), 0x08E4), ea = cellGcmResolveLocated((pr & 3u) == 1u, pr & ~3u);
    if (!ea || ea >= 0xF0000000u) return 0;
    const uint32_t n = rsx_fp_program_size(vm_base + ea, 0x8000);
    return n ? rsx_fp_structure_key(vm_base + ea, n, 0) : 0;
}
unsigned long long g_fp_checks, g_fp_stale, g_vp_torn, g_vp_known;
/* HDFURY_STALE_CHECK: the vertex program about to be translated, against the
 * one its material's technique has. */
extern "C" uint32_t hdfury_resolve_technique(uint32_t id);
void vp_check(uint32_t res)
{
    const uint32_t T = hdfury_resolve_technique(res);
    if (!T) return;
    const uint32_t E = rd32(T + 0x10), V = E + rd16(E + 0x16), n = rd16(V), code = V + rd16(V + 0x12);
    if (rd32(E) >> 8 != 0x53484Fu || !n || n > 512) return;
    const rsx_dispatch* w = rsx_draw_engine_state();
    const uint32_t start = rsx_dsp_vp_start(w);
    uint32_t bad = 0, first = 0;
    for (uint32_t i = 0; i < n && start + i < RSX_DSP_VP_INSTR; i++)
        for (uint32_t k = 0; k < 4; k++)
            if (w->vp[4 * (start + i) + k] != rd32(code + 16 * i + 4 * k)) { if (!bad++) first = i; break; }
    g_vp_known++;
    if (!bad) return;
    g_vp_torn++;
    static int logs;
    if (logs++ < 40) fprintf(stderr, "[stale] vertex program: technique %08X's has %u instructions at %u, %u differ (first %u); the state's start %u\n",
                             T, n, rd16(V + 2), bad, first, start);
}

struct Variant { uint64_t vp, rs; NPipe np; uint32_t tex_used; rsx_vertex_layout_plan layout; uint32_t term, tech; uint64_t fp; mutable unsigned checked; };
struct WMesh;
const WMesh* world_mesh(const Record& r, const rsx_vertex_layout_plan& layout);
void resolve_textures(uint32_t tex_used);
struct Mat { uint64_t engine_key = 0, rs_hash = 0, layout = 0, vp = 0, fp = 0; uint32_t tex = 0; bool ok = false; unsigned long long uses = 0;
             std::vector<Variant> variants; };
unsigned long long g_var_hits, g_var_misses;
std::unordered_map<uint64_t, Mat> g_mats;
unsigned long long g_mat_ok, g_mat_fail_tr, g_mat_fail_spv, g_mat_rechecks, g_mat_changed;
unsigned long long g_chg_layout, g_chg_rs, g_chg_vp, g_chg_fp, g_chg_tex, g_chg_other;
/* the parts of a draw's class, to tell what changed under an identity */
void class_parts(const rsx_engine_translation& t, Mat& m)
{
    m.rs_hash = rsx_draw_engine_hash_render_state(&t.rs, 1469598103934665603ull);
    m.layout = (uint64_t)t.layout.mask << 32 | t.layout.stride;
    const rsx_dispatch* w = rsx_draw_engine_state();
    const uint32_t start = rsx_dsp_vp_start(w);
    uint64_t h = 1469598103934665603ull;
    if (start < RSX_DSP_VP_INSTR)
        for (uint32_t i = 0; i < 64 && start * 4 + i < RSX_DSP_VP_WORDS; i++) h = (h ^ w->vp[start * 4 + i]) * 1099511628211ull;
    m.vp = h;
    const uint32_t fpv = rsx_dsp_reg(w, 0x08E4);
    const uint32_t ea = cellGcmResolveLocated((fpv & 3) == 1, fpv & ~3u);
    m.fp = 0;
    if (ea && ea < 0xF0000000u) {
        const uint32_t size = rsx_fp_program_size(vm_base + ea, 0x8000);
        if (size) m.fp = rsx_fp_structure_key(vm_base + ea, size, 0);
    }
    m.tex = 0;
    for (int i = 0; i < 16; i++) m.tex = m.tex * 31u + rsx_dsp_reg(w, 0x1A04 + 32 * i);   /* formats */
}
std::map<uint64_t, int> g_mat_engine_keys;

/* The draw's material variant (its native pipeline, built on first use), or
 * nullptr. In materials mode, also the texture and mesh coverage counts. */
/* HDFURY_PASS_TARGETS=<file> (diagnostic): for each new world variant, the
 * technique's family and pass words and the pass's targets (colour format,
 * targets, antialiasing grid, depth format), counted -- the shader
 * catalogue's pass table (docs/RENDERER.md). Written every 5 s. */
extern "C" uint32_t hdfury_resolve_technique(uint32_t id);
void pass_targets_dump(const Record& r, const rsx_dsp_surface& sf, const rsx_engine_translation& t, bool gpu)
{
    static FILE* f = [] { const char* e = getenv("HDFURY_PASS_TARGETS"); return e && *e ? fopen(e, "w") : nullptr; }();
    if (!f) return;
    const uint32_t T = hdfury_resolve_technique(r.res);
    const uint32_t fam = T ? rd32(T) : 0, pass = T ? rd32(T + 4) : 0;
    char key[2048];
    int n = snprintf(key, sizeof key, "%08x\t%08x\t%u\t%u\t%u\t%ux%u\t%u\t%u\t%u", fam, pass, sf.color_format, sf.color_target,
                     (unsigned)t.rt_count, sf.aa_sx, sf.aa_sy, sf.depth_format, (unsigned)t.rt_fmt, (unsigned)t.layout.mask);
    /* the material's own render state words, and the decoded render state */
    const uint32_t mat = rd32(r.mat_table + 4 * r.mat_index);
    n += snprintf(key + n, sizeof key - n, "\tmat %08x %08x %08x %08x\t1fec %08x\trs", rd32(mat + 0x10), rd32(mat + 0x14), rd32(mat + 0x18), rd32(mat + 0x1C),
                  rsx_dsp_reg(st(), 0x1FEC));
    const uint32_t* w = (const uint32_t*)&t.rs;
    for (size_t i = 0; i < sizeof t.rs / 4 && n < (int)sizeof key - 40; i++) n += snprintf(key + n, sizeof key - n, " %x", w[i]);
    /* the pass's own textures: units a binding leaves to the pass (0xFFFF), as they are now */
    if (T) {
        const uint32_t list = rd32(T + 0x28), nv = rd32(T + 8), nf = rd32(T + 0xC);
        n += snprintf(key + n, sizeof key - n, "\tpass");
        for (uint32_t i = nv; i < nv + nf && i < 64 && n < (int)sizeof key - 80; i++) {
            const uint32_t a = rd16(list + 4 * i), b = rd16(list + 4 * i + 2);
            if (!(b & 0x8000u) || (b & 0x7FFFu) >= 16) continue;
            const uint32_t u = b & 0x7FFFu;
            n += snprintf(key + n, sizeof key - n, " %04x:%u:%08x:%08x", a, u, rsx_dsp_reg(st(), 0x1A04 + 32 * u),
                          rsx_dsp_reg(st(), 0x1A08 + 32 * u));
        }
    }
    if (!T) {   /* no technique known (an Edge job's draw): every unit */
        n += snprintf(key + n, sizeof key - n, "\tunits");
        for (uint32_t u = 0; u < 8 && n < (int)sizeof key - 80; u++)
            n += snprintf(key + n, sizeof key - n, " %u:%08x:%08x:%08x:%08x", u, rsx_dsp_reg(st(), 0x1A04 + 32 * u), rsx_dsp_reg(st(), 0x1A08 + 32 * u),
                          rsx_dsp_reg(st(), 0x1A10 + 32 * u), rsx_dsp_reg(st(), 0x1A14 + 32 * u));
    }
    auto text_hash = [](const char* s) { uint64_t h = 0xcbf29ce484222325ull; for (; s && *s; s++) { h ^= (uint8_t)*s; h *= 0x100000001b3ull; } return h; };
    n += snprintf(key + n, sizeof key - n, "\tvs %016llx ps %016llx", (unsigned long long)text_hash(t.vs_hlsl), (unsigned long long)text_hash(t.ps_hlsl));
    if (const char* dir = getenv("HDFURY_PASS_HLSL"); dir && *dir) {   /* the fragment program, by its hash */
        char path[512];
        snprintf(path, sizeof path, "%s/%016llx.hlsl", dir, (unsigned long long)text_hash(t.ps_hlsl));
        if (FILE* h = fopen(path, "wb")) { fputs(t.ps_hlsl, h); fclose(h); }
    }
    /* which material: its file, the model's material table and its place in it */
    const uint32_t path = rd32(mat + 4);
    n += snprintf(key + n, sizeof key - n, "\tmaterial %.120s %08x %u %d", path && path < 0xF0000000u ? (const char*)vm_base + path : "?", r.mat_table, r.mat_index, gpu ? 1 : 0);
    static std::map<std::string, uint64_t> seen;
    static uint64_t next = 0;
    seen[key]++;
    const uint64_t now = clk_ns() / 1000000;
    if (now < next) return;
    next = now + 5000;
    std::rewind(f);
    for (const auto& [k, n] : seen) fprintf(f, "%s\t%llu\n", k.c_str(), (unsigned long long)n);
    fflush(f);
}

const Variant* material(const rsx_engine_native_draw* d, const Record& r)
{
    const rsx_dsp_surface& sf = *d->sf;
    if (sf.color_target == 0) return nullptr;
    const bool count = g_mode == 4;
    const uint64_t pass = (uint64_t)(sf.color_offset[0] | sf.color_location[0] << 31) << 32 |
                          (sf.zeta_offset | sf.zeta_location << 31);
    const uint64_t id = (((uint64_t)r.mat_table << 32 | r.mat_index) * 0x9E3779B97F4A7C15ull ^ pass) * 31u ^ r.variant;
    Mat& m = g_mats[id];
    m.uses++;
    /* the per-draw check: the active vertex program and the render state */
    const uint64_t vp = active_vp(), rs = rsx_draw_engine_hash_render_state(d->rs, 1469598103934665603ull);
    /* the term in the shader: world draws whose job brought its inputs */
    const bool gpu = (g_mode == 5 || g_mode == 6) && gpu_term_on() && r.lit && r.term_slot < 16;
    const uint32_t tkey = r.term_slot | (gpu ? 0x100u : 0u);
    /* its technique: two may share a vertex program and state */
    const uint32_t tech = hdfury_resolve_technique(r.res);
    for (const Variant& v : m.variants)
        if (v.vp == vp && v.rs == rs && v.term == tkey && v.tech == tech) {
            g_var_hits++;
            if (stale_check_on()) {
                const unsigned fr = cellGcm_flip_request_count();
                if (fr - v.checked > 300) {
                    v.checked = fr; g_fp_checks++;
                    if (active_fp() != v.fp) {
                        g_fp_stale++;
                        static int logs;
                        if (logs++ < 20) fprintf(stderr, "[stale] material %08X:%u: another fragment program than its pipeline's\n", r.mat_table, r.mat_index);
                    }
                }
            }
            if (count) { resolve_textures(v.tex_used); world_mesh(r, v.layout); }
            return v.np.pipe ? &v : nullptr;
        }
    g_var_misses++;
    if (!g_nvk.ready) {
        rsx_vk_native_ctx c;
        if (rsx_vk_native_begin(d->depth_handle, &c) != 0 || !nvk_init(&c)) return nullptr;
    }
    rsx_engine_translation t;
    hdfury_rcs_sync();   /* the engine translates from the walker's registers */
    { const uint64_t t0 = clk_ns();
      const int tr = rsx_draw_engine_translate(&t);
      g_c_tr.add(clk_ns() - t0);
      if (tr != 0) { g_mat_fail_tr++; return nullptr; } }
    g_mat_engine_keys[t.key]++;
    pass_targets_dump(r, sf, t, gpu);
    Variant v{ vp, rs, shared_pipeline(t, r.term_slot, gpu), t.tex_used, t.layout, tkey, tech, stale_check_on() ? active_fp() : 0, 0 };
    if (stale_check_on()) vp_check(r.res);
    if (count) { world_mesh(r, t.layout); resolve_textures(t.tex_used); }
    if (v.np.pipe) { m.ok = true; g_mat_ok++; } else g_np_failed++;
    m.variants.push_back(v);
    return m.variants.back().np.pipe ? &m.variants.back() : nullptr;
}

/* ---- native textures ---------------------------------------------------------
 * A texture the scene samples is data the game loaded (decoded here once, by
 * identity) or one of the engine's render targets (surface-backed: left to
 * the engine for now). Decoding uses the texture library the engine uses
 * (rsx_texture_mip_chain / rsx_texture_decode: block-compressed levels pass
 * through as they are); the images come from the backend's texture_create /
 * _upload, so native draws bind them like engine textures. Volumes are not
 * handled yet. */
struct TexKey {
    uint32_t location, offset, format, wh, levels, pitch, cube, remap;
    bool operator<(const TexKey& o) const {
        return std::tie(location, offset, format, wh, levels, pitch, cube, remap) <
               std::tie(o.location, o.offset, o.format, o.wh, o.levels, o.pitch, o.cube, o.remap); }
};
struct NTex { uint32_t handle = 0; bool ok = false; uint32_t ea = 0, len = 0; uint64_t epoch = 0, hash = 0; unsigned checked = 0; };
std::map<TexKey, NTex> g_ntex;
unsigned long long g_ntex_bytes, g_ntex_fail, g_ntex_volume;
std::vector<uint8_t> g_staging;

/* The native texture for unit u (handle; 0 if it cannot be made), or -1 if it
 * is surface-backed. */
uint64_t g_mk_mesh_ns, g_mk_tex_ns, g_tsec[6];
#define TICK(i) do { const uint64_t tn_ = draw_ns(); g_tsec[i] += tn_ - tq; tq = tn_; } while (0)
/* Decoded by the engine's own upload (detiled; cubes and volumes too), and
 * kept current as the engine keeps its own: the guest range is write-watched
 * (hashed if the watch refuses it), checked once a frame while in use, and a
 * written texture is decoded again into the same image -- the upload is in
 * command order, so draws before it still see the old contents. */
extern "C" uint64_t vm_watch(uint32_t ea, uint32_t len);
extern "C" int vm_clean_since(uint32_t ea, uint32_t len, uint64_t epoch);
uint64_t range_hash(uint32_t ea, uint32_t len)
{
    const uint8_t* p = vm_base + ea;
    uint64_t h = 1469598103934665603ull;
    uint32_t i = 0;
    for (; i + 8 <= len; i += 8) { uint64_t w; memcpy(&w, p + i, 8); h = (h ^ w) * 1099511628211ull; }
    for (; i < len; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}
unsigned long long g_ntex_refresh, g_ntex_unwatched, g_ntex_rehash;
/* Those not used for this many frames, let go of; how many. */
unsigned drop_textures(unsigned frame, unsigned idle)
{
    unsigned n = 0;
    for (auto it = g_ntex.begin(); it != g_ntex.end();) {
        NTex& x = it->second;
        if (!x.ok || frame - x.checked < idle) { ++it; continue; }
        rsx_draw_engine_texture_drop(x.handle);
        g_ntex_bytes -= x.len;
        it = g_ntex.erase(it);
        n++;
    }
    return n;
}
long long native_texture(const rsx_dsp_texture& t)
{
    const uint32_t base = t.format & 0x9Fu;   /* LN/UN modifier bits off */
    const bool compressed = base == 0x86u || base == 0x87u || base == 0x88u;   /* DXT1/23/45 */
    if (!compressed && rsx_draw_engine_surface_at(t.location, t.offset)) return -1;
    const uint32_t depth = (t.dimension == 3 && !t.cubemap) ? t.depth : 1u;
    const TexKey k{ t.location, t.offset, t.format, t.width << 16 | t.height, t.mipmaps, t.pitch, t.cubemap | depth << 1,
                    t.remap & 0xFFFFu };
    const unsigned frame = cellGcm_flip_request_count();
    auto it = g_ntex.find(k);
    if (it != g_ntex.end()) {
        NTex& n = it->second;
        if (!n.ok) {   /* could not be made: tried again now and then */
            if (frame - n.checked < 120) return 0;
            g_ntex.erase(it);
            return native_texture(t);
        }
        if (n.checked != frame) {   /* once a frame: written since? */
            n.checked = frame;
            if (!(n.epoch && vm_clean_since(n.ea, n.len, n.epoch))) {
                /* a write to its pages (or no watch): re-armed before the bytes are
                 * read, decoded again only if they changed (a page is shared) */
                n.epoch = vm_watch(n.ea, n.len);
                const uint64_t h = range_hash(n.ea, n.len);
                if (h != n.hash) {
                    n.hash = h;
                    rsx_draw_engine_texture_upload(t.location, t.offset, t.format, t.width, t.height, t.mipmaps, t.pitch,
                                                   (int)t.cubemap, t.remap & 0xFFFFu, depth, n.handle);
                    g_ntex_refresh++;
                } else {
                    g_ntex_rehash++;
                }
            }
        }
        return n.handle;
    }
    struct T { uint64_t t = clk_ns(); ~T() { const uint64_t d = clk_ns() - t; g_mk_tex_ns += d; g_c_tex.add(d); } } timer;
    NTex& n = g_ntex[k];
    if (!rsx_draw_engine_texture_range(t.location, t.offset, t.format, t.width, t.height, t.mipmaps, t.pitch,
                                       (int)t.cubemap, depth, &n.ea, &n.len)) { g_ntex_fail++; return 0; }
    n.epoch = vm_watch(n.ea, n.len);
    n.hash = range_hash(n.ea, n.len);
    if (!n.epoch) g_ntex_unwatched++;
    n.checked = frame;
    n.handle = rsx_draw_engine_texture_upload(t.location, t.offset, t.format, t.width, t.height, t.mipmaps, t.pitch,
                                              (int)t.cubemap, t.remap & 0xFFFFu, depth, 0);
    if (!n.handle && drop_textures(frame, 600))   /* the backend's table is full: the ones not used lately go */
        n.handle = rsx_draw_engine_texture_upload(t.location, t.offset, t.format, t.width, t.height, t.mipmaps, t.pitch,
                                                  (int)t.cubemap, t.remap & 0xFFFFu, depth, 0);
    if (!n.handle) { g_ntex_fail++; return 0; }
    g_ntex_bytes += n.len;
    n.ok = true;
    return n.handle;
}

/* A main-scene draw's textures, natively: how many draws could bind every
 * unit their program samples without the engine. */
unsigned long long g_tex_draws_native, g_tex_draws_surface, g_tex_draws_failed;
void resolve_textures(uint32_t tex_used)
{
    const rsx_dispatch* w = rsx_draw_engine_state();
    bool failed = false;
    uint32_t surf = 0;
    for (uint32_t u = 0; u < 16; u++) {
        if (!(tex_used >> u & 1u)) continue;
        rsx_dsp_texture t;
        rsx_dsp_get_texture(w, u, &t);
        if (!t.enabled) continue;
        const long long r = native_texture(t);
        if (r < 0) surf |= 1u << u;   /* the engine's render target: its own resolution, this draw */
        else if (r == 0) failed = true;
    }
    uint32_t h[16];
    const bool surface = surf != 0;
    if (surface && !rsx_draw_engine_texture_units(surf, h, nullptr)) failed = true;
    (failed ? g_tex_draws_failed : surface ? g_tex_draws_surface : g_tex_draws_native)++;
}

/* ---- resident world meshes ---------------------------------------------------
 * A job's vertices, fetched once into the translated programs' layout (the
 * engine's compact float4 layout: slot s = attribute layout.attrs[s] at
 * s * 16 bytes) by the vertex-fetch library the engine uses, from the
 * walker's attribute registers at the job's first native-eligible draw;
 * indices as u16. The Edge light-term attribute is left at zero: it changes
 * every frame and is computed in the vertex shader (step 3b). Keyed by the
 * job's data (positions, indices) and the layout. */
struct WMesh {
    VkBuffer vb = VK_NULL_HANDLE, ib = VK_NULL_HANDLE; uint64_t vo = 0, io = 0; uint32_t nidx = 0, nv = 0; bool ok = false;
    /* the light term's inputs: Edge's records decoded (position, normal: float4 each), their box */
    VkBuffer eb = VK_NULL_HANDLE; uint64_t eo = 0; uint32_t edge_ea = 0; bool edge_ok = false, edge_tried = false;
    float lo[3], hi[3];
    uint64_t src = 0; unsigned checked = 0;   /* HDFURY_STALE_CHECK */
};
std::unordered_map<uint64_t, WMesh> g_wmeshes;
/* HDFURY_STALE_CHECK=1 (diagnostic): a resident mesh against the memory it was
 * made from, every 5 s it is drawn: is it still that mesh? */
unsigned long long g_mesh_checks, g_mesh_stale;
uint64_t mesh_src(const Record& r)
{
    uint32_t maxi = 0;
    for (uint32_t i = 0; i < r.nidx; i++) maxi = std::max<uint32_t>(maxi, rd16(r.idx_ea + 2 * i));
    const uint32_t stride = r.pos_fmt >> 8 & 0xFFu;
    return range_hash(r.idx_ea, r.nidx * 2) * 31u ^ range_hash(r.pos_ea, (maxi + 1) * (stride ? stride : 12));
}
unsigned long long g_wmesh_bytes, g_wmesh_fail;

const uint8_t* fetch_ptr(void*, uint32_t location, uint32_t offset, uint32_t min_bytes)
{
    const uint32_t ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea || (uint64_t)ea + min_bytes > 0xF0000000ull) return nullptr;
    return vm_base + ea;
}

/* Resident mesh memory: 64 MB host-visible chunks, bump-allocated (meshes
 * stay for the session), so a mesh costs no allocation of its own. */
struct Chunk { VkBuffer buf = VK_NULL_HANDLE; uint8_t* p = nullptr; uint64_t used = 0; unsigned due = 0; };
std::vector<Chunk> g_chunks;
size_t g_chunk = 0;                 /* the one being filled */
std::vector<Chunk> g_old_chunks;    /* let go of; used again from flip `due` on, no batch in flight reading them */
constexpr uint64_t kChunk = 64ull << 20;
bool arena_alloc(uint64_t n, VkBuffer* buf, uint64_t* off, uint8_t** p)
{
    n = (n + 255) & ~255ull;
    if (n > kChunk) return false;
    /* a race needs ~3 chunks: made together at first use (the start of the
     * race), not one by one as the track comes into view */
    size_t& cur = g_chunk;
    auto grow = [] {
        for (size_t i = 0; i < g_old_chunks.size(); i++) {
            if ((int)(cellGcm_flip_request_count() - g_old_chunks[i].due) < 0) continue;
            g_chunks.push_back({ g_old_chunks[i].buf, g_old_chunks[i].p, 0, 0 });
            g_old_chunks.erase(g_old_chunks.begin() + (long)i);
            return true;
        }
        Chunk c; VkDeviceMemory mem; void* q = nullptr;
        if (rsx_vk_native_host_buffer(kChunk, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &c.buf, &mem, &q))
            return false;
        c.p = (uint8_t*)q;
        g_chunks.push_back(c);
        return true;
    };
    if (g_chunks.empty()) for (int i = 0; i < 3; i++) if (!grow()) break;
    if (g_chunks.empty()) return false;
    while (g_chunks[cur].used + n > kChunk) {
        if (cur + 1 == g_chunks.size() && !grow()) return false;
        cur++;
    }
    Chunk& c = g_chunks[cur];
    *buf = c.buf; *off = c.used; *p = c.p + c.used;
    c.used += n;
    return true;
}

/* What a draw's attribute slots hold: each one's array and format. A mesh is
 * drawn by several techniques, and two that use the same slots can have
 * different attributes in them (a ship's shadow on the track has the texture
 * coordinates one slot down from the lit pass). */
uint64_t slot_contents(const Record& r, uint32_t mask)
{
    const uint32_t* regs = rsx_draw_engine_state()->regs;
    uint64_t h = 1469598103934665603ull;
    for (uint32_t s = 0; s < 16; s++) {
        if (!(mask >> s & 1u) || s == r.term_slot) continue;   /* the light term is not stored */
        const uint32_t fmt = regs[(0x1740u >> 2) + s];
        uint32_t at = 0;
        if (r.arr_mask >> s & 1u) at = r.arr[s];
        else if (!r.arr_mask && (fmt & 0xF0u)) at = regs[(0x1680u >> 2) + s];
        h = (h ^ at) * 1099511628211ull;
        h = (h ^ fmt) * 1099511628211ull;
    }
    return h;
}
const WMesh* world_mesh(const Record& r, const rsx_vertex_layout_plan& layout)
{
    const uint64_t key = (((uint64_t)r.pos_ea << 32 | r.idx_ea) * 0x9E3779B97F4A7C15ull ^ ((uint64_t)layout.mask << 8 | layout.count)) * 31u ^ slot_contents(r, layout.mask);
    auto it = g_wmeshes.find(key);
    if (it != g_wmeshes.end()) {
        WMesh& m = it->second;
        if (stale_check_on() && m.ok) {
            const unsigned fr = cellGcm_flip_request_count();
            if (fr - m.checked > 300) {
                m.checked = fr; g_mesh_checks++;
                if (m.nidx != r.nidx || m.src != mesh_src(r)) {
                    g_mesh_stale++;
                    static int logs;
                    if (logs++ < 20) fprintf(stderr, "[meshes] stale: %08X/%08X, %u indices, now %u\n", r.pos_ea, r.idx_ea, m.nidx, r.nidx);
                }
            }
        }
        return m.ok ? &m : nullptr;
    }
    struct T { uint64_t t = clk_ns(); ~T() { const uint64_t d = clk_ns() - t; g_mk_mesh_ns += d; g_c_mesh.add(d); } } timer;
    WMesh& m = g_wmeshes[key];
    if (!r.nidx || !layout.count || !layout.stride) { g_wmesh_fail++; return nullptr; }
    uint32_t maxi = 0;
    for (uint32_t i = 0; i < r.nidx; i++) maxi = std::max<uint32_t>(maxi, rd16(r.idx_ea + 2 * i));
    const uint32_t nv = maxi + 1;
    const rsx_dispatch* w = rsx_draw_engine_state();
    if (r.arr_mask) {   /* its arrays are the record's: the walker's state with them in */
        static rsx_dispatch* sd = (rsx_dispatch*)calloc(1, sizeof *sd);
        memcpy(sd->regs, w->regs, 0x800 * 4);
        for (int s = 0; s < 16; s++) if (r.arr_mask >> s & 1u) sd->regs[(0x1680u >> 2) + s] = r.arr[s];
        w = sd;
    }
    std::vector<rsx_vertex_ref> refs(nv);
    const uint32_t base = rsx_dsp_vertex_data_base_index(w);
    for (uint32_t i = 0; i < nv; i++) refs[i] = { i, base };
    static rsx_vertex_fetch_plan plan;
    rsx_vertex_fetch_plan_init(&plan, w, &layout, fetch_ptr, nullptr);
    rsx_vertex_fetch_plan_prepare(&plan, refs.data(), nv);
    uint8_t* p = nullptr;
    if (!arena_alloc((uint64_t)nv * layout.stride, &m.vb, &m.vo, &p) ||
        !rsx_vertex_fetch_many(&plan, refs.data(), nv, p)) { g_wmesh_fail++; return nullptr; }
    if (r.term_slot < 16) {   /* the light term: computed in the shader, not stored */
        const int s = layout.slot_by_attr[r.term_slot];
        if (s >= 0) for (uint32_t i = 0; i < nv; i++) memset((uint8_t*)p + (size_t)i * layout.stride + 16u * s, 0, 16);
    }
    if (!arena_alloc((uint64_t)r.nidx * 2, &m.ib, &m.io, &p)) { g_wmesh_fail++; return nullptr; }
    uint16_t* ix = (uint16_t*)p;
    for (uint32_t i = 0; i < r.nidx; i++) ix[i] = rd16(r.idx_ea + 2 * i);
    m.nidx = r.nidx; m.nv = nv; m.ok = true;
    if (stale_check_on()) m.src = mesh_src(r);
    g_wmesh_bytes += (unsigned long long)nv * layout.stride + r.nidx * 2;
    return &m;
}

/* A job's Edge records (int16 position at +0, packed x11y11z10 normal at +6,
 * big-endian), decoded once as the CPU path decodes them: position = int16 *
 * scale + offset, the normal by the PS3's snorm rule. The vertex shader
 * lights them (edge_term). Vertex i of the draw is record i. */
inline float snorm_ps3(uint32_t c, int bits)
{
    int v = (int)c; if (v & (1 << (bits - 1))) v -= 1 << bits;
    return (2.0f * (float)v + 1.0f) / (float)((1 << bits) - 1);
}
unsigned long long g_edge_built, g_edge_fail, g_edge_moved;
bool edge_data(WMesh& m, const Record& r)
{
    if (m.edge_tried) {
        if (m.edge_ok && m.edge_ea != r.edge_ea) { g_edge_moved++; return false; }   /* not the records it was built from */
        return m.edge_ok;
    }
    m.edge_tried = true;
    struct T { uint64_t t = clk_ns(); ~T() { g_c_edge.add(clk_ns() - t); } } timer;
    if (!r.lit || r.edge_stride < 10 || r.edge_nv < m.nv || !r.edge_ea || r.edge_ea >= 0xF0000000u) { g_edge_fail++; return false; }
    uint8_t* p = nullptr;
    if (!arena_alloc((uint64_t)m.nv * 32, &m.eb, &m.eo, &p)) { g_edge_fail++; return false; }
    /* built in local values and written once a vertex: the buffer is
     * device-visible host memory, uncached on some devices (a read back from
     * it cost ~1 ms a mesh on the Odin) */
    float* o = (float*)p;
    float lo[3] = { 3e38f, 3e38f, 3e38f }, hi[3] = { -3e38f, -3e38f, -3e38f };
    for (uint32_t i = 0; i < m.nv; i++) {
        const uint8_t* v = vm_base + r.edge_ea + (size_t)r.edge_stride * i;
        float rec[8];
        for (int a = 0; a < 3; a++) {
            const int16_t q = (int16_t)(v[2 * a] << 8 | v[2 * a + 1]);
            rec[a] = (float)q * r.sc[a] + r.of[a];
            lo[a] = std::min(lo[a], rec[a]); hi[a] = std::max(hi[a], rec[a]);
        }
        rec[3] = 1.0f;
        const uint32_t w = (uint32_t)v[6] << 24 | (uint32_t)v[7] << 16 | (uint32_t)v[8] << 8 | v[9];
        rec[4] = snorm_ps3(w & 0x7FF, 11); rec[5] = snorm_ps3((w >> 11) & 0x7FF, 11); rec[6] = snorm_ps3(w >> 22, 10);
        rec[7] = 0.0f;
        memcpy(o + 8 * i, rec, sizeof rec);
    }
    memcpy(m.lo, lo, sizeof lo); memcpy(m.hi, hi, sizeof hi);
    m.edge_ea = r.edge_ea;
    m.edge_ok = true;
    g_edge_built++;
    return true;
}

/* The draw's light block (binding 2): the instance matrix rows, (world, count),
 * then per light (x, y, z, p), (r, g, b, 1/R) -- the lights whose sphere
 * reaches the mesh's box (in world space when world: the box's corners
 * transformed), as the CPU path keeps those reaching its vertices' box. */
constexpr uint32_t kLightRange = (4 + 2 * 64) * 16;
float be_f(uint32_t ea) { const uint8_t* q = vm_base + ea; uint32_t u = (uint32_t)q[0] << 24 | (uint32_t)q[1] << 16 | (uint32_t)q[2] << 8 | q[3]; float f; memcpy(&f, &u, 4); return f; }
uint32_t light_block(const WMesh& m, const Record& r, float* blk)   /* bytes; blk holds 4 * 4 + 64 * 8 floats */
{
    float lo[3], hi[3];
    if (r.world) {
        for (int a = 0; a < 3; a++) { lo[a] = 3e38f; hi[a] = -3e38f; }
        for (int c = 0; c < 8; c++) {
            const float P[3] = { c & 1 ? m.hi[0] : m.lo[0], c & 2 ? m.hi[1] : m.lo[1], c & 4 ? m.hi[2] : m.lo[2] };
            for (int a = 0; a < 3; a++) {
                const float* M = r.M + 4 * a;
                const float x = M[0] * P[0] + M[1] * P[1] + M[2] * P[2] + M[3];
                lo[a] = std::min(lo[a], x); hi[a] = std::max(hi[a], x);
            }
        }
    } else {
        memcpy(lo, m.lo, sizeof lo); memcpy(hi, m.hi, sizeof hi);
    }
    memcpy(blk, r.M, 12 * sizeof(float));
    uint32_t nl = 0;
    if (r.light_ea && r.light_n && r.light_n <= 64 && r.light_ea < 0x40000000u) {
        for (uint32_t k = 0; k < r.light_n; k++) {
            const uint32_t e = r.light_ea + 32 * k;
            float l[8];
            for (int j = 0; j < 8; j++) l[j] = be_f(e + 4 * j);
            const float R = l[7];
            if (!(R > 0)) continue;
            float d2 = 0;
            for (int a = 0; a < 3; a++) {
                const float q = fabsf(l[a] - (lo[a] + hi[a]) * 0.5f) - (hi[a] - lo[a]) * 0.5f;
                if (q > 0) d2 += q * q;
            }
            if (d2 > R * R) continue;
            l[7] = 1.0f / R;
            memcpy(blk + 16 + 8 * nl, l, sizeof l);
            nl++;
        }
    }
    blk[12] = r.world ? 1.0f : 0.0f; blk[13] = (float)nl; blk[14] = blk[15] = 0.0f;
    return (16 + 8 * nl) * 4;
}

/* ---- HDFURY_NATIVE=materials also counts the textures the scene samples ----
 * Per enabled unit of each main-scene draw: (location, offset, format,
 * size, levels, cube, dimension); a texture whose address is a surface some
 * draw rendered into counts as surface-backed (it must come from the
 * engine's image, not a one-time decode). */
std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>, unsigned long long> g_tex_seen;
std::set<uint64_t> g_targets_seen;   /* location << 32 | offset of colour and depth targets */
void texture_census(const rsx_engine_native_draw* d)
{
    const rsx_dsp_surface& sf = *d->sf;
    for (int i = 0; i < 4; i++) if (sf.color_target) g_targets_seen.insert((uint64_t)sf.color_location[i] << 32 | sf.color_offset[i]);
    g_targets_seen.insert((uint64_t)sf.zeta_location << 32 | sf.zeta_offset);
    if (!sf.color_target || !sf.antialias) return;
    const rsx_dispatch* w = rsx_draw_engine_state();
    for (uint32_t u = 0; u < 16; u++) {
        rsx_dsp_texture t;
        rsx_dsp_get_texture(w, u, &t);
        if (!t.enabled) continue;
        g_tex_seen[{ t.location, t.offset, t.format, t.width << 16 | t.height, t.mipmaps << 8 | t.cubemap << 4 | t.dimension, 0 }]++;
    }
}
void texture_report()
{
    std::map<uint32_t, int> fmts;
    size_t surf = 0, local = 0;
    unsigned long long uses = 0;
    for (auto& [k, n] : g_tex_seen) {
        fmts[std::get<2>(k) & 0x9Fu]++;   /* base format, LN/UN bits off */
        if (g_targets_seen.count((uint64_t)std::get<0>(k) << 32 | std::get<1>(k))) surf++;
        if (std::get<0>(k) == 0) local++;
        uses += n;
    }
    fprintf(stderr, "[textures] %zu distinct textures sampled by the scene (%zu in local memory, %zu surface-backed), %llu binds; formats:",
            g_tex_seen.size(), local, surf, uses);
    for (auto& [f, n] : fmts) fprintf(stderr, " %02X:%d", f, n);
    fputc('\n', stderr);
    fprintf(stderr, "[textures] native: %zu textures decoded (%.1f MB), %llu failed, %llu volumes skipped; scene draws with every "
            "texture native %llu, with a surface the engine resolved %llu, with a texture not resolved %llu\n",
            g_ntex.size(), g_ntex_bytes / 1048576.0, g_ntex_fail, g_ntex_volume,
            g_tex_draws_native, g_tex_draws_surface, g_tex_draws_failed);
    fprintf(stderr, "[meshes] %zu resident world meshes (%.1f MB), %llu failed\n", g_wmeshes.size(), g_wmesh_bytes / 1048576.0, g_wmesh_fail);
}

void material_report()
{
    static auto last = std::chrono::steady_clock::now();
    const auto now = std::chrono::steady_clock::now();
    if (now - last < std::chrono::seconds(10)) return;
    last = now;
    fprintf(stderr, "[materials] %zu identities; native pipelines built %llu, shared %llu, failed %llu, not translated %llu; "
            "%zu engine classes; per-draw check: %llu hits, %llu misses\n",
            g_mats.size(), g_np_built, g_np_shared, g_np_failed, g_mat_fail_tr, g_mat_engine_keys.size(), g_var_hits, g_var_misses);
    texture_report();
}

/* The render pass left open between native draws on one target. */
struct Open { bool on = false; uint32_t handle = 0; rsx_vk_native_ctx ctx{}; VkPipeline pipe = VK_NULL_HANDLE;
              bool world = false; uint32_t colors[4]{}, ncol = 0; int zq = -1; VkQueryPool qpool = VK_NULL_HANDLE; };
Open g_open;
std::thread::id g_walker;
unsigned long long g_passes;
/* The pixel counter's query in the open pass: ended; begun, if the guest is
 * counting, for the draw about to be recorded. */
void count_end()
{
    if (g_open.zq < 0 || std::this_thread::get_id() != g_walker) return;
    g_nvk.CmdEndQuery(g_open.ctx.cmd, g_open.qpool, (uint32_t)g_open.zq);
    g_open.zq = -1;
}
void count_begin(VkCommandBuffer cb)
{
    if (g_open.zq >= 0) return;
    g_open.zq = rsx_vk_native_zpass_take(&g_open.qpool);
    if (g_open.zq >= 0) g_nvk.CmdBeginQuery(cb, g_open.qpool, (uint32_t)g_open.zq, VK_QUERY_CONTROL_PRECISE_BIT);
}
/* HDFURY_NATIVE_CLOSES=1: what ends native passes, by return address (module-relative). */
bool g_count_closes = getenv("HDFURY_NATIVE_CLOSES") != nullptr;
std::map<uint64_t, unsigned> g_closes;
/* The backend's VK_NATIVE_CLOSE: before it records anything else. */
void native_close()
{
    if (!g_open.on || std::this_thread::get_id() != g_walker) return;
    count_end();
    if (g_count_closes) g_closes[(uint64_t)__builtin_return_address(0)]++;
    g_vk.CmdEndRenderPass(g_open.ctx.cmd);
    g_open.on = false;
}

/* ---- native world draws (HDFURY_NATIVE=world) -------------------------------
 * A main-scene Edge job drawn natively, into the engine's own targets: its
 * material variant's pipeline, its resident mesh, its textures (native, or a
 * render target the engine resolved), the constants the engine would bind
 * (rsx_draw_engine_constants), and the light term the CPU computed this
 * frame, fetched per draw from the walker's attribute by the engine's vertex
 * library. Everything is resolved before recording, since resolving a render
 * target may record a copy (which ends an open pass). */
constexpr uint64_t kRing = 64ull << 20, kFpRange = 16384, kUboAlign = 256;
struct Ring { VkBuffer buf = VK_NULL_HANDLE; uint8_t* p = nullptr; uint64_t head = 0, lap = 0; bool failed = false; } g_ring;
/* Space in the per-draw ring (constants, light terms). The backend waits on
 * each submission, and a frame uses a few MB: the ring is far larger. */
bool ring_alloc(uint64_t n, uint64_t align, uint64_t* off)
{
    if (!g_ring.buf) {
        if (g_ring.failed) return false;
        VkDeviceMemory mem; void* p = nullptr;
        if (rsx_vk_native_host_buffer(kRing, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                                             VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                                      &g_ring.buf, &mem, &p)) { g_ring.failed = true; return false; }
        g_ring.p = (uint8_t*)p;
    }
    uint64_t o = (g_ring.head + align - 1) & ~(align - 1);
    if (o + n + kFpRange > kRing) { o = 0; g_ring.lap++; }   /* every binding's range stays inside the buffer */
    g_ring.head = o + n;
    *off = o;
    return true;
}

unsigned long long g_world_draws, g_world_passes, g_wd_no_var, g_wd_state, g_wd_tex, g_wd_mesh, g_wd_const, g_wd_targets, g_wd_term_slow, g_wd_term_cpu;
uint32_t g_gen_seen;
unsigned long long g_gen_changes;
/* Descriptor sets and framebuffers, each with the views it names: when the
 * backend destroys a view (rsx_vk_native_dead_view), the ones naming it are
 * dropped, and freed a few frames later. */
struct SetE { VkDescriptorSet set; VkDescriptorPool pool; VkImageView v[16]; unsigned used; };
struct FbE { VkFramebuffer fb; VkImageView v[5]; uint32_t n; };
std::unordered_map<uint64_t, SetE> g_sets;
std::unordered_map<uint64_t, FbE> g_wfbs;
std::vector<VkDescriptorPool> g_pools;
VkSampler g_default_sampler;
unsigned long long g_sets_freed, g_fbs_freed;
SetE* g_last_entry;      /* the entry the last lookup found */
unsigned g_sets_epoch;   /* changes when entries are erased (the last-set shortcut is stale) */
/* Sets unused for a few frames (the views the engine recycles for feedback
 * copies make new combinations): freed. Longer than a batch stays in
 * flight. */
void age_sets()
{
    const unsigned frame = cellGcm_flip_request_count();
    for (auto it = g_sets.begin(); it != g_sets.end();) {
        if ((int)(frame - it->second.used) > 8) {
            g_nvk.FreeDescriptorSets(g_vk.dev, it->second.pool, 1, &it->second.set);
            g_sets_freed++;
            it = g_sets.erase(it);
        } else ++it;
    }
    g_last_entry = nullptr;
    g_sets_epoch++;
}

/* Freed once no batch in flight can use them: the backend frees the image
 * itself only then too (vk_grave), and has a few batches in flight at most. */
struct Dead { VkDescriptorSet set; VkDescriptorPool pool; VkFramebuffer fb; unsigned due; VkPipeline pipe; };
std::vector<Dead> g_dead;
void bury(VkDescriptorSet set, VkDescriptorPool pool, VkFramebuffer fb)
{
    g_dead.push_back({ set, pool, fb, cellGcm_flip_request_count() + 8, VK_NULL_HANDLE });
}
void reap()
{
    if (!g_nvk.ready) return;
    const unsigned flip = cellGcm_flip_request_count();
    for (size_t i = 0; i < g_dead.size();) {
        Dead& x = g_dead[i];
        if ((int)(flip - x.due) < 0) { i++; continue; }
        if (x.set) g_nvk.FreeDescriptorSets(g_vk.dev, x.pool, 1, &x.set);
        if (x.fb) g_nvk.DestroyFramebuffer(g_vk.dev, x.fb, nullptr);
        if (x.pipe) g_nvk.DestroyPipeline(g_vk.dev, x.pipe, nullptr);
        x = g_dead.back();
        g_dead.pop_back();
    }
}

void drop_view(VkImageView dead, bool all)
{
    g_last_entry = nullptr;
    g_sets_epoch++;
    for (auto it = g_sets.begin(); it != g_sets.end();) {
        const SetE& e = it->second;
        if (all || std::find(e.v, e.v + 16, dead) != e.v + 16) {
            bury(e.set, e.pool, VK_NULL_HANDLE);
            g_sets_freed++;
            it = g_sets.erase(it);
        } else ++it;
    }
    for (auto it = g_wfbs.begin(); it != g_wfbs.end();) {
        const FbE& e = it->second;
        if (all || std::find(e.v, e.v + e.n, dead) != e.v + e.n) {
            if (e.fb) bury(VK_NULL_HANDLE, VK_NULL_HANDLE, e.fb);
            g_fbs_freed++;
            it = g_wfbs.erase(it);
        } else ++it;
    }
    for (auto it = g_vk.fbs.begin(); it != g_vk.fbs.end();) {   /* the shadow maps' */
        if (all || it->first == dead) {
            if (it->second) bury(VK_NULL_HANDLE, VK_NULL_HANDLE, it->second);
            g_fbs_freed++;
            it = g_vk.fbs.erase(it);
        } else ++it;
    }
}
void aa_drop_view(VkImageView dead, bool all);
/* Before a native draw: whatever names a view the backend has destroyed goes. */
void sync_views()
{
    const uint32_t gen = rsx_vk_native_generation();
    if (gen == g_gen_seen) return;
    native_close();   /* an open pass may be on one */
    if (gen - g_gen_seen > 256u) { drop_view(VK_NULL_HANDLE, true); aa_drop_view(VK_NULL_HANDLE, true); }   /* more than the ring holds */
    else for (uint32_t i = g_gen_seen; i != gen; i++) { drop_view(rsx_vk_native_dead_view(i), false); aa_drop_view(rsx_vk_native_dead_view(i), false); }
    g_gen_seen = gen;
    g_gen_changes++;
    reap();
}

/* When the game begins to load another track: what was kept for the last one
 * (its meshes, textures and materials' pipelines, all by guest address) is
 * let go of. Else a session only gathers them, and after a few tracks the
 * backend's table of objects is full: no texture can be made, and the draws
 * that need one are left to the engine for good. What both tracks use is made
 * again, during the load, as for a session's first race. Between frames'
 * draws only: a frame's texture table (world_draw) names what this drops. */
extern "C" unsigned hdfury_tracks_read(void);
unsigned g_track_drops;
void new_track()
{
    static unsigned seen = 0, last_frame = ~0u;
    const unsigned frame = cellGcm_flip_request_count();
    if (frame == last_frame) return;
    last_frame = frame;
    const unsigned now = hdfury_tracks_read();
    if (now == seen || !g_nvk.ready) return;
    seen = now;
    native_close();
    const size_t meshes = g_wmeshes.size() + g_meshes.size(), mats = g_mats.size();
    const unsigned textures = drop_textures(frame, 0);
    g_wmeshes.clear(); g_meshes.clear();
    g_wmesh_bytes = g_mesh_bytes = 0;
    for (Chunk& c : g_chunks) { c.due = frame + 8; g_old_chunks.push_back(c); }
    g_chunks.clear();
    g_chunk = 0;
    for (const auto& [h, np] : g_shared_pipes) g_dead.push_back({ VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, frame + 8, np.pipe });
    g_shared_pipes.clear();
    g_mats.clear();
    g_track_drops++;
    fprintf(stderr, "[native] a new track: %zu meshes, %u textures, %zu materials let go of\n", meshes, textures, mats);
}

/* The set for these views and samplers (dynamic constant buffers). */
VkDescriptorSet descriptor_set(const NPipe& np, const VkImageView* v, const VkSampler* s)
{
    uint64_t h = 1469598103934665603ull ^ (np.split ? 1u : 0u);
    for (int u = 0; u < 16; u++) {
        h = (h ^ (uint64_t)(uintptr_t)v[u]) * 1099511628211ull;
        h = (h ^ (uint64_t)(uintptr_t)s[u]) * 1099511628211ull;
    }
    auto it = g_sets.find(h);
    if (it != g_sets.end()) { it->second.used = cellGcm_flip_request_count(); g_last_entry = &it->second; return it->second.set; }
    VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = np.split ? &g_nvk.set_split : &g_nvk.set_array;
    VkDescriptorSet set = VK_NULL_HANDLE;
    ai.descriptorPool = g_pools.empty() ? VK_NULL_HANDLE : g_pools.back();
    if (!ai.descriptorPool || g_nvk.AllocateDescriptorSets(g_vk.dev, &ai, &set) != VK_SUCCESS) {
        VkDescriptorPoolSize ps[3] = { { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 3 * 1024 },
                                       { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16 * 1024 },
                                       { VK_DESCRIPTOR_TYPE_SAMPLER, 16 * 1024 } };
        VkDescriptorPoolCreateInfo pi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        pi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
        pi.maxSets = 1024; pi.poolSizeCount = 3; pi.pPoolSizes = ps;
        VkDescriptorPool pool;
        if (g_nvk.CreateDescriptorPool(g_vk.dev, &pi, nullptr, &pool) != VK_SUCCESS) return VK_NULL_HANDLE;
        g_pools.push_back(pool);
        ai.descriptorPool = pool;
        if (g_nvk.AllocateDescriptorSets(g_vk.dev, &ai, &set) != VK_SUCCESS) return VK_NULL_HANDLE;
    }
    VkDescriptorBufferInfo bi[3] = { { g_ring.buf, 0, RSX_ENGINE_VP_CB_BYTES }, { g_ring.buf, 0, kFpRange }, { g_ring.buf, 0, kLightRange } };
    VkDescriptorImageInfo ii[16], si[16];
    for (int u = 0; u < 16; u++) {
        ii[u] = { VK_NULL_HANDLE, v[u], VK_IMAGE_LAYOUT_GENERAL };
        si[u] = { s[u], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
    }
    VkWriteDescriptorSet w[4 + 16];
    uint32_t n = 0;
    auto write = [&](uint32_t binding, uint32_t count, VkDescriptorType ty) -> VkWriteDescriptorSet& {
        VkWriteDescriptorSet& x = w[n++];
        x = VkWriteDescriptorSet{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        x.dstSet = set; x.dstBinding = binding; x.descriptorCount = count; x.descriptorType = ty;
        return x;
    };
    write(0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC).pBufferInfo = &bi[0];
    write(1, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC).pBufferInfo = &bi[1];
    write(2, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC).pBufferInfo = &bi[2];
    write(48, 16, VK_DESCRIPTOR_TYPE_SAMPLER).pImageInfo = si;
    if (np.split) for (uint32_t u = 0; u < 16; u++) write(16 + u, 1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).pImageInfo = &ii[u];
    else write(16, 16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE).pImageInfo = ii;
    g_nvk.UpdateDescriptorSets(g_vk.dev, n, w, 0, nullptr);
    SetE& e = g_sets[h];
    e.set = set; e.pool = ai.descriptorPool; e.used = cellGcm_flip_request_count();
    g_last_entry = &e;
    memcpy(e.v, v, sizeof e.v);
    return set;
}

VkFramebuffer world_framebuffer(VkRenderPass rp, const rsx_vk_native_ctx& c, uint32_t w, uint32_t h)
{
    uint64_t k = 1469598103934665603ull ^ (uint64_t)(uintptr_t)rp;
    for (uint32_t i = 0; i < c.n_color; i++) k = (k ^ (uint64_t)(uintptr_t)c.color_view[i]) * 1099511628211ull;
    k = ((k ^ (uint64_t)(uintptr_t)c.depth_view) * 1099511628211ull ^ ((uint64_t)w << 32 | h)) * 1099511628211ull;
    auto it = g_wfbs.find(k);
    if (it != g_wfbs.end()) return it->second.fb;
    FbE e{};
    for (uint32_t i = 0; i < c.n_color; i++) e.v[i] = c.color_view[i];
    e.v[c.n_color] = c.depth_view;
    e.n = c.n_color + 1;
    VkFramebufferCreateInfo fi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
    fi.renderPass = rp; fi.attachmentCount = e.n; fi.pAttachments = e.v; fi.width = w; fi.height = h; fi.layers = 1;
    if (g_vk.CreateFramebuffer(g_vk.dev, &fi, nullptr, &e.fb) != VK_SUCCESS) e.fb = VK_NULL_HANDLE;
    g_wfbs[k] = e;
    return e.fb;
}

/* ---- HDFURY_NATIVE=worldcmp: one world draw at a time, native vs engine ------
 * Every half second a draw is sampled: its colour and depth targets are
 * copied into mirrors (and the colour, as it was, to host memory), the native
 * draw goes into the mirrors, and the engine draws the real targets as usual.
 * At the next hook call the engine's result and the native one go to host
 * memory, compared a few frames later: of the pixels the draw changed, how
 * many differ and by how much. */
struct Img { VkImage img = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; };
std::map<std::tuple<int, uint32_t, uint32_t>, Img> g_wc_imgs;   /* by format and size */
const Img* scratch_image(VkCommandBuffer cb, VkFormat f, uint32_t w, uint32_t h, bool depth)
{
    Img& m = g_wc_imgs[std::make_tuple((int)f, w, h)];
    if (m.view) return &m;
    VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = f; ii.extent = { w, h, 1 };
    ii.mipLevels = 1; ii.arrayLayers = 1; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if (g_vk.CreateImage(g_vk.dev, &ii, nullptr, &m.img) != VK_SUCCESS) return nullptr;
    VkMemoryRequirements req;
    g_vk.GetImageMemoryRequirements(g_vk.dev, m.img, &req);
    uint32_t type = ~0u;
    for (uint32_t i = 0; i < g_vk.memprops.memoryTypeCount; i++)
        if ((req.memoryTypeBits & (1u << i)) && (g_vk.memprops.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    if (type == ~0u) return nullptr;
    VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = req.size; mai.memoryTypeIndex = type;
    VkDeviceMemory mem;
    if (g_vk.AllocateMemory(g_vk.dev, &mai, nullptr, &mem) != VK_SUCCESS || g_vk.BindImageMemory(g_vk.dev, m.img, mem, 0) != VK_SUCCESS) return nullptr;
    const VkImageAspectFlags asp = depth ? (VkImageAspectFlags)(VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0))
                                         : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = m.img; vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = f;
    vi.subresourceRange = { asp, 0, 1, 0, 1 };
    if (g_vk.CreateImageView(g_vk.dev, &vi, nullptr, &m.view) != VK_SUCCESS) { m.view = VK_NULL_HANDLE; return nullptr; }
    VkImageMemoryBarrier ib{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; ib.image = m.img;
    ib.subresourceRange = { asp, 0, 1, 0, 1 };
    g_vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
    return &m;
}

bool is_rgba8(VkFormat f)
{
    return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_B8G8R8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB || f == VK_FORMAT_B8G8R8A8_SRGB;
}

struct WcPend { void *before = nullptr, *eng = nullptr, *nat = nullptr; uint32_t w = 0, h = 0; unsigned due = 0; uint64_t mat = 0; char info[160] = ""; };
char g_wc_info[160];
WcPend g_wc_cur;            /* sampled: waiting for the engine's draw */
VkImage g_wc_real = VK_NULL_HANDLE, g_wc_mirror = VK_NULL_HANDLE;
std::vector<WcPend> g_wc_pending;
std::chrono::steady_clock::time_point g_wc_next;
int g_wc_skip;
unsigned long long g_wc_samples, g_wc_skipped;
double g_wc_sum_bad;        /* over samples: fraction of touched pixels off by > 2/255 */

void* host_copy(VkCommandBuffer cb, VkImage img, uint32_t w, uint32_t h)
{
    void* p = nullptr; VkBuffer b; VkDeviceMemory mem;
    if (rsx_vk_native_host_buffer((unsigned long long)w * h * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &b, &mem, &p)) return nullptr;
    memset(p, 0x7F, (size_t)w * h * 4);   /* what an unfinished copy leaves */
    VkBufferImageCopy r{};
    r.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    r.imageExtent = { w, h, 1 };
    g_vk.CmdCopyImageToBuffer(cb, img, VK_IMAGE_LAYOUT_GENERAL, b, 1, &r);
    return p;   /* leaked: diagnostic, two a second */
}

/* Before the sampled native draw: the mirrors, as the targets are now; fbx
 * names them instead. */
bool world_compare_begin(const rsx_vk_native_ctx& cx, rsx_vk_native_ctx& fbx)
{
    if (cx.n_color != 1 || !is_rgba8(cx.color_format) || cx.w != cx.depth_w || cx.h != cx.depth_h) { g_wc_skipped++; return false; }
    VkCommandBuffer cb = cx.cmd;
    const Img* mc = scratch_image(cb, cx.color_format, cx.w, cx.h, false);
    const Img* md = scratch_image(cb, cx.depth_format, cx.depth_w, cx.depth_h, true);
    if (!mc || !md) { g_wc_skipped++; return false; }
    barrier_all(cb);
    VkImageCopy ic{};
    ic.srcSubresource = ic.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    ic.extent = { cx.w, cx.h, 1 };
    g_vk.CmdCopyImage(cb, cx.color_image[0], VK_IMAGE_LAYOUT_GENERAL, mc->img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    const VkImageAspectFlags dasp = VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(cx.depth_format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    ic.srcSubresource = ic.dstSubresource = { dasp, 0, 0, 1 };
    g_vk.CmdCopyImage(cb, cx.depth_image, VK_IMAGE_LAYOUT_GENERAL, md->img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    g_wc_cur = WcPend{};
    g_wc_cur.before = host_copy(cb, cx.color_image[0], cx.w, cx.h);
    barrier_all(cb);
    if (!g_wc_cur.before) { g_wc_skipped++; return false; }
    g_wc_cur.w = cx.w; g_wc_cur.h = cx.h;
    memcpy(g_wc_cur.info, g_wc_info, sizeof g_wc_info);
    g_wc_real = cx.color_image[0]; g_wc_mirror = mc->img;
    fbx.color_view[0] = mc->view; fbx.depth_view = md->view;
    g_wc_samples++;
    return true;
}

/* The next hook call: the engine has drawn the sampled draw. */
void world_compare_after(uint32_t depth_handle)
{
    if (!g_wc_cur.before) return;
    rsx_vk_native_ctx c;
    if (rsx_vk_native_begin(depth_handle, &c)) return;
    barrier_all(c.cmd);
    g_wc_cur.eng = host_copy(c.cmd, g_wc_real, g_wc_cur.w, g_wc_cur.h);
    g_wc_cur.nat = host_copy(c.cmd, g_wc_mirror, g_wc_cur.w, g_wc_cur.h);
    barrier_all(c.cmd);
    rsx_vk_native_done();
    if (g_wc_cur.eng && g_wc_cur.nat) {
        g_wc_cur.due = cellGcm_flip_request_count() + 6;
        g_wc_pending.push_back(g_wc_cur);
    }
    g_wc_cur = WcPend{};
}

void world_compare_check()
{
    const unsigned flip = cellGcm_flip_request_count();
    for (size_t k = 0; k < g_wc_pending.size();) {
        WcPend& p = g_wc_pending[k];
        if ((int)(flip - p.due) < 0) { k++; continue; }
        const uint8_t *b = (const uint8_t*)p.before, *e = (const uint8_t*)p.eng, *n = (const uint8_t*)p.nat;
        size_t touched = 0, touched_nat = 0, d0 = 0, d2 = 0, d8 = 0; int mx = 0;
        for (size_t i = 0; i < (size_t)p.w * p.h; i++) {
            const bool te = memcmp(b + 4 * i, e + 4 * i, 4) != 0, tn = memcmp(b + 4 * i, n + 4 * i, 4) != 0;
            touched += te; touched_nat += tn;
            if (!te && !tn) continue;
            int dm = 0;
            for (int c = 0; c < 4; c++) dm = std::max(dm, std::abs((int)e[4 * i + c] - (int)n[4 * i + c]));
            d0 += dm > 0; d2 += dm > 2; d8 += dm > 8; mx = std::max(mx, dm);
        }
        if (*(const uint32_t*)b == 0x7F7F7F7Fu || *(const uint32_t*)e == 0x7F7F7F7Fu || *(const uint32_t*)n == 0x7F7F7F7Fu) {
            fprintf(stderr, "[native] world compare: NOT COPIED (the GPU has not run it)%c", 10);
            g_wc_pending.erase(g_wc_pending.begin() + k);
            continue;
        }
        const double frac = touched ? (double)d2 / touched : 0.0;
        g_wc_sum_bad += frac;
        fprintf(stderr, "[native] world compare %ux%u: engine touched %zu px, native %zu; differ %zu, >2/255 %zu (%.2f%%), >8/255 %zu, max %d | %s\n",
                p.w, p.h, touched, touched_nat, d0, d2, 100.0 * frac, d8, mx, p.info);
        g_wc_pending.erase(g_wc_pending.begin() + k);
    }
}

/* descriptor_set, or the last draw's when nothing changed. */
VkDescriptorSet pick_set(const NPipe& np, const VkImageView (&views)[16], const VkSampler (&samps)[16])
{
    static VkImageView last_v[16]; static VkSampler last_s[16];
    static VkDescriptorSet last_set; static bool last_split; static uint32_t last_gen;
    VkDescriptorSet set;
    static unsigned last_epoch;
    if (last_set && last_epoch == g_sets_epoch && last_gen == g_gen_seen && last_split == np.split &&
        !memcmp(last_v, views, sizeof views) && !memcmp(last_s, samps, sizeof samps)) {
        set = last_set;
        if (g_last_entry) g_last_entry->used = cellGcm_flip_request_count();
    } else {
        set = descriptor_set(np, views, samps);
        memcpy(last_v, views, sizeof views); memcpy(last_s, samps, sizeof samps);
        last_set = set; last_split = np.split; last_gen = g_gen_seen; last_epoch = g_sets_epoch;
    }
    return set;
}

/* What a draw draws: its vertex buffers, and its indices (or, with none, its
 * vertices in order). */
struct Geometry {
    VkBuffer bufs[2]{}; VkDeviceSize offs[2]{}; uint32_t nb = 1;
    VkBuffer ib = VK_NULL_HANDLE; VkDeviceSize io = 0; VkIndexType it = VK_INDEX_TYPE_UINT16;
    uint32_t count = 0;
};
/* A draw resolved by the caller, into its targets: in the render pass still
 * open on them, or a fresh one. vo, fo, lo: the ring offsets of its constant
 * blocks. 1 if drawn (in compare mode, into mirrors: 0, and the engine draws
 * it too). */
int record_draw(const rsx_engine_native_draw* d, const NPipe& np, VkDescriptorSet set, uint64_t vo, uint64_t fo,
                uint64_t lo_off, const Geometry& ge)
{
    /* into the pass still open on these targets, or a fresh one */
    const bool cmp = g_mode == 6;
    const bool cont = !cmp && g_open.on && g_open.world && g_open.handle == d->depth_handle && g_open.ncol == d->n_colors &&
                      !memcmp(g_open.colors, d->colors, d->n_colors * 4) &&
                      (g_open.zq >= 0 || rsx_vk_native_zpass_left() > 0);
    rsx_vk_native_ctx cx;
    if (cont) cx = g_open.ctx;
    else if (const int e = rsx_vk_native_begin_targets(d->colors, d->n_colors, d->depth_handle, &cx)) {
        g_wd_targets++;
        static int logs; if (logs++ < 4) fprintf(stderr, "[native] world targets refused: %d (%u colours, first %u, depth %u)\n", e, d->n_colors, d->colors[0], d->depth_handle);
        return 0;
    }
    const uint32_t fw = std::min(cx.w, cx.depth_w), fh = std::min(cx.h, cx.depth_h);
    VkRenderPass rp = scene_pass(cx.color_format, cx.n_color, cx.depth_format);
    VkCommandBuffer cb = cx.cmd;
    rsx_vk_native_ctx fbx = cx;
    if (cmp) {   /* into mirrors of the targets, as they are before this draw */
        if (!rp || !world_compare_begin(cx, fbx)) { rsx_vk_native_done(); return 0; }
    }
    VkFramebuffer fb = rp ? world_framebuffer(rp, fbx, fw, fh) : VK_NULL_HANDLE;
    if (!fb) { g_wd_targets++; rsx_vk_native_done(); return 0; }
    if (!cont) {
        barrier_all(cb);   /* after whatever rendered what this samples */
        rsx_vk_native_zpass_arm(cb);
        VkRenderPassBeginInfo rbi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rbi.renderPass = rp; rbi.framebuffer = fb; rbi.renderArea = { { 0, 0 }, { fw, fh } };
        g_vk.CmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        g_open.ctx = cx; g_open.zq = -1;
        g_open.pipe = VK_NULL_HANDLE;
        g_world_passes++;
    }
    if (!cmp) count_begin(cb);   /* a mirror draw counts no pixels */
    if (np.pipe != g_open.pipe) g_vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, np.pipe);
    /* as the engine sets it, in the title's pixels: the targets' (render scale) */
    const float rsx = cx.scale_x > 0.0f ? cx.scale_x : 1.0f, rsy = cx.scale_y > 0.0f ? cx.scale_y : 1.0f;
    float kx, ox, ky, oy;   /* the scales, or the HUD's (its own shape, centred: rsx_render_scale.h) */
    rsx_render_scale_map(fw, fh, rsx, rsy, &kx, &ox, &ky, &oy);
    const VkViewport vpt{ ox, oy, d->W * kx, d->H * ky, 0.0f, 1.0f };
    g_vk.CmdSetViewport(cb, 0, 1, &vpt);
    /* diagnostic: each new draw size and target. Read once: getenv on every
     * draw cost the RSX thread a fifth of its time (it scans the environment). */
    static const bool scale_log = getenv("HDFURY_SCALE_LOG") != nullptr;
    if (scale_log) {
        static std::set<uint64_t> seen;
        const uint64_t k = (uint64_t)d->W << 48 ^ (uint64_t)d->H << 32 ^ (uint64_t)fw << 16 ^ fh ^ (uint64_t)(rsx * 1000) << 20;
        if (seen.insert(k).second) fprintf(stderr, "[render scale] native world draw: W %.0f H %.0f scale %.3f fw %u fh %u\n", d->W, d->H, rsx, fw, fh);
    }
    const uint32_t sx0 = (uint32_t)std::lround(ox + d->scissor[0] * kx), sy0 = (uint32_t)std::lround(oy + d->scissor[1] * ky);
    const uint32_t sx1 = (uint32_t)std::lround(ox + (d->scissor[0] + d->scissor[2]) * kx), sy1 = (uint32_t)std::lround(oy + (d->scissor[1] + d->scissor[3]) * ky);
    const uint32_t x0 = std::min(sx0, fw), y0 = std::min(sy0, fh);
    const uint32_t x1 = std::min(sx1, fw), y1 = std::min(sy1, fh);
    const VkRect2D sc{ { (int32_t)x0, (int32_t)y0 }, { x1 > x0 ? x1 - x0 : 0, y1 > y0 ? y1 - y0 : 0 } };
    g_vk.CmdSetScissor(cb, 0, 1, &sc);
    g_nvk.CmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, d->stencil_ref & 0xFFu);
    g_nvk.CmdSetBlendConstants(cb, d->blend_color);
    if (np.dbounds) g_nvk.CmdSetDepthBounds(cb, d->depth_bounds[0], d->depth_bounds[1]);
    g_vk.CmdSetDepthBias(cb, d->depth_bits == 16u ? d->bias_units * 256.0f : d->bias_units, 0.0f, d->bias_slope);
    const uint32_t dyn[3] = { (uint32_t)vo, (uint32_t)fo, (uint32_t)lo_off };
    g_nvk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, np.layout, 0, 1, &set, 3, dyn);
    g_vk.CmdBindVertexBuffers(cb, 0, ge.nb, ge.bufs, ge.offs);
    if (ge.ib) {
        g_vk.CmdBindIndexBuffer(cb, ge.ib, ge.io, ge.it);
        g_vk.CmdDrawIndexed(cb, ge.count, 1, 0, 0, 0);
    } else {
        g_nvk.CmdDraw(cb, ge.count, 1, 0, 0);
    }
    if (cmp) {   /* the engine draws the real targets next; read back at the next hook call */
        g_vk.CmdEndRenderPass(cb);
        rsx_vk_native_done();
        return 0;
    }
    g_open.on = true; g_open.world = true; g_open.handle = d->depth_handle; g_open.ctx = cx; g_open.pipe = np.pipe;
    g_open.ncol = d->n_colors;
    memcpy(g_open.colors, d->colors, d->n_colors * 4);
    rsx_vk_native_done();   /* may flush the batch, which closes the pass first */
    return 1;
}

/* ---- ship reflection maps on the GPU (light_probes.cpp) ---------------------
 * Each ship's environment maps are a weighted blend of four of the track's
 * light probes (light_probes.cpp has the rule). Here the probes are uploaded
 * once each, into a 2D array texture per map size (re-uploaded if the game
 * writes them: the write watch), and each map is a small render target the
 * ship's materials sample directly: a fullscreen pass blends its four
 * layers. The PPU side files the latest request per map; the walker records
 * every pending one the first time a draw samples one of the maps (one break
 * in the frame's render passes). Nothing goes through guest memory. */
struct ProbeReq { uint32_t w = 0, h = 0, in[4] = {}; float wt[4] = {}; bool dirty = false; };
std::mutex g_pr_mu;
std::unordered_map<uint32_t, ProbeReq> g_pr_req;   /* by the map's IO offset */
std::atomic<bool> g_pr_dirty{false}, g_pr_any{false};
constexpr uint32_t kProbeLayers = 512;
struct ProbeArr {
    uint32_t w = 0, h = 0, next = 0;
    VkImage img = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkDescriptorSet set = VK_NULL_HANDLE;
    std::unordered_map<uint32_t, uint32_t> layer_of;   /* probe address -> layer */
    std::vector<uint64_t> epoch;                       /* per layer: its write watch */
    std::vector<uint32_t> ea;
};
ProbeArr g_pa[2];
struct ProbeOut { VkImage img = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkFramebuffer fb = VK_NULL_HANDLE; uint32_t w = 0, h = 0; };
std::unordered_map<uint32_t, ProbeOut> g_po;
struct ProbeGpu {
    bool ready = false, failed = false;
    VkRenderPass pass = VK_NULL_HANDLE; VkPipeline pipe = VK_NULL_HANDLE; VkPipelineLayout pl = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE; VkDescriptorPool pool = VK_NULL_HANDLE;
    PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage = nullptr;
    VkBuffer staging = VK_NULL_HANDLE; uint8_t* sp = nullptr; uint64_t shead = 0;
} g_pg;
constexpr uint64_t kProbeStaging = 8ull << 20;
unsigned long long g_pr_blends, g_pr_uploads, g_pr_flushes, g_pr_rewritten, g_pr_resets;

const char* kProbeVS =
    "struct VO { float4 p : SV_Position; };\n"
    "VO main(uint id : SV_VertexID) { VO o; float2 t = float2((id << 1) & 2, id & 2); o.p = float4(t * 2.0 - 1.0, 0.0, 1.0); return o; }\n";
const char* kProbePS =
    "[[vk::binding(0, 0)]] Texture2DArray<float4> P;\n"
    "[[vk::push_constant]] cbuffer PC { float4 w; uint4 L; };\n"
    "float4 main(float4 pos : SV_Position) : SV_Target0 {\n"
    "    int2 xy = int2(pos.xy);\n"
    "    float3 c = w.x * P.Load(int4(xy, L.x, 0)).rgb + w.y * P.Load(int4(xy, L.y, 0)).rgb\n"
    "             + w.z * P.Load(int4(xy, L.z, 0)).rgb + w.w * P.Load(int4(xy, L.w, 0)).rgb;\n"
    "    return float4(min(c, 1.0), 1.0);\n"
    "}\n";

bool probe_image(uint32_t w, uint32_t h, uint32_t layers, VkImageUsageFlags usage, VkImage* img, VkImageView* view)
{
    VkImageCreateInfo ii{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    ii.imageType = VK_IMAGE_TYPE_2D; ii.format = VK_FORMAT_R8G8B8A8_UNORM; ii.extent = { w, h, 1 };
    ii.mipLevels = 1; ii.arrayLayers = layers; ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = usage;
    if (g_vk.CreateImage(g_vk.dev, &ii, nullptr, img) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    g_vk.GetImageMemoryRequirements(g_vk.dev, *img, &req);
    uint32_t type = ~0u;
    for (uint32_t i = 0; i < g_vk.memprops.memoryTypeCount; i++)
        if ((req.memoryTypeBits & (1u << i)) && (g_vk.memprops.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    if (type == ~0u) return false;
    VkMemoryAllocateInfo mai{ VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = req.size; mai.memoryTypeIndex = type;
    VkDeviceMemory mem;
    if (g_vk.AllocateMemory(g_vk.dev, &mai, nullptr, &mem) != VK_SUCCESS || g_vk.BindImageMemory(g_vk.dev, *img, mem, 0) != VK_SUCCESS) return false;
    VkImageViewCreateInfo vi{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = *img; vi.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D; vi.format = ii.format;
    vi.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers };
    return g_vk.CreateImageView(g_vk.dev, &vi, nullptr, view) == VK_SUCCESS;
}
void to_general(VkCommandBuffer cb, VkImage img, uint32_t layers)
{
    VkImageMemoryBarrier ib{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    ib.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; ib.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    ib.srcQueueFamilyIndex = ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; ib.image = img;
    ib.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers };
    g_vk.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &ib);
}

/* The blend's pipeline and what it is made with: apart, so that the shader
 * catalogue can describe it (hdfury_native_catalogue_own). */
bool probe_pipeline(ProbeGpu& g)
{
    /* binding 16: the HLSL compiler puts texture registers there (the engine's units 16 + u) */
    VkDescriptorSetLayoutBinding b{ 16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
    VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    li.bindingCount = 1; li.pBindings = &b;
    if (g_nvk.CreateDescriptorSetLayout(g_vk.dev, &li, nullptr, &g.dsl) != VK_SUCCESS) return false;
    VkPushConstantRange pcr{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 32 };
    VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = 1; pli.pSetLayouts = &g.dsl; pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    if (g_vk.CreatePipelineLayout(g_vk.dev, &pli, nullptr, &g.pl) != VK_SUCCESS) return false;
    VkAttachmentDescription ad{};
    ad.format = VK_FORMAT_R8G8B8A8_UNORM; ad.samples = VK_SAMPLE_COUNT_1_BIT;
    ad.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ad.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    ad.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ad.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    ad.initialLayout = VK_IMAGE_LAYOUT_GENERAL; ad.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkAttachmentReference ar{ 0, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sd{}; sd.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sd.colorAttachmentCount = 1; sd.pColorAttachments = &ar;
    VkRenderPassCreateInfo rpi{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpi.attachmentCount = 1; rpi.pAttachments = &ad; rpi.subpassCount = 1; rpi.pSubpasses = &sd;
    if (g_vk.CreateRenderPass(g_vk.dev, &rpi, nullptr, &g.pass) != VK_SUCCESS) return false;
    VkShaderModule vs = module_from(kProbeVS, RSX_SHADER_STAGE_VERTEX), fs = module_from(kProbePS, RSX_SHADER_STAGE_FRAGMENT);
    if (!vs || !fs) { fprintf(stderr, "[native] reflection map shaders did not compile\n"); return false; }
    VkPipelineShaderStageCreateInfo st[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vin{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vps.viewportCount = 1; vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba{}; cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1; cb.pAttachments = &cba;
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    ds.dynamicStateCount = 2; ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gi.stageCount = 2; gi.pStages = st; gi.pVertexInputState = &vin; gi.pInputAssemblyState = &ia; gi.pViewportState = &vps;
    gi.pRasterizationState = &rs; gi.pMultisampleState = &ms; gi.pColorBlendState = &cb; gi.pDynamicState = &ds;
    VkPipelineDepthStencilStateCreateInfo dss{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    gi.pDepthStencilState = &dss;   /* (no depth attachment, but a driver here wants one) */
    gi.layout = g.pl; gi.renderPass = g.pass;
    { const VkResult pr = g_vk.CreateGraphicsPipelines(g_vk.dev, g_vk.cache, 1, &gi, nullptr, &g.pipe);
      rsx_vulkan_backend_pipeline_cache_built();
      if (pr != VK_SUCCESS) return false; }
    return true;
}

bool probe_init(const rsx_vk_native_ctx* c)
{
    if (g_pg.ready || g_pg.failed) return g_pg.ready;
    g_pg.failed = true;
    if (!nvk_init(c)) return false;
    auto gdpa = (PFN_vkGetDeviceProcAddr)c->get_instance_proc(c->instance, "vkGetDeviceProcAddr");
    g_pg.CmdCopyBufferToImage = (PFN_vkCmdCopyBufferToImage)gdpa(c->device, "vkCmdCopyBufferToImage");
    if (!g_pg.CmdCopyBufferToImage) return false;
    VkDeviceMemory smem; void* sp = nullptr;
    if (rsx_vk_native_host_buffer(kProbeStaging, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &g_pg.staging, &smem, &sp)) return false;
    g_pg.sp = (uint8_t*)sp;
    if (!probe_pipeline(g_pg)) return false;
    VkDescriptorPoolSize ps{ VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 2 };
    VkDescriptorPoolCreateInfo dpi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    dpi.maxSets = 2; dpi.poolSizeCount = 1; dpi.pPoolSizes = &ps;
    if (g_nvk.CreateDescriptorPool(g_vk.dev, &dpi, nullptr, &g_pg.pool) != VK_SUCCESS) return false;
    g_pg.ready = true; g_pg.failed = false;
    return true;
}

/* The array for maps of this size (made on first use), or null. */
ProbeArr* probe_array(VkCommandBuffer cb, uint32_t w, uint32_t h)
{
    for (ProbeArr& a : g_pa) if (a.img && a.w == w && a.h == h) return &a;
    for (ProbeArr& a : g_pa) {
        if (a.img) continue;
        if (!probe_image(w, h, kProbeLayers, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, &a.img, &a.view)) return nullptr;
        to_general(cb, a.img, kProbeLayers);
        VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        ai.descriptorPool = g_pg.pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &g_pg.dsl;
        if (g_nvk.AllocateDescriptorSets(g_vk.dev, &ai, &a.set) != VK_SUCCESS) return nullptr;
        VkDescriptorImageInfo di{ VK_NULL_HANDLE, a.view, VK_IMAGE_LAYOUT_GENERAL };
        VkWriteDescriptorSet wr{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        wr.dstSet = a.set; wr.dstBinding = 16; wr.descriptorCount = 1; wr.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; wr.pImageInfo = &di;
        g_nvk.UpdateDescriptorSets(g_vk.dev, 1, &wr, 0, nullptr);
        a.w = w; a.h = h;
        a.epoch.assign(kProbeLayers, 0); a.ea.assign(kProbeLayers, 0);
        return &a;
    }
    return nullptr;
}
/* The layer holding the probe at ea (uploaded now if new, or written since). */
int probe_layer(VkCommandBuffer cb, ProbeArr& a, uint32_t ea)
{
    const uint32_t bytes = a.w * a.h * 4;
    auto it = a.layer_of.find(ea);
    uint32_t layer;
    if (it != a.layer_of.end()) {
        layer = it->second;
        if (a.epoch[layer] && vm_clean_since(ea, bytes, a.epoch[layer])) return (int)layer;
        g_pr_rewritten++;
    } else {
        if (a.next >= kProbeLayers) return -1;   /* (flushes start a fresh set when it is nearly full) */
        layer = a.next++;
        a.layer_of[ea] = layer; a.ea[layer] = ea;
    }
    if (g_pg.shead + bytes > kProbeStaging) g_pg.shead = 0;   /* (the backend waits on each submission) */
    const uint64_t off = g_pg.shead;
    g_pg.shead += (bytes + 255) & ~255u;
    a.epoch[layer] = vm_watch(ea, bytes);
    const uint8_t* s = vm_base + ea;   /* A, R, G, B -> R, G, B, A */
    uint8_t* d = g_pg.sp + off;
    for (uint32_t i = 0; i < a.w * a.h; i++) { d[4 * i] = s[4 * i + 1]; d[4 * i + 1] = s[4 * i + 2]; d[4 * i + 2] = s[4 * i + 3]; d[4 * i + 3] = s[4 * i]; }
    VkBufferImageCopy rg{};
    rg.bufferOffset = off; rg.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, layer, 1 }; rg.imageExtent = { a.w, a.h, 1 };
    g_pg.CmdCopyBufferToImage(cb, g_pg.staging, a.img, VK_IMAGE_LAYOUT_GENERAL, 1, &rg);
    g_pr_uploads++;
    return (int)layer;
}
/* Every pending map, blended now (outside any render pass). */
void probe_flush(VkCommandBuffer cb)
{
    std::vector<std::pair<uint32_t, ProbeReq>> todo;
    {
        std::lock_guard<std::mutex> lk(g_pr_mu);
        for (auto& [io, r] : g_pr_req) if (r.dirty) { todo.push_back({ io, r }); r.dirty = false; }
        g_pr_dirty = false;
    }
    if (todo.empty()) return;
    static int tf = 0; const bool T = tf++ < 3;
    g_pr_flushes++;
    for (ProbeArr& a : g_pa) if (a.img && a.next > kProbeLayers - 64) { a.layer_of.clear(); a.next = 0; g_pr_resets++; }   /* nearly full: start again */
    barrier_all(cb);
    struct Job { ProbeOut* o; ProbeArr* a; int l[4]; float wt[4]; };
    std::vector<Job> jobs;
    for (auto& [io, r] : todo) {
        ProbeArr* a = probe_array(cb, r.w, r.h);
        if (!a) continue;
        Job j{ nullptr, a, {}, {} };
        bool ok = true;
        for (int i = 0; i < 4; i++) { j.l[i] = probe_layer(cb, *a, r.in[i]); ok = ok && j.l[i] >= 0; j.wt[i] = r.wt[i]; }
        if (!ok) continue;
        ProbeOut& o = g_po[io];
        if (!o.img || o.w != r.w || o.h != r.h) {
            if (!probe_image(r.w, r.h, 1, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &o.img, &o.view)) { g_po.erase(io); continue; }
            to_general(cb, o.img, 1);
            VkFramebufferCreateInfo fi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
            fi.renderPass = g_pg.pass; fi.attachmentCount = 1; fi.pAttachments = &o.view; fi.width = r.w; fi.height = r.h; fi.layers = 1;
            if (g_vk.CreateFramebuffer(g_vk.dev, &fi, nullptr, &o.fb) != VK_SUCCESS) { g_po.erase(io); continue; }
            o.w = r.w; o.h = r.h;
        }
        j.o = &o;
        jobs.push_back(j);
    }
    barrier_all(cb);   /* the uploads, before the blends read them */
    for (const Job& j : jobs) {
        VkRenderPassBeginInfo rbi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rbi.renderPass = g_pg.pass; rbi.framebuffer = j.o->fb; rbi.renderArea = { { 0, 0 }, { j.o->w, j.o->h } };
        g_vk.CmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        g_vk.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pg.pipe);
        const VkViewport vp{ 0.0f, 0.0f, (float)j.o->w, (float)j.o->h, 0.0f, 1.0f };
        const VkRect2D sc{ { 0, 0 }, { j.o->w, j.o->h } };
        g_vk.CmdSetViewport(cb, 0, 1, &vp); g_vk.CmdSetScissor(cb, 0, 1, &sc);
        g_nvk.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, g_pg.pl, 0, 1, &j.a->set, 0, nullptr);
        struct { float w[4]; uint32_t l[4]; } pc{ { j.wt[0], j.wt[1], j.wt[2], j.wt[3] }, { (uint32_t)j.l[0], (uint32_t)j.l[1], (uint32_t)j.l[2], (uint32_t)j.l[3] } };
        g_vk.CmdPushConstants(cb, g_pg.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        g_nvk.CmdDraw(cb, 3, 1, 0, 0);
        g_vk.CmdEndRenderPass(cb);
        g_pr_blends++;
    }
    barrier_all(cb);   /* the maps, before the scene samples them */
}
/* For a world draw's texture unit: the view of the ship map t names, blended
 * up to date; null if t is not one (or it cannot be made). */
/* Every pending map blended now; whatever native pass is open is ended
 * first. false: not possible. */
unsigned long long g_pr_late, g_pr_early;
bool probe_flush_now(uint32_t depth_handle)
{
    native_close();
    rsx_vk_native_ctx c;
    if (rsx_vk_native_begin(depth_handle, &c) != 0) return false;
    if (!g_pg.ready) {   /* set up outside the backend's recording: making the staging buffer waits on it */
        rsx_vk_native_done();
        if (!probe_init(&c)) return false;
        if (rsx_vk_native_begin(depth_handle, &c) != 0) return false;
    }
    probe_flush(c.cmd);
    rsx_vk_native_done();
    return true;
}
VkImageView probe_view(const rsx_dsp_texture& t, uint32_t depth_handle)
{
    if (!g_pr_any.load(std::memory_order_relaxed)) return VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g_pr_mu);
        auto it = g_pr_req.find(t.offset);
        if (it == g_pr_req.end() || it->second.w != t.width || it->second.h != t.height) return VK_NULL_HANDLE;
    }
    if (g_pr_dirty.load()) { g_pr_late++; if (!probe_flush_now(depth_handle)) return VK_NULL_HANDLE; }   /* (mid-pass: a break) */
    auto it = g_po.find(t.offset);
    return it != g_po.end() ? it->second.view : VK_NULL_HANDLE;
}

int world_draw(const rsx_engine_native_draw* d, const Record& r, const Variant& v)
{
    if (d->topology != RSX_TOPOLOGY_TRIANGLES || !d->n_colors || d->rs->depth_bounds_test) { g_wd_state++; return 0; }
    {   /* the frame's reflection maps, at its first world draw: a pass starts here anyway (a tiler pays for a break
         * in one: the whole target stored and loaded again) */
        static unsigned last = ~0u;
        const unsigned fr = cellGcm_flip_request_count();
        if (fr != last) { last = fr; if (g_pr_dirty.load()) { g_pr_early++; probe_flush_now(d->depth_handle); } }
    }
    const NPipe& np = v.np;
    sync_views();
    uint64_t tq = draw_ns();
    const WMesh* m = world_mesh(r, v.layout);
    if (!m) { g_wd_mesh++; return 0; }

    TICK(0);
    /* textures, as the engine would bind them */
    const rsx_dispatch* w = rsx_draw_engine_state();   /* the geometry's */
    const rsx_dispatch* ts = st();                     /* the material's */
    if (!g_default_sampler) { rsx_be_sampler_desc z{}; g_default_sampler = rsx_vk_native_sampler(&z); }
    VkImageView views[16]; VkSampler samps[16];
    /* A texture whose registers (its 8-word block and control3) resolved to a
     * view and sampler earlier this frame takes them again, whichever unit and
     * material it is on now; one that was a render target goes straight to
     * the engine's resolution. A table by those registers, emptied each frame
     * (the texture is checked for writes once a frame). */
    struct TexMemo { uint32_t key[9]; unsigned frame; int cube; VkImageView view; VkSampler samp; bool ok, target; };
    const unsigned frame = cellGcm_flip_request_count();
    constexpr uint32_t kMemo = 1024;
    static TexMemo memo[kMemo];
    static VkImageView unbound[2];
    if (!unbound[0]) { unbound[0] = rsx_vk_native_unbound_view(0); unbound[1] = rsx_vk_native_unbound_view(1); }
    uint32_t surf_mask = 0;   /* units the engine resolved (render targets) */
    for (uint32_t u = 0; u < 16; u++) {
        const int cube = (np.cube >> u) & 1;
        views[u] = unbound[cube];
        samps[u] = g_default_sampler;
        if (!(v.tex_used >> u & 1u)) continue;
        uint32_t key[9];
        for (uint32_t i = 0; i < 8; i++) key[i] = rsx_dsp_reg(ts, 0x1A00u + 32u * u + 4u * i);
        key[8] = rsx_dsp_reg(ts, 0x1840u + 4u * u);
        uint32_t hk = 2166136261u ^ (uint32_t)cube;
        for (uint32_t i = 0; i < 9; i++) hk = (hk ^ key[i]) * 16777619u;
        TexMemo* tp = nullptr;
        for (uint32_t probe = 0; probe < 4; probe++) {   /* a few slots; else the first is taken over */
            TexMemo& c = memo[(hk + probe) & (kMemo - 1)];
            if (c.ok && c.frame == frame && c.cube == cube && !memcmp(c.key, key, sizeof key)) { tp = &c; break; }
        }
        if (tp) {
            if (tp->target) { surf_mask |= 1u << u; continue; }
            views[u] = tp->view; samps[u] = tp->samp;
            continue;
        }
        TexMemo* free_slot = &memo[hk & (kMemo - 1)];
        for (uint32_t probe = 0; probe < 4; probe++) {
            TexMemo& c = memo[(hk + probe) & (kMemo - 1)];
            if (!c.ok || c.frame != frame) { free_slot = &c; break; }
        }
        TexMemo& tm = *free_slot;
        tm.ok = false;
        rsx_dsp_texture t;
        rsx_dsp_get_texture(ts, u, &t);
        if (!t.enabled) continue;
        if (VkImageView pv = probe_view(t, d->depth_handle)) {   /* a ship's reflection map: ours, on the GPU */
            views[u] = pv;
            rsx_be_sampler_desc sd;
            rsx_draw_engine_sampler_of(&t, &sd);
            samps[u] = rsx_vk_native_sampler(&sd);
            if (!samps[u]) { g_wd_tex++; return 0; }
            memcpy(tm.key, key, sizeof key); tm.frame = frame; tm.cube = cube; tm.view = views[u]; tm.samp = samps[u]; tm.ok = true; tm.target = false;
            continue;
        }
        static const bool eng_tex = getenv("HDFURY_NATIVE_ENGTEX") != nullptr;   /* diagnostics: every unit through the engine */
        const long long hnd = eng_tex ? -1 : native_texture(t);
        if (hnd < 0) {   /* a render target: resolved below, with the others */
            surf_mask |= 1u << u;
            memcpy(tm.key, key, sizeof key); tm.frame = frame; tm.cube = cube; tm.ok = true; tm.target = true;
            continue;
        }
        if (hnd == 0) { g_wd_tex++; return 0; }
        if (VkImageView iv = rsx_vk_native_texture_view((uint32_t)hnd, cube)) {
            views[u] = iv;
            rsx_be_sampler_desc sd;
            rsx_draw_engine_sampler_of(&t, &sd);
            samps[u] = rsx_vk_native_sampler(&sd);
        }
        if (!views[u] || !samps[u]) { g_wd_tex++; return 0; }
        memcpy(tm.key, key, sizeof key); tm.frame = frame; tm.cube = cube; tm.view = views[u]; tm.samp = samps[u]; tm.ok = true; tm.target = false;
    }
    if (surf_mask) {   /* all the render-target units at once, as the engine resolves a draw's */
        uint32_t h[16];
        rsx_be_sampler_desc es[16];
        hdfury_rcs_sync();   /* the engine resolves them from the walker's registers */
        if (!rsx_draw_engine_texture_units(surf_mask, h, es)) { g_wd_tex++; return 0; }   /* the engine would not bind them: its path decides */
        for (uint32_t u = 0; u < 16; u++) {
            if (!(surf_mask >> u & 1u)) continue;
            const int cube = (np.cube >> u) & 1;
            if (VkImageView iv = rsx_vk_native_texture_view(h[u], cube)) {
                views[u] = iv;
                samps[u] = rsx_vk_native_sampler(&es[u]);   /* the engine's, for what it resolved */
            }
            if (!views[u] || !samps[u]) { g_wd_tex++; return 0; }
        }
    }

    TICK(1);
    /* constants: the transform block (reused while unchanged), the fragment block */
    /* the transform block is rebuilt only when the game has written transform
     * constants or point state (the method observer), or the viewport
     * epilogue changed; otherwise the last copy in the ring serves */
    static uint8_t fpb[kFpRange];
    static float last_xf[8];
    static uint64_t last_vp_off = ~0ull, last_lap = 0;
    uint32_t fpn = 0;
    uint64_t vo, fo;
    static const bool no_reuse = getenv("HDFURY_NATIVE_NOREUSE") != nullptr;   /* diagnostics: rebuild VPConst every draw */
    /* built from the native state: rebuilt when it says its constants may have changed, or on a change of source */
    static const rsx_dispatch* last_src;
    static uint64_t last_cgen = ~0ull;
    const uint64_t cgen = g_ns_st ? hdfury_rcs_state_gen(1) : 0;
    const bool src_moved = g_ns_st != last_src || (g_ns_st && cgen != last_cgen);
    const bool rebuild = no_reuse || g_vc_dirty || src_moved || last_vp_off == ~0ull || g_ring.lap != last_lap || memcmp(d->xf, last_xf, sizeof last_xf) != 0;
    if (rebuild) {
        if (!ring_alloc(RSX_ENGINE_VP_CB_BYTES, kUboAlign, &vo)) { g_wd_const++; return 0; }
        if (rsx_draw_engine_constants_of(st(), d->xf, d->rs, g_ring.p + vo, fpb, kFpRange, &fpn) != 0) { g_wd_const++; last_vp_off = ~0ull; return 0; }
        g_vc_dirty = false;
        last_src = g_ns_st; last_cgen = cgen;
        memcpy(last_xf, d->xf, sizeof last_xf);
        last_vp_off = vo; last_lap = g_ring.lap;
    } else {
        vo = last_vp_off;
        if (rsx_draw_engine_constants_of(st(), d->xf, d->rs, nullptr, fpb, kFpRange, &fpn) != 0) { g_wd_const++; return 0; }
    }
    if (!ring_alloc(fpn, kUboAlign, &fo)) { g_wd_const++; return 0; }
    memcpy(g_ring.p + fo, fpb, fpn);
    TICK(2);
    /* the light term, from the walker's attribute (the CPU's array, or the constant) */
    /* as 4 unsigned bytes a vertex (binding 1, R8G8B8A8_UNORM): what the
     * CPU writes (UNORM8 x4, which decodes as byte / 255, in order), copied;
     * the constant an unlit job sets, replicated; anything else through the
     * engine's vertex library, then to bytes */
    uint64_t to = 0;
    int term_kind = 0;   /* 1 the array, 2 a constant, 3 the library */
    uint64_t lo_off = 0;   /* the light block (binding 2), when the term is computed in the shader */
    if (np.gpu_term) {
        if (!edge_data(*const_cast<WMesh*>(m), r)) { g_wd_mesh++; return 0; }
        static float blk[4 * 4 + 64 * 8];
        const uint32_t bytes = light_block(*m, r, blk);
        if (!ring_alloc(bytes, kUboAlign, &lo_off)) { g_wd_const++; return 0; }
        memcpy(g_ring.p + lo_off, blk, bytes);
        to = m->eo;
        term_kind = 4;
    } else if (np.term_s >= 0) {
        g_wd_term_cpu++;   /* the walker's attribute: the CPU's term (or, when the CPU leaves it to the shader, unlit) */
        if (!ring_alloc((uint64_t)m->nv * 4, 16, &to)) { g_wd_mesh++; return 0; }
        uint8_t* out = g_ring.p + to;
        rsx_dsp_vertex_attr a;
        rsx_dsp_get_vertex_attr(w, r.term_slot, &a);
        static const bool slow_term = getenv("HDFURY_NATIVE_SLOWTERM") != nullptr;   /* diagnostics: always the library */
        const bool plain = !slow_term && rsx_dsp_vertex_data_base_offset(w) == 0 && rsx_dsp_vertex_data_base_index(w) == 0;
        const uint8_t* src = nullptr;
        uint8_t k[4];
        bool konst = false;
        if (plain && a.type == RSX_VTX_TYPE_UNORM8 && a.size == 4 && a.stride == 4) {
            src = fetch_ptr(nullptr, a.location, a.offset, m->nv * 4);
        } else if (a.type == 0 && !slow_term) {
            float f[4];
            rsx_vertex_fetch_default(w, r.term_slot, f);
            konst = true;
            for (int c = 0; c < 4; c++) {
                const float s = f[c] * 255.0f;
                if (!(s >= 0.0f && s <= 255.0f) || s != (float)(int)s) konst = false;
                k[c] = (uint8_t)s;
            }
        }
        term_kind = src ? 1 : konst ? 2 : 3;
        if (src) {
            memcpy(out, src, (size_t)m->nv * 4);
        } else if (konst) {
            uint32_t kw; memcpy(&kw, k, 4);
            for (uint32_t i = 0; i < m->nv; i++) memcpy(out + 4 * i, &kw, 4);
        } else {
            g_wd_term_slow++;
            static std::vector<rsx_vertex_ref> refs;
            static std::vector<float> tmp;
            static rsx_vertex_fetch_plan plan;
            if (refs.size() < m->nv) { refs.resize(m->nv); tmp.resize((size_t)m->nv * 4); }
            const uint32_t base = rsx_dsp_vertex_data_base_index(w);
            for (uint32_t i = 0; i < m->nv; i++) refs[i] = { i, base };
            rsx_vertex_layout_plan tl;
            rsx_vertex_layout_plan_init(&tl, 1u << r.term_slot);
            rsx_vertex_fetch_plan_init(&plan, w, &tl, fetch_ptr, nullptr);
            rsx_vertex_fetch_plan_prepare(&plan, refs.data(), m->nv);
            if (!rsx_vertex_fetch_many(&plan, refs.data(), m->nv, (uint8_t*)tmp.data())) { g_wd_mesh++; return 0; }
            for (size_t i = 0; i < (size_t)m->nv * 4; i++)
                out[i] = (uint8_t)(std::min(std::max(tmp[i], 0.0f), 1.0f) * 255.0f + 0.5f);
        }
    }
    TICK(3);
    VkDescriptorSet set = pick_set(np, views, samps);
    TICK(4);
    if (!set) { g_wd_tex++; return 0; }

    if (g_mode == 6)
        snprintf(g_wc_info, sizeof g_wc_info, "mat %08X:%u var %08X tex %04X rt %04X blend %u atest %u term %d nv %u",
                 r.mat_table, r.mat_index, r.variant, v.tex_used, surf_mask, d->rs->blend_enable, d->rs->alpha_test_enable,
                 term_kind, m->nv);
    Geometry ge;
    ge.bufs[0] = m->vb; ge.offs[0] = m->vo;
    ge.bufs[1] = np.gpu_term ? m->eb : g_ring.buf; ge.offs[1] = to;
    ge.nb = np.term_s >= 0 ? 2 : 1;
    ge.ib = m->ib; ge.io = m->io; ge.it = VK_INDEX_TYPE_UINT16; ge.count = m->nidx;
    const int drawn = record_draw(d, np, set, vo, fo, lo_off, ge);
    TICK(5);
    if (drawn) g_world_draws++;
    return drawn;
}

/* ---- every other draw ------------------------------------------------------
 * The HUD, particles, trails, effects: dynamic geometry, which the engine
 * decodes (g_rsx_engine_late, patch 0046), drawn with a pipeline of ours for
 * the engine's program pair, in the same render passes as the world.
 * HDFURY_NATIVE_LATE=0 leaves them to the engine. */
/* HDFURY_LATE_LOG=<file> (diagnostic): each such pipeline with the effects of
 * the executable its programs are (guest addresses; 0: not one of them, a
 * material's) and the registers a translation reads: what shader_builtin.cpp
 * tables. One line each: V F, the HLSL's hashes, register=value... */
extern "C" uint32_t rsx_fp_program_size(const uint8_t* ucode, uint32_t max_bytes);
extern "C" uint64_t rsx_fp_structure_key(const uint8_t* ucode, uint32_t max_bytes, uint64_t seed);
void late_log(const rsx_engine_translation& t, const char* how)
{
    static FILE* f = [] { const char* e = getenv("HDFURY_LATE_LOG"); return e && *e ? fopen(e, "w") : nullptr; }();
    if (!f) return;
    static std::unordered_map<uint64_t, uint32_t> vs, fs;   /* program -> effect */
    auto vkey = [](const uint32_t* w, uint32_t n) { uint64_t h = 1469598103934665603ull; for (uint32_t i = 0; i < 4 * n; i++) h = (h ^ w[i]) * 1099511628211ull; return h; };
    if (vs.empty())
        for (uint32_t a = 0x5F0000u; a < 0x75CC80u; a += 16) {
            if (rd32(a) != 0x53484F08u) continue;
            const uint32_t q = a + rd16(a + 0x16);
            if (rd32(a + 4) == 0) {
                const uint32_t cnt = rd16(q), code = q + rd16(q + 0x12);
                if (!cnt || cnt > 512) continue;
                std::vector<uint32_t> w(4 * cnt);
                for (uint32_t i = 0; i < 4 * cnt; i++) w[i] = rd32(code + 4 * i);
                vs.emplace(vkey(w.data(), cnt), a);
            } else fs.emplace(rsx_fp_structure_key(vm_base + q + rd32(q + 0x10), rd32(q), 0), a);
        }
    const rsx_dispatch* w = rsx_draw_engine_state();
    const uint32_t start = rsx_dsp_vp_start(w);
    const uint32_t nv = start < RSX_DSP_VP_INSTR ? rsx_vp_program_size_instrs((const uint8_t*)(w->vp + start * 4), (RSX_DSP_VP_INSTR - start) * 16u) : 0;
    const uint32_t pr = rsx_dsp_reg(w, 0x08E4), ea = cellGcmResolveLocated((pr & 3u) == 1u, pr & ~3u);
    uint64_t fk = 0;
    if (ea && ea < 0xF0000000u) if (const uint32_t n = rsx_fp_program_size(vm_base + ea, 0x8000)) fk = rsx_fp_structure_key(vm_base + ea, n, 0);
    const auto v = vs.find(vkey(w->vp + start * 4, nv));
    const auto p = fs.find(fk);
    auto text = [](const char* s) { uint64_t h = 0xcbf29ce484222325ull; for (; s && *s; s++) { h ^= (uint8_t)*s; h *= 0x100000001b3ull; } return h; };
    fprintf(f, "%s %08x %08x %016llx %016llx", how, v == vs.end() ? 0 : v->second, p == fs.end() ? 0 : p->second,
            (unsigned long long)text(t.vs_hlsl), (unsigned long long)text(t.ps_hlsl));
    if (v == vs.end() || p == fs.end()) {   /* a material's: the programs, to find it by */
        fprintf(f, " vp=");
        for (uint32_t i = 0; i < 4 * nv; i++) fprintf(f, "%08x", w->vp[start * 4 + i]);
        fprintf(f, " fp=");
        if (fk) for (uint32_t i = 0, n = rsx_fp_program_size(vm_base + ea, 0x8000); i < n; i++) fprintf(f, "%02x", vm_base[ea + i]);
    }
    static const uint16_t regs[] = { 0x0208, 0x0220, 0x0304, 0x0308, 0x030C, 0x0310, 0x0314, 0x0318, 0x031C, 0x0320, 0x0324, 0x0328, 0x032C, 0x0330, 0x0334, 0x0338, 0x033C,
                                     0x0340, 0x0344, 0x0348, 0x034C, 0x0350, 0x0354, 0x0358, 0x035C, 0x0360, 0x0364, 0x0370, 0x0374, 0x0A6C, 0x0A70, 0x0A74, 0x0A78,
                                     0x1478, 0x1830, 0x1834, 0x183C, 0x1D60, 0x1D7C, 0x1E98, 0x1EA0, 0x1EF8, 0x1FEC, 0x1FF0, 0x1FF4, 0x1FF8 };
    for (uint16_t r : regs) if (const uint32_t x = rsx_dsp_reg(w, r)) fprintf(f, " %04x=%08x", r, x);
    for (uint32_t i = 0; i < 10; i++) if (const uint32_t x = rsx_dsp_reg(w, 0x0B40 + 4 * i)) fprintf(f, " %04x=%08x", 0x0B40 + 4 * i, x);
    for (uint32_t u = 0; u < 16; u++) {
        if (!(t.tex_used >> u & 1u)) continue;
        for (uint32_t k = 0; k < 8; k++) fprintf(f, " %04x=%08x", 0x1A00 + 32 * u + 4 * k, rsx_dsp_reg(w, 0x1A00 + 32 * u + 4 * k));
        fprintf(f, " %04x=%08x %04x=%08x %04x=%08x", 0x1840 + 4 * u, rsx_dsp_reg(w, 0x1840 + 4 * u), 0x0B00 + 4 * u, rsx_dsp_reg(w, 0x0B00 + 4 * u),
                0x1D00 + 4 * u, rsx_dsp_reg(w, 0x1D00 + 4 * u));
    }
    fprintf(f, "\n");
    fflush(f);
}
/* A large draw the engine keeps decoded (l->held, patch 0074), kept here in
 * a buffer of its own: a frame then copies nothing. The buffer used longest
 * ago takes a new one, once no batch in flight reads it. */
struct HeldGeo { VkBuffer buf = VK_NULL_HANDLE; uint8_t* p = nullptr; uint64_t cap = 0, serial = 0, io = 0; unsigned used = 0; };
const HeldGeo* held_geometry(const rsx_engine_late_draw* l, uint32_t vbytes)
{
    static HeldGeo g[4];
    const unsigned frame = cellGcm_flip_request_count();
    HeldGeo* to = nullptr;
    for (HeldGeo& h : g) {
        if (h.serial == l->held) { h.used = frame; return &h; }
        if (h.buf && frame - h.used <= 8) continue;
        if (!to || !h.buf || (to->buf && frame - h.used > frame - to->used)) to = &h;
    }
    if (!to) return nullptr;
    const uint64_t io = ((uint64_t)vbytes + 255) & ~255ull, need = io + (uint64_t)l->count * 4;
    if (need > (64ull << 20)) return nullptr;
    if (to->cap < need) {
        if (to->buf) return nullptr;   /* a buffer is made once: 32 MB, or what the first draw needs */
        const uint64_t size = std::max<uint64_t>(need, 32ull << 20);
        VkDeviceMemory mem; void* q = nullptr;
        if (rsx_vk_native_host_buffer(size, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &to->buf, &mem, &q)) { to->buf = VK_NULL_HANDLE; return nullptr; }
        to->p = (uint8_t*)q; to->cap = size;
    }
    memcpy(to->p, l->verts, vbytes);
    memcpy(to->p + io, l->indices, (size_t)l->count * 4);
    to->serial = l->held; to->io = io; to->used = frame;
    return to;
}
struct LPipe { NPipe np; uint32_t tex_used = 0; };
std::unordered_map<uint64_t, LPipe> g_lpipes;
unsigned long long g_late_draws, g_late_pipe, g_late_other;
int late_draw(const rsx_engine_late_draw* l)
{
    const rsx_engine_native_draw* d = l->d;
    if (!d->n_colors || d->rs->depth_bounds_test || l->fp_bytes > kFpRange || !l->count || !l->stride) { g_late_other++; return 0; }
    if (g_mode == 6) {   /* compare: a sample now and then */
        if (d->n_colors != 1) return 0;
        const auto now = std::chrono::steady_clock::now();
        if (now < g_wc_next || g_wc_cur.before || g_wc_skip-- > 0) return 0;
        g_wc_skip = rand() % 700;
        static const int wc_ms = getenv("HDFURY_WC_MS") ? atoi(getenv("HDFURY_WC_MS")) : 500;
        g_wc_next = now + std::chrono::milliseconds(wc_ms);
    }
    sync_views();
    if (!g_nvk.ready) {
        rsx_vk_native_ctx c;
        if (rsx_vk_native_begin(d->depth_handle, &c) != 0 || !nvk_init(&c)) return 0;
    }
    auto it = g_lpipes.find(l->key);
    if (it == g_lpipes.end()) {
        it = g_lpipes.emplace(l->key, LPipe{}).first;
        rsx_engine_translation t;
        if (rsx_draw_engine_translate(&t) == 0 && t.key == l->key && t.layout.stride == l->stride) {
            it->second.np = build_pipeline(t, 0xFFu, false);
            late_log(t, "late");
            it->second.tex_used = t.tex_used;
        }
    }
    const NPipe& np = it->second.np;
    if (!np.pipe) { g_late_pipe++; return 0; }
    if (!g_default_sampler) { rsx_be_sampler_desc z{}; g_default_sampler = rsx_vk_native_sampler(&z); }
    VkImageView views[16]; VkSampler samps[16];
    for (uint32_t u = 0; u < 16; u++) {
        const int cube = (np.cube >> u) & 1;
        VkImageView iv = VK_NULL_HANDLE;
        if (l->tex_mask >> u & 1u) iv = rsx_vk_native_texture_view(l->textures[u], cube);
        views[u] = iv ? iv : rsx_vk_native_unbound_view(cube);
        samps[u] = iv ? rsx_vk_native_sampler(&l->samplers[u]) : g_default_sampler;
        if (!views[u] || !samps[u]) { g_late_other++; return 0; }
    }
    const uint32_t vbytes = (l->indices ? l->n_verts : l->count) * l->stride;
    uint64_t vo, fo, vb = 0, ib = 0;
    if (!ring_alloc(RSX_ENGINE_VP_CB_BYTES, kUboAlign, &vo)) { g_late_other++; return 0; }
    memcpy(g_ring.p + vo, l->vp_cb, RSX_ENGINE_VP_CB_BYTES);
    if (!ring_alloc(l->fp_bytes, kUboAlign, &fo)) { g_late_other++; return 0; }
    memcpy(g_ring.p + fo, l->fp_cb, l->fp_bytes);
    Geometry ge;
    ge.count = l->count;
    const HeldGeo* held = l->held && l->indices ? held_geometry(l, vbytes) : nullptr;
    if (held) {
        ge.bufs[0] = ge.ib = held->buf; ge.offs[0] = 0;
        ge.io = held->io; ge.it = VK_INDEX_TYPE_UINT32;
    } else {
        if (vbytes > kRing / 8 || !ring_alloc(vbytes, 16, &vb)) { g_late_other++; return 0; }
        memcpy(g_ring.p + vb, l->verts, vbytes);
        ge.bufs[0] = g_ring.buf; ge.offs[0] = vb;
    }
    if (l->indices && !held) {
        if (l->count > kRing / 32 || !ring_alloc((uint64_t)l->count * 4, 4, &ib)) { g_late_other++; return 0; }
        memcpy(g_ring.p + ib, l->indices, (size_t)l->count * 4);
        ge.ib = g_ring.buf; ge.io = ib; ge.it = VK_INDEX_TYPE_UINT32;
    }
    VkDescriptorSet set = pick_set(np, views, samps);
    if (!set) { g_late_other++; return 0; }
    if (g_mode == 6)
        snprintf(g_wc_info, sizeof g_wc_info, "late key %08X into %08X %ux%u tex %04X blend %u count %u",
                 (uint32_t)l->key, d->sf->color_offset[0], d->sf->clip_w, d->sf->clip_h, l->tex_mask, d->rs->blend_enable, l->count);
    const int drawn = record_draw(d, np, set, vo, fo, 0, ge);
    if (drawn) g_late_draws++;
    return drawn;
}

/* Transform constant i, as the walker holds it (f32 bit patterns). */
const float* vc(int i) { return (const float*)st()->constants[i]; }

#include "scene_aa.inc"

/* HDFURY_RESLOG=1: the scene's render size as the game changes it, and the
 * sizes it declares for textures of that height. */
void res_log(const rsx_engine_native_draw* d)
{
    static const bool on = getenv("HDFURY_RESLOG") != nullptr;
    if (!on) return;
    static const auto t0 = std::chrono::steady_clock::now();
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    static uint32_t last, frame0, changes;
    const uint32_t h = d->sf->clip_h, w = d->sf->clip_w;
    if (d->sf->color_target && h >= 720 && d->sf->zeta_offset && d->sf->zeta_offset != d->sf->color_offset[0] && w != last) {
        const unsigned f = cellGcm_flip_request_count();
        fprintf(stderr, "[res] %.2f s: scene %ux%u aa %u pitch %u (%u frames at %u)\n", t, w, h, d->sf->antialias, d->sf->color_pitch[0], f - frame0, last);
        last = w; frame0 = f; changes++;
    }
    static std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, unsigned> seen;
    for (uint32_t u = 0; u < 16; u++) {
        rsx_dsp_texture x;
        rsx_dsp_get_texture(rsx_draw_engine_state(), u, &x);
        if (!x.enabled || x.height < 720) continue;
        if (!seen[std::make_tuple(x.offset, x.width, x.height, w)]++ && seen.size() < 200)
            fprintf(stderr, "[res] %.2f s: unit %u reads %08X loc %u %ux%u fmt %02X pitch %u, drawing into %08X %ux%u\n",
                    t, u, x.offset, x.location, x.width, x.height, x.format, x.pitch, d->sf->color_offset[0], w, h);
    }
}

/* HDFURY_NATIVE_REST=1: the draws left to the engine, every 10 s, per frame:
 * by target, topology, blending, vertex program and the sampled units'
 * kinds (T a texture, R a render target). */
/* A draw's register-borne fields (rsx_draw_engine.c fills them from the
 * walker's registers) from the native state instead: render state, stencil
 * reference, depth bounds, blend colour. The rest (targets, viewport,
 * scissor, polygon offset) is the walker's as it was. */
void of_state(const rsx_dispatch* s, const rsx_engine_native_draw& d, rsx_engine_native_draw& o, rsx_be_render_state& rs)
{
    o = d;
    rsx_draw_engine_decode_render_state(s, &rs);
    if (d.sf->color_target == 0) rs.color_mask = 0;
    o.rs = &rs;
    o.stencil_ref = rsx_dsp_reg(s, 0x0334) & 0xFFu;
    const uint32_t lo = rsx_dsp_reg(s, 0x0384), hi = rsx_dsp_reg(s, 0x0388);
    memcpy(&o.depth_bounds[0], &lo, 4);
    memcpy(&o.depth_bounds[1], &hi, 4);
    const uint32_t c = rsx_dsp_reg(s, 0x031C), c2 = rsx_dsp_reg(s, 0x037C);
    float* k = o.blend_color;
    if (rs.rt_fp16) {
        k[0] = (float)(c & 0xFFFFu) / 65535.0f;  k[1] = (float)(c >> 16) / 65535.0f;
        k[2] = (float)(c2 & 0xFFFFu) / 65535.0f; k[3] = (float)(c2 >> 16) / 65535.0f;
    } else {
        k[0] = (float)((c >> 16) & 0xFFu) / 255.0f; k[1] = (float)((c >> 8) & 0xFFu) / 255.0f;
        k[2] = (float)(c & 0xFFu) / 255.0f;         k[3] = (float)(c >> 24) / 255.0f;
    }
}
/* HDFURY_NATIVE_STATE=check: what a native draw takes from the native state
 * against the same from the walker (equal while the walker is still given
 * the state): render state and fields, the vertex program's identity, the
 * constant blocks, the texture units' registers. */
struct SCheck { unsigned long long draws = 0, rs = 0, fields = 0, vp = 0, vpc = 0, fpc = 0, tex = 0; } g_sck;
void state_check(const rsx_engine_native_draw& w, const rsx_engine_native_draw& n)
{
    g_sck.draws++;
    const rsx_dispatch* wk = rsx_draw_engine_state();
    if (rsx_draw_engine_hash_render_state(w.rs, 1) != rsx_draw_engine_hash_render_state(n.rs, 1)) g_sck.rs++;
    if (w.stencil_ref != n.stencil_ref || memcmp(w.depth_bounds, n.depth_bounds, sizeof w.depth_bounds) || memcmp(w.blend_color, n.blend_color, sizeof w.blend_color)) g_sck.fields++;
    if (vp_hash(wk) != active_vp()) g_sck.vp++;
    static uint8_t a[RSX_ENGINE_VP_CB_BYTES], b[RSX_ENGINE_VP_CB_BYTES], fa[4096], fb[4096];
    uint32_t na = 0, nb = 0;
    const int ea = rsx_draw_engine_constants(w.xf, w.rs, a, fa, sizeof fa, &na);
    const int eb = rsx_draw_engine_constants_of(g_ns_st, n.xf, n.rs, b, fb, sizeof fb, &nb);
    if (ea != eb) { g_sck.vpc++; g_sck.fpc++; }
    else if (!ea) {
        if (memcmp(a, b, RSX_DSP_NUM_CONSTANTS * 16u)) g_sck.vpc++;
        if (na != nb || memcmp(fa, fb, na)) g_sck.fpc++;
    }
    for (uint32_t u = 0; u < 16; u++) {
        bool same = rsx_dsp_reg(wk, 0x1840u + 4u * u) == rsx_dsp_reg(g_ns_st, 0x1840u + 4u * u);
        for (uint32_t i = 0; i < 8 && same; i++) same = rsx_dsp_reg(wk, 0x1A00u + 32u * u + 4u * i) == rsx_dsp_reg(g_ns_st, 0x1A00u + 32u * u + 4u * i);
        if (!same) { g_sck.tex++; break; }
    }
    static auto next = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    if (std::chrono::steady_clock::now() >= next) {
        next += std::chrono::seconds(10);
        fprintf(stderr, "[native] state check: %llu draws from the native state; differ from the walker's: render state %llu, "
                "fields %llu, vertex program %llu, transform constants %llu, fragment constants %llu, textures %llu\n",
                g_sck.draws, g_sck.rs, g_sck.fields, g_sck.vp, g_sck.vpc, g_sck.fpc, g_sck.tex);
    }
}

void rest_census(const rsx_engine_native_draw* d, uint32_t id)
{
    static const bool on = getenv("HDFURY_NATIVE_REST") != nullptr;
    if (!on) return;
    static auto t0 = std::chrono::steady_clock::now();
    static unsigned flip0 = cellGcm_flip_request_count();
    static std::map<std::string, unsigned> n;
    static unsigned runs; static std::string last; static std::map<std::string, unsigned> run_n;
    const rsx_dispatch* w = rsx_draw_engine_state();
    std::string tex;
    for (uint32_t u = 0; u < 16; u++) {
        rsx_dsp_texture t;
        rsx_dsp_get_texture(w, u, &t);
        tex += !t.enabled ? "" : rsx_draw_engine_surface_at(t.location, t.offset) ? "R" : "T";
    }
    char tgt[96], key[256];
    snprintf(tgt, sizeof tgt, "%s%08X %ux%u", d->sf->color_target ? "" : "depth ", d->sf->color_target ? d->sf->color_offset[0] | d->sf->color_location[0] << 31 : d->sf->zeta_offset,
             d->sf->clip_w, d->sf->clip_h);
    snprintf(key, sizeof key, "%-26s %s topo %d blend %u depth %u%u vp %04X units %s", tgt, id ? "EDGE" : "    ", (int)d->topology,
             d->rs->blend_enable, d->rs->depth_test, d->rs->depth_write, (unsigned)(active_vp() & 0xFFFF), tex.c_str());
    n[key]++;
    if (last != tgt) { runs++; run_n[tgt]++; last = tgt; }
    const auto now = std::chrono::steady_clock::now();
    if (now - t0 < std::chrono::seconds(10)) return;
    const double f = std::max(1u, cellGcm_flip_request_count() - flip0);
    std::vector<std::pair<unsigned, std::string>> v;
    unsigned total = 0;
    for (auto& [k, c] : n) { v.push_back({ c, k }); total += c; }
    std::sort(v.rbegin(), v.rend());
    fprintf(stderr, "[rest] %.1f draws a frame left to the engine, in %.1f target runs, %zu kinds\n", total / f, runs / f, v.size());
    for (size_t i = 0; i < v.size() && i < 45; i++) fprintf(stderr, "[rest] %6.1f  %s\n", v[i].first / f, v[i].second.c_str());
    n.clear(); runs = 0; run_n.clear(); t0 = now; flip0 = cellGcm_flip_request_count();
}

/* The engine's native hook (patch 0042): before the engine fetches the
 * geometry or looks up a pipeline. */
int native_draw_inner(const rsx_engine_native_draw* d);
/* The engine's hook. Declining while the walker is behind the native RCS
 * state (native_resolve.cpp, lazy): the walker is given it first, and -1
 * has the engine decode the draw again (patch 0048). */
int native_draw(const rsx_engine_native_draw* d)
{
    new_track();
    const int r = native_draw_inner(d);
    if (r == 0 && hdfury_rcs_behind()) { hdfury_rcs_sync(); return -1; }
    return r;
}
int native_draw_inner(const rsx_engine_native_draw* d)
{
    const uint32_t id = g_armed;
    g_armed = 0;
    take_method_flags();
    hdfury_resolve_check(id ? g_rec[id & (kRecords - 1)].res : 0);
    g_ns_st = ns_mode() ? hdfury_rcs_state() : nullptr;
    rsx_engine_native_draw nd;
    rsx_be_render_state nrs;
    if (g_ns_st) {
        of_state(g_ns_st, *d, nd, nrs);
        if (ns_mode() == 2) state_check(*d, nd);
        if (d->rs_drawn) *d->rs_drawn = nrs;   /* the engine's "written" marks follow what is drawn */
        d = &nd;
    }
    census(d, id != 0);
    res_log(d);
    if (g_mode == 3) return 0;   /* census only */
    if (g_mode == 4) {           /* materials: translation coverage only */
        if (id) material(d, g_rec[id & (kRecords - 1)]);
        texture_census(d);
        material_report();
        return 0;
    }
    if (g_walker == std::thread::id()) g_walker = std::this_thread::get_id();
    if (g_mode == 6) {           /* worldcmp: a sampled world draw, native into mirrors, against the engine */
        world_compare_after(d->depth_handle);
        world_compare_check();
        if (!id || d->sf->color_target == 0 || d->n_colors != 1) return 0;
        const auto now = std::chrono::steady_clock::now();
        if (now < g_wc_next || g_wc_skip-- > 0) return 0;
        g_wc_skip = rand() % 700;   /* any draw of a frame, not the first */
        const Record r = g_rec[id & (kRecords - 1)];
        const Variant* v = material(d, r);
        if (!v) return 0;
        static const int wc_ms = getenv("HDFURY_WC_MS") ? atoi(getenv("HDFURY_WC_MS")) : 500;
        g_wc_next = now + std::chrono::milliseconds(wc_ms);
        return world_draw(d, r, *v);   /* 0: the engine draws it too */
    }
    if (g_mode == 5) {           /* world: main-scene Edge draws natively */
        static auto next = std::chrono::steady_clock::now();
        static unsigned next_flip = ~0u;   /* the clock once a frame, not every draw */
        const unsigned flip = cellGcm_flip_request_count();
        if (flip != next_flip && (next_flip = flip, std::chrono::steady_clock::now() >= next)) {
            next += std::chrono::seconds(5);
            fprintf(stderr, "[native] %llu world draws native in %llu passes; declined: no variant %llu, state %llu, "
                    "texture %llu, mesh %llu, constants %llu, targets %llu; %zu sets (%llu view drops, %llu sets freed), %zu meshes, %zu textures (%llu refreshed, %llu rehashed unchanged, %llu unwatched); terms: walker's %llu (slow %llu), edge records built %llu, failed %llu, moved %llu\n",
                    g_world_draws, g_world_passes, g_wd_no_var, g_wd_state, g_wd_tex, g_wd_mesh, g_wd_const, g_wd_targets,
                    g_sets.size(), g_gen_changes, g_sets_freed, g_wmeshes.size(), g_ntex.size(), g_ntex_refresh, g_ntex_rehash, g_ntex_unwatched,
                    g_wd_term_cpu, g_wd_term_slow, g_edge_built, g_edge_fail, g_edge_moved);
            fprintf(stderr, "[native] %llu other draws native, %zu pipelines; left to the engine: no pipeline %llu, other %llu\n",
                    g_late_draws, g_lpipes.size(), g_late_pipe, g_late_other);
            { u32 o[5]; rsx_vk_native_objects(o);
              fprintf(stderr, "[native] backend objects: %u colour, %u depth, %u textures (%zu ours), %u views\n", o[1], o[2], o[3], g_ntex.size(), o[4]); }
            if (stale_check_on())
                fprintf(stderr, "[stale] meshes %llu of %llu checked; fragment programs %llu of %llu; vertex programs translated %llu of %llu\n",
                        g_mesh_stale, g_mesh_checks, g_fp_stale, g_fp_checks, g_vp_torn, g_vp_known);
            fprintf(stderr, "[native] jobs as records: %llu drawn from the record, %llu through their commands\n", g_rec_drawn, g_rec_fallback);
            fprintf(stderr, "[native] reflection maps: %llu blended on the GPU in %llu batches, %llu probe uploads (%llu of probes written since, %llu array resets; %u + %u probes held; %llu flushed at a frame's start, %llu mid-frame)\n",
                    g_pr_blends, g_pr_flushes, g_pr_uploads, g_pr_rewritten, g_pr_resets, g_pa[0].next, g_pa[1].next, g_pr_early, g_pr_late);
            if (g_count_closes) {
                static unsigned f0; const unsigned f = cellGcm_flip_request_count();
                const uint64_t base = (uint64_t)&hdfury_native_on;
                fprintf(stderr, "[closes] %u frames; native_on at %llx\n", f - f0, (unsigned long long)base);
                for (auto& [a, c] : g_closes) fprintf(stderr, "[closes] %lld %.2f\n", (long long)(a - base), (double)c / std::max(1u, f - f0));
                g_closes.clear(); f0 = f;
            }
            /* walker time per second, by part (making meshes and textures within mesh and textures) */
            if (draw_timing()) fprintf(stderr, "[native] world ms/s: mesh %.1f (making %.1f), textures %.1f (making %.1f), constants %.1f, "
                    "term %.1f, set %.1f, record %.1f\n",
                    g_tsec[0] / 5e6, g_mk_mesh_ns / 5e6, g_tsec[1] / 5e6, g_mk_tex_ns / 5e6, g_tsec[2] / 5e6,
                    g_tsec[3] / 5e6, g_tsec[4] / 5e6, g_tsec[5] / 5e6);
            memset(g_tsec, 0, sizeof g_tsec); g_mk_mesh_ns = g_mk_tex_ns = 0;
            age_sets();
            /* first-use costs so far: total ms (count, worst single ms) */
            auto c = [](const Cost& k) { static char s[4][64]; static int i; char* p = s[i++ & 3];
                                         snprintf(p, 64, "%.0f (%llu, %.1f)", k.ns / 1e6, (unsigned long long)k.n, k.worst / 1e6); return p; };
            fprintf(stderr, "[native] first use ms: translate %s, spirv %s, pipeline %s, mesh %s\n",
                    c(g_c_tr), c(g_c_spv), c(g_c_pipe), c(g_c_mesh));
            fprintf(stderr, "[native] first use ms: edge %s, texture %s\n", c(g_c_edge), c(g_c_tex));
            if (draw_timing()) fprintf(stderr, "[native] worst world hook %.1f ms\n", g_c_draw.worst / 1e6);
        }
        if (!id) { rest_census(d, id); return 0; }
        static const bool shadows = !(getenv("HDFURY_NATIVE_SHADOW") && *getenv("HDFURY_NATIVE_SHADOW") == '0');   /* 0: the engine's (A/B) */
        if (d->sf->color_target == 0 && shadows) goto shadow;
        if (d->sf->color_target == 0) return 0;
        const Record r = g_rec[id & (kRecords - 1)];
        struct T0 { uint64_t t = draw_ns(); ~T0() { g_c_draw.add(draw_ns() - t); } } timer0;
        const Variant* v = material(d, r);
        if (!v) { g_wd_no_var++; rest_census(d, id); return 0; }
        const int drawn = world_draw(d, r, *v);
        if (!drawn) rest_census(d, id);
        return drawn;
    }
shadow:
    sync_views();
    g_offered++;
    report();
    const bool cmp = g_mode == 2;
    if (cmp && g_vk.ready && (g_cmp_view || !g_pending.empty())) {
        rsx_vk_native_ctx cc;
        if (!rsx_vk_native_begin(d->depth_handle, &cc)) {
            compare_check();
            if (g_cmp_view && cc.depth_view != g_cmp_view) compare_end(cc.cmd);
        }
    }
    if (!id || !g_mode) return 0;
    g_armed_draws++;
    if (d->sf->color_target != 0 || d->topology != RSX_TOPOLOGY_TRIANGLES) { g_declined++; g_not_depth_only++; return 0; }   /* depth-only passes */
    const Record r = g_rec[id & (kRecords - 1)];
    /* Into the render pass still open on this target (no other recording since:
     * the backend would have closed it), or a fresh one. */
    static const bool merge = !(getenv("HDFURY_NATIVE_MERGE") && *getenv("HDFURY_NATIVE_MERGE") == '0');   /* 0: a pass per draw (A/B) */
    const bool cont = merge && !cmp && g_open.on && !g_open.world && g_open.handle == d->depth_handle &&
                      (g_open.zq >= 0 || rsx_vk_native_zpass_left() > 0);
    rsx_vk_native_ctx cx;
    if (cont) cx = g_open.ctx;
    else if (rsx_vk_native_begin(d->depth_handle, &cx)) { g_declined++; return 0; }   /* closes an open pass */
    const rsx_vk_native_ctx* c = &cx;
    if (!nvk_init(c)) return 0;
    const Mesh* m = mesh_for(r);
    if (!m) { g_declined++; g_no_mesh++; return 0; }

    /* Where to draw: the real target, or in compare mode its mirror (and the
     * engine draws the real one as well). */
    VkImageView target = c->depth_view;
    if (cmp) {
        const auto now = std::chrono::steady_clock::now();
        if (!g_cmp_view) {
            if (now < g_cmp_next) return 0;
            const Mirror* mi = mirror_for(c);
            if (!mi) return 0;
            barrier_all(c->cmd);
            VkImageCopy ic{};
            const VkImageAspectFlags asp = VK_IMAGE_ASPECT_DEPTH_BIT | (has_stencil(c->depth_format) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
            ic.srcSubresource = { asp, 0, 0, 1 }; ic.dstSubresource = { asp, 0, 0, 1 };
            ic.extent = { c->depth_w, c->depth_h, 1 };
            g_vk.CmdCopyImage(c->cmd, c->depth_image, VK_IMAGE_LAYOUT_GENERAL, mi->img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
            barrier_all(c->cmd);
            g_cmp_view = c->depth_view; g_cmp_img = c->depth_image; g_cmp_fmt = c->depth_format;
            g_cmp_w = c->depth_w; g_cmp_h = c->depth_h; g_cmp_draws = 0;
            g_cmp_next = now + std::chrono::seconds(2);
        } else if (g_cmp_view != c->depth_view) {
            return 0;
        }
        target = g_mirrors[c->depth_view].view;
        g_cmp_draws++;
    }
    VkRenderPass rp = depth_pass(c->depth_format);
    VkFramebuffer fb = rp ? framebuffer(rp, target, c->depth_w, c->depth_h) : VK_NULL_HANDLE;
    VkPipeline pipe = rp ? pipeline(rp, *d->rs) : VK_NULL_HANDLE;
    if (!fb || !pipe) { g_declined++; return 0; }

    /* clip = P (W (S a + o) + t) + c263, folded: M = P W S, last column P (W o + t) + c263 */
    double S[3], o[3], W[3][4], P[4][4];
    for (int k = 0; k < 3; k++) { S[k] = vc(466)[k]; o[k] = vc(467)[k]; }
    for (int col = 0; col < 4; col++) for (int row = 0; row < 3; row++) W[row][col] = vc(256 + col)[row];
    for (int col = 0; col < 4; col++) for (int row = 0; row < 4; row++) P[row][col] = vc(260 + col)[row];
    double world_t[3];
    for (int row = 0; row < 3; row++) world_t[row] = W[row][0] * o[0] + W[row][1] * o[1] + W[row][2] * o[2] + W[row][3];
    float pc[24];
    for (int row = 0; row < 4; row++) {
        for (int k = 0; k < 3; k++) {
            double s = 0;
            for (int j = 0; j < 3; j++) s += P[row][j] * W[j][k];
            pc[4 * row + k] = (float)(s * S[k]);
        }
        double t = P[row][3];
        for (int j = 0; j < 3; j++) t += P[row][j] * world_t[j];
        pc[4 * row + 3] = (float)t;
    }
    pc[16] = d->xf[0]; pc[17] = d->xf[1]; pc[18] = d->xf[2]; pc[19] = d->xf[3];   /* vp_posscale */
    pc[20] = d->xf[4]; pc[21] = d->xf[5]; pc[22] = d->xf[6]; pc[23] = d->xf[7];   /* vp_posoffset */

    if (!cont) {
        barrier_all(c->cmd);   /* a native world pass may have sampled this map */
        rsx_vk_native_zpass_arm(c->cmd);
        g_open.ctx = cx; g_open.zq = -1;
        VkRenderPassBeginInfo rbi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rbi.renderPass = rp; rbi.framebuffer = fb; rbi.renderArea = { { 0, 0 }, { c->depth_w, c->depth_h } };
        g_vk.CmdBeginRenderPass(c->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        g_open.pipe = VK_NULL_HANDLE;
        g_passes++;
    }
    if (!cmp) count_begin(c->cmd);
    if (pipe != g_open.pipe) g_vk.CmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    /* as the engine sets it, in the title's pixels: the target's (render scale; 1 for a shadow map) */
    const float rsx = c->scale_x > 0.0f ? c->scale_x : 1.0f, rsy = c->scale_y > 0.0f ? c->scale_y : 1.0f;
    const VkViewport vpt{ 0.0f, 0.0f, d->W * rsx, d->H * rsy, 0.0f, 1.0f };
    g_vk.CmdSetViewport(c->cmd, 0, 1, &vpt);
    const uint32_t s0 = (uint32_t)std::lround(d->scissor[0] * rsx), s1 = (uint32_t)std::lround(d->scissor[1] * rsy);
    const uint32_t s2 = (uint32_t)std::lround((d->scissor[0] + d->scissor[2]) * rsx), s3 = (uint32_t)std::lround((d->scissor[1] + d->scissor[3]) * rsy);
    VkRect2D sc{ { (int32_t)std::min(s0, c->depth_w), (int32_t)std::min(s1, c->depth_h) }, { 0, 0 } };
    sc.extent.width = std::min(s2, c->depth_w) - (uint32_t)sc.offset.x;
    sc.extent.height = std::min(s3, c->depth_h) - (uint32_t)sc.offset.y;
    g_vk.CmdSetScissor(c->cmd, 0, 1, &sc);
    /* the backend's conversion: units count in the depth format's steps */
    g_vk.CmdSetDepthBias(c->cmd, d->depth_bits == 16u ? d->bias_units * 256.0f : d->bias_units, 0.0f, d->bias_slope);
    g_vk.CmdPushConstants(c->cmd, g_vk.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 96, pc);
    const VkDeviceSize vo = m->vo;
    g_vk.CmdBindVertexBuffers(c->cmd, 0, 1, &m->vb, &vo);
    g_vk.CmdBindIndexBuffer(c->cmd, m->ib, m->io, VK_INDEX_TYPE_UINT16);
    g_vk.CmdDrawIndexed(c->cmd, m->nidx, 1, 0, 0, 0);
    if (cmp || !merge) {
        count_end();
        g_vk.CmdEndRenderPass(c->cmd);
    } else {   /* left open for the next native draw on this target; the backend closes it */
        g_open.on = true; g_open.handle = d->depth_handle; g_open.ctx = cx; g_open.pipe = pipe; g_open.world = false;
    }
    rsx_vk_native_done();   /* may flush the batch, which closes the pass first */
    const unsigned long long n = ++g_native_draws;
    if (n % 20000 == 0)
        fprintf(stderr, "[native] %llu shadow draws native in %llu render passes, %llu declined; %zu meshes resident (%.1f MB)\n",
                n, g_passes, g_declined.load(), g_meshes.size(), g_mesh_bytes / 1048576.0);
    return cmp ? 0 : 1;   /* compare: the engine draws the real target too */
}
}  // namespace

extern "C" int hdfury_native_on(void)
{
    if (g_mode < 0) {
        if (!(getenv("HDFURY_AA") && *getenv("HDFURY_AA") == '0')) g_rsx_engine_scene_read = aa_scene_read;
        /* the native renderer unless told otherwise; HDFURY_NATIVE=0: the engine */
        const char* e = getenv("HDFURY_NATIVE");
        if (!e) e = "world";
        g_mode = !strcmp(e, "shadow") ? 1 : !strcmp(e, "compare") ? 2 : !strcmp(e, "census") ? 3 : !strcmp(e, "materials") ? 4 : !strcmp(e, "world") ? 5 : !strcmp(e, "worldcmp") ? 6 : 0;
        if (g_mode) {
            g_prev_mobs = g_gcm_method_observer;
            g_gcm_method_observer = on_method;
            /* another observer needs every method; nor for an A/B */
            if (!g_prev_mobs && !(getenv("HDFURY_NATIVE_BITS") && *getenv("HDFURY_NATIVE_BITS") == '0')) method_table();
            g_rsx_engine_native = native_draw;
            g_rsx_engine_unoffered = [] { hdfury_rcs_sync(); };
            if ((g_mode == 5 || g_mode == 6) && !(getenv("HDFURY_NATIVE_LATE") && *getenv("HDFURY_NATIVE_LATE") == '0'))
                g_rsx_engine_late = late_draw;
            g_rsx_vk_native_close = native_close;
            fprintf(stderr, "[native] HDFURY_NATIVE=%s\n", e);
        }
    }
    return g_mode;
}

int hdfury_native_on_boot(void) { return hdfury_native_on(); }   /* main.cpp */

/* edge_submit.cpp: a job's identity; returns the marker word to write before
 * its draw (0: none). pos_io / idx_io are the RSX offsets the draw uses (main
 * memory), pos_fmt the 0x1740 word of the position attribute. */
extern "C" uint32_t hdfury_native_record(uint32_t pos_io, uint32_t pos_fmt, uint32_t idx_io, uint32_t nidx,
                                        uint32_t mat_table, uint32_t mat_index, uint32_t variant, uint32_t term_slot)
{
    if (!hdfury_native_on()) return 0;
    const uint32_t id = g_rec_next.fetch_add(1) & 0xFFFFFFu;
    if (!id) return 0;
    Record& r = g_rec[id & (kRecords - 1)];
    r.pos_ea = cellGcm_io_to_ea(pos_io); r.pos_fmt = pos_fmt; r.idx_ea = cellGcm_io_to_ea(idx_io); r.nidx = nidx;
    r.mat_table = mat_table; r.mat_index = mat_index; r.variant = variant; r.term_slot = term_slot; r.lit = false;
    r.res = hdfury_resolve_current();
    r.arr_mask = 0;
    if (!r.pos_ea || !r.idx_ea) return 0;
    return kMarkerTag | id;
}

/* edge_submit.cpp: the vertex arrays of a job written as a record (the walker
 * does not see them): 0x1680 + 4 slot words, for the slots in mask. */
extern "C" void hdfury_native_record_arrays(uint32_t mark, uint32_t mask, const uint32_t* words)
{
    if ((mark & 0xFF000000u) != kMarkerTag) return;
    Record& r = g_rec[(mark & 0xFFFFFFu) & (kRecords - 1)];
    for (int s = 0; s < 16; s++) if (mask >> s & 1u) r.arr[s] = words[s];
    r.arr_mask = mask & 0xFFFFu;
}

/* edge_submit.cpp: the light term's inputs for the job just recorded. */
#include "edge_light.h"
extern "C" void hdfury_native_record_light(uint32_t mark, const EdgeLightIn* in)
{
    if ((mark & 0xFF000000u) != kMarkerTag) return;
    Record& r = g_rec[(mark & 0xFFFFFFu) & (kRecords - 1)];
    r.edge_ea = (uint32_t)(in->verts - vm_base); r.edge_stride = in->stride; r.edge_nv = in->nv;
    r.light_ea = in->light_ea; r.light_n = in->light_n; r.world = in->world;
    for (int a = 0; a < 3; a++) { r.sc[a] = in->scale[a]; r.of[a] = in->offset[a]; }
    for (int i = 0; i < 12; i++) r.M[i] = in->M[i / 4][i % 4];
    r.lit = true;
}

/* edge_submit.cpp: native world draws compute the light term in their vertex
 * shader, so the CPU need not (HDFURY_NATIVE=world; HDFURY_NATIVE_GPU_TERM=0
 * keeps the CPU's). worldcmp keeps the CPU's term: it is the reference. */
extern "C" int hdfury_native_gpu_term(void) { return hdfury_native_on() == 5 && gpu_term_on(); }
/* light_probes.cpp (a PPU thread): a ship's reflection map as a blend of
 * four probes (guest addresses, w x h A8R8G8B8 each) with weights (8.8), for
 * the map at guest address out. 0: not taken (no native world draws). */
extern "C" int hdfury_probe_request(uint32_t out, uint32_t w, uint32_t h, const uint32_t* in, const uint16_t* wt)
{
    static const bool probes_gpu = !(getenv("HDFURY_PROBES_GPU") && *getenv("HDFURY_PROBES_GPU") == '0');
    if (hdfury_native_on() != 5 || !probes_gpu) return 0;
    const uint32_t io = cellGcm_ea_to_io(out);
    if (io == 0xFFFFFFFFu) return 0;
    std::lock_guard<std::mutex> lk(g_pr_mu);
    ProbeReq& r = g_pr_req[io];
    r.w = w; r.h = h;
    for (int i = 0; i < 4; i++) { r.in[i] = in[i]; r.wt[i] = wt[i] / 256.0f; }
    r.dirty = true;
    g_pr_dirty = true;
    g_pr_any = true;
    return 1;
}

/* edge_submit.cpp: jobs as records with no commands, drawn at their marker
 * (HDFURY_NATIVE=world; HDFURY_NATIVE_RECORDS=0 keeps every job's commands). */
extern "C" int hdfury_native_records(void)
{
    return hdfury_native_on() == 5 && !(getenv("HDFURY_NATIVE_RECORDS") && *getenv("HDFURY_NATIVE_RECORDS") == '0');
}

/* ---- the shader catalogue (shader_catalogue.cpp) ---------------------------
 * The native renderer's own pipeline code, run against the pipeline list's
 * stand-in device (rsx_vk_pipeline_list.h, capturing): it describes the
 * pipeline a world draw of a translated state would build, exactly as
 * build_pipeline makes it, without a GPU. Only before the game's renderer
 * has started (first run, the launcher, HDFURY_PREPARE_SHADERS): _end puts
 * the native renderer back as it was, unstarted. */
#include "rsx_vk_pipeline_list.h"

extern "C" int rsx_vk_assume_depth_bounds(int on);   /* patch 0061 */
static int g_cat_depth_bounds;
static thread_local bool g_cat_live;
static thread_local rsx_vk_native_ctx g_cat_ctx;

/* live: the game's renderer is running (describe pipelines as its device
 * would have them); else there is no device yet, and the features the state
 * depends on are assumed present (the list's builder drops what its device
 * lacks). */
extern "C" int hdfury_native_catalogue_begin(int live)
{
    const PFN_vkGetInstanceProcAddr gipa = rsx_vkpl_capture_begin();
    if (!live) g_cat_depth_bounds = rsx_vk_assume_depth_bounds(1);
    g_cat_live = live != 0;
    static thread_local Vk cat_vk;
    static thread_local NVk cat_nvk;
    cat_vk = Vk{};
    cat_nvk = NVk{};
    t_vk = &cat_vk;
    t_nvk = &cat_nvk;
    rsx_vk_native_ctx c{};
    uint64_t fake = 0x1000;
    memcpy(&c.instance, &fake, sizeof c.instance);
    memcpy(&c.phys, &fake, sizeof c.phys);
    c.device = rsx_vkpl_capture_device();
    c.get_instance_proc = gipa;
    c.pipeline_cache = VK_NULL_HANDLE;
    g_cat_ctx = c;
    return nvk_init(&c) ? 0 : -1;
}

extern "C" int hdfury_native_catalogue_pipeline(const rsx_engine_state_translation* s, unsigned term_attr, int gpu)
{
    rsx_engine_translation t{};
    t.vs_hlsl = s->vs_hlsl;
    t.ps_hlsl = s->ps_hlsl;
    t.key = s->key;
    t.fixed = s->fixed;
    t.fp_nconst = s->fp_nconst;
    t.tex_used = s->tex_used;
    t.layout = s->layout;
    t.rs = s->rs;
    t.rt_fmt = s->rt_fmt;
    t.rt_count = 1;
    const NPipe np = build_pipeline(t, term_attr, gpu != 0);
    return np.pipe ? 0 : -1;
}

extern "C" const void* hdfury_native_catalogue_end(size_t* size, unsigned* pipelines)
{
    const void* list = rsx_vkpl_capture_end(size, pipelines);
    if (!g_cat_live) rsx_vk_assume_depth_bounds(g_cat_depth_bounds);
    t_vk = &g_vk_live;
    t_nvk = &g_nvk_live;
    return list;
}

/* The port's own pipelines: the shadow maps' (as the game draws them: depth
 * LESS or equal, front faces culled, with and without depth writes) and the
 * edge smoothing's and the reflection maps' blend. */
extern "C" void hdfury_native_catalogue_own(void)
{
    rsx_be_render_state rs{};
    rs.cull_enable = 1; rs.cull_face = 0x0404u; rs.front_face = 0x0901u;
    rs.depth_test = 1; rs.depth_func = 0x0203u;
    rsx_vk_native_pstate S;
    if (rsx_vk_native_pipeline_state(&rs, RSX_BE_FMT_R8G8B8A8, 1, &S) != 0) return;
    if (VkRenderPass rp = depth_pass(S.depth_format))
        for (int write = 0; write < 2; write++) { rs.depth_write = write; pipeline(rp, rs); }
    /* edge smoothing: its setup, into a state of this thread's own */
    static thread_local Aa cat_aa;
    cat_aa = Aa{};
    t_aa = &cat_aa;
    rsx_vk_native_ctx c = g_cat_ctx;
    c.color_format = S.color_format;
    aa_init(&c);
    t_aa = &g_aa_live;
    ProbeGpu probe;
    probe_pipeline(probe);
}

/* World draws the native renderer has made so far (diagnostics: has a
 * race started drawing). */
extern "C" unsigned long long hdfury_native_world_draws(void) { return g_world_draws; }
