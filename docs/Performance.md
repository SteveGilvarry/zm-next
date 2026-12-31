# Performance measurements

Every number here was measured, with the date, commit, hardware and where the method lives. Numbers
before 2026-06-27 predate the capture packet-leak fix (committed as `b1c635a`), and everything before
2026-09-13 predates the `decode_ffmpeg` hardware-frame fix (`4cbae2f`); treat those as indicative
and re-run before quoting them.

**Not measured yet:** a CPU-only Linux box (one GPU box with the GPU unused is under
"Detection without a GPU"), live view in a browser (WebRTC), and motion event
quality between classic ZoneMinder and zm-next. See "Wanted" at the end.

Hardware used below:

| Name | Hardware |
|---|---|
| CUDA box (warlock) | Ubuntu 24.04, AMD Ryzen 7 9700X (8 cores, 16 threads), 62 GB, NVIDIA RTX 5070 Ti 16 GB (192.168.0.61) |
| M4 Pro | Apple MacBook Pro, M4 Pro, macOS |
| zmdev | Ubuntu 24.04 VM, 4 vCPU, 15 GB, no GPU (192.168.0.45) |

## Detection

### Shared batched engine vs one inference session per camera

2026-06-20, `26feeae`, CUDA box. Method: `bench/bench_engine.cpp` (`--per-thread` models the
per-camera session), `bench/bench_engine_resources.py` samples CPU/GPU/VRAM/RAM.

| Cameras | Per-camera sessions | Shared engine |
|---|---|---|
| 8 | CPU 241%, VRAM 1,827 MB, RAM 1,601 MB | CPU ~30%, RAM ~1.1 GB (flat) |
| 1 → 8 | CPU 64% → 241%, VRAM 432 → 1,827 MB | flat |

Throughput is the same (~1,250 inferences/s at 8 cameras). Per-camera sessions only win at 1–2
cameras, where the batch linger adds latency. These are threads in one process sharing a CUDA
context; separate worker processes per camera widen the gap.

### Detector models

2026-12-30, `d375e03`, CUDA box. `tools/fetch_detectors.sh` makes every model below except YOLO26n.
Every run used one picture at a time and the plugins' own preprocessing, which pads the picture to a
square. Method: `bench/detect_bench.cpp` with `score_coco.py` and `score_agreement.py`.

**Use D-FINE S on a GPU with `conf_threshold` 0.5, and YOLOX S on a CPU.** Both have Apache-2.0
code and weights and trained on COCO only (D-FINE's backbone started from ImageNet weights). Pick
D-FINE N when the CPU can't keep up with YOLOX S.

COCO val2017, all 5000 pictures. AP is COCO's own average over IoU 0.50 to 0.95. In brackets, the AP
when the picture is stretched to the square, as D-FINE and RF-DETR were trained.

| Model | Licence | AP | Small | Medium | Large | People | Cars |
|---|---|---|---|---|---|---|---|
| YOLO26n | AGPL-3.0 | 40.3 (38.3) | 19.8 | 44.2 | 58.3 | 52.9 | 37.3 |
| D-FINE N | Apache-2.0 | 40.8 (42.8) | 20.1 | 44.8 | 61.5 | 50.9 | 35.3 |
| D-FINE S | Apache-2.0 | 46.8 (48.5) | 27.0 | 50.4 | 65.7 | 57.8 | 44.5 |
| RF-DETR Nano | Apache-2.0 | 44.4 (48.0) | 18.9 | 49.0 | 69.9 | 52.2 | 36.6 |
| RF-DETR Small | Apache-2.0 | 50.1 (52.8) | 26.7 | 55.6 | 72.2 | 58.6 | 45.3 |
| YOLOX Tiny | Apache-2.0 | 32.8 (32.5) | 13.8 | 35.9 | 49.5 | 45.7 | 29.6 |
| YOLOX S | Apache-2.0 | 40.4 (38.1) | 22.9 | 44.9 | 54.0 | 54.0 | 40.9 |

The better column for each model is within 0.5 of the AP its authors publish, so the decoding,
colours and class numbers are right.

Speed is the median time for one picture. CPU memory is the process's peak. The CPU columns use ONNX
Runtime alone. `zm-infer` is the round trip for one client, with the picture going through shared
memory. Other jobs were using about half the machine, so expect better on a quiet one.

| Model | Input | CPU, 1 thread | CPU, 4 threads | CPU memory | `zm-infer`, CUDA | GPU memory |
|---|---|---|---|---|---|---|
| YOLO26n | 640 | 29 ms | 17 ms | 113 MB | 3.4 ms | 364 MB |
| D-FINE N | 640 | 56 ms | 26 ms | 126 MB | 4.2 ms | 364 MB |
| D-FINE S | 640 | 185 ms | 61 ms | 202 MB | 5.0 ms | 444 MB |
| RF-DETR Nano | 384 | 166 ms | 49 ms | 223 MB | 3.4 ms | 466 MB |
| RF-DETR Small | 512 | 292 ms | 93 ms | 300 MB | 5.5 ms | 562 MB |
| YOLOX Tiny | 416 | 28 ms | 11 ms | 92 MB | 2.5 ms | 322 MB |
| YOLOX S | 640 | 102 ms | 31 ms | 161 MB | 3.5 ms | 410 MB |

`zm-infer` itself takes 0.9 to 1.2 GB of host memory with any of them.

Camera clips: 1700 pictures, one every 3 seconds from 7 recordings. Nobody has labelled them, so an
object counts as real when three of four large models (YOLO26x, D-FINE X, RF-DETR L, YOLOX X) agree
on it. That gives 56 sightings of people and 1800 of vehicles. Precision is how much of what a model
reported was real, recall is how much of what was real it reported, both in percent.

| Model | AP50 people | AP50 vehicles | People at 0.25 | People at 0.5 | Vehicles at 0.25 | Vehicles at 0.5 |
|---|---|---|---|---|---|---|
| YOLO26n | 62.5 | 91.8 | 88 / 54 | 100 / 32 | 100 / 68 | 100 / 54 |
| D-FINE N | 52.5 | 93.3 | 4 / 82 | 36 / 54 | 42 / 95 | 99 / 77 |
| D-FINE S | 77.4 | 97.1 | 7 / 95 | 81 / 62 | 37 / 98 | 93 / 92 |
| RF-DETR Nano | 50.4 | 78.3 | 4 / 57 | 100 / 39 | 73 / 73 | 99 / 59 |
| RF-DETR Small | 69.6 | 86.7 | 15 / 82 | 100 / 46 | 61 / 86 | 97 / 69 |
| YOLOX Tiny | 33.8 | 66.3 | 17 / 39 | 100 / 29 | 76 / 58 | 100 / 50 |
| YOLOX S | 74.5 | 94.5 | 85 / 70 | 100 / 54 | 89 / 86 | 99 / 69 |

- **Confidence means something different in each family.** At the default `conf_threshold` of 0.25,
  D-FINE and RF-DETR report many things that aren't there. Use 0.5 for D-FINE and 0.4 for RF-DETR.
  YOLO26n and YOLOX S are fine at 0.25; YOLOX Tiny needs 0.5.
- Most of the wrong people are a few fixed objects seen again in each picture. D-FINE N takes one lamp
  post for a person in hundreds of pictures, with confidence up to 0.62.
- The people are few and the vehicles are mostly the same parked cars. Trust COCO for the ranking and
  the clips for the thresholds.
- RF-DETR Small is the most accurate, but its paper describes pretraining on Objects365, so it isn't
  trained on COCO alone. The Apache-2.0 licence covers Nano to Large only; XL and 2XL have another.
- Stretching the picture would gain D-FINE 2 points and RF-DETR 3 to 4. On the clips it takes RF-DETR
  Small from 69.6 to 87.3 for people, though two of the four reference models were stretched too. The
  plugins can't do it yet.

### Detection without a GPU

2026-12-30, `ef83e61`, CUDA box with the processor doing all of it. YOLOX S, 640x360 pictures. The
machine had other work on it, so compare the rows with each other and don't quote them alone. The
scripts that measured this are not in the repo.

**`motion_gate` with `background_seconds`.** The default for `min_changed_pixels` was 50 then; for what it is
now see [Who the motion gate sees](#who-the-motion-gate-sees). The table shows how many of the pictures with a moving
shape opened the gate, in percent. The shape is a rectangle that crosses a 640x360 picture at
25 pictures a second, 60 grey levels from the background.

| Shape, speed in pixels a second | 20 | 60 | 120 | 240 |
|---|---|---|---|---|
| 30x90, last picture only (0) | 0 | 0 | 40 | 100 |
| 30x90, `background_seconds` 2 | 100 | 100 | 100 | 100 |
| 20x60, last picture only (0) | 0 | 0 | 20 | 100 |
| 20x60, `background_seconds` 2 | 100 | 100 | 100 | 100 |
| 12x36, last picture only (0) | 0 | 0 | 0 | 41 |
| 12x36, `background_seconds` 2 | 41 | 41 | 41 | 66 |

On four recorded clips from a front gate, 10 minutes each at 10 pictures a second, the reference is
YOLOX S looking at every second picture. "Person" is the share of its pictures with a person that
the gate let through. "Other" is the share of pictures without a person that it let through, which
is what the setting costs.

| Clip | Person, 0 | Person, 2 | Other, 0 | Other, 2 |
|---|---|---|---|---|
| 1 | 78% | 91% | 29% | 35% |
| 2 | 98% | 100% | 85% | 93% |
| 3 | 91% | 95% | 59% | 73% |
| 4 | 49% | 56% | 54% | 70% |

One of the 17 visits was missed with 0 and none with 2. The gate itself takes 0.02 to 0.06 ms a
picture either way. On a camera where almost nothing moves, `probe_interval` 5 raised the worker
from 13% to 16% of one core. Most of the 13% is decoding the 2688x1520 stream.

**Threads and OpenVINO.** One detector with as many pictures as it can take, the middle of three runs.

| `threads` | `ep` cpu | `ep` openvino, `openvino_device` CPU |
|---|---|---|
| 1 | 8.5 pictures/s, 100% of a core | 10.1 pictures/s, 100% |
| 2 | 15.5 pictures/s, 200% | 17.9 pictures/s, 197% |
| 4 | 26.1 pictures/s, 400% | 32.5 pictures/s, 382% |
| not set | same as 1 | 48.9 pictures/s, 726% |

OpenVINO takes about 55 MB more memory for each worker. This is an AMD processor. Nobody has
measured an Intel one yet.

**Eight masked cameras on four cores.** Each camera records 1080p at 15 pictures a second through
`privacy_mask` and `encode_ffmpeg`, with a detector that is always busy on a second branch. A whole
recording has 448 pictures.

| Processor | Detector | Pictures recorded, each |
|---|---|---|
| 4 cores | as it was | 434 to 446 |
| 4 cores | `low_priority` | 446 to 448 |
| 2 cores, 4 threads | as it was | 412 to 448 |
| 2 cores, 4 threads | `max_fps` 1 | 442 to 448 |
| 2 cores, 4 threads | `low_priority` | 447 to 448 |
| 2 cores, 4 threads | `max_fps` 1 and `low_priority` | 448 |
| Docker, `--cpuset-cpus 4-7` | as it was | 294 to 428 |
| Docker, `--cpuset-cpus 4-7` | `low_priority` | 438 to 448 |
| Docker, `--cpus 4` on 16 threads | as it was | 250 to 356 |
| Docker, `--cpus 4` on 16 threads | `low_priority` | 255 to 392 |
| Docker, `--cpus 4` on 16 threads | `max_fps` 1 and `low_priority` | 242 to 336 |

`--cpus` (and systemd's `CPUQuota=`) is a quota that stops every thread once it is used up, so
priority can't save the recording. Give a container whole cores with `--cpuset-cpus` instead.

### False alarms and `confirm_looks`

2026-12-31, M4 Pro. Four public MEVA clips of 5 minutes
at 1080p (Kitware and IARPA, CC BY 4.0, https://mevadata.org). Two show nobody: `school.G336` at dawn, with
parked cars and traffic far away, and `hospital.G341` at night. Two are busy: `hospital.G341` (a bus
stop) and `bus.G340` (a car park). Every picture was fed in and none dropped. The scripts that measured this are
not in the repo.

- **D-FINE S** is `decode_detect` with `roi_motion`, `max_fps` 5 and `conf_threshold` 0.5.
- **YOLOX S** is 640x360 pictures through `motion_gate` (`background_seconds` 2, `probe_interval` 5) to
  `detect_onnx` with `max_fps` 5, `still_after` 30 and `conf_threshold` 0.25.

**The whole clips.** "False" is the number of events on the two clips without people. A new event starts
when nothing has counted for 10 s. "Missed" is how many of MEVA's annotated visits that 1 finds never count.
The delay is from the first time the detector sees something that moves on until it counts, at the bus
stop.

| `confirm_looks` | D-FINE S: false | missed | delay, middle / 9 of 10 / longest | YOLOX S: false | missed | delay, middle / 9 of 10 / longest |
|---|---|---|---|---|---|---|
| 1 | 4 | 0 of 55 | 0 | 4 | 0 of 56 | 0 |
| 2 | 1 | 0 | 0.2 s / 1.0 s / 3.8 s | 0 | 4 | 0.4 s / 1.2 s / 2.0 s |
| 3 | 0 | 0 | 0.4 s / 1.0 s / 3.8 s | 0 | 4 | 0.4 s / 1.2 s / 2.0 s |

YOLOX S saw three of the four missed visits in one picture each, at 0.27 to 0.34. The fourth is a car with
only its end in view at the edge of the picture.

Most false events were not one-off mistakes. The same parked car, 14 by 8 of the detector's pixels, was
found every few seconds for minutes. Counting looks alone still left 3 events at 3 looks, so an object
must move as well.

**A person doesn't have to move.** They also count once found in half of the looks for 3 s, which leaves 2 s of
the recording's 5 s `pre_roll_sec`. One man at the bus stop is found from 88.6 s on and hardly moves. He counts
at 91.6 s, and the recording starts before he was first seen. The rule brought back no event on the two
clips without people. At the bus stop, D-FINE S takes a dark window with an awning for a person, 34 times in the first
23 s and in five later spells. The first spell counts. In the later ones the window counts only while
somebody passes it: a place where someone counted without ever moving, and then wasn't there in more than
5 looks and for 10 s, has had its turn, until nothing was found there for 10 minutes. When nobody looked, because
nothing moved, the place has not had its turn. So somebody who works in one spot counts again each time they move, after at
most 3 s.

**Parked cars close together look like one car that jumps.** The detector finds now one of them, now a part of one, now two as
one, and each time the box is somewhere else. So where a vehicle was found in `confirm_looks` pictures without moving,
a vehicle counts only when it goes on the same way: two steps within 2 s, or a little further in each of three pictures, and
not to a place it was in before. This goes for everything but people, who count as before. It needs about 3 looks a second. With
fewer a car is gone before its second step, so the first jump still counts there. Three boxes that happen to lie in a
line can still pass for a car that drives by.

Measured with `hw` `cuda`, 5 looks a second and `confirm_looks` 3, on the clips and films of
[Who the motion gate sees](#who-the-motion-gate-sees), before / now:

| | D-FINE S | YOLOX S |
|---|---|---|
| False events, eight clips of 5 minutes without people | 2 / 1 | 4 / 4 |
| Visits recorded at the bus stop, of 36 | 36 / 36 | 36 / 36 |
| Visits recorded in the car park, of 21 | 21 / 21 | 21 / 21 |
| Vehicles recorded, of 22: clean, day, night, sub | 22 / 22 each | 22 / 22, 22 / 22, 21 / 21, 22 / 22 |
| Vehicles recorded, of 22: far | 21 / 20 | 21 / 21 |

The event that is gone was a truck reported now in one place and now in another, on the night clip with noise added. Of the 216
times that a film is recorded before and now, the vehicle counts later in 40, by 3.8 s at most, except for one car.

That car stands for 18 s and rolls in the last second. The old rule often counted it while it stood, because its box
jumped to a part of the car and back. Now it can count up to 15 s later. **In one film it is no longer recorded**: at half size
("far"), with D-FINE S. The detector never saw it roll there, and the jump that counted before came 9 s after the last look.

**One visit at a time.** The clips are too busy to show what happens on an empty street. So each annotated person or
vehicle was cut out along their boxes and laid over a picture of the empty scene, with 10 s of nothing
before. Many of the 168 films are short: of the 69 of people who hardly move, 55 last less than 3.5 s, and
no one can stand there for 3 s in those. "Recorded" counts the visits that start a recording.

| | Films | Detector saw | Recorded with 1 | with 2 | with 3 | Longest delay with 3 |
|---|---|---|---|---|---|---|
| D-FINE S, person who moves | 35 | 33 | 33 | 32 | 32 | 2.2 s |
| D-FINE S, person who hardly moves, 3.5 s or longer | 14 | 6 | 6 | 6 | 6 | 3.6 s |
| D-FINE S, vehicle that moves | 22 | 22 | 22 | 22 | 22 | 2.4 s |
| YOLOX S, person who moves | 35 | 22 | 22 | 21 | 21 | 4.4 s |
| YOLOX S, person who hardly moves, 3.5 s or longer | 14 | 6 | 6 | 6 | 6 | 3.0 s |
| YOLOX S, vehicle that moves | 22 | 22 | 20 | 18 | 19 | 3.4 s |

With 5 s of pre-roll the first sight was on every recording. Where the detector saw someone late, up to 0.8 s of the
start of the visit is missing, in 3 films, all with YOLOX S. D-FINE S lost one person it saw for the last 0.2 s only, and YOLOX S
one it saw in a single picture. The empty scenes gave no event.

These films were measured with `"motion": {"min_cells": 8}` for `decode_detect`, because the gate's default at the time
opened for 9 of the 35 people who move. It has changed since:
[Who the motion gate sees](#who-the-motion-gate-sees).

- **3 is a good value for both detectors.** It misses no more than 2, and 2 let one false event through.
  One event is little to go by.
- **The extra looks cost** 77 more inferences on the dawn clip (309 instead of 232) and 208 at the bus stop (1310
  instead of 1102) with D-FINE S and 3. For YOLOX S it was 82 instead of 60, and 1153 instead of 1077.

### Who the motion gate sees

2026-12-31, M4 Pro, `hw` `metal`, 5 looks a second, `confirm_looks` 3. The scripts that measured this are not in the
repo.

Until now the gate opened when 1/400 of the picture changed at once. A person 100 pixels high in 1080p
who walks alone changes less than that. Now each group of touching cells that changed is looked at for itself. A
group counts from 2 cells (3 in 1080p, 4 in 4K) when there was one near it in the look before, or at once when
it is as large as the old limit. Near is 4 cells for a group as small as noise makes them, and 6 more for each cell
that the smaller of the two is longer than 3. In both cases some of it must differ from the two pictures before, so a flash in a
single picture doesn't count twice. Cells are 8 pixels in 1080p and 3 in 640x360.

**Pictures.** The films are those of [False alarms](#false-alarms-and-confirm_looks): 71 visits cut out of two busy MEVA
clips and laid over a picture of an empty scene. "Clean" has no noise. "Day" and "night" have camera noise added, and are
H.264 at 2 Mbit/s in 1080p. "Far" is "day" with everything at half the size, so the middle one of the 35
people is 1/22 of the picture high and the smallest 1/27. "Sub" is a 640x360 stream. The clips are the same four of
5 minutes each. The two without people were also measured at a low bitrate, and with noise added.

**Visits**, seen by the detector / recorded. Both detectors are in `decode_detect`.

| Films | Moving people, of 35: D-FINE S before | now | YOLOX S before | now | Vehicles, of 22: D-FINE S before | now |
|---|---|---|---|---|---|---|
| Clean | 9 / 9 | 35 / 34 | 9 / 9 | 35 / 33 | 14 / 13 | 22 / 22 |
| Day | 22 / 21 | 33 / 29 | 21 / 20 | 34 / 31 | 22 / 21 | 22 / 22 |
| Night | 26 / 24 | 29 / 27 | 25 / 23 | 30 / 28 | 22 / 21 | 22 / 22 |
| Far | 10 / 9 | 26 / 25 | 9 / 8 | 26 / 25 | 15 / 13 | 22 / 20 |
| Sub | 20 / 16 | 31 / 28 | 17 / 17 | 32 / 28 | 22 / 20 | 22 / 22 |

Noise helped the old gate: with it, a person and some specks elsewhere reached the limit together. The far people
who are still missed are dark and walk in deep shadow, less than 25 grey levels from what is behind them. A lower
`pixel_threshold` didn't find them.

**What it costs**, D-FINE S. "Looks" is how many of the pictures the detector looked at, "inferences" how often it ran for
each 100 pictures. It can run more than once for a picture with movement in several places. The processor time
is for the 5 minutes, decoding included, and the mean of two runs with nothing else of ours running.

| Clip | Looks before | now | Inferences before | now | Processor time before | now | False events before | now |
|---|---|---|---|---|---|---|---|---|
| Dawn, nobody | 16% | 7% | 21 | 9 | 12 s | 10 s | 0 | 0 |
| Dawn, low bitrate | 19% | 6% | 29 | 11 | | | 0 | 2 |
| Dawn, noise added | 50% | 8% | 58 | 12 | 18 s | 14 s | 1 | 0 |
| Night, nobody | 19% | 7% | 19 | 9 | 13 s | 10 s | 0 | 0 |
| Night, low bitrate | 9% | 4% | 10 | 6 | | | 0 | 0 |
| Night, noise added | 14% | 3% | 25 | 6 | 13 s | 10 s | 2 | 0 |
| Bus stop, busy | 73% | 92% | 87 | 200 | 21 s | 35 s | | |
| Car park, busy | 50% | 91% | 63 | 138 | 18 s | 29 s | | |

A quiet camera costs less than before, because noise spread over the picture no longer opens the gate. **A busy one costs about
twice the inferences** and 60% more processor time. `"motion": {"max_regions": 3}` made no difference to that. YOLOX S had
no false event before. Now it has one, at dawn: a car with its lights on that does drive past, 34 pixels wide.

The detector now looks closely at small things, and takes some for people: a tree trunk 22 pixels high, a red bush.
That is why nothing smaller than 1/36 of the picture counts with `confirm_looks`, except a person who has moved. It is
the longer side of the box against the shorter side of the picture: 30 pixels in 1080p and 60 in 4K. Without the limit
there were 12 events instead of 4 in the sixteen runs without people. It was chosen on these clips.

A person at the end of a long drive can be smaller than that. In the same films with the 35 people at a third and a quarter
of their size, recorded, when the limit held for people as well / with no limit for them / now:

| Middle person, height | D-FINE S | YOLOX S |
|---|---|---|
| 1080p, 32 pixels | 11 / 19 / 19 | 11 / 21 / 21 |
| 1080p, 24 pixels | 8 / 14 / 14 | 8 / 14 / 14 |
| 4K, 65 pixels | 13 / 22 / 22 | 14 / 23 / 23 |
| 4K, 49 pixels | 8 / 19 / 19 | 8 / 24 / 23 |

With no limit for people D-FINE S had 4 false events and YOLOX S 5 in those runs. Now it is 2 and 2: what the detector takes for a very small person
stands still. The rule costs somebody very small who only stands there, and up to twice the inferences on a clip with
such things in it (dawn, YOLOX S: 306 instead of 137).

**On CUDA** (RTX 5070 Ti, decoding on the GPU too) the gate finds the same. Moving people recorded, of 35, before / now, and the
processor time for a clip of 5 minutes:

| | Clean | Day | Night | Far | Sub | Dawn, time | Bus stop, time |
|---|---|---|---|---|---|---|---|
| `decode_detect`, D-FINE S | 9 / 34 | 21 / 29 | 23 / 28 | 9 / 25 | 19 / 28 | 2.1 s / 1.8 s | 4.4 s / 8.2 s |
| `decode_detect`, YOLOX S | 9 / 33 | 22 / 30 | 23 / 27 | 9 / 25 | 20 / 28 | 1.4 s / 1.6 s | 2.9 s / 5.5 s |
| `detect_onnx`, YOLOX S | 9 / 31 | 22 / 29 | 23 / 27 | 9 / 21 | 20 / 27 | 1.5 s / 1.5 s | 3.1 s / 5.7 s |

False events in the eight clips without people: 1 / 1, 0 / 3 and 0 / 1. Of the 36 annotated visits at the bus stop 31 or 32 were recorded
before, and all of them now.

**At fewer looks a second** more has changed since the last one, on a quiet camera too. How often the gate opened, in
percent of the looks, before / now, and how many of the 35 people in "day" opened it:

| Looks a second | Dawn | Dawn, noise added | Night | People now |
|---|---|---|---|---|
| 5 | 16 / 7 | 50 / 9 | 19 / 7 | 34 |
| 2 | 41 / 18 | 97 / 46 | 98 / 33 | 34 |
| 1 | 45 / 25 | 100 / 77 | 99 / 36 | 34 |

With a distance of 4 cells for all groups the numbers of the quiet clips are the same or up to 2 lower. But then a person
100 pixels high in 1080p was missed walking at 1 look a second and running at 5. A runner at 1 look a second, or at 2 in
4K, is still seen in some of the looks only.

What that gives with `hw` `cuda` (RTX 5070 Ti) and `confirm_looks` 3, people of 35 that are recorded and false events on
the eight clips of 5 minutes without people, before / now:

| Looks a second | Day, D-FINE S | YOLOX S | Far, D-FINE S | YOLOX S | False events, D-FINE S | YOLOX S |
|---|---|---|---|---|---|---|
| 2 | 20 / 29 | 20 / 30 | 9 / 24 | 8 / 25 | 0 / 5 | 0 / 6 |
| 1 | 20 / 24 | 16 / 24 | 8 / 18 | 8 / 20 | 1 / 17 | 0 / 3 |

**At 1 look a second D-FINE S has many false events on a poor picture.** All 17 are on the four clips with noise added or
at a low bitrate, and most are posts whose box jumps about. The old gate gave the detector the whole picture there, in which it
doesn't see them, nor the people. Give a camera like that 5 looks a second.

**`persist_frames` 3** is not needed with this gate. It halves the inferences on the quiet clips, but D-FINE S then recorded 28
of the 35 people instead of 34 clean, 25 instead of 29 day and 22 instead of 25 far, the middle one 0.4 to 0.6 s later.

**With nothing set** `decode_detect` used to compare every picture with the one before, 30 a second, and saw 13 of 35 people
in "day" and 10 in "far". `max_fps` is now 5 by default, which gives 33 and 26.

**Things that move and are nobody** still open the gate. On `school.G336` at night, a flag that waves in the light of a lamp
kept it open for 63% of the pictures (40% before). It gave no false event with `confirm_looks` 3 (4 before), and 8 with 1
(2 before). Draw an Inactive zone over such a place. Rain, snow and headlights were not
measured.

**`motion_gate`** uses the same rule, 5 times a second, unless `min_changed_pixels` is set. On 640x360 pictures with YOLOX S and
`detect_onnx`, before / now, moving people recorded: 22 / 29 clean, 16 / 28 day, 20 / 23 night, 8 / 9 far. The gate does open for most
of the far ones, but the detector gets the whole picture there, and a person is 16 pixels high in it. The six clips without
people gave no event before or now. On four of them the processor time fell by about half, on the other two it rose by 20 and
45%.

### Preprocess: NV12 → 640² letterboxed tensor

2026-06-20, `51396ee`, CUDA box. Method: `bench/bench_preprocess.cpp`.

| Path | Time per frame |
|---|---|
| CUDA kernel | ~0.005 ms |
| CPU bilinear, one core | ~2.1 ms |

The CPU cost is set by the 640² output, so it is the same for 4K and 720p sources.

### Motion-gated and ROI-crop detection

2026-06-20, `d8dad5e`, live 4K camera. Method: `bench/bench_roi_cascade.cpp`.

- The motion gate skipped ~64% of inferences with no real events lost (idle frames are static).
- ROI crops found 26 small or distant detections the full-frame 4K → 640 downscale missed, and lost
  10 static objects outside the motion region.

### GPU zero-copy cascade

2026-06-20, `2e9460c` / `452a784`, CUDA box, live 4K camera. Method: `bench/bench_gpu_roi.cpp`.

| Step | CPU path | GPU path |
|---|---|---|
| Inference including preprocess | ~9.4 ms | ~3.0 ms |
| Motion check | — | ~0.4 ms per frame |

### Single GPU, whole pipeline

2026-06-21, `1c25af5`, CUDA box (5070 Ti only). Method and discussion: `docs/Mixed_GPU_Findings.md`.

| Source | NVDEC decode | CUDA YOLO | Full pipeline | GPU util |
|---|---|---|---|---|
| 4K | 505 fps | 1.8 ms | 413 fps | 1–3% |
| 720p | 2,065 fps | 1.81 ms | 404 fps | 1–3% |

Detection-bound at ~400 fps either way. A shared batch-1 session saturates at ~540 inferences/s.

### Mixed GPUs: AMD iGPU front half, NVIDIA inference

2026-06-21, `1c25af5`, CUDA box. `docs/Mixed_GPU_Findings.md`.

| Source | iGPU motion | iGPU preprocess | Front-half throughput |
|---|---|---|---|
| 4K | 1.89 ms | 0.84 ms | 261 fps |
| 720p | 0.13 ms | 0.43 ms | 865 fps |

In one process, sharing it with the AMD VAAPI/Vulkan stack slows ORT-CUDA YOLO from 1.8 ms to 30 ms
(31 fps end to end vs 404 single-GPU). With separate processes the split reaches ~553 fps at 720p.

### Apple Neural Engine inference

2026-06-21, `1ec1383`, M4 Pro. YOLO26n at 640, median of 30. Method: `bench/metal/metal_coreml_infer.mm`.

| Model | Neural Engine | GPU | CPU |
|---|---|---|---|
| fp16 | **1.95 ms** | 4.8 ms | 16.3 ms |
| fp32 | 13.9 ms (falls back) | 4.3 ms | 13.8 ms |

The Neural Engine only helps with an fp16 export.

### Apple GPU motion gate in a real pipeline

2026-09-13, `ec20e88`, M4 Pro. 4K 25 fps night-street clip, 30 s, `capture_file → decode_detect`
(VideoToolbox → Metal → CoreML). Details: `docs/GPU_Pipeline.md`.

| | Gate on | Gate off |
|---|---|---|
| Frames dropped by the gate | 563 / 726 (78%) | 0 |
| Inferences | 163 | 723 |
| zm-core CPU | 5.6% | 33.5% |

### Shared inference daemon (`zm-infer`)

2026-11-29, RTX 5070 Ti, CUDA 12.9, `yolo26n.onnx` exported with a dynamic batch, 640. Load from
`tools/zm_infer_probe` (N clients, each submitting a 640 tensor and waiting for the answer, as a
worker does); `zm-infer --max-wait-us 2000`, default `--max-batch 8`.

Model load, including one warm-up Run per batch size 1-8:

| CUDA JIT cache | Load |
|---|---|
| Warm (`~/.nv/ComputeCache`) | 0.9 s |
| Empty | 41 s |

Without the warm-up, each new batch size's first Run took ~5-9 s on live requests with an empty
cache: 6 clients x 100 requests dropped half (43 s). The daemon runs as zm-api's user, so its cache
only persists if that user has a writable home or `CUDA_CACHE_PATH` is set.

6 clients x 100 requests, 1 s timeout, cache warm:

| Daemon path | Answered | Wall | RTT p50 / p99 |
|---|---|---|---|
| Socket buffer → host copy → device staging → batch (`33bc1f7`) | 600 / 600 | 4.5-5.1 s | 42 / 100 ms |
| Pinned socket buffer → batch (`e9611e8`) | 600 / 600 | 1.1 s | 9.7 / 47 ms |

At that load the engine's profile line shows batches of 6 (of 8), ~620 requests/s, the copy into
the batch ~1.0 ms against ~5 ms of Run, `copy_frac_p99` 0.24. That is a saturating synthetic load;
the Phase 2 triggers in zm-api's plan also need a sustained fleet window.

2026-12-26, same box and model, `decode_detect` workers with the `cpu` backend each reading a 640x360
clip as fast as it goes, `--max-wait-us 0`:

| Cameras | `--max-batch` | Frames/s, all cameras | Mean Run | Mean / largest batch |
|---|---|---|---|---|
| 2 | 8 | ~400 | 2.3 ms | 1.0 / 1 |
| 2 | 1 | ~420 | 2.3 ms | 1 / 1 |
| 4 | 8 | ~120 | 38 ms | 2.0 / 3 |
| 4 | 2 | ~270 | 7.9 ms | 1.9 / 2 |
| 4 | 1 | ~465 | 2.3 ms | 1 / 1 |

A Run is slow while the batch size keeps changing, which is the usual state with a few cameras. The
steady batches of 6 above don't show it. `ZM_ORT_CUDNN_ALGO` makes no difference, and the mechanism
inside ONNX Runtime is not known. So the default is now `--max-batch 1`, which also takes the daemon
from 714 MB of GPU memory to 354 MB. Loading with an empty CUDA cache takes 40 s either way.

`detect_onnx` through the daemon matches a local session: the same clip (1280x720, two people)
gives the same boxes within 0.1 px and confidence within 0.0005, frame for frame.

## Classic ZoneMinder vs zm-api and zm-next

2026-09-14/15, CUDA box. Classic ZoneMinder is the stream-socket fork (`feature/stream-socket-events`,
package `1.39.22~20260914161717`), installed natively with Apache and MariaDB. zm-api is PR #127
(`8ad9d5f`) in takeover mode, supervising `zmc` or zm-next workers. zm-next is `586f282`, CUDA
Release build. Method and scripts: `bench/compare/README.md`. CPU is % of one core (the box has 16
threads); memory is PSS summed over the group's processes; medians of 5-second samples over 90 s
(live view) or 300 s (everything else).

A local vLLM server held 8.5 GB of VRAM on this GPU throughout at ~0% use; GPU memory below is the
increase over that.

### Capture and motion, identical input

Three cameras' recordings (15 minutes each: 3840×2160, 2688×1520 and 1280×720 H.264 at 10 fps)
replayed by mediamtx as local RTSP cameras, so every row sees the same frames. Real cameras off.

| Work | Engine | CPU | Memory | GPU |
|---|---|---|---|---|
| Record only, no decode | zmc, `Decoding=None` | 0.8% | 379 MB | |
| Record only, no decode | zm-core, capture only (`586f282`) | 1.2% | 138 MB | |
| Record only, no decode | zm-core, capture only, after the capture-path changes below | 0.7% | 28 MB | |
| Record (continuous, passthrough) | zmc, `Recording=Always`, `Decoding=None` | 1.6% | 386 MB, writes 1.71 MiB/s | |
| Record (continuous, passthrough) | zm-core: capture + `store`, after the capture-path changes | 0.9% | 37 MB, writes 1.67 MiB/s | |
| Decode every frame | zmc, `Decoding=Always` | 33.1% | 573 MB | |
| Motion detection | zmc, full-resolution analysis | 51.8% | 1,157 MB | |
| Motion detection | zm-core: FFmpeg decode + `motion_gate` | 32.4% | 300 MB | |
| Motion detection | zm-core: NVDEC decode, `motion_gate` on CPU | 14.3% | 614 MB | 1% util, +1.0 GB |
| Motion gate + YOLO26n | zm-core: `decode_detect` (NVDEC, GPU gate, detect moving regions) | 4.2% | 3,317 MB | 2% util, +2.2 GB |
| Motion gate + YOLO26n | zm-api default zm-next pipeline (same stage, zones from the ZM database) | 4.0% | 5,791 MB | 2% util, +2.2 GB |

- Record only, 2026-09-15 before/after on the same replays (means of 60 samples): 1.17% → 0.72% CPU,
  144 → 28 MB, against zmc's 0.80% and 379 MB. Changes: the shared-memory ring between capture and
  the stages removed (two copies per packet, 122 MB per worker); the capture loop's per-packet sleeps
  and the 2 ms/5 ms empty-ring polling gone; per-packet allocations replaced with reused buffers;
  no worker-link copy when no client wants media (keyframes still cached); FFmpeg log level checked
  before formatting. perf before: 17% of samples in sleep calls, 13% in `malloc`.
- Recording rows, 2026-09-16, `f4478a2`, back to back (CPU means): both write the camera stream
  as it arrives, so disk writes match; zm-core uses 59% of zmc's CPU and a tenth of its memory. zm-api
  live HLS from these workers was checked before and after the capture-path changes (6 streams real
  time, segments decode without errors).
- zm-next's CPU motion path uses 63% of zmc's CPU and 26% of its memory; with NVDEC, 28% of the CPU.
  (Measured before the capture-path changes.)
- With detection, the full AI tier uses the least CPU of any analysing configuration. Its cost is
  memory: each worker holds its own CUDA context and ONNX Runtime session, ~1.1 GB each.
- Gate effectiveness varies by camera. Counters from the zm-api run (frames gated of 3,000): camera
  104 97%, camera 102 89%, camera 101 (4K) **0%**: its gate never closed, so YOLO ran on every frame.
  In the hand-written run only camera 104's counters were kept (99% gated); camera 101 produced 108
  detection events against 3, so its gate was probably open there too. The same 4K clip also
  tripped the CPU `motion_gate` on every frame, which points at the clip or the default thresholds at
  4K, not at zm-api. (An earlier version of this page blamed camera 101's malformed zone. That was
  wrong: `decode_detect` doesn't read zones.) The extra memory in the last row is unexplained.
- Not comparable yet: motion events. With the template thresholds `motion_gate` flagged motion on
  every frame of both 4K clips; classic alarmed 4, 78 and 52 times on the same clips. Sensitivity
  needs matching before event counts mean anything.

### Supervisor overhead, live cameras

Four live Hikvision cameras (two 4K), capture only. zmc is the same binary under both supervisors.
The two runs were a few hours apart (day vs dusk), so the zmc column is indicative; the daemon and
supervisor columns are the point.

| Supervisor | zmc CPU | Perl daemons | Supervisor process |
|---|---|---|---|
| zoneminder.service (zmdc.pl) | 37% | 8 processes, 0.6% | |
| zm-api takeover | 35% | 4 processes (filters, stats, telemetry), 0% | zm-api 0%, 73 MB |

### Live view

Viewers run from another machine on the LAN (`bench/compare/viewers.py`); each viewer holds one
stream per camera of a 4-camera grid. zms is classic MJPEG through Apache at 50% scale, 10 fps max.
HLS is zm-api's live HLS at full resolution (one shared session per camera). Both rows below were
measured back to back on the same evening, so the cameras delivered the same bitrate to each.

| Viewers | Mode | Streaming CPU | System CPU | Server upload | Viewers got | First frame (median / worst) |
|---|---|---|---|---|---|---|
| 1 | zms | 11% | 46% | 31 Mbit/s | 6.7 fps | 50 ms / 55 ms |
| 4 | zms | 48% | 85% | 122 Mbit/s | 6.6 fps | 53 ms / 3.0 s |
| 8 | zms | 108% | 151% | 244 Mbit/s | 6.6 fps | 1.1 s / 4.6 s |
| 1 | zm-api HLS | 0.7% | 28% | 6.5 Mbit/s | real time | 3.1 s (session start) |
| 4 | zm-api HLS | 1.0% | 29% | 25 Mbit/s | real time | 0.08 s |
| 8 | zm-api HLS | 1.4% | 30% | 50 Mbit/s | real time | 0.12 s |

- zms costs ~13% of a core and ~30 Mbit/s per grid viewer, linearly; HLS stays near 1% because every
  viewer shares the same segments. HLS rows cover 3 cameras: monitor 1 never produced an init
  segment (see issues).
- Earlier the same day, in daylight and under zoneminder.service, zms measured 17% / 73% / 173% CPU
  and 62 / 239 / 508 Mbit/s at 1 / 4 / 8 viewers (9 fps): the cameras send more at day.
- zms starts fastest for a lone viewer; HLS needs ~3 s to start a session, then later viewers join
  at once.

### Motion agreement with zmc

*2026-12-06, RTX 5070 Ti, ZoneMinder 1.39.57, four 10-minute 4K H.264 clips of a road-facing camera
(dawn, midday, dusk, night).* `bench/compare/run_motion_agreement.sh` replays the clips once through
mediamtx to a zmc monitor (one full-frame Active zone, MinPixelThreshold 25, Blobs) and to `decode_detect`
workers at the same moment; `agree.py` compares the seconds each side reported motion. A second
reference comes from a full-frame detection on every frame (`ZM_GATE_DUMP`): the seconds in which an
object was somewhere it had not been a second earlier ("moving objects"). `gate_sim.py` scores any
gate setting against both from the dump.

zmc was in alarm for 1,570 of 2,392 seconds and matched the moving-object seconds closely (recall 95
to 100% per clip; precision 100% except at night, 77%).

The default changed on 2026-12-31 to one region per mover, with a smaller limit than here; see
[Who the motion gate sees](#who-the-motion-gate-sees). "Default" below is the one of 2026-12-06.

| Gate (threshold 25) | Motion seconds | zmc seconds also found | Also in zmc | Same as zmc | Same as moving objects |
|---|---|---|---|---|---|
| `min_cells` 324 (default) | 1,927 | 96% | 80% | 72% | 76% |
| `min_cells` 65 (zmc's MinAlarmPixels, translated) | 2,252 | 100% | 76% | 69% | 68% |
| default, `persist_frames` 3 | 1,514 | 90% | 91% | 79% | 87% |
| default, `self_tune` | 1,472 | 89% | 92% | 79% | 87% |
| `min_cells` 65, `self_tune` (simulated) | 1,536 | 91% | 91% | 79% | 86% |
| `multi_region`, `persist_frames` 3 (16 cells per mover) | 1,512 | 96% | 97% | 88% | 91% |
| `multi_region`, 324 cells per mover | 784 | 72% | 100% | 66% | 70% |
| `multi_region`, `self_tune` | 1,434 | 92% | 96% | 83% | 91% |

Percentages allow one second either way, except the two "same" columns, which count exact seconds.
No setting missed any of zmc's 50 motion episodes or the 57 moving-object episodes (seconds joined
across gaps of up to 5 s). The `persist_frames` and `self_tune` rows are real workers; the simulator
predicted 1,512 seconds for the first.

What the numbers say:

- Sensor noise is not what makes the gate over-fire: the 90th percentile cell difference is under
  1 luma level in every clip. A noise-relative threshold would change nothing.
- At dawn the default gate fired in 459 seconds against zmc's 232. Those extra firings are single
  frames at the H.264 keyframe (every 50th frame), where texture shifts across the picture.
  `persist_frames: 3` removes them.
- `self_tune` does not beat a well-chosen fixed `min_cells` on this footage; it recovers a poor one
  (65 cells: 68% to 86% agreement with moving objects).
- The remaining gap to zmc is at night, where zmc alarms in 429 seconds and objects move in 298.
  zmc compares against a blended reference image, so a slow change (headlight glow) keeps it in alarm.
- The CUDA gate's one merged box covered 88% of the frame on average when it fired, so inference
  ran on most of the frame whenever anything moved, and a zone could not narrow it: with a zone over
  the sky only, 530 of 3,105 frames still fired. `motion.multi_region` reports each mover separately:
  inference covers 4% of the frame, the same sky zone lets 4 firings through, and it is the closest
  setting to both references. There `min_cells` is the size one mover needs, so the one-box default
  (324 cells at 4K) is far too large; the per-mover default is `max(2, cells/8000)`, 16 at 4K.

Tuning zmc the other way, against the moving-object reference, found nothing better than its
defaults (`run_zmc_sweep.sh`, scored with `gate_sim.py --zmc-sweep`). zmc's defaults agree with moving
objects in about 86% of seconds; MinPixelThreshold 40 gave 82%, alarm, filter and blob sizes of 0.2%
gave 81%, and RefBlendPerc 12 gave 85%. Each trims false alarms at night and loses more real motion
elsewhere.

### Issues found while setting this up

In zm-api (PR #127) on a stock install of the fork:

1. `zm-api-db bridge` migrated the schema to ZoneMinder 1.39.33 while 1.39.22 was installed; the
   1.39.24 step drops `Monitors.FrameSkip`, and every zmc then failed to load its monitor.
2. zm-api (user `zoneminder`) couldn't read `/etc/zm/zm.conf` or `conf.d` (`www-data`/root, 0640)
   and silently used placeholder database credentials.
3. Takeover couldn't create `/run/zm/zmdc.sock`: ZoneMinder's tmpfiles rule makes `/run/zm` `www-data`.
4. `ProtectHome=read-only` in the unit blocks event storage under `/home`.
5. Default rate limit (burst 120, then one request per second per IP) is below what one HLS viewer
   of a 4-camera grid makes (~2.4 requests/s).
6. Monitor 1 (4K main stream, `SecondPath` set, `Decoding=Ondemand`) never serves an HLS `init.mp4`;
   the session is reaped as idle after 90 s.
7. zm-api puts `zones` (and, with shared inference on, `infer_endpoint` and `gpu_id`) into
   `decode_detect`'s config. zm-next reads none of them, and `configure` would reject them as
   unknown keys.

In the benchmark itself: `viewers.py` first requested a zms replay buffer (`buffer=1000`), which the
PHP UI doesn't; the swap files filled the root disk and invalidated that run. It was re-run without.

## Memory

### Worker memory with a CUDA session

2026-06-27, CUDA box, 4 cameras. Source: zm-api `docs/ZMNEXT_SHARED_INFERENCE_PLAN.md`.

- ~1.2–1.5 GB host RSS and ~0.7 GB VRAM per camera, mostly the ORT/CUDA arena and libraries.
- Before the packet-leak fix: RSS climbed ~40 MB/min per 4K camera without bound.
- After the fix: flat. The two 4K workers plateaued at ~1.38 GB; 4 cameras ~5.1 GB total.
- The shared memory ring is a fixed 122 MB per worker.

### Sub-stream detection on the CPU with `zm-infer`

2026-12-26, RTX 5070 Ti host, one live camera with a 3840x2160 main and a 640x360 sub stream, at
night. Both workers ran at the same time and recorded the main stream. 20 s window after 12 s.

| Worker | CPU (one core) | Host PSS | GPU memory |
|---|---|---|---|
| Main stream only, own model, NVDEC (the default until now) | 2.3% | 1,258 MB | 1,140 MB |
| Both streams, `hw: auto` with `infer_endpoint` (sub stream, `cpu` backend) | 1.4% | 36 MB | none |
| `zm-infer`, once per GPU | 4.9% | 1,023 MB | 732 MB |

So one camera costs about the same as before, and each one after it 36 MB instead of 1.26 GB. In a
separate run minutes earlier the `cuda` backend on the same sub stream with `zm-infer` took 224 MB
and 506 MB of GPU memory: the CUDA context, not the model.

Agreement between the `cpu` and `cuda` backends, three 40 s daytime front-gate clips scaled to
640x360, both through `zm-infer`, compared picture by picture (same class, IoU over 0.5):

| Clip | Pictures | Same gate result | `cuda` boxes at 0.5+ (also in `cpu`) | `cpu` boxes at 0.5+ (also in `cuda`) |
|---|---|---|---|---|
| fg_0623 | 941 | 939 | 135 (135) | 132 (131) |
| fg_1252 | 745 | 738 | 1775 (1775) | 1785 (1781) |
| fg_1941 | 793 | 787 | 760 (758) | 760 (755) |

"Same gate result" is an identical luma-change histogram.

### zm-core with Metal + CoreML detection

2026-09-13, `ec20e88`, M4 Pro, 4K clip through `decode_detect` (VideoToolbox decode, Metal motion, YOLO26n on CoreML): ~155–157 MB RSS at 30 s, gate on or off. macOS RSS; not comparable with Linux numbers.

## Reliability

### Camera authentication backoff

2026-09-14, `13d706a`, M4 Pro, mediamtx camera with a wrong password.

| | Before | After |
|---|---|---|
| Login attempts in 126 s | one every 1–30 s | 2 (62 s apart, logged by the camera) |
| Stop during a retry wait | up to the wait (30 s) | 0.2 s |

## Wanted

| Measurement | Why | Method |
|---|---|---|
| Motion event quality, classic vs zm-next, same clips | Cost is measured; whether each flags the same movement isn't | tune `motion_gate` per resolution, then `bench/compare/run_replay.sh` and `run_zmnext_replay.sh` |
| Night clips | Cameras halve frame rate and bitrate at night | record with the cameras in night mode, re-run the replay tiers |
| Live view in a browser (WebRTC, hls.js), client CPU and glass-to-glass latency | `viewers.py` measures the server and delivery only | Playwright driving zm-web and the classic montage |
| zm-api shared inference (`zm-infer`) on real cameras | Detection memory is ~1.1 GB per worker; the daemon is measured synthetically (Detection above) | the replay tiers with `infer_endpoint` set |
| CPU-only Linux pipeline (decode, motion, record; + CPU YOLO) | zmdev and many ZoneMinder installs have no GPU | `bench/memory/` plus CPU sampling |
| Re-run of the June CUDA numbers | Before the leak and decode fixes | the bench scripts above, on the CUDA box |
| Shared ring size vs stream resolution | The fixed 122 MB ring may dominate at low resolutions | per-stream ring sizing, then `bench/memory/` |
