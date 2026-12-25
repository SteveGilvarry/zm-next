// Checks the solver inside tools/speed_calibration.html against a simulated camera.
// Usage: node tools/test_speed_calibration.mjs
import { readFileSync } from 'node:fs';
import assert from 'node:assert/strict';

const html = readFileSync(new URL('./speed_calibration.html', import.meta.url), 'utf8');
const src = html.match(/<script id="solver">([\s\S]*?)<\/script>/)[1];
const Solver = new Function(`${src}; return RoadSolver;`)();

// A wide (equidistant) lens 3 m up, tilted 12 degrees down, looking `angle` degrees off
// straight across the road. Road x runs along it, y away from the camera.
function camera(angle, w = 3840, h = 2160, f = 2100, height = 3, tilt = 12) {
  const a = angle*Math.PI/180, t = tilt*Math.PI/180;
  return ([X, Y]) => {
    const x = X*Math.cos(a) - Y*Math.sin(a), z = X*Math.sin(a) + Y*Math.cos(a), y = height;
    const y2 = y*Math.cos(t) - z*Math.sin(t), z2 = y*Math.sin(t) + z*Math.cos(t), r = Math.hypot(x, y2), th = Math.atan2(r, z2);
    const p = [w/2 + f*th*x/r, h/2 + f*th*y2/r];
    return th < 1.4 && p[0] > 0 && p[0] < w && p[1] > 0 && p[1] < h ? p : null;
  };
}
const dist = (a, b) => Math.hypot(a[0]-b[0], a[1]-b[1]);

let checks = 0;
for (const angle of [0, -35, 45, 65]) {
  const see = camera(angle), seen = [];
  for (let x = -40; x <= 60; x += 1) for (const y of [5, 8, 12]) if (see([x, y])) seen.push([x, y]);
  const at = y => { const r = seen.filter(p => p[1] === y && Math.abs(p[0]) < 25); return [r[0], r[Math.floor(r.length/2)], r[r.length-1]]; };
  const points = [5, 8, 12].flatMap(at).map(road => ({ road, image: see(road) }));
  const kerb = seen.filter(p => p[1] === 12 && Math.abs(p[0]) < 25).map(see);
  const input = { frame: [3840, 2160], points, straight_lines: [kerb] };
  const fit = Solver.solve(input);
  assert.ok(!fit.error, `${angle}: ${fit.error}`);
  const inside = seen.filter(p => p[0] > Math.min(...at(8).map(q => q[0])) && p[0] < Math.max(...at(8).map(q => q[0])) && p[1] === 8);
  for (const p of inside) { assert.ok(dist(fit.toRoad(see(p)), p) < 0.25, `${angle}: ${p} -> ${fit.toRoad(see(p))}`); checks++; }

  // The metres survive being turned to run along the road, whichever way the map was up.
  const turned = points.map(p => ({ image: p.image, road: [p.road[1]+100, 40-p.road[0]] })), f2 = Solver.solve({ ...input, points: turned });
  const aligned = Solver.align(turned, f2, [see(at(8)[0]), see(at(8)[2])]);
  for (let i = 0; i < points.length; i++) { assert.ok(Math.abs(aligned[i].road[0]-(points[i].road[0]-points[0].road[0])) < 0.3, `${angle}: along, point ${i}`); checks++; }

  // One wrong distance is pinned on the right point, and good points are left alone.
  assert.equal(Solver.suspect(input, fit), null, `${angle}: suspected a good point`);
  for (let i = 0; i < points.length; i++) {
    const wrong = structuredClone(input); wrong.points[i].road[0] += 2;
    const s = Solver.suspect(wrong, Solver.solve(wrong));
    assert.equal(s?.index, i, `${angle}: point ${i} is wrong, blamed ${JSON.stringify(s)}`); checks++;
  }
}

// From the owner's car: six moments each way with clicks a pixel or so out, and the road
// width clicked a little askew and measured 1% long. Distances both along and across the
// road have to come out right; the car alone gives only the first.
let seed = 3;
const random = () => (seed = seed*16807 % 2147483647) / 2147483647, off = () => 1.5*Math.sqrt(-2*Math.log(random()))*Math.cos(2*Math.PI*random());
const click = p => p.map(v => v + off());
for (const [angle, height, tilt] of [[0, 3, 12], [35, 1.95, 3], [-35, 3, 12], [45, 3, 12], [65, 3, 12]]) {
  const see = camera(angle, 3840, 2160, 2195, height, tilt), shots = [], base = 2.7;
  const near = (y, margin) => { const x = []; for (let v = -60; v < 80; v += 0.25) if (see([v-margin, y]) && see([v+margin, y])) x.push(v); return x.sort((a, b) => Math.abs(a)-Math.abs(b)).slice(0, 48).sort((a, b) => a-b); };
  for (const [y, way] of [[6.5, -1], [10, 1]]) { const x = near(y, 1.4); for (let i = 0; i < 6; i++) { const at = x[Math.round((x.length-1)*i/5)]; shots.push({ front: click(see([at+way*base/2, y])), rear: click(see([at-way*base/2, y])) }); } }
  const x = near(6, 0.5).find(v => see([v, 6]) && see([v+0.3, 12])), input = { frame: [3840, 2160], wheelbase: base, shots };
  const alone = Solver.fromCar(input), car = Solver.fromCar({ ...input, across: { a: click(see([x, 6])), b: click(see([x+0.3, 12])), metres: 6.06 } });
  assert.ok(!car.error && car.error_pct < 3, `${angle}: ${car.error || car.error_pct}`);
  assert.ok(alone.error_pct > car.error_pct, `${angle}: claims ${alone.error_pct}% without the road width`);
  assert.equal(car.odd, -1, `${angle}: suspected a good moment`);
  const fit = Solver.solve({ frame: [3840, 2160], points: car.points });
  for (const y of [6.5, 8, 10]) { const v = near(y, 0.5), a = v[0], b = v[v.length-1], d = dist(fit.toRoad(see([a, y])), fit.toRoad(see([b, y])))/(b-a); assert.ok(Math.abs(d-1) < 0.02, `${angle}: along at ${y}: ${d}`); checks++; }
  const w = dist(fit.toRoad(see([x, 7])), fit.toRoad(see([x, 11])))/4; assert.ok(Math.abs(w-1) < 0.08, `${angle}: across: ${w}`); checks++;
  const wrong = structuredClone(input); wrong.shots[7].rear[0] += 60;
  assert.equal(Solver.fromCar({ ...wrong, across: { a: see([x, 6]), b: see([x+0.3, 12]), metres: 6.01 } }).odd, 7, `${angle}: did not name the bad moment`); checks++;
}
assert.ok(Solver.fromCar({ frame: [3840, 2160], wheelbase: 2.7, shots: [] }).error);
assert.ok(Solver.solve({ frame: [10, 10], points: [] }).error);
assert.ok(Solver.solve({ frame: [3840, 2160], points: [0, 1, 2, 3, 4].map(i => ({ image: [i*100, 500], road: [i, 0] })) }).error);
console.log(`speed_calibration: ${checks} checks passed`);
