#!/usr/bin/env python3
"""zm-redact on made-up recordings, through the built plugins.

mean_box.onnx "finds" one person, 10 by 10 pixels at the top left of the model's
input, and is as sure of it as the picture is bright. So a recording that starts
dark has someone in it whom the detector misses at first.

Usage: redact_export.py <build dir>. Skips without ffmpeg or an ONNX Runtime build.
"""
import json
import pathlib
import shutil
import subprocess
import sys
import tempfile

BUILD = pathlib.Path(sys.argv[1]).resolve()
MODEL = pathlib.Path(__file__).resolve().parents[2] / "plugins/detect_onnx/tests/data/mean_box.onnx"
SIZE, FPS = 1280, 10   # the person is 20 by 20 pixels at this size
failures = 0


def check(ok, what):
    global failures
    print(("  PASS: " if ok else "  FAIL: ") + what)
    failures += not ok


def ffmpeg(*args):
    subprocess.run(["ffmpeg", "-y", "-v", "error", *map(str, args)], check=True)


def run(job, **more):
    """Runs a job. Returns the last line it printed."""
    out = subprocess.run([BUILD / "zm-redact", "-"], input=json.dumps({**job, **more}), text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
    lines = [json.loads(line) for line in out.stdout.splitlines()]
    check((out.returncode == 0) == (lines[-1]["event"] == "done"), "the exit code agrees with the last line")
    check(any(line["event"] == "progress" for line in lines) or out.returncode, "it reports progress")
    return lines[-1]


def luma(file, x, y):
    """The brightness of one pixel on every frame, averaged over 4 by 4."""
    raw = subprocess.run(["ffmpeg", "-v", "error", "-i", file, "-vf", f"crop=4:4:{x}:{y},format=gray", "-f", "rawvideo", "-"],
                         stdout=subprocess.PIPE, check=True).stdout
    return [sum(raw[i:i + 16]) / 16 for i in range(0, len(raw), 16)]


def streams(file):
    out = subprocess.run(["ffprobe", "-v", "error", "-show_streams", "-show_format", "-of", "json", file],
                         stdout=subprocess.PIPE, text=True, check=True).stdout
    return json.loads(out)


if not shutil.which("ffmpeg") or not (BUILD / "zm-redact").exists():
    print("SKIP: ffmpeg or zm-redact not found")
    sys.exit(0)
if not list((BUILD / "plugins/detect_onnx").glob("detect_onnx.*")):
    print("SKIP: detect_onnx is not built")
    sys.exit(0)

with tempfile.TemporaryDirectory() as tmp:
    tmp = pathlib.Path(tmp)
    clip = tmp / "event.mp4"
    # Four dark seconds, then four bright ones, with B-frames and sound, and a name that must not get out.
    ffmpeg("-f", "lavfi", "-i", f"color=c=0x141414:s={SIZE}x{SIZE}:r={FPS}:d=4",
           "-f", "lavfi", "-i", f"color=c=0xc0c0c0:s={SIZE}x{SIZE}:r={FPS}:d=4",
           "-f", "lavfi", "-i", "sine=d=8", "-filter_complex", "[0][1]concat=n=2:v=1[v]", "-map", "[v]", "-map", "2",
           "-c:v", "libx264", "-bf", "2", "-pix_fmt", "yuv420p", "-c:a", "aac",
           "-metadata", "title=Front door", "-metadata", "location=-37.8-144.9/", clip)
    before = clip.read_bytes()
    out = tmp / "out"
    job = {"task": "export", "input": str(clip), "output_dir": str(out), "cover": ["people"],
           "objects": {"model_path": str(MODEL), "input_size": 640}, "threads": 2}

    print("[1] people are covered, also before the detector sees them")
    end = run(job, regions=[[[50, 50], [75, 50], [75, 75], [50, 75]]])
    check(end["event"] == "done", f"it finishes: {end}")
    copy = out / end["result"]["file"]
    corner, middle, zone = luma(copy, 8, 8), luma(copy, 200, 200), luma(copy, 800, 800)
    check(len(corner) == 8 * FPS == end["result"]["frames"], f"every picture is in the copy ({len(corner)})")
    check(max(corner[4 * FPS:]) < 30, "covered while the detector sees it")
    check(max(corner[21:4 * FPS]) < 10 < min(corner[:15]), f"covered for two seconds before that, and not at the start {corner[:40]}")
    check(min(middle[4 * FPS + 5:]) > 150, "the rest of the picture is still there")
    check(max(zone) < 10, "the privacy zone is covered throughout")
    facts = streams(copy)
    check(len(facts["streams"]) == 1, "there is no sound")
    check("Front door" not in json.dumps(facts) and "-37.8" not in json.dumps(facts), "the names stay out")
    check(b"Front door" not in copy.read_bytes(), "nowhere in the file")
    check([p.name for p in out.iterdir()] == [copy.name], "nothing else is left behind")
    check(clip.read_bytes() == before, "the original is as it was")
    model = end["result"]["models"]["objects"]
    check(len(model["sha256"]) == 64 and model["format"] == "nms_free", f"the result names the model and its kind: {model}")

    print("[2] sound when asked for")
    end = run(job, sound=True)
    check([s["codec_type"] for s in streams(out / end["result"]["file"])["streams"]] == ["video", "audio"], "there is sound")

    print("[3] a preview, then a copy that keeps one track")
    scan = tmp / "scan.json"
    end = run(job, task="preview", output_dir=str(tmp / "preview"), scan_file=str(scan))
    tracks = end["result"]["tracks"]
    check([t["number"] for t in tracks] == [1] and tracks[0]["kind"] == "person", f"it numbers the one person: {tracks}")
    check((tmp / "preview" / tracks[0]["frames"][0]).read_bytes()[:2] == b"\xff\xd8", "and shows them on a JPEG")
    end = run(job, keep=[1], scan_file=str(scan))
    check(min(luma(out / end["result"]["file"], 8, 8)[4 * FPS + 5:]) > 150, "the kept person shows")
    check([(k["number"], k["shown"] > 0.9) for k in end["result"]["kept"]] == [(1, True)], f"and the result says so: {end}")
    end = run(job, keep=[2], scan_file=str(scan))
    check(end["event"] == "error" and "no track 2" in end["message"], "a number that does not exist is an error")

    print("[4] pixelate")
    end = run(job, style="pixelate", cover=["people", "faces"])
    check(end["event"] == "done", f"it finishes: {end}")

    print("[5] no copy when something is wrong")
    shutil.rmtree(out)
    broken = tmp / "broken.onnx"
    # One more byte at the end is an unknown field to protobuf: another file that still loads.
    changed = tmp / "changed.onnx"
    changed.write_bytes(MODEL.read_bytes() + b"\x98\x06\x01")
    broken.write_bytes(b"not a model")
    other = tmp / "other.mp4"
    ffmpeg("-i", clip, "-c", "copy", "-t", "5", other)
    turned = tmp / "turned.mp4"
    ffmpeg("-display_rotation", "90", "-i", clip, "-c", "copy", turned)
    flipped = tmp / "flipped.mp4"   # by a matrix whose angle is 0
    ffmpeg("-display_vflip", "-i", clip, "-c", "copy", flipped)
    for name, more in {
        "a model that does not load": {"objects": {"model_path": str(broken)}},
        "a model that is not there": {"objects": {"model_path": str(tmp / "none.onnx")}},
        "no model": {"objects": None},
        "a model that knows no people": {"objects": {"model_path": str(MODEL), "class_names": ["cat", "dog"]}},
        "a recording that is not there": {"input": str(tmp / "none.mp4")},
        "something that is not a recording": {"input": str(broken)},
        "another recording than the preview's": {"input": str(other), "scan_file": str(scan)},
        "another model than the preview's": {"objects": {"model_path": str(changed)}, "scan_file": str(scan)},
        "a recording that players turn": {"input": str(turned)},
        "a recording that players flip": {"input": str(flipped)},
        "nothing found": {"cover": ["vehicles"]},
        "nothing to cover": {"cover": []},
        "something unknown to cover": {"cover": ["dogs"]},
    }.items():
        end = run(job, **more)
        check(end["event"] == "error" and end["message"], f"{name}: {end.get('message')}")
        if name == "a model that does not load":
            check("can't be used" in end["message"] and len(end["message"]) > 50, "the message has the model's own reason")
        check(not out.exists() or not list(out.iterdir()), "and nothing is left behind")

sys.exit(1 if failures else 0)
