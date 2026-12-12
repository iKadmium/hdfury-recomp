// SPDX-License-Identifier: GPL-3.0-or-later
#include "vk.h"

namespace hdfury::ui {

bool VkFns::load_global(PFN_vkGetInstanceProcAddr gipa)
{
    vkGetInstanceProcAddr = gipa;
    if (!gipa) return false;
    vkCreateInstance = (PFN_vkCreateInstance)gipa(VK_NULL_HANDLE, "vkCreateInstance");
    return vkCreateInstance != nullptr;
}

bool VkFns::load_instance(VkInstance instance)
{
    bool ok = true;
#define HDFURY_UI_VK_LOAD(name) \
    name = (PFN_##name)vkGetInstanceProcAddr(instance, #name); \
    ok = ok && name != nullptr;
    HDFURY_UI_VK_INSTANCE_FNS(HDFURY_UI_VK_LOAD)
#undef HDFURY_UI_VK_LOAD
    return ok;
}

bool VkFns::load_device(VkDevice device)
{
    bool ok = true;
#define HDFURY_UI_VK_LOAD(name) \
    name = (PFN_##name)vkGetDeviceProcAddr(device, #name); \
    ok = ok && name != nullptr;
    HDFURY_UI_VK_DEVICE_FNS(HDFURY_UI_VK_LOAD)
#undef HDFURY_UI_VK_LOAD
    return ok;
}

}  // namespace hdfury::ui
