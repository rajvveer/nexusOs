/* Headless Vulkan 1.3 workload. Never count a CPU adapter as a hardware result. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define TRY(call) do { VkResult result_ = (call); if (result_ != VK_SUCCESS) { \
    fprintf(stderr, "%s returned %d\n", #call, result_); goto done; } } while (0)
enum { SIDE = 64 };

static VkShaderModule shader(VkDevice device, const char *file) {
    uint32_t code[4096];
    FILE *stream = fopen(file, "rb");
    if (!stream) return VK_NULL_HANDLE;
    size_t n = fread(code, 1, sizeof(code), stream);
    int valid = feof(stream) && !ferror(stream) && n >= 20 && !(n % 4);
    fclose(stream);
    VkShaderModuleCreateInfo info = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = n, .pCode = code};
    VkShaderModule module;
    if (!valid || vkCreateShaderModule(device, &info, NULL, &module)) return VK_NULL_HANDLE;
    return module;
}

static VkResult allocate(VkDevice d, const VkPhysicalDeviceMemoryProperties *memory,
                         VkMemoryRequirements req, VkMemoryPropertyFlags flags, VkDeviceMemory *out) {
    for (uint32_t i = 0; i < memory->memoryTypeCount; i++) {
        const VkMemoryType *type = &memory->memoryTypes[i];
        if (!(req.memoryTypeBits & (1u << i)) || (type->propertyFlags & flags) != flags) continue;
        const VkMemoryHeap *heap = &memory->memoryHeaps[type->heapIndex];
        if (heap->size < req.size) continue;
        VkMemoryAllocateInfo info = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size, .memoryTypeIndex = i};
        VkResult rc = vkAllocateMemory(d, &info, NULL, out);
        if (rc == VK_SUCCESS) {
            printf("heap=%u capacity=%llu MiB allocation=%llu bytes flags=%x\n", type->heapIndex,
                (unsigned long long)(heap->size >> 20), (unsigned long long)req.size, type->propertyFlags);
            return rc;
        }
    }
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

static int draw(VkPhysicalDevice gpu, int wallpaper) {
    const unsigned width = wallpaper ? 1920 : SIDE, height = wallpaper ? 1080 : SIDE;
    const unsigned bytes = width * height * 4;
    int success = 0;
    VkDevice d = NULL;
    VkImage image = 0;
    VkImageView view = 0;
    VkDeviceMemory local = 0, host = 0;
    VkBuffer staging = 0;
    VkCommandPool pool = 0;
    VkPipeline pipeline = 0;
    VkPipelineLayout layout = 0;
    VkShaderModule vert = 0, frag = 0;
    VkFence fence = 0;
    VkPhysicalDeviceMemoryProperties mem;
    vkGetPhysicalDeviceMemoryProperties(gpu, &mem);
    uint32_t extCount = 0;
    TRY(vkEnumerateDeviceExtensionProperties(gpu, NULL, &extCount, NULL));
    VkExtensionProperties *extensions = calloc(extCount, sizeof(*extensions));
    int budgetAvailable = 0;
    if (extensions) {
        if (vkEnumerateDeviceExtensionProperties(gpu, NULL, &extCount, extensions) == VK_SUCCESS)
            for (uint32_t i = 0; i < extCount; i++)
                if (!strcmp(extensions[i].extensionName, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) budgetAvailable = 1;
        free(extensions);
    }
    if (budgetAvailable) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 props = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, .pNext = &budget};
        vkGetPhysicalDeviceMemoryProperties2(gpu, &props);
        for (uint32_t i = 0; i < mem.memoryHeapCount; i++) {
            if (!(mem.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) continue;
            printf("Device-local heap %u budget=%llu MiB usage=%llu MiB\n", i,
                   (unsigned long long)(budget.heapBudget[i] >> 20),
                   (unsigned long long)(budget.heapUsage[i] >> 20));
        }
    }
    uint32_t count = 64, family = 0;
    VkQueueFamilyProperties queues[64];
    vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, queues);
    while (family < count && !(queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family++;
    if (family == count) return 0;
    float priority = 1;
    VkDeviceQueueCreateInfo queueInfo = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkPhysicalDeviceDynamicRenderingFeatures feature = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES, .dynamicRendering = VK_TRUE};
    VkDeviceCreateInfo deviceInfo = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &feature,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queueInfo};
    TRY(vkCreateDevice(gpu, &deviceInfo, NULL, &d));
    VkQueue queue;
    vkGetDeviceQueue(d, family, 0, &queue);

    VkMemoryRequirements req;
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageCreateInfo target = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = format, .extent = {width, height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    TRY(vkCreateImage(d, &target, NULL, &image));
    vkGetImageMemoryRequirements(d, image, &req);
    TRY(allocate(d, &mem, req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &local));
    TRY(vkBindImageMemory(d, image, local, 0));
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    TRY(vkCreateImageView(d, &vi, NULL, &view));
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    TRY(vkCreateBuffer(d, &bi, NULL, &staging));
    vkGetBufferMemoryRequirements(d, staging, &req);
    TRY(allocate(d, &mem, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &host));
    TRY(vkBindBufferMemory(d, staging, host, 0));

    vert = shader(d, wallpaper ? "/run/sky.vert.spv" : "/run/triangle.vert.spv");
    frag = shader(d, wallpaper ? "/run/sky.frag.spv" : "/run/triangle.frag.spv");
    if (!vert || !frag) goto done;
    VkPipelineShaderStageCreateInfo stages[] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vert, .pName = "main"},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = frag, .pName = "main"}};
    VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    TRY(vkCreatePipelineLayout(d, &li, NULL, &layout));
    VkPipelineRenderingCreateInfo rendering = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &format};
    VkPipelineVertexInputStateCreateInfo input = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
        .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    VkViewport viewport = {0, 0, width, height, 0, 1};
    VkRect2D rect = {{0, 0}, {width, height}};
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
        .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &rect};
    VkPipelineRasterizationStateCreateInfo raster = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
        .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1};
    VkPipelineMultisampleStateCreateInfo samples = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
        .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState attachment = {.colorWriteMask = 15};
    VkPipelineColorBlendStateCreateInfo blend = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
        .attachmentCount = 1, .pAttachments = &attachment};
    VkGraphicsPipelineCreateInfo pi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .pNext = &rendering, .stageCount = 2, .pStages = stages, .pVertexInputState = &input,
        .pInputAssemblyState = &assembly, .pViewportState = &vp, .pRasterizationState = &raster,
        .pMultisampleState = &samples, .pColorBlendState = &blend, .layout = layout};
    TRY(vkCreateGraphicsPipelines(d, 0, 1, &pi, NULL, &pipeline));

    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
    TRY(vkCreateCommandPool(d, &poolInfo, NULL, &pool));
    VkCommandBuffer cmd;
    VkCommandBufferAllocateInfo command = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .commandBufferCount = 1};
    TRY(vkAllocateCommandBuffers(d, &command, &cmd));
    VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    TRY(vkBeginCommandBuffer(cmd, &begin));
    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = vi.subresourceRange};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
    VkRenderingAttachmentInfo color = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view,
        .imageLayout = barrier.newLayout, .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue.color.float32 = {1, 0, 0, 1}};
    VkRenderingInfo render = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = rect, .layerCount = 1,
        .colorAttachmentCount = 1, .pColorAttachments = &color};
    vkCmdBeginRendering(cmd, &render);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    vkCmdEndRendering(cmd);
    barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barrier.oldLayout = barrier.newLayout;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, NULL, 0, NULL, 1, &barrier);
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                              .imageExtent = {width, height, 1}};
    vkCmdCopyImageToBuffer(cmd, image, barrier.newLayout, staging, 1, &copy);
    VkMemoryBarrier readback = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 1, &readback, 0, NULL, 0, NULL);
    TRY(vkEndCommandBuffer(cmd));
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    TRY(vkCreateFence(d, &fi, NULL, &fence));
    VkSubmitInfo submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
    TRY(vkQueueSubmit(queue, 1, &submit, fence));
    VkResult status = vkWaitForFences(d, 1, &fence, VK_TRUE, 10000000000ULL);
    if (status != VK_SUCCESS) {
        fprintf(stderr, "GPU completion failed %d\n", status);
        /* Do not destroy objects still referenced by the submitted command. */
        _Exit(2);
    }
    void *data;
    TRY(vkMapMemory(d, host, 0, bytes, 0, &data));
    const uint32_t *pixels = data;
    if (wallpaper) {
        if (pixels[0] != pixels[width * height - 1] && pixels[0] != pixels[width / 2]) {
            FILE *file = fopen("/run/sky.tmp", "wb");
            if (file) {
                success = fwrite(data, 1, bytes, file) == bytes;
                if (fclose(file) || !success || rename("/run/sky.tmp", "/run/sky.xrgb")) success = 0;
            }
        }
    } else {
        unsigned green = 0, red = 0;
        for (unsigned i = 0; i < SIDE * SIDE; i++) {
            green += pixels[i] == 0xff00ff00;
            red += pixels[i] == 0xff0000ff;
        }
        printf("Triangle readback green=%u red=%u\n", green, red);
        success = green > 900 && green < 1400 && green + red == SIDE * SIDE &&
                  pixels[(SIDE + 1) * (SIDE / 2)] == 0xff00ff00 && pixels[0] == 0xff0000ff;
    }
    vkUnmapMemory(d, host);
done:
    if (d) {
        vkDestroyFence(d, fence, NULL);
        vkDestroyCommandPool(d, pool, NULL);
        vkDestroyPipeline(d, pipeline, NULL);
        vkDestroyPipelineLayout(d, layout, NULL);
        vkDestroyShaderModule(d, vert, NULL);
        vkDestroyShaderModule(d, frag, NULL);
        vkDestroyImageView(d, view, NULL);
        vkDestroyImage(d, image, NULL);
        vkDestroyBuffer(d, staging, NULL);
        vkFreeMemory(d, local, NULL);
        vkFreeMemory(d, host, NULL);
        vkDestroyDevice(d, NULL);
    }
    return success;
}

int main(int argc, char **argv) {
    int software = argc == 2 && !strcmp(argv[1], "--software");
    if (argc > 1 && !software) return 2;
    VkInstance instance = NULL;
    int seen = 0, failed = 0;
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Nexus Aurora", .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo info = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    TRY(vkCreateInstance(&info, NULL, &instance));
    VkPhysicalDevice devices[16];
    uint32_t count = 16;
    TRY(vkEnumeratePhysicalDevices(instance, &count, devices));
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        printf("Vulkan device %04x:%04x %s\n", p.vendorID, p.deviceID, p.deviceName);
        int nvidia = p.vendorID == 0x10de && p.deviceID == 0x2f04;
        int amd = p.vendorID == 0x1002 && p.deviceID == 0x13c0;
        if (software ? p.deviceType != VK_PHYSICAL_DEVICE_TYPE_CPU :
            (!(nvidia || amd) || (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU &&
                                  p.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU))) continue;
        seen++;
        if (p.apiVersion >= VK_API_VERSION_1_3 && draw(devices[i], 0) && draw(devices[i], 1))
            printf("VULKAN PASS %s\n", software ? "software" : nvidia ? "RTX 5070" : "Radeon iGPU");
        else failed++;
    }
done:
    if (instance) vkDestroyInstance(instance, NULL);
    return !seen || failed;
}
