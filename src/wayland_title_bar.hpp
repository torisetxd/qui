#pragma once

#include <SDL3/SDL.h>
#include <wayland-client.h>

#include <cstring>
#include <functional>
#include <unordered_map>
#include <utility>

namespace qui {

// SDL starts a compositor move on every draggable press, including the
// second click. Decide on SDL's Wayland queue so a move uses the serial
// of the exact press that started it, even when several arrive together.
class WaylandTitleBar {
  struct Seat {
    WaylandTitleBar *owner;
    wl_seat *seat;
    wl_pointer *pointer = nullptr;
    bool inside = false;

    void release_pointer() {
      if (pointer) wl_pointer_release(pointer);
      pointer = nullptr;
      inside = false;
    }

    ~Seat() {
      release_pointer();
      wl_seat_release(seat);
    }
  };

  wl_surface *surface_ = nullptr;
  wl_registry *registry_ = nullptr;
  std::unordered_map<uint32_t, Seat> seats_;
  SDL_PropertiesID props_ = 0;
  std::function<bool(uint32_t)> should_move_;

  void move(wl_seat *seat, uint32_t serial) const {
    auto *toplevel = static_cast<wl_proxy *>(SDL_GetPointerProperty(props_, SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_POINTER, nullptr));
    if (!toplevel) return;
    // xdg-shell v1 move(seat, serial), without a wayland-scanner dependency for cgo.
    constexpr uint32_t kXdgToplevelMove = 5;
    wl_proxy_marshal(toplevel, kXdgToplevelMove, seat, serial);
  }

 public:
  bool active() const { return !seats_.empty(); }

  void watch(SDL_Window *window, std::function<bool(uint32_t)> should_move) {
    static constexpr wl_pointer_listener pointer_events = {
        .enter = [](void *data, wl_pointer *, uint32_t, wl_surface *surface, wl_fixed_t, wl_fixed_t) {
          auto &seat = *static_cast<Seat *>(data);
          seat.inside = surface == seat.owner->surface_;
        },
        .leave = [](void *data, wl_pointer *, uint32_t, wl_surface *) { static_cast<Seat *>(data)->inside = false; },
        .motion = [](void *, wl_pointer *, uint32_t, wl_fixed_t, wl_fixed_t) {},
        .button = [](void *data, wl_pointer *, uint32_t serial, uint32_t time, uint32_t button, uint32_t state) {
          auto &seat = *static_cast<Seat *>(data);
          if (!seat.inside || button != 0x110 || state != WL_POINTER_BUTTON_STATE_PRESSED) return;
          if (seat.owner->should_move_(time)) seat.owner->move(seat.seat, serial);
        },
        .axis = [](void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {},
        .frame = [](void *, wl_pointer *) {},
        .axis_source = [](void *, wl_pointer *, uint32_t) {},
        .axis_stop = [](void *, wl_pointer *, uint32_t, uint32_t) {},
        .axis_discrete = [](void *, wl_pointer *, uint32_t, int32_t) {},
    };

    static constexpr wl_seat_listener seat_events = {
        .capabilities = [](void *data, wl_seat *seat, uint32_t caps) {
          auto &s = *static_cast<Seat *>(data);
          if (!(caps & WL_SEAT_CAPABILITY_POINTER)) s.release_pointer();
          else if (!s.pointer) {
            s.pointer = wl_seat_get_pointer(seat);
            wl_pointer_add_listener(s.pointer, &pointer_events, &s);
          }
        },
        .name = [](void *, wl_seat *, const char *) {},
    };

    static constexpr wl_registry_listener registry_events = {
        .global = [](void *data, wl_registry *registry, uint32_t name, const char *interface, uint32_t version) {
          if (std::strcmp(interface, wl_seat_interface.name) || version < 5) return;
          auto &self = *static_cast<WaylandTitleBar *>(data);
          auto &s = self.seats_[name];
          s.owner = &self;
          s.seat = static_cast<wl_seat *>(wl_registry_bind(registry, name, &wl_seat_interface, 5));
          wl_seat_add_listener(s.seat, &seat_events, &s);
        },
        .global_remove = [](void *data, wl_registry *, uint32_t name) { static_cast<WaylandTitleBar *>(data)->seats_.erase(name); },
    };

    props_ = SDL_GetWindowProperties(window);
    auto *display = static_cast<wl_display *>(SDL_GetPointerProperty(props_, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
    surface_ = static_cast<wl_surface *>(SDL_GetPointerProperty(props_, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
    if (!display || !surface_) return;
    should_move_ = std::move(should_move);
    registry_ = wl_display_get_registry(display);
    wl_registry_add_listener(registry_, &registry_events, this);
  }

  void close() {
    seats_.clear();
    if (registry_) wl_registry_destroy(registry_);
    registry_ = nullptr;
  }
};

} // namespace qui
