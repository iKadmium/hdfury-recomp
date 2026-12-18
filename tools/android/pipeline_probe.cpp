// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * pipeline_probe -- build one graphics pipeline from a vertex and a fragment
 * shader on an Android device's Vulkan driver, outside the game, to find
 * shaders that break the driver's compiler (developer tool).
 *
 *   pipeline_probe <vs.hlsl|vs.spv> <fs.hlsl|fs.spv>
 *
 * .hlsl is translated as the game translates it (libs/video/rsx_shader_spirv.cpp:
 * the same glslang, the same options); .spv is used as is. The pipeline's
 * layout, vertex input and render pass come from the shaders themselves: each
 * descriptor at its set/binding with its type and array size, each vertex
 * input a float4 in one interleaved buffer, each fragment output an RGBA8
 * target. Exit 0: the driver built it. A crash in the driver kills this
 * process instead of the game (exit status 139 from adb shell).
 *
 * Build and run: tools/android/probe.sh (in the dev container and over adb).
 */
#include <vulkan/vulkan.h>

#include <glslang/Public/ShaderLang.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/SPIRV/GlslangToSpv.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

bool ends_with(const std::string& s, const char* t)
{
    const size_t n = strlen(t);
    return s.size() >= n && s.compare(s.size() - n, n, t) == 0;
}

std::string read_file(const char* path)
{
    std::string s;
    if (FILE* f = fopen(path, "rb")) {
        char b[65536];
        size_t n;
        while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
        fclose(f);
    }
    return s;
}

bool translate(const std::string& hlsl, bool vertex, std::vector<unsigned>& spv)
{
    static bool init = glslang::InitializeProcess();
    (void)init;
    const EShLanguage lang = vertex ? EShLangVertex : EShLangFragment;
    const EShMessages msgs = (EShMessages)(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl);
    glslang::TShader sh(lang);
    const char* str[1] = { hlsl.c_str() };
    sh.setStrings(str, 1);
    sh.setEnvInput(glslang::EShSourceHlsl, lang, glslang::EShClientVulkan, 100);
    sh.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_0);
    sh.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_0);
    sh.setPreamble("#define RSX_FRAGCOORD_W_IS_RCP 1\n");
    sh.setEntryPoint("main");
    sh.setAutoMapBindings(true);
    sh.setAutoMapLocations(true);
    sh.setShiftBinding(glslang::EResTexture, 16);
    sh.setShiftBinding(glslang::EResSampler, 48);
    if (vertex) sh.setInvertY(true);
    if (!sh.parse(GetDefaultResources(), 100, false, msgs)) { fprintf(stderr, "parse: %s\n", sh.getInfoLog()); return false; }
    glslang::TProgram p;
    p.addShader(&sh);
    if (!p.link(msgs) || !p.mapIO()) { fprintf(stderr, "link: %s\n", p.getInfoLog()); return false; }
    glslang::SpvOptions o;
    o.disableOptimizer = false;
    glslang::GlslangToSpv(*p.getIntermediate(lang), spv, &o);
    return !spv.empty();
}

bool load(const char* path, bool vertex, std::vector<unsigned>& spv)
{
    const std::string s = read_file(path);
    if (s.empty()) { fprintf(stderr, "%s: cannot read\n", path); return false; }
    if (ends_with(path, ".spv")) {
        spv.resize(s.size() / 4);
        memcpy(spv.data(), s.data(), spv.size() * 4);
        return true;
    }
    return translate(s, vertex, spv);
}

/* What a pipeline needs to know about a shader, read from its SPIR-V. */
struct Desc { VkDescriptorType type; uint32_t count; };
struct Refl {
    std::map<std::pair<uint32_t, uint32_t>, Desc> desc;   /* (set, binding) */
    std::vector<uint32_t> inputs, outputs;                 /* locations */
};

void reflect(const std::vector<unsigned>& w, Refl& r)
{
    std::map<uint32_t, uint32_t> binding, set, location, constant;
    std::map<uint32_t, uint32_t> ptr_to, ptr_sc;           /* pointer type -> pointee, storage class */
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> arr; /* array type -> (element, length id) */
    std::map<uint32_t, int> kind;                          /* 1 image, 2 sampler, 3 sampled image, 4 struct */
    std::map<uint32_t, uint32_t> image_sampled;            /* image type -> Sampled operand */
    std::set<uint32_t> builtin;
    struct Var { uint32_t type, id, sc; };
    std::vector<Var> vars;
    for (size_t i = 5; i < w.size();) {
        const uint32_t op = w[i] & 0xFFFF, n = w[i] >> 16;
        if (!n) break;
        const uint32_t* a = &w[i + 1];
        switch (op) {
        case 71:   /* OpDecorate */
            if (a[1] == 33) binding[a[0]] = a[2];
            else if (a[1] == 34) set[a[0]] = a[2];
            else if (a[1] == 30) location[a[0]] = a[2];
            else if (a[1] == 11) builtin.insert(a[0]);
            break;
        case 43: constant[a[1]] = a[2]; break;                       /* OpConstant */
        case 32: ptr_sc[a[0]] = a[1]; ptr_to[a[0]] = a[2]; break;    /* OpTypePointer */
        case 28: arr[a[0]] = { a[1], a[2] }; break;                  /* OpTypeArray */
        case 29: arr[a[0]] = { a[1], 0 }; break;                     /* OpTypeRuntimeArray */
        case 25: kind[a[0]] = 1; image_sampled[a[0]] = a[6]; break;  /* OpTypeImage */
        case 26: kind[a[0]] = 2; break;                              /* OpTypeSampler */
        case 27: kind[a[0]] = 3; break;                              /* OpTypeSampledImage */
        case 30: kind[a[0]] = 4; break;                              /* OpTypeStruct */
        case 59: vars.push_back({ a[0], a[1], a[2] }); break;        /* OpVariable */
        default: break;
        }
        i += n;
    }
    for (const Var& v : vars) {
        if (v.sc == 1 || v.sc == 3) {   /* Input, Output */
            if (builtin.count(v.id) || !location.count(v.id)) continue;
            (v.sc == 1 ? r.inputs : r.outputs).push_back(location[v.id]);
            continue;
        }
        if (!binding.count(v.id)) continue;
        uint32_t t = ptr_to[v.type], count = 1;
        if (arr.count(t)) { count = arr[t].second ? constant[arr[t].second] : 1; t = arr[t].first; }
        VkDescriptorType dt = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        switch (kind[t]) {
        case 1: dt = image_sampled[t] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE; break;
        case 2: dt = VK_DESCRIPTOR_TYPE_SAMPLER; break;
        case 3: dt = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; break;
        default: dt = v.sc == 12 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER; break;
        }
        r.desc[{ set.count(v.id) ? set[v.id] : 0, binding[v.id] }] = { dt, count };
    }
}

#define CHECK(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { fprintf(stderr, "%s: %d\n", #x, (int)_r); return 2; } } while (0)

}  // namespace

int main(int argc, char** argv)
{
    if (argc < 3) { fprintf(stderr, "usage: %s <vs.hlsl|vs.spv> <fs.hlsl|fs.spv>\n", argv[0]); return 64; }
    std::vector<unsigned> vs, fs;
    if (!load(argv[1], true, vs) || !load(argv[2], false, fs)) return 3;
    Refl rv, rf;
    reflect(vs, rv);
    reflect(fs, rf);
    std::map<std::pair<uint32_t, uint32_t>, Desc> desc = rv.desc;
    for (auto& [k, d] : rf.desc) desc[k] = d;
    printf("vs %zu words, %zu inputs; fs %zu words, %zu outputs; %zu descriptors\n",
           vs.size(), rv.inputs.size(), fs.size(), rf.outputs.size(), desc.size());

    VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.pApplicationInfo = &app;
    VkInstance inst;
    CHECK(vkCreateInstance(&ici, nullptr, &inst));
    uint32_t n = 1;
    VkPhysicalDevice pd;
    vkEnumeratePhysicalDevices(inst, &n, &pd);
    VkPhysicalDeviceProperties pp;
    vkGetPhysicalDeviceProperties(pd, &pp);
    printf("device: %s, driver 0x%x\n", pp.deviceName, pp.driverVersion);
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    VkPhysicalDeviceFeatures have, want{};
    vkGetPhysicalDeviceFeatures(pd, &have);
    want.shaderClipDistance = have.shaderClipDistance;
    want.independentBlend = have.independentBlend;
    VkDeviceCreateInfo dci{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &want;
    VkDevice dev;
    CHECK(vkCreateDevice(pd, &dci, nullptr, &dev));

    std::map<uint32_t, std::vector<VkDescriptorSetLayoutBinding>> sets;
    for (auto& [k, d] : desc)
        sets[k.first].push_back({ k.second, d.type, d.count, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, nullptr });
    uint32_t nsets = sets.empty() ? 0 : sets.rbegin()->first + 1;
    std::vector<VkDescriptorSetLayout> dsl(nsets);
    for (uint32_t s = 0; s < nsets; s++) {
        VkDescriptorSetLayoutCreateInfo li{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        li.bindingCount = (uint32_t)sets[s].size();
        li.pBindings = sets[s].data();
        CHECK(vkCreateDescriptorSetLayout(dev, &li, nullptr, &dsl[s]));
    }
    VkPipelineLayoutCreateInfo pli{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = nsets;
    pli.pSetLayouts = dsl.data();
    VkPipelineLayout pl;
    CHECK(vkCreatePipelineLayout(dev, &pli, nullptr, &pl));

    const uint32_t nout = rf.outputs.empty() ? 1 : (uint32_t)rf.outputs.size();
    std::vector<VkAttachmentDescription> att(nout);
    std::vector<VkAttachmentReference> ref(nout);
    for (uint32_t i = 0; i < nout; i++) {
        att[i] = { 0, VK_FORMAT_R8G8B8A8_UNORM, VK_SAMPLE_COUNT_1_BIT, VK_ATTACHMENT_LOAD_OP_LOAD, VK_ATTACHMENT_STORE_OP_STORE,
                   VK_ATTACHMENT_LOAD_OP_DONT_CARE, VK_ATTACHMENT_STORE_OP_DONT_CARE,
                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        ref[i] = { i, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    }
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = nout;
    sub.pColorAttachments = ref.data();
    VkRenderPassCreateInfo rpi{ VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
    rpi.attachmentCount = nout;
    rpi.pAttachments = att.data();
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    VkRenderPass rp;
    CHECK(vkCreateRenderPass(dev, &rpi, nullptr, &rp));

    VkShaderModule mod[2];
    for (int i = 0; i < 2; i++) {
        const std::vector<unsigned>& c = i ? fs : vs;
        VkShaderModuleCreateInfo smi{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        smi.codeSize = c.size() * 4;
        smi.pCode = c.data();
        CHECK(vkCreateShaderModule(dev, &smi, nullptr, &mod[i]));
    }
    VkPipelineShaderStageCreateInfo st[2]{};
    for (int i = 0; i < 2; i++) {
        st[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        st[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        st[i].module = mod[i];
        st[i].pName = "main";
    }
    const uint32_t nin = (uint32_t)rv.inputs.size();
    VkVertexInputBindingDescription vb{ 0, 16u * (nin ? nin : 1), VK_VERTEX_INPUT_RATE_VERTEX };
    std::vector<VkVertexInputAttributeDescription> va;
    for (uint32_t i = 0; i < nin; i++) va.push_back({ rv.inputs[i], 0, VK_FORMAT_R32G32B32A32_SFLOAT, 16u * i });
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = nin;
    vi.pVertexAttributeDescriptions = va.data();
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    std::vector<VkPipelineColorBlendAttachmentState> cba(nout);
    for (auto& c : cba) c = { VK_FALSE, {}, {}, {}, {}, {}, {}, 0xF };
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = nout;
    cb.pAttachments = cba.data();
    VkDynamicState dyn[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gpi{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gpi.stageCount = 2;
    gpi.pStages = st;
    gpi.pVertexInputState = &vi;
    gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vp;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    gpi.pColorBlendState = &cb;
    gpi.pDynamicState = &ds;
    gpi.layout = pl;
    gpi.renderPass = rp;
    printf("building the pipeline...\n");
    fflush(stdout);
    VkPipeline pipe;
    const VkResult r = vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipe);
    printf("vkCreateGraphicsPipelines: %d\n", (int)r);
    return r == VK_SUCCESS ? 0 : 1;
}
