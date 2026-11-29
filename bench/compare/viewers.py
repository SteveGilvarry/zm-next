#!/usr/bin/env python3
"""viewers: simulate people watching live video, from another machine on the LAN.

Each viewer opens one live stream per monitor (a viewer watching a 4-camera
grid holds 4 streams), reads it for --duration seconds, and reports what
arrived: time to first frame, frames per second and bitrate. Run it from a
different machine than the server so the viewers' own CPU isn't measured with
the server's (bench/compare/sample.py runs on the server at the same time).

Modes:
  zms   classic ZoneMinder MJPEG over nph-zms (what the PHP UI's live view and
        montage use). Authenticates via the API login; the password comes from
        ZM_PASS or a prompt, never from the command line.

  hls   zm-api live HLS (/api/v3/live/<id>/hls/live.m3u8). Starts each monitor's
        live session (one shared session per monitor, however many viewers),
        then every viewer polls the playlist and downloads new segments the way
        a player at the live edge does. "fps" is not measured. extinf_ratio is
        playlist-declared media seconds received per wall second since the first
        segment (1.0 = real time, if the server's EXTINF values are right);
        segment_interval_s is the measured time between new segments, to check
        EXTINF against. A session that expires (404) is started again.

  ZM_PASS=... bench/compare/viewers.py zms --base http://192.168.0.61/zm --user admin \\
      --monitors 1,2,3,4 --viewers 4 --duration 120 --scale 50 --maxfps 10
  ZM_PASS=... bench/compare/viewers.py hls --base http://192.168.0.61:8080 --user admin \\
      --monitors 1,2,3,4 --viewers 4 --duration 120
"""

import argparse
import getpass
import http.client
import json
import os
import statistics
import threading
import time
import urllib.error
import urllib.parse
import urllib.request


def zm_token(base: str, user: str, password: str) -> str:
    data = urllib.parse.urlencode({"user": user, "pass": password}).encode()
    with urllib.request.urlopen(base + "/api/host/login.json", data=data, timeout=15) as r:
        j = json.load(r)
    if not j.get("access_token"):
        raise SystemExit(f"login failed: {j}")
    return j["access_token"]


def zmapi_token(base: str, user: str, password: str) -> str:
    req = urllib.request.Request(base + "/api/v3/auth/login", method="POST",
                                 data=json.dumps({"username": user, "password": password}).encode(),
                                 headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=15) as r:
        j = json.load(r)
    token = j.get("access_token") or j.get("accessToken")
    if not token:
        raise SystemExit(f"zm-api login failed: {list(j)}")
    return token


def zmapi_start_live(base: str, token: str, monitor: str) -> None:
    req = urllib.request.Request(f"{base}/api/v3/live/{monitor}/start", method="POST",
                                 data=json.dumps({"enable_hls": True}).encode(),
                                 headers={"Content-Type": "application/json", "Authorization": f"Bearer {token}"})
    try:
        urllib.request.urlopen(req, timeout=15).read()
    except urllib.error.HTTPError as e:
        if e.code != 409:  # 409 = session already running, which is fine
            raise SystemExit(f"start live {monitor}: HTTP {e.code} {e.read()[:200]!r}")


class HlsStream(threading.Thread):
    """Follow one HLS live playlist at the live edge, downloading each new segment once."""

    def __init__(self, playlist_url: str, token: str, duration: float, name: str, restart=None):
        super().__init__(daemon=True)
        self.url, self.token, self.duration, self.name = playlist_url, token, duration, name
        self.restart = restart   # callable that starts the live session again
        self.restarts = 0
        self.arrivals = []
        self.frames = 0          # segments, for the shared summary code
        self.bytes = 0
        self.media_s = 0.0
        self.first_frame_s = None
        self.error = None
        self.elapsed = 0.0

    def get(self, url: str) -> bytes:
        self.last_url = url.rsplit("/", 1)[-1]
        req = urllib.request.Request(url, headers={"Authorization": f"Bearer {self.token}"})
        with urllib.request.urlopen(req, timeout=20) as r:
            return r.read()

    def run(self):
        t0 = time.monotonic()
        seen = set()
        have_init = False
        try:
            while time.monotonic() - t0 < self.duration:
                try:
                    text = self.get(self.url).decode(errors="replace")
                except urllib.error.HTTPError as e:
                    if e.code == 404 and self.restart:
                        self.restart()
                        self.restarts += 1
                        time.sleep(2)
                        continue
                    raise
                target = 2.0
                segs, dur = [], None
                for line in text.splitlines():
                    if line.startswith("#EXT-X-TARGETDURATION:"):
                        target = float(line.split(":", 1)[1])
                    elif line.startswith("#EXT-X-MAP:") and not have_init:
                        uri = line.split('URI="', 1)[1].split('"', 1)[0]
                        self.bytes += len(self.get(urllib.parse.urljoin(self.url, uri)))
                        have_init = True
                    elif line.startswith("#EXTINF:"):
                        dur = float(line.split(":", 1)[1].split(",", 1)[0])
                    elif line and not line.startswith("#") and dur is not None:
                        segs.append((line, dur))
                        dur = None
                if not seen and segs:
                    segs = segs[-1:]  # join at the live edge, like a player
                for uri, d in segs:
                    if uri in seen:
                        continue
                    seen.add(uri)
                    self.bytes += len(self.get(urllib.parse.urljoin(self.url, uri)))
                    self.media_s += d
                    self.frames += 1
                    self.arrivals.append(time.monotonic())
                    if self.first_frame_s is None:
                        self.first_frame_s = time.monotonic() - t0
                time.sleep(max(0.2, target / 2))
        except Exception as e:  # noqa: BLE001
            self.error = f"{e} ({getattr(self, 'last_url', '')})"
        finally:
            self.elapsed = time.monotonic() - t0


class Stream(threading.Thread):
    """Read one MJPEG stream, counting JPEG frames by their start-of-image marker."""

    def __init__(self, url: str, duration: float, name: str):
        super().__init__(daemon=True)
        self.url, self.duration, self.name = url, duration, name
        self.frames = 0
        self.bytes = 0
        self.first_frame_s = None
        self.error = None

    def run(self):
        u = urllib.parse.urlsplit(self.url)
        t0 = time.monotonic()
        try:
            conn = http.client.HTTPConnection(u.hostname, u.port or 80, timeout=30)
            conn.request("GET", u.path + ("?" + u.query if u.query else ""))
            resp = conn.getresponse()
            if resp.status != 200:
                self.error = f"HTTP {resp.status}"
                return
            tail = b""
            while time.monotonic() - t0 < self.duration:
                chunk = resp.read1(65536)
                if not chunk:
                    self.error = self.error or "stream ended"
                    break
                self.bytes += len(chunk)
                buf = tail + chunk
                n = buf.count(b"\xff\xd8\xff")
                if n and self.first_frame_s is None:
                    self.first_frame_s = time.monotonic() - t0
                self.frames += n
                tail = buf[-2:]  # a marker split across reads is counted once
            conn.close()
        except Exception as e:  # noqa: BLE001
            self.error = str(e)
        finally:
            self.elapsed = time.monotonic() - t0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["zms", "hls"])
    ap.add_argument("--base", required=True, help="e.g. http://192.168.0.61/zm")
    ap.add_argument("--user", default="admin")
    ap.add_argument("--monitors", default="1,2,3,4")
    ap.add_argument("--viewers", type=int, default=1)
    ap.add_argument("--duration", type=float, default=60)
    ap.add_argument("--scale", type=int, default=100, help="zms scale percent")
    ap.add_argument("--maxfps", type=float, default=10)
    ap.add_argument("--json", action="store_true", help="print the summary as JSON")
    a = ap.parse_args()

    base = a.base.rstrip("/")
    password = os.environ.get("ZM_PASS") or getpass.getpass(f"password for {a.user}: ")
    monitors = [m.strip() for m in a.monitors.split(",") if m.strip()]

    streams = []
    if a.mode == "hls":
        token = zmapi_token(base, a.user, password)
        for m in monitors:
            zmapi_start_live(base, token, m)
        for v in range(a.viewers):
            for m in monitors:
                streams.append(HlsStream(f"{base}/api/v3/live/{m}/hls/live.m3u8", token, a.duration, f"v{v}-m{m}",
                                         restart=lambda m=m: zmapi_start_live(base, token, m)))
    else:
        token = zm_token(base, a.user, password)
    for v in range(a.viewers if a.mode == "zms" else 0):
        for m in monitors:
            q = urllib.parse.urlencode({"mode": "jpeg", "monitor": m, "scale": a.scale, "maxfps": a.maxfps,
                                        # no "buffer": that makes zms keep an on-disk replay
                                        # buffer per stream (live view doesn't by default)
                                        "connkey": f"{os.getpid() % 100000}{v:03d}{m}",
                                        "token": token})
            streams.append(Stream(f"{base}/cgi-bin/nph-zms?{q}", a.duration, f"v{v}-m{m}"))
    for s in streams:
        s.start()
    for s in streams:
        s.join()

    ok = [s for s in streams if s.frames]
    if a.mode == "hls":
        ratios = [s.media_s / max(1e-6, s.elapsed - s.first_frame_s) for s in ok if s.first_frame_s is not None]
        intervals = [(s.arrivals[-1] - s.arrivals[0]) / (len(s.arrivals) - 1) for s in ok if len(s.arrivals) > 2]
    fps = [s.frames / s.elapsed for s in ok]
    ttff = [s.first_frame_s for s in ok if s.first_frame_s is not None]
    total_mbit = sum(s.bytes for s in streams) * 8 / 1e6 / a.duration
    summary = {
        "mode": a.mode, "viewers": a.viewers, "monitors": monitors, "streams": len(streams),
        "streams_ok": len(ok), "scale": a.scale, "maxfps": a.maxfps, "duration_s": a.duration,
        "fps_median": (round(statistics.median(fps), 2) if fps else 0) if a.mode == "zms" else None,
        "fps_min": (round(min(fps), 2) if fps else 0) if a.mode == "zms" else None,
        "extinf_ratio_median": round(statistics.median(ratios), 3) if a.mode == "hls" and ratios else None,
        "segment_interval_s_median": round(statistics.median(intervals), 2) if a.mode == "hls" and intervals else None,
        "session_restarts": sum(getattr(s, "restarts", 0) for s in streams),
        "ttff_median_s": round(statistics.median(ttff), 3) if ttff else None,
        "ttff_max_s": round(max(ttff), 3) if ttff else None,
        "total_mbit_s": round(total_mbit, 2),
        # A stream that ends before --duration is a failure even if it delivered frames.
        "streams_ended_early": sum(1 for s in streams if s.elapsed < a.duration - 2),
        "shortest_stream_s": round(min(s.elapsed for s in streams), 1),
        "errors": sorted({s.error for s in streams if s.error}),
        "failed_streams": sorted(f"{s.name}: {s.error}" for s in streams if s.error)[:8],
    }
    if a.json:
        print(json.dumps(summary))
    else:
        for k, v in summary.items():
            print(f"{k:14} {v}")


if __name__ == "__main__":
    main()
