# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Overview

ZM-Next is a plugin-based video pipeline engine (a next-generation ZoneMinder core). The `zm-core`
executable loads a pipeline described in JSON, dynamically loads plugins (`dlopen`), wires them into a
capture → decode → detect → output graph, and runs each in its own thread. Plugins are independent
shared libraries communicating through a stable C ABI.

## Build & Test

The project uses CMake and depends on Homebrew packages (FFmpeg ≥ 6.1, onnxruntime, xsimd,
nlohmann-json, Boost, mosquitto). CI builds and tests against FFmpeg 6.1 (Ubuntu 24.04), 7.1
(Debian 13), 8 (Ubuntu 26.04) and 9 (Fedora 45 with RPM Fusion). vcpkg is optional: the build uses it when `VCPKG_ROOT` is set or
`~/vcpkg` exists (on Linux it supplies an FFmpeg built with VAAPI for the VAAPI backend).
On macOS, `cmake/AppleSdk.cmake` pins one SDK (from `xcrun --show-sdk-path`) for compiler, linker
and find modules, re-runs CMake when that SDK is updated or `xcode-select -s` switches it, and clears
cached paths from any other SDK. Link system curl with `zm_link_system_curl(<target>)`, not
`find_package(CURL)` (Homebrew pkg-config's libcurl.pc points at the Command Line Tools SDK). After
changing `DEVELOPER_DIR` in the environment, re-run cmake. A Homebrew FFmpeg major upgrade still needs
`./build.sh clean`.

```bash
./build.sh            # configure (Debug) + build into build/
./build.sh clean      # wipe build/ and rebuild
./build.sh test       # build then run ctest
```

Manual equivalent:

```bash
mkdir -p build && cd build
cmake -DCMAKE_BUILD_TYPE=Debug ..
make -j$(sysctl -n hw.ncpu)
ctest --output-on-failure          # all tests
ctest -R EventBusTest --output-on-failure  # single test by name
```

Core test names (registered via `add_test`): `EventBusTest`, `PluginManagerTest`,
`PipelineLoaderTest`, `MonitorTest`. Plugins register their own gtest executables under their `tests/`
subdirs. Tests use GoogleTest, fetched automatically via CMake `FetchContent`.

### Running the engine

```bash
# Plugins resolve as <dir of zm-core>/plugins/<kind>/<kind>.dylib (falling back to
# ./plugins when that directory doesn't exist), so any working directory works.
cd build
./zm-core --pipeline ../pipelines/e2e_file_cascade.template.json --socket /tmp/zm.sock --monitor-id 1
./wl_dump /tmp/zm.sock 7                      # watch Hello/Media/Event on the worker socket
./zm-core --socket /tmp/zm.sock --monitor-id 1  # no pipeline: starts unconfigured, waits for
./wl_dump /tmp/zm.sock 3 '{"cmd":"configure","request_id":1,"pipeline":{...},"secrets":{...}}'  # this
./zm-core --pipelines-dir ../pipelines        # picks first .json found
./zm-core --catalog                           # what is installed: plugins, versions, rejected folders
```

## Architecture

### Plugin ABI (`core/include/zm_plugin.h`)

The contract between core and every plugin. A plugin is a shared library exporting a single C symbol
`zm_plugin_init` (`ZM_PLUGIN_EXPORT_SYMBOL`) that fills a `zm_plugin_t`:

- `type` — one of `ZM_PLUGIN_INPUT / PROCESS / DETECT / OUTPUT / STORE`.
- `start(plugin, host, host_ctx, json_cfg)` / `stop(plugin)` — lifecycle.
- `on_frame(plugin, buf, size)` — receives a frame as a single buffer `[zm_frame_hdr_t][payload]`.
- `instance` — plugin-private state pointer.

The host passes a `zm_host_api_t` table (log, `publish_evt`, `on_frame`, `frame_analysed`) so plugins can
log, emit metadata events, forward frames downstream, and count the pictures they check (the analysis
frame rate in STATS; call `zm_frame_analysed()`). `zm_frame_hdr_t` carries `stream_id`, `hw_type`
(CPU/CUDA/VAAPI/VideoToolbox/DXVA), a `handle` (CPU packet pointer or GPU surface id), `bytes`,
keyframe `flags`, and `pts_usec`. Compressed vs. uncompressed formats are signalled via the high-valued
`hw_type` enum values (`ZM_FRAME_COMPRESSED`, `ZM_FRAME_RGB24`, `ZM_FRAME_GRAYSCALE`, `ZM_FRAME_YUV420P`).

Plugin logging/event helpers (`zm_plugin_log_info`, `ZM_LOG_*` C++ macros, `zm_plugin_publish_event`,
`zm_plugin_publish_stats`) are declared here and implemented in `core/src/plugin_utils.cpp`. Call
`zm_plugin_set_log_context(host, host_ctx)` in your plugin's `start` before using them. See
`docs/Plugin_Logging_Standards.md`.

### Core library (`core/`, builds `libzmcore.a`)

- **PipelineLoader** — parses a pipeline from a JSON file (pushed by the orchestrating daemon; zm-next
  has no DB connection). JSON uses a recursive
  tree of plugin nodes, each with `id`, `kind` (or explicit `path`), `cfg` (or `config`), and `children`;
  the loader **flattens** this tree into an ordered `vector<PluginConfig>`. When `kind` is given (not an
  explicit `path`), the `.so`/`.dylib` is resolved as `plugins/<kind>/<kind><ext>` next to the
  executable (`zm::plugins_dir()` in `core/src/platform.cpp`), then in `plugins-third-party/` beside
  it (`zm::plugin_library_path`), or relative to the working directory if there's no `plugins/`
  beside the binary.
- **PluginManager** — `dlopen`s each plugin, calls `zm_plugin_init`, refuses one built for another
  `ZM_PLUGIN_ABI_VERSION`, owns the `CaptureThread` and one `StageRunner` per other plugin, and drives
  `startAll()` / `stopAll()`.
- **CaptureThread** — runs the input plugin and hands each captured frame straight from the plugin's
  callback to the worker link (skipped when no client wants media, except keyframes) and to the input's
  child stages. Nothing is buffered there; the shared-memory ring it used was removed 2026-09-15.
- **StageRunner** — one thread and a bounded queue per stage, with recycled frame buffers. A full queue drops
  the oldest decoded frame, or whole groups of compressed pictures (never a hole inside one).
- **EventBus** — thread-safe in-process singleton pub/sub (`EventBus::instance()`) for metadata events.
- **WorkerLink** (`core/src/WorkerLink.cpp`) — the per-monitor Unix-socket server speaking the canonical
  stream-socket protocol (`core/src/stream_socket_protocol.cpp`): media + EVENT push, optional control.
- **WorkerHello / WorkerConfig / Redactor** — the control session in `docs/Worker_Control_Protocol.md`:
  the hello (0x14) and plugin catalog, `configure` validation against `plugins/<kind>/<kind>.schema.json`
  with `$secret` resolution, and the secret filter on host log, `publish_evt` and the worker link.
  Adding or renaming a plugin config key means updating its schema (`PluginSchemaCheck` fails otherwise).
- **Plugin catalog** (`load_catalog` in `core/src/WorkerHello.cpp`) — a plugin is a folder with a
  `plugin.json` (kind, version, ABI), written by `zm_add_plugin` through `cmake/ZmPlugin.cmake`.
  zm-core scans `plugins/` (bundled) and `plugins-third-party/` beside its executable once at start,
  rejects folders it can't use with a reason, and prints the result for `zm-core --catalog`. See
  "Plugin folders" in `docs/Worker_Control_Protocol.md` and
  `docs/superpowers/specs/2026-12-28-plugin-packaging-design.md` for the packaging plan.
- **Plugin dev kit** (`cmake/ZmDevKit.cmake`, `sdk/`) — `cmake --install build --component devkit`
  installs `zm_plugin.h`, `find_package(zm-next)` with `zm_plugin()`, the helper source
  (`core/src/plugin_utils.cpp`, compiled into each out-of-tree plugin, so it must keep depending on
  nothing but `zm_plugin.h`), the schema checker (`--plugin DIR` mode) and the template plugin
  `sdk/template`. `DevKitTemplateTest` builds the template against the installed kit alone and runs
  it in a worker. Author guide: `sdk/README.md`.
- **Linux packages** (`packaging/linux/`) — `build-packages.sh` runs as root in a clean container of
  the target system: it installs the build dependencies, builds with `-DZM_PORTABLE=ON` (no
  `-march=native`) against that system's own FFmpeg (RPM Fusion's on Rocky and Fedora, Packman's
  on openSUSE), runs the tests and writes `zm-next`, `zm-next-plugins-ai` (with ONNX Runtime) and
  `zm-next-dev` (`zm-next-devel` as an rpm) to `/out/<system>`, as `.deb`, `.rpm` or Arch packages.
  One tree under `/usr/lib/zm-next`; FFmpeg is never bundled. `test-packages.sh` installs them in
  a clean container and uses them. CI job "Packages" does both for eight systems. A new plugin
  that links ONNX Runtime goes in `AI_KINDS` (the build stops and says so). `CUDA=1` makes the
  NVIDIA build (Ubuntu 24.04 only): `zm-next-cuda` and `zm-next-plugins-ai-cuda`, which provide and
  conflict with the CPU pair, hold `zm-infer` and ONNX Runtime's GPU release, and depend on
  NVIDIA's own CUDA 12 and cuDNN 9 packages (`nvidia_owner` in the script maps library to
  package). The install test runs the GPU paths when the container has a GPU
  (`--device nvidia.com/gpu=all`); CI has none and skips them.

### Plugins (`plugins/`, each builds a `SHARED`/`MODULE` lib with `PREFIX ""`)

Registered in `plugins/CMakeLists.txt` with `zm_add_plugin(<kind>)`, which also writes the folder's
`plugin.json`. Capture/decode/output plugins consume the parent's FFmpeg
settings via the cached `ZM_FFMPEG_INCLUDES` / `ZM_FFMPEG_LIBDIRS` / `ZM_FFMPEG_LIBS` variables.

- `capture_rtsp_multi` — multi-stream RTSP input (`stream_manager`).
- `decode_ffmpeg` — FFmpeg-based decode to rgb24/etc.
- `zones` — zone definitions + Boost.Geometry R-tree spatial indexing (ZoneMinder-format compatible).
- `motion_pixel_diff` — SIMD (xsimd) pixel-difference motion detection; reads zones output.
- `motion_hybrid` — older combined motion plugin (see its `MIGRATION_GUIDE.md`).
- `decode_detect` — fused hardware decode + on-GPU motion gate + detect (CUDA / Metal+ANE /
  VAAPI / Vulkan backends in `plugins/detect_onnx/hw_backend_*`); see `docs/GPU_Pipeline.md`.
- `zm-infer` (`src/zm-infer.cpp`, CUDA builds) — per-GPU shared inference daemon; `decode_detect` and
  `detect_onnx` use it when `infer_endpoint` is set. Protocol, server and client are plain C++ in
  `plugins/detect_onnx/infer_remote.{hpp,cpp}` (test: `InferRemoteTest`, runs without a GPU).
- `detect_onnx`, `detect_pose`, `detect_seg`, `detect_openvocab`, `recognize_face`, `lpr`,
  `audio_detect`, `tracker`, `analytics_rules` (incl. pose-based fall and sound near a person), `alert_policy`,
  `describe_vlm`, `llm_event_review` — the AI tier; config keys in `docs/Plugin_Config_Reference.md`.
- `lpr` — licence plate reader below the tracker: one `plate_pass` per vehicle visit, from every view
  of it (`engine.cpp`), optional daily log. Model tests run only with `ZM_LPR_MODELS` set to a folder
  holding `det.onnx` and `ocr.onnx`. Never commit real plates or log plate text.
- `vehicle_speed` — one `vehicle_speed` event per vehicle per pass, from `tracked_detection` and a road
  calibration made with `tools/speed_calibration.html`. The maths is in `speed_core.hpp`; the page repeats
  the calibration part in JavaScript for its preview, so change both (`SpeedCalibrationPageTest`).
- `privacy_mask` — static polygons and dynamic person/face/plate masking from detection events.
- `zm-redact` (`src/zm-redact.cpp`, not on Windows): makes a redacted copy of a recording in two passes over
  the same plugins. What to cover on each frame is plain maths in `src/redact/redact_plan.hpp` (`RedactPlanTest`);
  `privacy_mask` covers it through its `plan` key. A missed frame is the failure that matters: when unsure, cover
  more or fail the job. See `docs/Redacted_Export.md`.
- `output_mqtt`, `output_webhook` — event outputs. There is no live-video output plugin: media goes
  over the worker socket to zm-api, which serves WebRTC / HLS / MSE. (`output_webrtc`, `output_mse`
  and the Node `signaling/` bridge were removed 2026-09-13.)
- `store` — unified recorder; `mode` = `continuous` (time-rotated segments) | `event`
  (triggered pre/post-roll clips) | `both`. Writes media to disk and runs the zm-api
  event-id assignment handshake (recording_opening → assign_recording → EventClip).
  Replaces the former `store_filesystem` + `store_event`.
- `hello` — minimal reference plugin / `PluginManager` test fixture.

The modular motion design (`zones` → `motion_pixel_diff` → output, replacing monolithic motion plugins)
is documented in `docs/Motion_Architecture.md`.

### Pipelines (`pipelines/*.json`)

Declarative pipeline graphs. Note `pipelines/` is gitignored except `*.template.json` (configs may
contain camera credentials in `rtsp://` URLs). `e2e_file_cascade.template.json` is the camera-free
reference (file → decode → motion → detect + recording, observed on the worker socket); the others
cover GPU detect, fall alerts, person alerts and production layouts.

## Conventions

- Core builds with C++20 and `-Wall -Werror`; plugins generally C++17/20. Release adds
  `-O3 -march=native -flto`.
- Plugins set `PREFIX ""` (so output is `name.dylib`, not `libname.dylib`) and hide symbols
  (`-fvisibility=hidden`) except the exported `zm_plugin_init`.
- On Apple, plugins build as `SHARED`; on Linux as `MODULE`.
- SIMD is gated by the `ZMP_USE_SIMD` option (default ON, defines `-DZMP_USE_SIMD`, requires xsimd).
