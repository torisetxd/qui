//go:build cgo

#include "canvas.hpp"

#include "canvas_boundary.hpp"

#include <algorithm>
#include <utility>

namespace qui::canvas {

void TextInput::set_text(std::string text) {
  text_ = std::move(text);
  cursor_ = text_.size();
  anchor_ = cursor_;
}

void TextInput::clear() {
  text_.clear();
  cursor_ = 0;
  anchor_ = 0;
}

void TextInput::set_cursor(size_t byte, bool extend_selection) {
  move_cursor(byte, extend_selection);
}

void TextInput::move_cursor(size_t byte, bool extend_selection) {
  cursor_ = std::min(byte, text_.size());
  while (cursor_ > 0 && cursor_ < text_.size() &&
         (static_cast<unsigned char>(text_[cursor_]) & 0xc0u) == 0x80u)
    --cursor_;
  if (!extend_selection)
    anchor_ = cursor_;
}

void TextInput::replace_selection(std::string_view replacement) {
  const size_t start = std::min(cursor_, anchor_);
  const size_t end = std::max(cursor_, anchor_);
  text_.replace(start, end - start, replacement);
  cursor_ = start + replacement.size();
  anchor_ = cursor_;
}

void TextInput::erase_backward(bool by_word) {
  if (has_selection()) {
    replace_selection({});
    return;
  }
  const size_t start =
      by_word ? text_boundary::previous_word_boundary(text_, cursor_)
              : text_boundary::previous_codepoint(text_, cursor_);
  text_.erase(start, cursor_ - start);
  cursor_ = start;
  anchor_ = cursor_;
}

void TextInput::erase_forward(bool by_word) {
  if (has_selection()) {
    replace_selection({});
    return;
  }
  const size_t end = by_word ? text_boundary::next_word_boundary(text_, cursor_)
                             : text_boundary::next_codepoint(text_, cursor_);
  text_.erase(cursor_, end - cursor_);
  anchor_ = cursor_;
}

bool TextInput::handle(const KeyEvent &event) {
  if (!event.pressed)
    return false;

  if (event.key == Key::SelectAll) {
    anchor_ = 0;
    cursor_ = text_.size();
    return true;
  }

  switch (event.key) {
  case Key::Left: {
    if (!event.shift && has_selection()) {
      move_cursor(std::min(cursor_, anchor_), false);
      return true;
    }
    const size_t target =
        event.control
            ? text_boundary::previous_word_boundary(text_, cursor_)
            : text_boundary::previous_codepoint(text_, cursor_);
    move_cursor(target, event.shift);
    return true;
  }
  case Key::Right: {
    if (!event.shift && has_selection()) {
      move_cursor(std::max(cursor_, anchor_), false);
      return true;
    }
    const size_t target =
        event.control ? text_boundary::next_word_boundary(text_, cursor_)
                      : text_boundary::next_codepoint(text_, cursor_);
    move_cursor(target, event.shift);
    return true;
  }
  case Key::Home:
    move_cursor(0, event.shift);
    return true;
  case Key::End:
    move_cursor(text_.size(), event.shift);
    return true;
  case Key::Backspace:
    erase_backward(event.control);
    return true;
  case Key::Delete:
    erase_forward(event.control);
    return true;
  case Key::Enter:
  case Key::Escape:
  case Key::Up:
  case Key::Down:
  case Key::Tab:
  case Key::SelectAll:
    return true;
  case Key::Unknown:
    break;
  }

  if (event.control || event.alt || event.text.empty())
    return false;
  if (event.text.size() == 1 &&
      (static_cast<unsigned char>(event.text[0]) < 0x20 || event.text[0] == 0x7f))
    return false;
  replace_selection(event.text);
  return true;
}

uint32_t pack_color(Color color) {
  const auto byte = [](float c) { return static_cast<uint32_t>(std::lround(std::clamp(c, 0.f, 1.f) * 255.f)); };
  return byte(color.r) | (byte(color.g) << 8) | (byte(color.b) << 16) | (byte(color.a) << 24);
}

} // namespace qui::canvas

namespace qui {
using namespace canvas;

Canvas::Canvas() : Canvas(ColorFallbackPolicy::Enlarged) {}

Canvas::Canvas(ColorFallbackPolicy color_fallback_policy)
    : engine_(color_fallback_policy) { engine_.transparent = true; }

void Canvas::begin_frame(int width, int height, double x, double y) {
  pointer(x, y);
  engine_.begin_tree();
  engine_.layout(width, height, 1);
  engine_.paint();
  clips_.assign(1, {0, 0, width, height});
  text_inputs_.clear();
}

Id Canvas::hit(double x, double y) const { return pick(x, y, 0); }

Id Canvas::pick(double x, double y, uint32_t group, PickOrder order,
                bool inputs_only) const {
  const size_t count = engine_.hits.size();
  for (size_t i = 0; i < count; ++i) {
    const auto &h = engine_.hits[order == PickOrder::First ? i : count - 1 - i];
    if (group && (h.id >> 32) != group) continue;
    if (inputs_only && !text_inputs_.contains(h.id)) continue;
    if (x >= h.cx0 && x < h.cx1 && y >= h.cy0 && y < h.cy1 &&
        x >= h.x && x < h.x + h.w && y >= h.y && y < h.y + h.h) return h.id;
  }
  return no_id;
}

void Canvas::pointer(double x, double y) {
  pointer_x_ = x;
  pointer_y_ = y;
  engine_.ui.hovered = hit(x, y);
}

Response Canvas::target(Id id, RectI bounds) {
  Node &node = engine_.nodes.emplace_back();
  node.id = id;
  node.kind = wire::KindBox;
  node.parent = 0;
  node.hit = 1;
  node.x = static_cast<float>(bounds.x);
  node.y = static_cast<float>(bounds.y);
  node.w = static_cast<float>(bounds.width);
  node.h = static_cast<float>(bounds.height);
  engine_.paint_node(static_cast<int>(engine_.nodes.size()) - 1, 1, clips_.back());
  return {engine_.ui.hovered == id, engine_.ui.pressed == id, is_focused(id)};
}

void Canvas::push_clip(RectI r) {
  clips_.push_back(intersect(clips_.back(), {r.x, r.y, r.width, r.height}));
}

void Canvas::pop_clip() {
  if (clips_.size() > 1) clips_.pop_back();
}

void Canvas::rect(RectF r, Color color, float radius, float stroke) {
  if (r.width <= 0 || r.height <= 0 || clips_.back().empty()) return;
  engine_.add_rect(r.x, r.y, r.width, r.height, __builtin_bswap32(pack_color(color)), radius, stroke, clips_.back());
}

void Canvas::glyph(RectF r, float u0, float v0, float u1, float v1, Color color, uint32_t page, bool color_bitmap) {
  if (r.width <= 0 || r.height <= 0 || clips_.back().empty()) return;
  engine_.add_instance({r.x, r.y, r.width, r.height, u0, v0, u1, v1, pack_color(color),
                        InstGlyph | (color_bitmap ? InstColorGlyph : 0u)}, static_cast<int>(page), clips_.back());
}

void Canvas::text(const ShapedLine &line, float origin_x, float baseline_y) {
  if (clips_.back().empty()) return;
  for (const ShapedGlyph &shaped : line.glyphs) {
    const CachedGlyph *glyph = engine_.fonts.get_glyph(shaped.font, shaped.glyph_id);
    if (!glyph || !glyph->has_bitmap)
      continue;
    // These are hinted bitmap glyphs sampled one atlas texel per framebuffer
    // pixel. Keep their final quads on that same pixel grid regardless of
    // fractional centering, scrolling, kerning, or caller-provided baselines.
    const float x = std::round(origin_x + shaped.x + shaped.x_offset) +
                    glyph->bitmap_left;
    const float y = std::round(baseline_y - shaped.y - shaped.y_offset) -
                    glyph->bitmap_top;
    engine_.add_instance({x, y, static_cast<float>(glyph->bitmap_width), static_cast<float>(glyph->bitmap_height),
                          glyph->u0, glyph->v0, glyph->u1, glyph->v1, shaped.packed_rgba,
                          InstGlyph | (glyph->color_bitmap ? InstColorGlyph : 0u)},
                         static_cast<int>(glyph->atlas_page), clips_.back());
  }
}

bool Canvas::pointer_in(RectI bounds) const {
  return pointer_x_ >= bounds.x && pointer_y_ >= bounds.y &&
         pointer_x_ < bounds.x + bounds.width &&
         pointer_y_ < bounds.y + bounds.height;
}

bool Canvas::pointer_over_text_input() const {
  return pick(pointer_x_, pointer_y_, 0, PickOrder::Last, true) != no_id;
}

void Canvas::text_input(Id id, RectI bounds, TextInput &state,
                         TextInputCallbacks callbacks) {
  target(id, bounds);
  text_inputs_.insert_or_assign(
      id, TextInputBinding{bounds, &state, std::move(callbacks)});
}

void Canvas::pointer_pressed() {
  const auto id = pick(pointer_x_, pointer_y_, 0, PickOrder::Last, true);
  const auto it = text_inputs_.find(id);
  if (it == text_inputs_.end()) return clear_focus();
  auto &input = it->second;
  focus(id);
  if (input.callbacks.cursor_at)
    input.state->set_cursor(input.callbacks.cursor_at(static_cast<float>(pointer_x_ - input.bounds.x)));
}

bool Canvas::handle_key(const KeyEvent &event) {
  const auto found = text_inputs_.find(focused());
  if (found == text_inputs_.end() || !found->second.state) {
    clear_focus();
    return false;
  }

  TextInputBinding &binding = found->second;
  if (event.key == Key::Enter && binding.callbacks.submitted) {
    binding.callbacks.submitted();
    return true;
  }
  if (event.key == Key::Escape && binding.callbacks.cancelled) {
    binding.callbacks.cancelled();
    return true;
  }
  if ((event.key == Key::Up || event.key == Key::Down) &&
      binding.callbacks.navigate) {
    binding.callbacks.navigate(event.key == Key::Up ? -1 : 1);
    return true;
  }

  const std::string before = binding.state->text();
  const bool handled = binding.state->handle(event);
  if (handled && binding.state->text() != before && binding.callbacks.changed)
    binding.callbacks.changed();
  return handled;
}

bool Canvas::insert_text(Id id, std::string_view text) {
  const auto found = text_inputs_.find(id);
  if (found == text_inputs_.end() || !found->second.state)
    return false;

  TextInputBinding &binding = found->second;
  const std::string before = binding.state->text();
  binding.state->insert_text(text);
  if (binding.state->text() != before && binding.callbacks.changed)
    binding.callbacks.changed();
  return true;
}

} // namespace qui
