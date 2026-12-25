#include "dxvk_adreno_backend.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

#ifdef __ANDROID__
#include <android/log.h>
#define VK_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "OutlastNative", __VA_ARGS__)
#define VK_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "OutlastNative", __VA_ARGS__)
#else
#define VK_LOGI(...) ((void)0)
#define VK_LOGE(...) ((void)0)
#endif

namespace outlast::gfx {

namespace {

constexpr uint32_t kInvalidMemoryType = UINT32_MAX;

VkPresentModeKHR select_unlocked_present_mode(
    const std::vector<VkPresentModeKHR>& modes) noexcept {
    (void)modes;
    // Force FIFO_KHR (mode=2) for tear-free 120Hz vsync on Adreno 810.
    return VK_PRESENT_MODE_FIFO_KHR;
}

}  // namespace

AdrenoVulkanBackend& AdrenoVulkanBackend::instance() noexcept {
    static AdrenoVulkanBackend backend;
    return backend;
}

AdrenoVulkanBackend::~AdrenoVulkanBackend() {
    shutdown();
}

void AdrenoVulkanBackend::set_clear_color(uint32_t d3dcolor) noexcept {
    clear_color_.store(d3dcolor, std::memory_order_relaxed);
    clear_color_set_.store(true, std::memory_order_relaxed);
}

uint32_t AdrenoVulkanBackend::find_memory_type(
    uint32_t type_filter,
    VkMemoryPropertyFlags preferred,
    VkMemoryPropertyFlags required) const noexcept {
    // Pass 1: exact match for preferred + required flags (e.g. HOST_VISIBLE | DEVICE_LOCAL | HOST_COHERENT)
    for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i) {
        if ((type_filter & (1U << i)) != 0U) {
            const VkMemoryPropertyFlags flags = mem_props_.memoryTypes[i].propertyFlags;
            if ((flags & preferred) == preferred && (flags & required) == required) {
                return i;
            }
        }
    }
    // Pass 2: fallback to required flags only
    for (uint32_t i = 0; i < mem_props_.memoryTypeCount; ++i) {
        if ((type_filter & (1U << i)) != 0U) {
            const VkMemoryPropertyFlags flags = mem_props_.memoryTypes[i].propertyFlags;
            if ((flags & required) == required) {
                return i;
            }
        }
    }
    return kInvalidMemoryType;
}

bool AdrenoVulkanBackend::create_instance(bool enable_validation) noexcept {
    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "OutlastAndroidRecomp";
    app_info.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.pEngineName = "dxvk-adreno810";
    app_info.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    app_info.apiVersion = VK_API_VERSION_1_2;

    std::vector<const char*> extensions;
    extensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
#ifdef __ANDROID__
    extensions.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#endif

    std::vector<const char*> layers;
    if (enable_validation) {
        layers.push_back("VK_LAYER_KHRONOS_validation");
    }

    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app_info;
    ci.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    ci.ppEnabledExtensionNames = extensions.data();
    ci.enabledLayerCount = static_cast<uint32_t>(layers.size());
    ci.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();

    return vkCreateInstance(&ci, nullptr, &instance_) == VK_SUCCESS;
}

bool AdrenoVulkanBackend::select_physical_device() noexcept {
    uint32_t count = 0;
    if (vkEnumeratePhysicalDevices(instance_, &count, nullptr) != VK_SUCCESS || count == 0) {
        return false;
    }
    std::vector<VkPhysicalDevice> devices(count);
    if (vkEnumeratePhysicalDevices(instance_, &count, devices.data()) != VK_SUCCESS) {
        return false;
    }

    // Prefer integrated/Adreno GPU or first device with a graphics queue.
    for (VkPhysicalDevice dev : devices) {
        uint32_t qcount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(dev, &qcount, nullptr);
        std::vector<VkQueueFamilyProperties> qprops(qcount);
        vkGetPhysicalDeviceQueueFamilyProperties(dev, &qcount, qprops.data());

        for (uint32_t q = 0; q < qcount; ++q) {
            if ((qprops[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0U) {
                physical_device_ = dev;
                graphics_queue_family_ = q;
                vkGetPhysicalDeviceMemoryProperties(physical_device_, &mem_props_);
                return true;
            }
        }
    }
    return false;
}

bool AdrenoVulkanBackend::create_logical_device() noexcept {
    const float queue_priority = 1.0f;
    VkDeviceQueueCreateInfo qci{};
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = graphics_queue_family_;
    qci.queueCount = 1;
    qci.pQueuePriorities = &queue_priority;

    // Enable Vulkan 1.2 timeline semaphores for zero-stall triple-buffered UMA sync.
    VkPhysicalDeviceTimelineSemaphoreFeatures timeline_features{};
    timeline_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES;
    timeline_features.timelineSemaphore = VK_TRUE;

    std::vector<const char*> dev_extensions;
    dev_extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);

    // Optional extensions used by the D3D9 renderer.
    vkGetPhysicalDeviceProperties(physical_device_, &props_);
    uint32_t ext_count = 0;
    vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ext_count, nullptr);
    std::vector<VkExtensionProperties> avail(ext_count);
    if (ext_count > 0) {
        vkEnumerateDeviceExtensionProperties(physical_device_, nullptr, &ext_count, avail.data());
    }
    auto has_ext = [&](const char* name) {
        for (const auto& e : avail) {
            if (std::strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
    };
    const bool vk13 = props_.apiVersion >= VK_API_VERSION_1_3;
    has_dyn_rendering_ = vk13 || has_ext(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
    has_push_desc_ = has_ext(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    VkPhysicalDeviceDynamicRenderingFeatures dyn_features{};
    dyn_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES;
    dyn_features.dynamicRendering = VK_TRUE;
    if (has_dyn_rendering_) {
        if (!vk13) dev_extensions.push_back(VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME);
        timeline_features.pNext = &dyn_features;
    }
    if (has_push_desc_) dev_extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    VK_LOGI("Vulkan device api=%u.%u.%u dynRendering=%d pushDesc=%d",
            VK_VERSION_MAJOR(props_.apiVersion), VK_VERSION_MINOR(props_.apiVersion),
            VK_VERSION_PATCH(props_.apiVersion), has_dyn_rendering_ ? 1 : 0, has_push_desc_ ? 1 : 0);

    VkPhysicalDeviceFeatures supported{};
    vkGetPhysicalDeviceFeatures(physical_device_, &supported);
    VkPhysicalDeviceFeatures enabled{};
    enabled.samplerAnisotropy = supported.samplerAnisotropy;
    enabled.textureCompressionBC = supported.textureCompressionBC;
    enabled.fillModeNonSolid = supported.fillModeNonSolid;
    enabled.depthClamp = supported.depthClamp;

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &timeline_features;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.pEnabledFeatures = &enabled;
    dci.enabledExtensionCount = static_cast<uint32_t>(dev_extensions.size());
    dci.ppEnabledExtensionNames = dev_extensions.empty() ? nullptr : dev_extensions.data();

    if (vkCreateDevice(physical_device_, &dci, nullptr, &device_) != VK_SUCCESS) {
        return false;
    }

    vkGetDeviceQueue(device_, graphics_queue_family_, 0, &graphics_queue_);
    pfn_wait_semaphores_ = reinterpret_cast<PFN_vkWaitSemaphores>(
        vkGetDeviceProcAddr(device_, "vkWaitSemaphores"));
    if (pfn_wait_semaphores_ == nullptr) {
        pfn_wait_semaphores_ = reinterpret_cast<PFN_vkWaitSemaphores>(
            vkGetDeviceProcAddr(device_, "vkWaitSemaphoresKHR"));
    }

    VkCommandPoolCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pci.queueFamilyIndex = graphics_queue_family_;
    return vkCreateCommandPool(device_, &pci, nullptr, &command_pool_) == VK_SUCCESS;
}

bool AdrenoVulkanBackend::create_swapchain(uint32_t width, uint32_t height) noexcept {
    if (surface_ == VK_NULL_HANDLE) {
        return true;  // Headless / offscreen initialization without ANativeWindow
    }

    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_, surface_, &caps) != VK_SUCCESS) {
        return false;
    }

    uint32_t mode_count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_, &mode_count, nullptr);
    std::vector<VkPresentModeKHR> modes(mode_count);
    if (mode_count > 0) {
        vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_, surface_, &mode_count, modes.data());
    }
    present_mode_ = select_unlocked_present_mode(modes);

    uint32_t fmt_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_count, nullptr);
    std::vector<VkSurfaceFormatKHR> formats(fmt_count);
    if (fmt_count > 0) {
        vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_, surface_, &fmt_count, formats.data());
    }
    VkSurfaceFormatKHR chosen_fmt{VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    for (const auto& f : formats) {
        if (f.format == VK_FORMAT_R8G8B8A8_UNORM || f.format == VK_FORMAT_B8G8R8A8_UNORM) {
            chosen_fmt = f;
            break;
        }
    }
    swapchain_format_ = chosen_fmt.format;

    const bool use_identity = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) != 0;
    const VkSurfaceTransformFlagBitsKHR pre_transform =
        use_identity ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
    const bool rot_90_or_270 = (caps.currentTransform &
                                (VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR |
                                 VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR |
                                 VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR |
                                 VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR)) != 0;

    swapchain_extent_ = caps.currentExtent;
    if (swapchain_extent_.width == UINT32_MAX) {
        swapchain_extent_.width = std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width);
        swapchain_extent_.height = std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height);
    } else if (use_identity && rot_90_or_270 && width > height &&
               swapchain_extent_.height > swapchain_extent_.width) {
        std::swap(swapchain_extent_.width, swapchain_extent_.height);
    }

    uint32_t image_count = std::max(caps.minImageCount, kMaxFramesInFlight);
    if (caps.maxImageCount > 0 && image_count > caps.maxImageCount) {
        image_count = caps.maxImageCount;
    }

    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = surface_;
    sci.minImageCount = image_count;
    sci.imageFormat = chosen_fmt.format;
    sci.imageColorSpace = chosen_fmt.colorSpace;
    sci.imageExtent = swapchain_extent_;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = pre_transform;
    sci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    sci.presentMode = present_mode_;
    sci.clipped = VK_TRUE;

    if (vkCreateSwapchainKHR(device_, &sci, nullptr, &swapchain_) != VK_SUCCESS) {
        VK_LOGE("vkCreateSwapchainKHR failed (%ux%u)", swapchain_extent_.width, swapchain_extent_.height);
        return false;
    }
    VK_LOGI("Vulkan swapchain created: %ux%u, presentMode=%d, minImages=%u, curTransform=0x%x, preTransform=0x%x",
            swapchain_extent_.width, swapchain_extent_.height,
            static_cast<int>(present_mode_), image_count,
            static_cast<unsigned>(caps.currentTransform),
            static_cast<unsigned>(sci.preTransform));

    uint32_t sc_count = 0;
    vkGetSwapchainImagesKHR(device_, swapchain_, &sc_count, nullptr);
    swapchain_images_.resize(sc_count);
    vkGetSwapchainImagesKHR(device_, swapchain_, &sc_count, swapchain_images_.data());

    swapchain_views_.resize(sc_count, VK_NULL_HANDLE);
    for (uint32_t i = 0; i < sc_count; ++i) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = swapchain_images_[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = swapchain_format_;
        ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivci.subresourceRange.levelCount = 1;
        ivci.subresourceRange.layerCount = 1;
        if (vkCreateImageView(device_, &ivci, nullptr, &swapchain_views_[i]) != VK_SUCCESS) {
            return false;
        }
    }

    command_buffers_.resize(sc_count, VK_NULL_HANDLE);
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = command_pool_;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = sc_count;
    return vkAllocateCommandBuffers(device_, &cbai, command_buffers_.data()) == VK_SUCCESS;
}

bool AdrenoVulkanBackend::create_sync_objects() noexcept {
    VkSemaphoreCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
        if (vkCreateSemaphore(device_, &bci, nullptr, &image_available_sems_[i]) != VK_SUCCESS ||
            vkCreateSemaphore(device_, &bci, nullptr, &render_finished_sems_[i]) != VK_SUCCESS) {
            return false;
        }
    }

    VkSemaphoreTypeCreateInfo tci{};
    tci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    tci.initialValue = 0;

    VkSemaphoreCreateInfo sci{};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    sci.pNext = &tci;
    return vkCreateSemaphore(device_, &sci, nullptr, &timeline_semaphore_) == VK_SUCCESS;
}

bool AdrenoVulkanBackend::initialize(ANativeWindow* native_window, const AdrenoConfig& cfg) noexcept {
    if (initialized_) {
        return true;
    }
    config_ = cfg;
    has_android_surface_ = (native_window != nullptr);

    if (!create_instance(cfg.enable_validation)) {
        shutdown();
        return false;
    }

#ifdef __ANDROID__
    if (native_window != nullptr) {
        VkAndroidSurfaceCreateInfoKHR asci{};
        asci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
        asci.window = native_window;
        auto create_android_surface = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
            vkGetInstanceProcAddr(instance_, "vkCreateAndroidSurfaceKHR"));
        if (create_android_surface == nullptr ||
            create_android_surface(instance_, &asci, nullptr, &surface_) != VK_SUCCESS) {
            shutdown();
            return false;
        }
    }
#else
    (void)native_window;
#endif

    if (!select_physical_device() || !create_logical_device() ||
        !create_swapchain(cfg.width, cfg.height) || !create_sync_objects()) {
        VK_LOGE("AdrenoVulkanBackend::initialize failed");
        shutdown();
        return false;
    }

    initialized_ = true;
    VK_LOGI("AdrenoVulkanBackend initialized (swapchain=%s)",
            swapchain_ != VK_NULL_HANDLE ? "ready" : "deferred");
    return true;
}

bool AdrenoVulkanBackend::attach_window(
    ANativeWindow* native_window, uint32_t width, uint32_t height) noexcept {
    if (!initialized_) {
        AdrenoConfig cfg{};
        cfg.width = (width > 0) ? width : 1920U;
        cfg.height = (height > 0) ? height : 1080U;
        cfg.target_refresh_hz = 120U;
        return initialize(native_window, cfg);
    }
    if (native_window == nullptr) {
        return false;
    }
#ifdef __ANDROID__
    vkDeviceWaitIdle(device_);
    destroy_swapchain();
    if (surface_ != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    VkAndroidSurfaceCreateInfoKHR asci{};
    asci.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    asci.window = native_window;
    auto create_android_surface = reinterpret_cast<PFN_vkCreateAndroidSurfaceKHR>(
        vkGetInstanceProcAddr(instance_, "vkCreateAndroidSurfaceKHR"));
    if (create_android_surface == nullptr ||
        create_android_surface(instance_, &asci, nullptr, &surface_) != VK_SUCCESS) {
        VK_LOGE("attach_window: vkCreateAndroidSurfaceKHR failed");
        return false;
    }
    has_android_surface_ = true;
    const uint32_t w = (width > 0) ? width : config_.width;
    const uint32_t h = (height > 0) ? height : config_.height;
    const bool ok = create_swapchain(w, h);
    VK_LOGI("attach_window: surface attached (%ux%u) -> %s", w, h, ok ? "OK" : "FAIL");
    return ok;
#else
    (void)width;
    (void)height;
    return true;
#endif
}

void AdrenoVulkanBackend::destroy_swapchain() noexcept {
    if (device_ == VK_NULL_HANDLE) {
        return;
    }
    if (!command_buffers_.empty() && command_pool_ != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(device_, command_pool_,
                             static_cast<uint32_t>(command_buffers_.size()),
                             command_buffers_.data());
        command_buffers_.clear();
    }
    for (VkImageView view : swapchain_views_) {
        if (view != VK_NULL_HANDLE) {
            vkDestroyImageView(device_, view, nullptr);
        }
    }
    swapchain_views_.clear();
    swapchain_images_.clear();
    if (swapchain_ != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(device_, swapchain_, nullptr);
        swapchain_ = VK_NULL_HANDLE;
    }
}

void AdrenoVulkanBackend::shutdown() noexcept {
    if (device_ != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device_);
        destroy_swapchain();
        if (timeline_semaphore_ != VK_NULL_HANDLE) {
            vkDestroySemaphore(device_, timeline_semaphore_, nullptr);
            timeline_semaphore_ = VK_NULL_HANDLE;
        }
        for (uint32_t i = 0; i < kMaxFramesInFlight; ++i) {
            if (image_available_sems_[i] != VK_NULL_HANDLE) {
                vkDestroySemaphore(device_, image_available_sems_[i], nullptr);
                image_available_sems_[i] = VK_NULL_HANDLE;
            }
            if (render_finished_sems_[i] != VK_NULL_HANDLE) {
                vkDestroySemaphore(device_, render_finished_sems_[i], nullptr);
                render_finished_sems_[i] = VK_NULL_HANDLE;
            }
        }
        if (command_pool_ != VK_NULL_HANDLE) {
            vkDestroyCommandPool(device_, command_pool_, nullptr);
            command_pool_ = VK_NULL_HANDLE;
        }
        vkDestroyDevice(device_, nullptr);
        device_ = VK_NULL_HANDLE;
        pfn_wait_semaphores_ = nullptr;
    }
    if (instance_ != VK_NULL_HANDLE) {
        if (surface_ != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(instance_, surface_, nullptr);
            surface_ = VK_NULL_HANDLE;
        }
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
    }
    physical_device_ = VK_NULL_HANDLE;
    graphics_queue_ = VK_NULL_HANDLE;
    initialized_ = false;
}

bool AdrenoVulkanBackend::create_uma_buffer(
    VkDeviceSize size, VkBufferUsageFlags usage, UmaBuffer& out_buf) noexcept {
    if (!initialized_ || size == 0) {
        return false;
    }

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (vkCreateBuffer(device_, &bci, nullptr, &out_buf.buffer) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device_, out_buf.buffer, &req);

    const VkMemoryPropertyFlags uma_preferred =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags uma_required =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

    uint32_t mem_idx = find_memory_type(req.memoryTypeBits, uma_preferred, uma_required);
    if (mem_idx == kInvalidMemoryType) {
        // Fallback for non-UMA environments: still require HOST_VISIBLE | HOST_COHERENT.
        mem_idx = find_memory_type(req.memoryTypeBits,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    }
    if (mem_idx == kInvalidMemoryType) {
        destroy_uma_buffer(out_buf);
        return false;
    }

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_idx;

    if (vkAllocateMemory(device_, &mai, nullptr, &out_buf.memory) != VK_SUCCESS ||
        vkBindBufferMemory(device_, out_buf.buffer, out_buf.memory, 0) != VK_SUCCESS ||
        vkMapMemory(device_, out_buf.memory, 0, size, 0, &out_buf.mapped_ptr) != VK_SUCCESS) {
        destroy_uma_buffer(out_buf);
        return false;
    }

    out_buf.size = size;
    out_buf.memory_type_index = mem_idx;
    out_buf.is_uma_coherent =
        (mem_props_.memoryTypes[mem_idx].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
    return true;
}

void AdrenoVulkanBackend::destroy_uma_buffer(UmaBuffer& buf) noexcept {
    if (device_ == VK_NULL_HANDLE) {
        return;
    }
    if (buf.mapped_ptr != nullptr && buf.memory != VK_NULL_HANDLE) {
        vkUnmapMemory(device_, buf.memory);
        buf.mapped_ptr = nullptr;
    }
    if (buf.buffer != VK_NULL_HANDLE) {
        vkDestroyBuffer(device_, buf.buffer, nullptr);
        buf.buffer = VK_NULL_HANDLE;
    }
    if (buf.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device_, buf.memory, nullptr);
        buf.memory = VK_NULL_HANDLE;
    }
    buf.size = 0;
}

bool AdrenoVulkanBackend::create_tbdr_transient_target(
    uint32_t width, uint32_t height, VkFormat format,
    VkImageAspectFlags aspect, TbdrTransientTarget& out_target) noexcept {
    if (!initialized_ || width == 0 || height == 0) {
        return false;
    }

    const bool is_depth = (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) != 0;
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT |
        (is_depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = format;
    ici.extent = {width, height, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    if (vkCreateImage(device_, &ici, nullptr, &out_target.image) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device_, out_target.image, &req);

    // Prefer LAZILY_ALLOCATED_BIT so Adreno TBDR keeps the target solely in on-chip GMEM.
    const uint32_t mem_idx = find_memory_type(
        req.memoryTypeBits,
        VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mem_idx == kInvalidMemoryType) {
        destroy_tbdr_transient_target(out_target);
        return false;
    }

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = req.size;
    mai.memoryTypeIndex = mem_idx;

    if (vkAllocateMemory(device_, &mai, nullptr, &out_target.memory) != VK_SUCCESS ||
        vkBindImageMemory(device_, out_target.image, out_target.memory, 0) != VK_SUCCESS) {
        destroy_tbdr_transient_target(out_target);
        return false;
    }

    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = out_target.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange.aspectMask = aspect;
    ivci.subresourceRange.levelCount = 1;
    ivci.subresourceRange.layerCount = 1;

    if (vkCreateImageView(device_, &ivci, nullptr, &out_target.view) != VK_SUCCESS) {
        destroy_tbdr_transient_target(out_target);
        return false;
    }

    // Configure TBDR render pass with LOAD_OP_DONT_CARE and STORE_OP_DONT_CARE
    // to prevent DDR bandwidth waste on tile load/store.
    const VkImageLayout att_layout = is_depth
        ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL
        : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkAttachmentDescription att{};
    att.format = format;
    att.samples = VK_SAMPLE_COUNT_1_BIT;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    att.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    att.finalLayout = att_layout;

    VkAttachmentReference ref{0, att_layout};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    if (is_depth) {
        subpass.pDepthStencilAttachment = &ref;
    } else {
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &ref;
    }

    VkRenderPassCreateInfo rpci{};
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 1;
    rpci.pAttachments = &att;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &subpass;

    if (vkCreateRenderPass(device_, &rpci, nullptr, &out_target.render_pass) != VK_SUCCESS) {
        destroy_tbdr_transient_target(out_target);
        return false;
    }

    out_target.format = format;
    out_target.width = width;
    out_target.height = height;
    return true;
}

void AdrenoVulkanBackend::destroy_tbdr_transient_target(TbdrTransientTarget& target) noexcept {
    if (device_ == VK_NULL_HANDLE) {
        return;
    }
    if (target.render_pass != VK_NULL_HANDLE) {
        vkDestroyRenderPass(device_, target.render_pass, nullptr);
        target.render_pass = VK_NULL_HANDLE;
    }
    if (target.view != VK_NULL_HANDLE) {
        vkDestroyImageView(device_, target.view, nullptr);
        target.view = VK_NULL_HANDLE;
    }
    if (target.image != VK_NULL_HANDLE) {
        vkDestroyImage(device_, target.image, nullptr);
        target.image = VK_NULL_HANDLE;
    }
    if (target.memory != VK_NULL_HANDLE) {
        vkFreeMemory(device_, target.memory, nullptr);
        target.memory = VK_NULL_HANDLE;
    }
}

bool AdrenoVulkanBackend::begin_frame(uint32_t& out_image_index) noexcept {
    if (!initialized_ || swapchain_ == VK_NULL_HANDLE) {
        return false;
    }
    if (timeline_value_ >= kMaxFramesInFlight) {
        (void)wait_timeline(timeline_value_ - (kMaxFramesInFlight - 1));
    }
    const VkResult res = vkAcquireNextImageKHR(
        device_, swapchain_, UINT64_MAX,
        image_available_sems_[frame_slot_], VK_NULL_HANDLE, &out_image_index);
    return res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR;
}

bool AdrenoVulkanBackend::present_frame(uint32_t image_index) noexcept {
    if (!initialized_ || swapchain_ == VK_NULL_HANDLE || image_index >= command_buffers_.size()) {
        return false;
    }

    VkCommandBuffer cb = command_buffers_[image_index];
    vkResetCommandBuffer(cb, 0);

    VkCommandBufferBeginInfo cbbi{};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(cb, &cbbi) != VK_SUCCESS) {
        return false;
    }

    const VkImage img = swapchain_images_[image_index];
    VkImageMemoryBarrier to_clear{};
    to_clear.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_clear.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_clear.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_clear.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_clear.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_clear.image = img;
    to_clear.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    to_clear.srcAccessMask = 0;
    to_clear.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &to_clear);

    VkClearColorValue clear_val{};
    if (clear_color_set_.load(std::memory_order_relaxed)) {
        // Use the colour the guest passed to IDirect3DDevice9::Clear (D3DCOLOR 0xAARRGGBB).
        const uint32_t c = clear_color_.load(std::memory_order_relaxed);
        clear_val.float32[0] = static_cast<float>((c >> 16) & 0xFFU) / 255.0f;
        clear_val.float32[1] = static_cast<float>((c >> 8) & 0xFFU) / 255.0f;
        clear_val.float32[2] = static_cast<float>(c & 0xFFU) / 255.0f;
        clear_val.float32[3] = 1.0f;
    } else {
        // Subtle night-vision green pulse on the clear color so visible Vulkan frames are verifiable.
        const float pulse = 0.04f + 0.03f * std::sin(static_cast<float>(presented_frames_) * 0.04f);
        clear_val.float32[0] = 0.01f;
        clear_val.float32[1] = pulse;
        clear_val.float32[2] = 0.02f;
        clear_val.float32[3] = 1.0f;
    }
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &clear_val, 1, &range);

    VkImageMemoryBarrier to_present{};
    to_present.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    to_present.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_present.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    to_present.image = img;
    to_present.subresourceRange = range;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_present.dstAccessMask = 0;

    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0,
                         0, nullptr, 0, nullptr, 1, &to_present);

    if (vkEndCommandBuffer(cb) != VK_SUCCESS) {
        return false;
    }

    const uint64_t next_val = advance_timeline();
    std::array<VkSemaphore, 2> signal_sems{
        render_finished_sems_[frame_slot_],
        timeline_semaphore_,
    };
    std::array<uint64_t, 2> signal_vals{0, next_val};
    std::array<uint64_t, 1> wait_vals{0};

    VkTimelineSemaphoreSubmitInfo tssi{};
    tssi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tssi.waitSemaphoreValueCount = static_cast<uint32_t>(wait_vals.size());
    tssi.pWaitSemaphoreValues = wait_vals.data();
    tssi.signalSemaphoreValueCount = static_cast<uint32_t>(signal_vals.size());
    tssi.pSignalSemaphoreValues = signal_vals.data();

    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tssi;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &image_available_sems_[frame_slot_];
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = static_cast<uint32_t>(signal_sems.size());
    si.pSignalSemaphores = signal_sems.data();

    if (vkQueueSubmit(graphics_queue_, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) {
        VK_LOGE("vkQueueSubmit failed");
        return false;
    }

    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &render_finished_sems_[frame_slot_];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &image_index;

    const VkResult pres = vkQueuePresentKHR(graphics_queue_, &pi);
    frame_slot_ = (frame_slot_ + 1U) % kMaxFramesInFlight;
    ++presented_frames_;
    if (presented_frames_ == 1 || (presented_frames_ % 120ULL) == 0ULL) {
        VK_LOGI("Vulkan frame presented: count=%llu, mode=%d, pres=%d",
                static_cast<unsigned long long>(presented_frames_),
                static_cast<int>(present_mode_), static_cast<int>(pres));
    }
    return pres == VK_SUCCESS || pres == VK_SUBOPTIMAL_KHR;
}

bool AdrenoVulkanBackend::acquire_external(uint32_t& image_index, VkImage& image, VkExtent2D& extent) noexcept {
    std::lock_guard<std::mutex> lk(present_mu_);
    ext_present_.store(true, std::memory_order_release);
    if (!begin_frame(image_index) || image_index >= swapchain_images_.size()) {
        return false;
    }
    image = swapchain_images_[image_index];
    extent = swapchain_extent_;
    return true;
}

bool AdrenoVulkanBackend::submit_present_external(uint32_t image_index, const VkCommandBuffer* cbs,
                                                  uint32_t cb_count, VkFence fence) noexcept {
    std::lock_guard<std::mutex> lk(present_mu_);
    if (!initialized_ || swapchain_ == VK_NULL_HANDLE) return false;
    const uint64_t next_val = advance_timeline();
    std::array<VkSemaphore, 2> signal_sems{render_finished_sems_[frame_slot_], timeline_semaphore_};
    std::array<uint64_t, 2> signal_vals{0, next_val};
    std::array<uint64_t, 1> wait_vals{0};
    VkTimelineSemaphoreSubmitInfo tssi{};
    tssi.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tssi.waitSemaphoreValueCount = 1;
    tssi.pWaitSemaphoreValues = wait_vals.data();
    tssi.signalSemaphoreValueCount = 2;
    tssi.pSignalSemaphoreValues = signal_vals.data();
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tssi;
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &image_available_sems_[frame_slot_];
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = cb_count;
    si.pCommandBuffers = cbs;
    si.signalSemaphoreCount = 2;
    si.pSignalSemaphores = signal_sems.data();
    if (vkQueueSubmit(graphics_queue_, 1, &si, fence) != VK_SUCCESS) {
        VK_LOGE("vkQueueSubmit (external) failed");
        return false;
    }
    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &render_finished_sems_[frame_slot_];
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &image_index;
    const VkResult pres = vkQueuePresentKHR(graphics_queue_, &pi);
    frame_slot_ = (frame_slot_ + 1U) % kMaxFramesInFlight;
    ++presented_frames_;
    return pres == VK_SUCCESS || pres == VK_SUBOPTIMAL_KHR;
}

bool AdrenoVulkanBackend::present_next() noexcept {
    std::lock_guard<std::mutex> lk(present_mu_);
    ext_present_.store(true, std::memory_order_release);
    uint32_t idx = 0;
    if (!begin_frame(idx)) {
        return false;
    }
    return present_frame(idx);
}

uint64_t AdrenoVulkanBackend::advance_timeline() noexcept {
    return ++timeline_value_;
}

bool AdrenoVulkanBackend::wait_timeline(uint64_t value, uint64_t timeout_ns) noexcept {
    if (!initialized_ || timeline_semaphore_ == VK_NULL_HANDLE || pfn_wait_semaphores_ == nullptr) {
        return false;
    }
    VkSemaphoreWaitInfo wi{};
    wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline_semaphore_;
    wi.pValues = &value;
    return pfn_wait_semaphores_(device_, &wi, timeout_ns) == VK_SUCCESS;
}

}  // namespace outlast::gfx
