# Garnet web runtime

Builds Garnet games for web browsers: WebGL2 rendering through the OpenGL
renderer's GLES path, Web Audio through miniaudio, the keyboard, and
standard-mapped gamepads. Jeepney Jam is the first game to use it
(its `web` target: `garnet build --target web`).

## Building a game

```sh
web/build-game --title "My Game" --preload assets@/assets path/to/web.cr /tmp/my-game-web
python3 -m http.server -d /tmp/my-game-web 8000   # then open http://localhost:8000
```

It needs Crystal, Emscripten (`brew install emscripten`), CMake, Rust and curl.
Third-party sources (bdwgc, HarfBuzz, PCRE2) and built libraries are cached in
`web/build/`, which git ignores. `--debug` builds faster, unoptimized code.

The game's web entry point creates its host and renderer as on the desktop
(`Garnet::Platform::GLFWHost`, `Garnet::OpenGL::Renderer`), then hands the
frame loop to the browser:

```crystal
Garnet::Web.run { game.frame }   # never returns
```

`--preload SRC@DEST` bundles files into the in-memory file system, where
`File` reads them as usual. Writes there last until the page reloads.
Upper-case query parameters become environment variables
(`?JEEPNEY_AUTOPLAY=1`), and `?gcstats` logs every collection.

## How it fits together

Crystal only targets `wasm32-unknown-wasi`. `build-game` compiles the game for
WASI with a generated prelude, then links the object with `emcc` against
Emscripten's libc, WebGL2, GLFW and the engine's native libraries (miniaudio,
Box2D, Rapier, HarfBuzz, PCRE2 and bdwgc), all built for Emscripten.

- `src/garnet-web.cr` bridges Crystal's wasi-libc bindings to Emscripten
  (the `__wasi_*` names, `errno`, `struct stat`, `O_*` flags and the
  `File.open` that Crystal 1.19's WASI event loop leaves unimplemented),
  runs the frame loop, and holds the Crystal side of the collector changes.
- `native/runtime.c` is the C side.
- `native/gamepad.c` maps the browser's "standard" gamepads onto GLFW's
  layout. `glfwGetGamepadName` returns the browser's controller ID so
  `GLFWHost#poll_gamepads` can identify each device. Name and state queries
  both ignore disconnected and unmapped pads. Emscripten's GLFW never reports
  window focus, so on the web `GLFWHost#focused?` asks the page and
  `#on_focus` fires from `#poll_events` when the tab gains or loses focus.
  Browsers only expose a pad after a button is pressed while the page has
  focus.
- `shell.html` is the page: a loading bar, and an error overlay that shows
  the Crystal exception that stopped the game.

## Crystal 1.19 on wasm32

- `raise` prints the exception and aborts; `rescue` never runs.
- No fibers or threads. `Garnet::Jobs` runs inline, as it does without
  `-Dpreview_mt`.
- C callbacks must match their C signatures exactly, `void` returns included,
  or WebAssembly traps with "function signature mismatch".
- With `--release`, LLVM can turn a proc literal that is called in the same
  method into a direct call with the wrong argument count. Native targets
  accept that; Binaryen rejects the module ("popping from empty stack") and
  the link fails. Jeepney Jam hit it with a capturing proc that contained
  `return`; a private method fixed it. The wasm offset in the error leads to
  the function (`wasm-objdump -d`).
- WebGL's canvas has no `GL_FRAMEBUFFER_SRGB`, so on GLES the renderer's
  screen pass encodes its linear output to sRGB in the shader. Without it the
  game looked much darker than on macOS and iOS.
- WebGL needs `glGetError` and framebuffer-status checks to round-trip to the
  GPU process, so the renderer skips them (`GARNET_GL_CHECK=1` turns them
  back on).

## Garbage collection

The stock wasm32 prelude has no collector. The web build uses Boehm (bdwgc)
with these changes. Without each one a game leaked or crashed.

Seeing every root:
- Binaryen's `--flatten` and `--spill-pointers` copy pointer-sized locals to
  the linear-memory stack around calls, because WebAssembly keeps locals where
  a collector cannot scan them.
- Only the writable data segment is a root. Read-only data (string literals)
  is not.
- Crystal's hook that pushes the stacks of idle fibers is disabled. Fiber
  switching is a stub on wasm32, and the hook scanned dead stack frames.

Numbers that look like pointers. Natively 64-bit addresses make a false match
vanishingly rare; on wasm32 ordinary numbers are plausible heap addresses, and
at first they kept gigabytes of garbage alive:
- The heap lives in `[0x48000000, 0xBC000000)`, skipping the band around
  infinity, NaN and -0.0. That is above every integer below 1.2 billion and
  every positive float below 131072, and below common negative floats.
- bdwgc hides pointers in its finalizer and weak-reference tables as `p ^
  0x80000000` instead of `~p`, which never lands in that window. With `~p`
  every `WeakRef` and finalizer pinned an unrelated object.
- Crystal's hash seed and stored hash codes, and `Graphics.cache_key`, keep
  their words at or above `0xF0000000`.
- Class instances are scanned semi-precisely. Fields that Crystal's
  `has_inner_pointers?` says can never hold a pointer (positions, timers,
  counters) are skipped, unless they hold an object's exact start.
- Buffers of structs that mix pointers and numbers (hash entries, draw
  lists) are allocated as bdwgc typed arrays that scan only pointer words.
- Blocks of 64 KB and more honour only pointers into their first 4 KB. Code
  that keeps a slice deep into such a buffer must also keep its start.
  Crystal's arrays do (shifted arrays keep a root pointer); Jeepney Jam's glTF
  reader was changed to.

Result: over a five-minute autopilot session, Jeepney Jam levels off at about
700 MB live (480 MB natively).

Diagnostics: `GARNET_WEB_GC_TRACE=1 web/build-game ...` adds
`Module._garnet_web_trace(typeId, samples, depth)`, which prints why objects
are alive, and `Module._garnet_web_live_histogram()` to the page.
