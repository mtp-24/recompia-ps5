// Minimal Vulkan on the PS5's RADV for the test titles: instance, device, the VideoOut display through
// VK_KHR_display, a FIFO swapchain, cleared frames, and optionally one triangle drawn by a vertex and a fragment shader
// (title/shaders/, compiled into tri_spirv.h) in every frame, with an off-screen check of what the draw wrote.
#pragma once

#define VK_NO_PROTOTYPES
#include <stdbool.h>
#include <stdint.h>
#include <vulkan/vulkan.h>

#define VKB_INSTANCE_FUNCS(X)                                                                                        \
    X(vkDestroyInstance) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties)                              \
    X(vkGetPhysicalDeviceProperties2) X(vkGetPhysicalDeviceMemoryProperties) X(vkGetPhysicalDeviceQueueFamilyProperties) \
    X(vkEnumerateDeviceExtensionProperties) X(vkCreateDevice) X(vkGetDeviceProcAddr)                                \
    X(vkGetPhysicalDeviceDisplayPropertiesKHR) X(vkGetPhysicalDeviceDisplayPlanePropertiesKHR)                      \
    X(vkGetDisplayPlaneSupportedDisplaysKHR) X(vkGetDisplayModePropertiesKHR) X(vkGetDisplayPlaneCapabilitiesKHR)   \
    X(vkCreateDisplayPlaneSurfaceKHR) X(vkDestroySurfaceKHR) X(vkGetPhysicalDeviceSurfaceSupportKHR)                \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR)                            \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)

#define VKB_DEVICE_FUNCS(X)                                                                                          \
    X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkQueueWaitIdle) X(vkCreateSwapchainKHR)            \
    X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR)               \
    X(vkCreateImageView) X(vkDestroyImageView) X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer)  \
    X(vkDestroyFramebuffer) X(vkCreateCommandPool) X(vkDestroyCommandPool) X(vkAllocateCommandBuffers)              \
    X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkResetCommandBuffer) X(vkCmdBeginRenderPass)                   \
    X(vkCmdEndRenderPass) X(vkCmdFillBuffer) X(vkCmdCopyBuffer) X(vkCmdPipelineBarrier) X(vkQueueSubmit)            \
    X(vkCreateFence) X(vkDestroyFence) X(vkWaitForFences) X(vkResetFences) X(vkCreateSemaphore)                     \
    X(vkDestroySemaphore) X(vkCreateBuffer) X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements)                     \
    X(vkAllocateMemory) X(vkFreeMemory) X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory)                     \
    X(vkCreateShaderModule) X(vkDestroyShaderModule) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout)           \
    X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCmdBindPipeline) X(vkCmdSetViewport) X(vkCmdSetScissor)   \
    X(vkCmdPushConstants) X(vkCmdDraw) X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements)           \
    X(vkBindImageMemory) X(vkCmdCopyImageToBuffer)

#define VKB_DECLARE(name) extern PFN_##name name;
VKB_INSTANCE_FUNCS(VKB_DECLARE)
VKB_DEVICE_FUNCS(VKB_DECLARE)
#undef VKB_DECLARE
extern PFN_vkGetMemoryHostPointerPropertiesEXT vkGetMemoryHostPointerPropertiesEXT;   // NULL without the extension

#define VKB_MAX_IMAGES 4

typedef struct {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice device;
    VkQueue queue;
    uint32_t family;
    VkSurfaceKHR surface;
    VkExtent2D extent;
    uint32_t refresh_mhz;
    VkSurfaceFormatKHR format;
    VkSwapchainKHR swapchain;
    uint32_t image_count;
    VkImage images[VKB_MAX_IMAGES];
    VkImageView views[VKB_MAX_IMAGES];
    VkFramebuffer framebuffers[VKB_MAX_IMAGES];
    VkRenderPass render_pass;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;          // one frame in flight
    VkSemaphore acquired, rendered[VKB_MAX_IMAGES];
    VkPipelineLayout tri_layout;   // the triangle (vkb_triangle_init); drawn in every frame once tri_pipe is set
    VkPipeline tri_pipe;
    float tri_color[4];
    bool has_emh;           // VK_EXT_external_memory_host enabled on the device
    uint64_t emh_alignment; // minImportedHostPointerAlignment
    VkPhysicalDeviceMemoryProperties mem;
    uint32_t frames;        // presented
    uint32_t acquire_failures, present_failures;
    bool gpu_stuck;            // a submission never finished: nothing is destroyed, no frame is recorded
    const char *failed_step;   // the step that failed, for the result line
    VkResult failed_result;
} VkBase;

// want_emh: also enable VK_EXT_external_memory_host when the device offers it. Returns false with failed_step set.
bool vkb_init(VkBase *b, bool want_emh);
// One cleared frame, with the triangle in tri_color when tri_pipe is set, presented; waits for the previous one first
// (2 s at most). Returns false on any failure.
bool vkb_present_color(VkBase *b, float r, float g, float bl);
// The triangle's graphics pipeline (vertex and fragment shader, dynamic viewport and scissor, a push-constant colour),
// for the swapchain's render pass. Returns false and logs the step on failure; frames are then only cleared.
bool vkb_triangle_init(VkBase *b);

typedef struct {
    int done;                  // 1 checked, 0 not run (no pipeline, or a setup step failed), -1 the GPU did not finish
    uint32_t covered;          // pixels holding the triangle's colour, of VKB_CHECK_SIZE squared
    uint32_t expected_lo, expected_hi;   // the range the triangle's area allows
    bool center_ok, corners_ok, ok;
    uint32_t center_px, corner_px;       // the words read back (R8G8B8A8 words: R in the low byte)
    double gpu_ms;
} VkbDrawCheck;
#define VKB_CHECK_SIZE 64u
// Draws the triangle into a VKB_CHECK_SIZE square off-screen R8G8B8A8_UNORM image (with a pipeline of its own for
// that format), copies it to a host buffer and checks: the centre holds the triangle's colour, the four corners the
// clear colour, and the number of triangle pixels matches its area. A GPU that does not finish in 5 s leaves the objects in place (done = -1).
VkbDrawCheck vkb_triangle_check(VkBase *b);
// Waits for the GPU (bounded) and destroys everything vkb_init made. Safe after a partial init.
void vkb_destroy(VkBase *b);
// The memory type index among allowed bits that has all of want, or -1.
int vkb_memory_type(const VkBase *b, uint32_t allowed, VkMemoryPropertyFlags want);
