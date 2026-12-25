# Vehicle speed plugin

**Why.** The front gate camera sees a road. The owner wants the speed of each passing vehicle.

**Goal.** One reading per vehicle per pass: speed, direction, label, time and an error margin, sent
as an ordinary event. It should work for any fixed camera that sees a stretch of road, at any angle.

**Not a goal.** Legal evidence, number plates, moving (PTZ) cameras.

## Approaches

1. **Time between two lines.** Simple, but one bad box ruins a reading, and the box edge that
   crosses a line is a different part of the car depending on the angle.
2. **Follow the bottom centre of the box.** Uses the whole path, but that point slides along the car
   as the view changes, which biases the speed at an angle.
3. **Fit a vehicle footprint (chosen).** Find the position, speed and length that best explain the
   left, right and bottom box edges in every frame. No angle is assumed, one bad frame hardly
   matters, and the fit yields its own error margin.

## Design

- `tracker` -> `vehicle_speed` -> outputs. Consumes `tracked_detection`, publishes `vehicle_speed`.
- Calibration per camera: at least four image points with measured road positions in metres, plus
  optional image lines that are straight in reality (kerbs, lane lines) to correct a wide lens.
- A reading is dropped, not guessed, when the pass is too short, one end of the vehicle was hidden
  for too much of it, or the margin is too wide. When one end is hidden for part of the pass, the
  cleaner end is followed and the box edges that contradict it are left out.
- `tools/speed_calibration.html` makes the calibration from the owner's car driving past (tyre
  positions and wheelbase), or from clicks on a camera still and an aerial photo. It shows a metre grid on the road, and names a point that does not fit.
- `speed_factor` corrects the scale from one drive-past at a known speed.
- `limit_kmh` only marks a reading as over the limit, and only when it is over by more than its margin.

## What the test on recordings showed (2026-12-25)

- Detection needs at least 12.5 fps. At 5 fps two thirds of the cars were lost.
- The tracker needs `class_gated: false`; car/truck label flips split tracks otherwise.
- A car parked at the near kerb hides one end of passing cars, hence following the cleaner end.

## Why the car method also asks for the road width

Tyres a known distance apart, on straight passes along the road, fix distances along it to about 1%.
They say almost nothing about distances across it, which came out 10 to 25% wrong in simulation, and at
an angle that made speeds up to 11% wrong. One known width removes that: in simulation, through the page and
then the plugin's own maths, 95% of speeds were at most 2.6% high and 2.1% low at every angle tried. The
camera's height was tried instead and was much weaker. One pass alone leaves the other lane unusable.

## Calibrating from other people's cars (2026-12-25)

The front gate was calibrated without the owner's car or a road width. About 60 passing cars were
identified by model from 4K stills, and their published wheelbases were matched to the wheel hubs.
Hubs alone left the across-road scale loose, as in simulation. Wheels are round, so matching the rim
outline in both directions fixed it. 35 cars from an evening clip that took no part in the fit then
measured within 0.8% of their wheelbase typically, 34 of them within 2%.
This was done with throwaway scripts and models named by eye; it is not a feature.

What the plugin's readings looked like against speeds taken from the wheels of 42 cars:

- typically 2.4% out (0.9 km/h), worst 7%.
- The detector draws box bottoms 5 to 15 px (of 3840) above the tyres, or down on a hard shadow. From a
  camera 2 m up that moves a car across the road, and its speed with it. The margin now includes this
  (`bottom_error`): 38 of the 42 were inside it, against 28 before.
- The best fit has the road falling about 3% to each side. The plugin assumes a flat road, so its calibration
  was made from a flat-road fit, which gave nearly the same distances.
- The slowing of rightward cars seen earlier was partly the old guessed calibration, the rest real braking.

## Still to prove on the real camera

One drive-past at a known GPS speed, as a check from outside the footage, and full darkness.
