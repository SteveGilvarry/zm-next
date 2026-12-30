# Redacted export

`zm-redact` makes a new copy of a recording with people, faces, plates or vehicles covered. It is
for the case where someone on camera asks for a copy and the other people in it must be hidden. The
recording itself is only read.

**A person must watch the copy from start to end before it leaves the building.** A detector misses
people. The rules below cover more than was found, but no rule covers someone the detector never saw.

zm-api runs `zm-redact` as a job and passes the settings. You can also run it by hand:

```bash
zm-redact job.json      # or - to read the job from stdin
```

## How it works

1. **Look.** `capture_file` reads the file, `decode_ffmpeg` decodes each picture, and `detect_onnx`
   with `tracker` finds people and vehicles. `recognize_face` and `lpr` run too when they are set
   up. The pipeline waits for its slowest stage, so no picture is dropped. A picture a detector did
   not finish is marked as unchecked.
2. **Plan.** `src/redact/redact_plan.hpp` turns the boxes into what to cover on each picture.
3. **Mask.** The file is decoded again. `privacy_mask` covers each picture by the plan, and
   `encode_ffmpeg` and `store` write it.
4. **Check.** The copy is read back. Every picture must be there, in order and at its time. Where the
   plan covers it, it must be black in brightness and in both colour planes, or be made of flat blocks
   for `pixelate`.
5. **Look again.** The detector looks once more, now at one picture of every second of the finished
   copy. If it is sure of someone who is mostly in the open and not a kept one, they are covered too,
   five seconds either way, and the copy is made and checked again. That is not always a person: a
   detector can see one in a thing that stands there, or in the black shapes. The job fails if it finds
   someone in many places (more than one for every ten pictures it looks at), because then the plan is
   wrong, or if it still finds someone in the third copy.

The copy gets its name only after both checks. If any step fails, the job fails and leaves no copy. The
same goes when the program is told to stop.

## What gets covered

| Rule | Value |
|---|---|
| Lowest detection score that counts | depends on the model, see below |
| Padding | 15% of the box on each side |
| A box also covers where the track was just before and after | 0.4 s |
| Gap in a track, or between two tracks that fit together | filled, up to 4 s, or 60 s if it did not move |
| Before the first and after the last box, inside the picture | 5 s |
| The same at the picture's edge, or for something seen fewer than five times | 2 s |
| Sideways growth of that cover for people, on both sides | 20% of their height each second |
| A picture nobody could check | covered whole |
| More than 10% unchecked pictures | the job fails |
| Nothing found to cover, and nobody kept visible | the job fails |

### Which model

Use D-FINE S (`d_fine_s.onnx`), on a graphics card and on a processor. YOLOX S takes about half the
time on a processor and misses more. Both are Apache 2.0. `zm-redact` loads the model once before it
looks, and takes the scores for that kind of model:

| Kind of model | Lowest score that counts | A track needs this once to get a number | Sure of a kept person |
|---|---|---|---|
| `d_fine` | 0.25 | 0.45 | 0.5 |
| `yolox` | 0.05 | 0.3 | 0.5 |
| `nms_free` (YOLO26) | 0.1 | 0.3 | 0.5 |
| `rf_detr` (not measured) | 0.25 | 0.4 | 0.55 |

We compared the plan with two larger models on 18 recorded clips of one 4K camera, 10,925 frames. The
table counts frames with a person in them, and those where more than 2% of someone was not covered:

| | D-FINE S | YOLOX S | YOLO26 n |
|---|---|---|---|
| YOLOX X finds someone, score 0.5 or more (5696 frames) | 0 | 1 | 1 |
| YOLOX X, score 0.3 or more (5854) | 3 | 16 | 34 |
| D-FINE X finds someone, score 0.6 or more (5656) | 0 | 14 | 19 |
| D-FINE X, score 0.4 or more (6242) | 36 | 111 | 146 |
| Share of the picture covered, 8 clips with people | 31% | 27% | 24% |

A person that all of these models miss is not in the table.

`zm-redact` also checks what the model calls its classes. It uses the names in the model file. A file
without names must have the 80 classes of COCO, as far as the file tells, or the job must give
`class_names`. The job fails when the two disagree, or when nothing in the list is a person.

The same number means different things to each. D-FINE at 0.1 gives so many guesses that two thirds of
a busy picture is covered.

### What it covers

- **people** also covers the windows of vehicles that move, and the space above a cycle, because
  detectors rarely report a driver or a rider. Turn that off with `"occupants": false`. People in a
  parked car are covered only when the detector finds them.
- **faces** covers the head part of every person, and the whole person when the box does not show
  where the head is. Faces found by a face model are covered as well. It works without a face model.
- **plates** covers plates found by the `lpr` detector. Without one it covers the whole vehicle.
- **vehicles** covers whole vehicles and cycles.
- **regions** are the monitor's fixed privacy zones. They are always black, whatever the style, and in the
  preview too.

### Keeping someone visible

A preview gives each person, vehicle and cycle a number. `"keep": [2]` leaves number 2 visible.

One number is one unbroken sighting. Where the tracker may have gone over to someone else, the number
ends and a new one starts. That is after a gap of 0.7 s, when two people overlap, or when someone was
lost within the last second where the next box is. While two people overlap both are covered. So one
person can have several numbers, and the person who makes the copy picks all of them. Someone who
stands in front of the kept person stays covered.

The cover before and after a track, and in its gaps, is a guess that someone may still be there. It
does not hide the kept person on a picture where the detector is sure of them. There is one exception,
because two people close together can look like one to a detector. If someone was lost within half a
person's height of the kept one, or must have passed them, they can be standing in front. Then the kept
person is covered too, for as long as it takes, until one of these happens:

- the other one is seen again
- the kept person is more than their own height away from where the other was lost, and the two were
  not walking together

The same goes back in time from where someone was first seen. Someone who walked out of the picture is
not waited for. Nor is someone less than a third as tall as the kept person, who is far behind them, or
a box that the detector was never sure enough of to start a track.

So someone alone and close to the camera mostly shows, and someone among others mostly stays hidden. On
our clips 16% of the kept boxes showed, over 42 people kept one at a time, and only 2 people showed for
more than half. A false find on something beside them, such as a folded
parasol, covers part of them too. A pram or trolley can be taken for a cycle, and the cover for its
rider then hides whoever pushes it. `"occupants": false` leaves that out. The result's `kept` says how
much of each one shows.

Keeping a vehicle does not show the people in it. Its windows stay covered while people or faces are,
unless `occupants` is false.

Look closely at the kept person in the copy. Two people who walk side by side can be one box to the
detector, and then both show. Nothing in the job catches that: the shape of the box and who was near it
before did not tell these cases apart when we tried. D-FINE S makes the mistake less often than YOLO26.

## The job file

```json
{
  "task": "export",
  "input": "/var/lib/zoneminder/events/3/2026-12-30/41/41-video.mp4",
  "output_dir": "/var/lib/zm-api/redacted/redact-17",
  "scan_file": "/var/lib/zm-api/redacted/redact-16/scan.json",
  "cover": ["people", "plates"],
  "keep": [2],
  "regions": [[[0, 0], [20, 0], [20, 30], [0, 30]]],
  "objects": {"model_path": "/etc/zm-next/models/objects.onnx", "input_size": 640}
}
```

| Key | Meaning |
|---|---|
| `task` | `preview` or `export` |
| `input` | the recording |
| `output_dir` | where the result goes; made if needed |
| `scan_file` | a preview writes what it found here; an export given the same file does not look again |
| `cover` | any of `people`, `faces`, `plates`, `vehicles`; an export needs at least one |
| `keep` | track numbers to leave visible (none) |
| `occupants` | cover people in moving vehicles and on cycles too (true) |
| `style` | `solid` (default) or `pixelate`, in large blocks. Blur is not offered, because light blur can be undone |
| `sound` | keep the sound (false) |
| `regions` | polygons to cover throughout, in percent of the picture |
| `objects` | settings for `detect_onnx`; `model_path` is required |
| `face` | settings for `recognize_face`, if faces should be looked for |
| `plate` | settings for `lpr`, if plates should be looked for |
| `threads` | processor threads for detection and decoding (4) |
| `preview_frames` | the most pictures in a preview (12) |

`objects`, `face` and `plate` take the plugin's own keys from
[Plugin_Config_Reference.md](Plugin_Config_Reference.md), so `ep` picks the hardware. For `objects`,
`conf_threshold` starts at the lowest score for the kind of model. `infer_endpoint` is left out: the job
always loads the model itself. `tiles` starts at 2 for a picture more than twice as wide as the
model's input, which finds small people and takes five times as long. Set it to 1 for speed.

## Output

Each line on stdout is one JSON object. Logs go to stderr.

```json
{"event":"progress","progress":0.41,"stage":"scan"}
{"event":"done","result":{"file":"redacted.mp4","frames":307, "...":"..."}}
```

The stages are `scan`, `preview`, `mask`, `write` and `verify`. The last line is `done` with a
`result`, or `error` with a `message`. The exit code is 0 or 1, and 64 with no job file. It is 74 if
nobody reads the result; the copy is then deleted. Stopped by a signal, the job deletes what it was
making and exits with 128 and the signal's number. It runs at low priority, so that the cameras on the
same machine come first.

A preview's result has `frames` (`file`, `seconds`, `width`, `height`, and `tracks` with each
`number` and its `box` in percent) and `tracks` (`number`, `kind`, `from_seconds`, `to_seconds`, and
the `frames` that show it).

An export's result has `file`, `bytes`, `frames`, `seconds`, `frames_covered_in_part`,
`frames_covered_whole`, `unchecked_frames` (a detector failed on them), `lost_frames` (they could not be
decoded, so they are not in the copy), `second_look_frames` (how many pictures the second look saw), `second_look_found` (in how many
places it found someone, who is covered in the new copy), a
`warning` when a kept one is all there is and nothing is covered, `kept` (each kept `number` and `shown`, the share of its
boxes left visible, 0 to 1), `plates_covered_by` (`plate`, `vehicle` or null), `occupants_covered`,
`sound`, and `models` with the file name and SHA-256 of each model. The object model also has its
`format` and the `lowest_score` that counted.

## The copy

The copy is an MP4, or Matroska if the sound does not fit in MP4. It has the pictures and, if asked
for, the sound. It carries no title, location, chapters, subtitles, attachments or other metadata from
the recording. A camera's name or the time drawn into the picture by the camera stays, unless a privacy
zone covers it. Pictures that were cut off the start of an MP4 without encoding it again are still in
the file. A player does not show them, and they are not in the copy.

## Limits

- A busy scene close to the camera comes out mostly black. Cover for five seconds around every
  track, for people who may still be there, adds up. In three public clips of a street, a shop
  entrance and a festival gate it hid 85%, 79% and 99% of the picture. Nobody showed on the 36
  frames of each that we looked at.
- A recording that a player turns or flips before it shows it is refused, whether the file or the video
  in it says so.
- A recording whose picture changes size is refused.
- It reads MP4, MOV, Matroska, WebM, MPEG-TS, MPEG, AVI, FLV, ASF and Ogg files.
- The second look uses the same detector as the first. It finds a mistake in the plan, not a person
  that the detector can't see.
- `zm-redact` is not built on Windows yet.
- Someone can still be known by their clothes, their walk or their voice. `people` covers more than
  `faces`, and the sound stays out unless you ask for it.
