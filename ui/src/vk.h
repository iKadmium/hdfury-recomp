// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * vk.h -- the Vulkan entry points the menus use, loaded at run time through
 * SDL (no link-time dependency on a Vulkan loader, as in the runtime).
 */
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

namespace hdfury::ui {

#define HDFURY_UI_VK_INSTANCE_FNS(X)              \
    X(vkDestroyInstance)                          \
    X(vkEnumeratePhysicalDevices)                 \
    X(vkGetPhysicalDeviceProperties)              \
    X(vkGetPhysicalDeviceQueueFamilyProperties)   \
    X(vkGetPhysicalDeviceMemoryProperties)        \
    X(vkGetPhysicalDeviceSurfaceSupportKHR)       \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)  \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR)       \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)  \
    X(vkDestroySurfaceKHR)                        \
    X(vkCreateDevice)                             \
    X(vkGetDeviceProcAddr)                        \
    X(vkEnumerateDeviceExtensionProperties)

#define HDFURY_UI_VK_DEVICE_FNS(X)                \
    X(vkDestroyDevice)                            \
    X(vkGetDeviceQueue)                           \
    X(vkDeviceWaitIdle)                           \
    X(vkCreateSwapchainKHR)                       \
    X(vkDestroySwapchainKHR)                      \
    X(vkGetSwapchainImagesKHR)                    \
    X(vkAcquireNextImageKHR)                      \
    X(vkQueuePresentKHR)                          \
    X(vkQueueSubmit)                              \
    X(vkQueueWaitIdle)                            \
    X(vkCreateImageView)                          \
    X(vkDestroyImageView)                         \
    X(vkCreateRenderPass)                         \
    X(vkDestroyRenderPass)                        \
    X(vkCreateFramebuffer)                        \
    X(vkDestroyFramebuffer)                       \
    X(vkCreateCommandPool)                        \
    X(vkDestroyCommandPool)                       \
    X(vkAllocateCommandBuffers)                   \
    X(vkFreeCommandBuffers)                       \
    X(vkBeginCommandBuffer)                       \
    X(vkEndCommandBuffer)                         \
    X(vkResetCommandBuffer)                       \
    X(vkCreateSemaphore)                          \
    X(vkDestroySemaphore)                         \
    X(vkCreateFence)                              \
    X(vkDestroyFence)                             \
    X(vkWaitForFences)                            \
    X(vkResetFences)                              \
    X(vkCreateBuffer)                             \
    X(vkDestroyBuffer)                            \
    X(vkGetBufferMemoryRequirements)              \
    X(vkBindBufferMemory)                         \
    X(vkCreateImage)                              \
    X(vkDestroyImage)                             \
    X(vkGetImageMemoryRequirements)               \
    X(vkBindImageMemory)                          \
    X(vkAllocateMemory)                           \
    X(vkFreeMemory)                               \
    X(vkMapMemory)                                \
    X(vkUnmapMemory)                              \
    X(vkCreateSampler)                            \
    X(vkDestroySampler)                           \
    X(vkCreateDescriptorSetLayout)                \
    X(vkDestroyDescriptorSetLayout)               \
    X(vkCreateDescriptorPool)                     \
    X(vkDestroyDescriptorPool)                    \
    X(vkAllocateDescriptorSets)                   \
    X(vkFreeDescriptorSets)                       \
    X(vkUpdateDescriptorSets)                     \
    X(vkCreatePipelineLayout)                     \
    X(vkDestroyPipelineLayout)                    \
    X(vkCreateShaderModule)                       \
    X(vkDestroyShaderModule)                      \
    X(vkCreateGraphicsPipelines)                  \
    X(vkDestroyPipeline)                          \
    X(vkCmdBeginRenderPass)                       \
    X(vkCmdEndRenderPass)                         \
    X(vkCmdBindPipeline)                          \
    X(vkCmdBindVertexBuffers)                     \
    X(vkCmdBindIndexBuffer)                       \
    X(vkCmdBindDescriptorSets)                    \
    X(vkCmdPushConstants)                         \
    X(vkCmdSetViewport)                           \
    X(vkCmdSetScissor)                            \
    X(vkCmdDrawIndexed)                           \
    X(vkCmdPipelineBarrier)                       \
    X(vkCmdCopyBufferToImage)                     \
    X(vkCmdCopyImageToBuffer)

struct VkFns {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr = nullptr;
    PFN_vkCreateInstance vkCreateInstance = nullptr;
#define HDFURY_UI_VK_DECL(name) PFN_##name name = nullptr;
    HDFURY_UI_VK_INSTANCE_FNS(HDFURY_UI_VK_DECL)
    HDFURY_UI_VK_DEVICE_FNS(HDFURY_UI_VK_DECL)
#undef HDFURY_UI_VK_DECL

    /* The global and instance-level entry points (gipa from SDL). */
    bool load_global(PFN_vkGetInstanceProcAddr gipa);
    bool load_instance(VkInstance instance);
    bool load_device(VkDevice device);
};

}  // namespace hdfury::ui
