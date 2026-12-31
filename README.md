<div align="center">

# ⚡ ZM-Next

### A plugin-based video pipeline engine — the next-generation ZoneMinder core

*Capture → Decode → Detect → Record, as a graph of hot-swappable plugins, each on its own thread, wired together by JSON.*

![C++20](https://img.shields.io/badge/C%2B%2B-20-00599C?logo=cplusplus&logoColor=white)
![FFmpeg 6.1 or later](https://img.shields.io/badge/FFmpeg-%E2%89%A56.1-007808?logo=ffmpeg&logoColor=white)
![ONNX Runtime](https://img.shields.io/badge/ONNX_Runtime-detect_tier-005CED?logo=onnx&logoColor=white)
![CUDA](https://img.shields.io/badge/CUDA-zero--copy-76B900?logo=nvidia&logoColor=white)
![CMake](https://img.shields.io/badge/build-CMake-064F8C?logo=cmake&logoColor=white)
![Platform](https://img.shields.io/badge/platform-macOS_%7C_Linux-lightgrey)
![License](https://img.shields.io/badge/license-AGPL--3.0_%2F_Commercial-blue)

</div>

---

## What is this?

**ZM-Next** is a ground-up rewrite of ZoneMinder's C++ core (`zmc` capture + `zma` analysis) as a
single, supervisable **per-monitor worker**. It loads a pipeline described in JSON, dynamically
`dlopen`s a set of plugins, wires them into a `capture → decode → detect → output` graph, and runs
each stage in its own thread behind a stable C ABI.

It is **not** a standalone system — it's the media+AI engine that a control plane (`zm-api`) spawns,
one process per camera, and talks to over a single Unix-domain socket. The worker stays "dumb": it
ingests a generated pipeline, serves one socket carrying media + events + control, and exits cleanly
on a signal. All persistence, policy, auth, and viewer fan-out live upstream.

**System context** — the worker is the dumb, supervisable media+AI engine; the control plane owns everything stateful and is the only public surface.

```mermaid
flowchart TB
    CL["🖥️ dashboard · 📱 mobile · zmNinjaNg · RTSP clients"]
    API["⚙️ zm-api — control plane<br/><i>DB · config · auth · orchestration · viewer fan-out</i>"]
    WK["🎬 zm-core — one worker process per monitor<br/><i>ingest pipeline · serve one socket · exit on signal</i>"]
    CL <-->|"REST · HLS · WebRTC · RTSP"| API
    API <==>|"one Unix socket / monitor<br/>Hello · Media · Keyframe · Event · Stats · Talkback"| WK

    classDef edge fill:#0f172a,stroke:#334155,color:#e2e8f0
    classDef plane fill:#1e1b4b,stroke:#818cf8,color:#e0e7ff
    classDef worker fill:#052e2b,stroke:#14b8a6,color:#ccfbf1
    class CL edge
    class API plane
    class WK worker
```

**Inside the worker** — a graph of hot-swappable plugins, each on its own thread behind a bounded drop-oldest queue, all speaking one C ABI with frames zero-copy where possible (incl. GPU):

```mermaid
flowchart TB
    cap["📷 capture<br/>RTSP · file"]
    dec["🎞️ decode<br/>FFmpeg · NVDEC / VAAPI / VT"]
    mo["🚦 motion gate<br/>SIMD pixel-diff"]
    det["🧠 detect<br/>YOLO · pose · seg · open-vocab"]
    trk["🎯 track<br/>OC-SORT + OSNet ReID"]
    an["📐 analytics<br/>intrusion · line · loiter · fall"]
    vlm["💬 describe<br/>VLM scene caption"]
    aud["🔊 audio detect<br/>AudioSet events"]
    st["💾 store<br/>continuous · event"]
    out["📡 output<br/>MQTT · webhook<br/>socket → zm-api"]

    cap --> dec --> mo --> det --> trk --> an --> vlm --> out
    cap -. audio .-> aud
    dec -. record .-> st
    aud --> out
    trk --> out

    classDef io fill:#052e2b,stroke:#14b8a6,color:#ccfbf1
    classDef ai fill:#1e1b4b,stroke:#818cf8,color:#e0e7ff
    classDef sink fill:#3b2410,stroke:#f59e0b,color:#fde68a
    class cap,dec,mo io
    class det,trk,an,vlm,aud ai
    class st,out sink
```

> ⚡ **On NVIDIA and Apple silicon**, `decode_detect` fuses hardware decode + on-GPU motion gate + YOLO into one zero-copy stage (NVDEC → CUDA → ORT CUDA EP; VideoToolbox → Metal → CoreML on the Neural Engine). Frames never leave GPU memory; only a ~28-byte motion verdict and the detection tensor come back. On NVIDIA a shared batched engine also coalesces frames **across cameras** into single inference passes. See [GPU_Pipeline.md](docs/GPU_Pipeline.md).

## ✨ Highlights

- **🧩 Plugin ABI** — every stage is a shared library exporting one C symbol (`zm_plugin_init`).
  Input, process, detect, output, and store plugins are independent `.dylib`/`.so`s with hidden
  symbols and a stable contract (`core/include/zm_plugin.h`). Each plugin is a folder with its own
  version (`plugin.json`), so one can be added, upgraded or removed without rebuilding the rest.
  A plugin built for another ABI is refused, and `zm-core --catalog` prints what is installed.
- **🧵 Per-stage threading** — a slow AI detector can't stall recording or streaming. Each non-input
  plugin runs on its own thread with a **bounded, drop-oldest** queue (`queue_depth` per node), so
  load is shed at the stage that's overloaded, never propagated backwards.
- **🔌 One canonical worker protocol** — a 24-byte binary stream-socket wire (byte-compatible with the
  ZoneMinder `zmc` producer and the Rust control plane's consumer); media (Annex-B) + TLV `Hello`/`Event`
  on one socket. The bulk media payload rides *alongside* the header (`writev`, refcounted buffers) —
  **zero payload copies**.
- **🎥 Codec & hardware aware** — `decode_ffmpeg` auto-detects the input codec (H.264/HEVC/MJPEG/…)
  from the stream handshake and supports configurable hwaccel (CUDA / VideoToolbox / VAAPI / QSV).
  Audio is carried end-to-end; two-way audio (talkback) is in the contract.
- **🧠 An AI tier, not a bolt-on** — embedded ONNX Runtime detection (YOLO, open-vocab, pose,
  segmentation, face, LPR), AudioSet-style audio-event classification, **OC-SORT** tracking with
  appearance (**OSNet ReID**) gating, zone/line analytics, and VLM scene description — all
  JSON-configurable, with an optional **GPU zero-copy** decode→inference path (NVDEC → on-GPU
  detect → cross-camera dynamic batching), validated on Linux/NVIDIA.
- **✅ Proven end-to-end** — a runnable, camera-free proof drives capture → decode → motion → detect
  + recording and observes the worker socket; an integration smoke suite guards it in CI.

## 🗂️ Plugin catalog

| Stage | Plugins |
|---|---|
| **Input** | `capture_rtsp_multi` (multi-stream RTSP + audio), `capture_file` (file replay, loop, audio) |
| **Decode / Encode** | `decode_ffmpeg` (auto codec + hwaccel), `decode_detect` (fused NVDEC decode + on-GPU detect in one synchronous stage), `encode_ffmpeg` (H.264/HEVC, nvenc/videotoolbox/…) |
| **Motion / pre-filter** | `motion_gate` (SIMD pixel-diff gate), `zones` (R-tree spatial index), `motion_pixel_diff`, `motion_hybrid` |
| **Detect** | `detect_onnx` (YOLO26, D-FINE, RF-DETR or YOLOX + optional OSNet **ReID** embeddings, shared cross-camera batched engine; zero-copy GPU detection is `decode_detect`), `detect_openvocab`, `detect_pose`, `detect_seg` |
| **Recognize** | `recognize_face` (detector + embedder gallery), `lpr` (licence plates: one record per vehicle, from many views) |
| **Audio** | `audio_detect` (windowed audio-event classification; raw-waveform *or* log-mel front-end — YAMNet / PANNs / CED / EfficientAT) |
| **Track / Analyze / Understand** | `tracker` (**OC-SORT**: Kalman + ByteTrack two-stage, appearance-gated ReID), `analytics_rules` (intrusion / line-cross / loiter / pose-based fall / sound near a person), `vehicle_speed` (speed of each passing vehicle, from a calibrated road), `alert_policy` (collapse per-frame detections into per-object alerts), `describe_vlm` (scene description via a VLM server), `llm_event_review` (LLM montage review + track-close narrator) |
| **Output** | `output_mqtt`, `output_webhook` (live video goes over the worker socket to zm-api, which serves WebRTC / HLS / MSE) |
| **Store / Export** | `store` (`mode` = continuous keyframe-aligned rotation / event pre-roll+post-roll / both), `store_snapshot`, `review_export` (motion-synopsis tubes + plate refs for the renderer) |
| **Utility** | `overlay`, `privacy_mask` (static polygons + dynamic person/face/plate masking), `hello` (reference plugin) |

Every plugin's config keys are documented in **[docs/Plugin_Config_Reference.md](docs/Plugin_Config_Reference.md)**.

## 🚀 Quickstart

**Prerequisites** — CMake, a C++20 toolchain, and Homebrew packages: FFmpeg ≥ 6.1, `onnxruntime`,
`xsimd`, `nlohmann-json`, `boost`, `mosquitto`. [vcpkg](https://github.com/microsoft/vcpkg) is
optional (picked up from `VCPKG_ROOT` or `~/vcpkg`); on Linux it supplies an FFmpeg built with VAAPI.

```bash
./build.sh            # configure (Debug) + build into build/
./build.sh test       # build, then run the full ctest suite
./build.sh clean      # wipe build/ and rebuild
```

**Run the engine** (from `build/` — plugin paths resolve relative to the working directory):

```bash
cd build
# end-to-end demo: file → decode → motion → detect, + recording, served on a worker socket
./zm-core --pipeline ../pipelines/e2e_file_cascade.template.json \
          --socket /tmp/stream_1.sock --monitor-id 1

# watch the worker socket with the reference consumer
./wl_dump /tmp/stream_1.sock 7      # prints Hello / Media / Event / Stats
```

**Windows** (MSVC + vcpkg, x64) builds every plugin; add `mosquitto` and `curl` to the vcpkg
packages, and `-DZM_WITH_DIRECTML=ON` for GPU detection on any DX12 GPU. `win-build.bat` does a
Debug build and runs the tests. To install, run `packaging\windows\install-zmnext.ps1` from an elevated prompt:
it builds Release, installs a self-contained folder to `C:\Program Files\zm-next` (each plugin
carries its own DLLs), creates `C:\ProgramData\zm-next` for worker sockets with a locked-down ACL,
and finishes with a smoke test that loads every plugin. `-ServiceAccount` grants zm-api's account
access to the socket folder; `-Model` copies an ONNX model in and checks DirectML runs it. Run
`Get-Help .\packaging\windows\install-zmnext.ps1 -Full` for the rest.

**Linux packages** are built by `packaging/linux/build-packages.sh`, run in a
clean container of the system they are for. It builds against that system's own FFmpeg and writes
`.deb`, `.rpm` or Arch packages to `dist/<system>`:

```bash
docker run --rm -v "$PWD":/src:ro -v "$PWD/dist":/out ubuntu:24.04 /src/packaging/linux/build-packages.sh
sudo apt install ./dist/ubuntu-24.04/zm-next_*.deb ./dist/ubuntu-24.04/zm-next-plugins-ai_*.deb
```

| Package | What is in it |
|---|---|
| `zm-next` | `zm-core`, `zm-redact`, the plugins that need no ONNX Runtime, and a drop-in that points zm-api at `/usr/lib/zm-next/zm-core` |
| `zm-next-plugins-ai` | The detectors and ONNX Runtime. Models are not included. In `/usr/share/zm-next`, `fetch_detectors.sh` downloads detectors and `fetch_ced.py` the sound model. |
| `zm-next-dev` (`zm-next-devel` as an rpm) | The plugin dev kit ([sdk/README.md](sdk/README.md)) |

FFmpeg is not in the packages. They use the one ZoneMinder uses on that system, 6.1 or later: the
distribution's on Debian, Ubuntu and Arch, RPM Fusion's on Rocky and Fedora (with EPEL and CRB on
Rocky), Packman's on openSUSE. The last three matter because those distributions' own FFmpeg
cannot decode H.264 or H.265 in software. Ubuntu 22.04 has FFmpeg 4.4 and gets no packages.

For an NVIDIA GPU there is a second build, for Ubuntu 24.04 so far. `CUDA=1` makes it:

```bash
docker run --rm -e CUDA=1 -v "$PWD":/src:ro -v "$PWD/dist":/out ubuntu:24.04 /src/packaging/linux/build-packages.sh
sudo apt install ./dist/ubuntu-24.04-cuda/zm-next-cuda_*.deb ./dist/ubuntu-24.04-cuda/zm-next-plugins-ai-cuda_*.deb
```

`zm-next-cuda` and `zm-next-plugins-ai-cuda` take the place of `zm-next` and `zm-next-plugins-ai`:
installing them removes those. They add decode on NVDEC and detection on the GPU in
`decode_detect`, `zm-infer`, and ONNX Runtime's GPU release. The CUDA 12 and cuDNN 9 libraries are
dependencies, so [NVIDIA's apt repository](https://developer.nvidia.com/cuda-downloads) has to be
set up first; apt says which library it cannot find when it is not. The NVIDIA driver is not a
dependency. The same `zm-next-dev` serves both builds.

Everything lives under `/usr/lib/zm-next`; a plugin from another author installs its folder into
`/usr/lib/zm-next/plugins-third-party`. `zm-next` provides `zm-next-plugin-abi-1`, which every
plugin package depends on, so the package manager refuses a plugin built for another plugin ABI.
Installing or upgrading a package restarts nothing: a worker uses what is installed when it next
starts. `packaging/linux/test-packages.sh` installs the packages on a clean system and uses them;
CI builds and tests them on Debian 13, Ubuntu 24.04 and 26.04, Rocky 9 and 10, Fedora 45, openSUSE
Tumbleweed and Arch.

## 🧱 A pipeline is just JSON

Pipelines are declarative trees of plugin nodes — `id`, `kind` (resolves to `plugins/<kind>/<kind>.dylib`),
a `cfg` object, an optional `queue_depth`, and `children`:

```jsonc
{
  "root": true,
  "plugins": [
    { "id": "capture", "kind": "capture_file",
      "cfg": { "path": "/tmp/clip.mp4", "realtime": true },
      "children": [
        { "id": "decode", "kind": "decode_ffmpeg", "cfg": { "output_format": "rgb24" }, "queue_depth": 8,
          "children": [
            { "id": "motion", "kind": "motion_gate", "cfg": { "frame_width": 1280, "frame_height": 720 },
              "queue_depth": 4,
              "children": [
                { "id": "detect", "kind": "detect_onnx", "cfg": { "model_path": "yolo.onnx" }, "queue_depth": 2 }
              ] }
          ] },
        { "id": "store", "kind": "store", "cfg": { "mode": "continuous", "root": "/data/rec" }, "queue_depth": 120 }
      ] }
  ]
}
```

`queue_depth` is the load-handling knob: small (2–4) for low-latency detectors that should always
work the freshest frame, large (~120) for recorders that must not drop.

## 🔭 The worker socket

One Unix-domain socket per monitor, speaking the canonical binary stream-socket protocol
(`core/include/zm/stream_socket_protocol.hpp`) — byte-compatible with the ZoneMinder `zmc` producer
and the Rust control plane's consumer. Each message is a 24-byte little-endian header
(`length · version · type · stream · flags · sequence · generation · pts_us`) followed by its
payload: raw Annex-B for `Media`, a TLV list for `Hello`/`Event`. The media payload rides alongside
the header (`writev`, refcounted) — never copied per consumer.

- **server → client:** `Hello` (per-stream codec params, replayed on connect) · `Media` · `Keyframe`
  · `Stats` (per-consumer, drop accounting) · `Event` (lifecycle / health / **detection** / VLM
  description) · `Bye`
- **client → server:** `Subscribe` (video / audio / events) · `Command` (`stop`/`status`/…, answered
  by `Response`) · `Talkback` (two-way audio to the camera)

## 🧪 Testing

```bash
ctest --test-dir build --output-on-failure        # all suites
ctest --test-dir build -R WorkerLinkTest           # one suite by name
ctest --test-dir build -R IntegrationSmoke         # end-to-end pipeline smoke
```

**35 suites** cover the core (`EventBus`, `PluginManager`, `PipelineLoader`, `StageRunner`,
`WorkerLink`), every plugin's pure logic, and a process-level **integration smoke test** that drives
the built worker through baseline / HEVC / loop-replay / segment-rotation / dead-input / audio
scenarios and asserts decode, recording, and socket behavior. The integration test skips itself
gracefully when FFmpeg isn't on the host. See **[docs/End_To_End_Proof.md](docs/End_To_End_Proof.md)**.

## 📚 Documentation

| Doc | What it covers |
|---|---|
| [End_To_End_Proof.md](docs/End_To_End_Proof.md) | The runnable proof + `wl_dump`, and the bugs it surfaced |
| [Plugin_Config_Reference.md](docs/Plugin_Config_Reference.md) | Every plugin's JSON config keys |
| [AI_Architecture.md](docs/AI_Architecture.md) | The detection/VLM tier and runtime choices |
| [GPU_Pipeline.md](docs/GPU_Pipeline.md) | Zero-copy decode → motion → inference on CUDA, Apple Metal/ANE, VAAPI/Vulkan; measured gate numbers |
| [Redacted_Export.md](docs/Redacted_Export.md) | `zm-redact`: a copy of a recording with people, faces, plates or vehicles covered |
| [Performance.md](docs/Performance.md) | Every measured performance number: date, commit, hardware, method |
| [Worker_Control_Protocol.md](docs/Worker_Control_Protocol.md) | Proposal: authenticated worker hello, schema-validated configure, typed status and zm-api-independent worker lifetime |
| [Motion_Architecture.md](docs/Motion_Architecture.md) | Modular `zones → motion → output` design |
| [Two_Way_Audio.md](docs/Two_Way_Audio.md) | Talkback to camera speakers |
| [ONVIF_Integration.md](docs/ONVIF_Integration.md) | Discovery / camera management (a control-plane concern) |
| [Plugin_Logging_Standards.md](docs/Plugin_Logging_Standards.md) | Logging + event helpers for plugins |
| [sdk/README.md](sdk/README.md) | Writing a plugin outside this tree: the dev kit, the template plugin, `zm_plugin()` |

## 🛠️ Repository layout

```text
core/        the engine library (libzmcore) + WorkerLink + tests
  include/zm_plugin.h                  the plugin ABI — core <-> every plugin
  include/zm/stream_socket_protocol.hpp  the worker-socket wire protocol (the worker contract)
plugins/     one directory per plugin (builds name.dylib, PREFIX "")
pipelines/   declarative pipeline graphs (*.template.json are tracked)
tools/       wl_dump (a ~100-line reference worker-socket consumer), speed_calibration.html (road calibration for vehicle_speed)
tests/       integration smoke test
docs/        architecture & reference docs
src/         zm-core.cpp — the per-monitor worker entry point; zm-redact.cpp — redacted copies of recordings
```

## 🗺️ Status & roadmap

ZM-Next is under active development. The capture → decode → motion → detect → track → record pipeline,
the per-stage threading, and the canonical worker-socket contract are implemented and validated
end-to-end. The **GPU zero-copy path is validated on Linux/NVIDIA** (RTX 50-series: NVDEC decode →
on-GPU motion gate → on-GPU YOLO → OC-SORT + OSNet ReID, cross-camera dynamic batching through a
shared inference engine) **and on Apple silicon** (M4 Pro: VideoToolbox → Metal motion gate → CoreML
on the Neural Engine; the gate drops 78% of frames on a 4K night-street clip and cuts the worker from
33% to 6% CPU). AudioSet audio classification runs on the live stream. On the horizon: hardening for daemon supervision
(watchdog/liveness, `SO_PEERCRED` access control, per-stage health metrics), the ONNX Runtime TensorRT
EP (fp16/INT8), and per-camera cutover alongside legacy `zmc`/`zma`.

## 📄 License

**Dual-licensed**, in line with the rest of the stack (`zm-api`):

- **AGPL-3.0** — free and open source. If you run a modified version as a network service, the AGPL
  requires you to make your source available to its users.
- **Commercial license** — for use in proprietary/closed products without the AGPL's network-copyleft
  obligations. Contact the maintainer for terms.

A successor to [ZoneMinder](https://github.com/ZoneMinder/zoneminder), carrying forward its
copyleft lineage. (`LICENSE` / `LICENSE-COMMERCIAL` files formalize the above.)

---

<div align="center">
<sub>Built on FFmpeg · ONNX Runtime · Boost.Interprocess · GoogleTest</sub>
</div>
