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
#include <mutex>
#include <unordered_map>
#include <thread>
#include <tuple>
#include <vector>

#include <vulkan/vulkan.h>

#include "ppu_recomp.h"
#include "rsx_dispatch.h"
#include "rsx_draw_engine.h"
#include "rsx_shader_spirv.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fp_decompiler.h"
#include "rsx_vulkan_backend.h"

extern uint8_t* vm_base;
extern "C" uint32_t cellGcm_io_to_ea(uint32_t io);                                     /* patch 0040 */
extern "C" const rsx_dispatch* rsx_draw_engine_state(void);                           /* patch 0040 */
extern "C" void (*volatile g_gcm_method_observer)(uint32_t ea, uint32_t m, uint32_t v); /* patch 0039 */

namespace {
uint32_t rd32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
uint16_t rd16(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint16_t)(p[0] << 8 | p[1]); }

int g_mode = -1;   /* 0 off, 1 shadow */

/* ---- records: a job's identity, filed by the Edge builder ---------------- */
struct Record { uint32_t pos_ea, pos_fmt, idx_ea, nidx, mat_table, mat_index, variant, term_slot; };
constexpr uint32_t kRecords = 1u << 16;
Record g_rec[kRecords];
std::atomic<uint32_t> g_rec_next{1};

/* ---- the marker, seen by the walker -------------------------------------- */
constexpr uint32_t kMarkerTag = 0x4E000000u;   /* 'N' */
bool g_vp_dirty = true;   /* the active vertex program changed since its identity was taken */
void (*g_prev_mobs)(uint32_t, uint32_t, uint32_t);
uint32_t g_armed;   /* record for the next draw (walker thread) */
void on_method(uint32_t ea, uint32_t m, uint32_t v)
{
    if (g_prev_mobs) g_prev_mobs(ea, m, v);
    if ((m & 0x1FFFCu) == 0x0100u && (v & 0xFF000000u) == kMarkerTag) g_armed = v & 0xFFFFFFu;
    {   /* the active vertex program changed: its identity is recomputed at the next draw */
        const uint32_t mm = m & 0x1FFFCu;
        if ((mm >= 0x0B80u && mm < 0x0C00u) || mm == 0x1E9Cu || mm == 0x1EA0u) g_vp_dirty = true;
    }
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
    VkPipelineLayout layout = VK_NULL_HANDLE;
    std::map<VkFormat, VkRenderPass> passes;
    std::map<VkImageView, VkFramebuffer> fbs;
    std::map<uint64_t, VkPipeline> pipes;
} g_vk;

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
    if (g_vk.CreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    g_vk.pipes[key] = p;
    return p;
}

/* ---- resident meshes ------------------------------------------------------- */
struct Mesh { VkBuffer vb = VK_NULL_HANDLE, ib = VK_NULL_HANDLE; uint32_t nidx = 0; bool ok = false; };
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
    VkDeviceMemory mem; void* p = nullptr;
    if (rsx_vk_native_host_buffer((unsigned long long)nv * 12, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &m.vb, &mem, &p)) return nullptr;
    float* v = (float*)p;
    for (uint32_t i = 0; i < nv; i++) {
        const uint32_t e = r.pos_ea + i * stride;
        for (int k = 0; k < 3; k++) {
            if (type == 5) v[3 * i + k] = (float)(int16_t)rd16(e + 2 * k);
            else { const uint32_t u = rd32(e + 4 * k); float f; memcpy(&f, &u, 4); v[3 * i + k] = f; }
        }
    }
    if (rsx_vk_native_host_buffer((unsigned long long)r.nidx * 2, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &m.ib, &mem, &p)) return nullptr;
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
struct NPipe { VkPipeline pipe = VK_NULL_HANDLE; VkPipelineLayout layout = VK_NULL_HANDLE; bool split = false; };
struct NVk {
    bool ready = false;
    PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
    PFN_vkDestroyShaderModule DestroyShaderModule;
    VkDescriptorSetLayout set_array = VK_NULL_HANDLE, set_split = VK_NULL_HANDLE;
    VkPipelineLayout pl_array = VK_NULL_HANDLE, pl_split = VK_NULL_HANDLE;
    std::map<std::tuple<int, uint32_t, int>, VkRenderPass> passes;   /* colour format, targets, depth format */
} g_nvk;
unsigned long long g_np_built, g_np_failed;

bool nvk_init(const rsx_vk_native_ctx* c)
{
    if (g_nvk.ready) return true;
    if (!vk_init(c)) return false;
    auto gdpa = (PFN_vkGetDeviceProcAddr)c->get_instance_proc(c->instance, "vkGetDeviceProcAddr");
    g_nvk.CreateDescriptorSetLayout = (PFN_vkCreateDescriptorSetLayout)gdpa(c->device, "vkCreateDescriptorSetLayout");
    g_nvk.DestroyShaderModule = (PFN_vkDestroyShaderModule)gdpa(c->device, "vkDestroyShaderModule");
    if (!g_nvk.CreateDescriptorSetLayout || !g_nvk.DestroyShaderModule) return false;
    const VkShaderStageFlags both = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    {   /* textures as an array */
        VkDescriptorSetLayoutBinding b[4] = {
            { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr },
            { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr },
            { 16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr },
            { 48, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr } };
        VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        li.bindingCount = 4; li.pBindings = b;
        if (g_nvk.CreateDescriptorSetLayout(g_vk.dev, &li, nullptr, &g_nvk.set_array) != VK_SUCCESS) return false;
    }
    {   /* a binding per texture unit */
        VkDescriptorSetLayoutBinding b[3 + 16];
        b[0] = { 0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr };
        b[1] = { 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, both, nullptr };
        b[2] = { 48, VK_DESCRIPTOR_TYPE_SAMPLER, 16, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
        for (uint32_t u = 0; u < 16; u++) b[3 + u] = { 16 + u, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr };
        VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        li.bindingCount = 3 + 16; li.pBindings = b;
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
    static std::vector<uint32_t> spv(1u << 18);
    uint32_t n = 0;
    char log[256] = "";
    if (rsx_hlsl_to_spirv(hlsl, stage, spv.data(), (uint32_t)spv.size(), &n, log, sizeof log) != 0) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smi.codeSize = n * 4; smi.pCode = spv.data();
    VkShaderModule m = VK_NULL_HANDLE;
    if (g_vk.CreateShaderModule(g_vk.dev, &smi, nullptr, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
    return m;
}

/* A native pipeline for a translated material (triangle lists, the engine's
 * float4 vertex layout: attribute s at s * 16). */
NPipe build_pipeline(const rsx_engine_translation& t)
{
    NPipe np;
    rsx_vk_native_pstate S;
    if (rsx_vk_native_pipeline_state(&t.rs, t.rt_fmt, t.rt_count, &S) != 0) return np;
    VkRenderPass rp = scene_pass(S.color_format, S.rt_count, S.depth_format);
    if (!rp || t.layout.count > 16 || !t.layout.stride) return np;
    VkShaderModule vs = module_from(t.vs_hlsl, RSX_SHADER_STAGE_VERTEX), fs = module_from(t.ps_hlsl, RSX_SHADER_STAGE_FRAGMENT);
    if (!vs || !fs) {
        if (vs) g_nvk.DestroyShaderModule(g_vk.dev, vs, nullptr);
        if (fs) g_nvk.DestroyShaderModule(g_vk.dev, fs, nullptr);
        return np;
    }
    np.split = strstr(t.ps_hlsl, "rsx_tex[16]") == nullptr && strstr(t.ps_hlsl, "rsx_tex[") == nullptr;
    np.layout = np.split ? g_nvk.pl_split : g_nvk.pl_array;
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkVertexInputBindingDescription vb{ 0, t.layout.stride, VK_VERTEX_INPUT_RATE_VERTEX };
    VkVertexInputAttributeDescription va[16];
    for (uint32_t s = 0; s < t.layout.count; s++) va[s] = { s, 0, VK_FORMAT_R32G32B32A32_SFLOAT, s * 16u };
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 1; vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = t.layout.count; vi.pVertexAttributeDescriptions = va;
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
    if (g_vk.CreateGraphicsPipelines(g_vk.dev, VK_NULL_HANDLE, 1, &gi, nullptr, &np.pipe) != VK_SUCCESS) np.pipe = VK_NULL_HANDLE;
    g_nvk.DestroyShaderModule(g_vk.dev, vs, nullptr);
    g_nvk.DestroyShaderModule(g_vk.dev, fs, nullptr);
    return np;
}

/* The active vertex program's identity, recomputed only after the game has
 * written program words (the method observer flags it). */

uint64_t g_vp_hash;
uint64_t active_vp()
{
    if (!g_vp_dirty) return g_vp_hash;
    g_vp_dirty = false;
    const rsx_dispatch* w = rsx_draw_engine_state();
    const uint32_t start = rsx_dsp_vp_start(w);
    uint64_t h = 1469598103934665603ull ^ start;
    if (start < RSX_DSP_VP_INSTR) {
        const uint32_t n = rsx_vp_program_size_instrs((const uint8_t*)(w->vp + start * 4), (RSX_DSP_VP_INSTR - start) * 16u);
        for (uint32_t i = 0; i < n * 4; i++) h = (h ^ w->vp[start * 4 + i]) * 1099511628211ull;
    }
    return g_vp_hash = h;
}

struct Variant { uint64_t vp, rs; NPipe np; uint32_t tex_used; rsx_vertex_layout_plan layout; };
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

void material(const rsx_engine_native_draw* d, const Record& r)
{
    const rsx_dsp_surface& sf = *d->sf;
    if (sf.color_target == 0) return;
    const uint64_t pass = (uint64_t)(sf.color_offset[0] | sf.color_location[0] << 31) << 32 |
                          (sf.zeta_offset | sf.zeta_location << 31);
    const uint64_t id = (((uint64_t)r.mat_table << 32 | r.mat_index) * 0x9E3779B97F4A7C15ull ^ pass) * 31u ^ r.variant;
    Mat& m = g_mats[id];
    m.uses++;
    /* the per-draw check: the active vertex program and the render state */
    const uint64_t vp = active_vp(), rs = rsx_draw_engine_hash_render_state(d->rs, 1469598103934665603ull);
    for (const Variant& v : m.variants)
        if (v.vp == vp && v.rs == rs) { g_var_hits++; resolve_textures(v.tex_used); world_mesh(r, v.layout); return; }
    g_var_misses++;
    if (!g_nvk.ready) {
        rsx_vk_native_ctx c;
        if (rsx_vk_native_begin(d->depth_handle, &c) != 0 || !nvk_init(&c)) return;
    }
    rsx_engine_translation t;
    if (rsx_draw_engine_translate(&t) != 0) { g_mat_fail_tr++; return; }
    g_mat_engine_keys[t.key]++;
    Variant v{ vp, rs, build_pipeline(t), t.tex_used, t.layout };
    world_mesh(r, t.layout);
    resolve_textures(t.tex_used);
    if (v.np.pipe) { g_np_built++; m.ok = true; g_mat_ok++; } else g_np_failed++;
    m.variants.push_back(v);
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
struct NTex { uint32_t handle = 0; bool ok = false; };
std::map<TexKey, NTex> g_ntex;
unsigned long long g_ntex_bytes, g_ntex_fail, g_ntex_volume;
std::vector<uint8_t> g_staging;

/* The native texture for unit u (handle; 0 if it cannot be made), or -1 if it
 * is surface-backed. */
long long native_texture(const rsx_dsp_texture& t)
{
    const uint32_t base = t.format & 0x9Fu;   /* LN/UN modifier bits off */
    const bool compressed = base == 0x86u || base == 0x87u || base == 0x88u;   /* DXT1/23/45 */
    if (!compressed && rsx_draw_engine_surface_at(t.location, t.offset)) return -1;
    const uint32_t depth = (t.dimension == 3 && !t.cubemap) ? t.depth : 1u;
    if (depth > 1) { g_ntex_volume++; return 0; }
    const TexKey k{ t.location, t.offset, t.format, t.width << 16 | t.height, t.mipmaps, t.pitch, t.cubemap, t.remap & 0xFFFFu };
    auto it = g_ntex.find(k);
    if (it != g_ntex.end()) return it->second.ok ? it->second.handle : 0;
    NTex& n = g_ntex[k];
    rsx_tex_level lv[RSX_MAX_TEXTURE_LEVELS];
    const uint32_t nlv = rsx_texture_mip_chain(t.format, t.width, t.height, t.mipmaps, t.pitch, lv);
    if (!nlv || !lv[0].tl.face_bytes) { g_ntex_fail++; return 0; }
    const uint32_t faces = t.cubemap ? 6u : 1u;
    const uint32_t face_stride = t.cubemap ? rsx_texture_cube_face_stride(t.format, t.width, t.height, t.mipmaps, t.pitch) : 0u;
    const uint32_t ea = cellGcmResolveLocated(t.location == RSX_LOCATION_LOCAL, t.offset);
    if (!ea || ea >= 0xF0000000u) { g_ntex_fail++; return 0; }
    const rsx_draw_backend* be = rsx_draw_engine_backend();
    const uint32_t h = be->texture_create(be->user, rsx_draw_engine_texfmt(lv[0].tl.fmt), t.width, t.height, nlv, faces,
                                          t.remap & 0xFFFFu, t.format);
    if (!h) { g_ntex_fail++; return 0; }
    for (uint32_t f = 0; f < faces; f++) {
        const uint8_t* face = vm_base + ea + (size_t)f * face_stride;
        for (uint32_t m = 0; m < nlv; m++) {
            const rsx_tex_layout& tl = lv[m].tl;
            g_staging.resize((size_t)tl.dst_row_bytes * tl.rows);
            rsx_texture_decode(g_staging.data(), tl.dst_row_bytes, face + lv[m].offset, lv[m].w, lv[m].h, &tl,
                               rsx_texture_argb_is_rgba());
            be->texture_upload(be->user, h, f, m, lv[m].w, lv[m].h, g_staging.data(), tl.dst_row_bytes, tl.rows);
            g_ntex_bytes += (unsigned long long)tl.dst_row_bytes * tl.rows;
        }
    }
    n.handle = h; n.ok = true;
    return h;
}

/* A main-scene draw's textures, natively: how many draws could bind every
 * unit their program samples without the engine. */
unsigned long long g_tex_draws_native, g_tex_draws_surface, g_tex_draws_failed;
void resolve_textures(uint32_t tex_used)
{
    const rsx_dispatch* w = rsx_draw_engine_state();
    bool surface = false, failed = false;
    for (uint32_t u = 0; u < 16; u++) {
        if (!(tex_used >> u & 1u)) continue;
        rsx_dsp_texture t;
        rsx_dsp_get_texture(w, u, &t);
        if (!t.enabled) continue;
        long long r = native_texture(t);
        if (r < 0) {   /* the engine's render target: its own resolution, this draw */
            surface = true;
            r = rsx_draw_engine_texture_unit(u);
        }
        if (r == 0) failed = true;
    }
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
struct WMesh { VkBuffer vb = VK_NULL_HANDLE, ib = VK_NULL_HANDLE; uint32_t nidx = 0, nv = 0; bool ok = false; };
std::unordered_map<uint64_t, WMesh> g_wmeshes;
unsigned long long g_wmesh_bytes, g_wmesh_fail;

const uint8_t* fetch_ptr(void*, uint32_t location, uint32_t offset, uint32_t min_bytes)
{
    const uint32_t ea = cellGcmResolveLocated(location == RSX_LOCATION_LOCAL, offset);
    if (!ea || (uint64_t)ea + min_bytes > 0xF0000000ull) return nullptr;
    return vm_base + ea;
}

const WMesh* world_mesh(const Record& r, const rsx_vertex_layout_plan& layout)
{
    const uint64_t key = ((uint64_t)r.pos_ea << 32 | r.idx_ea) * 0x9E3779B97F4A7C15ull ^ ((uint64_t)layout.mask << 8 | layout.count);
    auto it = g_wmeshes.find(key);
    if (it != g_wmeshes.end()) return it->second.ok ? &it->second : nullptr;
    WMesh& m = g_wmeshes[key];
    if (!r.nidx || !layout.count || !layout.stride) { g_wmesh_fail++; return nullptr; }
    uint32_t maxi = 0;
    for (uint32_t i = 0; i < r.nidx; i++) maxi = std::max<uint32_t>(maxi, rd16(r.idx_ea + 2 * i));
    const uint32_t nv = maxi + 1;
    const rsx_dispatch* w = rsx_draw_engine_state();
    std::vector<rsx_vertex_ref> refs(nv);
    const uint32_t base = rsx_dsp_vertex_data_base_index(w);
    for (uint32_t i = 0; i < nv; i++) refs[i] = { i, base };
    static rsx_vertex_fetch_plan plan;
    rsx_vertex_fetch_plan_init(&plan, w, &layout, fetch_ptr, nullptr);
    rsx_vertex_fetch_plan_prepare(&plan, refs.data(), nv);
    VkDeviceMemory mem; void* p = nullptr;
    if (rsx_vk_native_host_buffer((unsigned long long)nv * layout.stride, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &m.vb, &mem, &p) ||
        !rsx_vertex_fetch_many(&plan, refs.data(), nv, (uint8_t*)p)) { g_wmesh_fail++; return nullptr; }
    if (r.term_slot < 16) {   /* the light term: computed in the shader, not stored */
        const int s = layout.slot_by_attr[r.term_slot];
        if (s >= 0) for (uint32_t i = 0; i < nv; i++) memset((uint8_t*)p + (size_t)i * layout.stride + 16u * s, 0, 16);
    }
    if (rsx_vk_native_host_buffer((unsigned long long)r.nidx * 2, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, &m.ib, &mem, &p)) { g_wmesh_fail++; return nullptr; }
    uint16_t* ix = (uint16_t*)p;
    for (uint32_t i = 0; i < r.nidx; i++) ix[i] = rd16(r.idx_ea + 2 * i);
    m.nidx = r.nidx; m.nv = nv; m.ok = true;
    g_wmesh_bytes += (unsigned long long)nv * layout.stride + r.nidx * 2;
    return &m;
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
    fprintf(stderr, "[materials] %zu identities; native pipelines built %llu, failed %llu, not translated %llu; "
            "%zu engine classes; per-draw check: %llu hits, %llu misses\n",
            g_mats.size(), g_np_built, g_np_failed, g_mat_fail_tr, g_mat_engine_keys.size(), g_var_hits, g_var_misses);
    texture_report();
}

/* The render pass left open between native draws on one target. */
struct Open { bool on = false; uint32_t handle = 0; rsx_vk_native_ctx ctx{}; VkPipeline pipe = VK_NULL_HANDLE; };
Open g_open;
std::thread::id g_walker;
unsigned long long g_passes;
/* The backend's VK_NATIVE_CLOSE: before it records anything else. */
void native_close()
{
    if (!g_open.on || std::this_thread::get_id() != g_walker) return;
    g_vk.CmdEndRenderPass(g_open.ctx.cmd);
    g_open.on = false;
}

/* Transform constant i, as the walker holds it (f32 bit patterns). */
const float* vc(int i) { return (const float*)rsx_draw_engine_state()->constants[i]; }

/* The engine's native hook (patch 0042): before the engine fetches the
 * geometry or looks up a pipeline. */
int native_draw(const rsx_engine_native_draw* d)
{
    const uint32_t id = g_armed;
    g_armed = 0;
    census(d, id != 0);
    if (g_mode == 3) return 0;   /* census only */
    if (g_mode == 4) {           /* materials: translation coverage only */
        if (id) material(d, g_rec[id & (kRecords - 1)]);
        texture_census(d);
        material_report();
        return 0;
    }
    g_offered++;
    if (g_walker == std::thread::id()) g_walker = std::this_thread::get_id();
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
    const bool cont = merge && !cmp && g_open.on && g_open.handle == d->depth_handle;
    rsx_vk_native_ctx cx;
    if (cont) cx = g_open.ctx;
    else if (rsx_vk_native_begin(d->depth_handle, &cx)) { g_declined++; return 0; }   /* closes an open pass */
    const rsx_vk_native_ctx* c = &cx;
    if (!vk_init(c)) return 0;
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
        VkRenderPassBeginInfo rbi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
        rbi.renderPass = rp; rbi.framebuffer = fb; rbi.renderArea = { { 0, 0 }, { c->depth_w, c->depth_h } };
        g_vk.CmdBeginRenderPass(c->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
        g_open.pipe = VK_NULL_HANDLE;
        g_passes++;
    }
    if (pipe != g_open.pipe) g_vk.CmdBindPipeline(c->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    const VkViewport vpt{ 0.0f, 0.0f, d->W, d->H, 0.0f, 1.0f };   /* as the engine sets it */
    g_vk.CmdSetViewport(c->cmd, 0, 1, &vpt);
    VkRect2D sc{ { (int32_t)std::min(d->scissor[0], c->depth_w), (int32_t)std::min(d->scissor[1], c->depth_h) }, { 0, 0 } };
    sc.extent.width = std::min(d->scissor[0] + d->scissor[2], c->depth_w) - (uint32_t)sc.offset.x;
    sc.extent.height = std::min(d->scissor[1] + d->scissor[3], c->depth_h) - (uint32_t)sc.offset.y;
    g_vk.CmdSetScissor(c->cmd, 0, 1, &sc);
    /* the backend's conversion: units count in the depth format's steps */
    g_vk.CmdSetDepthBias(c->cmd, d->depth_bits == 16u ? d->bias_units * 256.0f : d->bias_units, 0.0f, d->bias_slope);
    g_vk.CmdPushConstants(c->cmd, g_vk.layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 96, pc);
    const VkDeviceSize zero = 0;
    g_vk.CmdBindVertexBuffers(c->cmd, 0, 1, &m->vb, &zero);
    g_vk.CmdBindIndexBuffer(c->cmd, m->ib, 0, VK_INDEX_TYPE_UINT16);
    g_vk.CmdDrawIndexed(c->cmd, m->nidx, 1, 0, 0, 0);
    if (cmp || !merge) {
        g_vk.CmdEndRenderPass(c->cmd);
    } else {   /* left open for the next native draw on this target; the backend closes it */
        g_open.on = true; g_open.handle = d->depth_handle; g_open.ctx = cx; g_open.pipe = pipe;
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
        const char* e = getenv("HDFURY_NATIVE");
        g_mode = !e ? 0 : !strcmp(e, "shadow") ? 1 : !strcmp(e, "compare") ? 2 : !strcmp(e, "census") ? 3 : !strcmp(e, "materials") ? 4 : 0;
        if (g_mode) {
            g_prev_mobs = g_gcm_method_observer;
            g_gcm_method_observer = on_method;
            g_rsx_engine_native = native_draw;
            g_rsx_vk_native_close = native_close;
            fprintf(stderr, "[native] HDFURY_NATIVE=shadow: shadow-map draws rendered natively\n");
        }
    }
    return g_mode;
}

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
    r.mat_table = mat_table; r.mat_index = mat_index; r.variant = variant; r.term_slot = term_slot;
    if (!r.pos_ea || !r.idx_ea) return 0;
    return kMarkerTag | id;
}
