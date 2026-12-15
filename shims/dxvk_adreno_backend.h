#pragma once

#include <atomic>
#include <mutex>
#include <cstdint>
#include <vector>

#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR 1
#endif
#include <vulkan/vulkan.h>

struct ANativeWindow;

namespace outlast::gfx {

struct UmaBuffer {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped_ptr = nullptr;
    VkDeviceSize size = 0;
    uint32_t memory_type_index = 0;
    bool is_uma_coherent = false;
};

struct TbdrTransientTarget {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkRenderPass render_pass = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct AdrenoConfig {
    uint32_t width = 1920;
    uint32_t height = 1080;
    uint32_t target_refresh_hz = 120;
    bool enable_validation = false;
};

// dxvk-native inspired Vulkan backend tailored for Qualcomm Adreno 810 (Snapdragon 7s Gen 3).
class AdrenoVulkanBackend {
public:
    static AdrenoVulkanBackend& instance() noexcept;

    bool initialize(ANativeWindow* native_window, const AdrenoConfig& cfg = {}) noexcept;
    bool attach_window(ANativeWindow* native_window, uint32_t width, uint32_t height) noexcept;
    void shutdown() noexcept;

    bool is_initialized() const noexcept { return initialized_; }
    bool has_swapchain() const noexcept { return swapchain_ != VK_NULL_HANDLE; }
    uint64_t presented_frames() const noexcept { return presented_frames_; }

    // Optimization 1: Zero-Copy UMA Buffer (HOST_VISIBLE | DEVICE_LOCAL, persistently mapped).
    bool create_uma_buffer(VkDeviceSize size, VkBufferUsageFlags usage, UmaBuffer& out_buf) noexcept;
    void destroy_uma_buffer(UmaBuffer& buf) noexcept;

    // Optimization 2: Adreno TBDR GMEM transient depth/post-process target
    // (TRANSIENT_ATTACHMENT + LOAD_OP_DONT_CARE / STORE_OP_DONT_CARE).
    bool create_tbdr_transient_target(uint32_t width, uint32_t height,
                                      VkFormat format, VkImageAspectFlags aspect,
                                      TbdrTransientTarget& out_target) noexcept;
    void destroy_tbdr_transient_target(TbdrTransientTarget& target) noexcept;

    // Optimization 3: Unlocked 120Hz swapchain presentation + VkTimelineSemaphore triple-buffering.
    bool begin_frame(uint32_t& out_image_index) noexcept;
    bool present_frame(uint32_t image_index) noexcept;
    // Acquire + clear + present in one locked step. Used by the D3D9 Present path so the
    // swapchain image is always acquired before it is presented (was UB before).
    bool present_next() noexcept;
    bool external_presenting() const noexcept { return ext_present_.load(std::memory_order_acquire); }

    // Clear colour requested by the guest (IDirect3DDevice9::Clear). D3DCOLOR is 0xAARRGGBB.
    // Once set, present_frame() clears the swapchain image with this RGB instead of the
    // built-in night-vision pulse. Safe to call from any thread.
    void set_clear_color(uint32_t d3dcolor) noexcept;
    bool has_clear_color() const noexcept {
        return clear_color_set_.load(std::memory_order_relaxed);
    }
    uint64_t advance_timeline() noexcept;
    bool wait_timeline(uint64_t value, uint64_t timeout_ns = 1'000'000'000ULL) noexcept;

    // ---- hooks for the D3D9 Vulkan renderer (d3d9_vk_renderer.cpp) ----
    bool renderer_features_ok() const noexcept { return has_dyn_rendering_ && has_push_desc_; }
    PFN_vkVoidFunction device_proc(const char* name) const noexcept {
        return device_ != VK_NULL_HANDLE ? vkGetDeviceProcAddr(device_, name) : nullptr;
    }
    const VkPhysicalDeviceLimits& limits() const noexcept { return props_.limits; }
    const VkPhysicalDeviceMemoryProperties& memory_properties() const noexcept { return mem_props_; }
    uint32_t graphics_queue_family() const noexcept { return graphics_queue_family_; }
    VkFormat swapchain_format() const noexcept { return swapchain_format_; }
    // Acquire a swapchain image for external rendering. Pair with submit_present_external().
    bool acquire_external(uint32_t& image_index, VkImage& image, VkExtent2D& extent) noexcept;
    // Submit the caller's command buffers (they must leave the swapchain image in
    // PRESENT_SRC_KHR) and present. `fence` may be VK_NULL_HANDLE.
    bool submit_present_external(uint32_t image_index, const VkCommandBuffer* cbs, uint32_t cb_count,
                                 VkFence fence) noexcept;

    VkDevice device() const noexcept { return device_; }
    VkPhysicalDevice physical_device() const noexcept { return physical_device_; }
    VkQueue graphics_queue() const noexcept { return graphics_queue_; }
    VkPresentModeKHR active_present_mode() const noexcept { return present_mode_; }
    uint32_t swapchain_image_count() const noexcept {
        return static_cast<uint32_t>(swapchain_images_.size());
    }

private:
    std::mutex present_mu_;
    std::atomic<bool> ext_present_{false};
    AdrenoVulkanBackend() = default;
    ~AdrenoVulkanBackend();

    AdrenoVulkanBackend(const AdrenoVulkanBackend&) = delete;
    AdrenoVulkanBackend& operator=(const AdrenoVulkanBackend&) = delete;

    uint32_t find_memory_type(uint32_t type_filter,
                              VkMemoryPropertyFlags preferred,
                              VkMemoryPropertyFlags required) const noexcept;
    bool create_instance(bool enable_validation) noexcept;
    bool select_physical_device() noexcept;
    bool create_logical_device() noexcept;
    bool create_swapchain(uint32_t width, uint32_t height) noexcept;
    bool create_sync_objects() noexcept;
    void destroy_swapchain() noexcept;

    bool initialized_ = false;
    bool has_android_surface_ = false;
    AdrenoConfig config_{};

    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    PFN_vkWaitSemaphores pfn_wait_semaphores_ = nullptr;
    VkQueue graphics_queue_ = VK_NULL_HANDLE;
    uint32_t graphics_queue_family_ = 0;

    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat swapchain_format_ = VK_FORMAT_R8G8B8A8_UNORM;
    VkExtent2D swapchain_extent_{1920, 1080};
    VkPresentModeKHR present_mode_ = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkImage> swapchain_images_;
    std::vector<VkImageView> swapchain_views_;

    VkCommandPool command_pool_ = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> command_buffers_;

    // Triple-buffered binary semaphores for WSI acquire/present + timeline semaphore for UMA sync.
    static constexpr uint32_t kMaxFramesInFlight = 3;
    VkSemaphore image_available_sems_[kMaxFramesInFlight]{};
    VkSemaphore render_finished_sems_[kMaxFramesInFlight]{};
    VkSemaphore timeline_semaphore_ = VK_NULL_HANDLE;
    uint64_t timeline_value_ = 0;
    uint64_t presented_frames_ = 0;
    uint32_t frame_slot_ = 0;

    std::atomic<uint32_t> clear_color_{0};
    std::atomic<bool> clear_color_set_{false};

    VkPhysicalDeviceMemoryProperties mem_props_{};
    VkPhysicalDeviceProperties props_{};
    bool has_dyn_rendering_ = false;
    bool has_push_desc_ = false;
};

}  // namespace outlast::gfx
