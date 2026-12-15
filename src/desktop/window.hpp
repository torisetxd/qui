#pragma once
#include "canvas.hpp"
#include <filesystem>

struct xkb_state;
struct xkb_compose_state;

namespace qui::desktop {

enum class Cursor { Arrow, Text, Hand, Grab, Horizontal, Vertical, Diagonal };
enum class KeyState { Released, Pressed, Repeated };

struct Events {
  std::function<void()> close, leave, modifiers;
  std::function<void(int, int, bool)> configure;
  std::function<void(bool)> focus;
  std::function<void(uint32_t, KeyState)> key;
  std::function<void(double, double)> enter, motion;
  std::function<void(uint32_t, uint32_t, bool)> button;
  std::function<void(double, bool, int)> vertical, horizontal;
  std::function<void(const std::filesystem::path &)> drop;
  std::function<void(std::string, bool)> paste;
  std::function<void(std::string)> warning;
};

class Window {
public:
  Window();
  explicit Window(ColorFallbackPolicy color_fallback_policy);
  ~Window();
  Window(const Window &) = delete;
  Window &operator=(const Window &) = delete;
  Canvas canvas;
  Events events;
  bool open(const char *title, const char *app_id, int width, int height,
            float radius = 0, bool opaque = true);
  bool poll(bool &dirty);
  bool configured() const;
  bool present();
  const char *error() const;
  void move();
  void resize_bottom_right();
  void minimize();
  void toggle_maximized();
  void opaque(bool value);
  void cursor(Cursor shape);
  void clipboard(std::string text);
  bool request_paste();
  void drag(const std::filesystem::path &file);
  bool dragging() const;
  xkb_state *keyboard() const;
  xkb_compose_state *compose() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace qui::desktop
