// SPDX-License-Identifier: GPL-3.0-or-later
#include "render_vk.h"

#include <RmlUi/Core/Log.h>

#include <algorithm>
#include <cstring>

#include "ui_frag_spv.h"
#include "ui_vert_spv.h"

namespace hdfury::ui {

namespace {
struct Push {
    float mvp[16];
    float translate[2];
};
}  // namespace

uint32_t VkRenderer::memory_type(uint32_t bits, VkMemoryPropertyFlags want) const
{
    for (uint32_t i = 0; i < t_.mem_props.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (t_.mem_props.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

bool VkRenderer::make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, const void* data, Buffer* out)
{
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = size ? size : 4;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vk_->vkCreateBuffer(t_.device, &bi, nullptr, &out->buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req;
    vk_->vkGetBufferMemoryRequirements(t_.device, out->buf, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX || vk_->vkAllocateMemory(t_.device, &ai, nullptr, &out->mem) != VK_SUCCESS) {
        vk_->vkDestroyBuffer(t_.device, out->buf, nullptr);
        out->buf = VK_NULL_HANDLE;
        return false;
    }
    vk_->vkBindBufferMemory(t_.device, out->buf, out->mem, 0);
    if (data && size) {
        void* p = nullptr;
        vk_->vkMapMemory(t_.device, out->mem, 0, size, 0, &p);
        std::memcpy(p, data, (size_t)size);
        vk_->vkUnmapMemory(t_.device, out->mem);
    }
    return true;
}

void VkRenderer::free_buffer(Buffer& b)
{
    if (b.buf) vk_->vkDestroyBuffer(t_.device, b.buf, nullptr);
    if (b.mem) vk_->vkFreeMemory(t_.device, b.mem, nullptr);
    b = {};
}

bool VkRenderer::init(const RenderTarget& target)
{
    t_ = target;
    vk_ = target.vk;
    dead_geometry_.assign(t_.frames_in_flight, {});
    dead_textures_.assign(t_.frames_in_flight, {});

    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo dli{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dli.bindingCount = 1;
    dli.pBindings = &b;
    if (vk_->vkCreateDescriptorSetLayout(t_.device, &dli, nullptr, &dsl_) != VK_SUCCESS) return false;
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1024};
    VkDescriptorPoolCreateInfo dpi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    dpi.maxSets = 1024;
    dpi.poolSizeCount = 1;
    dpi.pPoolSizes = &ps;
    if (vk_->vkCreateDescriptorPool(t_.device, &dpi, nullptr, &dpool_) != VK_SUCCESS) return false;

    VkPushConstantRange pr{VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(Push)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &dsl_;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pr;
    if (vk_->vkCreatePipelineLayout(t_.device, &pli, nullptr, &layout_) != VK_SUCCESS) return false;

    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo smi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smi.codeSize = sizeof ui_vert_spv;
    smi.pCode = ui_vert_spv;
    vk_->vkCreateShaderModule(t_.device, &smi, nullptr, &vs);
    smi.codeSize = sizeof ui_frag_spv;
    smi.pCode = ui_frag_spv;
    vk_->vkCreateShaderModule(t_.device, &smi, nullptr, &fs);
    VkPipelineShaderStageCreateInfo st[2]{};
    st[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
    st[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr};

    VkVertexInputBindingDescription vb{0, sizeof(Rml::Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription va[3] = {
        {0, 0, VK_FORMAT_R32G32_SFLOAT, (uint32_t)offsetof(Rml::Vertex, position)},
        {1, 0, VK_FORMAT_R8G8B8A8_UNORM, (uint32_t)offsetof(Rml::Vertex, colour)},
        {2, 0, VK_FORMAT_R32G32_SFLOAT, (uint32_t)offsetof(Rml::Vertex, tex_coord)},
    };
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vi.vertexBindingDescriptionCount = 1;
    vi.pVertexBindingDescriptions = &vb;
    vi.vertexAttributeDescriptionCount = 3;
    vi.pVertexAttributeDescriptions = va;
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vps.viewportCount = 1;
    vps.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState ba{};
    ba.blendEnable = VK_TRUE;   /* premultiplied alpha, as RmlUi produces */
    ba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.colorBlendOp = VK_BLEND_OP_ADD;
    ba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    ba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    ba.alphaBlendOp = VK_BLEND_OP_ADD;
    ba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cbs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cbs.attachmentCount = 1;
    cbs.pAttachments = &ba;
    const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gpi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    gpi.stageCount = 2;
    gpi.pStages = st;
    gpi.pVertexInputState = &vi;
    gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vps;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    gpi.pColorBlendState = &cbs;
    gpi.pDynamicState = &ds;
    gpi.layout = layout_;
    gpi.renderPass = t_.render_pass;
    const VkResult pr_ok = vk_->vkCreateGraphicsPipelines(t_.device, VK_NULL_HANDLE, 1, &gpi, nullptr, &pipeline_);
    vk_->vkDestroyShaderModule(t_.device, vs, nullptr);
    vk_->vkDestroyShaderModule(t_.device, fs, nullptr);
    if (pr_ok != VK_SUCCESS) return false;

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_LINEAR;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (vk_->vkCreateSampler(t_.device, &sci, nullptr, &sampler_) != VK_SUCCESS) return false;

    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    cpi.queueFamilyIndex = t_.queue_family;
    if (vk_->vkCreateCommandPool(t_.device, &cpi, nullptr, &upload_pool_) != VK_SUCCESS) return false;

    const Rml::byte white[4] = {255, 255, 255, 255};
    white_ = make_texture(white, 1, 1);
    return white_ != nullptr;
}

void VkRenderer::collect(uint32_t slot)
{
    for (Geometry* g : dead_geometry_[slot]) {
        free_buffer(g->vb);
        free_buffer(g->ib);
        delete g;
    }
    dead_geometry_[slot].clear();
    for (Texture* t : dead_textures_[slot]) free_texture(t);
    dead_textures_[slot].clear();
}

void VkRenderer::shutdown()
{
    if (!t_.device) return;
    vk_->vkDeviceWaitIdle(t_.device);
    for (uint32_t s = 0; s < dead_geometry_.size(); s++) collect(s);
    if (white_) free_texture(white_);
    white_ = nullptr;
    if (upload_pool_) vk_->vkDestroyCommandPool(t_.device, upload_pool_, nullptr);
    if (sampler_) vk_->vkDestroySampler(t_.device, sampler_, nullptr);
    if (pipeline_) vk_->vkDestroyPipeline(t_.device, pipeline_, nullptr);
    if (layout_) vk_->vkDestroyPipelineLayout(t_.device, layout_, nullptr);
    if (dpool_) vk_->vkDestroyDescriptorPool(t_.device, dpool_, nullptr);
    if (dsl_) vk_->vkDestroyDescriptorSetLayout(t_.device, dsl_, nullptr);
    upload_pool_ = VK_NULL_HANDLE;
    sampler_ = VK_NULL_HANDLE;
    pipeline_ = VK_NULL_HANDLE;
    layout_ = VK_NULL_HANDLE;
    dpool_ = VK_NULL_HANDLE;
    dsl_ = VK_NULL_HANDLE;
    t_.device = VK_NULL_HANDLE;
}

void VkRenderer::begin_frame(VkCommandBuffer cb, VkExtent2D extent, uint32_t slot)
{
    cb_ = cb;
    extent_ = extent;
    slot_ = slot;
    collect(slot);
    /* Pixels (y down) to Vulkan clip space (y down too). */
    projection_ = Rml::Matrix4f::ProjectOrtho(0.0f, (float)extent.width, 0.0f, (float)extent.height, -10000.0f, 10000.0f);
    has_transform_ = false;
    scissor_on_ = false;
    vk_->vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
    VkViewport vp{0.0f, 0.0f, (float)extent.width, (float)extent.height, 0.0f, 1.0f};
    vk_->vkCmdSetViewport(cb, 0, 1, &vp);
    apply_scissor();
}

void VkRenderer::apply_scissor()
{
    VkRect2D r{{0, 0}, extent_};
    if (scissor_on_) {
        const int x0 = std::max(0, scissor_.Left()), y0 = std::max(0, scissor_.Top());
        const int x1 = std::min((int)extent_.width, scissor_.Right()), y1 = std::min((int)extent_.height, scissor_.Bottom());
        r.offset = {x0, y0};
        r.extent = {(uint32_t)std::max(0, x1 - x0), (uint32_t)std::max(0, y1 - y0)};
    }
    if (cb_) vk_->vkCmdSetScissor(cb_, 0, 1, &r);
}

Rml::CompiledGeometryHandle VkRenderer::CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices)
{
    auto* g = new Geometry;
    if (!make_buffer(vertices.size() * sizeof(Rml::Vertex), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, vertices.data(), &g->vb) ||
        !make_buffer(indices.size() * sizeof(int), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indices.data(), &g->ib)) {
        free_buffer(g->vb);
        free_buffer(g->ib);
        delete g;
        return 0;
    }
    g->index_count = (uint32_t)indices.size();
    return (Rml::CompiledGeometryHandle)g;
}

void VkRenderer::RenderGeometry(Rml::CompiledGeometryHandle handle, Rml::Vector2f translation, Rml::TextureHandle texture)
{
    auto* g = (Geometry*)handle;
    if (!cb_ || !g || !g->index_count) return;
    const Texture* t = texture ? (const Texture*)texture : white_;
    Push p;
    const Rml::Matrix4f m = has_transform_ ? projection_ * transform_ : projection_;
    std::memcpy(p.mvp, m.data(), sizeof p.mvp);
    p.translate[0] = translation.x;
    p.translate[1] = translation.y;
    vk_->vkCmdPushConstants(cb_, layout_, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof p, &p);
    vk_->vkCmdBindDescriptorSets(cb_, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &t->set, 0, nullptr);
    const VkDeviceSize off = 0;
    vk_->vkCmdBindVertexBuffers(cb_, 0, 1, &g->vb.buf, &off);
    vk_->vkCmdBindIndexBuffer(cb_, g->ib.buf, 0, VK_INDEX_TYPE_UINT32);
    vk_->vkCmdDrawIndexed(cb_, g->index_count, 1, 0, 0, 0);
}

void VkRenderer::ReleaseGeometry(Rml::CompiledGeometryHandle handle)
{
    if (handle) dead_geometry_[slot_].push_back((Geometry*)handle);
}

VkRenderer::Texture* VkRenderer::make_texture(const Rml::byte* rgba, int w, int h)
{
    auto* t = new Texture;
    VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM;
    ii.extent = {(uint32_t)w, (uint32_t)h, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vk_->vkCreateImage(t_.device, &ii, nullptr, &t->img) != VK_SUCCESS) { delete t; return nullptr; }
    VkMemoryRequirements req;
    vk_->vkGetImageMemoryRequirements(t_.device, t->img, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (ai.memoryTypeIndex == UINT32_MAX) ai.memoryTypeIndex = memory_type(req.memoryTypeBits, 0);
    if (vk_->vkAllocateMemory(t_.device, &ai, nullptr, &t->mem) != VK_SUCCESS) { free_texture(t); return nullptr; }
    vk_->vkBindImageMemory(t_.device, t->img, t->mem, 0);

    Buffer staging;
    if (!make_buffer((VkDeviceSize)w * h * 4, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, rgba, &staging)) { free_texture(t); return nullptr; }
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = upload_pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cb;
    vk_->vkAllocateCommandBuffers(t_.device, &cai, &cb);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk_->vkBeginCommandBuffer(cb, &bi);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t->img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vk_->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy cp{};
    cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.imageExtent = {(uint32_t)w, (uint32_t)h, 1};
    vk_->vkCmdCopyBufferToImage(cb, staging.buf, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vk_->vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    vk_->vkEndCommandBuffer(cb);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    VkFence fence = VK_NULL_HANDLE;   /* textures are made rarely: fonts, at load */
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    vk_->vkCreateFence(t_.device, &fci, nullptr, &fence);
    const VkResult sr = t_.submit ? t_.submit(si, fence) : vk_->vkQueueSubmit(t_.queue, 1, &si, fence);
    if (sr == VK_SUCCESS) vk_->vkWaitForFences(t_.device, 1, &fence, VK_TRUE, UINT64_MAX);
    vk_->vkDestroyFence(t_.device, fence, nullptr);
    vk_->vkFreeCommandBuffers(t_.device, upload_pool_, 1, &cb);
    free_buffer(staging);

    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = t->img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = VK_FORMAT_R8G8B8A8_UNORM;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk_->vkCreateImageView(t_.device, &vi, nullptr, &t->view);
    VkDescriptorSetAllocateInfo dai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dai.descriptorPool = dpool_;
    dai.descriptorSetCount = 1;
    dai.pSetLayouts = &dsl_;
    if (vk_->vkAllocateDescriptorSets(t_.device, &dai, &t->set) != VK_SUCCESS) { free_texture(t); return nullptr; }
    VkDescriptorImageInfo dii{sampler_, t->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w2{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w2.dstSet = t->set;
    w2.descriptorCount = 1;
    w2.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w2.pImageInfo = &dii;
    vk_->vkUpdateDescriptorSets(t_.device, 1, &w2, 0, nullptr);
    return t;
}

void VkRenderer::free_texture(Texture* t)
{
    if (!t) return;
    if (t->set) vk_->vkFreeDescriptorSets(t_.device, dpool_, 1, &t->set);
    if (t->view) vk_->vkDestroyImageView(t_.device, t->view, nullptr);
    if (t->img) vk_->vkDestroyImage(t_.device, t->img, nullptr);
    if (t->mem) vk_->vkFreeMemory(t_.device, t->mem, nullptr);
    delete t;
}

Rml::TextureHandle VkRenderer::LoadTexture(Rml::Vector2i& dimensions, const Rml::String& source)
{
    /* No image files in the menus yet: shapes are drawn with boxes. */
    Rml::Log::Message(Rml::Log::LT_WARNING, "image not loaded (no image loader yet): %s", source.c_str());
    dimensions = {0, 0};
    return 0;
}

Rml::TextureHandle VkRenderer::GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i dimensions)
{
    if (dimensions.x <= 0 || dimensions.y <= 0) return 0;
    return (Rml::TextureHandle)make_texture(source.data(), dimensions.x, dimensions.y);
}

void VkRenderer::ReleaseTexture(Rml::TextureHandle texture)
{
    if (texture) dead_textures_[slot_].push_back((Texture*)texture);
}

void VkRenderer::EnableScissorRegion(bool enable)
{
    scissor_on_ = enable;
    apply_scissor();
}

void VkRenderer::SetScissorRegion(Rml::Rectanglei region)
{
    scissor_ = region;
    apply_scissor();
}

void VkRenderer::SetTransform(const Rml::Matrix4f* transform)
{
    has_transform_ = transform != nullptr;
    if (transform) transform_ = *transform;
}

}  // namespace hdfury::ui
