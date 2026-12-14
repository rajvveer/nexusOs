/* NexusOS games round: Vulkan test program (see wgcommon.h for the scene, the command line and the output).
 *
 *   wgvk.exe [--hold S --quit-file P] [--size WxH]
 *
 * vulkan-1.dll is loaded at run time (the headers are Khronos' vulkan_core.h, see tests/wine_gfx.py). It lists the
 * instance extensions and physical devices (name, type, API version), creates a Win32 surface, a device and a swap
 * chain, and draws the scene with a graphics pipeline (SPIR-V from wgspv.h: vertex buffer, sampled 2x2 texture
 * through a descriptor set, depth test, alpha blending). Stages:
 *   vulkan   the swap chain image is copied to a buffer, mapped and checked, then presented
 *   resized  the window grown to 800x600, the swap chain recreated
 * The lit quad's colour is computed on the CPU (the shaders are assembled by hand and kept minimal). */
#define VK_USE_PLATFORM_WIN32_KHR
#define VK_NO_PROTOTYPES
#include "wgcommon.h"
#include <vulkan/vulkan.h>
#include "wgspv.h"

#define VK_FUNCTIONS(X) \
    X(vkCreateInstance) X(vkDestroyInstance) X(vkEnumerateInstanceExtensionProperties) X(vkEnumeratePhysicalDevices) X(vkGetPhysicalDeviceProperties) \
    X(vkGetPhysicalDeviceQueueFamilyProperties) X(vkGetPhysicalDeviceMemoryProperties) X(vkCreateWin32SurfaceKHR) X(vkDestroySurfaceKHR) \
    X(vkGetPhysicalDeviceSurfaceSupportKHR) X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR) X(vkGetPhysicalDeviceSurfaceFormatsKHR) \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR) X(vkCreateDevice) X(vkDestroyDevice) X(vkGetDeviceQueue) X(vkDeviceWaitIdle) X(vkCreateSwapchainKHR) \
    X(vkDestroySwapchainKHR) X(vkGetSwapchainImagesKHR) X(vkAcquireNextImageKHR) X(vkQueuePresentKHR) X(vkCreateImageView) X(vkDestroyImageView) \
    X(vkCreateImage) X(vkDestroyImage) X(vkGetImageMemoryRequirements) X(vkAllocateMemory) X(vkFreeMemory) X(vkBindImageMemory) X(vkCreateBuffer) \
    X(vkDestroyBuffer) X(vkGetBufferMemoryRequirements) X(vkBindBufferMemory) X(vkMapMemory) X(vkUnmapMemory) X(vkCreateSampler) X(vkDestroySampler) \
    X(vkCreateRenderPass) X(vkDestroyRenderPass) X(vkCreateFramebuffer) X(vkDestroyFramebuffer) X(vkCreateShaderModule) X(vkDestroyShaderModule) \
    X(vkCreateDescriptorSetLayout) X(vkDestroyDescriptorSetLayout) X(vkCreateDescriptorPool) X(vkDestroyDescriptorPool) X(vkAllocateDescriptorSets) \
    X(vkUpdateDescriptorSets) X(vkCreatePipelineLayout) X(vkDestroyPipelineLayout) X(vkCreateGraphicsPipelines) X(vkDestroyPipeline) X(vkCreateCommandPool) \
    X(vkDestroyCommandPool) X(vkAllocateCommandBuffers) X(vkBeginCommandBuffer) X(vkEndCommandBuffer) X(vkCmdBeginRenderPass) X(vkCmdEndRenderPass) \
    X(vkCmdBindPipeline) X(vkCmdBindDescriptorSets) X(vkCmdBindVertexBuffers) X(vkCmdSetViewport) X(vkCmdSetScissor) X(vkCmdDraw) X(vkCmdPipelineBarrier) \
    X(vkCmdCopyImageToBuffer) X(vkCmdCopyBufferToImage) X(vkQueueSubmit) X(vkQueueWaitIdle) X(vkCreateSemaphore) X(vkDestroySemaphore)
#define DECLARE(name) static PFN_##name p_##name;
VK_FUNCTIONS(DECLARE)

static HWND window; static int client_w, client_h;
static VkInstance instance; static VkPhysicalDevice gpu; static VkDevice device; static VkQueue queue; static uint32_t family;
static VkSurfaceKHR surface; static VkSwapchainKHR swapchain; static VkFormat format; static VkExtent2D extent; static int format_bgr;
#define MAX_IMAGES 8
static VkImage images[MAX_IMAGES]; static VkImageView views[MAX_IMAGES]; static VkFramebuffer framebuffers[MAX_IMAGES]; static uint32_t image_count;
static VkImage depth_image, texture_image; static VkDeviceMemory depth_memory, texture_memory, vertex_memory, read_memory, upload_memory;
static VkImageView depth_view, texture_view; static VkSampler sampler; static VkBuffer vertex_buffer, read_buffer, upload_buffer; static VkDeviceSize read_size;
static VkRenderPass render_pass; static VkPipelineLayout pipeline_layout; static VkPipeline pipelines[2]; static VkDescriptorSetLayout set_layout;
static VkDescriptorPool pool; static VkDescriptorSet descriptor_set; static VkCommandPool command_pool; static VkCommandBuffer command;
static VkSemaphore acquired, rendered; static VkPhysicalDeviceMemoryProperties memory_properties;
struct vk_vertex { float x, y, z, r, g, b, a, u, v, k; };

static int vk_check(VkResult result, const char* what) { return wg_check(result == VK_SUCCESS, what, result != VK_SUCCESS ? "VkResult=%d" : NULL, (int)result); }
static int memory_type(uint32_t bits, VkMemoryPropertyFlags wanted, uint32_t* index) {
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (memory_properties.memoryTypes[i].propertyFlags & wanted) == wanted) { *index = i; return 1; }
    return 0;
}
static int buffer_create(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer* buffer, VkDeviceMemory* memory, const char* what) {
    VkBufferCreateInfo info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkMemoryRequirements need; VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    if (p_vkCreateBuffer(device, &info, NULL, buffer) != VK_SUCCESS) return wg_check(0, what, "vkCreateBuffer");
    p_vkGetBufferMemoryRequirements(device, *buffer, &need); allocate.allocationSize = need.size;
    if (!memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &allocate.memoryTypeIndex)) return wg_check(0, what, "no host-visible memory type");
    if (p_vkAllocateMemory(device, &allocate, NULL, memory) != VK_SUCCESS || p_vkBindBufferMemory(device, *buffer, *memory, 0) != VK_SUCCESS) return wg_check(0, what, "memory");
    return 1;
}
static int image_create(uint32_t width, uint32_t height, VkFormat image_format, VkImageUsageFlags usage, VkImageAspectFlags aspect, VkImage* image, VkDeviceMemory* memory,
                        VkImageView* view, const char* what) {
    VkImageCreateInfo info = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = image_format, .extent = {width, height, 1}, .mipLevels = 1,
                              .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
                              .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VkMemoryRequirements need; VkMemoryAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    if (p_vkCreateImage(device, &info, NULL, image) != VK_SUCCESS) return wg_check(0, what, "vkCreateImage");
    p_vkGetImageMemoryRequirements(device, *image, &need); allocate.allocationSize = need.size;
    if (!memory_type(need.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &allocate.memoryTypeIndex) && !memory_type(need.memoryTypeBits, 0, &allocate.memoryTypeIndex)) return wg_check(0, what, "no memory type");
    if (p_vkAllocateMemory(device, &allocate, NULL, memory) != VK_SUCCESS || p_vkBindImageMemory(device, *image, *memory, 0) != VK_SUCCESS) return wg_check(0, what, "memory");
    VkImageViewCreateInfo view_info = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = image_format,
                                       .subresourceRange = {aspect, 0, 1, 0, 1}};
    if (p_vkCreateImageView(device, &view_info, NULL, view) != VK_SUCCESS) return wg_check(0, what, "vkCreateImageView");
    return 1;
}
static void barrier(VkImage image, VkImageLayout from, VkImageLayout to, VkAccessFlags source_access, VkAccessFlags target_access, VkPipelineStageFlags source, VkPipelineStageFlags target) {
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = source_access, .dstAccessMask = target_access, .oldLayout = from, .newLayout = to,
                              .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image,
                              .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    p_vkCmdPipelineBarrier(command, source, target, 0, 0, NULL, 0, NULL, 1, &b);
}
static int submit_and_wait(const VkSemaphore* wait, const VkSemaphore* signal) {
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = wait ? 1 : 0, .pWaitSemaphores = wait, .pWaitDstStageMask = &stage,
                           .commandBufferCount = 1, .pCommandBuffers = &command, .signalSemaphoreCount = signal ? 1 : 0, .pSignalSemaphores = signal};
    VkResult r = p_vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE); if (r == VK_SUCCESS) r = p_vkQueueWaitIdle(queue);
    return r == VK_SUCCESS;
}
static int begin_commands(void) {
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    return p_vkBeginCommandBuffer(command, &begin) == VK_SUCCESS;
}

/* ---- swap chain and what depends on its size ---- */
static void swapchain_release(void) {
    for (uint32_t i = 0; i < image_count; i++) { if (framebuffers[i]) p_vkDestroyFramebuffer(device, framebuffers[i], NULL); if (views[i]) p_vkDestroyImageView(device, views[i], NULL); framebuffers[i] = VK_NULL_HANDLE; views[i] = VK_NULL_HANDLE; }
    image_count = 0;
    if (depth_view) { p_vkDestroyImageView(device, depth_view, NULL); depth_view = VK_NULL_HANDLE; }
    if (depth_image) { p_vkDestroyImage(device, depth_image, NULL); depth_image = VK_NULL_HANDLE; }
    if (depth_memory) { p_vkFreeMemory(device, depth_memory, NULL); depth_memory = VK_NULL_HANDLE; }
    if (read_buffer) { p_vkDestroyBuffer(device, read_buffer, NULL); read_buffer = VK_NULL_HANDLE; }
    if (read_memory) { p_vkFreeMemory(device, read_memory, NULL); read_memory = VK_NULL_HANDLE; }
}
static int swapchain_create(const char* stage) {
    VkSurfaceCapabilitiesKHR caps; char what[120];
    snprintf(what, sizeof(what), "%s: surface capabilities", stage);
    if (!vk_check(p_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gpu, surface, &caps), what)) return 0;
    extent = caps.currentExtent;
    if (extent.width == 0xFFFFFFFFu) { extent.width = (uint32_t)client_w; extent.height = (uint32_t)client_h; }
    uint32_t count = caps.minImageCount + 1; if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    VkCompositeAlphaFlagBitsKHR alpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR : VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    snprintf(what, sizeof(what), "%s: the surface allows copies from its images (TRANSFER_SRC, for the read-back)", stage);
    wg_check((caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0, what, "usage=0x%x", (unsigned)caps.supportedUsageFlags);
    VkSwapchainKHR old = swapchain;
    VkSwapchainCreateInfoKHR info = {.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface, .minImageCount = count, .imageFormat = format,
                                     .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = extent, .imageArrayLayers = 1,
                                     .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT),
                                     .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform, .compositeAlpha = alpha,
                                     .presentMode = VK_PRESENT_MODE_FIFO_KHR, .clipped = VK_TRUE, .oldSwapchain = old};
    snprintf(what, sizeof(what), "%s: vkCreateSwapchainKHR %ux%u", stage, extent.width, extent.height);
    if (!vk_check(p_vkCreateSwapchainKHR(device, &info, NULL, &swapchain), what)) return 0;
    if (old) p_vkDestroySwapchainKHR(device, old, NULL);
    image_count = MAX_IMAGES;
    VkResult r = p_vkGetSwapchainImagesKHR(device, swapchain, &image_count, images);
    snprintf(what, sizeof(what), "%s: swap chain images", stage);
    if (!wg_check((r == VK_SUCCESS || r == VK_INCOMPLETE) && image_count > 0, what, "VkResult=%d count=%u", (int)r, image_count)) return 0;
    if (!image_create(extent.width, extent.height, VK_FORMAT_D16_UNORM, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, &depth_image, &depth_memory, &depth_view, "depth image")) return 0;
    for (uint32_t i = 0; i < image_count; i++) {
        VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = images[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
                                      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (p_vkCreateImageView(device, &view, NULL, &views[i]) != VK_SUCCESS) return wg_check(0, "swap chain image view", NULL);
        VkImageView attachments[2] = {views[i], depth_view};
        VkFramebufferCreateInfo fb = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = render_pass, .attachmentCount = 2, .pAttachments = attachments,
                                      .width = extent.width, .height = extent.height, .layers = 1};
        if (p_vkCreateFramebuffer(device, &fb, NULL, &framebuffers[i]) != VK_SUCCESS) return wg_check(0, "framebuffer", NULL);
    }
    read_size = (VkDeviceSize)extent.width * extent.height * 4;
    return buffer_create(read_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &read_buffer, &read_memory, "read-back buffer");
}

/* ---- one frame: draw, optionally copy the image to the read-back buffer, present ---- */
static int frame(const char* stage, int check) {
    uint32_t index = 0; char what[120];
    VkResult r = p_vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, acquired, VK_NULL_HANDLE, &index);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) { if (check) { snprintf(what, sizeof(what), "%s: vkAcquireNextImageKHR", stage); vk_check(r, what); } return 0; }
    if (!begin_commands()) return 0;
    VkClearValue clear[2] = {{.color = {.float32 = {WG_CLEAR_R / 255.0f, WG_CLEAR_G / 255.0f, WG_CLEAR_B / 255.0f, 1}}}, {.depthStencil = {1.0f, 0}}};
    VkRenderPassBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = render_pass, .framebuffer = framebuffers[index],
                                   .renderArea = {{0, 0}, extent}, .clearValueCount = 2, .pClearValues = clear};
    VkViewport viewport = {0, 0, (float)extent.width, (float)extent.height, 0, 1}; VkRect2D scissor = {{0, 0}, extent}; VkDeviceSize offset = 0;
    p_vkCmdBeginRenderPass(command, &begin, VK_SUBPASS_CONTENTS_INLINE);
    p_vkCmdSetViewport(command, 0, 1, &viewport); p_vkCmdSetScissor(command, 0, 1, &scissor);
    p_vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &descriptor_set, 0, NULL);
    p_vkCmdBindVertexBuffers(command, 0, 1, &vertex_buffer, &offset);
    for (int i = 0; i < WG_QUADS; i++) {
        p_vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[wg_quads[i].kind == WG_BLEND]);
        p_vkCmdDraw(command, 4, 1, (uint32_t)i * 4, 0);
    }
    p_vkCmdEndRenderPass(command);   /* the colour image is now TRANSFER_SRC_OPTIMAL */
    if (check) {
        VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {extent.width, extent.height, 1}};
        p_vkCmdCopyImageToBuffer(command, images[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, read_buffer, 1, &region);
    }
    barrier(images[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_ACCESS_TRANSFER_READ_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    int ok = p_vkEndCommandBuffer(command) == VK_SUCCESS && submit_and_wait(&acquired, &rendered);
    if (check) {
        snprintf(what, sizeof(what), "%s: frame rendered (queue submit)", stage); wg_check(ok, what, NULL);
        void* data = NULL;
        snprintf(what, sizeof(what), "%s: swap chain image copied to a buffer and mapped", stage);
        if (ok && vk_check(p_vkMapMemory(device, read_memory, 0, read_size, 0, &data), what)) {
            wg_verify(stage, data, (int)extent.width, (int)extent.height, (int)extent.width * 4, 0, format_bgr); p_vkUnmapMemory(device, read_memory);
        }
    }
    if (!ok) return 0;
    VkPresentInfoKHR present = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1, .pWaitSemaphores = &rendered, .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &index};
    r = p_vkQueuePresentKHR(queue, &present);
    if (check) { snprintf(what, sizeof(what), "%s: vkQueuePresentKHR", stage); wg_check(r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR, what, "VkResult=%d", (int)r); }
    return r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
}
static int hold_frame(void* unused) { (void)unused; return frame("hold", 0); }

static int resources_create(void) {
    /* render pass: colour (cleared, kept, left as a copy source) + 16-bit depth */
    VkAttachmentDescription attachments[2] = {
        {.format = format, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL},
        {.format = VK_FORMAT_D16_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
    VkAttachmentReference color = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL}, depth = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &color, .pDepthStencilAttachment = &depth};
    VkSubpassDependency dependency = {.srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0, .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                      .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT,
                                      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};
    VkRenderPassCreateInfo pass = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 2, .pAttachments = attachments, .subpassCount = 1, .pSubpasses = &subpass,
                                   .dependencyCount = 1, .pDependencies = &dependency};
    if (!vk_check(p_vkCreateRenderPass(device, &pass, NULL, &render_pass), "vkCreateRenderPass")) return 0;
    VkCommandPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
    VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    if (!vk_check(p_vkCreateCommandPool(device, &pool_info, NULL, &command_pool), "vkCreateCommandPool")) return 0;
    allocate.commandPool = command_pool;
    if (!vk_check(p_vkAllocateCommandBuffers(device, &allocate, &command), "vkAllocateCommandBuffers")) return 0;
    VkSemaphoreCreateInfo semaphore = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    if (p_vkCreateSemaphore(device, &semaphore, NULL, &acquired) != VK_SUCCESS || p_vkCreateSemaphore(device, &semaphore, NULL, &rendered) != VK_SUCCESS) return wg_check(0, "vkCreateSemaphore", NULL);
    /* vertices */
    static struct vk_vertex vertices[WG_QUADS * 4];
    for (int i = 0; i < WG_QUADS; i++) for (int k = 0; k < 4; k++) {
        const struct wg_quad* q = &wg_quads[i]; float u = (float)(k & 1), v = (float)(k >> 1), lit = q->kind == WG_LIT ? WG_LIGHT_COS : 1.0f;
        vertices[i * 4 + k] = (struct vk_vertex){u ? q->x1 : q->x0, v ? q->y1 : q->y0, q->z, q->r * lit, q->g * lit, q->b * lit, q->a, u, v, q->kind == WG_TEXTURED ? 1.0f : 0.0f};
    }
    void* data;
    if (!buffer_create(sizeof(vertices), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, &vertex_buffer, &vertex_memory, "vertex buffer")) return 0;
    if (!vk_check(p_vkMapMemory(device, vertex_memory, 0, sizeof(vertices), 0, &data), "vkMapMemory (vertices)")) return 0;
    memcpy(data, vertices, sizeof(vertices)); p_vkUnmapMemory(device, vertex_memory);
    /* 2x2 texture: staging buffer -> image */
    if (!buffer_create(16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, &upload_buffer, &upload_memory, "texture upload buffer")) return 0;
    if (!vk_check(p_vkMapMemory(device, upload_memory, 0, 16, 0, &data), "vkMapMemory (texture)")) return 0;
    memcpy(data, wg_texture_rgba, 16); p_vkUnmapMemory(device, upload_memory);
    if (!image_create(2, 2, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, &texture_image, &texture_memory, &texture_view, "texture image")) return 0;
    VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {2, 2, 1}};
    if (!begin_commands()) return wg_check(0, "vkBeginCommandBuffer", NULL);
    barrier(texture_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    p_vkCmdCopyBufferToImage(command, upload_buffer, texture_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    barrier(texture_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    if (!wg_check(p_vkEndCommandBuffer(command) == VK_SUCCESS && submit_and_wait(NULL, NULL), "texture upload (copy buffer to image)", NULL)) return 0;
    VkSamplerCreateInfo sampler_info = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
                                        .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST, .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .maxAnisotropy = 1};
    if (!vk_check(p_vkCreateSampler(device, &sampler_info, NULL, &sampler), "vkCreateSampler")) return 0;
    /* descriptor set */
    VkDescriptorSetLayoutBinding binding = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
    VkDescriptorSetLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding};
    VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
    VkDescriptorPoolCreateInfo dpool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size};
    if (!vk_check(p_vkCreateDescriptorSetLayout(device, &layout_info, NULL, &set_layout), "vkCreateDescriptorSetLayout") ||
        !vk_check(p_vkCreateDescriptorPool(device, &dpool, NULL, &pool), "vkCreateDescriptorPool")) return 0;
    VkDescriptorSetAllocateInfo set_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout};
    if (!vk_check(p_vkAllocateDescriptorSets(device, &set_info, &descriptor_set), "vkAllocateDescriptorSets")) return 0;
    VkDescriptorImageInfo image_info = {sampler, texture_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = descriptor_set, .dstBinding = 0, .descriptorCount = 1,
                                  .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image_info};
    p_vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
    /* pipelines: [0] opaque, [1] alpha blended */
    VkShaderModuleCreateInfo vs_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(wg_vertex_spv), .pCode = wg_vertex_spv};
    VkShaderModuleCreateInfo fs_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(wg_fragment_spv), .pCode = wg_fragment_spv};
    VkShaderModule vs, fs;
    if (!vk_check(p_vkCreateShaderModule(device, &vs_info, NULL, &vs), "vkCreateShaderModule (vertex)") || !vk_check(p_vkCreateShaderModule(device, &fs_info, NULL, &fs), "vkCreateShaderModule (fragment)")) return 0;
    VkPipelineLayoutCreateInfo pl = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout};
    if (!vk_check(p_vkCreatePipelineLayout(device, &pl, NULL, &pipeline_layout), "vkCreatePipelineLayout")) return 0;
    VkPipelineShaderStageCreateInfo stages[2] = {
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
        {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
    VkVertexInputBindingDescription vertex_binding = {0, sizeof(struct vk_vertex), VK_VERTEX_INPUT_RATE_VERTEX};
    VkVertexInputAttributeDescription attributes[3] = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0}, {1, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 12}, {2, 0, VK_FORMAT_R32G32B32_SFLOAT, 28}};
    VkPipelineVertexInputStateCreateInfo input = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .vertexBindingDescriptionCount = 1,
                                                  .pVertexBindingDescriptions = &vertex_binding, .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = attributes};
    VkPipelineInputAssemblyStateCreateInfo assembly = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP};
    VkPipelineViewportStateCreateInfo viewport = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    VkPipelineRasterizationStateCreateInfo raster = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL,
                                                     .cullMode = VK_CULL_MODE_NONE, .frontFace = VK_FRONT_FACE_CLOCKWISE, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo multisample = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineDepthStencilStateCreateInfo depth_state = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE,
                                                         .depthCompareOp = VK_COMPARE_OP_LESS, .maxDepthBounds = 1};
    VkDynamicState dynamic[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic_state = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dynamic};
    for (int blended = 0; blended < 2; blended++) {
        VkPipelineColorBlendAttachmentState attachment = {.blendEnable = blended ? VK_TRUE : VK_FALSE, .srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .colorBlendOp = VK_BLEND_OP_ADD, .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
            .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, .alphaBlendOp = VK_BLEND_OP_ADD,
            .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
        VkPipelineColorBlendStateCreateInfo blend = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &attachment};
        VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .stageCount = 2, .pStages = stages, .pVertexInputState = &input,
                                             .pInputAssemblyState = &assembly, .pViewportState = &viewport, .pRasterizationState = &raster, .pMultisampleState = &multisample,
                                             .pDepthStencilState = &depth_state, .pColorBlendState = &blend, .pDynamicState = &dynamic_state, .layout = pipeline_layout,
                                             .renderPass = render_pass};
        if (!vk_check(p_vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, NULL, &pipelines[blended]), blended ? "vkCreateGraphicsPipelines (blended)" : "vkCreateGraphicsPipelines")) return 0;
    }
    p_vkDestroyShaderModule(device, vs, NULL); p_vkDestroyShaderModule(device, fs, NULL);
    return 1;
}

int main(int argc, char** argv) {
    wg_parse(argc, argv, "vk");
    HMODULE library = LoadLibraryA("vulkan-1.dll");
    if (!wg_check(library != NULL, "vulkan-1.dll loads", "error=%lu", GetLastError())) return wg_summary();
    const char* missing = NULL;
#define LOAD(name) if (!(p_##name = (PFN_##name)(void*)GetProcAddress(library, #name)) && !missing) missing = #name;
    VK_FUNCTIONS(LOAD)
    if (!wg_check(!missing, "vulkan-1.dll exports the Vulkan 1.0, surface and swap chain functions", "missing=%s", missing ? missing : "-")) return wg_summary();
    VkResult (VKAPI_PTR *enumerate_version)(uint32_t*) = (void*)GetProcAddress(library, "vkEnumerateInstanceVersion"); uint32_t loader_version = VK_API_VERSION_1_0;
    if (enumerate_version) enumerate_version(&loader_version);
    VkExtensionProperties extensions[128]; uint32_t extension_count = 128; int has_surface = 0, has_win32 = 0;
    VkResult r = p_vkEnumerateInstanceExtensionProperties(NULL, &extension_count, extensions);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) extension_count = 0;
    for (uint32_t i = 0; i < extension_count; i++) { if (!strcmp(extensions[i].extensionName, "VK_KHR_surface")) has_surface = 1; if (!strcmp(extensions[i].extensionName, "VK_KHR_win32_surface")) has_win32 = 1; }
    wg_say("INFO instance-version=%u.%u.%u instance-extensions=%u", VK_VERSION_MAJOR(loader_version), VK_VERSION_MINOR(loader_version), VK_VERSION_PATCH(loader_version), extension_count);
    if (!wg_check(has_surface && has_win32, "the instance offers VK_KHR_surface and VK_KHR_win32_surface", "VkResult=%d extensions=%u", (int)r, extension_count)) return wg_summary();
    static const char* const instance_extensions[] = {"VK_KHR_surface", "VK_KHR_win32_surface"};
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "wgvk", .apiVersion = VK_API_VERSION_1_0};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app, .enabledExtensionCount = 2, .ppEnabledExtensionNames = instance_extensions};
    if (!vk_check(p_vkCreateInstance(&instance_info, NULL, &instance), "vkCreateInstance")) return wg_summary();
    VkPhysicalDevice devices[8]; uint32_t device_count = 8;
    r = p_vkEnumeratePhysicalDevices(instance, &device_count, devices);
    if (!wg_check((r == VK_SUCCESS || r == VK_INCOMPLETE) && device_count > 0, "vkEnumeratePhysicalDevices finds a device", "VkResult=%d count=%u", (int)r, device_count)) return wg_summary();
    window = wg_window(wg_args.width, wg_args.height, 0); if (!window) return wg_summary();
    RECT client; GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
    VkWin32SurfaceCreateInfoKHR surface_info = {.sType = VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR, .hinstance = GetModuleHandleW(NULL), .hwnd = window};
    if (!vk_check(p_vkCreateWin32SurfaceKHR(instance, &surface_info, NULL, &surface), "vkCreateWin32SurfaceKHR")) return wg_summary();
    static const char* const types[] = {"other", "integrated-gpu", "discrete-gpu", "virtual-gpu", "cpu"}; int chosen = -1;
    for (uint32_t i = 0; i < device_count; i++) {
        VkPhysicalDeviceProperties p; p_vkGetPhysicalDeviceProperties(devices[i], &p);
        wg_say("INFO device%u=\"%s\" type=%s api=%u.%u.%u vendor=0x%04x driver=0x%08x", i, p.deviceName, p.deviceType <= 4 ? types[p.deviceType] : "?", VK_VERSION_MAJOR(p.apiVersion),
               VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion), p.vendorID, p.driverVersion);
        VkQueueFamilyProperties families[16]; uint32_t family_count = 16; p_vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &family_count, families);
        for (uint32_t f = 0; f < family_count && chosen < 0; f++) {
            VkBool32 presentable = VK_FALSE; p_vkGetPhysicalDeviceSurfaceSupportKHR(devices[i], f, surface, &presentable);
            if ((families[f].queueFlags & VK_QUEUE_GRAPHICS_BIT) && presentable) { chosen = (int)i; family = f; }
        }
    }
    if (!wg_check(chosen >= 0, "a device has a graphics queue that can present to the window", NULL)) return wg_summary();
    gpu = devices[chosen]; p_vkGetPhysicalDeviceMemoryProperties(gpu, &memory_properties);
    { VkPhysicalDeviceProperties p; p_vkGetPhysicalDeviceProperties(gpu, &p); wg_say("INFO renderer=\"%s\" api=%u.%u.%u", p.deviceName, VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion), VK_VERSION_PATCH(p.apiVersion)); }
    float priority = 1; static const char* const device_extensions[] = {"VK_KHR_swapchain"};
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info, .enabledExtensionCount = 1,
                                      .ppEnabledExtensionNames = device_extensions};
    if (!vk_check(p_vkCreateDevice(gpu, &device_info, NULL, &device), "vkCreateDevice with VK_KHR_swapchain")) return wg_summary();
    p_vkGetDeviceQueue(device, family, 0, &queue);
    VkSurfaceFormatKHR formats[64]; uint32_t format_count = 64;
    r = p_vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, &format_count, formats);
    if (!wg_check((r == VK_SUCCESS || r == VK_INCOMPLETE) && format_count > 0, "the surface has formats", "VkResult=%d count=%u", (int)r, format_count)) return wg_summary();
    format = VK_FORMAT_UNDEFINED;
    for (uint32_t i = 0; i < format_count && format == VK_FORMAT_UNDEFINED; i++) if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM) { format = formats[i].format; format_bgr = 1; }
    for (uint32_t i = 0; i < format_count && format == VK_FORMAT_UNDEFINED; i++) if (formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) { format = formats[i].format; format_bgr = 0; }
    wg_say("INFO surface-formats=%u first=%d chosen=%d", format_count, (int)formats[0].format, (int)format);
    if (!wg_check(format != VK_FORMAT_UNDEFINED, "the surface offers an 8-bit UNORM BGRA or RGBA format", NULL)) return wg_summary();
    if (!resources_create() || !swapchain_create("vulkan")) return wg_summary();

    frame("vulkan", 1); wg_hold(window, "vulkan", hold_frame, NULL);

    RECT rect = {0, 0, 800, 600}; AdjustWindowRect(&rect, (DWORD)GetWindowLongW(window, GWL_STYLE), FALSE);
    SetWindowPos(window, NULL, 0, 0, rect.right - rect.left, rect.bottom - rect.top, SWP_NOMOVE | SWP_NOZORDER);
    for (int i = 0; i < 10; i++) { wg_pump(); Sleep(20); }
    GetClientRect(window, &client); client_w = client.right; client_h = client.bottom;
    wg_check(client_w == 800 && client_h == 600, "resized: the client area is 800x600", "got=%dx%d", client_w, client_h);
    p_vkDeviceWaitIdle(device); swapchain_release();
    if (swapchain_create("resized")) {
        wg_check(extent.width == 800 && extent.height == 600, "resized: the swap chain follows the window", "extent=%ux%u", extent.width, extent.height);
        frame("resized", 1); wg_hold(window, "resized", hold_frame, NULL);
    }

    p_vkDeviceWaitIdle(device); swapchain_release();
    p_vkDestroyPipeline(device, pipelines[0], NULL); p_vkDestroyPipeline(device, pipelines[1], NULL); p_vkDestroyPipelineLayout(device, pipeline_layout, NULL);
    p_vkDestroyDescriptorPool(device, pool, NULL); p_vkDestroyDescriptorSetLayout(device, set_layout, NULL); p_vkDestroySampler(device, sampler, NULL);
    p_vkDestroyImageView(device, texture_view, NULL); p_vkDestroyImage(device, texture_image, NULL); p_vkFreeMemory(device, texture_memory, NULL);
    p_vkDestroyBuffer(device, upload_buffer, NULL); p_vkFreeMemory(device, upload_memory, NULL); p_vkDestroyBuffer(device, vertex_buffer, NULL); p_vkFreeMemory(device, vertex_memory, NULL);
    p_vkDestroySemaphore(device, acquired, NULL); p_vkDestroySemaphore(device, rendered, NULL); p_vkDestroyCommandPool(device, command_pool, NULL);
    p_vkDestroyRenderPass(device, render_pass, NULL); p_vkDestroySwapchainKHR(device, swapchain, NULL);
    p_vkDestroyDevice(device, NULL); p_vkDestroySurfaceKHR(instance, surface, NULL); p_vkDestroyInstance(instance, NULL);
    wg_check(1, "every Vulkan object was destroyed without a crash", NULL);
    DestroyWindow(window);
    return wg_summary();
}
