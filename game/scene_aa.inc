/*
 * scene_aa.inc -- edge smoothing of the 1080p scene (included by
 * native_render.cpp, inside its namespace).
 *
 * At 1080p the game renders its scene without antialiasing, into part of the
 * width, then stretches it into the display buffer and draws the HUD on top.
 * When the engine resolves that read of the scene (g_rsx_engine_scene_read,
 * patch 0045) it gets a smoothed 1920x1080 copy instead, already stretched, so
 * every scene draw is covered and the HUD is not touched. The copy is always
 * that size: the scene's width changes from frame to frame. HDFURY_AA=0 turns
 * it off.
 *
 * The filter is post-process edge smoothing on luma: where the local contrast
 * is high, find which way the edge runs, walk along it both ways to its ends,
 * and shift the sample across it by how far along the pixel is; plus a small
 * blend for single-pixel detail.
 */
const char* kAaVS = R"(
float4 main(uint id : SV_VertexID) : SV_Position {
    float2 u = float2((id << 1) & 2, id & 2);
    return float4(u * 2.0 - 1.0, 0.0, 1.0);
}
)";
const char* kAaPS = R"(
Texture2D<float4> src : register(t0);
SamplerState smp : register(s0);
[[vk::push_constant]] cbuffer PC { float4 pc; };   /* the part drawn: scale x, y; the last texel's centre x, y */
float4 tex(float2 uv) { return src.SampleLevel(smp, min(uv, pc.zw), 0); }
float lum(float2 uv) { return dot(tex(uv).rgb, float3(0.299, 0.587, 0.114)); }
float4 main(float4 pos : SV_Position) : SV_Target0 {
    uint w, h;
    src.GetDimensions(w, h);
    float2 px = float2(1.0 / (float)w, 1.0 / (float)h);
    float2 uv = pos.xy * px * pc.xy;   /* the output is the scene's size (1920x1080, or at the render scale) */
    float4 c = tex(uv);
    float lC = dot(c.rgb, float3(0.299, 0.587, 0.114));
    float lN = lum(uv + px * float2(0, -1)), lS = lum(uv + px * float2(0, 1));
    float lW = lum(uv + px * float2(-1, 0)), lE = lum(uv + px * float2(1, 0));
    float hi = max(lC, max(max(lN, lS), max(lW, lE)));
    float lo = min(lC, min(min(lN, lS), min(lW, lE)));
    float range = hi - lo;
    if (range < max(0.04, hi * 0.125)) return c;
    float lNW = lum(uv + px * float2(-1, -1)), lNE = lum(uv + px * float2(1, -1));
    float lSW = lum(uv + px * float2(-1, 1)), lSE = lum(uv + px * float2(1, 1));
    float across_y = abs(lNW + lSW - 2.0 * lW) + 2.0 * abs(lN + lS - 2.0 * lC) + abs(lNE + lSE - 2.0 * lE);
    float across_x = abs(lNW + lNE - 2.0 * lN) + 2.0 * abs(lW + lE - 2.0 * lC) + abs(lSW + lSE - 2.0 * lS);
    bool horizontal = across_y >= across_x;
    float lA = horizontal ? lN : lW, lB = horizontal ? lS : lE;
    float gA = abs(lA - lC), gB = abs(lB - lC);
    float2 side = horizontal ? float2(0, px.y) : float2(px.x, 0);
    float edge;
    if (gA >= gB) { side = -side; edge = 0.5 * (lC + lA); } else { edge = 0.5 * (lC + lB); }
    float stop = max(gA, gB) * 0.25;
    float2 along = horizontal ? float2(px.x, 0) : float2(0, px.y);
    float2 p0 = uv + side * 0.5, p1 = p0;
    float e0 = 0.0, e1 = 0.0, d0 = 0.0, d1 = 0.0;
    bool f0 = false, f1 = false;
    for (int i = 0; i < 10; i++) {
        float s = i < 4 ? 1.0 : (i < 8 ? 2.0 : 4.0);
        if (!f0) { p0 -= along * s; d0 += s; e0 = lum(p0) - edge; f0 = abs(e0) >= stop; }
        if (!f1) { p1 += along * s; d1 += s; e1 = lum(p1) - edge; f1 = abs(e1) >= stop; }
        if (f0 && f1) break;
    }
    bool near0 = d0 < d1;
    bool turns = ((near0 ? e0 : e1) < 0.0) != (lC - edge < 0.0);
    float off = turns ? 0.5 - min(d0, d1) / (d0 + d1) : 0.0;
    float avg = (2.0 * (lN + lS + lW + lE) + lNW + lNE + lSW + lSE) / 12.0;
    float sub = smoothstep(0.0, 1.0, saturate(abs(avg - lC) / range));
    off = max(off, sub * sub * 0.5);
    return float4(tex(uv + side * off).rgb, c.a);
}
)";

struct Aa {
    bool ready = false, failed = false;
    PFN_vkCmdDraw CmdDraw;
    VkDescriptorSetLayout sl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkSampler samp = VK_NULL_HANDLE;
    VkRenderPass rp = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    std::map<VkImageView, VkDescriptorSet> sets;
    uint32_t out = 0;                          /* the smoothed copy (an engine target, 1920x1080) */
    VkFramebuffer fb = VK_NULL_HANDLE;
    uint32_t src = 0, w = 0, h = 0; uint64_t serial = 0;   /* what it is a copy of */
} g_aa_live;
/* the renderer's; the shader catalogue describes the pipeline with one of its own */
thread_local Aa* t_aa = &g_aa_live;
#define g_aa (*t_aa)

/* What stopped it (once): the scene is then left as the game drew it. */
bool aa_fail(const char* what)
{
    static int logs;
    if (logs++ < 4) fprintf(stderr, "[aa] off: %s\n", what);
    return false;
}

bool aa_init(const rsx_vk_native_ctx* c)
{
    if (g_aa.ready || g_aa.failed) return g_aa.ready;
    g_aa.failed = true;
    if (!nvk_init(c)) return aa_fail("Vulkan setup");
    auto gdpa = (PFN_vkGetDeviceProcAddr)c->get_instance_proc(c->instance, "vkGetDeviceProcAddr");
    g_aa.CmdDraw = (PFN_vkCmdDraw)gdpa(c->device, "vkCmdDraw");
    auto mksamp = (PFN_vkCreateSampler)gdpa(c->device, "vkCreateSampler");
    if (!g_aa.CmdDraw || !mksamp) return aa_fail("entry points");
    VkSamplerCreateInfo si{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (mksamp(c->device, &si, nullptr, &g_aa.samp) != VK_SUCCESS) return aa_fail("sampler");
    VkDescriptorSetLayoutBinding b[2] = {   /* where the HLSL compiler puts t0 and s0 */
        { 16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr },
        { 48, VK_DESCRIPTOR_TYPE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr } };
    VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    li.bindingCount = 2; li.pBindings = b;
    if (g_nvk.CreateDescriptorSetLayout(g_vk.dev, &li, nullptr, &g_aa.sl) != VK_SUCCESS) return aa_fail("set layout");
    VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = 1; pli.pSetLayouts = &g_aa.sl;
    const VkPushConstantRange pcr{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
    pli.pushConstantRangeCount = 1; pli.pPushConstantRanges = &pcr;
    if (g_vk.CreatePipelineLayout(g_vk.dev, &pli, nullptr, &g_aa.pl) != VK_SUCCESS) return aa_fail("pipeline layout");
    VkDescriptorPoolSize ps[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 64 }, { VK_DESCRIPTOR_TYPE_SAMPLER, 64 } };
    VkDescriptorPoolCreateInfo pi{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT; pi.maxSets = 64; pi.poolSizeCount = 2; pi.pPoolSizes = ps;
    if (g_nvk.CreateDescriptorPool(g_vk.dev, &pi, nullptr, &g_aa.pool) != VK_SUCCESS) return aa_fail("pool");
    VkAttachmentDescription a{};
    a.format = c->color_format; a.samples = VK_SAMPLE_COUNT_1_BIT;
    a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    a.initialLayout = a.finalLayout = VK_IMAGE_LAYOUT_GENERAL;
    VkAttachmentReference cr{ 0, VK_IMAGE_LAYOUT_GENERAL };
    VkSubpassDescription sp{};
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS; sp.colorAttachmentCount = 1; sp.pColorAttachments = &cr;
    VkRenderPassCreateInfo rpi{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpi.attachmentCount = 1; rpi.pAttachments = &a; rpi.subpassCount = 1; rpi.pSubpasses = &sp;
    if (g_vk.CreateRenderPass(g_vk.dev, &rpi, nullptr, &g_aa.rp) != VK_SUCCESS) return aa_fail("render pass");
    VkShaderModule vs = module_from(kAaVS, RSX_SHADER_STAGE_VERTEX), fs = module_from(kAaPS, RSX_SHADER_STAGE_FRAGMENT);
    if (!vs || !fs) { fprintf(stderr, "[aa] shader did not compile (vertex %d, fragment %d)\n", vs != 0, fs != 0); return false; }
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = 1; vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL; rs.cullMode = VK_CULL_MODE_NONE; rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = 1; cb.pAttachments = &ba;
    const VkDynamicState ds[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = 2; dy.pDynamicStates = ds;
    VkGraphicsPipelineCreateInfo gi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gi.stageCount = 2; gi.pStages = st; gi.pVertexInputState = &vi; gi.pInputAssemblyState = &ia; gi.pViewportState = &vp;
    gi.pRasterizationState = &rs; gi.pMultisampleState = &ms; gi.pColorBlendState = &cb; gi.pDynamicState = &dy;
    gi.layout = g_aa.pl; gi.renderPass = g_aa.rp;
    const VkResult r = g_vk.CreateGraphicsPipelines(g_vk.dev, g_vk.cache, 1, &gi, nullptr, &g_aa.pipe);
    rsx_vulkan_backend_pipeline_cache_built();   /* saved with the backend's */
    g_nvk.DestroyShaderModule(g_vk.dev, vs, nullptr);
    g_nvk.DestroyShaderModule(g_vk.dev, fs, nullptr);
    if (r != VK_SUCCESS) return aa_fail("pipeline");
    g_aa.failed = false; g_aa.ready = true;
    if (t_aa == &g_aa_live) fprintf(stderr, "[aa] scene edge smoothing on\n");
    return true;
}

/* A view has been destroyed: whatever of ours names it goes (drop_view). */
void aa_drop_view(VkImageView dead, bool all)
{
    for (auto it = g_aa.sets.begin(); it != g_aa.sets.end();) {
        if (all || it->first == dead) { bury(it->second, g_aa.pool, VK_NULL_HANDLE); it = g_aa.sets.erase(it); }
        else ++it;
    }
}

/* The engine's hook: the current draw (into *sf) reads the top-left w x h of
 * target `src` (tw x th), last written at `serial`. The target to read instead,
 * or 0. */
uint32_t aa_scene_read(uint32_t src, uint32_t tw, uint32_t th, uint32_t w, uint32_t h, uint64_t serial, const rsx_dsp_surface* sf)
{
    if (getenv("HDFURY_AA_LOG")) {
        static std::set<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t, uint32_t>> seen;
        if (seen.size() < 40 && seen.insert(std::make_tuple(src, w, h, sf->clip_w, sf->clip_h)).second)
            fprintf(stderr, "[aa] read of target %u (%ux%u) by a draw into %08X %ux%u\n", src, w, h, sf->color_offset[0], sf->clip_w, sf->clip_h);
    }
    if (h != 1080 || th != 1080 || w < 960 || w > tw || sf->clip_w != 1920 || sf->clip_h != 1080) return 0;   /* the scene, into the display buffer */
    if (g_aa.failed || src == g_aa.out) return 0;
    if (g_aa.out && g_aa.src == src && g_aa.serial == serial && g_aa.w == w && g_aa.h == h) return g_aa.out;
    if (getenv("HDFURY_SCALE_LOG")) { static int n; if (n++ < 3) fprintf(stderr, "[render scale] aa reads target %u (%ux%u), %ux%u of it\n", src, tw, th, w, h); }
    sync_views();
    const VkImageView view = rsx_vk_native_texture_view(src, 0);
    const rsx_draw_backend* be = rsx_draw_engine_backend();
    if (!view || !be) { aa_fail("no view of the scene"); return 0; }
    if (!g_aa.out) {
        g_aa.out = be->color_target_create(be->user, RSX_BE_FMT_R8G8B8A8, 1920, 1080, nullptr, 0);
        if (!g_aa.out) { g_aa.failed = true; aa_fail("no target"); return 0; }
    }
    rsx_vk_native_ctx c;
    if (rsx_vk_native_begin_color(g_aa.out, &c)) { aa_fail("cannot record"); return 0; }
    if (!aa_init(&c)) return 0;
    if (!g_aa.fb) {
        VkFramebufferCreateInfo fi{ VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fi.renderPass = g_aa.rp; fi.attachmentCount = 1; fi.pAttachments = c.color_view; fi.width = c.w; fi.height = c.h; fi.layers = 1;   /* 1920x1080, or at the render scale */
        if (g_vk.CreateFramebuffer(g_vk.dev, &fi, nullptr, &g_aa.fb) != VK_SUCCESS) { g_aa.fb = VK_NULL_HANDLE; return 0; }
    }
    VkDescriptorSet& set = g_aa.sets[view];
    if (!set) {
        VkDescriptorSetAllocateInfo ai{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        ai.descriptorPool = g_aa.pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &g_aa.sl;
        if (g_nvk.AllocateDescriptorSets(g_vk.dev, &ai, &set) != VK_SUCCESS) { g_aa.sets.erase(view); return 0; }
        VkDescriptorImageInfo ii{ VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL }, si{ g_aa.samp, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED };
        VkWriteDescriptorSet wr[2]{};
        wr[0].sType = wr[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wr[0].dstSet = wr[1].dstSet = set; wr[0].dstBinding = 16; wr[1].dstBinding = 48;
        wr[0].descriptorCount = wr[1].descriptorCount = 1;
        wr[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; wr[0].pImageInfo = &ii;
        wr[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER; wr[1].pImageInfo = &si;
        g_nvk.UpdateDescriptorSets(g_vk.dev, 2, wr, 0, nullptr);
    }
    barrier_all(c.cmd);
    VkRenderPassBeginInfo rbi{ VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rbi.renderPass = g_aa.rp; rbi.framebuffer = g_aa.fb; rbi.renderArea = { { 0, 0 }, { c.w, c.h } };
    g_vk.CmdBeginRenderPass(c.cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    g_vk.CmdBindPipeline(c.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_aa.pipe);
    const VkViewport vpt{ 0.0f, 0.0f, (float)c.w, (float)c.h, 0.0f, 1.0f };
    const VkRect2D sc{ { 0, 0 }, { c.w, c.h } };
    const float pc[4] = { (float)w / tw, (float)h / th, (w - 0.5f) / tw, (h - 0.5f) / th };
    g_vk.CmdPushConstants(c.cmd, g_aa.pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, pc);
    g_vk.CmdSetViewport(c.cmd, 0, 1, &vpt);
    g_vk.CmdSetScissor(c.cmd, 0, 1, &sc);
    g_nvk.CmdBindDescriptorSets(c.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_aa.pl, 0, 1, &set, 0, nullptr);
    g_aa.CmdDraw(c.cmd, 3, 1, 0, 0);
    g_vk.CmdEndRenderPass(c.cmd);
    barrier_all(c.cmd);
    rsx_vk_native_done();
    g_aa.src = src; g_aa.serial = serial; g_aa.w = w; g_aa.h = h;
    return g_aa.out;
}
