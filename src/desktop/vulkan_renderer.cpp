//go:build linux && !android && cgo

#ifndef VK_USE_PLATFORM_WAYLAND_KHR
#define VK_USE_PLATFORM_WAYLAND_KHR
#endif

#include "vulkan_renderer.hpp"



#include <wayland-client.h>
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace qui::desktop {
namespace {

constexpr uint32_t kMaxFramesInFlight = 2;
constexpr VkDeviceSize kInitialInstanceCapacity = 8192;
constexpr VkDeviceSize kInitialStagingCapacity = 256ull * 1024ull;
constexpr uint32_t kDefaultAtlasSize = 512;

// Mirrors the push constant block declared by shaders/ui.vert and
// shaders/ui.frag. The padding keeps the block 16-byte aligned.
struct FrameConstants {
  float width;
  float height;
  float corner_radius;
  float padding;
};
static_assert(sizeof(FrameConstants) == sizeof(float) * 4);

struct DrmGpuInfo {
  std::string card_name;
  std::string driver;
  bool boot_vga = false;
  std::optional<uint64_t> vram_bytes;
};

std::optional<std::string>
read_sysfs_value(const std::filesystem::path &path) {
  std::ifstream input(path);
  std::string value;
  if (!input || !(input >> value) || value.empty())
    return std::nullopt;
  return value;
}

std::optional<uint64_t>
parse_unsigned_value(const std::optional<std::string> &value) {
  if (!value)
    return std::nullopt;
  try {
    std::size_t consumed = 0;
    const unsigned long long parsed = std::stoull(*value, &consumed, 10);
    if (consumed != value->size())
      return std::nullopt;
    return static_cast<uint64_t>(parsed);
  } catch (...) {
    return std::nullopt;
  }
}

bool is_drm_card_name(std::string_view name) {
  if (name.size() <= 4 || name.substr(0, 4) != "card")
    return false;
  return std::all_of(name.begin() + 4, name.end(), [](char character) {
    return character >= '0' && character <= '9';
  });
}

std::optional<DrmGpuInfo>
read_drm_gpu_info(const std::filesystem::path &card_path) {
  const std::filesystem::path device_path = card_path / "device";
  std::error_code error;
  if (!std::filesystem::exists(device_path, error) || error)
    return std::nullopt;

  const std::optional<std::string> class_id =
      read_sysfs_value(device_path / "class");
  // 0x030000 is VGA-compatible and 0x030200 is a 3D controller. Restricting
  // this to display-class PCI devices avoids treating unrelated DRM entries as
  // GPU candidates.
  if (!class_id || class_id->rfind("0x03", 0) != 0)
    return std::nullopt;

  const std::filesystem::path driver_path = device_path / "driver";
  const std::filesystem::path driver_link =
      std::filesystem::read_symlink(driver_path, error);
  if (error || driver_link.filename().empty())
    return std::nullopt;

  DrmGpuInfo info;
  info.card_name = card_path.filename().string();
  info.driver = driver_link.filename().string();
  info.boot_vga = read_sysfs_value(device_path / "boot_vga") ==
                  std::optional<std::string>("1");
  info.vram_bytes = parse_unsigned_value(
      read_sysfs_value(device_path / "mem_info_vram_total"));
  return info;
}

struct VulkanDriverHint {
  const char *driver_family;
  const char *loader_pattern;
  int score;
};

struct DrmGpuHint {
  DrmGpuInfo gpu;
  VulkanDriverHint hint;
};

std::optional<VulkanDriverHint> driver_hint_for_gpu(const DrmGpuInfo &gpu) {
  const bool primary_bonus = gpu.boot_vga;
  if (gpu.driver == "nvidia")
    return VulkanDriverHint{"NVIDIA", "*nvidia*", 1000 + (primary_bonus ? 100 : 0)};
  if (gpu.driver == "nouveau")
    return VulkanDriverHint{"Nouveau", "*nouveau*", 1000 + (primary_bonus ? 100 : 0)};
  if (gpu.driver == "amdgpu") {
    // amdgpu is used by both AMD APUs and discrete Radeon cards. A sizeable
    // dedicated VRAM allocation is a useful pre-Vulkan hint, but if it is not
    // available we still allow the primary GPU to win. Both AMD device types
    // are served by the same Mesa ICD, so filtering the driver family remains
    // safe when an APU and a Radeon card coexist.
    const bool likely_discrete =
        gpu.vram_bytes && *gpu.vram_bytes >= 2ull * 1024ull * 1024ull * 1024ull;
    return VulkanDriverHint{"AMD", "*radeon*,*amd*",
                            (likely_discrete ? 1000 : 0) +
                                (primary_bonus ? 100 : 0)};
  }
  if (gpu.driver == "i915" || gpu.driver == "xe")
    return VulkanDriverHint{"Intel", "*intel*", primary_bonus ? 100 : 0};
  return std::nullopt;
}

std::string lowercase_ascii(std::string_view value) {
  std::string result;
  result.reserve(value.size());
  for (const char character : value) {
    result.push_back(character >= 'A' && character <= 'Z'
                         ? static_cast<char>(character - 'A' + 'a')
                         : character);
  }
  return result;
}

bool manifest_matches_driver(std::string_view manifest_name,
                             std::string_view driver) {
  const std::string name = lowercase_ascii(manifest_name);
  if (driver == "nvidia")
    return name.find("nvidia") != std::string::npos;
  if (driver == "nouveau")
    return name.find("nouveau") != std::string::npos;
  if (driver == "amdgpu")
    return name.find("radeon") != std::string::npos ||
           name.find("amd") != std::string::npos;
  if (driver == "i915" || driver == "xe")
    return name.find("intel") != std::string::npos;
  return false;
}

bool has_matching_icd_manifest(std::string_view driver) {
  const std::array<std::filesystem::path, 4> directories = {
      std::filesystem::path("/usr/share/vulkan/icd.d"),
      std::filesystem::path("/usr/local/share/vulkan/icd.d"),
      std::filesystem::path("/etc/vulkan/icd.d"),
      std::filesystem::path(std::getenv("XDG_DATA_HOME")
                                ? std::getenv("XDG_DATA_HOME")
                                : "") /
          "vulkan/icd.d"};

  for (const std::filesystem::path &directory : directories) {
    std::error_code error;
    std::filesystem::directory_iterator entries(directory, error);
    const std::filesystem::directory_iterator end;
    while (!error && entries != end) {
      const std::filesystem::path path = entries->path();
      if (path.extension() == ".json" &&
          manifest_matches_driver(path.filename().string(), driver))
        return true;
      entries.increment(error);
    }
  }
  return false;
}

void configure_vulkan_driver_filter() {
  // Explicit settings must remain authoritative. VK_ICD_FILENAMES is kept
  // here for older Vulkan-loader versions that predate VK_DRIVER_FILES.
  if (std::getenv("VK_LOADER_DRIVERS_SELECT") ||
      std::getenv("VK_LOADER_DRIVERS_DISABLE") ||
      std::getenv("VK_DRIVER_FILES") || std::getenv("VK_ICD_FILENAMES"))
    return;

  const std::filesystem::path drm_directory("/sys/class/drm");
  std::error_code error;
  std::filesystem::directory_iterator entries(drm_directory, error);
  const std::filesystem::directory_iterator end;
  std::vector<DrmGpuHint> candidates;
  while (!error && entries != end) {
    const std::string name = entries->path().filename().string();
    if (is_drm_card_name(name)) {
      const std::optional<DrmGpuInfo> gpu = read_drm_gpu_info(entries->path());
      if (gpu) {
        const std::optional<VulkanDriverHint> hint = driver_hint_for_gpu(*gpu);
        if (hint)
          candidates.push_back(DrmGpuHint{*gpu, *hint});
      }
    }
    entries.increment(error);
  }

  if (candidates.empty())
    return;

  // Prefer a driver with a strong discrete-GPU hint. If there is no such
  // hint, only filter when there is no real choice to make: a single GPU or
  // multiple GPUs handled by the same driver family. With unrelated GPUs and
  // ambiguous sysfs metadata, keeping all ICDs is safer than accidentally
  // forcing the integrated device.
  std::size_t preferred_index = 0;
  bool have_discrete_hint = false;
  for (std::size_t index = 0; index < candidates.size(); ++index) {
    if (candidates[index].hint.score < 1000)
      continue;
    if (!have_discrete_hint ||
        candidates[index].hint.score > candidates[preferred_index].hint.score) {
      preferred_index = index;
      have_discrete_hint = true;
    }
  }
  if (!have_discrete_hint && candidates.size() > 1) {
    const char *driver_family = candidates.front().hint.driver_family;
    const bool same_driver_family = std::all_of(
        candidates.begin(), candidates.end(),
        [driver_family](const DrmGpuHint &candidate) {
          return std::strcmp(candidate.hint.driver_family, driver_family) == 0;
        });
    if (!same_driver_family)
      return;
    for (std::size_t index = 1; index < candidates.size(); ++index) {
      if (candidates[index].hint.score > candidates[preferred_index].hint.score)
        preferred_index = index;
    }
  }

  const DrmGpuHint &preferred = candidates[preferred_index];
  if (!has_matching_icd_manifest(preferred.gpu.driver))
    return;

  if (setenv("VK_LOADER_DRIVERS_SELECT", preferred.hint.loader_pattern, 1) !=
      0)
    return;
  std::fprintf(stderr,
               "vulkan: auto-selected %s driver for %s (%s); ICD filter=%s\n",
               preferred.hint.driver_family, preferred.gpu.card_name.c_str(),
               preferred.gpu.driver.c_str(), preferred.hint.loader_pattern);
}

const char *vk_result_name(VkResult result) {
  switch (result) {
    case VK_SUCCESS:
      return "VK_SUCCESS";
    case VK_NOT_READY:
      return "VK_NOT_READY";
    case VK_TIMEOUT:
      return "VK_TIMEOUT";
    case VK_EVENT_SET:
      return "VK_EVENT_SET";
    case VK_EVENT_RESET:
      return "VK_EVENT_RESET";
    case VK_INCOMPLETE:
      return "VK_INCOMPLETE";
    case VK_SUBOPTIMAL_KHR:
      return "VK_SUBOPTIMAL_KHR";
    case VK_ERROR_OUT_OF_HOST_MEMORY:
      return "VK_ERROR_OUT_OF_HOST_MEMORY";
    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
      return "VK_ERROR_OUT_OF_DEVICE_MEMORY";
    case VK_ERROR_INITIALIZATION_FAILED:
      return "VK_ERROR_INITIALIZATION_FAILED";
    case VK_ERROR_DEVICE_LOST:
      return "VK_ERROR_DEVICE_LOST";
    case VK_ERROR_MEMORY_MAP_FAILED:
      return "VK_ERROR_MEMORY_MAP_FAILED";
    case VK_ERROR_LAYER_NOT_PRESENT:
      return "VK_ERROR_LAYER_NOT_PRESENT";
    case VK_ERROR_EXTENSION_NOT_PRESENT:
      return "VK_ERROR_EXTENSION_NOT_PRESENT";
    case VK_ERROR_FEATURE_NOT_PRESENT:
      return "VK_ERROR_FEATURE_NOT_PRESENT";
    case VK_ERROR_INCOMPATIBLE_DRIVER:
      return "VK_ERROR_INCOMPATIBLE_DRIVER";
    case VK_ERROR_FORMAT_NOT_SUPPORTED:
      return "VK_ERROR_FORMAT_NOT_SUPPORTED";
    case VK_ERROR_OUT_OF_DATE_KHR:
      return "VK_ERROR_OUT_OF_DATE_KHR";
    default:
      return "VkResult(unknown)";
  }
}

bool contains_extension(const std::vector<VkExtensionProperties> &extensions,
                        const char *name) {
  return std::any_of(extensions.begin(), extensions.end(),
                     [name](const VkExtensionProperties &extension) {
                       return std::strcmp(extension.extensionName, name) == 0;
                     });
}

template <typename T>
bool contains_name(const std::vector<T> &properties, const char *name) {
  return std::any_of(properties.begin(), properties.end(),
                     [name](const T &property) {
                       return std::strcmp(property.layerName, name) == 0;
                     });
}

struct BufferResource {
  VkBuffer buffer = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkDeviceSize size = 0;
  void *mapped = nullptr;
  bool host_coherent = false;
};

struct FrameResource {
  VkCommandPool command_pool = VK_NULL_HANDLE;
  VkCommandBuffer command_buffer = VK_NULL_HANDLE;
  VkSemaphore image_available = VK_NULL_HANDLE;
  VkSemaphore render_finished = VK_NULL_HANDLE;
  VkFence in_flight = VK_NULL_HANDLE;
  BufferResource instances;
  BufferResource staging;
};

struct AtlasPageResource {
  VkImage image = VK_NULL_HANDLE;
  VkDeviceMemory memory = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
  VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

struct DeviceCandidate {
  VkPhysicalDevice device = VK_NULL_HANDLE;
  VkPhysicalDeviceProperties properties{};
  uint32_t graphics_family = UINT32_MAX;
  uint32_t present_family = UINT32_MAX;
  bool fifo_latest_ready_extension = false;
  int score = std::numeric_limits<int>::min();
};

}  // namespace

struct VulkanRenderer::Impl {
  struct UploadPlan {
    const AtlasUpload *upload = nullptr;
    uint32_t offset = 0;
  };

  wl_display *wayland_display = nullptr;
  wl_surface *wayland_surface = nullptr;

  VkInstance instance = VK_NULL_HANDLE;
  VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
  bool validation_enabled = false;
  VkSurfaceKHR surface = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device = VK_NULL_HANDLE;
  VkPhysicalDeviceProperties physical_properties{};
  VkDevice device = VK_NULL_HANDLE;
  VkQueue graphics_queue = VK_NULL_HANDLE;
  VkQueue present_queue = VK_NULL_HANDLE;
  uint32_t graphics_family = UINT32_MAX;
  uint32_t present_family = UINT32_MAX;
  bool fifo_latest_ready_enabled = false;
  const char *fifo_latest_ready_extension_name = nullptr;

  VkSwapchainKHR swapchain = VK_NULL_HANDLE;
  std::vector<VkImage> swapchain_images;
  std::vector<VkImageView> swapchain_views;
  std::vector<VkImageLayout> swapchain_layouts;
  std::vector<VkFence> swapchain_image_fences;
  VkFormat swapchain_format = VK_FORMAT_UNDEFINED;
  VkExtent2D swapchain_extent{};
  float corner_radius = 0.0f;
  VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
  bool swapchain_dirty = true;
  bool swapchain_force_rebuild = false;
  uint32_t requested_width = 0;
  uint32_t requested_height = 0;
  uint32_t created_for_width = 0;
  uint32_t created_for_height = 0;

  VkDescriptorSetLayout descriptor_set_layout = VK_NULL_HANDLE;
  VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
  VkSampler atlas_sampler = VK_NULL_HANDLE;
  VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  std::vector<AtlasPageResource> atlas_pages;
  std::array<FrameResource, kMaxFramesInFlight> frames{};
  uint32_t current_frame = 0;
  uint32_t acquired_image = 0;
  bool frame_acquired = false;
  std::vector<UploadPlan> upload_plans;
  std::vector<uint8_t> page_has_upload;

  std::string error;

  bool fail(const char *operation, VkResult result) {
    error = std::string(operation) + " failed: " + vk_result_name(result);
    std::fprintf(stderr, "vulkan: %s\n", error.c_str());
    return false;
  }

  bool fail_message(const char *message) {
    error = message;
    std::fprintf(stderr, "vulkan: %s\n", error.c_str());
    return false;
  }

  bool swapchain_request_changed() const {
    return created_for_width != requested_width ||
           created_for_height != requested_height;
  }

  void handle_swapchain_status(VkResult result) {
    if (result == VK_SUCCESS) {
      swapchain_force_rebuild = false;
      return;
    }
    if (result == VK_SUBOPTIMAL_KHR) {
      if (swapchain_request_changed())
        swapchain_dirty = true;
      return;
    }
    if (result != VK_ERROR_OUT_OF_DATE_KHR)
      return;
    if (swapchain_request_changed()) {
      swapchain_dirty = true;
      return;
    }
    if (!swapchain_force_rebuild) {
      swapchain_force_rebuild = true;
      swapchain_dirty = true;
    }
  }

  bool enumerate_instance_extensions(
      std::vector<VkExtensionProperties> &extensions) {
    uint32_t count = 0;
    VkResult result = vkEnumerateInstanceExtensionProperties(nullptr, &count,
                                                              nullptr);
    if (result != VK_SUCCESS)
      return fail("vkEnumerateInstanceExtensionProperties", result);
    extensions.resize(count);
    result = vkEnumerateInstanceExtensionProperties(nullptr, &count,
                                                    extensions.data());
    return result == VK_SUCCESS || fail("vkEnumerateInstanceExtensionProperties",
                                        result);
  }

  bool create_instance() {
    uint32_t api_version = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion(&api_version) != VK_SUCCESS ||
        api_version < VK_API_VERSION_1_3)
      return fail_message("Vulkan 1.3 is required by the renderer");

    std::vector<VkExtensionProperties> available_extensions;
    if (!enumerate_instance_extensions(available_extensions))
      return false;
    const char *required_extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME,
                                         VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME};
    for (const char *extension : required_extensions) {
      if (!contains_extension(available_extensions, extension))
        return fail_message((std::string("missing instance extension: ") +
                             extension)
                                .c_str());
    }

    std::vector<const char *> layers;
#ifndef NDEBUG
    uint32_t layer_count = 0;
    std::vector<VkLayerProperties> available_layers;
    if (vkEnumerateInstanceLayerProperties(&layer_count, nullptr) == VK_SUCCESS) {
      available_layers.resize(layer_count);
      vkEnumerateInstanceLayerProperties(&layer_count, available_layers.data());
    }
    if (contains_name(available_layers, "VK_LAYER_KHRONOS_validation")) {
      layers.push_back("VK_LAYER_KHRONOS_validation");
      validation_enabled = true;
    } else {
      std::fprintf(stderr,
                   "vulkan: VK_LAYER_KHRONOS_validation unavailable; continuing without validation\n");
    }
#endif

    std::vector<const char *> extensions = {VK_KHR_SURFACE_EXTENSION_NAME,
                                            VK_KHR_WAYLAND_SURFACE_EXTENSION_NAME};
    if (validation_enabled &&
        contains_extension(available_extensions,
                           VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
      extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    } else if (validation_enabled) {
      validation_enabled = false;
      std::fprintf(stderr,
                   "vulkan: VK_EXT_debug_utils unavailable; validation layer will run without a debug messenger\n");
    }

    VkApplicationInfo application_info{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    application_info.pApplicationName = "Qui";
    application_info.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
    application_info.pEngineName = "Qui Canvas";
    application_info.engineVersion = VK_MAKE_VERSION(0, 1, 0);
    application_info.apiVersion = VK_API_VERSION_1_3;

    VkDebugUtilsMessengerCreateInfoEXT debug_info{
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    debug_info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                                 VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    debug_info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    debug_info.pfnUserCallback = debug_callback;

    VkInstanceCreateInfo create_info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    create_info.pApplicationInfo = &application_info;
    create_info.enabledExtensionCount = static_cast<uint32_t>(extensions.size());
    create_info.ppEnabledExtensionNames = extensions.data();
    create_info.enabledLayerCount = static_cast<uint32_t>(layers.size());
    create_info.ppEnabledLayerNames = layers.data();
    if (validation_enabled)
      create_info.pNext = &debug_info;

    const VkResult result = vkCreateInstance(&create_info, nullptr, &instance);
    if (result != VK_SUCCESS)
      return fail("vkCreateInstance", result);
    if (validation_enabled && !create_debug_messenger())
      return false;
    std::fprintf(stderr, "vulkan: instance API 1.3 initialized%s\n",
                 validation_enabled ? " with validation" : "");
    return true;
  }

  static VKAPI_ATTR VkBool32 VKAPI_CALL debug_callback(
      VkDebugUtilsMessageSeverityFlagBitsEXT severity,
      VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT *data,
      void *) {
    const char *level = severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT
                            ? "error"
                            : "warning";
    std::fprintf(stderr, "vulkan validation %s: %s\n", level,
                 data && data->pMessage ? data->pMessage : "(no message)");
    return VK_FALSE;
  }

  bool create_debug_messenger() {
    auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
    if (!create)
      return fail_message("vkCreateDebugUtilsMessengerEXT is unavailable");
    VkDebugUtilsMessengerCreateInfoEXT info{
        VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    info.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                           VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
    info.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                       VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    info.pfnUserCallback = debug_callback;
    const VkResult result = create(instance, &info, nullptr, &debug_messenger);
    return result == VK_SUCCESS || fail("vkCreateDebugUtilsMessengerEXT", result);
  }

  void destroy_debug_messenger() {
    if (!debug_messenger || !instance)
      return;
    auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
        vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
    if (destroy)
      destroy(instance, debug_messenger, nullptr);
    debug_messenger = VK_NULL_HANDLE;
  }

  bool create_surface() {
    VkWaylandSurfaceCreateInfoKHR surface_info{
        VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR};
    surface_info.display = wayland_display;
    surface_info.surface = wayland_surface;
    const VkResult result =
        vkCreateWaylandSurfaceKHR(instance, &surface_info, nullptr, &surface);
    return result == VK_SUCCESS || fail("vkCreateWaylandSurfaceKHR", result);
  }

  bool select_physical_device() {
    uint32_t device_count = 0;
    VkResult result = vkEnumeratePhysicalDevices(instance, &device_count, nullptr);
    if (result != VK_SUCCESS || device_count == 0)
      return result == VK_SUCCESS ? fail_message("no Vulkan physical devices found")
                                  : fail("vkEnumeratePhysicalDevices", result);
    std::vector<VkPhysicalDevice> devices(device_count);
    result = vkEnumeratePhysicalDevices(instance, &device_count, devices.data());
    if (result != VK_SUCCESS)
      return fail("vkEnumeratePhysicalDevices", result);

    std::optional<DeviceCandidate> best;
    for (VkPhysicalDevice candidate : devices) {
      VkPhysicalDeviceProperties properties{};
      vkGetPhysicalDeviceProperties(candidate, &properties);
      if (VK_VERSION_MINOR(properties.apiVersion) < 3)
        continue;

      uint32_t extension_count = 0;
      if (vkEnumerateDeviceExtensionProperties(candidate, nullptr,
                                               &extension_count, nullptr) !=
          VK_SUCCESS)
        continue;
      std::vector<VkExtensionProperties> extensions(extension_count);
      if (vkEnumerateDeviceExtensionProperties(candidate, nullptr,
                                               &extension_count,
                                               extensions.data()) != VK_SUCCESS)
        continue;
      if (!contains_extension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME))
        continue;

      VkPhysicalDeviceVulkan13Features vulkan13{
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
      VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR latest_ready{
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR};
      const bool has_khr_latest_extension = contains_extension(
          extensions, VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME);
      const bool has_ext_latest_extension = contains_extension(
          extensions, VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME);
      const bool has_latest_extension =
          has_khr_latest_extension || has_ext_latest_extension;
      if (has_latest_extension)
        vulkan13.pNext = &latest_ready;
      VkPhysicalDeviceFeatures2 features2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
      features2.pNext = &vulkan13;
      vkGetPhysicalDeviceFeatures2(candidate, &features2);
      if (!vulkan13.dynamicRendering || !vulkan13.synchronization2)
        continue;

      uint32_t queue_count = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(candidate, &queue_count, nullptr);
      std::vector<VkQueueFamilyProperties> queues(queue_count);
      vkGetPhysicalDeviceQueueFamilyProperties(candidate, &queue_count,
                                               queues.data());
      uint32_t graphics_family = UINT32_MAX;
      uint32_t present_family = UINT32_MAX;
      for (uint32_t index = 0; index < queue_count; ++index) {
        if (queues[index].queueCount != 0 &&
            (queues[index].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
          if (graphics_family == UINT32_MAX)
            graphics_family = index;
        }
        VkBool32 can_present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(candidate, index, surface,
                                             &can_present);
        if (can_present && present_family == UINT32_MAX)
          present_family = index;
      }
      if (graphics_family == UINT32_MAX || present_family == UINT32_MAX)
        continue;
      for (uint32_t index = 0; index < queue_count; ++index) {
        VkBool32 can_present = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(candidate, index, surface,
                                             &can_present);
        if (can_present && (queues[index].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
          graphics_family = index;
          present_family = index;
          break;
        }
      }

      uint32_t format_count = 0;
      uint32_t present_mode_count = 0;
      if (vkGetPhysicalDeviceSurfaceFormatsKHR(candidate, surface, &format_count,
                                               nullptr) != VK_SUCCESS ||
          vkGetPhysicalDeviceSurfacePresentModesKHR(candidate, surface,
                                                    &present_mode_count,
                                                    nullptr) != VK_SUCCESS ||
          format_count == 0 || present_mode_count == 0)
        continue;

      DeviceCandidate selection;
      selection.device = candidate;
      selection.properties = properties;
      selection.graphics_family = graphics_family;
      selection.present_family = present_family;
      selection.fifo_latest_ready_extension =
          has_latest_extension && latest_ready.presentModeFifoLatestReady;
      selection.score = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU
                            ? 10000
                            : properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU
                                  ? 5000
                                  : 1000;
      if (graphics_family == present_family)
        selection.score += 500;
      if (has_latest_extension)
        selection.score += 100;
      if (!best || selection.score > best->score)
        best = selection;
    }

    if (!best)
      return fail_message("no Vulkan device supports graphics, Wayland present, and required Vulkan 1.3 features");
    physical_device = best->device;
    physical_properties = best->properties;
    graphics_family = best->graphics_family;
    present_family = best->present_family;
    fifo_latest_ready_enabled = best->fifo_latest_ready_extension;
    if (fifo_latest_ready_enabled) {
      uint32_t extension_count = 0;
      vkEnumerateDeviceExtensionProperties(physical_device, nullptr,
                                           &extension_count, nullptr);
      std::vector<VkExtensionProperties> extensions(extension_count);
      vkEnumerateDeviceExtensionProperties(physical_device, nullptr,
                                           &extension_count, extensions.data());
      fifo_latest_ready_extension_name = contains_extension(
          extensions, VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME)
                                             ? VK_KHR_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
                                             : VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME;
    }
    std::fprintf(stderr, "vulkan: selected device '%s' (graphics=%u present=%u)\n",
                 physical_properties.deviceName, graphics_family, present_family);
    return true;
  }

  bool create_device() {
    std::vector<VkDeviceQueueCreateInfo> queue_infos;
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo graphics_info{
        VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    graphics_info.queueFamilyIndex = graphics_family;
    graphics_info.queueCount = 1;
    graphics_info.pQueuePriorities = &priority;
    queue_infos.push_back(graphics_info);
    if (present_family != graphics_family) {
      VkDeviceQueueCreateInfo present_info{
          VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
      present_info.queueFamilyIndex = present_family;
      present_info.queueCount = 1;
      present_info.pQueuePriorities = &priority;
      queue_infos.push_back(present_info);
    }

    uint32_t extension_count = 0;
    vkEnumerateDeviceExtensionProperties(physical_device, nullptr,
                                         &extension_count, nullptr);
    std::vector<VkExtensionProperties> extensions(extension_count);
    vkEnumerateDeviceExtensionProperties(physical_device, nullptr,
                                         &extension_count, extensions.data());
    std::vector<const char *> enabled_extensions = {
        VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (fifo_latest_ready_enabled && fifo_latest_ready_extension_name)
      enabled_extensions.push_back(fifo_latest_ready_extension_name);

    VkPhysicalDeviceVulkan13Features vulkan13{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    vulkan13.dynamicRendering = VK_TRUE;
    vulkan13.synchronization2 = VK_TRUE;
    VkPhysicalDevicePresentModeFifoLatestReadyFeaturesKHR latest_ready{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_KHR};
    if (fifo_latest_ready_enabled) {
      latest_ready.presentModeFifoLatestReady = VK_TRUE;
      vulkan13.pNext = &latest_ready;
    }

    VkDeviceCreateInfo create_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    create_info.queueCreateInfoCount = static_cast<uint32_t>(queue_infos.size());
    create_info.pQueueCreateInfos = queue_infos.data();
    create_info.enabledExtensionCount =
        static_cast<uint32_t>(enabled_extensions.size());
    create_info.ppEnabledExtensionNames = enabled_extensions.data();
    create_info.pNext = &vulkan13;
    const VkResult result = vkCreateDevice(physical_device, &create_info,
                                            nullptr, &device);
    if (result != VK_SUCCESS)
      return fail("vkCreateDevice", result);
    vkGetDeviceQueue(device, graphics_family, 0, &graphics_queue);
    vkGetDeviceQueue(device, present_family, 0, &present_queue);
    return true;
  }

  uint32_t find_memory_type(uint32_t bits, VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties memory_properties{};
    vkGetPhysicalDeviceMemoryProperties(physical_device, &memory_properties);
    for (uint32_t index = 0; index < memory_properties.memoryTypeCount; ++index) {
      if ((bits & (1u << index)) &&
          (memory_properties.memoryTypes[index].propertyFlags & properties) ==
              properties)
        return index;
    }
    return UINT32_MAX;
  }

  bool create_buffer(VkDeviceSize size, VkBufferUsageFlags usage,
                     VkMemoryPropertyFlags properties, BufferResource &buffer,
                     bool map_memory) {
    VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    buffer_info.size = size;
    buffer_info.usage = usage;
    buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkResult result = vkCreateBuffer(device, &buffer_info, nullptr, &buffer.buffer);
    if (result != VK_SUCCESS)
      return fail("vkCreateBuffer", result);
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device, buffer.buffer, &requirements);
    uint32_t memory_type = find_memory_type(requirements.memoryTypeBits, properties);
    if (memory_type == UINT32_MAX &&
        (properties & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
      memory_type = find_memory_type(
          requirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    }
    if (memory_type == UINT32_MAX) {
      vkDestroyBuffer(device, buffer.buffer, nullptr);
      buffer.buffer = VK_NULL_HANDLE;
      return fail_message("no compatible buffer memory type");
    }
    VkMemoryAllocateInfo allocate_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate_info.allocationSize = requirements.size;
    allocate_info.memoryTypeIndex = memory_type;
    result = vkAllocateMemory(device, &allocate_info, nullptr, &buffer.memory);
    if (result != VK_SUCCESS) {
      vkDestroyBuffer(device, buffer.buffer, nullptr);
      buffer.buffer = VK_NULL_HANDLE;
      return fail("vkAllocateMemory(buffer)", result);
    }
    result = vkBindBufferMemory(device, buffer.buffer, buffer.memory, 0);
    if (result != VK_SUCCESS) {
      vkDestroyBuffer(device, buffer.buffer, nullptr);
      vkFreeMemory(device, buffer.memory, nullptr);
      buffer.buffer = VK_NULL_HANDLE;
      buffer.memory = VK_NULL_HANDLE;
      return fail("vkBindBufferMemory", result);
    }
    buffer.size = size;
    buffer.host_coherent =
        (properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0 &&
        find_memory_type(requirements.memoryTypeBits,
                         properties) != UINT32_MAX;
    if (map_memory) {
      result = vkMapMemory(device, buffer.memory, 0, size, 0, &buffer.mapped);
      if (result != VK_SUCCESS)
        return fail("vkMapMemory", result);
    }
    return true;
  }

  void destroy_buffer(BufferResource &buffer) {
    if (!device)
      return;
    if (buffer.mapped)
      vkUnmapMemory(device, buffer.memory);
    if (buffer.buffer)
      vkDestroyBuffer(device, buffer.buffer, nullptr);
    if (buffer.memory)
      vkFreeMemory(device, buffer.memory, nullptr);
    buffer = {};
  }

  bool flush_buffer(const BufferResource &buffer) {
    if (buffer.host_coherent || !buffer.memory)
      return true;
    VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    range.memory = buffer.memory;
    range.size = VK_WHOLE_SIZE;
    const VkResult result = vkFlushMappedMemoryRanges(device, 1, &range);
    return result == VK_SUCCESS || fail("vkFlushMappedMemoryRanges", result);
  }

  bool create_image(VkFormat format, VkImageUsageFlags usage, uint32_t width,
                    uint32_t height, VkImage &image, VkDeviceMemory &memory) {
    VkImageCreateInfo image_info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    image_info.imageType = VK_IMAGE_TYPE_2D;
    image_info.format = format;
    image_info.extent = {width, height, 1};
    image_info.mipLevels = 1;
    image_info.arrayLayers = 1;
    image_info.samples = VK_SAMPLE_COUNT_1_BIT;
    image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
    image_info.usage = usage;
    image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkResult result = vkCreateImage(device, &image_info, nullptr, &image);
    if (result != VK_SUCCESS)
      return fail("vkCreateImage", result);
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(device, image, &requirements);
    const uint32_t memory_type = find_memory_type(
        requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (memory_type == UINT32_MAX) {
      vkDestroyImage(device, image, nullptr);
      image = VK_NULL_HANDLE;
      return fail_message("no compatible device-local image memory type");
    }
    VkMemoryAllocateInfo allocate_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    allocate_info.allocationSize = requirements.size;
    allocate_info.memoryTypeIndex = memory_type;
    result = vkAllocateMemory(device, &allocate_info, nullptr, &memory);
    if (result != VK_SUCCESS) {
      vkDestroyImage(device, image, nullptr);
      image = VK_NULL_HANDLE;
      return fail("vkAllocateMemory(image)", result);
    }
    result = vkBindImageMemory(device, image, memory, 0);
    if (result != VK_SUCCESS) {
      vkDestroyImage(device, image, nullptr);
      vkFreeMemory(device, memory, nullptr);
      image = VK_NULL_HANDLE;
      memory = VK_NULL_HANDLE;
      return fail("vkBindImageMemory", result);
    }
    return true;
  }

  bool create_descriptor_resources() {
    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo layout_info{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    layout_info.bindingCount = 1;
    layout_info.pBindings = &binding;
    VkResult result = vkCreateDescriptorSetLayout(device, &layout_info, nullptr,
                                                   &descriptor_set_layout);
    if (result != VK_SUCCESS)
      return fail("vkCreateDescriptorSetLayout", result);

    VkDescriptorPoolSize pool_size{};
    pool_size.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    pool_size.descriptorCount = 256;
    VkDescriptorPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pool_info.maxSets = 256;
    pool_info.poolSizeCount = 1;
    pool_info.pPoolSizes = &pool_size;
    result = vkCreateDescriptorPool(device, &pool_info, nullptr, &descriptor_pool);
    if (result != VK_SUCCESS)
      return fail("vkCreateDescriptorPool", result);

    VkSamplerCreateInfo sampler_info{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler_info.magFilter = VK_FILTER_LINEAR;
    sampler_info.minFilter = VK_FILTER_LINEAR;
    sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sampler_info.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_info.maxLod = 0.0f;
    result = vkCreateSampler(device, &sampler_info, nullptr, &atlas_sampler);
    return result == VK_SUCCESS || fail("vkCreateSampler", result);
  }

  bool ensure_atlas_page(uint32_t page_index, uint32_t width, uint32_t height) {
    while (atlas_pages.size() <= page_index) {
      const uint32_t page_width =
          atlas_pages.size() == page_index ? width : kDefaultAtlasSize;
      const uint32_t page_height =
          atlas_pages.size() == page_index ? height : kDefaultAtlasSize;
      AtlasPageResource page;
      if (!create_image(VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        page_width, page_height, page.image, page.memory))
        return false;
      VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view_info.image = page.image;
      view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
      view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      view_info.subresourceRange.levelCount = 1;
      view_info.subresourceRange.layerCount = 1;
      VkResult result = vkCreateImageView(device, &view_info, nullptr, &page.view);
      if (result != VK_SUCCESS) {
        vkDestroyImage(device, page.image, nullptr);
        vkFreeMemory(device, page.memory, nullptr);
        page.image = VK_NULL_HANDLE;
        page.memory = VK_NULL_HANDLE;
        return fail("vkCreateImageView(atlas)", result);
      }
      VkDescriptorSetAllocateInfo allocate_info{
          VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
      allocate_info.descriptorPool = descriptor_pool;
      allocate_info.descriptorSetCount = 1;
      allocate_info.pSetLayouts = &descriptor_set_layout;
      result = vkAllocateDescriptorSets(device, &allocate_info,
                                         &page.descriptor_set);
      if (result != VK_SUCCESS) {
        vkDestroyImageView(device, page.view, nullptr);
        vkDestroyImage(device, page.image, nullptr);
        vkFreeMemory(device, page.memory, nullptr);
        page.view = VK_NULL_HANDLE;
        page.image = VK_NULL_HANDLE;
        page.memory = VK_NULL_HANDLE;
        return fail("vkAllocateDescriptorSets(atlas)", result);
      }
      VkDescriptorImageInfo image_info{};
      image_info.sampler = atlas_sampler;
      image_info.imageView = page.view;
      image_info.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
      write.dstSet = page.descriptor_set;
      write.dstBinding = 0;
      write.descriptorCount = 1;
      write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
      write.pImageInfo = &image_info;
      vkUpdateDescriptorSets(device, 1, &write, 0, nullptr);
      atlas_pages.push_back(page);
      const double mib =
          static_cast<double>(page_width) * page_height * 4.0 / (1024.0 * 1024.0);
      std::fprintf(stderr,
                   "vulkan: created RGBA glyph atlas page %u (%ux%u, %.2f MiB)\n",
                   static_cast<unsigned>(atlas_pages.size() - 1), page_width,
                   page_height, mib);
    }
    return true;
  }

  bool create_frame_resources() {
    for (FrameResource &frame : frames) {
      VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
      pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
      pool_info.queueFamilyIndex = graphics_family;
      VkResult result = vkCreateCommandPool(device, &pool_info, nullptr,
                                             &frame.command_pool);
      if (result != VK_SUCCESS)
        return fail("vkCreateCommandPool", result);
      VkCommandBufferAllocateInfo command_info{
          VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
      command_info.commandPool = frame.command_pool;
      command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      command_info.commandBufferCount = 1;
      result = vkAllocateCommandBuffers(device, &command_info,
                                         &frame.command_buffer);
      if (result != VK_SUCCESS)
        return fail("vkAllocateCommandBuffers", result);
      VkSemaphoreCreateInfo semaphore_info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
      if ((result = vkCreateSemaphore(device, &semaphore_info, nullptr,
                                      &frame.image_available)) != VK_SUCCESS ||
          (result = vkCreateSemaphore(device, &semaphore_info, nullptr,
                                      &frame.render_finished)) != VK_SUCCESS)
        return fail("vkCreateSemaphore", result);
      VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
      fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
      if ((result = vkCreateFence(device, &fence_info, nullptr,
                                  &frame.in_flight)) != VK_SUCCESS)
        return fail("vkCreateFence", result);
      if (!create_buffer(kInitialInstanceCapacity * sizeof(Instance),
                         VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         frame.instances, true) ||
          !create_buffer(kInitialStagingCapacity,
                         VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         frame.staging, true))
        return false;
    }
    return true;
  }

  VkSurfaceFormatKHR choose_surface_format(
      const std::vector<VkSurfaceFormatKHR> &formats) const {
    const std::array<VkSurfaceFormatKHR, 4> preferred = {{
        {VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
        {VK_FORMAT_R8G8B8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR},
    }};
    for (const auto &wanted : preferred) {
      const auto found = std::find_if(
          formats.begin(), formats.end(), [&wanted](const auto &format) {
            return format.format == wanted.format &&
                   format.colorSpace == wanted.colorSpace;
          });
      if (found != formats.end())
        return *found;
    }
    return formats.front();
  }

  VkCompositeAlphaFlagBitsKHR choose_composite_alpha(VkCompositeAlphaFlagsKHR supported) {
    constexpr std::array<VkCompositeAlphaFlagBitsKHR, 4> preferred = {
        VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
        VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR,
        VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR};
    for (VkCompositeAlphaFlagBitsKHR alpha : preferred) {
      if (supported & alpha) {
        if (alpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
          std::fprintf(stderr,
                       "vulkan: warning: only opaque composite alpha is supported; transparency/blur may not work\n");
        return alpha;
      }
    }
    return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
  }

  VkPresentModeKHR choose_present_mode(
      const std::vector<VkPresentModeKHR> &modes) const {
    const auto has = [&modes](VkPresentModeKHR mode) {
      return std::find(modes.begin(), modes.end(), mode) != modes.end();
    };
    if (fifo_latest_ready_enabled && has(VK_PRESENT_MODE_FIFO_LATEST_READY_KHR))
      return VK_PRESENT_MODE_FIFO_LATEST_READY_KHR;
    if (has(VK_PRESENT_MODE_FIFO_KHR))
      return VK_PRESENT_MODE_FIFO_KHR;
    if (has(VK_PRESENT_MODE_MAILBOX_KHR))
      return VK_PRESENT_MODE_MAILBOX_KHR;
    return modes.front();
  }

  bool destroy_swapchain_resources() {
    for (VkImageView view : swapchain_views)
      if (view)
        vkDestroyImageView(device, view, nullptr);
    swapchain_views.clear();
    swapchain_images.clear();
    swapchain_layouts.clear();
    swapchain_image_fences.clear();
    if (swapchain)
      vkDestroySwapchainKHR(device, swapchain, nullptr);
    swapchain = VK_NULL_HANDLE;
    return true;
  }

  bool create_swapchain() {
    VkSurfaceCapabilitiesKHR capabilities{};
    VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(
        physical_device, surface, &capabilities);
    if (result != VK_SUCCESS)
      return fail("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", result);
    uint32_t format_count = 0;
    result = vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface,
                                                  &format_count, nullptr);
    if (result != VK_SUCCESS || format_count == 0)
      return result == VK_SUCCESS ? fail_message("Wayland surface has no formats")
                                  : fail("vkGetPhysicalDeviceSurfaceFormatsKHR", result);
    std::vector<VkSurfaceFormatKHR> formats(format_count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &format_count,
                                         formats.data());
    uint32_t mode_count = 0;
    result = vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface,
                                                       &mode_count, nullptr);
    if (result != VK_SUCCESS || mode_count == 0)
      return result == VK_SUCCESS ? fail_message("Wayland surface has no present modes")
                                  : fail("vkGetPhysicalDeviceSurfacePresentModesKHR", result);
    std::vector<VkPresentModeKHR> modes(mode_count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device, surface, &mode_count,
                                              modes.data());

    const VkSurfaceFormatKHR selected_format = choose_surface_format(formats);
    const VkPresentModeKHR selected_mode = choose_present_mode(modes);
    if (requested_width == 0 || requested_height == 0)
      return false;
    VkExtent2D extent;
    extent.width = std::clamp(requested_width, capabilities.minImageExtent.width,
                              capabilities.maxImageExtent.width);
    extent.height = std::clamp(requested_height, capabilities.minImageExtent.height,
                               capabilities.maxImageExtent.height);
    if (extent.width == 0 || extent.height == 0)
      return false;
    if (swapchain && !swapchain_force_rebuild &&
        extent.width == swapchain_extent.width &&
        extent.height == swapchain_extent.height &&
        selected_format.format == swapchain_format &&
        selected_mode == present_mode) {
      created_for_width = requested_width;
      created_for_height = requested_height;
      swapchain_dirty = false;
      return true;
    }

    uint32_t image_count = capabilities.minImageCount;
    if (selected_mode == VK_PRESENT_MODE_MAILBOX_KHR)
      image_count = std::max(image_count, 3u);
    if (capabilities.maxImageCount != 0)
      image_count = std::min(image_count, capabilities.maxImageCount);

    VkSwapchainCreateInfoKHR create_info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    create_info.surface = surface;
    create_info.minImageCount = image_count;
    create_info.imageFormat = selected_format.format;
    create_info.imageColorSpace = selected_format.colorSpace;
    create_info.imageExtent = extent;
    create_info.imageArrayLayers = 1;
    create_info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    const uint32_t families[] = {graphics_family, present_family};
    if (graphics_family != present_family) {
      create_info.imageSharingMode = VK_SHARING_MODE_CONCURRENT;
      create_info.queueFamilyIndexCount = 2;
      create_info.pQueueFamilyIndices = families;
    } else {
      create_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    create_info.preTransform = capabilities.currentTransform;
    create_info.compositeAlpha = choose_composite_alpha(capabilities.supportedCompositeAlpha);
    create_info.presentMode = selected_mode;
    create_info.clipped = VK_TRUE;
    create_info.oldSwapchain = swapchain;

    VkSwapchainKHR new_swapchain = VK_NULL_HANDLE;
    result = vkCreateSwapchainKHR(device, &create_info, nullptr, &new_swapchain);
    if (result != VK_SUCCESS)
      return fail("vkCreateSwapchainKHR", result);
    uint32_t new_image_count = 0;
    result = vkGetSwapchainImagesKHR(device, new_swapchain, &new_image_count, nullptr);
    if (result != VK_SUCCESS) {
      vkDestroySwapchainKHR(device, new_swapchain, nullptr);
      return fail("vkGetSwapchainImagesKHR", result);
    }
    std::vector<VkImage> new_images(new_image_count);
    result = vkGetSwapchainImagesKHR(device, new_swapchain, &new_image_count,
                                     new_images.data());
    if (result != VK_SUCCESS) {
      vkDestroySwapchainKHR(device, new_swapchain, nullptr);
      return fail("vkGetSwapchainImagesKHR", result);
    }
    std::vector<VkImageView> new_views;
    new_views.reserve(new_image_count);
    for (VkImage image : new_images) {
      VkImageViewCreateInfo view_info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
      view_info.image = image;
      view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
      view_info.format = selected_format.format;
      view_info.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      view_info.subresourceRange.levelCount = 1;
      view_info.subresourceRange.layerCount = 1;
      VkImageView view = VK_NULL_HANDLE;
      result = vkCreateImageView(device, &view_info, nullptr, &view);
      if (result != VK_SUCCESS) {
        for (VkImageView old_view : new_views)
          vkDestroyImageView(device, old_view, nullptr);
        vkDestroySwapchainKHR(device, new_swapchain, nullptr);
        return fail("vkCreateImageView(swapchain)", result);
      }
      new_views.push_back(view);
    }

    const VkFormat old_format = swapchain_format;
    destroy_swapchain_resources();
    swapchain = new_swapchain;
    swapchain_images = std::move(new_images);
    swapchain_views = std::move(new_views);
    swapchain_layouts.assign(swapchain_images.size(), VK_IMAGE_LAYOUT_UNDEFINED);
    swapchain_image_fences.assign(swapchain_images.size(), VK_NULL_HANDLE);
    swapchain_format = selected_format.format;
    swapchain_extent = extent;
    present_mode = selected_mode;
    created_for_width = requested_width;
    created_for_height = requested_height;
    swapchain_dirty = false;
    std::fprintf(stderr, "vulkan: swapchain %ux%u, format=%d, present=%s, images=%u\n",
                 extent.width, extent.height, static_cast<int>(swapchain_format),
                 present_mode == VK_PRESENT_MODE_MAILBOX_KHR
                     ? "MAILBOX"
                     : present_mode == VK_PRESENT_MODE_FIFO_LATEST_READY_KHR
                           ? "FIFO_LATEST_READY"
                           : present_mode == VK_PRESENT_MODE_FIFO_KHR ? "FIFO" : "other",
                 static_cast<unsigned>(swapchain_images.size()));
    if (pipeline && old_format != VK_FORMAT_UNDEFINED && old_format != swapchain_format) {
      vkDestroyPipeline(device, pipeline, nullptr);
      pipeline = VK_NULL_HANDLE;
      if (pipeline_layout) {
        vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
        pipeline_layout = VK_NULL_HANDLE;
      }
      if (!create_pipeline())
        return false;
    }
    return true;
  }

  bool create_pipeline() {
    static constexpr uint32_t vertex_code[] =
#include "ui.vert.inc"
    ;
    static constexpr uint32_t fragment_code[] =
#include "ui.frag.inc"
    ;
    VkShaderModuleCreateInfo vertex_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    vertex_info.codeSize = sizeof(vertex_code);
    vertex_info.pCode = vertex_code;
    VkShaderModule vertex_module = VK_NULL_HANDLE;
    VkResult result = vkCreateShaderModule(device, &vertex_info, nullptr,
                                           &vertex_module);
    if (result != VK_SUCCESS)
      return fail("vkCreateShaderModule(vertex)", result);
    VkShaderModuleCreateInfo fragment_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    fragment_info.codeSize = sizeof(fragment_code);
    fragment_info.pCode = fragment_code;
    VkShaderModule fragment_module = VK_NULL_HANDLE;
    result = vkCreateShaderModule(device, &fragment_info, nullptr, &fragment_module);
    if (result != VK_SUCCESS) {
      vkDestroyShaderModule(device, vertex_module, nullptr);
      return fail("vkCreateShaderModule(fragment)", result);
    }

    VkPushConstantRange push_constants{};
    push_constants.stageFlags =
        VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    push_constants.offset = 0;
    push_constants.size = sizeof(FrameConstants);
    VkPipelineLayoutCreateInfo layout_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    layout_info.setLayoutCount = 1;
    layout_info.pSetLayouts = &descriptor_set_layout;
    layout_info.pushConstantRangeCount = 1;
    layout_info.pPushConstantRanges = &push_constants;
    result = vkCreatePipelineLayout(device, &layout_info, nullptr, &pipeline_layout);
    if (result != VK_SUCCESS) {
      vkDestroyShaderModule(device, fragment_module, nullptr);
      vkDestroyShaderModule(device, vertex_module, nullptr);
      return fail("vkCreatePipelineLayout", result);
    }

    VkPipelineShaderStageCreateInfo stages[2] = {
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertex_module;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragment_module;
    stages[1].pName = "main";

    VkVertexInputBindingDescription binding{};
    binding.binding = 1;
    binding.stride = sizeof(Instance);
    binding.inputRate = VK_VERTEX_INPUT_RATE_INSTANCE;
    std::array<VkVertexInputAttributeDescription, 6> attributes = {{
        {0, 1, VK_FORMAT_R32G32_SFLOAT, offsetof(Instance, x)},
        {1, 1, VK_FORMAT_R32G32_SFLOAT, offsetof(Instance, w)},
        {2, 1, VK_FORMAT_R32G32_SFLOAT, offsetof(Instance, u0)},
        {3, 1, VK_FORMAT_R32G32_SFLOAT, offsetof(Instance, u1)},
        {4, 1, VK_FORMAT_R32_UINT, offsetof(Instance, rgba)},
        {5, 1, VK_FORMAT_R32_UINT, offsetof(Instance, flags)},
    }};
    VkPipelineVertexInputStateCreateInfo vertex_input{
        VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    vertex_input.vertexBindingDescriptionCount = 1;
    vertex_input.pVertexBindingDescriptions = &binding;
    vertex_input.vertexAttributeDescriptionCount =
        static_cast<uint32_t>(attributes.size());
    vertex_input.pVertexAttributeDescriptions = attributes.data();
    VkPipelineInputAssemblyStateCreateInfo input_assembly{
        VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    input_assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo viewport_state{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport_state.viewportCount = 1;
    viewport_state.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rasterization{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rasterization.polygonMode = VK_POLYGON_MODE_FILL;
    rasterization.cullMode = VK_CULL_MODE_NONE;
    rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rasterization.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo multisample{
        VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState blend_attachment{};
    blend_attachment.blendEnable = VK_TRUE;
    blend_attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    blend_attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend_attachment.colorBlendOp = VK_BLEND_OP_ADD;
    blend_attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    blend_attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    blend_attachment.alphaBlendOp = VK_BLEND_OP_ADD;
    blend_attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo blend_state{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend_state.attachmentCount = 1;
    blend_state.pAttachments = &blend_attachment;
    const std::array<VkDynamicState, 2> dynamic_states = {
        VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamic_state{
        VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dynamic_state.dynamicStateCount = static_cast<uint32_t>(dynamic_states.size());
    dynamic_state.pDynamicStates = dynamic_states.data();
    VkPipelineRenderingCreateInfo rendering_info{
        VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering_info.colorAttachmentCount = 1;
    rendering_info.pColorAttachmentFormats = &swapchain_format;
    VkGraphicsPipelineCreateInfo pipeline_info{
        VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    pipeline_info.pNext = &rendering_info;
    pipeline_info.stageCount = 2;
    pipeline_info.pStages = stages;
    pipeline_info.pVertexInputState = &vertex_input;
    pipeline_info.pInputAssemblyState = &input_assembly;
    pipeline_info.pViewportState = &viewport_state;
    pipeline_info.pRasterizationState = &rasterization;
    pipeline_info.pMultisampleState = &multisample;
    pipeline_info.pColorBlendState = &blend_state;
    pipeline_info.pDynamicState = &dynamic_state;
    pipeline_info.layout = pipeline_layout;
    result = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipeline_info,
                                       nullptr, &pipeline);
    vkDestroyShaderModule(device, fragment_module, nullptr);
    vkDestroyShaderModule(device, vertex_module, nullptr);
    if (result != VK_SUCCESS)
      return fail("vkCreateGraphicsPipelines", result);
    return true;
  }

  bool ensure_instance_capacity(FrameResource &frame, size_t count) {
    const VkDeviceSize required = static_cast<VkDeviceSize>(count) * sizeof(Instance);
    if (required <= frame.instances.size)
      return true;
    const VkDeviceSize capacity = std::max(required, frame.instances.size * 2);
    vkUnmapMemory(device, frame.instances.memory);
    frame.instances.mapped = nullptr;
    if (frame.instances.buffer)
      vkDestroyBuffer(device, frame.instances.buffer, nullptr);
    if (frame.instances.memory)
      vkFreeMemory(device, frame.instances.memory, nullptr);
    frame.instances = {};
    return create_buffer(capacity, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         frame.instances, true);
  }

  bool ensure_staging_capacity(FrameResource &frame, size_t size) {
    if (size <= frame.staging.size)
      return true;
    const VkDeviceSize capacity = std::max<VkDeviceSize>(size, frame.staging.size * 2);
    vkUnmapMemory(device, frame.staging.memory);
    frame.staging.mapped = nullptr;
    if (frame.staging.buffer)
      vkDestroyBuffer(device, frame.staging.buffer, nullptr);
    if (frame.staging.memory)
      vkFreeMemory(device, frame.staging.memory, nullptr);
    frame.staging = {};
    return create_buffer(capacity, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                             VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                         frame.staging, true);
  }

  static uint32_t align4(uint32_t value) { return (value + 3u) & ~3u; }

  bool record_and_submit(const std::vector<Instance> &instances,
                         const std::vector<Batch> &batches,
                         const std::vector<AtlasUpload> &uploads) {
    FrameResource &frame = frames[current_frame];
    if (!ensure_instance_capacity(frame, instances.size()))
      return false;
    if (!instances.empty()) {
      std::memcpy(frame.instances.mapped, instances.data(),
                  instances.size() * sizeof(Instance));
      if (!flush_buffer(frame.instances))
        return false;
    }

    upload_plans.clear();
    upload_plans.reserve(uploads.size());
    size_t staging_size = 0;
    for (const AtlasUpload &upload : uploads) {
      if (upload.width == 0 || upload.height == 0 || upload.pixels.empty())
        continue;
      if (upload.pixels.size() <
          static_cast<size_t>(upload.width) * upload.height * 4)
        return fail_message("glyph upload is smaller than its declared bitmap");
      staging_size = align4(static_cast<uint32_t>(staging_size));
      if (staging_size > std::numeric_limits<uint32_t>::max() - upload.pixels.size())
        return fail_message("glyph staging buffer size overflow");
      upload_plans.push_back({&upload, static_cast<uint32_t>(staging_size)});
      staging_size += upload.pixels.size();
    }
    if (!ensure_staging_capacity(frame, staging_size))
      return false;
    for (const UploadPlan &plan : upload_plans)
      std::memcpy(static_cast<uint8_t *>(frame.staging.mapped) + plan.offset,
                  plan.upload->pixels.data(), plan.upload->pixels.size());
    if (!upload_plans.empty() && !flush_buffer(frame.staging))
      return false;

    VkCommandBufferBeginInfo begin_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    VkResult result = vkBeginCommandBuffer(frame.command_buffer, &begin_info);
    if (result != VK_SUCCESS)
      return fail("vkBeginCommandBuffer", result);

    page_has_upload.assign(atlas_pages.size(), 0);
    for (const UploadPlan &plan : upload_plans)
      page_has_upload[plan.upload->atlas_page] = 1;
    for (size_t index = 0; index < atlas_pages.size(); ++index) {
      AtlasPageResource &page = atlas_pages[index];
      if (!page_has_upload[index] && page.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
        barrier.srcAccessMask = VK_ACCESS_2_NONE;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.image = page.image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.levelCount = 1;
        barrier.subresourceRange.layerCount = 1;
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(frame.command_buffer, &dependency);

        VkClearColorValue clear_color{};
        vkCmdClearColorImage(frame.command_buffer, page.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             &clear_color, 1, &barrier.subresourceRange);
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier2(frame.command_buffer, &dependency);
        page.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      }
    }
    for (size_t index = 0; index < atlas_pages.size(); ++index) {
      if (!page_has_upload[index])
        continue;
      AtlasPageResource &page = atlas_pages[index];
      VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
      barrier.srcStageMask = page.layout == VK_IMAGE_LAYOUT_UNDEFINED
                                 ? VK_PIPELINE_STAGE_2_NONE
                                 : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
      barrier.srcAccessMask = page.layout == VK_IMAGE_LAYOUT_UNDEFINED
                                  ? VK_ACCESS_2_NONE
                                  : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
      barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
      barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
      barrier.oldLayout = page.layout;
      barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      barrier.image = page.image;
      barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      barrier.subresourceRange.levelCount = 1;
      barrier.subresourceRange.layerCount = 1;
      VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
      dependency.imageMemoryBarrierCount = 1;
      dependency.pImageMemoryBarriers = &barrier;
      vkCmdPipelineBarrier2(frame.command_buffer, &dependency);
      if (page.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        VkClearColorValue clear_color{};
        vkCmdClearColorImage(frame.command_buffer, page.image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             &clear_color, 1, &barrier.subresourceRange);
      }
      page.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    }
    for (const UploadPlan &plan : upload_plans) {
      const AtlasUpload &upload = *plan.upload;
      VkBufferImageCopy copy{};
      copy.bufferOffset = plan.offset;
      copy.bufferRowLength = upload.width;
      copy.bufferImageHeight = upload.height;
      copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      copy.imageSubresource.layerCount = 1;
      copy.imageOffset = {static_cast<int32_t>(upload.destination_x),
                          static_cast<int32_t>(upload.destination_y), 0};
      copy.imageExtent = {upload.width, upload.height, 1};
      vkCmdCopyBufferToImage(frame.command_buffer, frame.staging.buffer,
                             atlas_pages[upload.atlas_page].image,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    }
    for (size_t index = 0; index < atlas_pages.size(); ++index) {
      if (!page_has_upload[index])
        continue;
      AtlasPageResource &page = atlas_pages[index];
      VkImageMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
      barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
      barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
      barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
      barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
      barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
      barrier.image = page.image;
      barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      barrier.subresourceRange.levelCount = 1;
      barrier.subresourceRange.layerCount = 1;
      VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
      dependency.imageMemoryBarrierCount = 1;
      dependency.pImageMemoryBarriers = &barrier;
      vkCmdPipelineBarrier2(frame.command_buffer, &dependency);
      page.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    VkImageMemoryBarrier2 to_color{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    to_color.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
    to_color.srcAccessMask = VK_ACCESS_2_NONE;
    to_color.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    to_color.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    to_color.oldLayout = swapchain_layouts[acquired_image];
    to_color.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    to_color.image = swapchain_images[acquired_image];
    to_color.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    to_color.subresourceRange.levelCount = 1;
    to_color.subresourceRange.layerCount = 1;
    VkDependencyInfo to_color_dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    to_color_dependency.imageMemoryBarrierCount = 1;
    to_color_dependency.pImageMemoryBarriers = &to_color;
    vkCmdPipelineBarrier2(frame.command_buffer, &to_color_dependency);
    swapchain_layouts[acquired_image] = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkClearValue clear{};
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageView = swapchain_views[acquired_image];
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue = clear;
    VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering.renderArea.extent = swapchain_extent;
    rendering.layerCount = 1;
    rendering.colorAttachmentCount = 1;
    rendering.pColorAttachments = &attachment;
    vkCmdBeginRendering(frame.command_buffer, &rendering);
    VkViewport viewport{0.0f, 0.0f, static_cast<float>(swapchain_extent.width),
                        static_cast<float>(swapchain_extent.height), 0.0f, 1.0f};
    vkCmdSetViewport(frame.command_buffer, 0, 1, &viewport);
    vkCmdBindPipeline(frame.command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    const FrameConstants frame_constants{
        static_cast<float>(swapchain_extent.width),
        static_cast<float>(swapchain_extent.height), corner_radius, 0.0f};
    vkCmdPushConstants(frame.command_buffer, pipeline_layout,
                       VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(frame_constants), &frame_constants);
    if (!instances.empty()) {
      VkDeviceSize offset = 0;
      vkCmdBindVertexBuffers(frame.command_buffer, 1, 1,
                             &frame.instances.buffer, &offset);
    }
    for (const Batch &batch : batches) {
      const auto page_index = static_cast<size_t>(std::max(batch.page, 0));
      if (batch.count == 0 || page_index >= atlas_pages.size())
        continue;
      const int32_t max_x = static_cast<int32_t>(swapchain_extent.width);
      const int32_t max_y = static_cast<int32_t>(swapchain_extent.height);
      VkRect2D scissor;
      scissor.offset.x = std::clamp(batch.clip.x, 0, max_x);
      scissor.offset.y = std::clamp(batch.clip.y, 0, max_y);
      const int32_t right = std::clamp(batch.clip.x + batch.clip.w, 0, max_x);
      const int32_t bottom = std::clamp(batch.clip.y + batch.clip.h, 0, max_y);
      scissor.extent.width = right > scissor.offset.x
                                 ? static_cast<uint32_t>(right - scissor.offset.x)
                                 : 0;
      scissor.extent.height = bottom > scissor.offset.y
                                  ? static_cast<uint32_t>(bottom - scissor.offset.y)
                                  : 0;
      vkCmdSetScissor(frame.command_buffer, 0, 1, &scissor);
      vkCmdBindDescriptorSets(frame.command_buffer, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              pipeline_layout, 0, 1,
                              &atlas_pages[page_index].descriptor_set, 0,
                              nullptr);
      vkCmdDraw(frame.command_buffer, 6, batch.count, 0,
                batch.first);
    }
    vkCmdEndRendering(frame.command_buffer);

    VkImageMemoryBarrier2 to_present{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    to_present.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    to_present.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    to_present.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
    to_present.dstAccessMask = VK_ACCESS_2_NONE;
    to_present.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    to_present.image = swapchain_images[acquired_image];
    to_present.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    to_present.subresourceRange.levelCount = 1;
    to_present.subresourceRange.layerCount = 1;
    VkDependencyInfo present_dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    present_dependency.imageMemoryBarrierCount = 1;
    present_dependency.pImageMemoryBarriers = &to_present;
    vkCmdPipelineBarrier2(frame.command_buffer, &present_dependency);
    swapchain_layouts[acquired_image] = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    result = vkEndCommandBuffer(frame.command_buffer);
    if (result != VK_SUCCESS)
      return fail("vkEndCommandBuffer", result);
    VkSemaphoreSubmitInfo wait_info{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait_info.semaphore = frame.image_available;
    wait_info.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkCommandBufferSubmitInfo command_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    command_info.commandBuffer = frame.command_buffer;
    VkSemaphoreSubmitInfo signal_info{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal_info.semaphore = frame.render_finished;
    signal_info.stageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT;
    VkSubmitInfo2 submit_info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit_info.waitSemaphoreInfoCount = 1;
    submit_info.pWaitSemaphoreInfos = &wait_info;
    submit_info.commandBufferInfoCount = 1;
    submit_info.pCommandBufferInfos = &command_info;
    submit_info.signalSemaphoreInfoCount = 1;
    submit_info.pSignalSemaphoreInfos = &signal_info;
    result = vkQueueSubmit2(graphics_queue, 1, &submit_info, frame.in_flight);
    if (result != VK_SUCCESS)
      return fail("vkQueueSubmit2", result);

    VkPresentInfoKHR present_info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &frame.render_finished;
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &swapchain;
    present_info.pImageIndices = &acquired_image;
    result = vkQueuePresentKHR(present_queue, &present_info);
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR ||
        result == VK_ERROR_OUT_OF_DATE_KHR) {
      handle_swapchain_status(result);
    } else {
      return fail("vkQueuePresentKHR", result);
    }
    ++current_frame;
    current_frame %= kMaxFramesInFlight;
    frame_acquired = false;
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
  }

  bool init_renderer(wl_display *display, wl_surface *surface_handle,
                     uint32_t width, uint32_t height) {
    wayland_display = display;
    wayland_surface = surface_handle;
    requested_width = width;
    requested_height = height;
    if (!create_instance() || !create_surface() || !select_physical_device() ||
        !create_device() || !create_descriptor_resources() ||
        !create_frame_resources())
      return false;
    if (!create_swapchain())
      return false;
    if (!ensure_atlas_page(0, kDefaultAtlasSize, kDefaultAtlasSize) ||
        !create_pipeline())
      return false;
    return true;
  }

  bool begin_frame_internal() {
    if (!device || requested_width == 0 || requested_height == 0)
      return false;
    if (swapchain_dirty) {
      if (vkDeviceWaitIdle(device) != VK_SUCCESS)
        return fail_message("vkDeviceWaitIdle failed while recreating swapchain");
      if (!create_swapchain())
        return false;
    }
    FrameResource &frame = frames[current_frame];
    VkResult result = vkWaitForFences(device, 1, &frame.in_flight, VK_TRUE,
                                      UINT64_MAX);
    if (result != VK_SUCCESS)
      return fail("vkWaitForFences", result);
    result = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX,
                                   frame.image_available, VK_NULL_HANDLE,
                                   &acquired_image);
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
      handle_swapchain_status(result);
      return false;
    }
    if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR)
      return fail("vkAcquireNextImageKHR", result);
    handle_swapchain_status(result);
    if (swapchain_image_fences[acquired_image] != VK_NULL_HANDLE &&
        swapchain_image_fences[acquired_image] != frame.in_flight) {
      result = vkWaitForFences(device, 1,
                               &swapchain_image_fences[acquired_image], VK_TRUE,
                               UINT64_MAX);
      if (result != VK_SUCCESS)
        return fail("vkWaitForFences(swapchain image)", result);
    }
    swapchain_image_fences[acquired_image] = frame.in_flight;
    result = vkResetFences(device, 1, &frame.in_flight);
    if (result != VK_SUCCESS)
      return fail("vkResetFences", result);
    result = vkResetCommandPool(device, frame.command_pool, 0);
    if (result != VK_SUCCESS)
      return fail("vkResetCommandPool", result);
    frame_acquired = true;
    return true;
  }

  void destroy_atlas_pages() {
    for (AtlasPageResource &page : atlas_pages) {
      if (page.view)
        vkDestroyImageView(device, page.view, nullptr);
      if (page.image)
        vkDestroyImage(device, page.image, nullptr);
      if (page.memory)
        vkFreeMemory(device, page.memory, nullptr);
    }
    atlas_pages.clear();
  }

  void destroy_frames() {
    for (FrameResource &frame : frames) {
      destroy_buffer(frame.instances);
      destroy_buffer(frame.staging);
      if (frame.in_flight)
        vkDestroyFence(device, frame.in_flight, nullptr);
      if (frame.render_finished)
        vkDestroySemaphore(device, frame.render_finished, nullptr);
      if (frame.image_available)
        vkDestroySemaphore(device, frame.image_available, nullptr);
      if (frame.command_pool)
        vkDestroyCommandPool(device, frame.command_pool, nullptr);
      frame = {};
    }
  }

  void shutdown_renderer() {
    if (device)
      vkDeviceWaitIdle(device);
    if (pipeline)
      vkDestroyPipeline(device, pipeline, nullptr);
    pipeline = VK_NULL_HANDLE;
    if (pipeline_layout)
      vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
    pipeline_layout = VK_NULL_HANDLE;
    destroy_atlas_pages();
    destroy_frames();
    destroy_swapchain_resources();
    if (atlas_sampler)
      vkDestroySampler(device, atlas_sampler, nullptr);
    atlas_sampler = VK_NULL_HANDLE;
    if (descriptor_pool)
      vkDestroyDescriptorPool(device, descriptor_pool, nullptr);
    descriptor_pool = VK_NULL_HANDLE;
    if (descriptor_set_layout)
      vkDestroyDescriptorSetLayout(device, descriptor_set_layout, nullptr);
    descriptor_set_layout = VK_NULL_HANDLE;
    if (device)
      vkDestroyDevice(device, nullptr);
    device = VK_NULL_HANDLE;
    if (surface)
      vkDestroySurfaceKHR(instance, surface, nullptr);
    surface = VK_NULL_HANDLE;
    destroy_debug_messenger();
    if (instance)
      vkDestroyInstance(instance, nullptr);
    instance = VK_NULL_HANDLE;
  }
};

VulkanRenderer::VulkanRenderer() : impl_(std::make_unique<Impl>()) {}

VulkanRenderer::~VulkanRenderer() { shutdown(); }

bool VulkanRenderer::init(wl_display *display, wl_surface *surface,
                          uint32_t width, uint32_t height) {
  shutdown();
  impl_ = std::make_unique<Impl>();
  // The Vulkan loader discovers ICDs during instance initialization. Configure
  // its driver filter before that happens, using only the host's DRM metadata.
  configure_vulkan_driver_filter();
  if (!impl_->init_renderer(display, surface, width, height)) {
    last_error_ = impl_->error;
    impl_->shutdown_renderer();
    return false;
  }
  initialized_ = true;
  last_error_.clear();
  return true;
}

void VulkanRenderer::set_corner_radius(float radius) {
  if (!impl_)
    return;
  impl_->corner_radius = radius > 0.0f ? radius : 0.0f;
}

void VulkanRenderer::request_resize(uint32_t width, uint32_t height) {
  if (!impl_ || width == 0 || height == 0)
    return;
  if (impl_->requested_width == width && impl_->requested_height == height)
    return;
  impl_->requested_width = width;
  impl_->requested_height = height;
  impl_->swapchain_dirty = true;
}

bool VulkanRenderer::begin_frame() {
  if (!initialized_)
    return false;
  const bool result = impl_->begin_frame_internal();
  if (!result && !impl_->error.empty())
    last_error_ = impl_->error;
  return result;
}

bool VulkanRenderer::render(const std::vector<Instance> &instances,
                            const std::vector<Batch> &batches,
                            const std::vector<AtlasUpload> &uploads) {
  if (!initialized_ || !impl_->frame_acquired)
    return false;
  for (const AtlasUpload &upload : uploads) {
    const uint32_t page_width =
        upload.page_width != 0 ? upload.page_width : kDefaultAtlasSize;
    const uint32_t page_height =
        upload.page_height != 0 ? upload.page_height : kDefaultAtlasSize;
    if (!impl_->ensure_atlas_page(upload.atlas_page, page_width, page_height)) {
      last_error_ = impl_->error;
      return false;
    }
  }
  const bool result = impl_->record_and_submit(instances, batches, uploads);
  if (!result && !impl_->error.empty())
    last_error_ = impl_->error;
  return result;
}

void VulkanRenderer::wait_idle() {
  if (initialized_ && impl_->device)
    vkDeviceWaitIdle(impl_->device);
}

void VulkanRenderer::shutdown() {
  if (impl_)
    impl_->shutdown_renderer();
  initialized_ = false;
}

} // namespace qui::desktop
