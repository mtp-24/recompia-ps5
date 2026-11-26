// See vk_base.h. The display enumeration and surface sequence follow Pit Stop's runtime/gfx/nvn/host/ps5_window.c
// (exploitizm/mkw-pit-stop at 5e797ad, MIT), which follows PS5_VulkanTemplate base/VulkanSwapChain.cpp at 91179df
// (MIT, Sascha Willems and Mihawk); see tools/ps5/licenses/. RADV is linked in whole and entered through its ICD entry
// point, as PS5_VulkanTemplate's main.cpp does.
#include "vk_base.h"

#include <stdlib.h>
#include <string.h>

#include "title_common.h"
#include "tri_spirv.h"

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name);

#define VKB_DEFINE(name) PFN_##name name;
VKB_INSTANCE_FUNCS(VKB_DEFINE)
VKB_DEVICE_FUNCS(VKB_DEFINE)
#undef VKB_DEFINE
PFN_vkGetMemoryHostPointerPropertiesEXT vkGetMemoryHostPointerPropertiesEXT;

#define FENCE_TIMEOUT_NS 2000000000ull
#define ACQUIRE_TIMEOUT_NS 1000000000ull

static bool fail(VkBase *b, const char *step, VkResult r) {
    b->failed_step = step;
    b->failed_result = r;
    say("vk: %s failed (VkResult %d)", step, (int)r);
    return false;
}

static int supports_display(VkPhysicalDevice device, uint32_t plane, VkDisplayKHR display) {
    uint32_t count = 0;
    if (vkGetDisplayPlaneSupportedDisplaysKHR(device, plane, &count, NULL) != VK_SUCCESS || !count) return 0;
    VkDisplayKHR *supported = calloc(count, sizeof *supported);
    if (!supported) return 0;
    int found = 0;
    if (vkGetDisplayPlaneSupportedDisplaysKHR(device, plane, &count, supported) == VK_SUCCESS)
        for (uint32_t i = 0; i < count; i++)
            if (supported[i] == display) found = 1;
    free(supported);
    return found;
}

static uint64_t mode_score(VkDisplayModeParametersKHR mode) {   // 1080p60 first, then by distance from it
    uint64_t w = mode.visibleRegion.width, h = mode.visibleRegion.height, hz = mode.refreshRate;
    uint64_t dw = w < 1920 ? 1920 - w : w - 1920;
    uint64_t dh = h < 1080 ? 1080 - h : h - 1080;
    uint64_t dr = hz < 60000 ? 60000 - hz : hz - 60000;
    return (dw + dh) * 1000000 + dr;
}

static void choose_mode(VkPhysicalDevice device, const VkDisplayPropertiesKHR *display,
                        const VkDisplayPlanePropertiesKHR *planes, uint32_t plane_count,
                        VkDisplaySurfaceCreateInfoKHR *best, uint32_t *refresh, uint64_t *score) {
    uint32_t mode_count = 0;
    if (vkGetDisplayModePropertiesKHR(device, display->display, &mode_count, NULL) != VK_SUCCESS || !mode_count ||
        !(display->supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR))
        return;
    VkDisplayModePropertiesKHR *modes = calloc(mode_count, sizeof *modes);
    if (!modes) return;
    if (vkGetDisplayModePropertiesKHR(device, display->display, &mode_count, modes) == VK_SUCCESS)
        for (uint32_t plane = 0; plane < plane_count; plane++) {
            if (planes[plane].currentDisplay && planes[plane].currentDisplay != display->display) continue;
            if (!supports_display(device, plane, display->display)) continue;
            for (uint32_t i = 0; i < mode_count; i++) {
                VkDisplayModeParametersKHR mode = modes[i].parameters;
                say("vk: display mode %ux%u at %u mHz (plane %u)", mode.visibleRegion.width,
                    mode.visibleRegion.height, mode.refreshRate, plane);
                if (!mode.visibleRegion.width || !mode.visibleRegion.height || !mode.refreshRate) continue;
                uint64_t candidate = mode_score(mode);
                if (candidate >= *score) continue;
                VkDisplayPlaneCapabilitiesKHR caps;
                if (vkGetDisplayPlaneCapabilitiesKHR(device, modes[i].displayMode, plane, &caps) != VK_SUCCESS ||
                    !caps.supportedAlpha)
                    continue;
                VkDisplayPlaneAlphaFlagsKHR alpha = caps.supportedAlpha;
                *best = (VkDisplaySurfaceCreateInfoKHR){
                    .sType = VK_STRUCTURE_TYPE_DISPLAY_SURFACE_CREATE_INFO_KHR,
                    .displayMode = modes[i].displayMode,
                    .planeIndex = plane,
                    .planeStackIndex = planes[plane].currentStackIndex,
                    .transform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR,
                    .globalAlpha = 1.0f,
                    .alphaMode = (VkDisplayPlaneAlphaFlagBitsKHR)(alpha & (0u - alpha)),
                    .imageExtent = mode.visibleRegion,
                };
                *refresh = mode.refreshRate;
                *score = candidate;
            }
        }
    free(modes);
}

static bool create_surface(VkBase *b) {
    uint32_t display_count = 0, plane_count = 0;
    VkResult r = vkGetPhysicalDeviceDisplayPropertiesKHR(b->phys, &display_count, NULL);
    if (r != VK_SUCCESS || !display_count) return fail(b, "display enumeration", r);
    r = vkGetPhysicalDeviceDisplayPlanePropertiesKHR(b->phys, &plane_count, NULL);
    if (r != VK_SUCCESS || !plane_count) return fail(b, "display plane enumeration", r);
    VkDisplayPropertiesKHR *displays = calloc(display_count, sizeof *displays);
    VkDisplayPlanePropertiesKHR *planes = calloc(plane_count, sizeof *planes);
    VkDisplaySurfaceCreateInfoKHR best = {0};
    uint64_t score = UINT64_MAX;
    uint32_t refresh = 0;
    if (displays && planes &&
        vkGetPhysicalDeviceDisplayPropertiesKHR(b->phys, &display_count, displays) == VK_SUCCESS &&
        vkGetPhysicalDeviceDisplayPlanePropertiesKHR(b->phys, &plane_count, planes) == VK_SUCCESS)
        for (uint32_t i = 0; i < display_count; i++) {
            say("vk: display %u: %s %ux%u", i, displays[i].displayName ? displays[i].displayName : "(unnamed)",
                displays[i].physicalResolution.width, displays[i].physicalResolution.height);
            choose_mode(b->phys, &displays[i], planes, plane_count, &best, &refresh, &score);
        }
    free(planes);
    free(displays);
    if (!best.displayMode) return fail(b, "display mode selection", VK_ERROR_INITIALIZATION_FAILED);
    r = vkCreateDisplayPlaneSurfaceKHR(b->instance, &best, NULL, &b->surface);
    if (r != VK_SUCCESS) return fail(b, "vkCreateDisplayPlaneSurfaceKHR", r);
    b->extent = best.imageExtent;
    b->refresh_mhz = refresh;
    say("vk: direct display %ux%u at %.3f Hz, plane %u", b->extent.width, b->extent.height, refresh / 1000.0,
        best.planeIndex);
    return true;
}

static bool has_device_extension(VkPhysicalDevice phys, const char *name) {
    uint32_t n = 0;
    if (vkEnumerateDeviceExtensionProperties(phys, NULL, &n, NULL) != VK_SUCCESS || !n) return false;
    VkExtensionProperties *ext = calloc(n, sizeof *ext);
    bool found = false;
    if (ext && vkEnumerateDeviceExtensionProperties(phys, NULL, &n, ext) == VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++)
            if (!strcmp(ext[i].extensionName, name)) found = true;
    free(ext);
    return found;
}

static bool create_swapchain(VkBase *b) {
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(b->phys, b->surface, &caps);
    if (r != VK_SUCCESS) return fail(b, "surface capabilities", r);
    uint32_t nf = 0;
    VkSurfaceFormatKHR formats[32];
    r = vkGetPhysicalDeviceSurfaceFormatsKHR(b->phys, b->surface, &nf, NULL);
    if (r != VK_SUCCESS || !nf) return fail(b, "surface formats", r);
    if (nf > 32) nf = 32;
    r = vkGetPhysicalDeviceSurfaceFormatsKHR(b->phys, b->surface, &nf, formats);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) return fail(b, "surface formats", r);
    b->format = formats[0];
    for (uint32_t i = 0; i < nf; i++)
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM || formats[i].format == VK_FORMAT_R8G8B8A8_UNORM)
            b->format = formats[i];
    uint32_t count = caps.minImageCount < 2 ? 2 : caps.minImageCount;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > VKB_MAX_IMAGES) count = VKB_MAX_IMAGES;
    VkCompositeAlphaFlagBitsKHR alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (!(caps.supportedCompositeAlpha & alpha))
        alpha = (VkCompositeAlphaFlagBitsKHR)(caps.supportedCompositeAlpha & (0u - caps.supportedCompositeAlpha));
    if (caps.currentExtent.width != UINT32_MAX) b->extent = caps.currentExtent;
    say("vk: surface images %u..%u, format %d, extent %ux%u, alpha %#x, usage %#x", caps.minImageCount,
        caps.maxImageCount, (int)b->format.format, b->extent.width, b->extent.height, (unsigned)alpha,
        (unsigned)caps.supportedUsageFlags);
    VkSwapchainCreateInfoKHR sci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR,
        .surface = b->surface,
        .minImageCount = count,
        .imageFormat = b->format.format,
        .imageColorSpace = b->format.colorSpace,
        .imageExtent = b->extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform,
        .compositeAlpha = alpha,
        .presentMode = VK_PRESENT_MODE_FIFO_KHR,
        .clipped = VK_TRUE,
    };
    r = vkCreateSwapchainKHR(b->device, &sci, NULL, &b->swapchain);
    if (r != VK_SUCCESS) return fail(b, "vkCreateSwapchainKHR", r);
    b->image_count = 0;
    r = vkGetSwapchainImagesKHR(b->device, b->swapchain, &b->image_count, NULL);
    if (r != VK_SUCCESS || !b->image_count) return fail(b, "swapchain images", r);
    if (b->image_count > VKB_MAX_IMAGES) return fail(b, "swapchain image count", VK_ERROR_INITIALIZATION_FAILED);
    r = vkGetSwapchainImagesKHR(b->device, b->swapchain, &b->image_count, b->images);
    if (r != VK_SUCCESS) return fail(b, "swapchain images", r);

    VkAttachmentDescription color = {
        .format = b->format.format,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
    };
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                .pColorAttachments = &ref};
    VkSubpassDependency dep = {.srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
                               .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                               .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
    VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
                                  .pAttachments = &color, .subpassCount = 1, .pSubpasses = &sub,
                                  .dependencyCount = 1, .pDependencies = &dep};
    r = vkCreateRenderPass(b->device, &rpi, NULL, &b->render_pass);
    if (r != VK_SUCCESS) return fail(b, "vkCreateRenderPass", r);
    for (uint32_t i = 0; i < b->image_count; i++) {
        VkImageViewCreateInfo vi = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = b->images[i],
            .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = b->format.format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        r = vkCreateImageView(b->device, &vi, NULL, &b->views[i]);
        if (r != VK_SUCCESS) return fail(b, "vkCreateImageView", r);
        VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
                                      .renderPass = b->render_pass, .attachmentCount = 1,
                                      .pAttachments = &b->views[i], .width = b->extent.width,
                                      .height = b->extent.height, .layers = 1};
        r = vkCreateFramebuffer(b->device, &fi, NULL, &b->framebuffers[i]);
        if (r != VK_SUCCESS) return fail(b, "vkCreateFramebuffer", r);
        VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        r = vkCreateSemaphore(b->device, &si, NULL, &b->rendered[i]);
        if (r != VK_SUCCESS) return fail(b, "vkCreateSemaphore", r);
    }
    say("vk: swapchain of %u images", b->image_count);
    return true;
}

bool vkb_init(VkBase *b, bool want_emh) {
    memset(b, 0, sizeof *b);
    /* The titles declare 119.88 Hz (param.json attribute3 0x40, for the game's [display] refresh_rate = 120); the gate titles measure at
     * 59.94 Hz, so the WSI is pointed at no declaration before it opens the output (wsi_common_videoout.c). */
    if (setenv("PS5_VIDEOOUT_PARAM_JSON", "/dev/null", 1) != 0)
        return fail(b, "setenv(PS5_VIDEOOUT_PARAM_JSON)", VK_ERROR_INITIALIZATION_FAILED);
    PFN_vkCreateInstance create_instance =
        (PFN_vkCreateInstance)vk_icdGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    if (!create_instance) return fail(b, "vk_icdGetInstanceProcAddr(vkCreateInstance)", VK_ERROR_INITIALIZATION_FAILED);
    const char *inst_ext[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_DISPLAY_EXTENSION_NAME};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "recompia-ps5-test",
                             .apiVersion = VK_API_VERSION_1_1};
    VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
                                .enabledExtensionCount = 2, .ppEnabledExtensionNames = inst_ext};
    VkResult r = create_instance(&ici, NULL, &b->instance);
    if (r != VK_SUCCESS) return fail(b, "vkCreateInstance", r);
#define VKB_LOAD_I(name)                                                                     \
    name = (PFN_##name)vk_icdGetInstanceProcAddr(b->instance, #name);                       \
    if (!name) return fail(b, "load " #name, VK_ERROR_INITIALIZATION_FAILED);
    VKB_INSTANCE_FUNCS(VKB_LOAD_I)
#undef VKB_LOAD_I

    uint32_t n = 1;
    r = vkEnumeratePhysicalDevices(b->instance, &n, &b->phys);
    if ((r != VK_SUCCESS && r != VK_INCOMPLETE) || !n) return fail(b, "vkEnumeratePhysicalDevices", r);
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT emh = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    bool emh_offered = has_device_extension(b->phys, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
    if (emh_offered) props.pNext = &emh;
    vkGetPhysicalDeviceProperties2(b->phys, &props);
    const VkPhysicalDeviceProperties *p = &props.properties;
    say("vk: device \"%s\" vendor %#x device %#x api %u.%u.%u driver %#x", p->deviceName, p->vendorID, p->deviceID,
        VK_API_VERSION_MAJOR(p->apiVersion), VK_API_VERSION_MINOR(p->apiVersion), VK_API_VERSION_PATCH(p->apiVersion),
        p->driverVersion);
    vkGetPhysicalDeviceMemoryProperties(b->phys, &b->mem);
    for (uint32_t i = 0; i < b->mem.memoryHeapCount; i++)
        say("vk: heap %u: %llu MiB flags %#x", i, (unsigned long long)(b->mem.memoryHeaps[i].size >> 20),
            (unsigned)b->mem.memoryHeaps[i].flags);
    for (uint32_t i = 0; i < b->mem.memoryTypeCount; i++)
        say("vk: memory type %u: heap %u flags %#x", i, b->mem.memoryTypes[i].heapIndex,
            (unsigned)b->mem.memoryTypes[i].propertyFlags);
    say("vk: VK_EXT_external_memory_host offered=%d minImportedHostPointerAlignment=%#llx", emh_offered,
        (unsigned long long)(emh_offered ? emh.minImportedHostPointerAlignment : 0));

    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(b->phys, &nq, NULL);
    VkQueueFamilyProperties qf[16];
    if (nq > 16) nq = 16;
    vkGetPhysicalDeviceQueueFamilyProperties(b->phys, &nq, qf);
    b->family = UINT32_MAX;
    for (uint32_t i = 0; i < nq; i++)
        if ((qf[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && b->family == UINT32_MAX) b->family = i;
    if (b->family == UINT32_MAX) return fail(b, "graphics queue family", VK_ERROR_INITIALIZATION_FAILED);

    if (!create_surface(b)) return false;
    VkBool32 supported = VK_FALSE;
    r = vkGetPhysicalDeviceSurfaceSupportKHR(b->phys, b->family, b->surface, &supported);
    if (r != VK_SUCCESS || !supported) return fail(b, "surface support for the graphics queue", r);

    const char *dev_ext[2] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME};
    b->has_emh = want_emh && emh_offered;
    b->emh_alignment = b->has_emh ? emh.minImportedHostPointerAlignment : 0;
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = b->family,
                                   .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1,
                              .pQueueCreateInfos = &qci, .enabledExtensionCount = b->has_emh ? 2u : 1u,
                              .ppEnabledExtensionNames = dev_ext};
    r = vkCreateDevice(b->phys, &dci, NULL, &b->device);
    if (r != VK_SUCCESS) return fail(b, "vkCreateDevice", r);
#define VKB_LOAD_D(name)                                                                     \
    name = (PFN_##name)vkGetDeviceProcAddr(b->device, #name);                               \
    if (!name) return fail(b, "load " #name, VK_ERROR_INITIALIZATION_FAILED);
    VKB_DEVICE_FUNCS(VKB_LOAD_D)
#undef VKB_LOAD_D
    vkGetMemoryHostPointerPropertiesEXT = b->has_emh ? (PFN_vkGetMemoryHostPointerPropertiesEXT)vkGetDeviceProcAddr(
                                                           b->device, "vkGetMemoryHostPointerPropertiesEXT")
                                                     : NULL;
    vkGetDeviceQueue(b->device, b->family, 0, &b->queue);

    if (!create_swapchain(b)) return false;
    VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                   .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
                                   .queueFamilyIndex = b->family};
    r = vkCreateCommandPool(b->device, &cpi, NULL, &b->pool);
    if (r != VK_SUCCESS) return fail(b, "vkCreateCommandPool", r);
    VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = b->pool,
                                       .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    r = vkAllocateCommandBuffers(b->device, &cai, &b->cmd);
    if (r != VK_SUCCESS) return fail(b, "vkAllocateCommandBuffers", r);
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    r = vkCreateFence(b->device, &fci, NULL, &b->fence);
    if (r != VK_SUCCESS) return fail(b, "vkCreateFence", r);
    VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    r = vkCreateSemaphore(b->device, &si, NULL, &b->acquired);
    if (r != VK_SUCCESS) return fail(b, "vkCreateSemaphore", r);
    return true;
}

bool vkb_present_color(VkBase *b, float red, float green, float blue) {
    if (b->gpu_stuck) return false;
    VkResult r = vkWaitForFences(b->device, 1, &b->fence, VK_TRUE, FENCE_TIMEOUT_NS);
    if (r != VK_SUCCESS) {
        fail(b, "frame fence wait", r);
        return false;
    }
    uint32_t image = 0;
    r = vkAcquireNextImageKHR(b->device, b->swapchain, ACQUIRE_TIMEOUT_NS, b->acquired, VK_NULL_HANDLE, &image);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        if (b->acquire_failures++ < 8) say("vk: acquire failed (VkResult %d)", (int)r);
        return false;
    }
    vkResetCommandBuffer(b->cmd, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if ((r = vkBeginCommandBuffer(b->cmd, &bi)) != VK_SUCCESS) {
        fail(b, "vkBeginCommandBuffer (frame)", r);   // failed_step set: no more frames (the acquire is spent)
        return false;
    }
    VkClearValue clear = {.color = {.float32 = {red, green, blue, 1.0f}}};
    VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = b->render_pass,
                                 .framebuffer = b->framebuffers[image], .renderArea = {{0, 0}, b->extent},
                                 .clearValueCount = 1, .pClearValues = &clear};
    vkCmdBeginRenderPass(b->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    if (b->tri_pipe) {
        vkCmdBindPipeline(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, b->tri_pipe);
        VkViewport vp = {0, 0, (float)b->extent.width, (float)b->extent.height, 0, 1};
        VkRect2D sc = {{0, 0}, b->extent};
        vkCmdSetViewport(b->cmd, 0, 1, &vp);
        vkCmdSetScissor(b->cmd, 0, 1, &sc);
        vkCmdPushConstants(b->cmd, b->tri_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof b->tri_color, b->tri_color);
        vkCmdDraw(b->cmd, 3, 1, 0, 0);
    }
    vkCmdEndRenderPass(b->cmd);
    if ((r = vkEndCommandBuffer(b->cmd)) != VK_SUCCESS) {   // never submit a command buffer that failed to record
        fail(b, "vkEndCommandBuffer (frame)", r);
        return false;
    }
    vkResetFences(b->device, 1, &b->fence);   // only now: a frame not submitted leaves the fence signalled
    VkPipelineStageFlags wait = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = 1, .pWaitSemaphores = &b->acquired,
                       .pWaitDstStageMask = &wait, .commandBufferCount = 1, .pCommandBuffers = &b->cmd,
                       .signalSemaphoreCount = 1, .pSignalSemaphores = &b->rendered[image]};
    r = vkQueueSubmit(b->queue, 1, &si, b->fence);
    if (r != VK_SUCCESS) {
        fail(b, "vkQueueSubmit (frame)", r);
        return false;
    }
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &b->rendered[image], .swapchainCount = 1, .pSwapchains = &b->swapchain,
                           .pImageIndices = &image};
    r = vkQueuePresentKHR(b->queue, &pi);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {
        if (b->present_failures++ < 8) say("vk: present failed (VkResult %d)", (int)r);
        return false;
    }
    b->frames++;
    return true;
}

int vkb_memory_type(const VkBase *b, uint32_t allowed, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < b->mem.memoryTypeCount; i++)
        if ((allowed & (1u << i)) && (b->mem.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

void vkb_destroy(VkBase *b) {
    if (b->device && !(vkDestroyDevice && vkWaitForFences && vkDeviceWaitIdle)) {
        say("vk: device functions missing; leaving the device and instance to the process exit");
        return;   // never destroy the instance under a live device
    }
    if (b->gpu_stuck) {
        say("vk: a submission never finished; leaving the device and instance to the process exit");
        return;
    }
    if (b->device) {
        // Bounded: a GPU that never finishes leaves everything in place (the process exit frees it) rather than
        // destroying objects it may still use, or blocking forever in vkDeviceWaitIdle.
        if (b->fence && vkWaitForFences(b->device, 1, &b->fence, VK_TRUE, FENCE_TIMEOUT_NS) != VK_SUCCESS) {
            say("vk: the last frame did not finish in time; leaving the device and instance as they are");
            return;
        }
        vkDeviceWaitIdle(b->device);
        if (b->acquired) vkDestroySemaphore(b->device, b->acquired, NULL);
        if (b->fence) vkDestroyFence(b->device, b->fence, NULL);
        if (b->pool) vkDestroyCommandPool(b->device, b->pool, NULL);
        if (b->tri_pipe) vkDestroyPipeline(b->device, b->tri_pipe, NULL);
        if (b->tri_layout) vkDestroyPipelineLayout(b->device, b->tri_layout, NULL);
        for (uint32_t i = 0; i < VKB_MAX_IMAGES; i++) {
            if (b->rendered[i]) vkDestroySemaphore(b->device, b->rendered[i], NULL);
            if (b->framebuffers[i]) vkDestroyFramebuffer(b->device, b->framebuffers[i], NULL);
            if (b->views[i]) vkDestroyImageView(b->device, b->views[i], NULL);
        }
        if (b->render_pass) vkDestroyRenderPass(b->device, b->render_pass, NULL);
        if (b->swapchain) vkDestroySwapchainKHR(b->device, b->swapchain, NULL);
        vkDestroyDevice(b->device, NULL);
    }
    if (b->instance && vkDestroyInstance) {
        if (b->surface && vkDestroySurfaceKHR) vkDestroySurfaceKHR(b->instance, b->surface, NULL);
        vkDestroyInstance(b->instance, NULL);
    }
    memset(b, 0, sizeof *b);
}

// ---- the triangle

static bool make_pipeline(VkBase *b, VkRenderPass rp, VkPipeline *out) {
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = sizeof tri_vert_spv, .pCode = tri_vert_spv};
    VkShaderModuleCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                    .codeSize = sizeof tri_frag_spv, .pCode = tri_frag_spv};
    VkResult r = vkCreateShaderModule(b->device, &vci, NULL, &vs);
    if (r == VK_SUCCESS) r = vkCreateShaderModule(b->device, &fci, NULL, &fs);
    if (r != VK_SUCCESS) {
        say("vk: triangle: vkCreateShaderModule rc=%d", (int)r);
    } else {
        VkPipelineShaderStageCreateInfo st[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
             .module = vs, .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
             .module = fs, .pName = "main"}};
        VkPipelineVertexInputStateCreateInfo vin = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        VkPipelineViewportStateCreateInfo vps = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                                                 .viewportCount = 1, .scissorCount = 1};
        VkPipelineRasterizationStateCreateInfo rs = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
            .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1.0f};
        VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                   .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState att = {
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                              VK_COLOR_COMPONENT_A_BIT};
        VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                  .attachmentCount = 1, .pAttachments = &att};
        VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                               .dynamicStateCount = 2, .pDynamicStates = dyn};
        VkGraphicsPipelineCreateInfo gpi = {
            .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = st,
            .pVertexInputState = &vin, .pInputAssemblyState = &ia, .pViewportState = &vps, .pRasterizationState = &rs,
            .pMultisampleState = &ms, .pColorBlendState = &cb, .pDynamicState = &ds, .layout = b->tri_layout,
            .renderPass = rp, .subpass = 0, .basePipelineIndex = -1};
        uint64_t t0 = now_ns();
        r = vkCreateGraphicsPipelines(b->device, VK_NULL_HANDLE, 1, &gpi, NULL, out);
        if (r != VK_SUCCESS) {
            *out = VK_NULL_HANDLE;
            say("vk: triangle: vkCreateGraphicsPipelines rc=%d", (int)r);
        } else
            say("vk: triangle: graphics pipeline made in %.1f ms (vertex %zu + fragment %zu bytes of SPIR-V)",
                (now_ns() - t0) / 1e6, sizeof tri_vert_spv, sizeof tri_frag_spv);
    }
    if (vs) vkDestroyShaderModule(b->device, vs, NULL);
    if (fs) vkDestroyShaderModule(b->device, fs, NULL);
    return r == VK_SUCCESS;
}

bool vkb_triangle_init(VkBase *b) {
    if (!b->device || !b->render_pass) return false;
    VkPushConstantRange pc = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof b->tri_color};
    VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                     .pushConstantRangeCount = 1, .pPushConstantRanges = &pc};
    VkResult r = vkCreatePipelineLayout(b->device, &li, NULL, &b->tri_layout);
    if (r != VK_SUCCESS) {
        b->tri_layout = VK_NULL_HANDLE;
        say("vk: triangle: vkCreatePipelineLayout rc=%d", (int)r);
        return false;
    }
    VkPipeline pipe = VK_NULL_HANDLE;
    if (!make_pipeline(b, b->render_pass, &pipe)) return false;
    b->tri_pipe = pipe;
    if (!b->tri_color[3]) {   // a default colour until the caller sets one
        b->tri_color[0] = 1.0f, b->tri_color[1] = 0.75f, b->tri_color[2] = 0.25f, b->tri_color[3] = 1.0f;
    }
    return true;
}

static uint8_t unorm8(float v) { return (uint8_t)(v <= 0 ? 0 : v >= 1 ? 255 : (int)(v * 255.0f + 0.5f)); }

static bool near_px(uint32_t got, const float rgba[4]) {   // R8G8B8A8 bytes R, G, B, A in memory order
    for (int i = 0; i < 4; i++) {
        int g = (int)((got >> (8 * i)) & 0xff), w = unorm8(rgba[i]);
        if (g < w - 1 || g > w + 1) return false;
    }
    return true;
}

VkbDrawCheck vkb_triangle_check(VkBase *b) {
    VkbDrawCheck out = {0};
    const VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    const uint32_t n = VKB_CHECK_SIZE;
    // The triangle (shaders/tri.vert) spans 0.6 of the half-size each way: base and height 1.2 * n / 2.
    double area = 0.5 * (1.2 * n / 2) * (1.2 * n / 2);
    out.expected_lo = (uint32_t)(area * 0.88), out.expected_hi = (uint32_t)(area * 1.12);
    if (!b->device || !b->tri_layout) return out;
    const float clear_c[4] = {0.0f, 0.0f, 0.5f, 1.0f}, tri_c[4] = {1.0f, 0.75f, 0.25f, 1.0f};
    VkRenderPass rp = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkImage img = VK_NULL_HANDLE;
    VkDeviceMemory img_mem = VK_NULL_HANDLE, buf_mem = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    void *cpu = NULL;
    const char *step = NULL;
    VkResult r = VK_SUCCESS;

    VkAttachmentDescription color = {.format = fmt, .samples = VK_SAMPLE_COUNT_1_BIT,
                                     .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
                                     .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
                                     .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
                                     .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
                                     .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
                                .pColorAttachments = &ref};
    VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
                                  .pAttachments = &color, .subpassCount = 1, .pSubpasses = &sub};
    VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = fmt,
                            .extent = {n, n, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
                            .tiling = VK_IMAGE_TILING_OPTIMAL,
                            .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            .sharingMode = VK_SHARING_MODE_EXCLUSIVE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)n * n * 4,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkMemoryRequirements ir, br;
    if ((r = vkCreateRenderPass(b->device, &rpi, NULL, &rp)) != VK_SUCCESS) { step = "render pass"; goto done; }
    if (!make_pipeline(b, rp, &pipe)) { step = "pipeline"; goto done; }
    if ((r = vkCreateImage(b->device, &ii, NULL, &img)) != VK_SUCCESS) { step = "image"; goto done; }
    vkGetImageMemoryRequirements(b->device, img, &ir);
    int it = vkb_memory_type(b, ir.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (it < 0) it = vkb_memory_type(b, ir.memoryTypeBits, 0);
    VkMemoryAllocateInfo iai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = ir.size,
                                .memoryTypeIndex = (uint32_t)it};
    if (it < 0 || (r = vkAllocateMemory(b->device, &iai, NULL, &img_mem)) != VK_SUCCESS) { step = "image memory"; goto done; }
    if ((r = vkBindImageMemory(b->device, img, img_mem, 0)) != VK_SUCCESS) { step = "image bind"; goto done; }
    VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img,
                                .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = fmt,
                                .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    if ((r = vkCreateImageView(b->device, &vi, NULL, &view)) != VK_SUCCESS) { step = "image view"; goto done; }
    VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = rp,
                                  .attachmentCount = 1, .pAttachments = &view, .width = n, .height = n, .layers = 1};
    if ((r = vkCreateFramebuffer(b->device, &fi, NULL, &fb)) != VK_SUCCESS) { step = "framebuffer"; goto done; }
    if ((r = vkCreateBuffer(b->device, &bi, NULL, &buf)) != VK_SUCCESS) { step = "buffer"; goto done; }
    vkGetBufferMemoryRequirements(b->device, buf, &br);
    int bt = vkb_memory_type(b, br.memoryTypeBits,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo bai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = br.size,
                                .memoryTypeIndex = (uint32_t)bt};
    if (bt < 0 || (r = vkAllocateMemory(b->device, &bai, NULL, &buf_mem)) != VK_SUCCESS) { step = "buffer memory"; goto done; }
    if ((r = vkBindBufferMemory(b->device, buf, buf_mem, 0)) != VK_SUCCESS) { step = "buffer bind"; goto done; }
    if ((r = vkMapMemory(b->device, buf_mem, 0, bi.size, 0, &cpu)) != VK_SUCCESS) { step = "map"; goto done; }
    memset(cpu, 0xEE, bi.size);
    VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if ((r = vkCreateFence(b->device, &fci, NULL, &fence)) != VK_SUCCESS) { step = "fence"; goto done; }
    // The frame command buffer is free once the last frame's fence has signalled.
    if ((r = vkWaitForFences(b->device, 1, &b->fence, VK_TRUE, 2000000000ull)) != VK_SUCCESS) {
        step = "last frame";
        out.done = -1;
        b->gpu_stuck = true;
        fail(b, "frame fence wait (before the triangle check)", r);
        goto done;
    }
    vkResetCommandBuffer(b->cmd, 0);
    VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    if ((r = vkBeginCommandBuffer(b->cmd, &cbi)) != VK_SUCCESS) { step = "begin"; goto done; }
    VkClearValue cv = {.color = {.float32 = {clear_c[0], clear_c[1], clear_c[2], clear_c[3]}}};
    VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = rp,
                                 .framebuffer = fb, .renderArea = {{0, 0}, {n, n}}, .clearValueCount = 1,
                                 .pClearValues = &cv};
    vkCmdBeginRenderPass(b->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(b->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    VkViewport vp = {0, 0, (float)n, (float)n, 0, 1};
    VkRect2D sc = {{0, 0}, {n, n}};
    vkCmdSetViewport(b->cmd, 0, 1, &vp);
    vkCmdSetScissor(b->cmd, 0, 1, &sc);
    vkCmdPushConstants(b->cmd, b->tri_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof tri_c, tri_c);
    vkCmdDraw(b->cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(b->cmd);
    VkImageMemoryBarrier ib = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                               .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
                               .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
                               .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vkCmdPipelineBarrier(b->cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         NULL, 0, NULL, 1, &ib);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {n, n, 1}};
    vkCmdCopyImageToBuffer(b->cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
    VkBufferMemoryBarrier hb = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .buffer = buf, .size = VK_WHOLE_SIZE};
    vkCmdPipelineBarrier(b->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &hb, 0,
                         NULL);
    if ((r = vkEndCommandBuffer(b->cmd)) != VK_SUCCESS) { step = "end (recording failed)"; goto done; }
    VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &b->cmd};
    uint64_t t0 = now_ns();
    if ((r = vkQueueSubmit(b->queue, 1, &si, fence)) != VK_SUCCESS) { step = "submit"; goto done; }
    if ((r = vkWaitForFences(b->device, 1, &fence, VK_TRUE, 5000000000ull)) != VK_SUCCESS) {
        step = "GPU wait (did not finish in 5 s)";
        out.done = -1;
        b->gpu_stuck = true;   // the frame command buffer is still pending: no more frames, nothing destroyed
        fail(b, "triangle check GPU wait", r);
        goto done;
    }
    out.gpu_ms = (now_ns() - t0) / 1e6;
    out.done = 1;
    {
        const uint32_t *px = cpu;
        for (uint32_t i = 0; i < n * n; i++) out.covered += near_px(px[i], tri_c);
        out.center_px = px[(n / 2) * n + n / 2];
        out.corner_px = px[0];
        out.center_ok = near_px(out.center_px, tri_c);
        out.corners_ok = near_px(px[0], clear_c) && near_px(px[n - 1], clear_c) &&
                         near_px(px[(n - 1) * n], clear_c) && near_px(px[n * n - 1], clear_c);
        out.ok = out.center_ok && out.corners_ok && out.covered >= out.expected_lo && out.covered <= out.expected_hi;
    }
done:
    if (step) say("vk: triangle check: %s failed (VkResult %d)", step, (int)r);
    if (out.done < 0) {   // the GPU may still use these: leave them to the process exit
        say("vk: triangle check: leaving its objects in place");
        return out;
    }
    if (cpu) vkUnmapMemory(b->device, buf_mem);
    if (fence) vkDestroyFence(b->device, fence, NULL);
    if (buf) vkDestroyBuffer(b->device, buf, NULL);
    if (buf_mem) vkFreeMemory(b->device, buf_mem, NULL);
    if (fb) vkDestroyFramebuffer(b->device, fb, NULL);
    if (view) vkDestroyImageView(b->device, view, NULL);
    if (img) vkDestroyImage(b->device, img, NULL);
    if (img_mem) vkFreeMemory(b->device, img_mem, NULL);
    if (pipe) vkDestroyPipeline(b->device, pipe, NULL);
    if (rp) vkDestroyRenderPass(b->device, rp, NULL);
    return out;
}
