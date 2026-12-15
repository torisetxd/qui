#pragma once

#include "font_manager.hpp"
#include "engine.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct wl_display;
struct wl_surface;

namespace qui::desktop {
class VulkanRenderer {
 public:
  VulkanRenderer();
  ~VulkanRenderer();

  VulkanRenderer(const VulkanRenderer &) = delete;
  VulkanRenderer &operator=(const VulkanRenderer &) = delete;

  bool init(wl_display *display, wl_surface *surface, uint32_t width,
            uint32_t height);
  void request_resize(uint32_t width, uint32_t height);
  // Radius, in framebuffer pixels, of the rounded window corners. Zero keeps
  // the window rectangular.
  void set_corner_radius(float radius);
  bool begin_frame();
  bool render(const std::vector<Instance> &instances,
              const std::vector<Batch> &batches,
              const std::vector<AtlasUpload> &uploads);
  void wait_idle();
  void shutdown();

  bool initialized() const { return initialized_; }
  const char *last_error() const { return last_error_.c_str(); }

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  bool initialized_ = false;
  std::string last_error_;
};

} // namespace qui::desktop
