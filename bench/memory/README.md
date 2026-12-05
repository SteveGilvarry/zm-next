# Memory: zmc vs zm-core

`zmc_vs_zmcore.sh` runs ZoneMinder's `zmc` and zm-next's `zm-core` against the same RTSP camera
doing the same job, and prints memory side by side. zm-next is meant to replace zmc per monitor,
so it should not cost more memory than zmc for equivalent work.

Linux only: it reads `/proc/<pid>/smaps_rollup`. macOS accounts memory differently and ZoneMinder
isn't deployed there, so numbers from a Mac aren't comparable.

## What runs

| Run | Job |
|---|---|
| zmc | ZoneMinder monitor: Ffmpeg over RTSP/TCP, 1920x1080, 32-bit colour, capture always, motion analysis always (one full-frame Active zone, Blobs), record on motion, default image/pre/post buffers |
| zm-core 1080p | `capture_rtsp_multi` → `store` (event, trigger on motion) + `decode_ffmpeg` (gray, full res) → `motion_gate` |
| zm-core 720p | same, decode scaled to 720p (the usual substream-style setup) |
| zm-core 720p + YOLO | same, RGB24, plus `detect_onnx` on CPU (only with `MODEL=`) |

The camera is `mediamtx` serving a looping 1080p25 H.264 clip. The default clip is a generated test
pattern with a moving white box so both engines see motion and record.

## Run

```bash
sudo systemctl stop zoneminder
sudo DURATION=180 MODEL=bench/models/yolo26n.onnx bench/memory/zmc_vs_zmcore.sh
sudo ASSERT=1 bench/memory/zmc_vs_zmcore.sh   # exit 1 if zm-core 1080p PSS > zmc PSS
```

Needs `ffmpeg`, `mediamtx`, the `mysql` client, ZoneMinder 1.38+ installed from packages
(credentials from `/etc/zm/zm.conf`), and a zm-next build (`ZMNEXT_BUILD`, default `build/`).
The script adds a temporary monitor named `zm-membench` and removes it, its events and its
shared-memory file on exit.

## Reading the numbers

- **PSS** is the fairest single number: shared libraries are split across the processes using
  them. Compare this first.
- **USS** is what killing the process frees.
- **/dev/shm segment** is listed separately. zmc's `zm.mmap.<id>` holds its image buffers; PSS only
  counts the pages actually touched. zm-core has had no shared-memory segment since 2026-09-15, so
  its column reads 0.
- **Work done** shows both engines were really recording, not idling.

Results: not run yet. Paste the table here with the date, ZoneMinder version, zm-next commit and
hardware when it has been run.
