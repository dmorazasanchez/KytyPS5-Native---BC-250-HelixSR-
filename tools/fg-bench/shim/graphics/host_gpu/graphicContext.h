#pragma once
#define VULKAN_HPP_DISPATCH_LOADER_DYNAMIC 1
#define VULKAN_HPP_NO_CONSTRUCTORS
#define VULKAN_HPP_NO_EXCEPTIONS
#include <vulkan/vulkan.hpp>
#include <mutex>
namespace Common {
using LockGuard = std::lock_guard<std::mutex>;
}
namespace Libs::Graphics {
struct VulkanImage {
    vk::Image image;
    vk::DeviceMemory memory;
    vk::ImageUsageFlags usage;
};
struct GraphicContext {
    vk::PhysicalDevice physical_device;
    vk::PhysicalDeviceMemoryProperties physical_device_memory_properties;
    vk::Device device;
    vk::Queue queue;
    std::mutex queue_mutex;
    vk::PhysicalDeviceProperties physical_device_properties{};
    uint32_t max_push_descriptors{};
    bool dma_buf_import_enabled = true;
    bool CreateImage(const vk::ImageCreateInfo &, VulkanImage &);
    void DeleteImage(VulkanImage &);
};
} // namespace Libs::Graphics
