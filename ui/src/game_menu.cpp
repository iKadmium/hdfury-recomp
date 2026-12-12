// SPDX-License-Identifier: GPL-3.0-or-later
#include "hdfury/ui/game_menu.h"

#include <RmlUi/Core.h>
#include <SDL3/SDL.h>

#include <atomic>
#include <cstdio>
#include <deque>
#include <mutex>
#include <vector>

#include "render_vk.h"
#include "rml_host.h"
#include "rsx_vk_overlay.h"
#include "vk.h"

namespace hdfury::ui {

namespace {

constexpr uint32_t kSlots = 8;   /* frames a released resource outlives (the game keeps few in flight) */

struct State {
    std::mutex mu;                  /* everything below; the draw runs on the game's present thread(s) */
    std::atomic<bool> open{false};
    std::deque<SDL_Event> events;
    std::string choice;

    bool up = false, failed = false;
    VkFns vk;
    VkDevice device = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkRenderer renderer;
    uint64_t generation = ~0ull;
    std::vector<VkImageView> views;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkImage> images;
    struct Dead { uint64_t frame; VkImageView view; VkFramebuffer fb; };
    std::vector<Dead> dead;
    uint64_t frame = 0;

    Rml::Context* ctx = nullptr;
    Rml::ElementDocument* doc = nullptr;
    FocusList nav;
    bool shown = false;
    int stick = 0;

    std::string shot_path;          /* a capture asked for */
    VkBuffer shot_buf = VK_NULL_HANDLE;
    VkDeviceMemory shot_mem = VK_NULL_HANDLE;
    uint64_t shot_frame = 0;
    VkExtent2D shot_extent{};
    VkFormat shot_format = VK_FORMAT_UNDEFINED;
};

State& S()
{
    static State s;
    return s;
}

bool start_gpu(State& s, const rsx_vk_overlay_frame& f)
{
    s.vk.vkGetInstanceProcAddr = f.get_instance_proc_addr;
    if (!s.vk.load_instance(f.instance) || !s.vk.load_device(f.device)) {
        std::fprintf(stderr, "[menus] in-game menu: Vulkan functions missing\n");
        return false;
    }
    s.device = f.device;
    s.format = f.format;

    /* Draws over the frame: the image arrives written by a transfer (the blit)
     * and leaves ready to present. */
    VkAttachmentDescription att{};
    att.format = f.format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    att.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency dep{};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    dep.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    dep.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo rpi{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpi.attachmentCount = 1;
    rpi.pAttachments = &att;
    rpi.subpassCount = 1;
    rpi.pSubpasses = &sub;
    rpi.dependencyCount = 1;
    rpi.pDependencies = &dep;
    if (s.vk.vkCreateRenderPass(f.device, &rpi, nullptr, &s.render_pass) != VK_SUCCESS) return false;

    RenderTarget t;
    t.vk = &s.vk;
    s.vk.vkGetPhysicalDeviceMemoryProperties(f.phys, &t.mem_props);
    t.device = f.device;
    t.queue_family = f.queue_family;
    t.submit = [](const VkSubmitInfo& si, VkFence fence) { return rsx_vulkan_backend_queue_submit(&si, fence); };
    t.render_pass = s.render_pass;
    t.frames_in_flight = kSlots;
    if (!s.renderer.init(t)) {
        std::fprintf(stderr, "[menus] in-game menu: the renderer failed to start\n");
        return false;
    }
    rml_start(&s.renderer);
    s.ctx = Rml::CreateContext("game", {(int)f.extent.width, (int)f.extent.height});
    s.doc = s.ctx ? s.ctx->LoadDocument("screens/pause.rml") : nullptr;
    if (!s.doc) {
        std::fprintf(stderr, "[menus] in-game menu: the pause document did not load\n");
        return false;
    }
    return true;
}

/* Views and framebuffers for this swapchain's images. The old ones may
 * still be in use by frames in flight: they go when kSlots frames have passed. */
void match_swapchain(State& s, const rsx_vk_overlay_frame& f)
{
    if (s.generation == f.swapchain_generation && s.images.size() == f.image_count) return;
    for (size_t i = 0; i < s.views.size(); i++) s.dead.push_back({s.frame, s.views[i], s.framebuffers[i]});
    s.views.assign(f.image_count, VK_NULL_HANDLE);
    s.framebuffers.assign(f.image_count, VK_NULL_HANDLE);
    s.images.assign(f.image_count, VK_NULL_HANDLE);
    s.generation = f.swapchain_generation;
}

void collect(State& s)
{
    for (size_t i = 0; i < s.dead.size();) {
        if (s.frame - s.dead[i].frame >= kSlots) {
            s.vk.vkDestroyFramebuffer(s.device, s.dead[i].fb, nullptr);
            s.vk.vkDestroyImageView(s.device, s.dead[i].view, nullptr);
            s.dead[i] = s.dead.back();
            s.dead.pop_back();
        } else {
            i++;
        }
    }
}

VkFramebuffer framebuffer_for(State& s, const rsx_vk_overlay_frame& f)
{
    const uint32_t i = f.image_index;
    if (i >= s.views.size()) return VK_NULL_HANDLE;
    if (s.images[i] != f.image || !s.framebuffers[i]) {   /* first use of this image */
        if (s.framebuffers[i]) s.dead.push_back({s.frame, s.views[i], s.framebuffers[i]});
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = f.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = f.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        s.vk.vkCreateImageView(s.device, &vi, nullptr, &s.views[i]);
        VkFramebufferCreateInfo fbi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fbi.renderPass = s.render_pass;
        fbi.attachmentCount = 1;
        fbi.pAttachments = &s.views[i];
        fbi.width = f.extent.width;
        fbi.height = f.extent.height;
        fbi.layers = 1;
        s.vk.vkCreateFramebuffer(s.device, &fbi, nullptr, &s.framebuffers[i]);
        s.images[i] = f.image;
    }
    return s.framebuffers[i];
}

/* Input from the main thread, applied on the drawing thread. */
void apply_input(State& s)
{
    while (!s.events.empty()) {
        const SDL_Event e = s.events.front();
        s.events.pop_front();
        switch (e.type) {
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            s.nav.pad = pad_style_of(e.gbutton.which);
            s.nav.set_input(Input::Pad);
            s.nav.refresh_hints();
            switch (e.gbutton.button) {
            case SDL_GAMEPAD_BUTTON_DPAD_UP: s.nav.move(-1); break;
            case SDL_GAMEPAD_BUTTON_DPAD_DOWN: s.nav.move(1); break;
            case SDL_GAMEPAD_BUTTON_SOUTH: s.nav.activate(); break;
            case SDL_GAMEPAD_BUTTON_EAST:
            case SDL_GAMEPAD_BUTTON_BACK:
            case SDL_GAMEPAD_BUTTON_START: s.nav.picked = "resume"; break;
            default: break;
            }
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
                const int d = e.gaxis.value < -20000 ? -1 : e.gaxis.value > 20000 ? 1 : 0;
                if (d != s.stick) {
                    s.stick = d;
                    if (d) { s.nav.set_input(Input::Pad); s.nav.move(d); }
                }
            }
            break;
        case SDL_EVENT_KEY_DOWN:
            s.nav.set_input(Input::Keys);
            if (e.key.key == SDLK_UP) s.nav.move(-1);
            else if (e.key.key == SDLK_DOWN) s.nav.move(1);
            else if (!e.key.repeat && (e.key.key == SDLK_RETURN || e.key.key == SDLK_KP_ENTER || e.key.key == SDLK_SPACE)) s.nav.activate();
            else if (!e.key.repeat && (e.key.key == SDLK_ESCAPE || e.key.key == SDLK_BACKSPACE)) s.nav.picked = "resume";
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (e.motion.which != SDL_TOUCH_MOUSEID) s.nav.set_input(Input::Keys);
            s.ctx->ProcessMouseMove((int)e.motion.x, (int)e.motion.y, 0);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            s.nav.set_input(e.button.which == SDL_TOUCH_MOUSEID ? Input::Touch : Input::Keys);
            s.ctx->ProcessMouseMove((int)e.button.x, (int)e.button.y, 0);
            if (e.button.button == SDL_BUTTON_LEFT) s.ctx->ProcessMouseButtonDown(0, 0);
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.button.button == SDL_BUTTON_LEFT) s.ctx->ProcessMouseButtonUp(0, 0);
            break;
        default: break;
        }
    }
    if (!s.nav.picked.empty()) {
        s.choice = s.nav.picked;
        s.nav.picked.clear();
    }
}

/* A capture: copied out after the menu is drawn, written kSlots frames later. */
void shot_record(State& s, const rsx_vk_overlay_frame& f)
{
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = (VkDeviceSize)f.extent.width * f.extent.height * 4;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (s.vk.vkCreateBuffer(s.device, &bi, nullptr, &s.shot_buf) != VK_SUCCESS) return;
    VkMemoryRequirements req;
    s.vk.vkGetBufferMemoryRequirements(s.device, s.shot_buf, &req);
    VkPhysicalDeviceMemoryProperties mp;
    s.vk.vkGetPhysicalDeviceMemoryProperties(f.phys, &mp);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) { ai.memoryTypeIndex = i; break; }
    s.vk.vkAllocateMemory(s.device, &ai, nullptr, &s.shot_mem);
    s.vk.vkBindBufferMemory(s.device, s.shot_buf, s.shot_mem, 0);
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = f.image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    s.vk.vkCmdPipelineBarrier(f.cb, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    VkBufferImageCopy cp{};
    cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.imageExtent = {f.extent.width, f.extent.height, 1};
    s.vk.vkCmdCopyImageToBuffer(f.cb, f.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.shot_buf, 1, &cp);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.dstAccessMask = 0;
    s.vk.vkCmdPipelineBarrier(f.cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
    s.shot_frame = s.frame;
    s.shot_extent = f.extent;
    s.shot_format = f.format;
}

void shot_write(State& s)
{
    void* p = nullptr;
    s.vk.vkMapMemory(s.device, s.shot_mem, 0, VK_WHOLE_SIZE, 0, &p);
    if (FILE* out = std::fopen(s.shot_path.c_str(), "wb")) {
        std::fprintf(out, "P6\n%u %u\n255\n", s.shot_extent.width, s.shot_extent.height);
        const auto* px = (const unsigned char*)p;
        const bool bgr = s.shot_format == VK_FORMAT_B8G8R8A8_UNORM || s.shot_format == VK_FORMAT_B8G8R8A8_SRGB;
        std::vector<unsigned char> row(s.shot_extent.width * 3);
        for (uint32_t y = 0; y < s.shot_extent.height; y++) {
            for (uint32_t x = 0; x < s.shot_extent.width; x++) {
                const unsigned char* q = px + ((size_t)y * s.shot_extent.width + x) * 4;
                row[x * 3 + 0] = bgr ? q[2] : q[0];
                row[x * 3 + 1] = q[1];
                row[x * 3 + 2] = bgr ? q[0] : q[2];
            }
            std::fwrite(row.data(), 1, row.size(), out);
        }
        std::fclose(out);
        std::fprintf(stderr, "[menus] saved %s\n", s.shot_path.c_str());
    }
    s.vk.vkUnmapMemory(s.device, s.shot_mem);
    s.vk.vkDestroyBuffer(s.device, s.shot_buf, nullptr);
    s.vk.vkFreeMemory(s.device, s.shot_mem, nullptr);
    s.shot_buf = VK_NULL_HANDLE;
    s.shot_mem = VK_NULL_HANDLE;
    s.shot_path.clear();
}

int draw(const rsx_vk_overlay_frame* fp)
{
    State& s = S();
    const rsx_vk_overlay_frame& f = *fp;
    std::lock_guard<std::mutex> lock(s.mu);
    s.frame++;
    if (s.shot_buf && s.frame - s.shot_frame >= kSlots) shot_write(s);
    if (!s.open.load()) {
        if (s.shown) { s.doc->Hide(); s.shown = false; }
        return 0;
    }
    if (s.failed) return 0;
    if (!s.up) {
        if (!start_gpu(s, f)) { s.failed = true; return 0; }
        s.up = true;
    }
    if (f.format != s.format) return 0;   /* a different swapchain format: not drawn (needs another render pass) */
    match_swapchain(s, f);
    collect(s);
    const VkFramebuffer fb = framebuffer_for(s, f);
    if (!fb) return 0;

    s.ctx->SetDimensions({(int)f.extent.width, (int)f.extent.height});
    s.ctx->SetDensityIndependentPixelRatio((float)f.extent.height / 720.0f);
    if (!s.shown) {
        s.doc->Show();
        s.nav.attach(s.doc);
        s.shown = true;
    }
    apply_input(s);
    s.ctx->Update();

    VkRenderPassBeginInfo rbi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = s.render_pass;
    rbi.framebuffer = fb;
    rbi.renderArea = {{0, 0}, f.extent};
    s.vk.vkCmdBeginRenderPass(f.cb, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    s.renderer.begin_frame(f.cb, f.extent, (uint32_t)(s.frame % kSlots));
    s.ctx->Render();
    s.renderer.end_frame();
    s.vk.vkCmdEndRenderPass(f.cb);
    if (!s.shot_path.empty() && !s.shot_buf) shot_record(s, f);
    return 1;
}

}  // namespace

GameMenu& GameMenu::get()
{
    static GameMenu m;
    return m;
}

void GameMenu::install() { g_rsx_vk_overlay = draw; }

void GameMenu::open()
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    s.events.clear();
    s.choice.clear();
    s.open = true;
}

void GameMenu::close() { S().open = false; }
bool GameMenu::is_open() const { return S().open.load(); }

void GameMenu::input(const SDL_Event& e)
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    s.events.push_back(e);
}

std::string GameMenu::take_choice()
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    std::string c;
    c.swap(s.choice);
    return c;
}

void GameMenu::save_next_frame(const std::string& path)
{
    State& s = S();
    std::lock_guard<std::mutex> lock(s.mu);
    s.shot_path = path;
}

}  // namespace hdfury::ui
