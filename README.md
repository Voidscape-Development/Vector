# Vector

Vector is an OBS Studio plugin that adds image and vector sources which never block the graphics thread.
Decoding, parsing, animation and rasterization all run on a shared worker pool. The graphics thread only
uploads finished frames.

## Sources

| Source | What it does |
|---|---|
| **Image (Vector Async)** | A drop-in replacement for the image source. It handles PNG, JPEG, BMP, TGA, PSD, and anything else FFmpeg decodes, plus animated **GIF, APNG and WebP**. Animations under the memory limit are fully cached, and sources showing the same file share one decode. Larger animations stream from disk with a small decode-ahead queue. The file reloads on change (optionally crossfading from the old image to the new one), can unload when hidden, and can restart when the source becomes active. |
| **SVG (Vector)** | Renders an SVG file or inline markup with [lunasvg](https://github.com/sammycage/lunasvg), and plays SMIL and CSS animations (details below). It supports media controls and hotkeys (play/pause, restart, stop, seek) and has a frame rate cap and speed control. |
| **Text (Vector SVG)** | Vector text with any system font. Fill can be a solid color, linear gradient or radial gradient, with an optional outline, alignment and line spacing. |
| **Shape (Vector)** | Rectangle (rounded), ellipse, polygon, star and line shapes, with gradient fills and strokes. |

All three SVG-based sources support:
- **Crisp scaling.** The source is re-rasterized at the scene item's actual scale (0.1x–8x) instead of stretching a bitmap.
- **Custom CSS injection.** Selectors, `!important`, `@keyframes` and `animation` all work, so you can animate text and shapes too.

### SVG coloring
- **Recolor**: replace every color with a solid color, a linear gradient or a radial gradient. Alpha and anti-aliasing are kept.
- **Color remap**: every distinct color in the document is listed under *Color remap* and can be changed on its own. This also applies to colors inside gradients, stylesheets and animation values.
- **currentColor** override, separate **fill** and **stroke opacity**, and overall **opacity**.

### Animation presets (SVG, Text and Shape)
Each source has **Intro**, **Emphasis (loop)** and **Outro** groups, so you can animate it without writing CSS:
- **Intro / Outro**: fade, zoom, pop, slide (left/right/up/down), drop, spin, flip, and draw strokes. Each has its own duration, delay and easing (including back/overshoot and expo). The outro plays the chosen effect in reverse, with the easing mirrored so it reads the same way.
- **Emphasis**: spin, pulse, heartbeat, breathe, blink, bounce, float, shake, swing, wobble and color cycle.
  - Settings: repeat count, alternate direction and intensity.
  - **Target**: the whole image, or a CSS selector (`#logo`, `.star`, `path`) to animate only part of an SVG. Each matched element moves around its own center.
- **When it plays**:
  - The intro runs when the source is active in program or shown in any view (configurable), and also from the *Play intro* button or hotkey.
  - The outro runs from the *Play outro* button or hotkey, or by itself after an **auto-outro hold** time.
  - **Hide scene item after outro** turns the source off once the outro ends. This gives a full alert flow: show, intro, hold, outro, hidden.
- **Canvas margin** (default 10%) adds room so effects that grow or move aren't clipped; presets that stay inside the image (fade, zoom, slide, blink...) add none.
- **Limitation**: clicking the eye icon hides the item instantly, so an outro can't play on a manual hide. Use *Play outro* (button or hotkey) together with *Hide scene item after outro*.

Presets compile to CSS keyframes on the same engine described below, and work alongside animations already in the file.

### Animation editor

A dockable panel (**Docks → Vector Animation**, or *Open Animation Editor* in any Vector source's properties) that edits the selected SVG, Text or Shape source:

- **Targeting**: pick an element in the tree, click it in the preview (hit-tested at the current time), or type any CSS selector. Elements without an `id` get stable position-based ids (`#__p1_0`).
- **Timeline**: the preset clips (intro / emphasis / outro) and custom keyframe tracks on one timeline. Drag clips to change delay, drag their right edge for duration, right-click to change the preset.
- **Keyframe tracks**: Move X/Y, Scale, Rotate, Opacity, Fill and Stroke. *Add Key* inserts a key at the playhead; double-click a track to add one, drag keys to retime (snaps to 50 ms, hold Shift for free movement), right-click for easing or delete. The selected key's value and easing can also be edited below the timeline.
- **Preview**: scrub the ruler or press Play; scrubbing also seeks the source on the canvas.
- Tracks are their own layer: presets keep working, and the intro/outro triggers (restart on show/activate, *Play outro*, hide after outro) apply to both. Set *Loop* to repeat the tracks every *Length* seconds.
- Edits are saved to the source settings immediately. Pressing *Cancel* in an open properties dialog reverts them, so close it with *OK*.

Transform tracks of one element are combined (translate, then rotate/scale about the element's center) and compile to CSS keyframes like the presets. A track replaces CSS animations the file already defines on that same element.

### SVG animation support
- **SMIL**:
  - Elements: `<animate>`, `<set>`, `<animateTransform>`, `<animateMotion>` (with `path`, `<mpath>`, `keyPoints` and `rotate="auto"`), and `<animateColor>`.
  - Timing: `begin`/`end` offsets and syncbase (`a.end+1s`, which covers looping chains), `dur`, `repeatCount`, `repeatDur` and `fill="freeze"`.
  - Interpolation: `values`, `keyTimes`, and `calcMode` discrete, linear, paced and spline (`keySplines`).
  - Composition: from/to/by, `additive` and `accumulate`.
- **CSS**:
  - `@keyframes` with any animatable property, `animation` shorthand and longhands, and per-keyframe timing functions.
  - Easings: `ease*`, `cubic-bezier()` and `steps()`.
  - Iteration count, direction and fill mode.
  - 2D `transform` with `transform-origin` and `transform-box`.
- **Values**: numbers, lengths, colors, transform lists and path data with matching structure are interpolated. Anything else switches discretely.
- **Not supported**:
  - Event-based begins (`click`, `mouseover`), because a stream has no pointer input.
  - Pseudo-class selectors.
  - CSS specificity when several rules set `animation`. The last rule wins.

## Building

Vector uses the standard [OBS plugin template](https://github.com/obsproject/obs-plugintemplate) build system. Vector targets **OBS Studio 33 and newer only**: it builds against OBS 33 and its obs-deps (FFmpeg 8, Qt 6.11), so older OBS releases refuse to load it. CI builds Windows (VS 2026), macOS (Xcode 26.5, macOS 13+) and Ubuntu 26.04.

Requirements on top of the template:
- **Fetched at configure time** (static, MIT/BSD): lunasvg 3.5, pugixml 1.15 and libwebp 1.6.
- **FFmpeg**: comes with obs-deps on Windows and macOS. On Ubuntu, install `libavcodec-dev libavformat-dev libavutil-dev libswscale-dev`.
- **Qt 6 and obs-frontend-api** for the editor dock: provided by the template (obs-deps Qt on Windows/macOS, `qt6-base-dev` and the OBS packages on Ubuntu).

```sh
cmake --preset ubuntu-x86_64
cmake --build --preset ubuntu-x86_64
```

## Layout

| Path | Purpose |
|---|---|
| `src/common.*` | Worker pool, latest-wins serial job queue, premultiplied texture upload, colors, file helpers |
| `src/image-source.cpp` | Async image source (FFmpeg + libwebp decoders, shared cache, streaming) |
| `src/svg/model.*` | SVG preprocessing (color remap, CSS injection), rendering, recolor pass |
| `src/svg/animation.*` | SMIL timing engine and CSS keyframe engine |
| `src/svg/presets.*` | Preset timeline and keyframe-track data, compiled to CSS keyframes |
| `src/svg-sources.cpp` | SVG, Text and Shape sources sharing one async rasterization pipeline |
| `src/editor.cpp`, `src/api.hpp` | Qt animation editor dock and its bridge to the sources |
