# Native C++ canvas

`canvas.hpp` provides `qui::Canvas` in `qui::qui`. For custom device-pixel interfaces, call `begin_frame(width, height, pointer_x, pointer_y)` each frame. It resets the Qui engine tree, clips and input bindings, retaining caches and focus. `frame()` exposes the same `FrameData` as the normal native renderer. Coordinates are absolute framebuffer pixels. `rect` takes float RGBA channels in [0,1], radius and optional inside stroke. Clip with `push_clip` and `pop_clip`.

Use `fonts().load_font` and `shaper().shape_line` or `shape_line_single`. Style spans use UTF-8 bytes and `canvas::pack_color`. `ShapedLine::total_advance`, `nearest_byte(x, byte_count)` and `byte_at_or_after(x, byte_count)` measure and pick clusters. Treat returned lines as borrowed; consume with `text(line, x, baseline)` before the next shape or frame. `glyph` also draws uploaded RGBA atlas regions with `color_bitmap=true`.

For fixed logical-order text with left-to-right caret movement, `canvas.shaper().set_force_ltr(true)` disables bidi resolution and shapes every run left to right. Call it before shaping; changing the policy invalidates cached lines. The default retains automatic bidi resolution.

Color fallback fonts default to `qui::ColorFallbackPolicy::Enlarged` (1.3×). For grid-aligned text, pass `qui::ColorFallbackPolicy::MatchText` when constructing `qui::desktop::Window` or a standalone `qui::Canvas` to keep the requested pixel size. `PreferPrimary` also keeps the primary face when it supports a symbol, even with an emoji selector. This policy is fixed for the lifetime of the font and shaping caches.

Give every `target(id, bounds)` or `widget(id, bounds, paint)` a unique positive ID below 2^63. The latter clips its callback `(Canvas &, canvas::Response)` to bounds. Hover comes from the previous frame. Call `pointer(x,y)` on motion and `press()`/`release()` for buttons. `hit(x,y)` picks the last painted visible target. For editable fields, retain a `canvas::TextInput` and bind it with `text_input` every frame. Dispatch `pointer_pressed()` for focus, `handle_key` for editing, and `insert_text` for paste. Keep bound states alive through event dispatch.

For dynamic menus or tab strips keep a `Canvas::Targets<Action>` constructed with the canvas. Call `add(bounds, action)` per item, in paint order. `pointed()` picks the last visible action in this group at the current pointer position, independently of other groups. It returns a borrowed pointer valid until the group is rebuilt. The engine clips and expires targets every frame; no manual clearing is needed. The high ID bit is reserved for these groups.

## Wayland/Vulkan host

With `-DQUI_BUILD_DESKTOP=ON`, link `qui::desktop` and include `desktop/window.hpp`. Requires Linux, Wayland client/cursor, xkbcommon, wayland-scanner, Vulkan and glslc. The shaders are built into the presenter. This target is independent of the default SDL host and does not change Go or DOM builds.

Create a `qui::desktop::Window`, install `events` callbacks, then `open(title, app_id, width, height, radius, opaque)`. `poll(dirty)` is nonblocking, dispatching raw XKB keys, compose state, pointer, scroll (including value120), resize, focus, drop and clipboard events. `events.close` is a request: let the application confirm unsaved work. After `configured()`, call `canvas.begin_frame` on its `canvas` and `present()` when ready. Throttle or idle the loop as needed. A false presentation with an empty `error()` is transient. Window destruction releases resources. Use `clipboard(text)` and `request_paste()` for asynchronous UTF-8 transfer (8 MiB paste cap), and `drag(path)` during a button gesture. Ignore SIGPIPE in applications using clipboard pipes. Keymap/compose handles are borrowed until the next event.
