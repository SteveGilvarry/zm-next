# zm-next and ZoneMinder: state of the art survey

_Updated 30 December 2026. This replaces the survey of 26 June and its status note of 13 September, which are in this file's git history._

This compares what we have built with current research and with other video recorders. It covers zm-next (the C++ plugin engine), zm-api (the Rust server), zm-web (the TypeScript interface) and, where it matters, classic ZoneMinder.

We read our own code at zm-next `ffca19e` (27 December), zm-api `091e83a` (29 December), zm-web `d7662ac` (28 December) and ZoneMinder master 1.39.64. We checked outside facts at their sources on 30 December. Model names, versions and licences change monthly, so check again before you adopt anything.

## How to read this

Each finding starts with a verdict:

- **adopt now**: worth doing next
- **pilot**: try it on our own footage before deciding
- **keep**: we have it and it is still a good choice
- **replace**: we have it and something else is a better choice
- **watch**: check again later, build nothing yet
- **skip**: not for us

Effort, impact and build status follow. "Built" means the code exists. It does not mean the feature has a screen, a package or a long test behind it. Accuracy figures come from the model's authors unless a finding says we measured them.

## Where we stand

The engine is in good shape. zm-next detects, tracks, reads plates, estimates speed, recognises faces, classifies sounds, describes scenes with a local model and masks moving people. The NVIDIA and Apple paths are measured. Detecting on a camera's sub stream with one shared detector is cheap enough to run many cameras from one GPU.

What people can use is well behind Frigate. In December zm-web gained an engine switch, detector settings and live boxes. Search, summaries, plates, faces, speed and synopsis still have no screen. zm-next has no release yet, its first package builds are only now being merged, and it runs only when zm-api manages the capture processes.

June said a few model swaps would put us ahead of Frigate. That was wrong. Frigate 0.18 ships full configuration in the browser, a chat agent, local semantic search, faces, plates, review summaries and transcription. We should stop claiming a lead on anything a user would compare side by side.

The biggest problem this update found is licensing. Our default detector, YOLO26, is AGPL-3.0, and our commercial licence cannot cover it. The usual re-identification weights come from research-only datasets, and the licence of our plate-finder weights is unclear. Settle all three before zm-next has a release.

## What changed since June

**Built in zm-next.** The tracker has a motion model, OC-SORT style recovery and a ByteTrack second pass, and it remembers parked cars. A shared detector process (`zm-infer`) serves many workers. The 40 MB a minute memory leak that blocked it in June was fixed on 13 September (`b1c635a`). Also new are plate reading by vehicle visit, vehicle speed, a fall rule, masks that follow detections, OpenVINO and DirectML support, several frames per vision model request, and describing an event on demand.

**Built in zm-api.** Event search on MariaDB VECTOR, WHEP playback, an RTSP server, live audio, and pipelines set up for each monitor. Alpha 4 works beside ZoneMinder 1.39.41 or newer. Taking over the daemons needs 1.39.62.

**Built in zm-web.** The first alpha came out on 28 December with an engine switch per monitor, worker status, detector settings and live boxes. Pull request 163, still open, adds an editor for the tracker, rules, plates and MQTT.

**Removed.** zm-next no longer has its own WebRTC and MSE outputs. zm-api serves live video.

**In the field.**

- Frigate 0.18 came out on 12 September and is now at 0.18.4.
- Home Assistant, Genetec, Verkada, Rhombus and Agent DVR all ship an MCP server or connector. The MCP specification of 28 July removed sessions, so our plan needs revising.
- DEIMv2 moved to a non-commercial licence. RF-DETR is Apache-2.0 only for some sizes. YOLO27 is announced for early 2027 and not released.
- Qwen3.5, Gemma 4 and EmbeddingGemma 2 are small models under Apache-2.0 that suit our vision and search work.
- The EU moved the high-risk rules of the AI Act that cover biometrics to 2 December 2027.
- ONVIF ends support for Profile S on 31 March 2027.
- ZoneMinder pull request 7732, still open, would add object detection to classic `zmc`.

**June claims that were wrong or no longer hold.**

| June said | Now |
|---|---|
| Ship YOLO26 as the default | Its AGPL licence conflicts with our commercial licence. Move to D-FINE, RF-DETR or YOLOX |
| Make INT8 the default export | Pilot it. Gains depend on the hardware, and we have measured none of our own |
| Swap Qwen3.5-2B for Qwen3-VL-4B | Qwen3.5 is the newer family. Test Qwen3.5-4B, Gemma 4 E4B and Qwen3-VL-4B on our clips |
| Build search on sqlite-vec | We built it on MariaDB VECTOR. Do not add a second store |
| Use Jina CLIP v2 for images | Its licence is non-commercial. Use EmbeddingGemma 2 |
| Put WHEP and H.265 in zm-next | Live video moved to zm-api, which has both |
| Add Coral support | Google has archived its runtime. Skip it |
| No open recorder has anything like anomaly alerts | Frigate rates each event against a written account of what is normal |
| Our local vision model puts us ahead of Frigate | Frigate shows summaries, search and chat to the user. We do not |

## Where we do lead

These are narrower than the June list. We have read Frigate's documentation but have not run the two side by side.

- **Several systems, one site.** ZoneMinder runs across servers with shared monitors. Frigate documents no clustering.
- **Camera events.** Classic and zm-api both start events from ONVIF. Frigate uses ONVIF only for pan, tilt and zoom.
- **Masked recording.** `privacy_mask` can cover moving people in the live picture and the recording. Frigate's masks only tune detection.
- **Plate records.** `lpr` writes one record per vehicle visit instead of one per read. In one live hour it was certain of 363 of 829 records. Of 40 certain ones checked by eye, 37 were right, one looked wrong and two were too blurred to judge.
- **Vehicle speed with an error margin.** Typically 2.4% off on 42 cars, against speeds taken from wheel positions in the same footage. We have not checked it against GPS or radar.
- **Low cost per camera.** With a sub stream and the shared detector, each extra camera's worker took 36 MB of memory and no GPU memory (RTX 5070 Ti, `docs/Performance.md`).

## What to do next

In order. Each row links to the section with the detail.

| Priority | Work | Where | Effort | Impact |
|---|---|---|---|---|
| 1 | Replace YOLO26 as the default with a permissive model, which needs a decoder for DETR outputs | [Detection](#object-detection-and-open-vocabulary-detection) | medium | high |
| 2 | Release and package zm-next, with a hardware check at install | [Edge](#edge-and-on-device-inference) | medium | high |
| 3 | Add search and event review screens to zm-web | [Search](#natural-language-event-search-and-multimodal-retrieval) | medium | high |
| 4 | Store and show plates, speeds, faces and reviews | [Plates](#number-plates-and-vehicle-speed), [vision models](#vision-language-models-for-describing-events) | medium | high |
| 5 | Index older events, add image search, and ship one tested model server setup | [Search](#natural-language-event-search-and-multimodal-retrieval) | medium | high |
| 6 | Let people use their own API key for descriptions | [Vision models](#vision-language-models-for-describing-events) | medium | high |
| 7 | Build one set of tools for chat and MCP, reading only at first | [Assistants](#assistants-mcp-and-agents) | high | high |
| 8 | Blur faces, plates and people in an exported copy of a clip | [Segmentation](#segmentation-video-masks-and-matting), [privacy](#privacy-redaction-and-regulation) | medium | high |
| 9 | Move to ONVIF Media2 and test against Profile T cameras | [Products](#competing-products) | medium | medium |
| 10 | Add two-way audio, starting with a go2rtc trial | [Streaming](#live-streaming-and-transport) | high | high |
| 11 | Add an audit log, then single sign-on and signed exports | [Products](#competing-products) | medium | high |

**Small jobs worth doing now**

- Tell users to export YOLO26 with `nms=False`. Newer exports otherwise give a shape we drop.
- Make zm-api report search as off when the database has no usable VECTOR support. Today it says search is on and returns nothing.
- Correct zm-api's comments that call WHEP "RFC 9725". That number belongs to WHIP.
- Add the outlines stage to the synopsis pipeline that zm-api generates.
- Fix the CED sound front end so it matches the reference, then check it on real clips.
- Add a "what is normal here" text for each camera to event review.
- Revise `ASSISTANT_MCP_PLAN.md` for the July MCP specification.

## Suggested order

**January to March 2027.** Settle the default detector and the weight licences. Get zm-next packaged and released. Put search, review, plates and speeds on screen. Start the Media2 work before Profile S closes on 31 March.

**April to June 2027.** Add image search, bring-your-own-key descriptions, the read-only MCP server and redacted export. Trial two-way audio, Hailo and per-camera "unusual activity" statistics.

**Later.** Follow a person or vehicle across cameras, once we have re-identification weights we may ship. Assistant actions with approval, single sign-on, signed exports, and anything on the watch list that has matured.

## Watch list

- **YOLO27.** Expected in early 2027. Check its licence first.
- **SAM 3 and small versions of it.** Finds and outlines objects from words. Heavy, and under Meta's own licence.
- **Skeleton action recognition.** Start only if the fall rule proves too weak. The main training set is not for commercial use.
- **Normality from image embeddings.** Worth a look once image search exists.
- **Cross-camera identity.** We found no open recorder that documents it. It depends on clean weights.
- **Low latency HLS, AV1 and Media over QUIC.** Nothing to build yet.

## What we have not confirmed

- We have not benchmarked zm-next against Frigate on the same cameras and hardware.
- We have not run zm-next beside `zmc` for weeks on the same cameras, which it needs before it can replace `zmc`.
- We read the code for this survey and did not run it. Findings that rest on reading alone say so.
- Several commercial products do not publish what we wanted to know. The comparison table marks those cells "unconfirmed".
- No one has tested H.265 over WebRTC from zm-api in Safari.
- The licence notes are our reading of public texts, not legal advice.

---

# Detail by area

The numbers in brackets refer to the list at the end of each section.

## Object detection and open-vocabulary detection

Real-time DETRs now match or beat YOLO on accuracy, and several have permissive licences. The YOLO family's leader, Ultralytics, ships under AGPL-3.0 or a paid licence. That matters more than a few points of accuracy, because our commercial licence cannot cover AGPL weights.

Since June, RF-DETR added export paths, DEIMv2 moved to a non-commercial licence, and Ultralytics announced YOLO27, which is not released. Open-vocabulary detection has moved little for us.

We decode one output shape, `[N,6]` with no NMS (`plugins/detect_onnx/detect_postprocess.hpp`). zm-api points at `yolo26n.onnx` by default (`zm-api/src/configure/zmnext.rs`). The next step is a DETR decoder and a permissive default model.

Two June claims were wrong. YOLO26 was released in January 2026, not September 2025 [1]. RF-DETR is Apache-2.0 only for some sizes [4].

**Findings**

- **Permissive default detector.** adopt now · effort medium, impact high · Not built · `detect_onnx`, `decode_detect`
  - Now: D-FINE-N and S score 42.8 and 48.5 AP at 2.1 and 3.5 ms on a T4 (authors' figures) [5]. RF-DETR Nano and Small score 48.4 and 53.0 AP at 2.3 and 3.5 ms (vendor) [4].
  - For us: add a DETR decode branch. Both our decoders accept only `[N,6]`. D-FINE exports `labels`, `boxes`, `scores` and takes a second size input [6]. Test D-FINE and RF-DETR on our clips, and YOLOX for CPU and small NPUs.
  - Changed since June: June proposed YOLO26 as the default.
- **YOLO26.** replace as the default, keep as a user's choice · effort low, impact high · Built · `detect_onnx`
  - Now: released 2026-01-14 [1]. n to x score 40.9 to 57.5 AP. Code and weights are AGPL-3.0 or Enterprise, and so are models you train yourself [2].
  - For us: current exports default to a head that needs NMS. Users must export with `nms=False` to get `[N,6]` [3]. Say so in our docs, or we warn and drop the output.
  - Changed since June: the licence problem was not addressed in June.
- **YOLO27.** watch · effort low, impact medium · Not built · `detect_onnx`
  - Now: announced, not released. Launch is expected in early 2027. Preliminary figures are 42.6 to 60.5 AP at 640 (vendor). M and L are query-based and NMS-free; N and S need `nms=False`. Licence and export formats are not confirmed [7].
  - For us: do not plan around it. It would replace YOLO26 as the opt-in model, not as our default, unless its licence is permissive.
  - Changed since June: new.
- **RF-DETR.** pilot · effort medium, impact high · Not built · `detect_onnx`
  - Now: detection Nano to Large and all segmentation sizes are Apache-2.0. Atto, Femto, Pico, XL and 2XL are under Roboflow's PML 1.0 [4]. 1.14.2 shipped on 2026-12-28; INT8 export arrived in 1.12.0 [8].
  - For us: it is one candidate for the permissive default. Use Nano to Large only.
  - Changed since June: size-by-size licensing, and frequent releases.
- **D-FINE, DEIM, RT-DETRv4.** pilot · effort medium, impact medium · Not built · `detect_onnx`
  - Now: code is Apache-2.0 for D-FINE [5], DEIM [9] and RT-DETRv4 [10]. None states a separate weight licence. D-FINE warns that its Objects365 checkpoints are not cleared for commercial use by its licence [5]. RT-DETRv4 scores 49.8 to 57.0 AP [10].
  - For us: one DETR decoder should cover these three. Prefer COCO-only checkpoints.
  - Changed since June: the Objects365 caveat.
- **YOLOX.** pilot · effort medium, impact medium · Not built · `detect_onnx`
  - Now: Apache-2.0 code, no separate weight statement. Nano 25.8, Tiny 32.8, S 40.5 AP [11]. It is in both the Hailo and Rockchip model zoos [12][13]. Old, but small accelerators run it well.
  - For us: needs its own grid decode and NMS.
  - Changed since June: new here.
- **Models we should not ship.** skip · effort low, impact high · Not built · model assets
  - Now: DEIMv2 code and weights are non-commercial (licence text dated to 2026-08-24) [14]. EdgeCrafter is the same [15]. YOLO-NAS weights bar commercial and production use [16].
  - For us: check the licence of each model file, not just the repository.
  - Changed since June: DEIMv2 was part of the DEIM recommendation family.
- **YOLOE and YOLOE-26.** pilot as an opt-in · effort low, impact medium · Partly built · `detect_openvocab`
  - Now: text, visual and prompt-free modes. YOLOE-26x scores 40.6 AP on LVIS with text prompts, 1.1 less on the NMS-free head [2]. Classes are fixed at export [17]. The original repository is AGPL-3.0 [18].
  - For us: `detect_openvocab` runs prompt-baked ONNX on CPU or CoreML, `[N,6]` only. So use YOLOE-26 exported with `nms=False`. Older YOLOE and YOLO-World exports that need NMS will not decode. It cannot be our shipped default.
  - Changed since June: June said adopt now. The licence makes it opt-in.
- **Permissive open-vocabulary and runtime prompts.** watch · effort high, impact medium · Not built · `detect_openvocab`
  - Now: OmDet-Turbo code is Apache-2.0 (tiny: 30.3 LVIS AP, 140 FPS with TensorRT, authors); its weight licence is unconfirmed [19]. OWLv2 is Apache-2.0 [20]. OV-DEIM weights are CC BY-NC 4.0 [21]. WeDetect is GPL-3.0 [22].
  - For us: changing classes without re-export needs a text encoder and a second model input. Neither exists in our code.
  - Changed since June: a permissive route is now the condition.
- **Grounding DINO 1.5 and 1.6.** skip for live use · effort high, impact low · Not built · none
  - Now: the newer models are offered through a hosted API with a token, not as weights [23].
  - For us: a hosted API does not fit a local NVR.
  - Changed since June: June treated it as a model we could run offline.
- **Position against Frigate.** keep watching · effort low, impact medium · Partly built · `detect_onnx`
  - Now: Frigate 0.18.4 shipped on 2026-12-06 [24]. Its docs recommend YOLOv9 for ONNX-type detectors [25].
  - For us: June said the three model changes would put us ahead. None has shipped, so we should not claim that.
  - Changed since June: Frigate 0.18.

**References**

1. Ultralytics release v8.4.0, https://github.com/ultralytics/ultralytics/releases/tag/v8.4.0
2. YOLO26 docs, https://docs.ultralytics.com/models/yolo26
3. End-to-end detection guide, https://docs.ultralytics.com/guides/end2end-detection
4. RF-DETR, https://github.com/roboflow/rf-detr
5. D-FINE, https://github.com/Peterande/D-FINE
6. D-FINE ONNX export script, https://github.com/Peterande/D-FINE/blob/master/tools/deployment/export_onnx.py
7. YOLO27 preview, https://docs.ultralytics.com/models/yolo27
8. RF-DETR releases, https://github.com/roboflow/rf-detr/releases
9. DEIM licence, https://github.com/Intellindust-AI-Lab/DEIM/blob/main/LICENSE
10. RT-DETRv4, https://github.com/RT-DETRs/RT-DETRv4
11. YOLOX, https://github.com/Megvii-BaseDetection/YOLOX
12. Hailo Model Zoo, https://github.com/hailo-ai/hailo_model_zoo
13. RKNN Model Zoo, https://github.com/airockchip/rknn_model_zoo
14. DEIMv2 licence, https://github.com/Intellindust-AI-Lab/DEIMv2/blob/main/LICENSE.md
15. EdgeCrafter licence, https://github.com/Intellindust-AI-Lab/EdgeCrafter/blob/main/LICENSE.md
16. YOLO-NAS weight licence, https://github.com/Deci-AI/super-gradients/blob/master/LICENSE.YOLONAS.md
17. YOLOE docs, https://docs.ultralytics.com/models/yoloe
18. YOLOE repository, https://github.com/THU-MIG/yoloe
19. OmDet-Turbo, https://github.com/om-ai-lab/OmDet
20. OWLv2 model card, https://huggingface.co/google/owlv2-base-patch16-ensemble
21. OV-DEIM, https://github.com/wleilei/OV-DEIM
22. WeDetect, https://github.com/WeChatCV/WeDetect
23. Grounding DINO 1.5 API, https://github.com/IDEA-Research/Grounding-DINO-1.5-API
24. Frigate releases, https://github.com/blakeblackshear/frigate/releases
25. Frigate object detectors, https://docs.frigate.video/configuration/object_detectors

## Edge and on-device inference

ONNX Runtime 1.32.0 (2026-11-13) is still the right common layer [1]. It is moving to plugin execution providers and automatic device selection [2][3]. DirectML is now in maintenance mode [4]. Coral is finished for new work [5][6]. Accelerators from Hailo and Rockchip have their own toolchains.

Our NVIDIA and Apple paths are built and measured. They decode, gate on motion and detect on the GPU. Since June we added a shared inference daemon, a CPU sub-stream path, a per-mover crop gate, an analysis rate limit, and DirectML and OpenVINO options. Numbers below are our own measurements unless marked.

The biggest saving came from detecting on the smallest stream, not from a faster model. One 4K camera fell from 1,258 MB of host memory and 1,140 MB of GPU memory to 36 MB and none. The `zm-infer` daemon costs 1,023 MB and 732 MB once per GPU (RTX 5070 Ti, one live camera).

June claimed an INT8 plan. There is no INT8 code or calibration step. June also said cross-camera batching put us at the state of the art. It is built, but we now default the daemon to batches of one.

**Findings**

- **ONNX Runtime as the common layer.** keep · effort medium, impact medium · Partly built · `detect_onnx`
  - Now: 1.31.0 added CoreML, including the Neural Engine, to device-based selection [2]. Plugin providers register as libraries and can be picked by policy [3].
  - For us: each plugin appends a named provider from the `ep` setting. Nothing uses plugin providers or selection policies. Our Windows fetch script pins 1.24.1 (`packaging/windows/fetch-onnxruntime.ps1`).
  - Changed since June: 1.32.0, more plugin providers, Arm Compute Library provider removed [1].
- **Hardware probe and benchmark at install.** adopt now · effort medium, impact high · Not built · `decode_detect`, `zm-api`
  - Now: `hw: auto` takes the first backend that is compiled in and available (`docs/GPU_Pipeline.md`).
  - For us: list devices, time each backend and precision on a bundled clip, and store the winner.
  - Changed since June: new.
- **Motion gate, crops, rate limit and smallest stream.** keep · effort low, impact high · Built · `decode_detect`, `motion_gate`
  - Now: on an M4 Pro the gate dropped 78% of frames and cut worker CPU from 33.5% to 5.6% (2026-09-13). `max_fps` 5, which zm-api now sets from the monitor's AnalysisFPSLimit (`f8eebfa`), on a quiet 25 fps clip cut worker CPU from 1.4% to 1.0% (`830a852`).
  - For us: per-mover crops cover far less of the frame but run one at a time. On three cameras they took 22.1% CPU against 7.2% for full-frame detection (RTX 5070 Ti, our measurement of 2026-12-25). Batch the crops of a frame. CPU picture conversion is already faster (`56bcbbf`, 2.84 to 0.50 ms at 640x360). Parked objects no longer hold alarms (`87145d8`).
  - Changed since June: most of this is new (`5e654bb`, `71a8685`, `a9e7b70`). Early-exit research adds nothing we need yet.
- **Shared inference.** keep · effort low, impact high · Built (CUDA) · `zm-infer`, `detect_engine.cpp`
  - Now: with few cameras the batch size keeps changing and runs slow down. Four cameras ran at about 120 frames a second with batches up to 8, and 465 with batches of one (RTX 5070 Ti).
  - For us: the value is memory, not batching (`486c1ea`). Pose, segmentation and open-vocabulary plugins do not use it. zm-api turns it on by default where it can work (`cbe6898`) with a batch of one (`7261809`), and detects on the camera's sub stream when it has one (`abcaa7d`).
  - Changed since June: default batch is now one for the daemon. The in-process `shared_engine` option still defaults to 8.
- **Apple Neural Engine, fp16.** keep · effort low, impact medium · Built · `hw_backend_metal.mm`
  - Now: yolo26n at 640 takes 1.95 ms on the Neural Engine, 4.8 ms on the GPU and 16.3 ms on CPU (M4 Pro, 2026-06-21). An fp32 model falls back to 13.9 ms.
  - For us: the gain depends on an fp16 export; export with `quantize=16` [7]. The non-fused plugins use the older CoreML provider call with no options. Apple announced Core AI as Core ML's successor at WWDC 2026; Core ML is still supported [8].
  - Changed since June: 8-bit palettisation is now one export flag and needs no calibration data [7]. Test it.
- **INT8 quantisation.** pilot · effort medium, impact medium · Not built · model export
  - Now: ONNX Runtime advises QDQ with S8S8 and calibration data [9]. Hailo and Rockchip builds rely on INT8 [10].
  - For us: needed for NPUs, less so for our GPU path. Measure accuracy on our own night clips first. June's claim that YOLO26 keeps its accuracy under INT8 is unconfirmed.
  - Changed since June: downgraded from adopt now.
- **TensorRT.** pilot · effort medium, impact low · Not built · `hw_backend_cuda.cpp`
  - Now: ONNX Runtime's TensorRT provider builds and caches engines per model and GPU [11].
  - For us: inference is 1.8 ms on the CUDA provider already, and CPU-side work dominates. Engine builds would add start-up time.
  - Changed since June: downgraded from adopt now.
- **Intel GPU and NPU through OpenVINO.** keep and finish · effort medium, impact high · Partly built · `detect_onnx`
  - Now: OpenVINO 2026.5.1 shipped on 2026-12-09 [12]. The newest ONNX Runtime OpenVINO Python package is 1.24.1 [13].
  - For us: the provider works in `detect_onnx` only (`5e654bb`). On an Arc 140T with an 18 fps 640x360 camera, worker CPU was 19% with DirectML, 38% on OpenVINO GPU, 24% on NPU and 84% on the plain CPU provider, which fell behind. The fused `openvino` backend compiles but has never run. `decode_detect` needs an Intel path for Linux.
  - Changed since June: June said we had OpenVINO. It is now real in one plugin.
- **Windows: DirectML to Windows ML.** replace later · effort medium, impact medium · Built · `detect_onnx`
  - Now: DirectML gets no new features [4]. Windows ML is Microsoft's ONNX Runtime with providers Windows installs; NPU providers need Windows 11 24H2 [14].
  - For us: keep `ep: dml` working, and trial Windows ML before adding more vendor packages.
  - Changed since June: the Windows build is new (`c650d30`).
- **AMD: VAAPI and Vulkan backends.** watch · effort medium, impact low · Partly built · `detect_onnx`
  - Now: both compile. Vulkan has not run end to end in a pipeline (`docs/GPU_Pipeline.md`).
  - For us: do not list Vulkan as supported.
  - Changed since June: nothing.
- **Hailo-8, 8L and 10H.** pilot · effort high, impact high · Not built · new `HwBackend`
  - Now: Raspberry Pi's AI HAT+ (8L or 8) starts at $70 [15]. The AI HAT+ 2 (10H, 40 TOPS at INT4, 8 GB) is $200 [16]. HailoRT 5.5.0 and the MIT model zoo are current; Hailo-8 uses the zoo's 2.x branch [17]. Frigate reports YOLOv6n at about 7 ms on Hailo-8 and 11 ms on 8L [18].
  - For us: this is the cheapest path to low-power many-camera systems. It is not an ONNX Runtime provider in the documented list [19].
  - Changed since June: new here.
- **Rockchip RK3588.** watch · effort high, impact medium · Not built · new `HwBackend`
  - Now: RKNN Toolkit 2.5.0 shipped on 2026-10-20 [20]. Its zoo lists YOLOX and YOLO26 in FP16 and INT8 [10]. ONNX Runtime's Rockchip provider is a preview [19]. Frigate reports YOLOX-nano at 14 ms [18].
  - For us: follow Hailo, if users ask.
  - Changed since June: new here.
- **NVIDIA Jetson.** watch · effort medium, impact medium · Not built (untested) · `hw_backend_cuda.cpp`
  - Now: JetPack 7.2.2 covers the Orin family [21]. ONNX Runtime 1.32.0 added Orin to its CUDA 13 arm64 packages [1].
  - For us: the CUDA path may port, but we have not built or run it on Jetson.
  - Changed since June: new here.
- **Google Coral.** skip · effort high, impact low · Not built · none
  - Now: the runtime repository was archived on 2025-10-14 [5]. Frigate no longer recommends Coral for new installs, except in very low power builds [18].
  - For us: no backend. The newer Coral NPU is a separate open chip design, not a drop-in successor [6].
  - Changed since June: June rated it watch.

**References**

1. ONNX Runtime 1.32.0, https://github.com/microsoft/onnxruntime/releases/tag/v1.32.0
2. ONNX Runtime 1.31.0, https://github.com/microsoft/onnxruntime/releases/tag/v1.31.0
3. Plugin execution providers, https://onnxruntime.ai/docs/execution-providers/plugin-ep-libraries/usage.html
4. DirectML, https://github.com/microsoft/DirectML
5. libedgetpu, https://github.com/google-coral/libedgetpu
6. Coral FAQ, https://developers.google.com/coral/guides/faq
7. Core ML export, https://docs.ultralytics.com/integrations/coreml
8. Apple developer forum on Core ML, https://developer.apple.com/forums/thread/831715
9. ONNX Runtime quantisation, https://onnxruntime.ai/docs/performance/model-optimizations/quantization.html
10. RKNN Model Zoo, https://github.com/airockchip/rknn_model_zoo
11. TensorRT execution provider, https://onnxruntime.ai/docs/execution-providers/TensorRT-ExecutionProvider.html
12. OpenVINO releases, https://github.com/openvinotoolkit/openvino/releases
13. onnxruntime-openvino on PyPI, https://pypi.org/pypi/onnxruntime-openvino/json
14. Windows ML overview, https://learn.microsoft.com/en-us/windows/ai/new-windows-ml/overview
15. Raspberry Pi AI HAT+, https://www.raspberrypi.com/products/ai-hat/
16. Raspberry Pi AI HAT+ 2, https://www.raspberrypi.com/products/ai-hat-plus-2/
17. Hailo Model Zoo, https://github.com/hailo-ai/hailo_model_zoo
18. Frigate recommended hardware, https://docs.frigate.video/frigate/hardware
19. ONNX Runtime execution providers, https://onnxruntime.ai/docs/execution-providers/
20. RKNN Toolkit2 releases, https://github.com/airockchip/rknn-toolkit2/releases
21. JetPack downloads, https://developer.nvidia.com/embedded/jetpack/downloads

## Segmentation, video masks and matting

Three things changed our reading since June. First, `privacy_mask` now follows detected people, faces and plates. June's "static polygons only" is out of date. It masks boxes, not outlines.

Second, licences decide more than accuracy does. Ultralytics YOLO-seg weights are AGPL-3.0 unless we buy a licence [13]. Robust Video Matting is GPL-3.0 [8]. MatAnyone 2 is non-commercial [9]. June was wrong on the last two.

Third, the field moved less than expected. SAM 3.1 (March 2026) is the newest Segment Anything release [4]. We found no newer on-device video mask model. EdgeTAM is still the best small candidate, but its CoreML export leaves out the video memory [1].

Our gap is mostly wiring and workflow. We have no video mask propagation and no edge refinement. From reading the code (not run), the synopsis pipeline that `zm-api` generates has no outlines stage, so cutouts come out as plain rectangles.

**Findings**

- **Live masking that follows detections.** keep · effort low, impact high · Built · `privacy_mask`
  - Now: commercial tools track objects and let an operator box anything by hand [14].
  - For us: `plugins/privacy_mask` (eddeefe, 3381e96, c46dce9, 7885705) takes boxes from `detection`, `tracked_detection`, `face` and `lpr` events. It pads them (15% default), holds them 400 ms, and can cover only the top 30% of a person box as a head. Modes are black, blur and pixelate, on RGB24, grayscale and YUV420P, with fixed regions in pixels or percent. The masked picture can be recorded and shown live. Masks are rectangles. Segmentation masks are not used. It only uses boxes already received, so frames before the first detection are not covered. The pipeline `zm-api` generates has fixed privacy zones only (b7e07e5). It accepts the `dynamic` block in a pipeline written by hand.
  - Changed since June: dynamic mode, YUV420P, percent regions and masked live view are all new.
- **Redaction of recorded footage.** adopt now · effort medium, impact high · Not built · `privacy_mask`, `zm-api`, `zm-web`
  - Now: Sighthound Redactor tracks heads, people, plates and vehicles, takes hand-drawn boxes and redacts speech [14]. Its 2026 releases added audio regions and audit export detail [15].
  - For us: we mask as frames pass through. We have no job that redacts a stored clip into a new copy. Also missing: tracking backwards and forwards from a chosen object, "hide everyone but this one", review and correction screens, audio redaction and a redaction log. Start with detector boxes plus our tracker over the stored clip. Boxes over-cover, which is the safer error for privacy.
  - Changed since June: the live half is built; the export half is not.
- **EdgeTAM.** pilot · effort high, impact medium · Not built · `review_export`, redaction job
  - Now: Apache-2.0 code and weights. Vendor figures: 16 FPS on iPhone 15 Pro Max, 87.7 J&F on DAVIS 2017, 72.3 on SA-V val against 76.8 for SAM 2.1 B+ [1]. The official CoreML script exports the image encoder, prompt encoder and mask decoder only [1]. Transformers has a streaming video version [2]. Community ONNX exports seen cover image and prompt parts, not video memory (unconfirmed by us) [3].
  - For us: seed it with a tracker box and compare against box masks and YOLO outlines on our clips. Budget for exporting memory attention ourselves.
  - Changed since June: June said adopt now and implied it was ready for the Mac. It is not ready for video there.
- **EfficientTAM.** skip · effort medium, impact low · Not built
  - Now: Apache-2.0, last code push January 2025, no ONNX or CoreML export in the repo [6].
  - For us: it adds little beside EdgeTAM. June's "exports cleanly to ONNX" is unsupported.
  - Changed since June: nothing in the project.
- **SAM 3 and 3.1.** watch · effort high, impact medium · Not built · `detect_openvocab`
  - Now: text or example prompts give masks and ids for every match. 848M parameters. SAM 3.1 (27 March 2026) shares memory across tracked objects [4]. The SAM licence allows use and redistribution on its own terms, bars military, weapons and other trade-controlled uses, and bars reverse engineering [5]. Weights are gated. Meta's examples need CUDA [4].
  - For us: do not bundle it. Those limits do not sit well inside an AGPL-3.0 product (our reading, ask a lawyer). A user-supplied offline model is the only near-term route.
  - Changed since June: nothing. 3.1 predates the June survey, which mentioned it.
- **EfficientSAM3.** watch · effort high, impact low · Not built
  - Now: newest release June 2026. ONNX and CoreML export are still listed as planned [7]. The weights page says Apache-2.0, but the code repository has no licence file [16]. It distils SAM models, so check what terms carry over (unconfirmed).
  - For us: nothing to do yet.
  - Changed since June: new distilled models, still no export.
- **Detector outlines model.** replace · effort medium, impact high · Built · `detect_seg`
  - Now: RF-DETR-Seg is Apache-2.0 at all six sizes. Vendor figures on a T4 with TensorRT: Nano 40.3 mask AP at 3.4 ms, against 30.0 for YOLO11n-seg and 34.7 for YOLO26n-seg. Nano has 33.6M parameters against about 3M [17]. Ultralytics YOLO models, and models you train with them, are AGPL-3.0 or paid [13].
  - For us: `plugins/detect_seg` loads whatever `model_path` names and decodes only the YOLOv8/11 output layout (`seg_postprocess.hpp`). Our smoke pipeline names `yolo11n-seg`. Add an RF-DETR-Seg decoder and benchmark it on CoreML and CUDA. YOLO26-seg's end-to-end output would probably not decode (from code, not tested).
  - Changed since June: June called RF-DETR-Seg optional. The commercial licence makes it the default to aim for.
- **Outlines in motion synopsis.** adopt now · effort low, impact medium · Partly built · `zm-api`, `review_export`
  - Now: not an outside finding.
  - For us: `detect_seg` can emit a soft mask (`emit_soft_mask`), `review_export` stores it, and `zm-api`'s `compositor.rs` blends it. `zm-next/pipelines/synopsis_smoke.template.json` uses this. But the synopsis branch in `zm-api`'s `pipeline.rs` goes from decoder to `review_export` with no `detect_seg` stage, so there are no masks to blend. Add that stage, with soft masks on. Verify on a real run first.
  - Changed since June: June assumed soft mattes reached the user.
- **Edge refinement of mattes.** pilot · effort low, impact medium · Not built · `review_export/review_matte.hpp`
  - Now: guided filtering against the colour frame is the cheap, model-free option. SAM2Matting (June 2026) is a recent model approach, but it is CC BY-NC-SA-4.0 [10].
  - For us: never done. The soft mask is shrunk to 64 px by nearest neighbour, stretched bilinearly, then box blurred 3x3 once (`feather`, default 1). Try a guided filter after the previous finding.
  - Changed since June: nothing built.
- **Robust Video Matting and MODNet.** skip · effort medium, impact low · Not built
  - Now: RVM is GPL-3.0, with ONNX and CoreML exports, 104 FPS HD on a GTX 1080 Ti (vendor). Last push April 2024 [8]. MODNet was not rechecked.
  - For us: GPL code and weights cannot go into our commercially licensed build. It also mats people only.
  - Changed since June: June called RVM permissive. That was wrong.
- **MatAnyone and MatAnyone 2.** skip to ship · effort high, impact low · Not built
  - Now: both are non-commercial. MatAnyone 2 is NTU S-Lab License 1.0 [9][11]. It has 35.3M parameters in a 141 MB checkpoint [11][12]. It is a CVPR 2026 paper with a 28,000 clip dataset [18].
  - For us: at most an offline quality reference, if the licence permits that use.
  - Changed since June: June said MIT and 5.5 billion parameters. Both were wrong.

**References**

1. EdgeTAM repository, https://github.com/facebookresearch/EdgeTAM
2. Transformers EdgeTAM video docs, https://huggingface.co/docs/transformers/model_doc/edgetam_video
3. EdgeTAM ONNX search results, for example https://huggingface.co/t3ta/EdgeTAM-hf and https://huggingface.co/qualcomm/EdgeTAM (search summary only, checked 2026-12-30)
4. SAM 3 repository, https://github.com/facebookresearch/sam3
5. SAM License, https://raw.githubusercontent.com/facebookresearch/sam3/main/LICENSE
6. EfficientTAM repository, https://github.com/yformer/EfficientTAM
7. EfficientSAM3 project page, https://simonzeng7108.github.io/efficientsam3/
8. Robust Video Matting repository, https://github.com/PeterL1n/RobustVideoMatting
9. MatAnyone 2 licence, https://github.com/pq-yang/MatAnyone2/blob/main/LICENSE.txt
10. SAM2Matting project page, https://henghuiding.com/SAM2Matting/
11. MatAnyone 2 model on Hugging Face, https://huggingface.co/PeiqingYang/MatAnyone2
12. MatAnyone 2 releases, https://github.com/pq-yang/MatAnyone2/releases
13. Ultralytics licence, https://www.ultralytics.com/license
14. Sighthound Redactor, https://sighthound.com/products/redactor
15. Sighthound Redactor release notes, https://dev.sighthound.com/redactor/docs/release-notes/
16. EfficientSAM3 weights and code, https://huggingface.co/Simon7108528/EfficientSAM3 and https://github.com/SimonZeng7108/efficientsam3
17. RF-DETR readme, https://github.com/roboflow/rf-detr
18. MatAnyone 2 paper, https://arxiv.org/abs/2512.11782

## Privacy, redaction and regulation

The EU moved the high-risk part of the AI Act but not the rest. Regulation (EU) 2026/1744, the "Digital Omnibus on AI", was published on 24 July 2026. It puts the rules for Annex III high-risk systems, which include biometrics, back from 2 August 2026 to 2 December 2027 [1]. The general date of 2 August 2026, including the Article 50 transparency duties, stayed [1][2].

For redaction, EgoBlur Gen2 is still the obvious detector for faces and plates. It is Apache-2.0, but it finds boxes only and we found no official ONNX export [3][4]. We have live masking now (`privacy_mask`); redacting a stored clip into a new copy is still not built.

This section is our reading of public texts. It is not legal advice.

**Findings**

- **EgoBlur Gen2 for faces and plates.** pilot · effort medium, impact high · Not built · redaction job, `privacy_mask`
  - Now: code and Gen2 models are Apache-2.0 [3][4][5]. Two Faster R-CNN ResNeXt detectors, about 104M parameters and 400 MB each, output boxes [4]. The files are `.jit` (TorchScript), not ONNX [3]. Download asks for an email and licence acceptance [4]. Package 2.0.0 appeared in December 2025 and 2.0.1 in April 2026 [6].
  - For us: nothing loads it; `detect_onnx` needs ONNX. Try an ONNX export, or run it in an offline export job. It is too heavy to assume for live use. Live masking can already use `recognize_face` (all faces, known or not) and `lpr` (every plate).
  - Changed since June: June said it runs through `detect_onnx`. That was not shown.
- **Face replacement (DeepPrivacy2, NullFace).** skip · effort high, impact low · Not built
  - Now: DeepPrivacy2 code is mostly Apache-2.0 with exceptions, checkpoints follow their dataset licences, and the last push was January 2024 [7]. NullFace is a diffusion method, accepted at FG 2026 [8].
  - For us: realistic fake faces matter for making datasets, not for releasing CCTV copies. Black or blur is simpler to explain.
  - Changed since June: NullFace was published; DeepPrivacy2 looks dormant.
- **EU AI Act dates.** adopt now (plan around them) · effort low, impact high · n/a
  - Now: applying since 2 February 2025: the banned practices, including building face databases by untargeted scraping of CCTV, emotion inference at work and school, and some biometric categorisation [2]. Since 2 August 2025: general-purpose model, governance and penalty chapters [2]. Since 2 August 2026: the general date, including Article 50 [1][2]. Still to come: 2 December 2026 (two new bans on intimate and abuse imagery, and marking of output from generators already on sale), 2 December 2027 (Annex III) and 2 August 2028 (Annex I) [1].
  - For us: the ban on real-time remote biometric identification covers law enforcement use in public places, not a private owner as such [2].
  - Changed since June: high-risk dates moved by 16 months. June's "transparency duties for biometric systems" covers emotion recognition and biometric categorisation (Article 50(3)), not face matching.
- **Face matching and re-identification under the AI Act.** pilot · effort medium, impact high · Partly built · `recognize_face`, `tracker`
  - Now: a remote biometric identification system identifies people at a distance, without their active involvement, against a reference database. Annex III lists it as high-risk. One-to-one verification is excluded [2]. A person using AI for purely personal, non-professional purposes has no deployer duties. The open-source exemption does not cover high-risk systems [2]. High-risk systems already on the market before 2 December 2027 come into scope on significant design change, with a separate 2030 date for public authority use [1][2].
  - For us: `recognize_face` matches faces against a gallery in its config. That likely fits the definition, so treat it as a future high-risk feature, also for us as supplier. Get advice before 2027. Tracker appearance matching within one camera names nobody; whether it counts is unclear. Keep face matching off by default.
  - Changed since June: the deadline moved; the classification did not.
- **GDPR for a self-hosted recorder.** adopt now · effort medium, impact high · Partly built · `privacy_mask`, `zm-api`
  - Now: the household exemption is narrow. A home camera that records the street or a neighbour's property is in scope [9]. Face data used to identify someone is special category data, often needing explicit consent; passers-by who have not consented must not have their biometrics captured [9][10]. A person can ask for a copy of their footage, and it must not harm others' rights, so blur others [9][10]. Large-scale monitoring of public areas needs an impact assessment [9][10].
  - For us: fixed and detection-based masks exist. Missing: redacted export, a way to find one person's footage, a redaction and face match log, and consent records for gallery entries. Camera-side masks are our planned first choice for fixed zones, with server masking as fallback.
  - Changed since June: live masking built. The Commission's November 2025 proposal to amend the GDPR was not confirmed as adopted (unconfirmed) [11].
- **Redaction as a selling point.** pilot · effort medium, impact medium · Partly built
  - Now: Sighthound sells automatic and manual video and audio redaction, with frequent 2026 releases [12][13].
  - For us: local masking with no cloud upload is real today. Do not claim "GDPR compliant"; claim specific functions.
  - Changed since June: Sighthound added audio regions and audit export detail [13].

**References**

1. Regulation (EU) 2026/1744, https://eur-lex.europa.eu/eli/reg/2026/1744/oj/eng
2. Regulation (EU) 2024/1689 (AI Act), https://eur-lex.europa.eu/eli/reg/2024/1689/oj/eng
3. EgoBlur repository, https://github.com/facebookresearch/EgoBlur
4. EgoBlur page, https://www.projectaria.com/tools/egoblur/
5. EgoBlur model licence, https://www.projectaria.com/tools/egoblur/license/
6. EgoBlur on PyPI, https://pypi.org/project/egoblur/
7. DeepPrivacy2 repository, https://github.com/hukkelas/deep_privacy2
8. NullFace paper, https://arxiv.org/abs/2503.08478
9. EDPB summary of Guidelines 3/2019 on video devices, https://www.edpb.europa.eu/system/files/2026-04/summary_edpb_guidelines_201903_video_devices_en.pdf
10. Regulation (EU) 2016/679 (GDPR), Articles 2, 9, 15 and 35, https://eur-lex.europa.eu/eli/reg/2016/679/oj/eng
11. EDPB and EDPS joint opinion on the Digital Omnibus, https://www.edps.europa.eu/system/files/2026-02/edpb-edps_press_release_joint_opinion_on_digital_omnibus_EN.pdf (search summary only, checked 2026-12-30)
12. Sighthound Redactor, https://sighthound.com/products/redactor
13. Sighthound Redactor release notes, https://dev.sighthound.com/redactor/docs/release-notes/

## Tracking, re-identification and cross-camera identity

The June text is out of date. The same week it was written, `tracker` gained a Kalman motion model, OC-SORT style recovery, a ByteTrack second pass and an optional OSNet ReID model in `detect_onnx` (64b79d5, 68b871b). December added handling for parked vehicles (48ae5d5, 87145d8). What it still lacks: camera motion compensation, PTZ or ground-plane modes, optimal (Hungarian) assignment, and any accuracy figure on a tracking benchmark. ReID is off by default.

In the field, the main changes are a permissive tracker library (Roboflow `trackers`) and new preprints. On published numbers, the gains over OC-SORT are small, a few HOTA points at most. The licence problem is now ReID weights: the usual public checkpoints come from research-only datasets.

Cross-camera identity is still open ground. I found no open video recorder that documents it. We have not built it.

**Findings**

- **Motion model and OC-SORT recovery.** keep · effort low, impact high · Built · `tracker`
  - Now: the reference OC-SORT code is MIT [1].
  - For us: `plugins/tracker/tracker_core.hpp` has a constant-velocity Kalman filter on the box centre (not size), a direction term, recovery from the last observation and a simplified re-update (it re-seeds velocity rather than replaying a virtual path). Matching is greedy. Track age counts detection messages, not time. Next: measure against a reference implementation on our own clips.
  - Changed since June: built (64b79d5).
- **ByteTrack second pass.** keep · effort low, impact medium · Built · `tracker`
  - Now: the reference code is MIT [2].
  - For us: the schema default splits at 0.5 confidence. zm-api's default detector threshold is 0.35 (`zm-api/src/configure/zmnext.rs`), so only boxes from 0.35 to 0.5 reach the second pass. Test a lower detector floor.
  - Changed since June: built.
- **Parked vehicle memory.** keep · effort low, impact medium · Built · `tracker`
  - Now: our own design. Frigate has a separate stationary classifier [3].
  - For us: a vehicle that stands still keeps its number while traffic passes, and gets it back if a passing car takes it.
  - Changed since June: new.
- **Buffered IoU (C-BIoU) for low frame rates.** pilot · effort low, impact medium · Not built · `tracker`
  - Now: on MOT17 at default settings, Roboflow reports HOTA 61.9 for OC-SORT, 63.0 for C-BIoU, 63.7 for BoT-SORT and 64.1 for McByte, which needs segmentation models [4]. On DanceTrack and SportsMOT, C-BIoU also beats OC-SORT [5]. These are the vendor's figures.
  - For us: it is pure box geometry, so it fits our dependency-free core. It should help fast objects at a low detection rate (our inference).
  - Changed since June: new to this survey.
- **Camera motion compensation and ground-plane tracking.** watch · effort medium, impact low to medium · Not built · `tracker`
  - Now: BoT-SORT in `trackers` includes camera motion compensation [4]. UCMCTrack (ground-plane Kalman) is MIT, last pushed March 2024 [6]. Frigate configures motion estimation and appearance matching for PTZ autotracking only [3].
  - For us: fixed cameras do not need it. Build it only with a PTZ tracking feature. `vehicle_speed` already holds a road calibration that a ground-plane mode could reuse.
  - Changed since June: June said Frigate uses no ReID. Its tracker does use a colour histogram match for PTZ tracking of people [3]. It has no learned ReID there.
- **Learned ReID model.** pilot · effort medium, impact medium · Partly built · `detect_onnx`, `tracker`
  - Now: OSNet code is MIT [7]. The model zoo lists checkpoints from 0.2M to 2.2M parameters trained on Market-1501, DukeMTMC and MSMT17, and states no weight licence [8]. The MSMT17 agreement bars any commercial use of the dataset [9]. Market-1501's page states no licence [10]. On MOT17, adding ReID to BoT-SORT moved HOTA only from 63.7 to 63.9 at defaults [5].
  - For us: the plumbing works: `reid_model_path`, smoothed track embedding and an appearance gate. Without a model it uses a colour histogram. zm-api does not turn it on, and we ship no weights. Do not bundle MSMT17 or Market-1501 weights under the commercial licence.
  - Changed since June: built. The data licence question is new.
- **Commercially clean ReID weights.** watch · effort medium, impact medium · Not built · `detect_onnx`
  - Now: Intel's `person-reidentification-retail-0277` to `0288` are OSNet-based and Apache-2.0, with Market-1501 rank-1 from 86.1% (0.18M parameters) to 96.2% [11]. Their cards do not clearly state the training data (unconfirmed). They are OpenVINO format, not ONNX, and Open Model Zoo is in maintenance mode [11].
  - For us: the best option found. It needs an OpenVINO path and different preprocessing. Otherwise let users supply their own model.
  - Changed since June: new.
- **Tracker libraries as references.** keep as reference only · effort low, impact low · Not built · `tracker`
  - Now: BoxMOT is AGPL-3.0, v26.0.0 on 2026-10-27, with native C++ ByteTrack, BoT-SORT and OccluBoost [12]. motcpp is AGPL-3.0, not permissive as June said; last push April 2026 [13]. Roboflow `trackers` is Apache-2.0, v2.7.2 on 2026-12-29, Python [4].
  - For us: port from `trackers` or the MIT originals. Do not copy BoxMOT or motcpp code into a product we also license commercially.
  - Changed since June: licence corrected, permissive library added.
- **New real-time trackers.** watch · effort medium, impact low · Not built · `tracker`
  - Now: Ultralytics Tracker (preprint, December 2026) claims first place on HOTA in 101 of 110 settings at 8.7 ms a frame on an RTX PRO 6000, using features from its own detector [14]. Vendor claim. Ultralytics code is AGPL-3.0 [15]. End-to-end transformer trackers were not re-checked; skip them on cost.
  - For us: nothing to adopt yet.
  - Changed since June: new.
- **Cross-camera identity.** pilot · effort high, impact high · Not built · `zm-api`
  - Now: Frigate's face recognition docs describe identity per tracked person, with no cross-camera matching [16]. I found none in Viseron's readme [17].
  - For us: the tracker drops embeddings from its output, so nothing downstream receives them. Start with plates, which `lpr` already reads, then faces, then appearance plus camera layout and travel time.
  - Changed since June: nothing built. The ReID prerequisite is now partly met.
- **Offline tracklet merging for recorded events.** watch · effort medium, impact medium · Not built · `review_export`, `zm-api`
  - Now: BoxMOT can run GTA post-processing during evaluation [12].
  - For us: still useful for review and synopsis. It waits on a usable ReID model.
  - Changed since June: nothing.
- **Vehicle ReID.** watch · effort medium, impact low · Not built · `lpr`
  - Now: OpenVINO `vehicle-reid-0001` is OSNet-based, rank-1 96.31% on VeRi-776, with an MIT licence link [18]. VeRi asks that the data be used for non-commercial purposes only [19].
  - For us: the `lpr` design names this model for its planned car check. "MIT" covers the code, not the data question. Settle that before shipping it.
  - Changed since June: licence of the data checked.

**References**

1. OC-SORT, https://github.com/noahcao/OC_SORT
2. ByteTrack, https://github.com/FoundationVision/ByteTrack
3. Frigate tracker source, https://github.com/blakeblackshear/frigate/tree/dev/frigate/track
4. Roboflow trackers, https://github.com/roboflow/trackers
5. Roboflow trackers evaluation results, https://github.com/roboflow/trackers/blob/develop/docs/evaluations/results.md
6. UCMCTrack, https://github.com/corfyi/UCMCTrack
7. deep-person-reid (torchreid), https://github.com/KaiyangZhou/deep-person-reid
8. torchreid model zoo, https://kaiyangzhou.github.io/deep-person-reid/MODEL_ZOO
9. MSMT17 release agreement, https://www.pkuvmc.com/agreement/RELEASE_AGREEMENT-MSMT17.pdf
10. Market-1501 project page, https://zheng-lab-anu.github.io/Project/project_reid.html
11. Open Model Zoo person re-identification models, https://github.com/openvinotoolkit/open_model_zoo/tree/master/models/intel
12. BoxMOT, https://github.com/mikel-brostrom/boxmot/releases/tag/v26.0.0
13. motcpp, https://github.com/Geekgineer/motcpp
14. Ultralytics Tracker preprint, https://arxiv.org/abs/2612.14102
15. Ultralytics repository, https://github.com/ultralytics/ultralytics
16. Frigate face recognition, https://docs.frigate.video/configuration/face_recognition
17. Viseron, https://github.com/roflcoopter/viseron
18. vehicle-reid-0001 model card, https://github.com/openvinotoolkit/open_model_zoo/tree/master/models/public/vehicle-reid-0001
19. VeRi dataset page, https://vehiclereid.github.io/VeRi/

## Number plates and vehicle speed

Both are new since June. `lpr` was rewritten on 2026-12-25 to give one record per vehicle visit, voting over many frames, with an optional daily log and watchlist (merge 759230c). `vehicle_speed` is new the same day (fd452c2): a per-camera road calibration and a fit of each pass, with an error margin and a browser calibration page.

The open field has not moved much. fast-alpr and its sister projects are the usual building blocks. Frigate ships both plate reading and speed estimation. OpenALPR is effectively stale.

Two gaps matter. The licence of the plate-finder weights is unclear. And the results stop at the engine: zm-api accepts both plugins in a pipeline and can keep a plate log beside a monitor's recordings (8cf9434), but it has no table or endpoint for plates or speeds, and zm-web has no page for either.

**Findings**

- **Visit-based plate reader.** keep · effort medium, impact high · Built · `lpr`
  - Now: fast-alpr (MIT code, v0.4.0, March 2026) pairs a plate detector with fast-plate-ocr (v1.1.0, March 2026), whose current global models are `cct-s-v2` and `cct-xs-v2` [1][2].
  - For us: `plugins/lpr` runs both models in ONNX Runtime from C++, from paths the user sets. Our own results on an RTX 5070 Ti, three clips of one 4K road camera: 48 certain plates, 45 right, 0 wrong, 3 unjudgeable. One live hour: 829 records, 363 certain, 87 doubtful, 379 unreadable; of 40 certain ones checked by eye, 37 agreed, 1 looked wrong, 2 were too blurred. Cars recorded against cars by eye: 65 of 69, 28 of 29, 40 of 43 (`docs/superpowers/specs/2026-12-25-lpr-design.md`). Plate width is the limit: aim for 50 px or more.
  - Changed since June: rewritten.
- **Plate model licences.** adopt now (resolve before release) · effort medium, impact high · Not built · `lpr`
  - Now: the detector repo is MIT [3], but its author says he trained the plate models with his fork of YOLOv9, which is GPL-3.0, and is not sure how that applies to exported weights [4][5]. He says the OCR weights are free for commercial use [6]. The detector data is about 11,000 images scraped mostly from free or open sets [7]. Two licence questions were opened in late December and are unanswered [8].
  - For us: we ship no weights, which limits the exposure. Before offering a default download, either get a written answer or train our own detector on a permissive architecture. `open-image-models` 0.6.0 added RF-DETR support [3].
  - Changed since June: new.
- **Frigate as the comparison.** watch · effort low, impact medium · Partly built · `lpr`
  - Now: Frigate uses a YOLOv9 plate detector and PaddleOCR, runs on CPU with AVX2, matches known plates with regex and a character distance, and supports dedicated plate cameras [9]. PaddleOCR is Apache-2.0 [10].
  - For us: we lack regex and fuzzy watchlist matching and a user interface. We have visit records, certain or doubtful marking and plate layouts. No head-to-head accuracy test exists.
  - Changed since June: new.
- **Other readers.** skip · effort low, impact low · Not built · `lpr`
  - Now: OpenALPR is AGPL-3.0, last release 2016, last push January 2024 [11].
  - For us: nothing to take. I found no open 2026 global model shown to beat fast-plate-ocr (unconfirmed either way).
  - Changed since June: new.
- **Verified known cars.** watch · effort high, impact medium · Not built · `lpr`, `zm-api`
  - Now: the vehicle matching model the design names was trained on data limited to non-commercial use [12][13].
  - For us: the car check and second proof in the design (stages 2 and 3) are not built. Choose a model with clean data first.
  - Changed since June: new.
- **Speed from tracked boxes.** pilot · effort low, impact medium · Built · `vehicle_speed`
  - Now: Frigate estimates speed from a four-point zone with measured edge lengths, calls it an estimate, and says not to use it for law enforcement [14].
  - For us: `plugins/vehicle_speed/speed_core.hpp` corrects lens bend, maps the road, fits a footprint to each pass and drops uncertain ones. Our own result: typically 2.4% (0.9 km/h) off, worst 7%, against speeds taken from wheel positions in the same footage on 42 cars. It is not checked against GPS or radar, or in darkness (`docs/superpowers/specs/2026-12-25-vehicle-speed-design.md`). Do one drive-past at a known speed, then call it built and proven. It is not legal evidence.
  - Changed since June: new.
- **Store and show plates and speeds.** adopt now · effort medium, impact high · Not built · `zm-api`, `zm-web`
  - Now: our own gap.
  - For us: zm-api's plugin list now has `lpr` and `vehicle_speed`, and `log_dir: true` keeps a plate log per monitor (`zm-api/src/service/zmnext/graph.rs`, 8cf9434). Nothing reads that log back. Add tables, endpoints and a search page for `plate_pass` and `vehicle_speed`. Until then results live in MQTT, webhooks or the log files.
  - Changed since June: new.

**References**

1. fast-alpr, https://github.com/ankandrew/fast-alpr
2. fast-plate-ocr, https://github.com/ankandrew/fast-plate-ocr
3. open-image-models, https://github.com/ankandrew/open-image-models
4. Maintainer reply on detector training, https://github.com/ankandrew/open-image-models/issues/22
5. YOLOv9, https://github.com/WongKinYiu/yolov9
6. Maintainer reply on weight licences, https://github.com/ankandrew/open-image-models/issues/20#issuecomment-4653891541
7. Maintainer reply on detector data, https://github.com/ankandrew/open-image-models/issues/14#issuecomment-3660472823
8. Open licence questions, https://github.com/ankandrew/open-image-models/issues/39 and https://github.com/ankandrew/open-image-models/issues/40
9. Frigate licence plate recognition, https://docs.frigate.video/configuration/license_plate_recognition/
10. PaddleOCR, https://github.com/PaddlePaddle/PaddleOCR
11. OpenALPR, https://github.com/openalpr/openalpr
12. vehicle-reid-0001 model card, https://github.com/openvinotoolkit/open_model_zoo/tree/master/models/public/vehicle-reid-0001
13. VeRi dataset page, https://vehiclereid.github.io/VeRi/
14. Frigate zones and speed estimation, https://docs.frigate.video/configuration/zones

## Actions, falls and sound

Since June we added a pose-based fall rule in `analytics_rules` (025ad8c, September) and a log-mel front end in `audio_detect` (b44f170). There is still no `detect_action` plugin and no speech to text.

`audio_detect` ships no model. It runs any ONNX classifier the user supplies, on a 1 s window every 0.5 s, from a raw waveform (YAMNet style) or a log-mel spectrogram.

In the field, sound tagging has moved little: CED and EfficientAT remain the sensible choices. The changes are in open zero-shot audio (LAION CLAP2, Meta PE-AV) and in speech to text, where Frigate now ships transcription and several small streaming models run in sherpa-onnx.

**Findings**

- **Pose-based fall rule.** keep · effort low, impact medium · Built · `analytics_rules`
  - Now: no outside model. It uses our pose keypoints.
  - For us: `plugins/analytics_rules/fall.hpp` combines torso tilt, a wide box and a low head, then requires the person to stay down and still after being upright. Tests are synthetic; I found no measurement on real falls. Measure it before relying on it.
  - Changed since June: built.
- **Skeleton action classifier.** watch · effort high, impact medium · Not built · new `detect_action`
  - Now: PYSKL (Apache-2.0, last release 2022) and MMAction2 (Apache-2.0, last release 2023) are the toolboxes [1][2]. NTU RGB+D, the main training set, is for academic, non-commercial use only [3].
  - For us: confirmed absent. A clean commercial model needs our own or permissively licensed data. Start only if the fall rule proves too weak.
  - Changed since June: downgraded from pilot. June's fall accuracy figures were not re-checked and should not guide us.
- **CED and EfficientAT sound taggers.** adopt now · effort low, impact high · Partly built · `audio_detect`
  - Now: CED code on Hugging Face is Apache-2.0, with ready ONNX. AudioSet mAP is 48.1 (tiny, 5.5M parameters), 49.0 (mini, 9.6M), 49.6 (small, 22M) and 50.0 (base, 86M) [4]. EfficientAT is MIT, mAP 43.2 to 47.7 from 1M to 10.6M parameters for the MobileNet variants listed [5]. YAMNet scores 0.306 balanced mAP on its own AudioSet evaluation [6]. sherpa-onnx packages all four CED sizes [7].
  - For us: the front end exists but does not match CED's preprocessing, which uses centred frames and a decibel scale with a 120 dB range [8]. Ours uses uncentred frames and a natural log by default. I found no test against either model. Match it, verify outputs against the reference, then ship a label file and a default download. June's "CED-base 49.0 mAP, about 10M parameters" mixed up base and mini.
  - Changed since June: front end built, models not wired.
- **Zero-shot sound events.** pilot · effort medium, impact medium · Not built · `audio_detect`
  - Now: LAION released CLAP2 on 2026-10-26, 27M to 340M parameters (both towers), Apache-2.0 [9]. About 94% of its training samples carry a Creative Commons licence [9]. Its paper reports no zero-shot classification figure on the abstract page [10]. Meta's PE-AV is Apache-2.0 [11]. Original LAION CLAP weights are Apache-2.0 [12]. Microsoft CLAP is archived [13].
  - For us: embed the user's labels once with the text tower, then run only the audio tower live. CLAP2 publishes no ONNX file [9], so we would export it. Test its smallest size against CED on real gunshot, glass and scream clips.
  - Changed since June: newer and more permissive options.
- **Speech to text.** pilot · effort medium, impact medium · Not built · new plugin or `zm-api` job
  - Now: Frigate transcribes live with sherpa-onnx or faster-whisper, and recorded speech events on request [14]. sherpa-onnx (Apache-2.0, 2.0.4) packages Parakeet, Moonshine, Nemotron 3.5 streaming and Cohere Transcribe [15]. Licences: Parakeet TDT 0.6b v3 is CC-BY-4.0 with 25 European languages [16]; Moonshine streaming and English models are MIT, but some older non-English models are non-commercial [17]; Nemotron 3.5 ASR streaming is OpenMDW-1.1 with 40 locales [18]; Cohere Transcribe 2.0 Nano is Apache-2.0 [19]; faster-whisper is MIT, last release October 2025 [20].
  - For us: trigger on a speech tag, transcribe the clip, and store text for search. Recording speech has legal limits in many places, so keep it off by default. CPU speed is not measured by us.
  - Changed since June: not covered in June.
- **Fusing sound and vision in rules.** watch · effort low, impact medium · Not built · `analytics_rules`
  - Now: a design choice of ours; no outside model needed.
  - For us: `analytics_rules` reads `tracked_detection` and `pose`, not `audio_event`. A time-window rule (scream or glass plus person in zone) is cheap once tagging is verified. zm-api can already start an event on `audio_event`, but I found no code there that reads `analytics` events.
  - Changed since June: nothing.

**References**

1. PYSKL, https://github.com/kennymckormick/pyskl
2. MMAction2, https://github.com/open-mmlab/mmaction2
3. NTU RGB+D terms, https://rose1.ntu.edu.sg/dataset/actionRecognition/
4. CED-base model card, https://huggingface.co/mispeech/ced-base
5. EfficientAT, https://github.com/fschmid56/EfficientAT
6. YAMNet readme, https://github.com/tensorflow/models/tree/master/research/audioset/yamnet
7. sherpa-onnx audio tagging models, https://github.com/k2-fsa/sherpa-onnx/releases/tag/audio-tagging-models
8. CED feature extractor, https://huggingface.co/mispeech/ced-base/blob/main/feature_extraction_ced.py
9. CLAP2 large model card, https://huggingface.co/laion/clap2-large-audioxl-s1B
10. LAION-Audio-XL paper, https://arxiv.org/abs/2611.11592
11. Perception Models (PE-AV), https://github.com/facebookresearch/perception_models
12. LAION CLAP weights, https://huggingface.co/laion/larger_clap_general
13. Microsoft CLAP, https://github.com/microsoft/CLAP
14. Frigate audio detectors and transcription, https://docs.frigate.video/configuration/audio_detectors/
15. sherpa-onnx ASR models, https://github.com/k2-fsa/sherpa-onnx/releases/tag/asr-models
16. Parakeet TDT 0.6b v3, https://huggingface.co/nvidia/parakeet-tdt-0.6b-v3
17. Moonshine licence, https://github.com/moonshine-ai/moonshine/blob/main/LICENSE
18. Nemotron 3.5 ASR streaming, https://huggingface.co/nvidia/nemotron-3.5-asr-streaming-0.6b
19. Cohere Transcribe 2.0 Nano, https://huggingface.co/CohereLabs/cohere-transcribe-2.0-nano
20. faster-whisper, https://github.com/SYSTRAN/faster-whisper

## Vision language models for describing events

Small open models have moved on. Qwen3.5 (0.8B to 9B, March 2026) and Gemma 4 (April 2026) read images and video natively and are Apache-2.0 [1][2][3][4]. No Qwen release since adds a small size: 3.6 and 3.8 start at 27B, and Qwen4 is 35B [1][5]. Serving has caught up too. All five common local servers accept the OpenAI chat format, so the model and server can be the user's choice.

June was wrong to call our Qwen3.5-2B build outdated and point us to Qwen3-VL. Qwen3.5 is the newer family, and its build was a normal quantization with an extra draft-model file that the loader tripped on [6][7]. Qwen3-VL can still win on small details [8], so choose by testing, not by release date.

We have two working plugins. `describe_vlm` describes on a timer or after an event, and on demand. `llm_event_review` reviews alerts as a montage and writes a summary per tracked object. Only the first one's text reaches the database. Neither can use a native cloud API. Small models still invent details, so they should describe what the detector found, not decide it.

**Findings**

- **Default local model.** replace · effort low, impact high · Built · `describe_vlm`, `llm_event_review`
  - Now: Qwen3.5-4B's card claims it beats Qwen3-VL (vendor claim). It thinks before answering by default; the 2B does not [2][3]. Gemma 4 comes as E2B, E4B and 12B with image, video and audio input; E4B holds 8B parameters in total despite its name [4][9]. MiniCPM-V 4.7 1B (October 2026, Apache-2.0) is a new very small option [10]. Frigate reports that Qwen3.6 and 3.8 miss small objects and hand interactions that Qwen3-VL catches [8].
  - For us: defaults are `moondream` in `describe_vlm.cpp` and Qwen3-VL-8B-FP8 in `llm_event_review.cpp`; `pipelines/person_alert.template.json` uses Qwen3-VL-4B; `bench/metal/run_mlx_vlm_server.sh` uses Qwen3.5-2B (our figure: about 4 s a frame at 720p on an M4 Pro). Test Qwen3.5-4B, Gemma 4 E4B and Qwen3-VL-4B on our own clips and set one default per hardware tier. `describe_vlm` cannot turn thinking off, so add that before trying the 4B with its 128 token limit.
  - Changed since June: Qwen3.5 is no longer treated as the wrong choice.
- **Models to avoid or hold.** skip · effort low, impact medium · Not built · `describe_vlm`
  - Now: FastVLM's weights are licensed for research only [11]. LFM3-VL-2B (October 2026) allows commercial use only below USD 10 million annual revenue [12]. Moondream 3.1 weights are source-available: commercial products are allowed, hosting the model for others is not [13]. SmolVLM2 is Apache-2.0 but has had no new model since April 2025 [14]. InternVL3.5 small models date from September 2025 [15].
  - For us: do not ship or default to FastVLM or LFM. The `moondream` default names an older Apache-2.0 release, not 3.1 [16]; replace it anyway with the model chosen above.
  - Changed since June: June offered FastVLM as a fallback. Its weight licence rules that out.
- **Local serving.** adopt now · effort medium, impact high · Partly built · `describe_vlm`, packaging
  - Now: llama.cpp server (b13810, MIT) has continuous batching by default, image, audio and video input, JSON schema output and prompt caching [17][18]. vLLM 0.36.0 (Apache-2.0) batches, constrains output to a schema and reuses image encoder output by content hash [19][20]. mlx-vlm 0.8.6 (MIT, now at Neywa-Labs) has continuous batching, a vision feature cache, prefix caching and JSON schema output [21]. vllm-mlx 0.7.0 (Apache-2.0) has batching, schema output and an opt-in image cache [22][23]. Ollama 0.40.26 (MIT) takes parallel requests and a JSON schema locally [24][25].
  - For us: our plugins are plain OpenAI clients, so keep that. Package llama.cpp server as the default (there are official Qwen3.5 and Gemma 4 GGUF files) [18][26]. On Macs keep mlx-vlm; it merged a fix for the Qwen draft-weights load error, so the workaround in our script is probably unneeded (untested) [7]. MLX runs on the CPU and GPU, not the Neural Engine [27]; correct the script comment that says "ANE/GPU".
  - Changed since June: mlx-vlm now batches and caches, so switching to vllm-mlx is no longer needed. The 28x speedup June quoted is for a repeated identical image (vendor figure, M4 Max) [28]. New camera frames are not identical.
- **Several frames per request.** keep · effort low, impact medium · Built · `describe_vlm`, `llm_event_review`
  - Now: Frigate sends up to 20 frames to summarize a review item [29]. A December 2026 lab benchmark of mostly cloud models found they often mislocate things, and that marking the subject with a box helped most [30].
  - For us: `describe_vlm` sends up to 8 frames with time captions (default 1; template 4) (2cc7e31). `llm_event_review` tiles 6 frames cropped to the track into one image of about 400,000 pixels. Compare the montage with separate images, and try a box on the tracked object.
  - Changed since June: built.
- **Structured output.** adopt now · effort low, impact medium · Partly built · `describe_vlm`
  - Now: OpenAI's strict mode requires every field to be required and `additionalProperties: false` [31]. Claude requires the latter too [32].
  - For us: `kSceneSchema` in `describe_vlm.cpp` has no `additionalProperties: false` and leaves `confidence` optional, so by those documents a cloud API would refuse it (untested). Fix the schema and keep the tolerant parser. `llm_event_review` returns free text only, so it has no threat level.
  - Changed since June: `describe_vlm` now asks for `description`, `threat_level` and `confidence` (2cc7e31).
- **Bring your own key providers.** adopt now · effort medium, impact high · Not built · `llm_event_review/provider.hpp`
  - Now: Claude's native API takes `output_config.format` for schema output and `cache_control` for caching, including images [32][33]. Its OpenAI layer is meant for testing, has no prompt caching and accepts only strict schemas [34]. Gemini's OpenAI layer is still beta [35]; its current docs lead with the Interactions API, which caches implicitly only [36][37]. OpenRouter takes images and schemas, but schema support differs per provider, so set `require_parameters` [38][39]. OpenAI caches image prefixes from 1,024 tokens on GPT-5.6 and later [40].
  - For us: one local provider exists. It can send a bearer key, but the `provider` setting is ignored; `describe_vlm` has no key at all. A cloud adapter should also drop the local `chat_template_kwargs` field. Add one OpenAI-compatible adapter (OpenAI, Gemini, OpenRouter, local) and one native Claude adapter. Caching needs a long fixed prompt (512 to 4,096 tokens on Claude) [33], so our one-line prompts gain nothing from it.
  - Changed since June: not listed in June.
- **Descriptions people can see and search.** adopt now · effort medium, impact high · Partly built · `zm-api`, `zm-web`
  - Now: Frigate 0.18 has review summaries, a chat agent over its events and several model providers [29][41].
  - For us: zm-api writes each timed or triggered description to the event's notes, replacing the last one, and indexes it for search, which is off by default (`service/zmnext/ingest.rs`). It drops `threat_level`. It ignores `llm_event_review` output, because no event code exists for it yet. zm-web shows notes, but calls neither the describe endpoint (cf07d20) nor the search endpoint. Store reviews, keep every description and add both to zm-web.
  - Changed since June: on-demand describe is new (71fed43). June's claim that we are ahead of Frigate no longer holds.
- **Event-gated review, and the model as describer only.** keep · effort low, impact high · Built · `llm_event_review`, `alert_policy`
  - Now: on 550 UCF-Crime videos, Gemma 3 4B caught almost every anomaly but raised false alarms on 67% to 91% of normal videos; better prompted InternVL3.5-8B and Qwen3-VL-8B reached about 0.88 balanced accuracy [42]. A benchmark of 13 models found none above 20% on its strictest warning measure [43]. In the lab benchmark of cloud models, smaller ones often matched larger ones, and invented answers came with high stated confidence [30].
  - For us: the track-gated trigger and per-object cooldown are right. Keep counts in the database, treat `confidence` from the model as unreliable, and do not let a description silence an alert.
  - Changed since June: newer evidence, same advice.

**References**

1. Qwen3.6 repository news, https://github.com/QwenLM/Qwen3.6
2. Qwen3.5-4B model card, https://huggingface.co/Qwen/Qwen3.5-4B
3. Qwen3.5-2B model card, https://huggingface.co/Qwen/Qwen3.5-2B
4. Gemma 4 announcement, https://blog.google/innovation-and-ai/technology/developers-tools/gemma-4/
5. Qwen models by creation date, https://huggingface.co/api/models?author=Qwen&sort=createdAt&direction=-1&limit=40
6. Qwen3.5-2B-OptiQ-4bit card, https://huggingface.co/mlx-community/Qwen3.5-2B-OptiQ-4bit
7. mlx-vlm pull request 1754, https://github.com/Neywa-Labs/mlx-vlm/pull/1754
8. Frigate generative AI configuration, https://docs.frigate.video/configuration/genai/genai_config
9. Gemma 4 E4B model card, https://huggingface.co/google/gemma-4-E4B-it
10. MiniCPM-V 4.7 1B model card, https://huggingface.co/openbmb/MiniCPM-V-4.7-1B
11. FastVLM model licence, https://github.com/apple/ml-fastvlm/blob/main/LICENSE_MODEL
12. LFM3-VL-2B licence, https://huggingface.co/LiquidAI/LFM3-VL-2B
13. Moondream Model License 1.0, https://moondream.ai/licenses/model/1.0
14. SmolVLM models by creation date, https://huggingface.co/api/models?author=HuggingFaceTB&search=SmolVLM&sort=createdAt&direction=-1
15. InternVL models by creation date, https://huggingface.co/api/models?author=OpenGVLab&search=InternVL&sort=createdAt&direction=-1
16. Moondream models and licences, https://huggingface.co/api/models?author=moondream&sort=createdAt&direction=-1
17. llama.cpp server README, https://github.com/ggml-org/llama.cpp/blob/master/tools/server/README.md
18. llama.cpp multimodal documentation, https://github.com/ggml-org/llama.cpp/blob/master/docs/multimodal.md
19. vLLM structured outputs, https://github.com/vllm-project/vllm/blob/v0.36.0/docs/features/structured_outputs.md
20. vLLM multimodal inputs, https://github.com/vllm-project/vllm/blob/v0.36.0/docs/features/multimodal_inputs.md
21. mlx-vlm README and releases, https://github.com/Neywa-Labs/mlx-vlm
22. vllm-mlx README, https://github.com/waybarrios/vllm-mlx
23. vllm-mlx multimodal guide, https://github.com/waybarrios/vllm-mlx/blob/main/docs/guides/multimodal.md
24. Ollama structured outputs, https://docs.ollama.com/capabilities/structured-outputs
25. Ollama FAQ on concurrency, https://github.com/ollama/ollama/blob/main/docs/faq.mdx
26. ggml-org Qwen3.5-4B GGUF, https://huggingface.co/ggml-org/Qwen3.5-4B-GGUF
27. MLX README, https://github.com/ml-explore/mlx
28. Native LLM and MLLM inference at scale on Apple Silicon, https://arxiv.org/abs/2601.19139
29. Frigate review summaries, https://docs.frigate.video/configuration/genai/genai_review
30. NC State LAS, Benchmarking vision-language models on surveillance video, https://ncsu-las.org/2026/12/benchmarking-vision-language-models-on-surveillance-video/
31. OpenAI structured outputs, https://developers.openai.com/api/docs/guides/structured-outputs
32. Claude structured outputs and schema rules, https://platform.claude.com/docs/en/build-with-claude/structured-outputs
33. Claude prompt caching, https://platform.claude.com/docs/en/build-with-claude/prompt-caching
34. Claude OpenAI SDK compatibility, https://platform.claude.com/docs/en/api/openai-sdk
35. Gemini OpenAI compatibility, https://aistudio.google.com/docs/openai
36. Gemini structured output, https://aistudio.google.com/docs/structured-output
37. Gemini caching, https://aistudio.google.com/docs/caching
38. OpenRouter structured outputs, https://openrouter.ai/docs/guides/features/structured-outputs
39. OpenRouter image inputs, https://openrouter.ai/docs/guides/overview/multimodal/image-understanding
40. OpenAI prompt caching, https://developers.openai.com/api/docs/guides/prompt-caching
41. Frigate 0.18.0 release notes, https://github.com/blakeblackshear/frigate/releases/tag/v0.18.0
42. Evaluating prompting strategies for compact vision-language models, https://arxiv.org/abs/2612.14206
43. PaSBench-Video, https://arxiv.org/abs/2606.02443

## Anomaly detection and unusual activity alerts

"Unusual activity" alerts ship today. Avigilon has Unusual Activity Detection, which learns what a scene normally looks like and flags people or vehicles in odd places or at odd speeds [1]. Ring announced alerts in January 2026 that learn each camera's routine from text descriptions of past events [2]. Frigate, the closest open recorder, has no learned baseline: it asks a model to rate each review item against a written account of what is normal, which can be set per camera [3]. The 2026 announcements I opened from UniFi Protect, Verkada and Milestone BriefCam name none [4][5][6].

Research has moved to methods that need no training and use a frozen vision language model. Two 2026 papers warn that the headline scores are less meaningful than they look [7][8]. Small models can also raise many false alarms [9].

We have no anomaly score. We do have the parts in front of one: motion gating, detection, tracking, zone rules and event review. The best next step is simple statistics on what each camera normally sees, then a model check of the outliers. June was wrong that no open-source recorder had anything like this.

**Findings**

- **Per-camera statistics on detections.** pilot · effort medium, impact high · Not built · `zm-api`, `analytics_rules`
  - Now: Avigilon learns typical location and speed per scene [1]. Ring learns each camera's routine from descriptions [2].
  - For us: we already have tracked class, position and time, plus speed from `vehicle_speed` on calibrated roads. Flag a class in a place, hour or direction that this camera rarely sees. This needs no new model and the reason is easy to show. It is our proposal, not a tested result.
  - Changed since June: not listed in June.
- **Written "what is normal here" prompt and rating.** adopt now · effort low, impact medium · Partly built · `llm_event_review`, `describe_vlm`
  - Now: Frigate returns a threat level of 0 to 2 against an activity context, per camera if wanted [3].
  - For us: both plugins take a free prompt, and `describe_vlm` can return `threat_level` (2cc7e31), which zm-api does not yet store. Add a normal-activity field per camera and a rating to `llm_event_review`. Use it to rank and label, not to hide alerts.
  - Changed since June: not listed in June.
- **Fast filter, then model on the outliers.** pilot · effort medium, impact high · Partly built · `llm_event_review`, `motion_gate`, `tracker`
  - Now: Cerberus learns normal behaviour rules offline, then calls the model only on deviations, with the moving region marked. The authors report 57.68 fps on an L40S [10].
  - For us: the cheap path and track crop exist (`llm_event_review.cpp`). No deviation score feeds it. Use the statistics above as that score.
  - Changed since June: the fast path is built; the scoring is not. Dropped from adopt now until a score exists.
- **Anomalies the user writes in words.** pilot · effort medium, impact medium · Not built · `llm_event_review`, `alert_policy`
  - Now: AnyAnomaly (WACV 2026, code MIT) takes a text description such as an event to watch for and answers it with a frozen vision language model on key frames, with no training [11][12].
  - For us: ask a yes or no question on alert frames. `detect_openvocab` cannot do this alone: its word list is fixed when the model is exported (`detect_openvocab.schema.json`).
  - Changed since June: June said it maps directly onto `detect_openvocab`. It does not.
- **Scoring a model's answer.** watch · effort low, impact medium · Not built · `llm_event_review`
  - Now: scoring by the probability of each possible answer, not the one answer printed, raised benchmark results by 7.66 to 19.95 points (August 2026) [8]. FAM-VAD (December 2026) applies a similar idea to when an event happens in a clip [13].
  - For us: needs token probabilities from the server, which many cloud APIs may not give (unconfirmed). Consider it when we build a score on a local model.
  - Changed since June: new.
- **Normality from image embeddings.** watch · effort medium, impact medium · Not built · new plugin
  - Now: NOVA builds a normal reference from the first frames of each video and reports 89.86 AUC on UCF-Crime [14]. The training-free memory and subspace methods June cited target industrial and medical images [15][16].
  - For us: I found no evidence that a per-camera embedding memory works on security cameras over days of changing light and weather. Try it only after the statistics, and measure it on our footage.
  - Changed since June: moved from pilot to watch.
- **Learning rules from normal footage.** watch · effort medium, impact medium · Not built · `analytics_rules`
  - Now: AnomalyRuler (ECCV 2024, code MIT) turns a few normal frames into written rules that a model then applies [17][18].
  - For us: a possible setup helper that drafts the per-camera normal text for the user to edit.
  - Changed since June: moved from pilot to watch.
- **Trained anomaly detectors.** skip · effort high, impact low · Not built · none
  - Now: weakly supervised detectors need labelled training video. A study of pooled frame scores shows that one score per video can reach 81.40% to 97.18% on the usual measure while locating nothing within the video [7].
  - For us: do not build one, and do not choose any method by its benchmark AUC alone.
  - Changed since June: June ranked methods by that measure.

**References**

1. Avigilon Unity and Alta analytics guide (2024), https://www.avigilon.com/fs/documents/Unity-and-Alta-guide.pdf
2. Ring at CES 2026, https://ring.com/blog/about-ring/ring-unveils-a-new-generation-of-smarter-more-connected-security-at-ces-2026
3. Frigate review summaries, https://docs.frigate.video/configuration/genai/genai_review
4. UniFi Protect 7.2, https://blog.ui.com/article/welcome-to-protect-7-2
5. Verkada, new camera alerts September 2026, https://www.verkada.com/blog/new-camera-alerts-september-2026/
6. Milestone, open platform press release (March 2026), https://www.milestonesys.com/company/news/press-releases/open-platform-ai-native-era/
7. Look inside each video, https://arxiv.org/abs/2608.21854
8. A VLM answer is not an anomaly score, https://arxiv.org/abs/2608.21244
9. Evaluating prompting strategies for compact vision-language models, https://arxiv.org/abs/2612.14206
10. Cerberus, https://arxiv.org/abs/2510.16290
11. AnyAnomaly, https://arxiv.org/abs/2503.04504
12. AnyAnomaly code, https://github.com/SkiddieAhn/Paper-AnyAnomaly
13. Marginalizing temporal answers for training-free video anomaly detection, https://arxiv.org/abs/2612.09485
14. NOVA, https://arxiv.org/abs/2609.06360
15. AF-CLIP, https://arxiv.org/abs/2507.19949
16. SubspaceAD, https://arxiv.org/abs/2602.23013
17. AnomalyRuler paper, https://arxiv.org/abs/2407.10299
18. AnomalyRuler code, https://github.com/Yuchen413/AnomalyRuler

## Natural-language event search and multimodal retrieval

Local search over camera events is now ordinary. Frigate 0.18 (September 2026, 0.18.4 in December) searches thumbnails and descriptions, has "find similar", triggers and a tool-calling chat [1][2]. Permissively licensed models that put text and images in one space are small enough to run on site [3].

Since June we built the first slice in zm-api: hybrid search over event descriptions on MariaDB VECTOR, not sqlite-vec as June assumed. It is off by default and has no image embeddings, no packaged model servers and no screen in zm-web.

Two June claims no longer hold. Jina CLIP v2, which June recommended, is non-commercial (CC BY-NC 4.0) [4]. And we do not lead Frigate on grounded questions and answers: Frigate shipped a chat agent [2], while our counting and date handling are much thinner than the June design.

**Findings**

- **MariaDB VECTOR as the store.** keep · effort low, impact high · Built · `zm-api`
  - Now: VECTOR is generally available from MariaDB 11.8. The index is a modified HNSW with cosine or euclidean distance [5]. 12.3.4 and 11.8.10 are current [6]. MariaDB claims up to 30% more queries per second in 12.3 than 11.8 at equal recall [7]. A WHERE clause is applied after the index returns candidates [8]. New enough: Debian 13 (11.8.9) [9], Ubuntu 26.04 (11.8.6) [10], Fedora 44 and 45 [11], openSUSE Leap 16.0 [12], CentOS Stream 9 and 10 through the optional 11.8 packages [13]. Too old: Debian 12, Ubuntu 22.04 and 24.04 [9][10].
  - For us: `src/service/search/mariadb.rs` (dfc9887). It over-fetches 8 times when filtered, so narrow filters can return fewer results than exist. It does not pre-filter, whatever the plan and code comments say. Document 11.8 as the requirement.
  - Changed since June: replaced sqlite-vec as the primary store.
- **Fallback for other databases.** skip (sqlite-vec) · effort low, impact medium · Not built · `zm-api`
  - Now: MySQL 9.7 Community has a VECTOR type but no `DISTANCE()` function; that is limited to HeatWave and MySQL AI [14]. sqlite-vec is at 0.1.9, pre-v1, Apache-2.0, with IVF and DiskANN indexes in 0.1.10 alphas [15]. sqliteai/sqlite-vector is at 1.2.0, Apache-2.0 [16].
  - For us: do not build a second store. Fix the reporting instead. With search enabled on MySQL or older MariaDB, `backend = "auto"` picks `sqlite`, which has no implementation. `mod.rs` then reports search as enabled and returns empty results with no error. It should report disabled.
  - Changed since June: June planned sqlite-vec as the store.
- **One image and text model: EmbeddingGemma 2.** adopt now · effort medium, impact high · Not built · `zm-api`
  - Now: released October 2026, Apache-2.0, 440M parameters for text and images (270M text only), 768 dimensions with 512, 256 and 128 truncation [3]. Google's figures on MMEB-v2 image tasks: 57.3 at 768, 56.9 at 512, 55.5 at 256, 45.6 at 128. Its report does not compare against SigLIP 2 [17]. llama.cpp (MIT) supports it [18]. Frigate's docs recommend it [19]. Fallback: SigLIP 2, Apache-2.0 [20].
  - For us: `image_embed` is a config key with no code behind it, and only `kind=text` rows are written. Pilot on our own crops, then use one model for both. Set `embed_dim` to 512 (the default 384 is not a listed size), add the model's query and document prompts [3], and change the provider: it speaks TEI `/embed`, which carries text only [21]. Make `similar` choose a kind once two rows exist per event.
  - Changed since June: new model. June proposed SigLIP 2 or Jina CLIP v2.
- **Text-only alternative: Qwen3-Embedding-0.6B.** watch · effort low, impact medium · Partly built · `zm-api`
  - Now: Apache-2.0 [22]. TEI 1.10 serves it [21][23]. EmbeddingGemma 1 is under the Gemma terms, which carry use restrictions [24]; version 2 is not [3].
  - For us: the provider and 384-dimension default suit it today (`provider.rs`). No model is chosen or shipped. Use it if EmbeddingGemma 2 loses on short event text.
  - Changed since June: EmbeddingGemma 1 is superseded.
- **Models we cannot ship.** skip · effort low, impact high · Not built · licensing
  - Now: Jina CLIP v2 [4], jina-embeddings-v5 [25] and jina-reranker-v3 [26] are CC BY-NC 4.0. jina-embeddings-v4 is under the Qwen Research License [27]. Apple's MobileCLIP2 weights are for research only [28]. Qwen3-VL-Embedding-2B is Apache-2.0 and scores higher (74.8 on MMEB-v2 image retrieval, its own claim), but is far larger [29].
  - For us: keep these out of defaults and docs. Jina CLIP v1 is Apache-2.0 but older [30].
  - Changed since June: June gave no licences.
- **Cross-encoder reranker.** keep · effort low, impact medium · Built · `zm-api`
  - Now: bge-reranker-v2-m3 is Apache-2.0 [31]. TEI serves this model family [21] and llama.cpp accepts the same `/rerank` request shape [32]. June's gain (Recall@5 0.816 with reranking) is real, but was measured on financial documents, not camera events [33].
  - For us: built, on by default once search is on, falls back to fused order if the server fails (`mod.rs`, 4641909). Name this model in the docs and measure it.
  - Changed since June: built.
- **Hybrid retrieval with reciprocal rank fusion.** keep · effort low, impact medium · Built · `zm-api`
  - Now: vector plus full-text, fused with k=60.
  - For us: `fusion.rs` and `mariadb.rs`. The lexical side is MariaDB FULLTEXT natural-language mode, not BM25 as June wrote. Test plate fragments and short words.
  - Changed since June: built.
- **Counting, time words and grounded answers.** adopt now · effort medium, impact high · Partly built · `zm-api`
  - Now: endpoints are `GET /api/v3/search` (query, monitor, from, to, class, k up to 50) and `GET /api/v3/events/{id}/similar`, both bounded by the user's monitor permissions.
  - For us: there is no query router. A keyword test ("how many", "number of") triggers a SQL count that uses the request's filters and ignores the words, so "how many cars" counts every indexed event unless `class=car` is sent. Nothing turns "yesterday" into a time range. The prompt asks for cited event ids but nothing checks them. Build these as tools in the assistant.
  - Changed since June: June called this design near state of the art. Only part of it exists.
- **Index lifecycle.** adopt now · effort medium, impact high · Partly built · `zm-api`
  - Now: an event is indexed when a description arrives from zm-next (`ingest.rs`).
  - For us: `rebuild()` only creates the table, so older events are never indexed. Add backfill. Rows for deleted events are now left out of results and removed every hour (fcee748). Events without a description, including all zmc events, are not searchable; image embeddings would fix that.
  - Changed since June: new finding.
- **Packaging and model servers.** adopt now · effort medium, impact high · Not built · `zm-api` packaging
  - Now: TEI is Apache-2.0 [23], llama.cpp MIT [18].
  - For us: defaults expect embed and rerank on port 8090 and a chat model on 8091 (`settings/base.toml`). Operators must run all three. llama.cpp can rerank in our format [32] but has no TEI `/embed` route, despite the config comment. Accept the OpenAI embeddings shape and ship one tested setup with units.
  - Changed since June: new finding.
- **Search screen.** adopt now · effort medium, impact high · Not built · `zm-web`, `zm-mobile`
  - Now: Frigate ships a search box, "find similar" and chat cards [1][2].
  - For us: zm-web has generated types for the endpoints and no page that calls them, checked at its first alpha (28 December). Add a query box, "more like this" on event cards and links from citations.
  - Changed since June: backend exists, screen does not.
- **Saved searches that notify (triggers).** pilot · effort medium, impact medium · Not built · `zm-api`
  - Now: Frigate triggers per camera on a thumbnail or description match, with a similarity threshold. It does not offer text-to-image triggers because scores are too inconsistent [1].
  - For us: follow image embeddings. Start with image-to-image triggers.
  - Changed since June: Frigate's limits are now documented.
- **Attribute search on object crops.** pilot · effort medium, impact high · Not built · `zm-next` crops, `zm-api` index
  - Now: a general model on per-object crops is the cheap first step; Frigate embeds tracked-object thumbnails [1].
  - For us: the index holds one text row per event. Add one row per track crop. zm-next's optional ReID embedding (68b871b) is not stored by zm-api.
  - Changed since June: nothing built.

**References**

1. Frigate semantic search, https://docs.frigate.video/configuration/semantic_search
2. Frigate 0.18.0 release notes, https://github.com/blakeblackshear/frigate/releases/tag/v0.18.0
3. EmbeddingGemma 2 model card, https://huggingface.co/google/embeddinggemma-2
4. jina-clip-v2 model card, https://huggingface.co/jinaai/jina-clip-v2
5. MariaDB vector overview, https://mariadb.com/docs/server/reference/sql-structure/vectors/vector-overview
6. MariaDB releases, https://mariadb.org/mariadb/all-releases/
7. MariaDB 12.3 vector search blog, https://mariadb.com/resources/blog/mariadb-12-3-faster-vector-search-with-matryoshka-optimization/ (seen as a search summary, checked 2026-12-30)
8. MariaDB.org on filtered vector search, https://mariadb.org/bagisto-mariadb-vector-semantic-search/
9. Debian package versions, https://api.ftp-master.debian.org/madison?package=mariadb-server&text=on
10. Ubuntu package versions, https://ubuntu-archive-team.ubuntu.com/madison.cgi?package=mariadb-server&text=on
11. Fedora package data, https://mdapi.fedoraproject.org/f44/pkg/mariadb
12. openSUSE Leap 16.0 repository, https://download.opensuse.org/distribution/leap/16.0/repo/oss/x86_64/
13. CentOS Stream packages, https://mirror.stream.centos.org/10-stream/AppStream/x86_64/os/Packages/
14. MySQL 9.7 vector functions, https://dev.mysql.com/doc/refman/9.7/en/vector-functions.html
15. sqlite-vec releases, https://github.com/asg017/sqlite-vec/releases
16. sqlite-vector, https://github.com/sqliteai/sqlite-vector
17. EmbeddingGemma 2 technical report, https://arxiv.org/abs/2610.37364
18. llama.cpp EmbeddingGemma 2 support, https://github.com/ggml-org/llama.cpp/pull/30054
19. Frigate GenAI configuration, https://docs.frigate.video/configuration/genai/genai_config
20. SigLIP 2 model card, https://huggingface.co/google/siglip2-base-patch16-224
21. Text Embeddings Inference readme, https://github.com/huggingface/text-embeddings-inference
22. Qwen3-Embedding-0.6B, https://huggingface.co/Qwen/Qwen3-Embedding-0.6B
23. TEI releases, https://github.com/huggingface/text-embeddings-inference/releases
24. Gemma terms of use, https://gemma.ai/resources/terms/
25. jina-embeddings-v5-omni-small, https://huggingface.co/jinaai/jina-embeddings-v5-omni-small
26. jina-reranker-v3, https://huggingface.co/jinaai/jina-reranker-v3
27. jina-embeddings-v4, https://huggingface.co/jinaai/jina-embeddings-v4
28. MobileCLIP2 licence, https://huggingface.co/apple/MobileCLIP2-S2/raw/main/LICENSE
29. Qwen3-VL-Embedding-2B, https://huggingface.co/Qwen/Qwen3-VL-Embedding-2B
30. jina-clip-v1, https://huggingface.co/jinaai/jina-clip-v1
31. bge-reranker-v2-m3, https://huggingface.co/BAAI/bge-reranker-v2-m3
32. llama.cpp server readme, https://github.com/ggml-org/llama.cpp/blob/master/tools/server/README.md
33. From BM25 to Corrective RAG, https://arxiv.org/abs/2604.01733

## Assistants, MCP and agents

June did not cover this. By December most of the video products we checked offer an assistant, an MCP server, or both. Frigate 0.18 has a built-in chat agent [1]. Home Assistant, Agent DVR, Genetec, Verkada and Rhombus ship first-party MCP [2][3][4][5][6]. In our own family, zmNinjaNg has a client-side assistant that can use an Ollama server or an on-device model [7].

The protocol also changed. The 2026-07-28 MCP specification made the core stateless, moved tasks to an extension and deprecated several features [8][9]. The Rust SDK, rmcp, supports it since 3.0 and is at 3.17.1 [10].

We have a plan (`zm-api/docs/ASSISTANT_MCP_PLAN.md`, 73e1a94, 2026-09-13) and none of it is built: no tool registry, no chat endpoint, no `/mcp`. The only related code is the single-turn chat client used by search (`src/service/search/provider.rs`).

**Findings**

- **One tool registry and a server-side chat loop.** adopt now · effort high, impact high · Not built · `zm-api`
  - Now: Frigate's chat has tools to search objects, find similar ones, read live context, change camera settings, start and stop a model watching a camera, and recap activity [1][11]. Changing settings needs the admin role; we saw no per-action approval step in its chat code [12].
  - For us: the plan's read-only tools on service functions, with the caller's permissions, are still the right shape. Add `count_events` with real time and object arguments, which search lacks today. Build tools first, then the loop.
  - Changed since June: new topic.
- **MCP server on the same tools.** adopt now · effort medium, impact high · Not built · `zm-api`
  - Now: specification 2026-07-28; rmcp 3.x serves it and older clients, with a fresh handler per request [8][10]. rmcp 3.0 needs Rust 1.88 [10].
  - For us: build against rmcp 3, read-only, after the registry. This is the cheapest way to reach Claude, IDEs and Home Assistant users.
  - Changed since June: new topic.
- **Parts of the plan that are now out of date.** adopt now (revise the plan) · effort low, impact medium · Not built · `zm-api` docs
  - Now and for us:
    - "Each MCP session resolves claims and scope": protocol sessions and the `initialize` handshake are gone. Resolve on every request, and implement `server/discover` [9].
    - Results need `resultType`. List results need `ttlMs` and `cacheScope`; use `private` because our tool list depends on the user [9].
    - "The HMAC approval flow doesn't apply to MCP": a server can now answer a call with `input_required` and have the client retry with the user's reply [9]. A signed, expiring `requestState` can carry our token. It still trusts the client to ask the user.
    - A dropped response stream now cancels the request and cannot be resumed, so a retried write must be safe [9].
    - "Bearer zm-api JWT": authorisation is optional, but an HTTP server that follows the specification must publish protected resource metadata and accept only tokens issued for it [13]. The plan has neither. Dynamic client registration is deprecated in favour of client ID metadata documents [9].
    - "Needs a spike to confirm the rmcp API": rmcp 3 exists [10].
    - Do not use Roots, Sampling or Logging; they are deprecated [9].
  - Changed since June: the plan was written after the July revision but does not reflect it.
- **Approval and limits for actions.** adopt now · effort medium, impact high · Not built · `zm-api`
  - Now: the MCP specification says there should always be a human able to deny a tool call; clients must treat tool annotations as untrusted unless the server is trusted, and servers must validate inputs, control access, rate limit and sanitise outputs [14]. Genetec lets administrators choose view-only or actions and requires user approval for consequential actions [4]. Home Assistant added a read-only option to its MCP server in 2026.11 [15]. Agent DVR splits view, control and rules permissions on its cloud endpoint [3].
  - For us: keep the plan's defaults: read-only, writes off, admin only, per-call approval in chat. Do not count `readOnlyHint` as a control.
  - Changed since June: new topic.
- **Prompt injection through what cameras see.** adopt now · effort medium, impact high · Not built · `zm-api`, `zm-next`
  - Now: text on signs or objects can steer a vision-language model. One paper reports up to 98% attack success across 10 models (authors' figure) [16]. OWASP ranks prompt injection first and advises least privilege, human approval and labelling of untrusted content, and says no method is foolproof [17]. The UK NCSC advises deterministic limits on what the system can do, and dropping the model's privileges to those of whoever supplied the content [18]. Meta's "rule of two" says one session should not combine untrusted input, private data and the power to change state or send data out without approval [19].
  - For us: treat descriptions, plate and OCR text, event notes, names and images as data from a stranger. An assistant that reads footage already has untrusted input and private data, so any write or outbound call needs approval. Keep checks in code. Add a test with an instruction written on a sign.
  - Changed since June: new topic.
- **What other products ship.** watch · effort low, impact medium · Not built · market
  - Now:

    | Product | What | Who ships it | Where it runs |
    |---|---|---|---|
    | Frigate 0.18 | Chat agent [1]; MCP servers from others [20] | First-party chat, community MCP | On site, cloud models optional [21] |
    | Home Assistant | MCP server with OAuth [2] | First-party | On site |
    | Agent DVR 8.0.3+ | MCP, viewing and control [3] | First-party | On site and vendor cloud |
    | Genetec Security Center | MCP connector, November 2026 [4] | First-party | Deployment type unconfirmed |
    | Verkada | MCP "Catalyst", private beta [5] | First-party | Cloud |
    | Rhombus | MCP server [6] | First-party | Cloud |
    | Scrypted | LLM plugin [22]; MCP plugin [23] | First-party LLM, community MCP | On site |
    | UniFi Protect | MCP servers from others [24] | Community only, no official one found | On site |
    | Nx Witness | MCP server from others [25] | Community only, no official one found | On site |
    | Eagle Eye, Milestone | No official MCP found (unconfirmed) | | |

  - For us: local, permission-checked and read-only by default is a reasonable position. Frigate is the closest comparison.
  - Changed since June: new topic.
- **Assistant in zmNinjaNg.** keep · effort low, impact medium · Built (in zmNinjaNg) · `zmNinjaNg`
  - Now: the README suggests `qwen3:8b` on Ollama or Qwen3 4B on device, and says phone built-in models scored lower in its evaluations [7].
  - For us: reuse its grounding checks and evaluation cases, as the plan says. The client can keep its own loop or call our MCP server.
  - Changed since June: new topic.

**References**

1. Frigate 0.18.0 release notes, https://github.com/blakeblackshear/frigate/releases/tag/v0.18.0
2. Home Assistant MCP server, https://www.home-assistant.io/integrations/mcp_server/
3. Agent DVR AI assistants, https://www.ispyconnect.com/docs/agent/ai-assistants
4. Genetec MCP connector, trade press, https://www.securityinfowatch.com/ai/news/55422129/genetec-genetec-introduces-security-center-mcp-connector-for-ai-assisted-security-workflows
5. Verkada open platform updates, September 2026, https://www.verkada.com/blog/open-platform-updates-september-2026/
6. Rhombus llms.txt, https://rhombus.com/llms.txt
7. zmNinjaNg, https://github.com/ZoneMinder/zmNinjaNg
8. MCP 2026-07-28 announcement, https://blog.modelcontextprotocol.io/posts/2026-07-28/
9. MCP 2026-07-28 changelog, https://modelcontextprotocol.io/specification/2026-07-28/changelog
10. MCP Rust SDK releases, https://github.com/modelcontextprotocol/rust-sdk/releases
11. Frigate tool definitions at v0.18.4, https://github.com/blakeblackshear/frigate/blob/v0.18.4/frigate/genai/prompts.py
12. Frigate chat API at v0.18.4, https://github.com/blakeblackshear/frigate/blob/v0.18.4/frigate/api/chat.py
13. MCP authorisation, https://modelcontextprotocol.io/specification/2026-07-28/basic/authorization
14. MCP tools, https://modelcontextprotocol.io/specification/2026-07-28/server/tools
15. Home Assistant 2026.11 release notes, https://www.home-assistant.io/blog/2026/11/04/release-202611/
16. Physical prompt injection attacks on large vision-language models, https://arxiv.org/abs/2601.17383
17. OWASP LLM01:2025 prompt injection, https://genai.owasp.org/llmrisk/llm01-prompt-injection/
18. NCSC, Prompt injection is not SQL injection, https://www.ncsc.gov.uk/blog-post/prompt-injection-is-not-sql-injection
19. Meta, Agents rule of two, https://ai.meta.com/blog/practical-ai-agent-security/
20. frigate-mcp (community), https://github.com/jakekeeys/frigate-mcp
21. Frigate GenAI configuration, https://docs.frigate.video/configuration/genai/genai_config
22. Scrypted LLM plugin, https://github.com/scryptedapp/llm
23. Scrypted MCP plugin (community), https://github.com/sv-tools/scrypted-mcp-plugin
24. unifi-mcp (community), https://github.com/sirkirby/unifi-mcp
25. nx-witness-mcp (community), https://github.com/TWG-Security/nx-witness-mcp

## Competing products

The bar moved from detection to using it. Frigate 0.18, Scrypted, UniFi and Genetec now search footage in plain language or summarise events, Milestone has announced the same, and Frigate and Genetec let an AI assistant work with the system.[1][9][16][20][23] Genetec ships an MCP connector at no extra cost, and Home Assistant has a built-in MCP server.[21][14]

zm-next now has detection, tracking, faces, plates, audio events, scene descriptions, event review and masking of detected objects. In December zm-web gained an engine switch per monitor, detector settings, worker status and live detection boxes over the picture (91aa358), all in its first alpha of 28 December. It still has no screen for search, summaries, plates, faces, speed or synopsis. That is the main gap, more than model quality. MCP is a plan only (`zm-api/docs/ASSISTANT_MCP_PLAN.md`). Classic ZoneMinder has no detector of its own; it tags events with what the camera reports over ONVIF. ZoneMinder pull request 7732, open and still being worked on, would add detection to `zmc` with a plug-in backend.

ONVIF ends support for Profile S on 31 March 2027. Deployed systems keep working.[26]

| Feature | Classic ZoneMinder (1.39, soon 1.40) | zm-api + zm-next + zm-web (today, pre-release) | Frigate 0.18 | Scrypted NVR | UniFi Protect | Milestone XProtect | Genetec Security Center |
|---|---|---|---|---|---|---|---|
| ONVIF | Discovery, PTZ, events | Discovery, PTZ, events | PTZ only, no event input | Yes (plugin) | Third-party cameras | All editions | unconfirmed |
| Object detection | Camera's own, or external scripts; PR 7732 open | Yes, with settings and live boxes (alpha) | Yes | Yes | Camera or AI Port | BriefCam, add-ons | Yes (SaaS) |
| Plate reading | Camera's own tags only | In engine; no screen | Yes | Yes | AI hardware | Licensed add-on, BriefCam | AutoVu |
| Faces | Camera's own tags only | In engine; no screen | Yes | Yes | AI hardware | BriefCam (optional) | unconfirmed |
| Semantic search | No | API only, off by default | Yes, local | Yes | AI Key | BriefCam; XProtect due end 2026 | Yes (SaaS) |
| AI event summaries | No | In engine; no screen | Yes | Yes, local or cloud | AI Key (unconfirmed) | Video Summarization add-on | Yes (SaaS) |
| Assistant or MCP | No | Planned, not built | Built-in chat agent | unconfirmed | unconfirmed | unconfirmed | MCP connector |
| Audio | Loudness alarm, record, listen | Sound classes in engine; level meter and live audio visible | Sound classes, transcription | Two-way audio on some cameras | Speech to text (AI Key) | unconfirmed | unconfirmed |
| Privacy redaction | Privacy zones burned in | Zones in zm-web; object masking in engine; no export redaction | No (masks only tune detection) | unconfirmed | unconfirmed | Anonymization add-on, announced | Clearance automatic redaction |
| Multi-server | Yes | Yes (zm-api forwards to the owner) | No clustering documented | Cluster mode (shares processing) | unconfirmed | Federation (Expert, Corporate) | Federation |
| Failover | No | No | No (none documented) | unconfirmed | unconfirmed | Recording server: Expert, Corporate | Yes |
| SSO and audit log | Proxy auth; audit log of web actions | Neither | Proxy auth; no audit log documented | No SSO from cloud account; audit unconfirmed | unconfirmed | OIDC and audit log, all editions | SSO (SaaS Premium), audit trails |
| Signed evidence export | No | No (plain zip) | unconfirmed | unconfirmed | unconfirmed | Expert, Corporate | Yes |
| Mobile apps | zmNinjaNg on iOS, Android and desktop | Responsive web; zmNinjaNg not checked against zm-api v3 | Installable web app | iOS, Android, web | iOS, Android | Yes | Yes |
| Runs without cloud | Yes | Yes | Yes (models download once) | Local AI possible; licence check unconfirmed | Local recording | Yes; on-premises summarization unconfirmed | On-premises edition yes; SaaS no |
| Price | Free, GPL-2.0 | AGPL-3.0 or commercial | Free, MIT; Frigate+ $50 a year [36] | About $40 a year for 4 cameras (unconfirmed) | Hardware; AI Key $799, AI Port $199 | Quote; per device (no public list) | SaaS $149 or $199 per camera a year; on-premises by quote |

Sources for the table are the numbered references below. Our two columns come from reading the source of ZoneMinder master, zm-api, zm-web and zm-next as of 28 to 30 December 2026.

**Findings**

- **Frigate.** adopt now (its review, search and settings screens) · effort high, impact high · Partly built · `zm-web`, `zm-api`
  - Now: stable 0.18.4 (6 December 2026).[2] 0.18.0 (12 September) added full UI configuration, profiles, a tool-calling chat agent, motion search, export cases, debug replay and remote embeddings.[1] Face, plate, semantic search with local Jina models, review summaries and audio transcription are all in.[3][4] No roadmap is published.[5] The development branch adds Apple Neural Engine detection through the lighter runtime and DEEPX and Axelera support; 0.18 notes say 0.19 drops FFmpeg 5 and DeepStack.[1][6] Limits: no SSO of its own, no audit log or clustering in its docs, ONVIF used only for PTZ.[3][7] The project declined a proposal to gate detection on camera ONVIF events.[8] MIT.
  - For us: detection settings and live boxes are done in zm-web. zm-api has the search endpoints (`zm-api/src/handlers/search.rs`) with no screen over them. Build search and review next. Camera events, audit log, multi-server and failover are where we can differ.
  - Changed since June: 0.18 shipped.
- **Scrypted NVR.** watch · effort low, impact medium · Partly built · `zm-web`
  - Now: server v0.149.1 (7 December).[12] NVR features include AI search, AI summaries with push notifications, face and plate recognition.[9] Summaries use OpenAI, Anthropic, Gemini or a local model.[10] Cluster mode spreads detection and transcoding.[11] The NVR plugin source is not in the public repository, and licences vary by plugin.[12] Price comes from third parties only.[13]
  - For us: its provider choice (cloud key or local OpenAI-compatible server) is the pattern to copy.
  - Changed since June: June did not mention its AI search or summaries.
- **Viseron.** skip · effort low, impact low · Partly built · `zm-next`
  - Now: 3.7.0 (17 September), MIT. Added ONVIF (Profile S client) and local plate reading with FastALPR. No semantic search or summaries in its docs.[24]
  - For us: nothing to copy.
  - Changed since June: ONVIF and local LPR.
- **Blue Iris.** watch · effort low, impact low · Partly built · `zm-web`
  - Now: 6.1.5 (9 November). Windows only. AI detection is built in since 6.0.1. $99.95 for up to 128 cameras, $39.95 for one, maintenance from $44.95 a year. Its Android app is unpublished.[25] Face and plate support in the built-in AI is unconfirmed.
  - For us: its built-in AI removes the setup step that our external-server approach would need.
  - Changed since June: new to this survey.
- **UniFi Protect.** watch · effort low, impact medium · Partly built · `zm-web`
  - Now: the newest release page seen is 7.4.114; its date is unconfirmed.[18] Protect 7.0 (March) added local image-based search on the AI Key.[17] Plain-language search and speech to text run on the AI Key (1,000 to 1,800 events an hour, the vendor's own pages disagree).[15][16] An AI Port adds detection to third-party ONVIF cameras.[19]
  - For us: the lesson is one search box over every camera, with no setup.
  - Changed since June: new to this survey.
- **Home Assistant.** keep (integration) · effort medium, impact high · Partly built · `zm-api`
  - Now: 2026.12.4 (28 December). Built-in MCP server, ONVIF events such as line crossing, two-way audio preview for Ring cameras.[14] AI Task accepts camera images, with local models through Ollama.[27]
  - For us: our own integration (`SteveGilvarry/zm-homeassistant`) covers live cameras, recordings, motion, monitor controls and PTZ, and uses WebRTC where zm-api offers it. It does not need more until zm-api has plates, summaries and search results worth showing there.
  - Changed since June: new to this survey.
- **Nx Witness.** watch · effort low, impact medium · Partly built · `zm-api`
  - Now: 6.1.4 (9 December, from a search index of the release page).[28] Automatic failover between servers, LDAP and audit trail.[29] AI Manager is a paid per-channel add-on in Enterprise since April.[30] No natural-language search found. Price per channel is not public.
  - For us: its peer failover without a central server is the simplest model to study.
  - Changed since June: new to this survey.
- **Milestone XProtect and BriefCam.** watch · effort medium, impact medium · Partly built · `zm-api`, `zm-next`
  - Now: newest version found is 2026 R2 (R3 unconfirmed). AI Search due by end of 2026, on-premises through BriefCam; Video Summarization; face and plate anonymization announced.[20] New BriefCam engine and a Linux container App Platform were due late 2026; general availability is unconfirmed.[31] BriefCam has video synopsis, optional face recognition, plates and cross-camera search.[32] Editions: OIDC and audit log everywhere; signing, recording failover and federation need Expert or Corporate.[22] Free Essential+: search results from Milestone's own comparison and licensing pages say it was discontinued at 2025 R2, but neither page showed that sentence when fetched today, so treat as unconfirmed.[33]
  - For us: our synopsis (`zm-next/plugins/review_export`, `zm-api/src/service/synopsis/`) has the same idea as BriefCam's but no screen.
  - Changed since June: AI Search and summarization announced in March.
- **Genetec Security Center.** adopt now (MCP permission model) · effort medium, impact high · Not built · `zm-api`
  - Now: 5.14 line. MCP connector (18 November) is free; administrators choose whether an assistant may only read or also act, and users approve consequential actions.[21] SaaS has natural-language search and clip summaries.[23] Signed, watermarked export, audit trails and failover.[34] Clearance redacts automatically.[35]
  - For us: our MCP plan already has read-only defaults and approval. Build the read-only part first.
  - Changed since June: new to this survey.
- **Audit log, SSO and signed export.** adopt now · effort medium, impact high · Not built (SSO, signing), Partly built (audit log) · `zm-api`, `zm-web`
  - Now: Milestone and Genetec have all three in at least some tiers; Frigate documents neither SSO nor an audit log.[3][22][34]
  - For us: classic writes `AuditAction` entries (`web/includes/logger.php`). zm-api has roles and monitor permissions but no equivalent. Its `event-audit` report checks media gaps, not user actions.
  - Changed since June: new to this survey.
- **ONVIF Profile T and M.** adopt now (Profile T) · effort medium, impact medium · Partly built · `zm-api`, classic
  - Now: Profile S conformance claims end 31 March 2027.[26]
  - For us: zm-api finds a camera's Media2 service but uses it only when the older Media service is missing (`zm-api/src/onvif/device.rs`), and its `docs/ONVIF_TASKS.md` still lists Media2 as unbuilt. Classic uses mostly the older service too. Move both to Media2.
  - Changed since June: new to this survey.

**References**

1. Frigate 0.18.0 release notes, https://github.com/blakeblackshear/frigate/releases/tag/v0.18.0
2. Frigate releases, https://github.com/blakeblackshear/frigate/releases
3. Frigate authentication, https://docs.frigate.video/configuration/authentication
4. Frigate semantic search, https://docs.frigate.video/configuration/semantic_search/ ; 0.17.0 notes, https://github.com/blakeblackshear/frigate/releases/tag/v0.17.0
5. Frigate roadmap discussion, https://github.com/blakeblackshear/frigate/discussions/24053
6. Frigate detectors, development branch, https://github.com/blakeblackshear/frigate/blob/dev/docs/docs/configuration/object_detectors.md
7. Frigate camera configuration, https://docs.frigate.video/configuration/cameras ; masks, https://docs.frigate.video/configuration/masks/ ; installable app, https://docs.frigate.video/configuration/pwa
8. Frigate camera analytics RFC, https://github.com/blakeblackshear/frigate/discussions/25255
9. Scrypted NVR features, https://docs.scrypted.app/scrypted-nvr/features.html
10. Scrypted AI summaries, https://docs.scrypted.app/scrypted-nvr/ai-summaries.html
11. Scrypted cluster mode, https://docs.scrypted.app/maintenance/cluster.html ; access, https://docs.scrypted.app/maintenance/access.html
12. Scrypted repository and releases, https://github.com/koush/scrypted
13. Scrypted pricing, third party only, https://smarthomefieldguide.com/blog/scrypted-review-2026/ (checked 2026-12-30, search result, unconfirmed)
14. Home Assistant 2026.12, https://www.home-assistant.io/blog/2026/12/02/release-202612/
15. UniFi AI enhancements, https://ui.com/physical-security/special-devices/ai-enhancements
16. UniFi AI Key store page, https://store.ui.com/us/en/products/ai-key
17. UniFi Protect 7.0, https://blog.ui.com/article/introducing-protect-7-0
18. UniFi Protect 7.4.114, https://community.ui.com/releases/UniFi-Protect-Application-7-4-114/1ddcd89e-4ac4-4de9-a224-574532cad2ab (title only, checked 2026-12-30)
19. UniFi AI Port, https://store.ui.com/us/en/products/up-ai-port ; https://ui.com/physical-security
20. Milestone AI announcement, 19 March 2026, https://www.milestonesys.com/press-releases/ai-built-for-security-operations
21. Genetec MCP connector, https://www.genetec.com/press-center/press-releases/2026/11/genetec-introduces-security-center-mcp-connector-to-accelerate-physical-security-operations-in-large-scale-deployments
22. XProtect comparison chart, https://content.milestonesys.com/asset/462cc41e-6d0f-4bb4-8b4e-eb1f0030c2cf/XProtect-VMS-Comparison-Chart.pdf
23. Genetec investigation features, https://www.genetec.com/press-center/press-releases/2026/02/genetec-advances-investigation-speed-and-efficiency-with-built-for-enterprise-capabilities-in-security-center-saas ; pricing, https://www.genetec.com/products/unified-security/security-center-saas/saas-pricing
24. Viseron 3.7.0 and components, https://github.com/roflcoopter/viseron/releases/tag/v3.7.0 ; https://viseron.netlify.app/components-explorer
25. Blue Iris, https://blueirissoftware.com/
26. ONVIF Profile S deprecation, https://www.onvif.org/profiles/profile-s/profile-s-deprecation-qna/
27. Home Assistant AI Task, https://www.home-assistant.io/integrations/ai_task/
28. Nx Witness release notes, https://nxvms.com/download/other/releases (search index, page renders empty to fetchers, checked 2026-12-30)
29. Nx enterprise guide, https://www.networkoptix.com/blog-unlisted/blog/what-are-the-best-enterprise-video-management-systems (search result, checked 2026-12-30); https://www.networkoptix.com/nx-witness
30. Nx AI Manager, https://www.networkoptix.com/blog/nx-ai-manager-is-now-available-in-nx-witness-enterprise
31. Milestone open platform, 13 March 2026, https://www.milestonesys.com/company/news/press-releases/open-platform-ai-native-era/
32. BriefCam, https://www.milestonesys.com/products/briefcam
33. Milestone comparison and Essential+ licensing pages, https://www.milestonesys.com/products/software/xprotect-comparison/ ; https://doc.milestonesys.com/en-US/bundle/doc1040_2025r1/page/content/standard_features/sf_mc/sf_licensing/mc_free.htm
34. Genetec evidence and data protection, https://www.genetec.com/products/unified-security/omnicast/evidence-management ; https://www.genetec.com/products/unified-security/omnicast/data-protection
35. Genetec Clearance, https://www.genetec.com/products/operations/clearance
36. Frigate+, https://frigate.video/plus

## Live streaming and transport

Live view now belongs to zm-api. zm-next removed `output_webrtc`, `output_mse` and the Node signalling bridge on 13 September (`5c714e2`). June's advice to add WHEP and H.265 inside zm-next is void. zm-api has HLS, WebRTC over a WebSocket, WHEP (`d668d2c`, merged 24 October) and an RTSP server (`09ba9c1`). It takes video from zmc or a zm-next worker over one socket.

H.265 over WebRTC is usable in Chrome and Safari where the device has hardware for it, but not in Firefox.[1][2][3] zm-api answers WHEP with `406` when the browser cannot take the camera's codec. Our main gaps are two-way audio, working low latency HLS, and browser testing of H.265.

WHEP is still not an RFC. It is draft 05, under area director review.[4] RFC 9725 is WHIP, the publishing protocol.[5] zm-api's comments call WHEP "RFC 9725" (`src/handlers/whep.rs`, `src/streaming/live/whep.rs`), which needs correcting.

**Findings**

- **WHEP playback.** keep · effort low, impact medium · Built · `zm-api`
  - Now: draft-ietf-wish-whep-05, proposed standard, revision requested by the area director.[4] go2rtc supports it.[6]
  - For us: `POST /api/v3/live/{id}/webrtc/whep` with trickle and delete (`src/routes/live.rs`). zm-web still uses the WebSocket path (`src/streaming/webrtcManager.ts`), so WHEP serves outside players. Fix the RFC number.
  - Changed since June: built in zm-api, not zm-next.
- **H.264 and H.265 over WebRTC.** keep · effort low, impact high · Partly built · `zm-api`, `zm-web`
  - Now: Chrome 136 added HEVC, hardware only, with no software fallback.[1][7] Safari 18 added the HEVC RTP payload.[2] MDN lists no other browser; Mozilla's request is still open.[3][8] Edge support is unconfirmed. The IETF HEVC WebRTC profile is draft 10.[9]
  - For us: zm-api packetizes both and offers no video transcode (`src/streaming/live/webrtc.rs`). `docs/HEVC_WEBRTC_TASKS.md` records no browser verification. Test Chrome and Safari, and check that zm-web falls back cleanly on Firefox.
  - Changed since June: the server side exists.
- **HLS.** keep · effort low, impact medium · Built · `zm-api`
  - Now: fragmented MP4 with `avc1` or `hvc1` video and AAC audio, 2 s segments by default. zm-web falls back to it from WebRTC.
  - For us: G.711 audio is not muxed into HLS (`src/streaming/hls/segmenter.rs`).
  - Changed since June: nothing.
- **Low latency HLS.** watch · effort medium, impact low · Partly built · `zm-api`
  - Now: WebRTC already covers the low latency case.
  - For us: the playlist code and blocking reload exist, but the segmenter never produces parts (`parts: vec![]` in `hls/session.rs`) and the option is off by default. Finish it for iOS if needed, otherwise remove it.
  - Changed since June: nothing.
- **Live audio.** keep · effort low, impact medium · Built · `zm-api`
  - Now: WebRTC browsers take Opus and G.711.
  - For us: G.711 passes through and AAC is transcoded to Opus per viewer (`src/streaming/live/audio.rs`). The RTSP server sends video only (`src/streaming/rtsp/sdp.rs`); add audio.
  - Changed since June: built.
- **Two-way audio.** adopt now · effort high, impact high · Not built · `zm-next`, `zm-api`, `zm-web`
  - Now: go2rtc does it for ONVIF Profile T RTSP and many vendor protocols, and 1.10 added WebRTC renegotiation for it.[6][10] Home Assistant and Scrypted offer it on some cameras.[11][12]
  - For us: zm-next has only the socket message and a logging handler (`core/src/WorkerLink.cpp`, `docs/Two_Way_Audio.md`). zm-api and WHEP are send only. Pilot with go2rtc beside zm-api before writing a backchannel.
  - Changed since June: not covered in June.
- **go2rtc.** watch · effort low, impact medium · Not built (optional sidecar) · classic, `zm-api`
  - Now: 1.11.0 (16 December), MIT, active. New: built-in AAC-LC and G.722 transcoding, FFmpeg over NUT pipes, a slim image, more two-way audio work.[13] The project had a long quiet spell in 2026 before this.[14]
  - For us: classic ZoneMinder already plays through it (`Go2RTCEnabled`). zm-api no longer needs it for WHEP or restreaming. Keep it for odd cameras and two-way audio.
  - Changed since June: releases resumed in October after a pause.
- **RTSP restreaming.** keep · effort low, impact medium · Built · `zm-api`
  - Now: players such as VLC and Home Assistant take a URL.
  - For us: signed links, off by default (`src/streaming/rtsp/`).
  - Changed since June: built.
- **AV1.** watch · effort high, impact low · Not built · `zm-api`
  - Now: Chrome and Firefox 136 and later take AV1 over WebRTC.[3] Safari decodes it only on hardware that supports it.[15]
  - For us: zm-api does not transcode, so AV1 matters only when cameras send it.
  - Changed since June: nothing important.
- **Media over QUIC.** watch · effort high, impact low · Not built · `zm-api`
  - Now: draft-ietf-moq-transport-23, not an RFC.[16] Cloudflare's relay is a free beta and recommends draft 18.[17] Safari 26.4 added WebTransport.[18]
  - For us: nothing to build. A LAN recorder gains little over WebRTC.
  - Changed since June: June cited a 2024 draft.
- **zm-next WebRTC and MSE outputs.** skip · effort low, impact low · Removed · `zm-next`
  - Now: removed in `5c714e2`.
  - For us: keep streaming in one place. SVC layering is dropped with it.
  - Changed since June: removed.

**References**

1. Chrome 136 beta, https://developer.chrome.com/blog/chrome-136-beta
2. Safari 18 release notes, https://developer.apple.com/documentation/safari-release-notes/safari-18-release-notes
3. MDN WebRTC codecs, https://developer.mozilla.org/en-US/docs/Web/Media/Guides/Formats/WebRTC_codecs
4. WHEP draft, https://datatracker.ietf.org/doc/draft-ietf-wish-whep/
5. RFC 9725, https://www.rfc-editor.org/rfc/rfc9725.txt
6. go2rtc README, https://github.com/AlexxIT/go2rtc
7. Intent to ship H.265 in WebRTC, https://groups.google.com/a/chromium.org/g/blink-dev/c/3h8lL8a377c
8. Mozilla bug 2001016, https://bugzilla.mozilla.org/show_bug.cgi?id=2001016
9. HEVC profile for WebRTC, https://datatracker.ietf.org/doc/draft-ietf-avtcore-hevc-webrtc/
10. go2rtc 1.10.0, https://github.com/AlexxIT/go2rtc/releases/tag/v1.10.0
11. Home Assistant 2026.12, https://www.home-assistant.io/blog/2026/12/02/release-202612/
12. Scrypted camera report card, https://docs.scrypted.app/buyers-guide/report-card.html (search result, checked 2026-12-30)
13. go2rtc 1.11.0, https://github.com/AlexxIT/go2rtc/releases/tag/v1.11.0
14. go2rtc 1.11.0 blog, https://go2rtc.org/blog/2026/12/v1.11.0
15. Can I use AV1 data, https://github.com/Fyrd/caniuse/blob/main/features-json/av1.json
16. MoQ Transport draft, https://datatracker.ietf.org/doc/draft-ietf-moq-transport/
17. Cloudflare MoQ, https://developers.cloudflare.com/moq/
18. Safari 26.4 release notes, https://developer.apple.com/documentation/safari-release-notes/safari-26_4-release-notes
