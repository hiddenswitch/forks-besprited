# Embedded Besprited

The browser editor uses SDL2 and pthreads. Serve the HTML, JS, WASM, worker scripts and data together over HTTPS with cross-origin isolation enabled. Check `window.crossOriginIsolated` before opening the widget. The embedding page and editor must share an origin.

Build the toolchain image in this directory. Inside the toolchain, set `VCPKG_ROOT` to a writable checkout of microsoft/vcpkg at `0dd40d9109fe8ba51ef830f351234549de3b6adc` with its bootstrap script run. Set `BUILD_DIR` to an absolute writable path, then run `emscripten/build.sh`. The host generator and the WebAssembly build use separate build directories.

## Opening and saving

After the iframe loads, transfer one MessagePort to it using `{type: "besprited:connect"}` and the exact site origin. Each iframe edits one project document. The parent retains the project credentials and associates its port with the selected asset.

1. On `ready`, send `{type: "open", bytes}`, where bytes is the layered .aseprite file as an ArrayBuffer.
2. Handle `open-failed` by displaying its message. On `conversion-required`, explain that Save will produce a separate asset.
3. On `{type: "save", id, bytes}`, commit the file and project revision under the current user's project permissions. Reply with `{type: "saved", id}` after commit or `{type: "save-failed", id}` on error.
4. On `save-copy`, create a separate asset instead of replacing the original. Request identifiers are local to the iframe session; combine them with the editor session ID for idempotent persistence.

A native Save waits for the host's response. A failure or timeout keeps the document dirty. A .png export is distinct from saving the editable layered document.

Run `node --test test/compat/browser_project_file.cjs` for the message handshake and failed-save retry tests. Run `test/compat/slice_roundtrip.py` using Python with `ASEPRITE` and `BESPRITED` set to the native binaries for the file-compatibility check.

For precise finger drawing and panning, hold still for 75 ms before moving. A one CSS pixel move then starts the drag. If the finger moves a CSS pixel before that interval, the drag still requires three CSS pixels to avoid turning tap jitter into a stroke. The editor uses pointer sample times so a busy browser can deliver both events together. Two-finger and three-finger taps remain undo and redo. After pen input, use the stylus for drawing.

With Playwright, pngjs and the Aseprite CLI installed, run `node test/compat/browser_brush.cjs /path/to/web/bin` and `node test/compat/browser_wheel.cjs /path/to/web/bin` against the compiled browser bundle. The tests open real sprites, draw curves with coalesced mouse, pen and touch samples, verify default unmodified mouse-wheel zoom centered on the pointer (plus panel scrolling and persisted user overrides), save through the native editor and check the resulting pixels. Set `CHROMIUM` to use a system Chromium executable.

The same authenticated host port can send a bounded native edit using `{type:"editor-operation", id, action:"paint", pixels:[{x,y,rgba:[r,g,b,a]}], frame, layer}`. Coordinates are source pixels. Frame and layer are zero-based and default to the active cel. A batch of up to 4096 pixels joins a single native undo step and Save commits the layered document before the viewport is returned. Transactional undo, redo, and explicit save requests use `action:"undo"` (`steps?: 1..32`), `action:"redo"` (`steps?: 1..32`), and `action:"save"`. A capture-only request uses `action:"capture"`. The host receives `{type:"operation-frame", id, bytes}` containing a PNG of the actual SDL viewport, or `operation-failed` with a reason. The bridge accepts data and applies Besprited's document operations on its GUI thread.

### Embedded UI density

Use `besprited.html?chrome=minimal&uiScale=compact` for small widgets.
The optional `uiScale` query parameter selects the native theme at startup.
`compact` rounds the device pixel ratio to an integer theme scale.
`normal` uses the standard device-aware web scale. `auto` picks compact
for iframe widths below 768 CSS pixels and normal otherwise. Omitting
the parameter respects the saved setting. The selected scale applies
to both viewer and editor. It leaves canvas resolution and zoom alone.
