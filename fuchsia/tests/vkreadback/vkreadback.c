/*
 * Copyright 2026 The Fuchsia Authors
 * SPDX-License-Identifier: MIT
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

#define CHECK_VK(expr)                                                   \
    do {                                                                 \
        VkResult _r = (expr);                                            \
        if (_r != VK_SUCCESS) {                                          \
            fprintf(stderr, "FAIL: %s returned %d\n", #expr, (int)_r);   \
            return 1;                                                    \
        }                                                                \
    } while (0)

static uint32_t find_mem_type(const VkPhysicalDeviceMemoryProperties* props,
                              uint32_t type_bits,
                              VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < props->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) &&
            (props->memoryTypes[i].propertyFlags & req) == req) {
            return i;
        }
    }
    return UINT32_MAX;
}

static uint32_t g_validation_errors = 0;

static VKAPI_ATTR VkBool32 VKAPI_CALL
debug_callback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
               VkDebugUtilsMessageTypeFlagsEXT type,
               const VkDebugUtilsMessengerCallbackDataEXT* data,
               void* user_data) {
    (void)type;
    (void)user_data;
    fprintf(stderr, "[VALIDATION] %s\n", data->pMessage);
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        g_validation_errors++;
    }
    return VK_FALSE;
}

int main(void) {
    const uint32_t kWidth = 64, kHeight = 64;
    const uint32_t kNumPixels = kWidth * kHeight;
    const VkDeviceSize kBufSize = kNumPixels * sizeof(uint32_t);

    const char* kLayers[] = {"VK_LAYER_KHRONOS_validation"};
    const char* kExtensions[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME};

    VkDebugUtilsMessengerCreateInfoEXT dbg_info = {
        .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT,
        .messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT,
        .messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT,
        .pfnUserCallback = debug_callback,
    };
    VkApplicationInfo app_info = {
        .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "vkreadback",
        .apiVersion = VK_API_VERSION_1_1,
    };
    VkInstanceCreateInfo inst_info = {
        .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .pNext = &dbg_info,
        .pApplicationInfo = &app_info,
        .enabledLayerCount = 1,
        .ppEnabledLayerNames = kLayers,
        .enabledExtensionCount = 1,
        .ppEnabledExtensionNames = kExtensions,
    };
    VkInstance instance = VK_NULL_HANDLE;
    CHECK_VK(vkCreateInstance(&inst_info, NULL, &instance));

    PFN_vkCreateDebugUtilsMessengerEXT create_messenger =
        (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(
            instance, "vkCreateDebugUtilsMessengerEXT");
    PFN_vkDestroyDebugUtilsMessengerEXT destroy_messenger =
        (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(
            instance, "vkDestroyDebugUtilsMessengerEXT");
    VkDebugUtilsMessengerEXT messenger = VK_NULL_HANDLE;
    if (create_messenger) {
        CHECK_VK(create_messenger(instance, &dbg_info, NULL, &messenger));
    }

    uint32_t dev_count = 0;
    CHECK_VK(vkEnumeratePhysicalDevices(instance, &dev_count, NULL));
    if (dev_count == 0) {
        fprintf(stderr, "FAIL: no Vulkan physical devices found\n");
        return 1;
    }
    VkPhysicalDevice phys_devs[8];
    if (dev_count > 8) dev_count = 8;
    CHECK_VK(vkEnumeratePhysicalDevices(instance, &dev_count, phys_devs));

    VkPhysicalDevice phys = phys_devs[0];
    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(phys, &props);
    printf("Vulkan device: %s (vendorID=0x%04x deviceID=0x%04x api=%u.%u.%u)\n",
           props.deviceName, props.vendorID, props.deviceID,
           VK_VERSION_MAJOR(props.apiVersion),
           VK_VERSION_MINOR(props.apiVersion),
           VK_VERSION_PATCH(props.apiVersion));
    if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU) {
        fprintf(stderr, "FAIL: unexpected software/CPU Vulkan device (%s)\n",
                props.deviceName);
        return 1;
    }

    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, NULL);
    VkQueueFamilyProperties qf_props[8];
    if (qf_count > 8) qf_count = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(phys, &qf_count, qf_props);
    uint32_t qf_idx = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; i++) {
        if (qf_props[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            qf_idx = i;
            break;
        }
    }
    if (qf_idx == UINT32_MAX) {
        fprintf(stderr, "FAIL: no graphics queue family\n");
        return 1;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo q_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = qf_idx,
        .queueCount = 1,
        .pQueuePriorities = &prio,
    };
    VkDeviceCreateInfo dev_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &q_info,
    };
    VkDevice device = VK_NULL_HANDLE;
    CHECK_VK(vkCreateDevice(phys, &dev_info, NULL, &device));

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(device, qf_idx, 0, &queue);

    VkPhysicalDeviceMemoryProperties mem_props;
    vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);

    VkImageCreateInfo img_info = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {kWidth, kHeight, 1},
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage image = VK_NULL_HANDLE;
    CHECK_VK(vkCreateImage(device, &img_info, NULL, &image));

    VkMemoryRequirements img_req;
    vkGetImageMemoryRequirements(device, image, &img_req);
    uint32_t img_mem_type = find_mem_type(&mem_props, img_req.memoryTypeBits,
                                          VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VkMemoryAllocateInfo img_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = img_req.size,
        .memoryTypeIndex = img_mem_type,
    };
    VkDeviceMemory img_mem = VK_NULL_HANDLE;
    CHECK_VK(vkAllocateMemory(device, &img_alloc, NULL, &img_mem));
    CHECK_VK(vkBindImageMemory(device, image, img_mem, 0));

    VkBufferCreateInfo buf_info = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = kBufSize,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    VkBuffer buf = VK_NULL_HANDLE;
    CHECK_VK(vkCreateBuffer(device, &buf_info, NULL, &buf));

    VkMemoryRequirements buf_req;
    vkGetBufferMemoryRequirements(device, buf, &buf_req);
    uint32_t buf_mem_type = find_mem_type(
        &mem_props, buf_req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo buf_alloc = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = buf_req.size,
        .memoryTypeIndex = buf_mem_type,
    };
    VkDeviceMemory buf_mem = VK_NULL_HANDLE;
    CHECK_VK(vkAllocateMemory(device, &buf_alloc, NULL, &buf_mem));
    CHECK_VK(vkBindBufferMemory(device, buf, buf_mem, 0));

    VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .queueFamilyIndex = qf_idx,
    };
    VkCommandPool pool = VK_NULL_HANDLE;
    CHECK_VK(vkCreateCommandPool(device, &pool_info, NULL, &pool));

    VkCommandBufferAllocateInfo cb_alloc = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool,
        .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = 1,
    };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    CHECK_VK(vkAllocateCommandBuffers(device, &cb_alloc, &cb));

    VkCommandBufferBeginInfo begin_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    CHECK_VK(vkBeginCommandBuffer(cb, &begin_info));

    VkImageSubresourceRange range = {
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .baseMipLevel = 0,
        .levelCount = 1,
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    VkImageMemoryBarrier to_dst = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = range,
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                         1, &to_dst);

    VkClearColorValue clear_color = {.float32 = {1.0f, 0.0f, 0.5f, 1.0f}};
    vkCmdClearColorImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                         &clear_color, 1, &range);

    VkImageMemoryBarrier to_src = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange = range,
    };
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL,
                         1, &to_src);

    VkBufferImageCopy copy = {
        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageExtent = {kWidth, kHeight, 1},
    };
    vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf,
                           1, &copy);
    CHECK_VK(vkEndCommandBuffer(cb));

    VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence = VK_NULL_HANDLE;
    CHECK_VK(vkCreateFence(device, &fence_info, NULL, &fence));

    VkSubmitInfo submit = {
        .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1,
        .pCommandBuffers = &cb,
    };
    CHECK_VK(vkQueueSubmit(queue, 1, &submit, fence));
    CHECK_VK(vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ULL));

    uint32_t* pixels = NULL;
    CHECK_VK(vkMapMemory(device, buf_mem, 0, kBufSize, 0, (void**)&pixels));
    const uint32_t kExpected = 0xFF8000FFu;
    uint32_t mismatches = 0;
    for (uint32_t i = 0; i < kNumPixels; i++) {
        if (pixels[i] != kExpected) {
            if (mismatches < 4) {
                fprintf(stderr, "Mismatch at pixel %u: got 0x%08x expected 0x%08x\n",
                        i, pixels[i], kExpected);
            }
            mismatches++;
        }
    }
    vkUnmapMemory(device, buf_mem);

    vkDestroyFence(device, fence, NULL);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroyBuffer(device, buf, NULL);
    vkFreeMemory(device, buf_mem, NULL);
    vkDestroyImage(device, image, NULL);
    vkFreeMemory(device, img_mem, NULL);
    vkDestroyDevice(device, NULL);
    if (destroy_messenger && messenger != VK_NULL_HANDLE) {
        destroy_messenger(instance, messenger, NULL);
    }
    vkDestroyInstance(instance, NULL);

    if (mismatches != 0) {
        fprintf(stderr, "FAIL: %u/%u pixel mismatches\n", mismatches, kNumPixels);
        return 1;
    }
    if (g_validation_errors != 0) {
        fprintf(stderr, "FAIL: %u Vulkan validation errors\n", g_validation_errors);
        return 1;
    }
    printf("PASS: verified %u/%u pixels (0x%08x) on %s (validation: 0 errors)\n",
           kNumPixels, kNumPixels, kExpected, props.deviceName);
    return 0;
}
