# Plugin Configuration Reference

**Machine-readable:** 16 plugins ship `plugins/<kind>/<kind>.schema.json` (JSON Schema with types,
defaults, ranges and secret markers), checked against the source by `tools/check_plugin_schemas.py`.
Where a schema and this page disagree, the schema is closer to the code. A running worker returns
them with the `describe_plugins` command.

## Known config problems (found writing the schemas, 2026-09-14)

Not fixed yet. Each was read from the source; the `zones` one was also reproduced by compiling it.

- **zones can't load zones in the documented shape.** `zones_start` passes the `zones` array to a
  loader that looks for a `zones` key inside it, so a plain `"zones": [...]` loads nothing. Zones
  load only as `"zones": {"zones": [...]}` with PascalCase keys (`Id`, `Name`, `Coords`,
  `MinBlobs`...). camelCase keys in that nested shape give a zone with no polygon and a Boost R-tree
  assertion abort.
- **motion_pixel_diff never uses zones.** Its zone parser is never called, so `zone_aware` has no
  effect and `zone_motion` events are never published. `enable_filtering` is read but unused.
- **decode_detect vs detect_onnx name the same motion settings differently:** `motion.downsample` /
  `motion.pixel_threshold` / `motion.min_cells` vs `motion_downscale` / `motion_threshold` /
  `motion_min_changed`.
- **encode_ffmpeg's `stream_filter` is a single integer** (-1 = all), not an array like every other plugin.
- **Unknown enum values can silently fall back** instead of failing, e.g. `privacy_mask.mode`
  becomes black for anything other than `blur` or `pixelate`.
- **Missing required settings start a plugin that does nothing:** `detect_onnx` without
  `model_path` runs as a pass-through, and `output_webhook` without `url` posts nothing.
- **Read but unused:** `capture_rtsp_multi.retry_delay_ms` (the reconnect policy sets the delay),
  `decode_ffmpeg.hw_decode` (`hwaccel` is the working key), `motion_pixel_diff.enable_filtering`.
- **Not documented below:** `review_export` (see its schema), and
  `detect_onnx`'s motion / shared-engine keys and `ep: "cuda"`.

## Overview

Every plugin is configured via the JSON object on its pipeline node (`"config"`,
or `"cfg"`), passed to the plugin's `start()` as a JSON string. All keys are
optional with the defaults shown. Common keys:
- `queue_depth` (node-level, any stage): bounded input-queue depth for the stage's
  own thread (default 16). When full, decoded frames drop the oldest; compressed
  video queues at least 64 packets (up to 16 MB) and then drops whole groups of
  pictures, so what is left still decodes. Use a small value (2–4) for
  low-latency detectors and a large value (e.g. 120) for recorders that shouldn't
  drop. Each non-input plugin runs on its own thread, so a slow stage drops its
  own backlog instead of stalling capture, recording, or sibling branches.
- `worker_stream` (node-level, input node only): the capture `stream_id` sent to
  the worker socket. The socket carries one video and one audio stream, so when a
  capture emits several (say a camera's main stream as 0 and its sub stream as 1)
  only this one reaches zm-api; every stream still reaches the input's children.
  Absent = the first stream seen, with a warning in the log when another appears.
  It can also name an encoder's `output_stream_id`; the socket then carries that
  encoder's video and none of the capture's (no audio yet in that case).
- `allow_unmasked_live` (node-level, input node only): see **privacy_mask**.
- `stream_filter`: array of stream ids; empty/absent = all streams. `decode_ffmpeg`,
  `decode_detect` and `store` take one stream each (at most one id), since a
  decoder or a recording holds one picture size. Without it the decoders take the
  camera's smallest stream and `store` its largest. They wait up to 5 s for every
  stream of the camera to connect before choosing, and move if a better one comes
  later. `store` records what arrives during the wait; detection starts after it.
- **Several streams from one camera.** The usual layout records the main stream
  and analyses the sub stream, so only the small one is decoded. This is what
  happens without the `stream_filter`s too; set them to choose otherwise:

  ```
  capture_rtsp_multi   streams: 0 = main, 1 = sub
  ├─ store             stream_filter [0]   records main, compressed, never decoded
  └─ decode_ffmpeg     stream_filter [1]   decodes sub
     └─ motion_pixel_diff → detect_onnx
  ```

  A trigger is about the camera, not one stream: `store` records on motion or
  detection from any stream, so an alarm found on the sub stream records the
  main. To analyse both streams, add a second decode node with its own children.
- `frame_width` / `frame_height`: required by plugins that read decoded pixels
  (the frame header has no dimensions), set to the decoder's output size.
- **Box coordinates.** Every event with boxes (`detection`, `tracked_detection`,
  `pose`, `segmentation`, `lpr`, `face`, `alert`, a fall `analytics` event, and
  decode_detect's `motion` regions) carries `frame_w`/`frame_h`: the size of the
  frame its `bbox`, keypoints and polygons are in. Detection usually runs on
  the sub stream, so scale by `video_w / frame_w` and `video_h / frame_h` to
  draw over the main stream. Zones given in pixels (not `percent`) are in the
  analysed frame's pixels too.
- `ep`: ONNX execution provider — `"cpu"` (default), `"coreml"`, `"cuda"` (a
  `-DZM_WITH_CUDA` build), `"dml"` / `"directml"` (Windows, a `-DZM_WITH_DIRECTML`
  build; runs on any DX12 GPU) or `"openvino"` (detect_onnx; Intel GPU, NPU or CPU,
  chosen by `openvino_device`, default `"GPU"`). On Windows, build against an
  ONNXRUNTIME_ROOT from `packaging/windows/fetch-onnxruntime.ps1 -DirectML -OpenVINO`
  to get both `dml` and `openvino` in one build. Measured on an Arc 140T / Core
  Ultra 7 255H running yolo26n on a 640x360 camera at 18 fps, zm-core's CPU use
  was: `dml` 19%, `openvino` GPU 38%, `openvino` NPU 24%, `cpu` 84% (and it
  couldn't keep up). `openvino` CPU keeps up but uses about 3.7 cores
  unless `threads` is set. Prefer `dml`
  on the GPU, and the NPU when the GPU is busy with other work.

## Inputs
- **capture_rtsp_multi** — `streams` (or single `url`); per stream `url`,
  `stream_id`, `username` / `password` (kept out of the URL, logs and events),
  `transport` ("tcp"), `hw_decode` (false), `forward_audio` (true),
  `max_retry_attempts` (-1 = forever; counts consecutive failures),
  `read_timeout_ms` (10000: a camera that doesn't answer, or sends no video, for
  this long is disconnected and tried again). Frame times count from when the
  capture started, on all its streams, so they can be compared between streams:
  they carry on by the time that really passed when a camera reconnects or its
  clock is set, with sound and picture kept in step. Network
  failures back off 1 s → 30 s; a 401/403 backs off 60 s → 15 min so a wrong
  password can't lock the camera account. Publishes `connection_failed` /
  `connection_restored` / `capture_failed` / `capture_resumed` (canonical codes
  0x0101/0x0102/0x0105/0x0106) on transitions and `stream_auth_failed` (0x0402)
  per rejected login. (`retry_delay_ms` is parsed but the backoff above governs.)
- **capture_file** — `path` (required), `stream_id` (0), `loop` (true),
  `realtime` (true), `forward_audio` (true). When it stops reading it publishes `input_ended` with the
  number of video `frames` it sent and an `error`, empty at the end of the file.

## Decode / Encode (codec + hardware configurable)
- **decode_ffmpeg** — input codec is **auto-detected** from the capture plugin's
  StreamMetadata of the stream it decodes (so H264/HEVC/etc. cameras just work).
  It decodes one stream: `stream_filter` names it (`[1]`), else the camera's
  smallest; others are skipped. `codec` is an OPTIONAL
  override ("h264" | "hevc"/"h265" | "mjpeg" | "av1" | "vp8"/"vp9", or any FFmpeg
  decoder name; only set it to force a codec). `output_format`
  ("yuv420p" | "rgb24" | "gray"), `scale` ("orig" | "720p" | "WxH"), `threads`
  (0), `hwaccel` ("none" | "auto" | "cuda" | "videotoolbox" | "vaapi" | "qsv" |
  "d3d11va"/"dxva2"): decode on the GPU, then download to CPU so every downstream
  plugin gets normal pixels; falls back to software if the device is unavailable.
  `gpu_output` (false) emits CUDA / VideoToolbox frames, and software frames with
  `hwaccel` "none", as descriptors instead. Those are only valid inside the decoder's own `on_frame` call, so don't
  set it in a pipeline (a queued child reads a freed frame); `decode_detect` sets
  it for its internal decoder. For zero-copy detection use `decode_detect`.
  `flush_on_stop` (false) passes on the pictures the decoder still holds when it stops, for work on a
  recording.
- **decode_detect** — fused hardware decode + on-GPU motion gate + detect in one
  synchronous stage (see `docs/GPU_Pipeline.md`). `model_path`, `model_format` ("auto") and
  `input_size` (640) as under [Detector models](#detector-models),
  `conf_threshold` (0.25), `hw` ("auto" | "cpu" | "cuda" | "metal" | "vaapi" |
  "vulkan" | "openvino"; `cpu` decodes in software and needs `infer_endpoint`;
  auto picks `cpu` when `infer_endpoint` is set and the stream is 1280x720 or
  smaller, otherwise the platform's GPU backend, and sets the inner decoder's
  hwaccel to match), `roi_motion` (false; true = run the gate and infer only on
  frames/regions that moved), `motion_events` (false; with `roi_motion`, publish
  a `motion` event with `regions` and `zones` for each frame the gate fires on,
  so motion alone raises the alarm and triggers recording, as Modect does),
  `max_fps` (5; most frames per second to check, ZoneMinder's
  AnalysisFPSLimit; 0 = every frame; every frame is still decoded), `still_after` (30; seconds an object must be seen in one place, such as a parked
  car, before its detections carry `"still": true`; a detection event in which
  everything is still raises no alarm and starts no recording; 0 = off),
  `confirm_looks` (1 = everything counts at once; in how many pictures an object must be found, each
  near where it was in the one before, and move, before it counts; a vehicle where one was found
  parked must go on the same way, because the box can jump between parked cars; a person who stays counts after 3 s
  without moving; something whose longer side is under 1/36 of the picture's shorter one, 30 pixels in
  1080p and 60 in 4K, never counts, except a person who has moved; until then its detections carry
  `"tentative": true` and are treated like still ones; when the movement stops before that, the same
  place is looked at again; something that crosses the picture in fewer looks never counts, so with a
  `max_fps` of 1 or 2 a fast car needs a lower number; 3 is a good value, see
  [Performance](Performance.md#false-alarms-and-confirm_looks)), `motion` (gate tunables, every key optional, the same for
  every backend): `multi_region` (true, unless `min_cells` is set and this is not; one region per
  mover: a group of touching cells that changed, which counts when there was one near it in the look
  before too, or at once when it is large. false: one box around everything that changed),
  `min_cells` (with movers the size of one, 2 to 4 cells by picture size; for the one box the cells
  that must change in the whole picture, max(8, cells/400); see
  [Performance](Performance.md#who-the-motion-gate-sees)), `downsample` (cell size px, 8; with movers
  height/120 in a picture below 960 lines), `pixel_threshold` (per-cell luma diff, 25),
  `luma_jump` (ignore a picture whose mean brightness jumps by more than this, off),
  `max_regions` (8; parts of a picture the detector looks at, each its own inference. Movers that are
  close share one, and with too many the closest do), `persist_frames` (1; consecutive
  frames the gate must fire on before it counts. A small mover needs two looks anyway), `self_tune` (false; the detector adjusts `min_cells`: up
  while the gate fires and inference finds nothing that moved, down when a
  full-frame inference every `probe_interval` (5) seconds of quiet finds
  something the gate missed; sets `persist_frames` to 3 unless given).
  `class_names` (labels by class id;
  empty = COCO-80, set it for any other model), `class_filter` ([ids]),
  `stream_filter` (one stream, as for decode_ffmpeg), `codec` (override), `decode_path` (inner decode_ffmpeg
  library; defaults to the one in the plugins folder beside `zm-core`). Logs
  `decode_detect stats` (frames/gated/infers/detections/zone_gated/zone_dropped/held/probes/gate_scale)
  every 250 frames and on stop.
  `zones` (array, default none): ZoneMinder zones, each `{name, type, points,
  units, min_pixel_threshold}`. `points` is `[[x, y], ...]` in source pixels, or
  in 0-100 percent of the frame with `units: "percent"` (ZoneMinder 1.37 and
  later store zones that way). How each ZoneMinder type maps:

  | Zone type | Effect on motion regions and detections |
  |---|---|
  | Active, Inclusive, Exclusive | Only what overlaps one of these counts. With none configured the whole frame counts. |
  | Inactive | Anything centred inside is dropped, whatever else it overlaps. |
  | Preclusive | Motion touching one suppresses the whole frame. |
  | Privacy | Ignored here; `privacy_mask` handles it. |

  Each reported detection carries a `zones` list naming the counting zones it
  overlaps. The lowest `min_pixel_threshold` among the counting zones becomes
  the gate's `pixel_threshold` unless `motion.pixel_threshold` is set. Not
  mapped: Exclusive is treated as Active, and the per-zone alarm pixel, filter
  and blob limits have no equivalent, because the gate works on a cell grid
  and not per-pixel blobs.
- **encode_ffmpeg** — `output_stream_id` (-1; the stream id of the encoded
  packets and their `StreamMetadata`. Give it an id the capture does not use
  and name that id in a `store`'s `stream_filter` and in `worker_stream`.
  Required below a `privacy_mask`. -1 keeps the input's id, which the camera's
  own stream also has. While the encoder doesn't work, a `worker_degraded` event says so and
  pictures are dropped; with -1 they go on as they came), `output_audio` (false; with `output_stream_id`, sends the
  encoded stream's sound out under that id too, so recordings and live view have
  sound. Stages below this one then get the sound under the new id only), `codec` (output: "h264" | "hevc"/"h265", default "h264"),
  `hwaccel` ("none" | "nvenc" | "videotoolbox" | "vaapi" | "qsv" | "amf") which
  resolves to the encoder (e.g. h265+nvenc → `hevc_nvenc`); `encoder` (explicit
  FFmpeg encoder name, overrides codec/hwaccel); `bitrate` (4000000), `gop` (50),
  `fps` (0 = µs clock), `preset` ("veryfast"), `tune` ("zerolatency"),
  `frame_width`/`frame_height`, `stream_filter`. (HW encoders use NV12 input;
  vaapi/qsv may need a hw frames context — future.)

## Pre-filter / motion
- **motion_gate** — `downscale` (4), `pixel_threshold` (20),
  `min_changed_pixels` (0 = something that moves, however small a part of the picture, looked for 5
  times a second; a number is how many samples must change in the whole picture), `cooldown_frames` (15), `gate` (true),
  `frame_width`/`frame_height`, `stream_filter`, and:
  - `background_seconds` (0 = off; only with a `min_changed_pixels` of your own): also compare each
    picture with an average of about the last this many seconds. Against the picture before alone,
    someone small or slow never opens the gate then.
  - `probe_interval` (0 = never; seconds): let a picture through this long after the last one, though
    nothing moved. Use it with the detector's `still_after`, or a parked car is reported each time.
    With the detector's `confirm_looks` the gate also stays open for `cooldown_frames` when a
    detection event says `"look_again": true`.
  - `motion_events` (true): false publishes no `motion` events, so movement alone raises no alarm and
    starts no recording.
- **zones** — zone definitions (ZoneMinder-format: `coords`, `type`,
  thresholds, ...).
- **motion_pixel_diff** — `frame_width`/`frame_height`, `out_width`/`out_height`,
  pixel/blob thresholds, zone-aware options.
- **privacy_mask** — obscures regions in decoded RGB24, gray or YUV420P frames,
  never the caller's buffer. It masks only what flows through it: it must sit
  below a decoder, and a recording of the masked picture needs `encode_ffmpeg`
  and then `store` below it (`configure` rejects other placements). A `store`
  directly under the capture still records the camera's own unmasked packets,
  and so does live view, which takes its video from the capture. A frame it
  cannot mask (a GPU surface) is dropped unless `on_size_mismatch` is "pass". `units` ("pixels" | "percent"; percent regions land in the
  same place on any stream or resolution), `frame_width`/`frame_height` (only
  needed when no `decode_ffmpeg` upstream announces the frame size in a
  `DecodedFormat` event), `on_size_mismatch` ("black" | "pass"; a frame whose
  size cannot be worked out is blacked out whole unless this is "pass"), `mode` ("black" |
  "blur" | "pixelate"; pixelate is the usual choice for identities),
  `blur_size` (16; blur radius or pixelate block px), `stream_filter`.
  Static: `regions` (array of polygons `[[x,y],...]`); place right after decode
  so detection never sees them. Dynamic: `dynamic` object masks what detectors
  found on each frame; place **downstream** of the detectors and before
  encode/store/output (detectors publish before forwarding, so the boxes for a
  frame arrive before the frame). Keys: `enabled` (true), `sources`
  (["detection","tracked_detection","face","lpr"]), `classes` (["person"],
  labels taken from detection events; empty = all), `min_confidence` (0.25,
  detections only; faces and plates are always masked), `padding` (0.15 of box
  size per side), `hold_ms` (400; reuse boxes from frames this close, covering
  skipped or missed detections), `person_region` ("body" | "head"; head masks
  the top `head_fraction`, 0.3, of person boxes). Logs `privacy_mask stats`
  (frames/masked/boxes) every 500 frames and on stop. A frame the detectors
  miss for longer than `hold_ms` passes unmasked. `plan` names a file with the
  boxes to cover on each frame of a recording; a frame the file leaves out is
  covered whole. `zm-redact` writes it, see `docs/Redacted_Export.md`.

  **Prefer masks drawn by the camera** (`docs/ONVIF_Integration.md`): every
  stream then arrives masked and nothing here has to decode or encode. Use this
  plugin for cameras that cannot mask, and for masks that follow people, faces
  or plates.

  A masked recording and live view (`pipelines/privacy_recording.template.json`):

  ```
  capture (worker_stream: 100)
    -> decode_ffmpeg -> privacy_mask -> encode_ffmpeg (output_stream_id: 100)
         -> store (stream_filter: [100])
  ```

  This costs a decode and an encode per camera, running all the time, and the
  picture is at the encoder's quality, not the camera's. Recordings and
  live view of such a monitor have sound only with `output_audio`.

  Once a pipeline has a `privacy_mask`, `configure` refuses to let unmasked
  video out by accident:
  - a `store`, a `store_snapshot`, or an `lpr` with `log_dir` set, that is not
    below the mask is an error, unless
    its `allow_unmasked` is true (an unmasked evidence copy, kept on purpose);
  - `worker_stream` must be the `output_stream_id` of an encoder below the
    mask, unless the input node sets `allow_unmasked_live: true`;
  - an encoder below the mask must set `output_stream_id`, and a `store` below
    it must name that id in `stream_filter`.

  Not covered: `review_export` cutouts and anything an output plugin sends
  (webhook or MQTT snapshots) come from wherever those nodes sit.

## Detector models
`detect_onnx`, `decode_detect` and `zm-infer` read these ONNX models. They tell them apart by their inputs, outputs and metadata, and
the log says which kind was found.

| `model_format` | Models | Outputs | Picture it wants |
|---|---|---|---|
| `nms_free` | YOLO26 with its end-to-end head | one, `[1,N,6]` | RGB, 0 to 1 |
| `d_fine` | D-FINE, and RT-DETR or DEIM exported the same way | labels, boxes and scores; the picture size is a second input | RGB, 0 to 1 |
| `rf_detr` | RF-DETR detection (`model.export()`) | `dets` and `labels` | RGB, ImageNet mean and deviation, or those in the file's metadata |
| `yolox` | YOLOX 0.1.1 and newer, with or without `--decode_in_inference` | one, `[1,cells,5+classes]` | BGR, 0 to 255 |
| `yolox_imagenet` | YOLOX 0.1.0 and older; never chosen by `auto` | the same | RGB, ImageNet mean and deviation |

- `model_format`: "auto" unless the log says `cannot tell how to read this model`, or for
  `yolox_imagenet`, which looks the same as `yolox` from outside.
- `input_size` must be the size the model was exported for. A mismatch stops the model from loading
  and the log gives the right number. `tools/fetch_detectors.sh` lists it for each model it makes.
  The Linux packages have the script in `/usr/share/zm-next`.
- `conf_threshold` depends on the kind of model. The default of 0.25 suits YOLO26 and YOLOX S. Use about
  0.5 for D-FINE and YOLOX Tiny and 0.4 for RF-DETR, which otherwise report many things that aren't
  there. The measurements are under [Detector models](Performance.md#detector-models).
- Class ids are 0 to 79 in COCO order for every COCO model. RF-DETR's own ids run from 1 to 90; they
  are renumbered before `class_filter` and `class_names` apply.
- YOLOX needs its duplicates removed (IoU 0.65); the others don't make any.
- The YOLOX files its project publishes take one picture at a time. That works with `zm-infer`'s
  default `--max-batch 1` but not with a larger one.
- The `vulkan` backend runs its own YOLO model through ncnn and ignores `model_format`.

## Detect / recognize
- **detect_onnx** — `model_path`, `model_format` ("auto") and `input_size` (640) as under
  [Detector models](#detector-models), `conf_threshold` (0.25),
  `class_filter`, `class_names` (COCO-80), `frame_width`/`frame_height`, `ep`,
  `stream_filter`. `tiles` (1): 2 also looks at four overlapping parts of the picture, which finds
  smaller objects and takes five times as long (host memory frames only). `threads` (1) per look; for
  OpenVINO on the processor only when it is set, as without it OpenVINO takes every core it finds.
  `low_priority` (false) lets recording, encoding and live view go first when the processor is busy:
  the detector then looks at fewer pictures. It covers the stage's thread and those of ONNX Runtime
  and OpenVINO. It can't help under a CPU quota such as `docker run --cpus`; use
  `--cpuset-cpus` there.
  `max_fps` (0 = every picture; the most pictures looked at each second, per stream; the others are
  passed on and cost no inference), `still_after` (0 = off; as in `decode_detect`, whose default is
  30), `confirm_looks` (1; as in `decode_detect`) and `zones`, which take the same list and mean the same as in `decode_detect`, except that:
  - pixels are those of the picture this stage gets (`frame_width` by `frame_height`), so `percent`
    is the safer unit;
  - a Preclusive zone and `min_pixel_threshold` need `roi_motion`, which only works on pictures kept
    on an NVIDIA GPU. Behind a `motion_gate` they do nothing: the gate says that something moved,
    not where. For the same reason movement outside the zones still starts a look, but what the look
    finds outside them is dropped.

  ReID (appearance embedding for the tracker): `reid` (false);
  `reid_model_path` (optional OSNet-style ONNX — when set, emits a learned
  embedding per box, else falls back to an HSV colour histogram),
  `reid_input_w` (128) / `reid_input_h` (256).
- **detect_openvocab** — `model_path`, `prompts` (class names baked into export),
  `input_size`, `conf_threshold`, `frame_width`/`frame_height`, `ep`,
  `stream_filter`.
- **detect_pose** — `model_path`, `input_size`, `conf_threshold`,
  `iou_threshold` (0.45), `keypoint_names` (COCO-17), dims, `ep`, `stream_filter`.
- **detect_seg** — `model_path`, `input_size`, `conf_threshold`,
  `iou_threshold` (0.45), `mask_dim` (32), `num_classes`, `class_names`,
  `mask_format` ("polygon" | "none"), dims, `ep`, `stream_filter`. `zones` as in `detect_onnx`, by
  the object's box and not its outline; Preclusive zones do nothing. `confirm_looks` (1) as in
  `decode_detect`.
- **recognize_face** — `detector_model_path`, `embedder_model_path`,
  `gallery` (`[{name, embedding[]}]`), `match_threshold` (0.5), `conf_threshold`,
  `embed_size` (112), `embed_mean` (127.5), `embed_scale` (128), dims, `ep`.
- **lpr**: reads licence plates. `detector_model_path` and `ocr_model_path` are required;
  `ep` ("cpu"), `find_in` ("vehicles" | "frame"), `formats` ([]), `line` ([]), `watchlist` ([]),
  `conf_threshold` (0.4), `log_dir` (""), `keep_days` (30), `allow_unmasked` (false), dims
  (0 = from the decoder), `stream_filter`.

  It goes below the tracker and a decoder (`pipelines/lpr.template.json`), and takes yuv420p or rgb24:

  ```
  capture -> decode_detect -> tracker (class_gated: false) -> decode_ffmpeg -> lpr
  ```

  - `find_in: "vehicles"` looks inside each tracked car, truck, bus or motorcycle. Use `"frame"` for
    a camera zoomed in so far that it never sees a whole vehicle; it needs no detector or tracker but
    searches about 16 tiles of a 4K frame each time, so run it on a GPU.
  - `formats` lists the plate layouts to expect, 9 for a digit and A for a letter (`"9AA9AA"`), or the
    set `"au-vic"` (`9AA9AA` and `AAA999`, cars and trucks; add your own for trailers and
    motorcycles). It settles lookalikes such as 0 and O. A plate that fits none, such as a custom
    one, is reported as doubtful.
  - `line`, `[[x, y], [x, y]]` in percent of the picture, is a line across the road. With it a vehicle
    is recorded when its middle crosses the line, or when its plate is certain. Use it on a busy
    road, where trees, poles and other cars hide a vehicle and it may otherwise be recorded in
    pieces. Put it where vehicles are in full view and no one parks.
  - Events: `plate_read` as soon as a vehicle's plate is certain; `plate_pass` once when the vehicle
    has gone (3 seconds after a moving one was last seen, in case a pole or tree hides it); and `lpr` for each frame with every plate in it, read or not, for `privacy_mask` and
    `overlay`. A parked car is reported once, and again when it drives off.
  - The same plate again within 30 seconds is the same event and is not sent twice. A doubtful plate
    that differs in one character counts as the same. If the doubtful one came first, the certain
    `plate_pass` names it in `replaces_visit`.
  - A plate is `confident` only when each of its characters was seen in at least 5 separate frames,
    so one frame never decides. A vehicle in view for fewer is `doubtful` at best.
  - The first `plate_read` may come from a far view. If closer views change the plate, it is sent
    again with the earlier plate in `replaces`.
    Where a wrong plate matters, wait for `plate_pass`.
  - `result` is `confident`, `doubtful` (text given, may be wrong) or `unreadable` (no text). A plate
    at least 50 pixels wide with one character in dispute, such as M or W, is `doubtful`. A
    `watchlist` plate is marked in both. Don't open a gate on a plate alone: plates can be copied.
  - `log_dir` keeps one JSON line per vehicle in a file per day, with a picture of the plate and the
    vehicle, for `keep_days` days. These are other people's plates, so check what your local rules
    allow. In a pipeline with a `privacy_mask` it is rejected unless the node is below the mask or
    `allow_unmasked` is true.
  - The camera decides how well this works. Plates need to be about 50 pixels wide or more in the
    picture, 150 where you can get it. At night use infrared and a fast shutter, or plates burn out
    white. The plugin warns in the log when most plates are too small or overexposed.
  - Models tested: `yolo-v9-t-384-license-plates-end2end.onnx` from
    [open-image-models](https://github.com/ankandrew/open-image-models) to find plates, and
    `cct_s_v2_global.onnx` from [fast-plate-ocr](https://github.com/ankandrew/fast-plate-ocr) to read
    them. zm-next ships neither.
- **audio_detect** — `model_path`, `codec` ("aac"), `audio_stream_id` (-1=the first with sound,
  or another once that has sent none for 30 s), `sample_rate` (16000), `window_sec` (1.0),
  `hop_sec` (0.5), `conf_threshold` (0.4), `top_k` (3), `labels` (empty = AudioSet's 527 names if the
  model has that many outputs), `ignore` (["Silence"]; names never reported, spelled as in `labels`,
  [] = none). `input_type` is what the ONNX file takes:
  - `waveform` (default): the sound itself. YAMNet, and the CED files its authors publish.
  - `ced`: CED's spectrogram, `[1, 64, frames]`, for a CED file exported without its front end.
  - `efficientat`: EfficientAT's spectrogram, `[1, 1, 128, frames]`. Its own code outputs logits, so
    export it with a sigmoid. `window_sec` is always at least 10: on 1 to 3 seconds the model
    reports wrong sounds at confidence 1.0.
  - `logmel`: any other spectrogram, set with `n_fft` (512, power of 2), `hop_length` (160),
    `n_mels` (64), `fmin` (0), `fmax` (0=sr/2), `mel_log_offset` (1e-6), `mel_log10` (false) and
    `mel_slaney` (false). `ced` and `efficientat` ignore these and `sample_rate`.

  To use CED, run `tools/fetch_ced.py`, or `/usr/share/zm-next/fetch_ced.py` from the Linux
  packages (Apache-2.0, 11 MB, about 8 ms per 2 s window on one desktop CPU core), and set:

  ```json
  { "model_path": "/path/to/ced-mini.onnx", "window_sec": 2.0, "hop_sec": 1.0 }
  ```

  Two seconds tells sounds apart better than one. Above 10.1 seconds the file fails.
  - In event mode `store` records on every `audio_event` unless you set `trigger_types`. CED also
    names speech and music. To record only some sounds, use a `sound` rule in `analytics_rules` and
    record on `analytics`.
  - The names are in `plugins/audio_detect/audioset_labels.hpp`. Useful ones: `Screaming`, `Shout`,
    `Glass`, `Shatter`, `Smash`, `Gunshot`, `Explosion`, `Fire alarm`, `Smoke detector`,
    `Car alarm`, `Siren`, `Dog`, `Baby cry`.
  - `tools/audio_reference.py` runs the authors' own code on a clip, to compare with.

## Track / analytics / understand
- **tracker** — `iou_threshold` (0.3), `max_age` (30), `min_hits` (3),
  `class_gated` (true), `appearance_threshold` (0=off) / `appearance_weight` (0.3) /
  `embed_alpha` (0.1) for ReID; OC-SORT/ByteTrack: `det_high_thresh` (0.5,
  high/low confidence split; 0 = single-stage), `low_iou_threshold` (0.2),
  `ocm_weight` (0.2). Kalman motion + observation-centric recovery are always on.
  - Something that stood still for 25 frames keeps its `track_id` while passing traffic hides it, for
    as long as it stood there (up to 15000 frames, 10 minutes at 25 fps), even if that is longer than
    `max_age`. If a passing object did take its number, it gets it back once it shows again.
- **analytics_rules** — `rules`: array of
  `{name, type:"intrusion"|"linecross"|"loiter"|"fall"|"sound", polygon|line, direction, seconds, sounds, classes, stream_id}`.
  intrusion/linecross/loiter consume the tracker's `tracked_detection`. **fall**
  consumes detect_pose's `pose` events (needs detect_pose upstream, no extra
  model) and fires once when a person goes from upright to down and stays down
  and still: `seconds` (2.0, down this long), `polygon` (optional; only people
  whose feet are inside), `tilt_deg` (55, torso angle from vertical),
  `aspect` (1.0, bbox w/h), `min_signals` (2 of torso tilt / wide bbox / head at
  or below hips), `keypoint_conf` (0.5), `max_drift` (0.5 bbox heights of
  movement allowed while down; more restarts the clock, so crawling doesn't
  fire), `require_upright` (true; must have been seen upright within
  `upright_window_sec`, 5.0, so someone already lying down doesn't fire).
  Emits `rule_type:"fall"` with `down_sec`, `drift`, `tilt_deg`, `bbox`;
  `track_id` is the rule's own person id. Re-arms when the person is upright again.
  **sound** needs `audio_detect` in the pipeline as well as a tracker. It fires when one of `sounds`
  is heard within `seconds` (5) of a tracked object being in the `polygon` (optional; without one,
  anywhere in the picture), before or after. `sounds` are the exact names `audio_detect` reports and
  `classes` the objects, such as `["person"]`. It fires once, then again only after the sound or the
  last object has been gone for longer than `seconds`. Emits `rule_type:"sound"` with `sound`,
  `sound_confidence` and the object's `label`, `track_id` and `stream_id`. `stream_id` in the rule is
  the picture's stream; a sound counts from any stream of the camera.
  Example: `pipelines/sound_alert.template.json`.
- **vehicle_speed**: how fast each vehicle passes a fixed camera. Consumes `tracked_detection` and
  publishes one `vehicle_speed` event per vehicle per pass, after it has left the measuring zone:
  `kmh`, `margin_kmh`, `direction` ("forward" is towards increasing road x, else "reverse"), `label`,
  `length_m`, `distance_m`, `frames`, `track_id`, `pts_usec`. The speed is the average over the zone.
  - `calibration` (required): `frame` `[w, h]`, `points` `[{image:[x,y], road:[x,y]}]` (road in metres,
    x along the road, at least 4, better 6 or more) and optional `straight_lines` (kerbs or lane lines
    traced in the picture, to correct a wide lens). Open `tools/speed_calibration.html` in a browser to
    make it. The easiest way is your own car: open a clip of it driving past once each way, click where
    its tyres touch the road in about six moments of each pass, and give its wheelbase and the road's
    width. Or click matching points on a camera still and an aerial photo, or type tape measurements.
    Redo it if the camera moves or zooms.
  - `speed_factor` (1): corrects the scale after a drive-past at a known speed (true / reported).
  - `limit_kmh`: adds `limit_kmh` and `over_limit` to each event; slower vehicles are still reported.
    `over_limit` is true only when the speed is over by more than `margin_kmh`.
  - `zone` (the area the points enclose), `classes` (car, truck, bus, motorcycle), `stream_id` (all).
  - `min_frames` (6), `min_distance_m` (3), `max_margin_pct` (15), `calibration_error_pct` (3, part of
    every margin). A pass that falls short is dropped, not guessed; the counts are logged at stop.
    Margins also allow for the detector's box bottom missing the tyres, which matters most for a low camera.

  Any camera angle works as long as the road is flat and a good stretch of it is visible. Needs about
  12 detections a second or more (at 5 a second most cars are missed), and `class_gated: false` on the
  tracker, because a car that is briefly labelled a truck would otherwise be split in two. Without a
  usable calibration it logs an error and passes frames through. Not suitable as legal evidence.
  Example: `pipelines/vehicle_speed.template.json`.
- **describe_vlm** — `provider` ("local"), `server_url`, `model`, `api_key` (see
  "Vision model providers" below),
  `prompt`, `interval_sec` (10), `frame_width`/`frame_height`, `stream_filter`,
  `trigger_types` (e.g. `["detection"]`): when set, the VLM describes a frame
  only after a matching upstream event fires (the YOLO→VLM cascade gate),
  throttled to once per `interval_sec`; empty = legacy fixed-interval.
  Multi-frame + structured output: `frames` (1; >1 sends that many keyframes with
  per-frame timestamps so the VLM reasons over a sequence), `frame_interval_ms`
  (700, spacing of the sampled keyframe ring), `json_output` (false; when true,
  requests a strict JSON schema and emits `threat_level` + `scene_confidence` on
  the event), `max_tokens` (128). Best with a temporally-aware model
  (Qwen3-VL-4B-Instruct). Answers the `describe_now` worker command (see
  "On-demand commands" below).
- **llm_event_review**: asks a vision model about each tracked object that an event names, and
  sums up what the object did once it has gone. `provider` ("local"), `server_url`, `model`,
  `api_key` (see below), `trigger_events` (["alert"]), `classes`, `stream_filter`, `debounce_sec`
  (10, per object), `montage` (true: several moments in one picture), `narrate` (true: the summary),
  `prompt`, `montage_prompt`, `narrator_prompt`, `enable_thinking` (false), `timeout_sec` (30).
  The schema lists the rest.
  - `normal_activity`: what usually happens at this camera, in the person's own words. It is added to
    the prompts.
  - Each `reasoning` event has `text`, `provider`, `model`, `mode` (`single`, `montage` or
    `narrative`) and `rating`: `normal`, `unusual` or `urgent`. Use the rating to sort and label.
    Do not use it to hide anything: small models get it wrong, and a sign held up to the camera can
    try to change it. The plugin publishes every review whatever its rating, and the `alert` event
    goes out before the model is asked. `rating` is missing when the model didn't give a valid one.
  - At most 32 reviews wait for the model. When more arrive, the oldest is skipped with a warning.
  - The summary uses the newest 50 descriptions of the object.

### Vision model providers

`describe_vlm` and `llm_event_review` ask a vision model through the same client
(`plugins/common/vision_provider.hpp`). **The default, `local`, sends pictures only to `server_url`,
which is this computer unless you change it. Every other provider sends pictures from the camera to
that company.** OpenRouter and Hugging Face are routers: they pass the pictures on to whichever
company they pick to run the model.

| `provider` | Format | Models that accept pictures, as named there |
|---|---|---|
| `local` | OpenAI chat | whatever your llama-server, vLLM, Ollama or LM Studio serves |
| `openai` | OpenAI chat, strict structured output | `gpt-5.4-mini`, `gpt-5.6-terra` |
| `anthropic` | Messages API | `claude-haiku-5-5`, `claude-sonnet-5-6`, `claude-opus-5-6` |
| `gemini` | Interactions API | `gemini-helium`, `gemini-4-neon`, `gemini-4-carbon` |
| `openrouter` (router) | OpenAI chat | `qwen/qwen3.5-9b`, `qwen/qwen3-vl-30b-a3b-instruct`, `google/gemma-4-31b-it` |
| `huggingface` (router) | OpenAI chat | `Qwen/Qwen3.5-9B`, `Qwen/Qwen3-VL-30B-A3B-Instruct`, `google/gemma-4-31B-it` |
| `together` | OpenAI chat | `Qwen/Qwen3.5-9B`, `moonshotai/Kimi-K3` |
| `fireworks` | OpenAI chat | `accounts/fireworks/models/glm-5p3-flash`, `accounts/fireworks/models/kimi-k3` |
| `deepinfra` | OpenAI chat | `Qwen/Qwen3.5-9B`, `Qwen/Qwen3-VL-30B-A3B-Instruct`, `google/gemma-4-31B-it` |
| `custom` | OpenAI chat | any other company or server; set `server_url` |

The addresses and names were checked in each company's documentation on 2026-12-30. The models are
examples, not advice, and you pay that company for what you use. There is no default model for a
company: without `model` the plugin logs an error and sends nothing. The same goes for a `provider`
that is not in this table. Names are lower case.

**Upgrading:** `llm_event_review` used to take `provider: "openai"` (or any other name) for every
server that speaks the OpenAI chat format. `openai` now means the company OpenAI. For a server of
your own, on this computer or your network, set `provider` to `local`, or to `custom` and give the
model name.

- `server_url`: empty means the provider's own address. A base address ending in `/v1` works too.
  Named companies must be `https`, except on this machine for testing. `local` and `custom` may use
  `http` to another machine, with a warning in the log that pictures travel without encryption.
- The key comes from the first of these that is set: `api_key`; `api_key_file`, a file holding only
  the key; `api_key_env`, the name of an environment variable. Through zm-api the key is a `$secret`
  reference in `api_key`. The other two are for pipelines you start yourself; zm-api must not take
  them from a client. The key is not written to a log, an event or an error.
- **What the companies keep.** The plugin asks OpenAI and Google not to store the request
  (`store: false`). A company may still keep it for a while to look for abuse, so read its terms.
  - `openrouter`: `allow_data_collection` (false) limits it to hosts that don't store pictures or
    train on them (`provider.data_collection: "deny"` and `zdr: true`). Some of those still keep
    requests to check for abuse, unless you turn on "ZDR only" in the account's privacy settings.
    If no such host has the model, the request fails.
  - `huggingface` has no such setting in a request. Turn hosts off in the account's Inference
    Providers settings, or name one host after the model: `Qwen/Qwen3.5-9B:<host>`.
  - `together`: organisations made some time ago may still have prompt storage on. Look under Privacy.
  - **Free tiers and free models may keep your pictures, train on them and let people look at them.**
    Google says so for Gemini's free tier, outside the EEA, Switzerland and the UK. Models ending in
    `:free` on OpenRouter often come from hosts like that. Don't use them for cameras at a home.
- **When the company doesn't answer.** Nothing here holds up capture or recording. A request ends
  after its timeout and is not repeated. A busy server or a rate limit is tried up to three times,
  waiting as long as `Retry-After` says if that fits in a minute (15 s for `describe_vlm`). After a
  longer limit, a wrong key or an empty account, the plugin stops asking for a while and logs it
  once.
  When the model declines to answer, or its answer is cut off, no description is published.
- **Structured output.** The answer is asked for as JSON with a schema. If the server refuses the
  schema, the plugin asks in words from then on. It checks the answer itself either way.
- **Writing in the picture.** A sign, a shirt or a phone held up to the camera can carry text meant
  for the model. The prompt says such writing is part of the scene, the instructions come after the
  pictures or in the system message, and earlier descriptions reach the summary as quoted data. This
  makes a trick harder, not impossible, so don't let an automation act on the text or rating alone.

## Outputs / store
- **output_mqtt** — `host` ("localhost"), `port` (1883), `base_topic`
  ("zm-next"), `client_id`, `username`, `password`, `qos` (0).
- **output_webhook** — `url`, `timeout_ms` (2000), `auth_header`,
  `event_types` (filter; empty = all).
- Live video is not a zm-next plugin. The worker socket carries compressed
  media to zm-api, which serves WebRTC / HLS / MSE (`/api/v3/live/...`). The old
  `output_webrtc` / `output_mse` plugins and their Node signaling bridge were
  removed on 2026-09-13.
- **store** — unified recorder. `mode` (`continuous` | `event` | `both`, default
  `continuous`), `root`, `monitor_id`, `stream_filter` (the one stream recorded;
  empty = the largest; triggers from any stream count), `record_audio` (true; false leaves the sound
  out of the recording; it still goes downstream, and an `audio_event` still triggers), `allow_unmasked`
  (false; see **privacy_mask**). Continuous: `max_secs` (300,
  segment rotation). `max_gap_secs` (10; a longer pause starts a new file). Event/both: `pre_roll_sec` (5), `post_roll_sec` (10),
  `trigger_types` (["motion","detection","audio_event","tracked_detection"]; a forced alarm from the worker's `trigger` command always records),
  `max_buffer_sec` (15). Each clip/segment is a ZM event assigned an id by zm-api
  via the recording_opening → assign_recording → EventClip handshake. recording_opening
  carries `pre_roll_sec`, how much of the clip was recorded before that message, so the
  clip starts that much earlier.
  A clip ends early, and the next starts at the following keyframe, when the
  camera's time jumps (more than 2 s back or `max_gap_secs` ahead), its picture size or codec
  changes, or the file can't be written. In the last case the EventClip carries
  `error`, a `recording_failed` event (`path`, `error`, `retry_in_sec`) says that
  nothing is being saved, and recording is tried again every 5 s.
  A triggered clip's EventClip (and its `.json` sidecar) also says what
  triggered it over the whole clip: `alarm_cause` worded as ZoneMinder does
  (`Motion, Object:person, dog`, each kind and label once in the order first
  seen), `labels`, `zones`, `max_score` (best detection confidence as 0-100, or
  the forced score) and `triggers` (how many trigger events). `cause` is
  unchanged: the type of the trigger that opened the clip.
- **store_snapshot** — `root`, `trigger_types`, `min_interval_ms` (2000),
  `jpeg_quality` (2–31, lower=better), `frame_width`/`frame_height`,
  `stream_filter`. Each snapshot publishes `EventSnapshot` (EVENT `0x0307`) with
  `path`, `width`, `height`, `bytes`, `pts_usec`. Answers the `snapshot_now`
  worker command. `trigger_types: ["none"]` gives a snapshot-on-command-only
  instance.

## On-demand commands (worker socket)

zm-api can ask a running worker for work now, for an agent/MCP tool or a UI
button. Send a Command (`0x11`) with a JSON body; zm-core replies at once with a
Response (`0x12`) `{"ok":true,"message":"dispatched","request_id":N}`, then the
plugin that owns the command publishes exactly one result EVENT carrying the same
`request_id`, `on_demand:true` and `ok` (with `error` when `ok` is false). The
result can arrive before or after the Response; match on `request_id`. Instances
with a `stream_filter` only answer commands naming one of their streams; a
command without `stream_id` goes to every instance. If no plugin in the pipeline
owns the command, only the Response arrives, so callers should time out.

| Command | Keys | Result EVENT |
|---|---|---|
| `snapshot_now` | `request_id`, `stream_id`?, `inline`? (true adds `jpeg_base64`) | `0x0307` `EventSnapshot`: `path`, `width`, `height`, `bytes`, `pts_usec` (store_snapshot). Ignores trigger list and throttle. |
| `describe_now` | `request_id`, `stream_id`?, `prompt`? (one-off override) | `0x0302` `description`: `text`, `prompt`, `model`, `frames`, `pts_usec` (describe_vlm). Ignores trigger gate and cooldown and does not reset it. |

Try it with `./wl_dump /tmp/zm.sock 5 '{"cmd":"snapshot_now","request_id":1}'`.

## Event flow (what produces/consumes what)

Detectors publish events (`detection`, `pose`, `segmentation`, `face`, `lpr`,
`audio_event`); **tracker** consumes `detection` → emits `tracked_detection`
(adds `track_id`); **lpr** consumes `tracked_detection` → emits `lpr`,
`plate_read` and `plate_pass`; **analytics_rules** consumes `tracked_detection`, `pose` and `audio_event` → emits
`analytics`; **vehicle_speed** consumes it too → emits `vehicle_speed`; **store** (mode=event/both) / **store_snapshot** / **output_mqtt** /
**output_webhook** consume any of these as triggers. All cross-plugin events flow
through the host event API (`subscribe_evt`/`publish_evt`).
