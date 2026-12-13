# Vector

Vector is an OBS Studio plugin that adds image and vector sources which never block the graphics thread.
Decoding, parsing, animation and rasterization all run on a shared worker pool. The graphics thread only
uploads finished frames.

## Sources

| Source | What it does |
|---|---|
| **Image (Vector Async)** | A drop-in replacement for the image source. It handles PNG, JPEG, BMP, TGA, PSD, and anything else FFmpeg decodes, plus animated **GIF, APNG and WebP**. Animations under the memory limit are fully cached, and sources showing the same file share one decode. Larger animations stream from disk with a small decode-ahead queue. The file reloads on change, can unload when hidden, and can restart when the source becomes active. |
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

Vector uses the standard [OBS plugin template](https://github.com/obsproject/obs-plugintemplate) build system. CI builds Windows, macOS and Ubuntu 24.04.

Requirements on top of the template:
- **Fetched at configure time** (static, MIT/BSD): lunasvg 3.5, pugixml 1.15 and libwebp 1.6.
- **FFmpeg**: comes with obs-deps on Windows and macOS. On Ubuntu, install `libavcodec-dev libavformat-dev libavutil-dev libswscale-dev`.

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
| `src/svg-sources.cpp` | SVG, Text and Shape sources sharing one async rasterization pipeline |
