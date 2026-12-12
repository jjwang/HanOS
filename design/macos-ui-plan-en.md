# macOS-Style Desktop on the Wayland Compositor — Plan

> Working plan. `design/` is a local note; companion `macos-ui-plan-zh.md`. Revise as work proceeds.

## Goal

Build a macOS-style desktop on the in-house Wayland compositor: a top global menu bar, a bottom Dock, server-side window chrome (traffic lights), rounded corners, shadows, blur, and animation. Standard xdg clients (GTK, weston samples) open and are managed by this shell.

## Decisions

- App menus use a custom `hanos_appmenu` protocol so native apps publish menu items. Standard clients do not speak it; the menu bar shows an app-name fallback for them.
- Menus and the Dock use a blurred backdrop (software blur).
- Decode PNG with libpng; zlib and libpng are in the ports set. Ship an icon set.
- Targets both the project clients and standard xdg clients.

## Status

- Phase 0, Phase 1 done.
- Phase 2 done: the Dock lists running apps, draws real PNG icons and running dots, magnifies on hover, focuses/minimizes/restores on click, and minimizes a window into the Dock. Launching a new app from the Dock needs an app list (pending).
- Phase 3, Phase 4, Phase 5 pending.

## Phase 0 — Protocol completeness (done)

- Implement `xdg_popup` fully (popups, menus, context menus) and real `xdg_positioner` placement.
- Add `wl_subcompositor` / `wl_subsurface` (toolkits use subsurfaces).
- Add `zxdg_decoration_manager_v1` (server-side decorations).
- Optional `wp_viewporter`.
- Accept: a standard client (weston simple-shm or an in-tree sample) opens, resizes, and opens a context menu.

## Phase 1 — Window chrome (done)

- The compositor draws each toplevel title bar: traffic lights, title, active and inactive state.
- Rounded corners and shadow; minimize, maximize/restore, resize, click-to-raise.
- Text drawing with the existing font.

## Phase 2 — Dock (done)

- Bottom Dock: running apps by `set_app_id`, PNG icons, running dots; click to focus, minimize or restore; hover magnify; minimize into the Dock.

## Phase 3 — Menu bar and appmenu (pending)

- Draw a top bar: Apple menu at the left, the focused app's name and its menu, and a clock at the right, with FreeType and the shared rounded/AA chrome.
- Add `hanos_appmenu`: a native client publishes items (label, id, enabled, separator) and receives the chosen id. The compositor draws the dropdown and routes the click back.
- Standard clients do not speak `hanos_appmenu`: show the app name only.
- Open a menu on a bar click; close on an outside click or Escape.
- Accept: a native client lists its items and receives clicks; a standard client shows the name fallback.

## Phase 4 — Blur and polish (pending)

- Software blur backdrop for the Dock and the menu bar/dropdown: downsample the composited desktop under the panel, run a separable box blur, and composite the translucent panel over it.
- Bound the blur to the panel rectangles; pick the downsample factor to trade cost for quality.
- Expand the PNG icon set to real app artwork; add traffic-light hover glyphs, a unified theme, and extra cursor states (resize, text, hand).
- Keep the result identical on the GPU window layer and the framebuffer path.

## Phase 5 — Animation and input (pending)

- Tween window open/close, minimize (scale into the Dock), Dock magnify and menu fade by reusing the frame loop with easing curves.
- Bounce a Dock tile on launch; smooth window move and resize.
- Keyboard with Super as Cmd: Super+Tab app switcher; Super+Q quit, Super+W close; optional Exposé and hot corners.

## Risks and dependencies

- Blur: software cost; bound to the panel regions and downsample first.
- appmenu: native clients only; standard clients fall back to the app name.
- Standard-client test: build one standard client in ports as the acceptance sample.

## Order

0, then 1, 2, 3, 4, 5. Each phase has its own acceptance.
