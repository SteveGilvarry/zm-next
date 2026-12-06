# Classic ZoneMinder vs zm-api / zm-next

Scripts behind the "Classic ZoneMinder vs zm-api and zm-next" section of `docs/Performance.md`.
Linux server with ZoneMinder (the stream-socket fork, so zm-api can take over), zm-api, a zm-next
build, sudo, and a second machine on the LAN for viewers.

| Script | Runs on | What it does |
|---|---|---|
| `sample.py` | server (sudo) | Per process group (zmc, zms, Perl daemons, web, db, zm-api, zm-core) CPU and PSS, plus system CPU and network, every N s. CSV + medians. |
| `viewers.py` | viewer machine | N viewers of a camera grid. `zms`: classic MJPEG via nph-zms. `hls`: zm-api live HLS at the live edge. Reports fps or real-time ratio, first-frame time, bitrate, streams that ended early. Password from `ZM_PASS` or a prompt. |
| `run_viewers.sh` | viewer machine | `sample.py` on the server (over ssh) while `viewers.py` runs, for each viewer count. `MODE=zms|hls`, `TAG`. |
| `run_classic_motion.sh` | server | Live cameras: turns motion analysis on (Decoding/Analysing/Recording), samples, counts events and alarms, restores settings. `SERVICE=zoneminder|zm-api`. |
| `mediamtx-replay.yml` | server | Replays recorded clips as `rtsp://127.0.0.1:8554/replayN`, stream copy, looping, real time. |
| `run_replay.sh` | server | Replay monitors (Id > 100, copies of the real ones pointed at mediamtx) with the real cameras' capture off. `ENGINE=zmc|zmnext` (zmnext = `UseZmNext=1`, zm-api's generated pipeline), `MODE=capture|motion`, `DECODING`. Samples CPU/memory/GPU; restores every monitor's settings. |
| `run_zmnext_replay.sh` | server | zm-core workers run directly on the replays with hand-written pipelines: `TIER=capture|cpu-motion|nvdec-motion|cuda-detect`. |
| `evcount.py` | server | Subscribes to events only on zm-next worker sockets and counts EVENTs by code and type; `--log DIR` also writes a timeline of every event. |
| `run_motion_agreement.sh` | server (sudo) | Replays clips once to a zmc replay monitor (full-frame zone) and to one zm-core worker per gate setting at the same time, logs both against the wall clock, restores the monitor. Uses port 8654, since ZoneMinder's `zm_rtsp_server` may hold 8554. |
| `agree.py` | server | Scores a `run_motion_agreement.sh` run: per clip and gate setting, seconds and episodes of motion against zmc. |
| `gate_sim.py` | server | Replays gate decisions offline from a `ZM_GATE_DUMP` file (per-frame difference histogram and full-frame detections, CUDA) and scores fixed, persistent and self-tuning settings against zmc and against moving objects; `--events` scores real workers' logs instead. |
| `run_zmc_sweep.sh` | server (sudo) | Several zmc replay monitors on one replay, each with its own zone and blend settings (`SETS="101:thr=40 102:blob=0.2"`), to tune zmc against a reference; restores every monitor and zone. Score with `gate_sim.py --zmc-sweep`. |
| `install_zmnext_opt.sh` | server | Installs a build self-contained under `/opt/zm-next` (binary, plugins, libraries with `$ORIGIN` runpaths, model) for zm-api to spawn. |

Recording clips from the cameras: `ffmpeg -rtsp_transport tcp -i <camera url> -t 900 -c copy -an clip.mp4`
(or concatenate a monitor's own passthrough recordings when the camera refuses another session).

Things that invalidated early runs, worth avoiding:

- Don't request a zms replay buffer (`buffer=`): zms spools every frame to
  `/var/cache/zoneminder/temp` and fills the disk. The PHP UI sends `buffer=0`.
- Compare live cameras only back to back: frame rate and bitrate drop at dusk.
- Under zm-api takeover, zmc runs as the zm-api service user: zms (www-data) needs that group to read
  zmc's shared memory, and `/var/log/zm` must be group-writable for zmc's logs.
- zm-api's default per-IP rate limit throttles a single machine playing many HLS viewers.
