// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * render_vk.h -- RmlUi drawn with Vulkan: one pipeline (premultiplied alpha,
 * textured; untextured geometry samples a white texel), scissoring and
 * transforms. It draws into a render pass someone else began, so the same
 * code serves the menus' own swapchain and, later, the game's.
 */
#pragma once
#include <RmlUi/Core/RenderInterface.h>

#include <functional>
#include <vector>

#include "vk.h"

namespace hdfury::ui {

struct RenderTarget {
    const VkFns* vk = nullptr;
    VkPhysicalDeviceMemoryProperties mem_props{};
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;   /* for texture uploads, when submit is not set */
    /* Texture uploads go through this when set (the game's queue has a lock). */
    std::function<VkResult(const VkSubmitInfo&, VkFence)> submit;
    uint32_t queue_family = 0;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    uint32_t frames_in_flight = 2;
};

class VkRenderer final : public Rml::RenderInterface {
public:
    bool init(const RenderTarget& target);
    void shutdown();

    /* Around a context's Render(): cb is recording inside the render pass;
     * slot is the frame-in-flight whose previous work has finished. */
    void begin_frame(VkCommandBuffer cb, VkExtent2D extent, uint32_t slot);
    void end_frame() { cb_ = VK_NULL_HANDLE; }

    Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices) override;
    void RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture) override;
    void ReleaseGeometry(Rml::CompiledGeometryHandle geometry) override;
    Rml::TextureHandle LoadTexture(Rml::Vector2i& dimensions, const Rml::String& source) override;
    Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i dimensions) override;
    void ReleaseTexture(Rml::TextureHandle texture) override;
    void EnableScissorRegion(bool enable) override;
    void SetScissorRegion(Rml::Rectanglei region) override;
    void SetTransform(const Rml::Matrix4f* transform) override;

private:
    struct Buffer { VkBuffer buf = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; };
    struct Geometry { Buffer vb, ib; uint32_t index_count = 0; };
    struct Texture { VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE; VkImageView view = VK_NULL_HANDLE; VkDescriptorSet set = VK_NULL_HANDLE; };

    bool make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, const void* data, Buffer* out);
    void free_buffer(Buffer& b);
    Texture* make_texture(const Rml::byte* rgba, int w, int h);
    void free_texture(Texture* t);
    uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) const;
    void apply_scissor();
    void collect(uint32_t slot);

    RenderTarget t_;
    const VkFns* vk_ = nullptr;
    VkDescriptorSetLayout dsl_ = VK_NULL_HANDLE;
    VkDescriptorPool dpool_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkCommandPool upload_pool_ = VK_NULL_HANDLE;
    Texture* white_ = nullptr;

    VkCommandBuffer cb_ = VK_NULL_HANDLE;
    VkExtent2D extent_{};
    uint32_t slot_ = 0;
    bool scissor_on_ = false;
    Rml::Rectanglei scissor_{};
    Rml::Matrix4f projection_, transform_;
    bool has_transform_ = false;

    /* Released while the GPU may still use them: freed when their frame slot
     * comes round again (its fence has been waited for by then). */
    std::vector<std::vector<Geometry*>> dead_geometry_;
    std::vector<std::vector<Texture*>> dead_textures_;
};

}  // namespace hdfury::ui
