#pragma once

#include "engine.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace qui::canvas {

struct Color {
  float r;
  float g;
  float b;
  float a;
};

struct RectF {
  float x;
  float y;
  float width;
  float height;
};

struct RectI {
  int32_t x;
  int32_t y;
  int32_t width;
  int32_t height;
};

uint32_t pack_color(Color color);

using Id = uint64_t;
constexpr Id no_id = 0;

enum class Key {
  Unknown,
  Left,
  Right,
  Up,
  Down,
  Home,
  End,
  Backspace,
  Delete,
  Enter,
  Escape,
  Tab,
  SelectAll,
};

struct KeyEvent {
  Key key = Key::Unknown;
  std::string_view text;
  bool control = false;
  bool shift = false;
  bool alt = false;
  bool pressed = true;
};

class TextInput {
 public:
  const std::string &text() const { return text_; }
  std::string &text() { return text_; }
  void set_text(std::string text);
  void clear();
  void insert_text(std::string_view text) { replace_selection(text); }

  size_t cursor() const { return cursor_; }
  size_t anchor() const { return anchor_; }
  bool has_selection() const { return cursor_ != anchor_; }
  void set_cursor(size_t byte, bool extend_selection = false);

  // Returns true when the event belongs to a single-line text editor.
  bool handle(const KeyEvent &event);

 private:
  std::string text_;
  size_t cursor_ = 0;
  size_t anchor_ = 0;

  void replace_selection(std::string_view replacement);
  void erase_backward(bool by_word);
  void erase_forward(bool by_word);
  void move_cursor(size_t byte, bool extend_selection);
};

struct TextInputCallbacks {
  std::function<void()> changed;
  std::function<void()> submitted;
  std::function<void()> cancelled;
  std::function<void(int)> navigate;
  std::function<size_t(float)> cursor_at;
};

struct ContextMenuItem {
  std::string label;
  std::function<void()> action;
  bool enabled = true;
  bool is_separator = false;
  // Key chord hint drawn right-aligned, e.g. "Shift+F12".
  std::string shortcut = {};
};

struct ContextMenuLayout {
  RectF bounds{};
  std::vector<RectF> item_bounds;
};

class ContextMenu {
 public:
  void open(float x, float y, std::vector<ContextMenuItem> items) {
    x_ = x;
    y_ = y;
    items_ = std::move(items);
    is_open_ = true;
    hovered_index_ = -1;
  }

  void close() {
    is_open_ = false;
    items_.clear();
    hovered_index_ = -1;
    layout_ = {};
  }

  bool is_open() const { return is_open_; }
  float x() const { return x_; }
  float y() const { return y_; }
  const std::vector<ContextMenuItem> &items() const { return items_; }
  std::vector<ContextMenuItem> &items() { return items_; }

  int hovered_index() const { return hovered_index_; }
  void set_hovered_index(int index) { hovered_index_ = index; }

  const ContextMenuLayout &layout() const { return layout_; }
  void set_layout(ContextMenuLayout layout) { layout_ = std::move(layout); }

  void navigate(int direction) {
    if (items_.empty()) return;
    int count = static_cast<int>(items_.size());
    int curr = hovered_index_;
    for (int i = 0; i < count; ++i) {
      curr = (curr + direction + count) % count;
      if (items_[curr].enabled && !items_[curr].is_separator) {
        hovered_index_ = curr;
        return;
      }
    }
  }

  bool trigger_hovered() {
    if (hovered_index_ >= 0 &&
        static_cast<size_t>(hovered_index_) < items_.size()) {
      const auto &item = items_[hovered_index_];
      if (item.enabled && !item.is_separator && item.action) {
        auto act = item.action;
        close();
        act();
        return true;
      }
    }
    return false;
  }

 private:
  bool is_open_ = false;
  float x_ = 0.0f;
  float y_ = 0.0f;
  std::vector<ContextMenuItem> items_;
  int hovered_index_ = -1;
  ContextMenuLayout layout_;
};

enum class PopupKind {
  InputPrompt,
  Confirmation,
};

class PopupManager {
 public:
  void open_prompt(std::string title, std::string placeholder, std::string initial_value,
                   std::string confirm_label,
                   std::function<void(const std::string &value)> on_submit) {
    kind_ = PopupKind::InputPrompt;
    title_ = std::move(title);
    message_.clear();
    placeholder_ = std::move(placeholder);
    input_.set_text(std::move(initial_value));
    confirm_label_ = std::move(confirm_label);
    cancel_label_ = "Cancel";
    is_danger_ = false;
    on_submit_ = std::move(on_submit);
    on_confirm_ = nullptr;
    on_cancel_ = nullptr;
    is_open_ = true;
  }

  void open_confirm(std::string title, std::string message,
                    std::string confirm_label, bool is_danger,
                    std::function<void()> on_confirm) {
    kind_ = PopupKind::Confirmation;
    title_ = std::move(title);
    message_ = std::move(message);
    confirm_label_ = std::move(confirm_label);
    cancel_label_ = "Cancel";
    is_danger_ = is_danger;
    on_submit_ = nullptr;
    on_confirm_ = std::move(on_confirm);
    on_cancel_ = nullptr;
    input_.clear();
    is_open_ = true;
  }

  void close() {
    is_open_ = false;
    input_.clear();
    on_submit_ = nullptr;
    on_confirm_ = nullptr;
    on_cancel_ = nullptr;
  }

  bool is_open() const { return is_open_; }
  PopupKind kind() const { return kind_; }
  const std::string &title() const { return title_; }
  const std::string &message() const { return message_; }
  const std::string &placeholder() const { return placeholder_; }
  const std::string &confirm_label() const { return confirm_label_; }
  const std::string &cancel_label() const { return cancel_label_; }
  bool is_danger() const { return is_danger_; }

  TextInput &input() { return input_; }
  const TextInput &input() const { return input_; }

  void submit() {
    if (!is_open_) return;
    if (kind_ == PopupKind::InputPrompt && on_submit_) {
      auto cb = std::move(on_submit_);
      std::string val = input_.text();
      close();
      cb(val);
    } else if (kind_ == PopupKind::Confirmation && on_confirm_) {
      auto cb = std::move(on_confirm_);
      close();
      cb();
    } else {
      close();
    }
  }

  void cancel() {
    if (!is_open_) return;
    if (on_cancel_) {
      auto cb = std::move(on_cancel_);
      close();
      cb();
    } else {
      close();
    }
  }

 private:
  bool is_open_ = false;
  PopupKind kind_ = PopupKind::InputPrompt;
  std::string title_;
  std::string message_;
  std::string placeholder_;
  std::string confirm_label_ = "OK";
  std::string cancel_label_ = "Cancel";
  bool is_danger_ = false;
  TextInput input_;
  std::function<void(const std::string &)> on_submit_;
  std::function<void()> on_confirm_;
  std::function<void()> on_cancel_;
};

struct Response {
  bool hovered = false;
  bool pressed = false;
  bool focused = false;
};

} // namespace qui::canvas

namespace qui {

class Canvas {
 public:
  Canvas();
  explicit Canvas(ColorFallbackPolicy color_fallback_policy);
  void begin_frame(int width, int height, double x = 0, double y = 0);
  void pointer(double x, double y);
  canvas::Id hit(double x, double y) const;
  bool pointer_in(canvas::RectI bounds) const;
  canvas::Response target(canvas::Id id, canvas::RectI bounds);
  template<class Paint>
  canvas::Response widget(canvas::Id id, canvas::RectI bounds, Paint &&paint) {
    const auto response = target(id, bounds);
    push_clip(bounds);
    paint(*this, response);
    pop_clip();
    return response;
  }
  enum class PickOrder { Last, First };

  template<class T> class Targets {
   public:
    explicit Targets(Canvas &canvas, PickOrder order = PickOrder::Last)
        : canvas_(canvas), group_(++canvas.next_group_), order_(order) {}
    Targets(const Targets &) = delete;
    Targets &operator=(const Targets &) = delete;

    canvas::Response add(canvas::RectI bounds, T action) {
      if (frame_ != canvas_.engine_.frame_number) {
        actions_.clear();
        frame_ = canvas_.engine_.frame_number;
      }
      actions_.push_back(std::move(action));
      return canvas_.target((uint64_t(group_) << 32) | actions_.size(), bounds);
    }

    const T *pointed() const {
      if (frame_ != canvas_.engine_.frame_number) return nullptr;
      const auto index = static_cast<uint32_t>(canvas_.pick(
          canvas_.pointer_x_, canvas_.pointer_y_, group_, order_));
      return index && index <= actions_.size() ? &actions_[index - 1] : nullptr;
    }

   private:
    Canvas &canvas_;
    uint32_t group_;
    PickOrder order_;
    uint64_t frame_ = 0;
    std::vector<T> actions_;
  };

  void press() { engine_.ui.pressed = engine_.ui.hovered; }
  void release() { engine_.ui.pressed = 0; }
  void push_clip(canvas::RectI clip);
  void pop_clip();
  void rect(canvas::RectF bounds, canvas::Color color, float radius = 0, float stroke = 0);
  void glyph(canvas::RectF bounds, float u0, float v0, float u1, float v1,
             canvas::Color color, uint32_t page, bool color_bitmap = false);
  void text(const ShapedLine &line, float x, float baseline);
  FontManager &fonts() { return engine_.fonts; }
  TextShaper &shaper() { return engine_.shaper; }
  const FrameData &frame() const { return engine_.frame; }
  const auto &hits() const { return engine_.hits; }
  bool pointer_over_text_input() const;
  void text_input(canvas::Id id, canvas::RectI bounds, canvas::TextInput &state,
                  canvas::TextInputCallbacks callbacks = {});
  void pointer_pressed();
  bool handle_key(const canvas::KeyEvent &event);
  bool insert_text(canvas::Id id, std::string_view text);
  void focus(canvas::Id id) { engine_.ui.focused = id; }
  void clear_focus() { focus(0); }
  bool is_focused(canvas::Id id) const { return focused() == id; }
  canvas::Id focused() const { return engine_.ui.focused; }

 private:
  struct TextInputBinding {
    canvas::RectI bounds{};
    canvas::TextInput *state = nullptr;
    canvas::TextInputCallbacks callbacks;
  };
  canvas::Id pick(double x, double y, uint32_t group,
                  PickOrder order = PickOrder::Last, bool inputs_only = false) const;
  uint32_t next_group_ = 0x80000000u;
  Engine engine_;
  std::vector<IRect> clips_;
  double pointer_x_ = 0, pointer_y_ = 0;
  std::unordered_map<canvas::Id, TextInputBinding> text_inputs_;
};

} // namespace qui
