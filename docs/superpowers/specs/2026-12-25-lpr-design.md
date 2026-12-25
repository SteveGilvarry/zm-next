# Licence plate reader (`lpr`)

**Why.** Read plates on any ZoneMinder camera with one plugin: a road, a driveway, a gate, a lane or
a car park. The owner's first use is a log of every car on the road outside.

**Goal.** One record per vehicle per visit: time, direction, plate, confidence and the best picture
of the plate. A car whose plate could not be read still gets a record, marked unreadable, so the miss
rate is visible. Nothing in the plugin is specific to one camera, site or country.

**Second goal: security mode.** For known cars, the plate alone must not be enough. A car counts as
verified only when the plate, the car itself and a second proof from outside the camera all agree.

**Not a goal.** Legal evidence, matching plates to speeds (later, by time and direction), a plate
page in zm-web, opening gates (zm-next reports, something else acts).

**What would make it a failure.** Wrong plates reported as certain, or a car called verified when any
check failed or could not be done. An unreadable or unverified car is fine.

## What the recordings showed (2026-12-25)

The test site was a wide 4K camera across a road, a hard case. Measured on the first 3m20s of each
clip, with the models named below. A closer or zoomed camera should do better.

| Clips at 12:52 and 19:41 | Cars |
|---|---|
| Moving vehicles (some counted twice) | 260 |
| Plate at least 50 px wide | 82, of which 51 read |
| Plate under 50 px wide | 105, of which 6 read |
| Too few plate-like views to vote | 73 |

- 57 cars read, 22% of those that passed. About 5 of the 57 look wrong by eye.
- A stricter cut-off keeps 44 with at most 1 that looks wrong.
- Better voting improved accuracy, not the count. Plate size is the limit.
  Aim for 50 px or more, about 150 px where the camera can be chosen or zoomed.
- At 21:01 plates were pure white from overexposure. Nothing was read. Night reading depends on the
  camera: infrared light and a fast shutter.
- Bumpers, grilles and wheels are often mistaken for plates. The reader returns an empty string for
  most of them, so an empty read must count as "not a plate".

## Approaches

1. **Replace the inside of `lpr` (chosen).** C++ and ONNX Runtime, like the other plugins.
2. **A separate Python service.** Measured no faster or slower, and one more thing to install.
3. **A general vision model.** Too slow for every car, and it guesses.

The owner chose to start with the cameras already installed. A zoomed plate camera can be added later
and uses the same plugin.

## Design

- `tracker` -> `lpr` -> outputs. `lpr` takes `tracked_detection` boxes and the full-size frame. The
  tracker needs `class_gated: false`, as for `vehicle_speed`.
- `decode_detect` passes a frame on before it detects, so boxes often come a few milliseconds after
  their frame. `lpr` waits up to 200 ms for them.
- `find_in`: `vehicles` (default) looks inside each tracked vehicle. `frame` searches the whole
  picture, for a camera zoomed so far in that it never sees a whole car.
- For each vehicle, moving or stopped: crop it at full resolution, find the plate in the crop, read
  the plate. The whole frame is never shrunk to find plates, which is what the current plugin does.
- Models: `yolo-v9-t-384-license-plates-end2end` finds, `cct_s_v2_global` reads. Both run in ONNX
  Runtime from C++. The reader gives 10 character positions with probabilities, so the current
  sequence decoder goes. No models are shipped; paths are config, as for every plugin.
- Voting: add up the reader's probabilities per character over all views of the car, larger plates
  counting more, and pick the best plate that fits an allowed format.
- Certain needs agreement (owner, 2026-12-25): every character seen in at least 5 separate frames. One
  frame never decides, however large.
- The same car within 30 seconds is one event (owner, 2026-12-25), told by its plate.
- `formats`: the allowed plate layouts, as patterns (`9AA9AA`) or a named set (`au-vic`). Empty by
  default, which allows any. A read that fits none is reported as doubtful, so custom plates show up
  but never as certain.
- Result: `confident`, `doubtful` (text kept, marked) or `unreadable` (no text). A near plate (50 pixels
  or wider) that fits a layout with one character in dispute, such as M or W, is doubtful (owner's choice).
- Events: `plate_read` as soon as a plate is confident, so a gate or an alert need not wait, and
  `plate_pass` once when the car has left, with the final result. A parked car is not reported again.
  The per-frame `lpr` event stays, because `privacy_mask` and `overlay` use its boxes. It must list
  every plate found on every frame, read or not. Today unread plates are left out, so they are not
  masked.
- A visit ends when the car has not been seen for 1 second of video time. `lpr` keeps this rule
  itself and starts afresh after a gap, because the tracker counts messages, not time, and can give a
  new car the number of one that left.
- `lpr` matches boxes to visits itself, by where each car should be by now (changed after the live
  hour). In heavy traffic the tracker's number jumps from a parked car to the one passing it. The
  number now only says that the tracker has seen a thing often enough to take it for real.
- A car hidden for up to 2.5 seconds by a pole or a tree is one visit: one that begins ahead of where
  another vanished, going the same way, continues it, in the order they went in. So a `plate_pass` for
  a moving car comes 3 seconds after it was last seen. Two different certain plates stay two cars.
- `line` (optional, added after the live hour): record what crosses a line on the road, and any car
  whose plate is certain. Joining the pieces of a hidden car can't be made perfect in dense traffic.
- A car that never moved, showed for under a second and has no readable plate is not recorded.
- `watchlist` stays, matched against confident and doubtful plates and marked with which.
- Log: with `log_dir` set, one JSON line per pass in a file per day, plus a picture of
  the plate and one of the whole car.
  `keep_days` (30) deletes older ones. This lives in the plugin because zm-api has nowhere to put
  these yet. `log_dir` is off by default. Its pictures are unmasked, so in a pipeline with a
  `privacy_mask` it is rejected unless `allow_unmasked` is set, as for `store_snapshot`.
- Warnings, at most once an hour: plates too small to read, plates overexposed.
- A schema file, so zm-api can check the config. `lpr` has none today.

## Done when

- The first task is a hand-checked list of the plates in the test clips. It does not exist yet.
- On the same stretch it reads at least as well as the test did: 44 cars confident, with at most 1 in
  20 of those wrong, and 57 including doubtful ones.
- The hand-checked list and plate pictures stay out of git. They are other people's plates.
- The config used for the road works on a second camera with a different view by changing settings
  only. The laneway cameras are the first candidates.
- It keeps up with the 4K 25 fps stream on the GPU machine with no dropped frames.
- A daylight hour on a live camera gives one record per car, checked against the recording.

## Stage 1 results (2026-12-25)

### Plates, on the test clips

The plugin, run in real time on the first 3m20s of three clips from one camera at once, on an RTX
5070 Ti. "Wrong" is against a list made by eye before seeing any output. The owner then checked the
plates in dispute and corrected the list.

| | 12:52 and 19:41 | Target |
|---|---|---|
| Certain plates | 48 | 44 |
| Certain and right / wrong / can't be told by eye | 45 / 0 / 3 | wrong at most 1 in 20 |
| Certain and doubtful | 66 | 57 |

- The 06:23 clip, low light: 6 certain, all right, 3 doubtful.
- No cut-off was tuned on these clips.
- Asking for five agreeing frames per character stopped every early mistake here: 5 of about 57 first
  `plate_read` events were wrong before it, none of 56 needed correcting after.
- The list has 233 rows for these two clips, but its rows are not cars. It was made from the tracker's
  pieces: one clip has 142 rows, and 68 cars by eye. Don't use it to count cars.

### Plates, on a live camera

One hour on a 4K road camera in daylight: 829 records, 363 with a certain plate, 87 doubtful, 379
unreadable.

- 40 of the certain ones, picked at random, were read by eye from their pictures without seeing the
  answer. 37 agree or fit, 1 looks wrong (a 6 read as a 4), 2 are too blurred to tell.
- In the near lane, where plates are over 50 pixels wide, 329 of 431 were certain. In the far lane
  most plates are under 50 pixels and few can be read: 26 of 362.
- Some near plates a person can read were recorded as unreadable, because one character is in dispute
  (M or W, D or U) or because a custom plate fits no layout.
  Since then a near plate with one disputed character is doubtful instead. On the clips that moved
  5 of 79 unreadable records to doubtful and left every certain plate as it was.

### One record per car

Cars were counted by eye in the camera's own recording, before looking at the records: one column of
pixels per frame, so each passing car shows once. A `line` was set at that column.

| 3 minutes | Cars by eye | Recorded |
|---|---|---|
| Heavy, with a queue (used to find the fault below) | 69 | 65 |
| Light | 29 | 28 |
| Medium, not looked at until after the fix below | 43 | 40 |

- "Recorded" is the final code replayed on the boxes saved in that hour. The version that ran live had
  60 records for the heavy stretch: a queue left a false parked place behind, and cars passing through
  it were dropped as parked. That is fixed.
- The cars still missing are ones that share a record with a neighbour in slow traffic.
- Without `line`, pieces of cars add about one record in four in heavy traffic, nearly all unreadable.

### Speed

- One 4K stream alone, for an hour: 12 ms per frame, 2 of 89,964 frames lost. Three at once: 23 ms per frame, 8
  of 5007 dropped on one stream.
- A laneway camera (2048x1536, 20 fps) with only the clip changed: one car, one record, right plate.
- A record takes about 50 KB with its two pictures on the live camera, 26 KB on the clips.

## Security mode

### Approaches

No camera can prove a plate is genuine. A copied plate on the same model and colour of car looks the
same to it.

1. **Car check only.** Plate plus the look of the car. Stops printed plates and your plate on another
   car. Does not stop a lookalike with a copied plate.
2. **Car check plus something you carry (chosen by the owner).** Also needs a phone arriving or a
   coded tag. Stops the lookalike. Does not stop someone who takes the car and the phone,
   or a lookalike that turns up in the same two minutes as the owner in the real car.
3. **Car check plus a tap to approve.** No tag needed, but people approve without looking.

### Known cars

`known_cars` is a list of `{name, plate, pictures}`. `pictures` is a folder of whole-car pictures,
picked from past visits in the log and copied there, because the log deletes itself. Include some
taken at night. The plugin turns them into fingerprints at start. Only a confident plate can match a
known car, never a doubtful one.

### Checks

- **Car check.** Compare the car, over several views, with its pictures using a vehicle matching
  model (`vehicle-reid-0001`, MIT, ONNX). Night views are compared only with night pictures.
- **Plate belongs to the car.** The plate has to sit in the same place on the car and move with it
  over several frames. A sheet of paper or a phone held up to the camera does not.
- **Real car, not a picture.** A picture of the car must never be enough, whatever its size. Points on
  a flat picture all move as one flat sheet. On a real car, near and far parts move differently. The
  plugin follows points on the car while it moves and says no if one flat sheet explains them.
- **More than one angle.** The car check needs matches from at least two clearly different angles,
  so the saved pictures must cover several too. One saved picture is not enough to set up a car.
- **Real surroundings.** The car has to cross the real scene, and the scene around it has to match the
  camera's usual view. This is aimed at a video of the car on a big screen, which does show depth.
- A car stopped at a gate is judged on how it drove up. A car that was never seen moving can't be told
  from a picture, so it stays unverified.
- Each check gives yes, no or can't tell. Can't tell covers a car cut off by the edge of the picture,
  too few views, no movement seen, and no pictures for the current light.

### Second proof

- A new worker command, `car_proof`, carries the car's name, the source, a unique id and the time it
  really happened. Only control peers (zm-api) may send it.
- For a phone, the proof is **arriving home while connected to that car's own Bluetooth** (decided by
  the owner). Arriving home alone does not count, so walking home or driving another car proves
  nothing. The paired connection counts, not a Bluetooth name in range, which anyone can copy.
- Home Assistant's Android app lists connected paired devices and updates when they change. Its docs
  list no such sensor for iPhone, so an iPhone needs another route, to be settled in stage 3.
- It means **arrived**, not **is home**. A phone that has been home all day proves nothing about a
  car outside. zm-api must also ignore a phone that only dropped off and rejoined at home.
- It counts when it happened within `proof_window_sec` (120) of the car first being seen on this
  visit. Later reads of a parked car do not extend that. A repeated id or an old time is refused.
- It is used once and kept only in memory. After a restart there is no proof.
- Each known car is verified by one named camera. zm-api sends the proof there only, so it cannot be
  used twice on two cameras.
- The reply says whether the proof was accepted, and why not. Proofs are never published to MQTT or
  webhooks. Existing commands are, so this one needs its own route.
- A tag must use a changing code. Whatever reads the tag checks the code. zm-next only hears the
  result.

### Results

| Level | Plate | All camera checks | Second proof |
|---|---|---|---|
| `plate_only` | match | none says no, at least one can't tell | any |
| `mismatch` | match | any says no | any |
| `car_matches` | match | all yes | not yet |
| `verified` | match | all yes | yes |

- A car reaches `verified` only while it is still in view and only when moving in, or stopped after
  moving in, by the `arrive_direction` set for that camera. Leaving never verifies.
- If two cars in view could be the known car, neither is verified.
- A no is final for the visit. Until then a level may rise. If a check turns to no after
  `car_verified`, `car_verified_withdrawn` is sent.
- `plate_read` and `plate_pass` carry the car's name, the level and the result of each check.
- `car_verified` is sent once when a car reaches `verified`, including when the proof comes after the
  plate. `plate_mismatch` is sent once for a mismatch. Anything that opens a door must act on
  `car_verified` and nothing else.
- Missing models, missing pictures or an error in a check mean can't tell. Nothing falls back to a
  higher level.
- Anything that opens a door must get `car_verified` through zm-api. `output_mqtt` has no TLS, so its
  messages could be read or faked by someone on the network.
- Known gap: another real car of the same model and colour passes every camera check. The second
  proof is what stops it.

### What the test showed (2026-12-25)

Three daylight road clips, first 3m20s each. The fakes were flat copies of the same cars, moved along
the same path in the footage, with camera noise and compression added.

| Real car or flat picture, 59 cars | Passed as real |
|---|---|
| Real cars | 56 |
| Flat fakes | 0 |

- Another 74 of the 133 cars tried gave too few points to judge, so they would be can't tell. They
  pass this camera fast. A car slowing for a gate should do better, not yet tested.
- The cut-off was 4 px of misfit at half of 4K size, chosen on these same clips. It has to be scaled
  to the size of the car and checked on other footage.
- Car matching, using several views from the same visit: a cut-off that keeps 95% of right cars let
  through about 0.2% of wrong ones. The same car on another day is harder and is still untested.

### Done when

- First, before building the rest: the matching model is tested on recordings of the same cars on
  different days. Same-visit matching passed, different days are untested. If it cannot keep 95% of
  right cars while accepting under 1% of other cars, stop and choose another model.
- Tests show that a held-up printed plate, a phone screen, a flat picture of the whole car (moved,
  tilted and still), a video of the car on a screen, a known plate on another car, a missing proof,
  an old proof, a proof used twice, a car driving away, a car that has left and a new car given an
  old track number all stay below `verified`. At least one test uses a real printed picture.
- A real car with the owner's phone reaches `verified` by day, and by night on a camera that can read
  plates at night.

## Order of work

Each stage is useful alone and gets its own plan.

1. The plate reader, everything under Design.
2. The car check, `mismatch` and `car_matches`.
3. The second proof. This also needs an endpoint in zm-api and an action in the Home Assistant
   integration, each in its own repo.

## Left to the builder

- How full-size frames reach `lpr`. Stage 1 decodes a second time (`decode_ffmpeg`, yuv420p) and
  converts only the car crops to RGB. Change that only if it cannot keep up.
- How many views to read per car before stopping.

## To check before release

- The licence on the plate-finder weights. The project is MIT; the weights may not be.

## Rules on cameras (looked up 2026-12-25, not legal advice)

- Victoria, Surveillance Devices Act 1999, version 048 of 10 December 2025: section 7 bans filming a
  "private activity". Section 3 leaves out "an activity carried on outside a building", so filming a
  road is not covered. The Act does not mention number plates.
- The same Act, section 6, bans recording a private conversation you are not part of without consent.
  That covers sound from a camera; `lpr` uses none.
- Commonwealth: the privacy regulator says the Privacy Act does not cover a security camera run by an
  individual in a private capacity. A business using this plugin should get its own advice.
- Plates stay out of git all the same: the repository is public and its history is permanent.
