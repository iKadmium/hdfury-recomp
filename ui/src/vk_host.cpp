// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk_host.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace hdfury::ui {

bool VkHost::init(SDL_Window* window, std::string* error)
{
    window_ = window;
    auto fail = [&](const std::string& why) {
        if (error) *error = why;
        shutdown();
        return false;
    };
    if (!vk.load_global((PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr()))
        return fail(std::string("no Vulkan loader: ") + SDL_GetError());

    Uint32 n_ext = 0;
    const char* const* exts = SDL_Vulkan_GetInstanceExtensions(&n_ext);
    if (!exts) return fail(std::string("no Vulkan surface extensions: ") + SDL_GetError());
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "hdfury-recomp menus";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &app;
    ici.enabledExtensionCount = n_ext;
    ici.ppEnabledExtensionNames = exts;
    if (vk.vkCreateInstance(&ici, nullptr, &instance_) != VK_SUCCESS) return fail("vkCreateInstance failed");
    if (!vk.load_instance(instance_)) return fail("Vulkan instance functions missing");
    if (!SDL_Vulkan_CreateSurface(window_, instance_, nullptr, &surface_))
        return fail(std::string("no window surface: ") + SDL_GetError());
#ifdef __ANDROID__
    native_ = SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
#endif

    /* A device that draws and presents to this surface; a discrete GPU first. */
    uint32_t n_dev = 0;
    vk.vkEnumeratePhysicalDevices(instance_, &n_dev, nullptr);
    std::vector<VkPhysicalDevice> devs(n_dev);
    vk.vkEnumeratePhysicalDevices(instance_, &n_dev, devs.data());
    int best = -1;
    for (VkPhysicalDevice d : devs) {
        uint32_t nq = 0;
        vk.vkGetPhysicalDeviceQueueFamilyProperties(d, &nq, nullptr);
        std::vector<VkQueueFamilyProperties> qs(nq);
        vk.vkGetPhysicalDeviceQueueFamilyProperties(d, &nq, qs.data());
        for (uint32_t q = 0; q < nq; q++) {
            VkBool32 present = VK_FALSE;
            vk.vkGetPhysicalDeviceSurfaceSupportKHR(d, q, surface_, &present);
            if (!(qs[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) || !present) continue;
            VkPhysicalDeviceProperties p;
            vk.vkGetPhysicalDeviceProperties(d, &p);
            const int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
            if (score > best) { best = score; phys = d; queue_family = q; }
            break;
        }
    }
    if (!phys) return fail("no GPU can draw to this window");
    vk.vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queue_family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char* dev_ext = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = &dev_ext;
    if (vk.vkCreateDevice(phys, &dci, nullptr, &device) != VK_SUCCESS) return fail("vkCreateDevice failed");
    if (!vk.load_device(device)) return fail("Vulkan device functions missing");
    vk.vkGetDeviceQueue(device, queue_family, 0, &queue);

    /* The surface format decides the render pass: B8G8R8A8 or R8G8B8A8, UNORM
     * (RmlUi's colours are blended as they are, like a browser's). */
    uint32_t nf = 0;
    vk.vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface_, &nf, nullptr);
    std::vector<VkSurfaceFormatKHR> fmts(nf);
    vk.vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface_, &nf, fmts.data());
    format_ = nf ? fmts[0].format : VK_FORMAT_B8G8R8A8_UNORM;
    for (const auto& f : fmts)
        if (f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) { format_ = f.format; break; }

    VkAttachmentDescription att{};
    att.format = format_;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = 1;
    rpi.pDependencies = &dep;
    if (vk.vkCreateRenderPass(device, &rpi, nullptr, &render_pass) != VK_SUCCESS) return fail("vkCreateRenderPass failed");

    VkCommandPoolCreateInfo cpi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = queue_family;
    if (vk.vkCreateCommandPool(device, &cpi, nullptr, &pool_) != VK_SUCCESS) return fail("vkCreateCommandPool failed");
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cai.commandPool = pool_;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = kFrames;
    vk.vkAllocateCommandBuffers(device, &cai, cmd_);
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (uint32_t i = 0; i < kFrames; i++) {
        vk.vkCreateSemaphore(device, &si, nullptr, &acquired_[i]);
        vk.vkCreateFence(device, &fi, nullptr, &done_[i]);
    }
    if (!create_swapchain()) return fail("the swapchain could not be created");
    return true;
}

/* VK_SUBOPTIMAL_KHR: a new swapchain only when the surface's size changed.
 * Android also says it for every frame whose transform is not the display's
 * (a landscape game on a portrait panel), where a new swapchain would be the
 * same again: the compositor rotates the image instead. */
/* Android takes the app's native window away whenever the app goes to the
 * background and gives it a new one when it comes back; the surface made for
 * the old one is dead. So the surface follows the window's native window:
 * released when it changes, made again once there is one. False while there
 * is nothing to draw on. Elsewhere the surface lasts as long as the window. */
bool VkHost::follow_surface()
{
#ifdef __ANDROID__
    void* now = SDL_GetPointerProperty(SDL_GetWindowProperties(window_), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, nullptr);
    if (now != native_ && surface_) {
        destroy_swapchain();
        vk.vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
        native_ = nullptr;
    }
    if (!now) return false;
    if (!surface_) {
        if (!SDL_Vulkan_CreateSurface(window_, instance_, nullptr, &surface_)) return false;
        native_ = now;
        swapchain_dirty_ = true;
        std::fprintf(stderr, "[menus] new surface for the window\n");
    }
#endif
    return surface_ != VK_NULL_HANDLE;
}

bool VkHost::suboptimal_needs_new()
{
    VkSurfaceCapabilitiesKHR caps;
    if (vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface_, &caps) != VK_SUCCESS) return true;
    if (caps.currentExtent.width == 0xFFFFFFFFu) return true;
    return caps.currentExtent.width != extent_.width || caps.currentExtent.height != extent_.height;
}

bool VkHost::create_swapchain()
{
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window_, &w, &h);
    if (w <= 0 || h <= 0) return true;   /* minimized: made once there is something to draw on */
    VkSurfaceCapabilitiesKHR caps;
    vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface_, &caps);
    VkExtent2D ext = caps.currentExtent;
    if (ext.width == 0xFFFFFFFFu) {
        ext.width = std::clamp((uint32_t)w, caps.minImageExtent.width, caps.maxImageExtent.width);
        ext.height = std::clamp((uint32_t)h, caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (ext.width == 0 || ext.height == 0) return true;
    uint32_t count = std::max(caps.minImageCount + 1, 3u);
    if (caps.maxImageCount) count = std::min(count, caps.maxImageCount);

    VkSwapchainKHR old = swapchain_;
    VkSwapchainCreateInfoKHR sci{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    sci.surface = surface_;
    sci.minImageCount = count;
    sci.imageFormat = format_;
    sci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    sci.imageExtent = ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;   /* src: save_next_frame */
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR
                                                                                          : caps.currentTransform;
    sci.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                             ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                             : (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha & -caps.supportedCompositeAlpha);
    sci.presentMode = VK_PRESENT_MODE_FIFO_KHR;   /* always there; menus need nothing faster */
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = old;
    VkSwapchainKHR sc = VK_NULL_HANDLE;
    if (vk.vkCreateSwapchainKHR(device, &sci, nullptr, &sc) != VK_SUCCESS) return false;
    destroy_swapchain();   /* the old one's views, framebuffers and itself */
    swapchain_ = sc;
    extent_ = ext;

    uint32_t n = 0;
    vk.vkGetSwapchainImagesKHR(device, swapchain_, &n, nullptr);
    images_.resize(n);
    vk.vkGetSwapchainImagesKHR(device, swapchain_, &n, images_.data());
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (VkImage img : images_) {
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = img;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format_;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageView view;
        vk.vkCreateImageView(device, &vi, nullptr, &view);
        views_.push_back(view);
        VkFramebufferCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbi.renderPass = render_pass;
        fbi.attachmentCount = 1;
        fbi.pAttachments = &view;
        fbi.width = ext.width;
        fbi.height = ext.height;
        fbi.layers = 1;
        VkFramebuffer fb;
        vk.vkCreateFramebuffer(device, &fbi, nullptr, &fb);
        framebuffers_.push_back(fb);
        VkSemaphore s;
        vk.vkCreateSemaphore(device, &si, nullptr, &s);
        rendered_.push_back(s);
    }
    std::fprintf(stderr, "[menus] swapchain %ux%u, %zu images, format %d\n", ext.width, ext.height, images_.size(), (int)format_);
    swapchain_dirty_ = false;
    return true;
}

void VkHost::destroy_swapchain()
{
    if (!device) return;
    vk.vkDeviceWaitIdle(device);
    for (VkFramebuffer fb : framebuffers_) vk.vkDestroyFramebuffer(device, fb, nullptr);
    for (VkImageView v : views_) vk.vkDestroyImageView(device, v, nullptr);
    for (VkSemaphore s : rendered_) vk.vkDestroySemaphore(device, s, nullptr);
    framebuffers_.clear();
    views_.clear();
    rendered_.clear();
    images_.clear();
    if (swapchain_) vk.vkDestroySwapchainKHR(device, swapchain_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
}

VkCommandBuffer VkHost::begin_frame(const float clear[4], VkExtent2D* extent, uint32_t* slot)
{
    if (!device) return VK_NULL_HANDLE;
    if (!follow_surface()) return VK_NULL_HANDLE;
    if (swapchain_dirty_ || !swapchain_) {
        if (!create_swapchain() || !swapchain_) return VK_NULL_HANDLE;
    }
    vk.vkWaitForFences(device, 1, &done_[frame_], VK_TRUE, UINT64_MAX);
    VkResult r = vk.vkAcquireNextImageKHR(device, swapchain_, UINT64_MAX, acquired_[frame_], VK_NULL_HANDLE, &image_);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) { swapchain_dirty_ = true; return VK_NULL_HANDLE; }
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return VK_NULL_HANDLE;
    if (r == VK_SUBOPTIMAL_KHR && suboptimal_needs_new()) swapchain_dirty_ = true;   /* this frame still goes out */
    vk.vkResetFences(device, 1, &done_[frame_]);

    VkCommandBuffer cb = cmd_[frame_];
    vk.vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vk.vkBeginCommandBuffer(cb, &bi);
    VkClearValue cv;
    std::memcpy(cv.color.float32, clear, sizeof cv.color.float32);
    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = render_pass;
    rbi.framebuffer = framebuffers_[image_];
    rbi.renderArea = {{0, 0}, extent_};
    rbi.clearValueCount = 1;
    rbi.pClearValues = &cv;
    vk.vkCmdBeginRenderPass(cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    *extent = extent_;
    *slot = frame_;
    return cb;
}

void VkHost::end_frame()
{
    VkCommandBuffer cb = cmd_[frame_];
    vk.vkCmdEndRenderPass(cb);

    /* A capture (save_next_frame): the image copied out before it is shown. */
    VkBuffer cap_buf = VK_NULL_HANDLE;
    VkDeviceMemory cap_mem = VK_NULL_HANDLE;
    if (!capture_path_.empty()) {
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = (VkDeviceSize)extent_.width * extent_.height * 4;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        vk.vkCreateBuffer(device, &bi, nullptr, &cap_buf);
        VkMemoryRequirements req;
        vk.vkGetBufferMemoryRequirements(device, cap_buf, &req);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize = req.size;
        for (uint32_t i = 0; i < mem_props.memoryTypeCount; i++)
            if ((req.memoryTypeBits & (1u << i)) &&
                (mem_props.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                    (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                ai.memoryTypeIndex = i;
                break;
            }
        vk.vkAllocateMemory(device, &ai, nullptr, &cap_mem);
        vk.vkBindBufferMemory(device, cap_buf, cap_mem, 0);
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = images_[image_];
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                                nullptr, 1, &b);
        VkBufferImageCopy cp{};
        cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.imageExtent = {extent_.width, extent_.height, 1};
        vk.vkCmdCopyImageToBuffer(cb, images_[image_], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, cap_buf, 1, &cp);
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.dstAccessMask = 0;
        vk.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1,
                                &b);
    }

    vk.vkEndCommandBuffer(cb);
    const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &acquired_[frame_];
    si.pWaitDstStageMask = &wait;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &rendered_[image_];
    vk.vkQueueSubmit(queue, 1, &si, done_[frame_]);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &rendered_[image_];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &image_;
    const VkResult r = vk.vkQueuePresentKHR(queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || (r == VK_SUBOPTIMAL_KHR && suboptimal_needs_new())) swapchain_dirty_ = true;

    if (cap_buf) {   /* a binary PPM, RGB */
        vk.vkWaitForFences(device, 1, &done_[frame_], VK_TRUE, UINT64_MAX);
        void* p = nullptr;
        vk.vkMapMemory(device, cap_mem, 0, VK_WHOLE_SIZE, 0, &p);
        if (FILE* f = std::fopen(capture_path_.c_str(), "wb")) {
            std::fprintf(f, "P6\n%u %u\n255\n", extent_.width, extent_.height);
            const auto* px = (const unsigned char*)p;
            const bool bgr = format_ == VK_FORMAT_B8G8R8A8_UNORM || format_ == VK_FORMAT_B8G8R8A8_SRGB;
            std::vector<unsigned char> row(extent_.width * 3);
            for (uint32_t y = 0; y < extent_.height; y++) {
                for (uint32_t x = 0; x < extent_.width; x++) {
                    const unsigned char* s = px + ((size_t)y * extent_.width + x) * 4;
                    row[x * 3 + 0] = bgr ? s[2] : s[0];
                    row[x * 3 + 1] = s[1];
                    row[x * 3 + 2] = bgr ? s[0] : s[2];
                }
                std::fwrite(row.data(), 1, row.size(), f);
            }
            std::fclose(f);
            std::fprintf(stderr, "[menus] saved %s\n", capture_path_.c_str());
        }
        vk.vkUnmapMemory(device, cap_mem);
        vk.vkDestroyBuffer(device, cap_buf, nullptr);
        vk.vkFreeMemory(device, cap_mem, nullptr);
        capture_path_.clear();
    }
    frame_ = (frame_ + 1) % kFrames;
}

void VkHost::shutdown()
{
    if (device) {
        vk.vkDeviceWaitIdle(device);
        destroy_swapchain();
        for (uint32_t i = 0; i < kFrames; i++) {
            if (acquired_[i]) vk.vkDestroySemaphore(device, acquired_[i], nullptr);
            if (done_[i]) vk.vkDestroyFence(device, done_[i], nullptr);
            acquired_[i] = VK_NULL_HANDLE;
            done_[i] = VK_NULL_HANDLE;
        }
        if (pool_) vk.vkDestroyCommandPool(device, pool_, nullptr);
        if (render_pass) vk.vkDestroyRenderPass(device, render_pass, nullptr);
        vk.vkDestroyDevice(device, nullptr);
    }
    pool_ = VK_NULL_HANDLE;
    render_pass = VK_NULL_HANDLE;
    device = VK_NULL_HANDLE;
    if (surface_) vk.vkDestroySurfaceKHR(instance_, surface_, nullptr);
    surface_ = VK_NULL_HANDLE;
    if (instance_) vk.vkDestroyInstance(instance_, nullptr);
    instance_ = VK_NULL_HANDLE;
    phys = VK_NULL_HANDLE;
}

}  // namespace hdfury::ui
