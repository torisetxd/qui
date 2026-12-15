// go:build linux && !android && cgo

#include "window.hpp"
#include "blur-client-protocol.h"
#include "ext-background-effect-v1-client-protocol.h"
#include "vulkan_renderer.hpp"
#include "xdg-shell-client-protocol.h"
#include <algorithm>
#include <chrono>
#include <clocale>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <utility>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

namespace qui::desktop {

struct Window::Impl {
  Window &owner;
  explicit Impl(Window &window) : owner(window) {}
  VulkanRenderer renderer;
  std::string error;
  bool configured = false, maximized = false, opaque = true;
  bool redraw_requested = true, blur_applied = false,
       opaque_surface_applied = false;
  int width = 0, height = 0;
  float radius = 0;
  float window_corner_radius() const { return maximized ? 0 : radius; }
  void warn(std::string message) {
    if (owner.events.warning)
      owner.events.warning(std::move(message));
  }
  void handle_key(uint32_t key, uint32_t state) {
    if (owner.events.key)
      owner.events.key(key, static_cast<KeyState>(state));
  }
  void apply_vertical_scroll(double v, bool discrete, int units) {
    if (owner.events.vertical)
      owner.events.vertical(v, discrete, units);
  }
  void apply_horizontal_scroll(double v, bool discrete, int units) {
    if (owner.events.horizontal)
      owner.events.horizontal(v, discrete, units);
  }
  struct ClipboardWrite {
    int fd = -1;
    std::string text;
    size_t offset = 0;
  };
  wl_display *display = nullptr;
  wl_registry *registry = nullptr;
  wl_compositor *compositor = nullptr;
  wl_shm *shm = nullptr;
  wl_seat *seat = nullptr;
  uint32_t seat_version = 0;
  wl_pointer *pointer = nullptr;
  wl_keyboard *keyboard = nullptr;
  wl_data_device_manager *data_manager = nullptr;
  uint32_t data_manager_version = 0;
  wl_data_device *data_device = nullptr;
  wl_data_source *data_source = nullptr;
  wl_data_offer *data_offer = nullptr;
  std::string clipboard_text;
  std::vector<ClipboardWrite> clipboard_writes;
  int paste_fd = -1;
  std::string paste_text;
  bool paste_too_large = false;
  struct Offer {
    std::vector<std::string> mimes;
    uint32_t action = WL_DATA_DEVICE_MANAGER_DND_ACTION_NONE;
  };
  std::unordered_map<wl_data_offer *, Offer> offers;
  wl_data_source *dnd_source = nullptr;
  bool is_dragging_file = false;
  std::filesystem::path dnd_file_path;
  wl_data_offer *receiving_drop = nullptr;
  wl_data_offer *dnd_offer = nullptr;
  int drop_fd = -1;
  std::string drop_uri_list;
  bool drop_too_large = false;
  uint32_t last_input_serial = 0;
  xkb_context *xkb_ctx = nullptr;
  xkb_keymap *xkb_keymap_obj = nullptr;
  xkb_state *xkb_state_obj = nullptr;
  xkb_compose_table *compose_table = nullptr;
  xkb_compose_state *compose_state = nullptr;
  wl_cursor_theme *cursor_theme = nullptr;
  wl_cursor *cursor_arrow = nullptr;
  wl_cursor *cursor_text = nullptr;
  wl_cursor *cursor_hand = nullptr;
  wl_cursor *cursor_grab = nullptr;
  wl_cursor *cursor_resize_horizontal = nullptr;
  wl_cursor *cursor_resize_vertical = nullptr;
  wl_cursor *cursor_resize_bottom_right = nullptr;
  wl_surface *cursor_surface = nullptr;
  const wl_cursor *active_cursor = nullptr;
  uint32_t pointer_enter_serial = 0;
  xdg_wm_base *wm_base = nullptr;
  org_kde_kwin_blur_manager *kde_blur_manager = nullptr;
  ext_background_effect_manager_v1 *bg_effect_manager = nullptr;

  wl_surface *surface = nullptr;
  xdg_surface *xdg_surf = nullptr;
  xdg_toplevel *toplevel = nullptr;
  org_kde_kwin_blur *kde_blur = nullptr;
  ext_background_effect_surface_v1 *bg_effect = nullptr;
  uint32_t repeat_key = 0;
  int32_t repeat_rate = 25;
  int32_t repeat_delay_ms = 600;
  std::chrono::steady_clock::time_point repeat_next{};
  double pending_vertical_axis = 0.0;
  int32_t pending_vertical_value120 = 0;
  bool has_pending_value120 = false;
  double pending_horizontal_axis = 0.0;
  int32_t pending_horizontal_value120 = 0;
  bool has_pending_horizontal_value120 = false;
  static constexpr size_t kMaxClipboardBytes = 8u * 1024u * 1024u;
  static void data_source_target(void *, wl_data_source *, const char *) {}
  static void data_source_send(void *ctx, wl_data_source *, const char *mime,
                               int32_t fd) {
    auto &self = *static_cast<Impl *>(ctx);
    const std::string_view requested =
        mime ? std::string_view(mime) : std::string_view();
    if (requested.find("text/plain") != 0 && requested != "UTF8_STRING") {
      ::close(fd);
      return;
    }
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
      ::close(fd);
      return;
    }
    self.clipboard_writes.push_back({fd, self.clipboard_text, 0});
  }
  static void data_source_cancelled(void *ctx, wl_data_source *source) {
    auto &self = *static_cast<Impl *>(ctx);
    if (self.data_source == source) {
      wl_data_source_destroy(source);
      self.data_source = nullptr;
    }
  }
  inline static const wl_data_source_listener g_data_source_listener = {
      .target = data_source_target,
      .send = data_source_send,
      .cancelled = data_source_cancelled};
  void discard_offer(wl_data_offer *&offer) {
    if (!offer)
      return;
    offers.erase(offer);
    wl_data_offer_destroy(std::exchange(offer, nullptr));
  }

  static void data_offer_mime(void *ctx, wl_data_offer *offer,
                              const char *mime) {
    auto &self = *static_cast<Impl *>(ctx);
    if (mime)
      self.offers.at(offer).mimes.emplace_back(mime);
  }
  static void data_offer_source_actions(void *, wl_data_offer *, uint32_t) {}
  static void data_offer_action(void *ctx, wl_data_offer *offer,
                                uint32_t action) {
    auto &self = *static_cast<Impl *>(ctx);
    self.offers.at(offer).action = action;
  }
  inline static const wl_data_offer_listener g_data_offer_listener = {
      .offer = data_offer_mime,
      .source_actions = data_offer_source_actions,
      .action = data_offer_action};

  static void data_device_offer(void *ctx, wl_data_device *,
                                wl_data_offer *offer) {
    auto &self = *static_cast<Impl *>(ctx);
    self.offers.try_emplace(offer);
    wl_data_offer_add_listener(offer, &g_data_offer_listener, ctx);
  }
  static void data_device_enter(void *ctx, wl_data_device *, uint32_t serial,
                                wl_surface *, wl_fixed_t, wl_fixed_t,
                                wl_data_offer *offer) {
    auto &self = *static_cast<Impl *>(ctx);
    if (!offer)
      return;
    const auto &mimes = self.offers.at(offer).mimes;
    if (self.drop_fd != -1 || !self.owner.events.drop ||
        std::find(mimes.begin(), mimes.end(), "text/uri-list") == mimes.end()) {
      wl_data_offer_accept(offer, serial, nullptr);
      self.discard_offer(offer);
      return;
    }
    self.dnd_offer = offer;
    wl_data_offer_accept(offer, serial, "text/uri-list");
    if (self.data_manager_version >= 3)
      wl_data_offer_set_actions(offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY,
                                WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
  }
  static void data_device_leave(void *ctx, wl_data_device *) {
    auto &self = *static_cast<Impl *>(ctx);
    self.discard_offer(self.dnd_offer);
  }
  static void data_device_motion(void *, wl_data_device *, uint32_t, wl_fixed_t,
                                 wl_fixed_t) {}
  static void data_device_drop(void *ctx, wl_data_device *) {
    auto &self = *static_cast<Impl *>(ctx);
    if (self.dnd_offer)
      self.begin_file_drop_receive();
  }
  static void data_device_selection(void *ctx, wl_data_device *,
                                    wl_data_offer *offer) {
    auto &self = *static_cast<Impl *>(ctx);
    if (self.data_offer != offer)
      self.discard_offer(self.data_offer);
    self.data_offer = offer;
  }
  inline static const wl_data_device_listener g_data_device_listener = {
      .data_offer = data_device_offer,
      .enter = data_device_enter,
      .leave = data_device_leave,
      .motion = data_device_motion,
      .drop = data_device_drop,
      .selection = data_device_selection};

  static constexpr size_t kMaxDropBytes = 16u * 1024u * 1024u;

  int hex_digit(char c) {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
      return c - 'A' + 10;
    return -1;
  }

  std::filesystem::path uri_to_path(std::string_view uri) {
    std::string value(uri);
    while (!value.empty() && (value.back() == '\r' || value.back() == '\n'))
      value.pop_back();
    if (value.rfind("file://", 0) == 0)
      value.erase(0, 7);
    else if (value.empty() || value.find('/') != 0)
      return {};
    if (value.rfind("localhost/", 0) == 0)
      value.erase(0, 9);
    else if (value == "localhost")
      value.clear();
    std::string decoded;
    decoded.reserve(value.size());
    for (size_t i = 0; i < value.size(); ++i) {
      if (value[i] == '%' && i + 2 < value.size()) {
        const int high = hex_digit(value[i + 1]);
        const int low = hex_digit(value[i + 2]);
        if (high >= 0 && low >= 0) {
          decoded.push_back(static_cast<char>((high << 4) | low));
          i += 2;
          continue;
        }
      }
      decoded.push_back(value[i]);
    }
    return std::filesystem::path(decoded);
  }

  void begin_file_drop_receive() {
    if (!dnd_offer || drop_fd != -1)
      return;
    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0)
      return;
    const int flags = fcntl(pipe_fds[0], F_GETFL, 0);
    if (flags == -1 || fcntl(pipe_fds[0], F_SETFL, flags | O_NONBLOCK) == -1) {
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      return;
    }
    receiving_drop = std::exchange(dnd_offer, nullptr);
    wl_data_offer_receive(receiving_drop, "text/uri-list", pipe_fds[1]);
    ::close(pipe_fds[1]);
    drop_fd = pipe_fds[0];
    drop_uri_list.clear();
    drop_too_large = false;
  }

  void finish_drop() {
    if (drop_fd != -1) {
      ::close(drop_fd);
      drop_fd = -1;
    }
    size_t opened = 0;
    if (drop_too_large) {
      warn("drop content is too large to open");
    } else {
      const std::string &uri_list = drop_uri_list;
      size_t start = 0;
      while (start < uri_list.size()) {
        size_t end = uri_list.find_first_of("\r\n", start);
        if (end == std::string::npos)
          end = uri_list.size();
        if (end > start) {
          const std::filesystem::path path = uri_to_path(
              std::string_view(uri_list).substr(start, end - start));
          if (!path.empty()) {
            if (owner.events.drop)
              owner.events.drop(path);
            ++opened;
          }
        }
        start = end + 1;
      }
    }
    if (!drop_too_large && opened == 0 && !drop_uri_list.empty())
      warn("No files found in the dropped content");
    drop_uri_list.clear();
    drop_too_large = false;
    if (data_manager_version >= 3 && opened &&
        offers.at(receiving_drop).action ==
            WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY)
      wl_data_offer_finish(receiving_drop);
    discard_offer(receiving_drop);
    redraw_requested = true;
  }

  void process_drop_read() {
    if (drop_fd == -1)
      return;
    char buffer[16 * 1024];
    for (;;) {
      const ssize_t count = ::read(drop_fd, buffer, sizeof(buffer));
      if (count > 0) {
        const size_t bytes = static_cast<size_t>(count);
        if (drop_uri_list.size() + bytes <= kMaxDropBytes)
          drop_uri_list.append(buffer, bytes);
        else
          drop_too_large = true;
        continue;
      }
      if (count == 0) {
        finish_drop();
        return;
      }
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;
      finish_drop();
      return;
    }
  }

  std::string path_to_file_uri(const std::filesystem::path &path) {
    const std::string abs_path = std::filesystem::absolute(path).string();
    std::string uri = "file://";
    for (const unsigned char c : abs_path) {
      if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' ||
          c == '~') {
        uri += static_cast<char>(c);
      } else {
        char hex[4];
        std::snprintf(hex, sizeof(hex), "%%%02X", static_cast<unsigned int>(c));
        uri += hex;
      }
    }
    return uri;
  }

  static void dnd_data_source_target(void *, wl_data_source *, const char *) {}

  static void dnd_data_source_send(void *ctx, wl_data_source *,
                                   const char *mime, int32_t fd) {
    auto &self = *static_cast<Impl *>(ctx);
    if (!mime || self.dnd_file_path.empty()) {
      ::close(fd);
      return;
    }
    const std::string_view requested(mime);
    std::string payload;
    if (requested == "text/uri-list") {
      payload = self.path_to_file_uri(self.dnd_file_path) + "\r\n";
    } else if (requested == "x-special/gnome-copied-files") {
      payload = "copy\n" + self.path_to_file_uri(self.dnd_file_path) + "\r\n";
    } else if (requested.find("text/plain") == 0 ||
               requested == "UTF8_STRING") {
      payload = self.dnd_file_path.string();
    } else {
      ::close(fd);
      return;
    }
    const int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1) {
      ::close(fd);
      return;
    }
    self.clipboard_writes.push_back({fd, std::move(payload), 0});
  }

  static void dnd_data_source_cancelled(void *ctx, wl_data_source *source) {
    auto &self = *static_cast<Impl *>(ctx);
    if (self.dnd_source == source) {
      wl_data_source_destroy(source);
      self.dnd_source = nullptr;
      self.is_dragging_file = false;
      self.dnd_file_path.clear();
    }
  }

  static void dnd_data_source_dnd_drop_performed(void *, wl_data_source *) {}

  static void dnd_data_source_dnd_finished(void *ctx, wl_data_source *source) {
    auto &self = *static_cast<Impl *>(ctx);
    if (self.dnd_source == source) {
      wl_data_source_destroy(source);
      self.dnd_source = nullptr;
      self.is_dragging_file = false;
      self.dnd_file_path.clear();
    }
  }

  static void dnd_data_source_action(void *, wl_data_source *, uint32_t) {}

  inline static const wl_data_source_listener g_dnd_data_source_listener = {
      .target = dnd_data_source_target,
      .send = dnd_data_source_send,
      .cancelled = dnd_data_source_cancelled,
      .dnd_drop_performed = dnd_data_source_dnd_drop_performed,
      .dnd_finished = dnd_data_source_dnd_finished,
      .action = dnd_data_source_action};

  void start_file_drag(const std::filesystem::path &file) {
    if (!data_device || !data_manager || file.empty() ||
        data_manager_version < 3)
      return;
    is_dragging_file = true;
    dnd_file_path = file;

    if (dnd_source) {
      wl_data_source_destroy(dnd_source);
      dnd_source = nullptr;
    }

    dnd_source = wl_data_device_manager_create_data_source(data_manager);
    if (!dnd_source) {
      is_dragging_file = false;
      return;
    }

    wl_data_source_add_listener(dnd_source, &g_dnd_data_source_listener, this);

    wl_data_source_offer(dnd_source, "text/uri-list");
    wl_data_source_offer(dnd_source, "text/plain;charset=utf-8");
    wl_data_source_offer(dnd_source, "text/plain");
    wl_data_source_offer(dnd_source, "UTF8_STRING");
    wl_data_source_offer(dnd_source, "x-special/gnome-copied-files");

    wl_data_source_set_actions(dnd_source,
                               WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY |
                                   WL_DATA_DEVICE_MANAGER_DND_ACTION_MOVE);

    wl_data_device_start_drag(data_device, dnd_source, surface, nullptr,
                              last_input_serial);
  }

  void offer_clipboard_text(std::string text) {
    if (!data_device || !data_manager)
      return;
    clipboard_text = std::move(text);
    if (data_source)
      wl_data_source_destroy(data_source);
    data_source = wl_data_device_manager_create_data_source(data_manager);
    wl_data_source_add_listener(data_source, &g_data_source_listener, this);
    wl_data_source_offer(data_source, "text/plain;charset=utf-8");
    wl_data_source_offer(data_source, "text/plain");
    wl_data_source_offer(data_source, "UTF8_STRING");
    wl_data_device_set_selection(data_device, data_source, last_input_serial);
  }

  bool request_paste() {
    if (!data_offer || paste_fd != -1)
      return false;
    const auto &offered_mimes = offers.at(data_offer).mimes;
    auto mime = std::find(offered_mimes.begin(), offered_mimes.end(),
                          "text/plain;charset=utf-8");
    if (mime == offered_mimes.end())
      mime = std::find_if(offered_mimes.begin(), offered_mimes.end(),
                          [](const std::string &offered) {
                            return offered.find("text/plain") == 0;
                          });
    if (mime == offered_mimes.end())
      mime =
          std::find(offered_mimes.begin(), offered_mimes.end(), "UTF8_STRING");
    if (mime == offered_mimes.end())
      return false;
    int pipe_fds[2];
    if (::pipe(pipe_fds) != 0)
      return false;
    const int flags = fcntl(pipe_fds[0], F_GETFL, 0);
    if (flags == -1 || fcntl(pipe_fds[0], F_SETFL, flags | O_NONBLOCK) == -1) {
      ::close(pipe_fds[0]);
      ::close(pipe_fds[1]);
      return false;
    }
    wl_data_offer_receive(data_offer, mime->c_str(), pipe_fds[1]);
    ::close(pipe_fds[1]);
    paste_fd = pipe_fds[0];
    paste_text.clear();
    paste_too_large = false;
    return true;
  }
  void finish_paste() {
    if (paste_fd != -1) {
      ::close(paste_fd);
      paste_fd = -1;
    }
    if (owner.events.paste)
      owner.events.paste(std::move(paste_text), paste_too_large);
    redraw_requested = true;
  }
  void process_clipboard_io() {
    for (auto it = clipboard_writes.begin(); it != clipboard_writes.end();) {
      bool finished = false;
      while (it->offset < it->text.size()) {
        const ssize_t written = ::write(it->fd, it->text.data() + it->offset,
                                        it->text.size() - it->offset);
        if (written > 0) {
          it->offset += static_cast<size_t>(written);
          continue;
        }
        if (written == -1 && errno == EINTR)
          continue;
        if (written == -1 && (errno == EAGAIN || errno == EWOULDBLOCK))
          break;
        finished = true;
        break;
      }
      if (it->offset == it->text.size())
        finished = true;
      if (finished) {
        ::close(it->fd);
        it = clipboard_writes.erase(it);
      } else {
        ++it;
      }
    }

    if (paste_fd == -1)
      return;
    char buffer[16 * 1024];
    for (;;) {
      const ssize_t count = ::read(paste_fd, buffer, sizeof(buffer));
      if (count > 0) {
        const size_t bytes = static_cast<size_t>(count);
        if (paste_text.size() + bytes <= kMaxClipboardBytes)
          paste_text.append(buffer, bytes);
        else
          paste_too_large = true;
        continue;
      }
      if (count == 0) {
        finish_paste();
        return;
      }
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        return;
      finish_paste();
      return;
    }
  }

  void reset_xkb_keymap(const char *keymap_text, size_t size) {
    if (!xkb_ctx)
      xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    if (!xkb_ctx)
      return;
    if (xkb_state_obj)
      xkb_state_unref(xkb_state_obj);
    if (xkb_keymap_obj)
      xkb_keymap_unref(xkb_keymap_obj);
    (void)size;
    xkb_keymap_obj = xkb_keymap_new_from_string(xkb_ctx, keymap_text,
                                                XKB_KEYMAP_FORMAT_TEXT_V1,
                                                XKB_KEYMAP_COMPILE_NO_FLAGS);
    xkb_state_obj = xkb_keymap_obj ? xkb_state_new(xkb_keymap_obj) : nullptr;
    if (!compose_table) {
      const char *locale = std::setlocale(LC_CTYPE, nullptr);
      if (!locale || !locale[0])
        locale = "C";
      compose_table = xkb_compose_table_new_from_locale(
          xkb_ctx, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    }
    if (compose_state)
      xkb_compose_state_unref(compose_state);
    compose_state =
        compose_table
            ? xkb_compose_state_new(compose_table, XKB_COMPOSE_STATE_NO_FLAGS)
            : nullptr;
  }

  static void keyboard_keymap(void *ctx, wl_keyboard *, uint32_t format,
                              int32_t fd, uint32_t size) {
    auto &self = *static_cast<Impl *>(ctx);
    if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
      void *mapping = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
      if (mapping != MAP_FAILED)
        self.reset_xkb_keymap(static_cast<const char *>(mapping), size);
      if (mapping != MAP_FAILED)
        munmap(mapping, size);
    }
    close(fd);
  }
  static void keyboard_enter(void *ctx, wl_keyboard *, uint32_t, wl_surface *,
                             wl_array *) {
    auto &self = *static_cast<Impl *>(ctx);
    if (self.owner.events.focus)
      self.owner.events.focus(true);
  }
  static void keyboard_leave(void *ctx, wl_keyboard *, uint32_t, wl_surface *) {
    auto &self = *static_cast<Impl *>(ctx);
    self.repeat_key = 0;
    if (self.owner.events.focus)
      self.owner.events.focus(false);
  }
  static void keyboard_key(void *ctx, wl_keyboard *, uint32_t serial, uint32_t,
                           uint32_t key, uint32_t state) {
    auto &self = *static_cast<Impl *>(ctx);
    self.last_input_serial = serial;
    const uint32_t xkb_key = key + 8;
    self.handle_key(xkb_key, state);
    if (state == WL_KEYBOARD_KEY_STATE_PRESSED && self.xkb_keymap_obj &&
        xkb_keymap_key_repeats(self.xkb_keymap_obj, xkb_key)) {
      self.repeat_key = xkb_key;
      const auto now = std::chrono::steady_clock::now();
      self.repeat_next = now + std::chrono::milliseconds(self.repeat_delay_ms);
    } else if (state == WL_KEYBOARD_KEY_STATE_RELEASED &&
               self.repeat_key == xkb_key) {
      self.repeat_key = 0;
    }
  }
  static void keyboard_modifiers(void *ctx, wl_keyboard *, uint32_t,
                                 uint32_t depressed, uint32_t latched,
                                 uint32_t locked, uint32_t group) {
    auto &self = *static_cast<Impl *>(ctx);
    if (self.xkb_state_obj)
      xkb_state_update_mask(self.xkb_state_obj, depressed, latched, locked, 0,
                            0, group);
    // Pressing or releasing Ctrl shows or hides the Ctrl+Click underline.
    if (self.owner.events.modifiers)
      self.owner.events.modifiers();
  }
  static void keyboard_repeat_info(void *ctx, wl_keyboard *, int32_t rate,
                                   int32_t delay) {
    auto &self = *static_cast<Impl *>(ctx);
    self.repeat_rate = std::max(0, rate);
    self.repeat_delay_ms = std::max(0, delay);
    if (self.repeat_rate == 0)
      self.repeat_key = 0;
  }
  inline static const wl_keyboard_listener g_keyboard_listener = {
      .keymap = keyboard_keymap,
      .enter = keyboard_enter,
      .leave = keyboard_leave,
      .key = keyboard_key,
      .modifiers = keyboard_modifiers,
      .repeat_info = keyboard_repeat_info};
  bool process_key_repeat() {
    if (!repeat_key || repeat_rate <= 0)
      return false;
    const auto now = std::chrono::steady_clock::now();
    if (now < repeat_next)
      return false;
    const auto interval = std::chrono::microseconds(1000000 / repeat_rate);
    int repeats = 0;
    bool repeated = false;
    while (repeat_key && now >= repeat_next && repeats++ < 8) {
      handle_key(repeat_key, WL_KEYBOARD_KEY_STATE_REPEATED);
      repeat_next += interval;
      repeated = true;
    }
    if (repeat_key && now >= repeat_next)
      repeat_next = now + interval;
    return repeated;
  }
  void update_cursor(const wl_cursor *cursor) {
    if (!pointer || !cursor_surface || !pointer_enter_serial)
      return;

    if (!cursor || cursor == active_cursor || !cursor->image_count)
      return;
    wl_cursor_image *image = cursor->images[0];
    wl_buffer *buffer = wl_cursor_image_get_buffer(image);
    if (!buffer)
      return;
    wl_surface_attach(cursor_surface, buffer, 0, 0);
    wl_surface_damage_buffer(cursor_surface, 0, 0,
                             static_cast<int32_t>(image->width),
                             static_cast<int32_t>(image->height));
    wl_surface_commit(cursor_surface);
    wl_pointer_set_cursor(pointer, pointer_enter_serial, cursor_surface,
                          image->hotspot_x, image->hotspot_y);
    active_cursor = cursor;
  }

  static void xdg_wm_base_ping(void *, xdg_wm_base *wm_base, uint32_t serial) {
    xdg_wm_base_pong(wm_base, serial);
  }

  inline static const xdg_wm_base_listener g_wm_base_listener = {
      .ping = xdg_wm_base_ping};

  static void pointer_enter(void *ctx, wl_pointer *, uint32_t serial,
                            wl_surface *, wl_fixed_t sx, wl_fixed_t sy) {
    auto &self = *static_cast<Impl *>(ctx);
    // The enter serial authorizes cursor changes until the pointer leaves.
    // Keep it separately because motion events do not carry a serial.
    self.pointer_enter_serial = serial;
    self.active_cursor = nullptr;
    const double x = wl_fixed_to_double(sx), y = wl_fixed_to_double(sy);
    self.owner.canvas.pointer(x, y);
    if (self.owner.events.enter)
      self.owner.events.enter(x, y);
  }
  static void pointer_leave(void *ctx, wl_pointer *, uint32_t, wl_surface *) {
    auto &self = *static_cast<Impl *>(ctx);
    self.pointer_enter_serial = 0;
    self.active_cursor = nullptr;
    if (self.owner.events.leave)
      self.owner.events.leave();
  }
  static void pointer_motion(void *ctx, wl_pointer *, uint32_t, wl_fixed_t sx,
                             wl_fixed_t sy) {
    auto &self = *static_cast<Impl *>(ctx);
    const double x = wl_fixed_to_double(sx), y = wl_fixed_to_double(sy);
    self.owner.canvas.pointer(x, y);
    if (self.owner.events.motion)
      self.owner.events.motion(x, y);
  }
  static void pointer_button(void *ctx, wl_pointer *, uint32_t serial,
                             uint32_t time, uint32_t button, uint32_t state) {
    auto &self = *static_cast<Impl *>(ctx);
    self.last_input_serial = serial;
    const bool pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
    if (pressed)
      self.owner.canvas.press();
    else
      self.owner.canvas.release();
    if (self.owner.events.button)
      self.owner.events.button(time, button, pressed);
  }
  static void pointer_axis(void *ctx, wl_pointer *, uint32_t, uint32_t axis,
                           wl_fixed_t value) {
    auto &self = *static_cast<Impl *>(ctx);
    const double amount = wl_fixed_to_double(value);
    if (self.seat_version < 5) {
      if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
        self.apply_vertical_scroll(amount, false, 0);
      else if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL)
        self.apply_horizontal_scroll(amount, false, 0);
      return;
    }
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL)
      self.pending_vertical_axis += amount;
    else if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL)
      self.pending_horizontal_axis += amount;
  }

  static void pointer_frame(void *ctx, wl_pointer *) {
    auto &self = *static_cast<Impl *>(ctx);
    if (self.pending_vertical_axis != 0.0 || self.has_pending_value120) {
      self.apply_vertical_scroll(self.pending_vertical_axis,
                                 self.has_pending_value120,
                                 self.pending_vertical_value120);
    }
    self.pending_vertical_axis = 0.0;
    self.pending_vertical_value120 = 0;
    self.has_pending_value120 = false;
    if (self.pending_horizontal_axis != 0.0 ||
        self.has_pending_horizontal_value120) {
      self.apply_horizontal_scroll(self.pending_horizontal_axis,
                                   self.has_pending_horizontal_value120,
                                   self.pending_horizontal_value120);
    }
    self.pending_horizontal_axis = 0.0;
    self.pending_horizontal_value120 = 0;
    self.has_pending_horizontal_value120 = false;
  }
  static void pointer_axis_source(void *, wl_pointer *, uint32_t) {}
  static void pointer_axis_stop(void *, wl_pointer *, uint32_t, uint32_t) {}
  static void pointer_axis_discrete(void *, wl_pointer *, uint32_t, int32_t) {}
  static void pointer_axis_value120(void *ctx, wl_pointer *, uint32_t axis,
                                    int32_t value) {
    auto &self = *static_cast<Impl *>(ctx);
    if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
      self.pending_vertical_value120 += value;
      self.has_pending_value120 = true;
    } else if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
      self.pending_horizontal_value120 += value;
      self.has_pending_horizontal_value120 = true;
    }
  }
  static void pointer_axis_relative_direction(void *, wl_pointer *, uint32_t,
                                              uint32_t) {}

  inline static const wl_pointer_listener g_pointer_listener = {
      .enter = pointer_enter,
      .leave = pointer_leave,
      .motion = pointer_motion,
      .button = pointer_button,
      .axis = pointer_axis,
      .frame = pointer_frame,
      .axis_source = pointer_axis_source,
      .axis_stop = pointer_axis_stop,
      .axis_discrete = pointer_axis_discrete,
      .axis_value120 = pointer_axis_value120,
      .axis_relative_direction = pointer_axis_relative_direction,
  };

  static void seat_capabilities(void *ctx, wl_seat *seat,
                                uint32_t capabilities) {
    auto &self = *static_cast<Impl *>(ctx);
    const bool has_pointer = capabilities & WL_SEAT_CAPABILITY_POINTER;
    if (has_pointer && !self.pointer) {
      self.pointer = wl_seat_get_pointer(seat);
      wl_pointer_add_listener(self.pointer, &g_pointer_listener, ctx);
    } else if (!has_pointer && self.pointer) {
      if (self.seat_version >= WL_POINTER_RELEASE_SINCE_VERSION)
        wl_pointer_release(self.pointer);
      else
        wl_pointer_destroy(self.pointer);
      self.pointer = nullptr;
    }
    const bool has_keyboard = capabilities & WL_SEAT_CAPABILITY_KEYBOARD;
    if (has_keyboard && !self.keyboard) {
      self.keyboard = wl_seat_get_keyboard(seat);
      wl_keyboard_add_listener(self.keyboard, &g_keyboard_listener, ctx);
    } else if (!has_keyboard && self.keyboard) {
      self.repeat_key = 0;
      if (self.seat_version >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
        wl_keyboard_release(self.keyboard);
      else
        wl_keyboard_destroy(self.keyboard);
      self.keyboard = nullptr;
    }
    if (self.data_manager && !self.data_device) {
      self.data_device =
          wl_data_device_manager_get_data_device(self.data_manager, seat);
      wl_data_device_add_listener(self.data_device, &g_data_device_listener,
                                  ctx);
    }
  }

  static void seat_name(void *, wl_seat *, const char *) {}

  inline static const wl_seat_listener g_seat_listener = {
      .capabilities = seat_capabilities,
      .name = seat_name,
  };

  static void registry_global(void *ctx, wl_registry *registry, uint32_t name,
                              const char *interface, uint32_t version) {
    auto &self = *static_cast<Impl *>(ctx);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
      self.compositor = static_cast<wl_compositor *>(wl_registry_bind(
          registry, name, &wl_compositor_interface, std::min(version, 4u)));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
      self.shm = static_cast<wl_shm *>(
          wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
      if (!self.seat) {
        self.seat_version = std::min(version, 8u);
        self.seat = static_cast<wl_seat *>(wl_registry_bind(
            registry, name, &wl_seat_interface, self.seat_version));
        wl_seat_add_listener(self.seat, &g_seat_listener, ctx);
      }
    } else if (std::strcmp(interface, wl_data_device_manager_interface.name) ==
               0) {
      self.data_manager_version = std::min(version, 3u);
      self.data_manager = static_cast<wl_data_device_manager *>(
          wl_registry_bind(registry, name, &wl_data_device_manager_interface,
                           self.data_manager_version));
    } else if (std::strcmp(interface, xdg_wm_base_interface.name) == 0) {
      self.wm_base = static_cast<xdg_wm_base *>(wl_registry_bind(
          registry, name, &xdg_wm_base_interface, std::min(version, 6u)));
      xdg_wm_base_add_listener(self.wm_base, &g_wm_base_listener, ctx);
    } else if (std::strcmp(interface,
                           org_kde_kwin_blur_manager_interface.name) == 0) {
      self.kde_blur_manager =
          static_cast<org_kde_kwin_blur_manager *>(wl_registry_bind(
              registry, name, &org_kde_kwin_blur_manager_interface, 1));
    } else if (std::strcmp(interface,
                           ext_background_effect_manager_v1_interface.name) ==
               0) {
      self.bg_effect_manager =
          static_cast<ext_background_effect_manager_v1 *>(wl_registry_bind(
              registry, name, &ext_background_effect_manager_v1_interface, 1));
    }
  }

  static void registry_global_remove(void *, wl_registry *, uint32_t) {}

  inline static const wl_registry_listener g_registry_listener = {
      .global = registry_global,
      .global_remove = registry_global_remove,
  };

  static void xdg_surface_configure(void *ctx, xdg_surface *surface,
                                    uint32_t serial) {
    auto &self = *static_cast<Impl *>(ctx);
    xdg_surface_ack_configure(surface, serial);
    self.configured = true;
  }

  inline static const xdg_surface_listener g_xdg_surface_listener = {
      .configure = xdg_surface_configure,
  };

  static void xdg_toplevel_configure(void *ctx, xdg_toplevel *, int32_t width,
                                     int32_t height, wl_array *states) {
    auto &self = *static_cast<Impl *>(ctx);
    const int previous_width = self.width;
    const int previous_height = self.height;
    const bool was_maximized = self.maximized;
    if (width > 0)
      self.width = width;
    if (height > 0)
      self.height = height;
    self.maximized = false;
    const auto *configured_states = static_cast<const uint32_t *>(states->data);
    const size_t configured_state_count = states->size / sizeof(uint32_t);
    for (size_t i = 0; i < configured_state_count; ++i) {
      if (configured_states[i] == XDG_TOPLEVEL_STATE_MAXIMIZED) {
        self.maximized = true;
        break;
      }
    }
    // The rounded window shape is described to the compositor by regions sized
    // from the configured dimensions, and maximizes to square corners.
    if (self.width != previous_width || self.height != previous_height ||
        self.maximized != was_maximized)
      self.update_surface_transparency();
    if (self.renderer.initialized())
      self.renderer.request_resize(static_cast<uint32_t>(self.width),
                                   static_cast<uint32_t>(self.height));
    if (self.owner.events.configure)
      self.owner.events.configure(self.width, self.height, self.maximized);
  }
  static void xdg_toplevel_close(void *ctx, xdg_toplevel *) {
    auto &self = *static_cast<Impl *>(ctx);
    if (self.owner.events.close)
      self.owner.events.close();
  }
  static void xdg_toplevel_configure_bounds(void *, xdg_toplevel *, int32_t,
                                            int32_t) {}
  static void xdg_toplevel_wm_capabilities(void *, xdg_toplevel *, wl_array *) {
  }

  inline static const xdg_toplevel_listener g_xdg_toplevel_listener = {
      .configure = xdg_toplevel_configure,
      .close = xdg_toplevel_close,
      .configure_bounds = xdg_toplevel_configure_bounds,
      .wm_capabilities = xdg_toplevel_wm_capabilities,
  };

  // The window paints a rounded rectangle, so the regions the compositor sees
  // follow that shape: the corner cutouts stay out of the opaque and blur
  // regions and the desktop shows through the antialiased corner pixels.
  void add_window_shape(wl_region *region) {

    const float radius = window_corner_radius();
    const int corner = width > 0 && height > 0
                           ? std::min({static_cast<int>(std::ceil(radius)),
                                       width / 2, height / 2})
                           : 0;
    if (corner <= 0) {
      wl_region_add(region, 0, 0, width > 0 ? width : INT32_MAX,
                    height > 0 ? height : INT32_MAX);
      return;
    }
    wl_region_add(region, 0, corner, width, height - corner * 2);
    for (int row = 0; row < corner; ++row) {
      const float dy = static_cast<float>(corner - row) - 0.5f;
      const float inset =
          radius - std::sqrt(std::max(0.0f, radius * radius - dy * dy));
      const int x = std::min(static_cast<int>(std::ceil(inset)) + 1, width / 2);
      const int row_width = width - x * 2;
      if (row_width <= 0)
        continue;
      wl_region_add(region, x, row, row_width, 1);
      wl_region_add(region, x, height - 1 - row, row_width, 1);
    }
  }

  wl_region *create_window_shape_region() {
    wl_region *region = wl_compositor_create_region(compositor);
    add_window_shape(region);
    return region;
  }

  void set_opaque_window_region() {
    wl_region *region = create_window_shape_region();
    wl_surface_set_opaque_region(surface, region);
    wl_region_destroy(region);
    if (!opaque_surface_applied)
      std::fprintf(stderr, "transparency: disabled; using an opaque surface\n");
    opaque_surface_applied = true;
  }

  void set_blur_region() {
    wl_region *region = create_window_shape_region();
    if (kde_blur) {
      org_kde_kwin_blur_set_region(kde_blur, region);
      wl_region_destroy(region);
      org_kde_kwin_blur_commit(kde_blur);
      return;
    }
    ext_background_effect_surface_v1_set_blur_region(bg_effect, region);
    wl_region_destroy(region);
  }

  void apply_blur() {
    if (!surface)
      return;
    if (opaque) {
      set_opaque_window_region();
      wl_surface_commit(surface);
      return;
    }
    if (kde_blur || bg_effect) {
      set_blur_region();
      return;
    }
    if (blur_applied)
      return;
    if (kde_blur_manager) {
      kde_blur = org_kde_kwin_blur_manager_create(kde_blur_manager, surface);
      blur_applied = true;
      set_blur_region();
      std::fprintf(stderr, "blur: using org_kde_kwin_blur_manager\n");
      return;
    }
    if (bg_effect_manager) {
      bg_effect = ext_background_effect_manager_v1_get_background_effect(
          bg_effect_manager, surface);
      blur_applied = true;
      set_blur_region();
      std::fprintf(stderr, "blur: using ext_background_effect_manager_v1\n");
      return;
    }
    std::fprintf(stderr, "blur: no compositor blur protocol available (need "
                         "KWin blur or ext-background-effect-v1)\n");
  }

  void update_surface_transparency() {
    if (!surface || !compositor)
      return;

    if (opaque) {
      if (kde_blur) {
        org_kde_kwin_blur_release(kde_blur);
        kde_blur = nullptr;
      }
      if (bg_effect) {
        ext_background_effect_surface_v1_destroy(bg_effect);
        bg_effect = nullptr;
      }
      blur_applied = false;
      set_opaque_window_region();
    } else {
      opaque_surface_applied = false;
      wl_surface_set_opaque_region(surface, nullptr);
      apply_blur();
    }
    wl_surface_commit(surface);
  }

  bool dispatch_wayland_nonblocking() {
    while (wl_display_prepare_read(display) != 0) {
      const int dispatched = wl_display_dispatch_pending(display);
      if (dispatched == -1)
        return false;
      if (dispatched > 0)
        redraw_requested = true;
    }

    bool needs_write = false;
    if (wl_display_flush(display) == -1) {
      if (errno != EAGAIN) {
        wl_display_cancel_read(display);
        return false;
      }
      needs_write = true;
    }

    pollfd fd{.fd = wl_display_get_fd(display),
              .events =
                  static_cast<short>(POLLIN | (needs_write ? POLLOUT : 0)),
              .revents = 0};
    int result;
    do {
      result = ::poll(&fd, 1, 0);
    } while (result == -1 && errno == EINTR);
    if (result == -1) {
      wl_display_cancel_read(display);
      return false;
    }
    if (result == 0) {
      wl_display_cancel_read(display);
      return true;
    }
    if (fd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
      wl_display_cancel_read(display);
      return false;
    }
    if (fd.revents & POLLIN) {
      if (wl_display_read_events(display) == -1)
        return false;
    } else {
      wl_display_cancel_read(display);
    }
    if (needs_write && (fd.revents & POLLOUT)) {
      if (wl_display_flush(display) == -1 && errno != EAGAIN)
        return false;
    }
    const int dispatched = wl_display_dispatch_pending(display);
    if (dispatched > 0)
      redraw_requested = true;
    return dispatched != -1;
  }

  bool init_wayland(const char *title, const char *app_id) {
    display = wl_display_connect(nullptr);
    if (!display) {
      error = "failed to connect to wayland display";
      return false;
    }
    registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &g_registry_listener, this);
    wl_display_roundtrip(display);
    if (!compositor) {
      error = "missing wl_compositor";
      return false;
    }
    if (!wm_base) {
      error = "missing xdg_wm_base";
      return false;
    }

    surface = wl_compositor_create_surface(compositor);
    cursor_surface = wl_compositor_create_surface(compositor);
    cursor_theme = shm ? wl_cursor_theme_load(nullptr, 24, shm) : nullptr;
    if (cursor_theme) {
      auto load_cursor = [&](const char *primary, const char *fallback) {
        wl_cursor *cursor = wl_cursor_theme_get_cursor(cursor_theme, primary);
        return cursor ? cursor
                      : wl_cursor_theme_get_cursor(cursor_theme, fallback);
      };
      cursor_arrow = load_cursor("left_ptr", "default");
      cursor_text = load_cursor("xterm", "text");
      cursor_hand = load_cursor("hand1", "pointer");
      cursor_grab = load_cursor("grab", "left_ptr");
      cursor_resize_horizontal = load_cursor("col-resize", "sb_h_double_arrow");
      cursor_resize_vertical = load_cursor("row-resize", "sb_v_double_arrow");
      cursor_resize_bottom_right =
          load_cursor("bd_double_arrow", "sb_sw_double_arrow");
    }
    xdg_surf = xdg_wm_base_get_xdg_surface(wm_base, surface);
    xdg_surface_add_listener(xdg_surf, &g_xdg_surface_listener, this);
    toplevel = xdg_surface_get_toplevel(xdg_surf);
    xdg_toplevel_add_listener(toplevel, &g_xdg_toplevel_listener, this);
    xdg_toplevel_set_title(toplevel, title);
    xdg_toplevel_set_app_id(toplevel, app_id);

    // An empty opaque region preserves compositor transparency and blur.
    wl_surface_set_opaque_region(surface, nullptr);
    wl_surface_commit(surface);
    wl_display_roundtrip(display);
    apply_blur();
    return renderer.init(display, surface, width, height);
  }
  ~Impl() {
    renderer.shutdown();
    if (paste_fd != -1)
      ::close(paste_fd);
    if (drop_fd != -1)
      ::close(drop_fd);
    for (const ClipboardWrite &write : clipboard_writes)
      ::close(write.fd);
    clipboard_writes.clear();
    if (kde_blur)
      org_kde_kwin_blur_release(kde_blur);
    if (bg_effect)
      ext_background_effect_surface_v1_destroy(bg_effect);
    if (toplevel)
      xdg_toplevel_destroy(toplevel);
    if (xdg_surf)
      xdg_surface_destroy(xdg_surf);
    if (surface)
      wl_surface_destroy(surface);
    if (kde_blur_manager)
      org_kde_kwin_blur_manager_destroy(kde_blur_manager);
    if (bg_effect_manager)
      ext_background_effect_manager_v1_destroy(bg_effect_manager);
    if (pointer) {
      if (seat_version >= WL_POINTER_RELEASE_SINCE_VERSION)
        wl_pointer_release(pointer);
      else
        wl_pointer_destroy(pointer);
    }
    if (keyboard) {
      if (seat_version >= WL_KEYBOARD_RELEASE_SINCE_VERSION)
        wl_keyboard_release(keyboard);
      else
        wl_keyboard_destroy(keyboard);
    }
    if (data_source)
      wl_data_source_destroy(data_source);
    if (dnd_source)
      wl_data_source_destroy(dnd_source);
    for (const auto &[offer, info] : offers)
      wl_data_offer_destroy(offer);
    if (data_device) {
      if (data_manager_version >= WL_DATA_DEVICE_RELEASE_SINCE_VERSION)
        wl_data_device_release(data_device);
      else
        wl_data_device_destroy(data_device);
    }
    if (data_manager)
      wl_data_device_manager_destroy(data_manager);
    if (compose_state)
      xkb_compose_state_unref(compose_state);
    if (compose_table)
      xkb_compose_table_unref(compose_table);
    if (xkb_state_obj)
      xkb_state_unref(xkb_state_obj);
    if (xkb_keymap_obj)
      xkb_keymap_unref(xkb_keymap_obj);
    if (xkb_ctx)
      xkb_context_unref(xkb_ctx);
    if (cursor_surface)
      wl_surface_destroy(cursor_surface);
    if (cursor_theme)
      wl_cursor_theme_destroy(cursor_theme);
    if (seat) {
      if (seat_version >= WL_SEAT_RELEASE_SINCE_VERSION)
        wl_seat_release(seat);
      else
        wl_seat_destroy(seat);
    }
    if (wm_base)
      xdg_wm_base_destroy(wm_base);
    if (shm)
      wl_shm_destroy(shm);
    if (compositor)
      wl_compositor_destroy(compositor);
    if (registry)
      wl_registry_destroy(registry);
    if (display)
      wl_display_disconnect(display);
  }
};

Window::Window() : Window(ColorFallbackPolicy::Enlarged) {}

Window::Window(ColorFallbackPolicy color_fallback_policy)
    : canvas(color_fallback_policy), impl_(std::make_unique<Impl>(*this)) {}
Window::~Window() = default;
bool Window::open(const char *title, const char *app_id, int width, int height,
                  float radius, bool opaque) {
  impl_->width = width;
  impl_->height = height;
  impl_->radius = radius;
  impl_->opaque = opaque;
  return impl_->init_wayland(title, app_id);
}

bool Window::poll(bool &dirty) {
  auto &w = *impl_;
  if (!w.dispatch_wayland_nonblocking())
    return false;
  w.process_clipboard_io();
  w.process_drop_read();
  if (w.process_key_repeat() || w.redraw_requested)
    dirty = true;
  w.redraw_requested = false;
  return true;
}
bool Window::configured() const { return impl_->configured; }
bool Window::present() {
  auto &r = impl_->renderer;
  if (!r.begin_frame())
    return false;
  r.set_corner_radius(impl_->window_corner_radius());
  const auto &frame = canvas.frame();
  if (!r.render(frame.instances, frame.batches,
                canvas.fonts().pending_uploads()))
    return false;
  canvas.fonts().clear_pending_uploads();
  return true;
}
const char *Window::error() const {
  return impl_->error.empty() ? impl_->renderer.last_error()
                              : impl_->error.c_str();
}
void Window::move() {
  if (impl_->seat)
    xdg_toplevel_move(impl_->toplevel, impl_->seat, impl_->last_input_serial);
}
void Window::resize_bottom_right() {
  if (impl_->seat)
    xdg_toplevel_resize(impl_->toplevel, impl_->seat, impl_->last_input_serial,
                        XDG_TOPLEVEL_RESIZE_EDGE_BOTTOM_RIGHT);
}
void Window::minimize() { xdg_toplevel_set_minimized(impl_->toplevel); }
void Window::toggle_maximized() {
  if (impl_->maximized)
    xdg_toplevel_unset_maximized(impl_->toplevel);
  else
    xdg_toplevel_set_maximized(impl_->toplevel);
}
void Window::opaque(bool value) {
  impl_->opaque = value;
  impl_->update_surface_transparency();
}
void Window::cursor(Cursor shape) {
  const auto &w = *impl_;
  const wl_cursor *c = w.cursor_arrow;
  switch (shape) {
  case Cursor::Arrow:
    break;
  case Cursor::Text:
    c = w.cursor_text;
    break;
  case Cursor::Hand:
    c = w.cursor_hand;
    break;
  case Cursor::Grab:
    c = w.cursor_grab;
    break;
  case Cursor::Horizontal:
    c = w.cursor_resize_horizontal;
    break;
  case Cursor::Vertical:
    c = w.cursor_resize_vertical;
    break;
  case Cursor::Diagonal:
    c = w.cursor_resize_bottom_right;
    break;
  }
  impl_->update_cursor(c ? c : w.cursor_arrow);
}
void Window::clipboard(std::string text) {
  impl_->offer_clipboard_text(std::move(text));
}
bool Window::request_paste() { return impl_->request_paste(); }
void Window::drag(const std::filesystem::path &file) {
  impl_->start_file_drag(file);
}
bool Window::dragging() const { return impl_->is_dragging_file; }
xkb_state *Window::keyboard() const { return impl_->xkb_state_obj; }
xkb_compose_state *Window::compose() const { return impl_->compose_state; }
} // namespace qui::desktop
