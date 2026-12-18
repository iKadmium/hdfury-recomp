// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * vk_host.h -- the menus' own Vulkan device and swapchain, for the screens
 * shown before the game starts (launcher, first run). When the game starts it
 * is torn down and the window handed to the runtime, which makes its own.
 */
#pragma once
#include <string>
#include <vector>

#include "vk.h"

struct SDL_Window;

namespace hdfury::ui {

class VkHost {
public:
    static constexpr uint32_t kFrames = 2;   /* frames in flight */

    bool init(SDL_Window* window, std::string* error);
    void shutdown();   /* everything but the window */

    /* The next frame's command buffer, recording inside the render pass
     * (cleared to `clear`), or null when nothing can be drawn now (minimized).
     * *slot is the frame-in-flight index (0..kFrames-1). */
    VkCommandBuffer begin_frame(const float clear[4], VkExtent2D* extent, uint32_t* slot);
    void end_frame();
    void window_changed() { swapchain_dirty_ = true; }
    /* Developer aid: the next frame is also written to `path` (binary PPM). */
    void save_next_frame(const std::string& path) { capture_path_ = path; }

    VkFns vk;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties mem_props{};

private:
    bool create_swapchain();
    bool suboptimal_needs_new();   /* VK_SUBOPTIMAL_KHR for a real change, not a rotation */
    void destroy_swapchain();
    bool follow_surface();   /* Android: a surface for the window's current native window */

    SDL_Window* window_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent_{};
    std::vector<VkImage> images_;
    std::vector<VkImageView> views_;
    std::vector<VkFramebuffer> framebuffers_;
    std::vector<VkSemaphore> rendered_;   /* per swapchain image */
    VkCommandPool pool_ = VK_NULL_HANDLE;
    VkCommandBuffer cmd_[kFrames]{};
    VkSemaphore acquired_[kFrames]{};
    VkFence done_[kFrames]{};
    uint32_t frame_ = 0, image_ = 0;
    bool swapchain_dirty_ = false;
    void* native_ = nullptr;   /* Android: the native window surface_ was made for */
    std::string capture_path_;
};

}  // namespace hdfury::ui
