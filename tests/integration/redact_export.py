#!/usr/bin/env python3
"""zm-redact on made-up recordings, through the built plugins.

mean_box.onnx "finds" one person, 10 by 10 pixels at the top left of the model's
input, and is as sure of it as the picture is bright. So a recording that starts
dark has someone in it whom the detector misses at first. picky_box.onnx does the
same, but fails on a red picture.

Usage: redact_export.py <build dir>. Skips without ffmpeg or an ONNX Runtime build.
"""
import json
import pathlib
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile

BUILD = pathlib.Path(sys.argv[1]).resolve()
DATA = pathlib.Path(__file__).resolve().parents[2] / "plugins/detect_onnx/tests/data"
MODEL = DATA / "mean_box.onnx"
SIZE, FPS = 1280, 10   # the person is 20 by 20 pixels at this size
failures = 0


def check(ok, what):
    global failures
    print(("  PASS: " if ok else "  FAIL: ") + what)
    failures += not ok


def ffmpeg(*args):
    subprocess.run(["ffmpeg", "-y", "-v", "error", *map(str, args)], check=True)


def run(job, exe=BUILD / "zm-redact", **more):
    """Runs a job. Returns the last line it printed."""
    out = subprocess.run([exe, "-"], input=json.dumps({**job, **more}), text=True,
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


def region(file, x, y, side, frame):
    """The brightness of the pixels of a square on one frame."""
    return list(subprocess.run(["ffmpeg", "-v", "error", "-i", file, "-vf",
                                f"select=eq(n\\,{frame}),crop={side}:{side}:{x}:{y},format=gray", "-frames:v", "1", "-f", "rawvideo", "-"],
                               stdout=subprocess.PIPE, check=True).stdout)


def with_names(file, names):
    """A model file that also says what its classes are, as Ultralytics writes it."""
    entry = b"\x0a\x05names\x12" + bytes([len(names)]) + names.encode()
    file.write_bytes(MODEL.read_bytes() + b"\x72" + bytes([len(entry)]) + entry)
    return {"model_path": str(file), "input_size": 640}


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

    end = run(job, cover=["people"], keep=[1])
    check("nothing is covered" in end["result"].get("warning", ""), f"it warns when that leaves nothing covered: {end}")

    busy = tmp / "busy.mp4"
    SOURCE = f"testsrc2=s={SIZE}x{SIZE}:r={FPS}"
    ffmpeg("-f", "lavfi", "-i", SOURCE + ":d=6", "-vf", "lutyuv=y=val/2+90,setsar=4/3", "-c:v", "libx264", "-pix_fmt", "yuv420p", busy)

    print("[4] pixelate")
    end = run(job, input=str(busy), style="pixelate", cover=["people", "faces"], regions=[[[50, 50], [75, 50], [75, 75], [50, 75]]])
    check(end["event"] == "done", f"it finishes: {end}")
    copy = out / end["result"]["file"]
    before = statistics.pstdev(region(busy, 3, 3, 16, 30))
    after = region(copy, 3, 3, 16, 30)
    check(before > 8 and statistics.pstdev(after) < 3 and min(after) > 40, f"it is one flat block, not black ({before} {after[:8]})")
    check(max(region(copy, 800, 800, 16, 30)) < 10, "the privacy zone is black")
    check(streams(copy)["streams"][0]["sample_aspect_ratio"] == "4:3", "the pixels keep their shape")

    print("[5] the names in the model count")
    objects = with_names(tmp / "named.onnx", "{0: 'Car', 1: 'person'}")
    end = run(job, task="preview", output_dir=str(tmp / "preview"), input=str(busy), objects=objects)
    check(end["event"] == "done" and [t["kind"] for t in end["result"]["tracks"]] == ["vehicle"], f"class 0 is a car: {end}")
    for more in {"class_names": ["person", "car"]}, {"class_names": ["car", "person", "dog"]}:
        end = run(job, input=str(busy), objects={**objects, **more})
        check(end["event"] == "error" and "class_names" in end["message"], f"other names than the model's: {end}")
    end = run(job, input=str(busy), objects=with_names(tmp / "cats.onnx", "{0: 'cat', 1: 'dog'}"))
    check(end["event"] == "error" and "doesn't find people" in end["message"], f"no people among them: {end}")

    print("[6] pictures the detector or the decoder fails on")
    picky = {"model_path": str(DATA / "picky_box.onnx"), "input_size": 640}
    for bad in 3, 15:
        red = tmp / f"red{bad}.mp4"
        ffmpeg("-f", "lavfi", "-i", SOURCE + ":d=8", "-f", "lavfi", "-i", f"color=c=red:s={SIZE}x{SIZE}:r={FPS}:d=8", "-filter_complex",
               f"[0][1]overlay=enable='between(n,40,{39 + bad})',format=yuv420p", "-c:v", "libx264", red)
        end = run(job, input=str(red), objects=picky)
        if bad == 3:
            check(end["event"] == "done" and end["result"]["unchecked_frames"] == end["result"]["frames_covered_whole"] == 3, f"it says so: {end}")
            check([max(region(out / end["result"]["file"], 600, 600, 16, n)) < 10 for n in (39, 40, 42, 43)] == [False, True, True, False],
                  "those pictures are covered whole")
        else:
            check(end["event"] == "error" and "could not look at 15 of 80" in end["message"], f"too many: {end}")
    whole = tmp / "whole.avi"
    ffmpeg("-f", "lavfi", "-i", SOURCE + ":d=8", "-c:v", "mjpeg", "-q:v", "5", whole)
    for bad in 3, 15:
        data = bytearray(whole.read_bytes())
        at = 0
        for n in range(20 + bad):
            at = data.index(b"\xff\xd8\xff", at + 1)
            if n >= 20:
                data[at:at + 400] = bytes(400)
        damaged = tmp / f"damaged{bad}.avi"
        damaged.write_bytes(data)
        end = run(job, input=str(damaged))
        if bad == 3:
            check(end["event"] == "done" and (end["result"]["frames"], end["result"]["lost_frames"]) == (77, 3), f"it says how many are lost: {end}")
        else:
            check(end["event"] == "error" and "only 65 of 80" in end["message"], f"too many: {end}")

    print("[7] uneven recordings")
    for name, pts in {"a long pause": "N*100+gte(N\\,20)*25000", "pictures a millisecond apart": "floor(N/3)*300+mod(N\\,3)"}.items():
        uneven = tmp / "uneven.mkv"
        ffmpeg("-f", "lavfi", "-i", f"color=c=0xc0c0c0:s={SIZE}x{SIZE}:r={FPS}:d=1", "-f", "lavfi", "-i", SOURCE + ":d=3",
               "-filter_complex", f"[0][1]concat=n=2,settb=1/1000,setpts={pts},format=yuv420p", "-fps_mode", "passthrough",
               "-enc_time_base", "1:1000", "-c:v", "libx264", "-bf", "0", uneven)
        end = run(job, input=str(uneven))
        check(end["event"] == "done" and end["result"]["frames"] == 40, f"{name}: {end}")
    cut = tmp / "cut.mp4"
    ffmpeg("-ss", "2.5", "-i", busy, "-c", "copy", cut)
    end = run(job, input=str(cut))
    check(end["event"] == "done" and end["result"]["frames"] == 35, f"pictures cut off the start stay out: {end}")
    late = tmp / "late.mkv"
    ffmpeg("-itsoffset", "2", "-i", busy, "-f", "lavfi", "-i", "sine=d=8", "-c:v", "copy", "-c:a", "aac", late)
    end = run(job, input=str(late), sound=True)
    sound = streams(out / end["result"]["file"])["streams"][1]
    length = int(sound["nb_frames"]) * 1024 / int(sound["sample_rate"])
    check(5.8 < length < 6.2, f"sound from before the first picture stays out: {length} seconds")

    print("[8] a copy that is not covered does not pass")
    # The program beside plugins of which privacy_mask is another one, that hands every picture on as it is.
    tree = tmp / "tree"
    (tree / "plugins/privacy_mask").mkdir(parents=True)
    exe = pathlib.Path(shutil.copy2(BUILD / "zm-redact", tree))
    for plugin in (BUILD / "plugins").iterdir():
        if plugin.is_dir() and plugin.name != "privacy_mask":
            (tree / "plugins" / plugin.name).symlink_to(plugin)
    library = next(p for p in (BUILD / "plugins/privacy_mask").glob("privacy_mask.*") if p.suffix in (".so", ".dylib"))
    shutil.copy2(BUILD / f"plugins/tracker/tracker{library.suffix}", tree / "plugins/privacy_mask" / library.name)
    for style in "solid", "pixelate":
        end = run(job, exe=exe, input=str(busy), style=style)
        check(end["event"] == "error" and "the copy shows something" in end["message"], f"{style}: {end}")
    # And one that follows a wrong plan: the scan says that nobody is there after a while.
    end = run(job, task="preview", output_dir=str(tmp / "preview"), scan_file=str(scan), input=str(busy))
    wrong = json.loads(scan.read_text())
    wrong["looks"] = wrong["looks"][:1]
    scan.write_text(json.dumps(wrong))
    # In one place: they are covered in a second copy.
    end = run(job, scan_file=str(scan), input=str(busy))
    check(end["event"] == "done" and end["result"]["second_look_found"] == 1, f"someone missed: {end}")
    check(max(luma(out / end["result"]["file"], 8, 8)) < 30, "they are covered throughout")
    # In a new place every second, the job fails.
    moving = tmp / "moving.mp4"
    ffmpeg("-f", "lavfi", "-i", f"color=c=white:s={SIZE}x{SIZE}:r={FPS}:d=6", "-vf", "fade=in:d=6", "-c:v", "libx264", "-pix_fmt", "yuv420p", moving)
    end = run(job, task="preview", output_dir=str(tmp / "preview"), scan_file=str(scan), input=str(moving), objects=picky)
    wrong = json.loads(scan.read_text())
    wrong["looks"] = wrong["looks"][:1]
    scan.write_text(json.dumps(wrong))
    end = run(job, scan_file=str(scan), input=str(moving), objects=picky)
    check(end["event"] == "error" and "still finds someone" in end["message"], f"a wrong plan: {end}")
    check(not list(out.iterdir()), "and nothing is left behind, not even the last job's copy")

    print("[9] stopping it, and nobody to tell")
    work = subprocess.Popen([BUILD / "zm-redact", "-"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    work.stdin.write(json.dumps({**job, "input": str(busy)}).encode())
    work.stdin.close()
    for line in work.stdout:
        if json.loads(line).get("stage") == "mask":
            break
    names = [p.name for p in (out / "work").rglob("*") if p.is_file()]
    work.send_signal(signal.SIGTERM)
    check(work.wait(10) == 128 + signal.SIGTERM and not list(out.iterdir()), f"nothing is left when it is stopped (there was {names})")
    if pathlib.Path("/dev/full").exists():
        with open("/dev/full", "w") as full:
            code = subprocess.run([BUILD / "zm-redact", "-"], input=json.dumps(job), text=True, stdout=full, stderr=subprocess.DEVNULL, timeout=60).returncode
        check(code != 0 and not list(out.iterdir()), f"no copy when the result can't be told ({code})")

    print("[10] no copy when something is wrong")
    shutil.rmtree(out, ignore_errors=True)
    end = run(job, task="preview", output_dir=str(tmp / "preview"), scan_file=str(scan))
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
    small = tmp / "small.ts"
    ffmpeg("-f", "lavfi", "-i", f"testsrc2=s=640x480:r={FPS}:d=3", "-c:v", "libx264", "-pix_fmt", "yuv420p", small)
    large = tmp / "large.ts"
    ffmpeg("-f", "lavfi", "-i", f"testsrc2=s=480x640:r={FPS}:d=3", "-c:v", "libx264", "-pix_fmt", "yuv420p", large)
    changes = tmp / "changes.ts"
    changes.write_bytes(small.read_bytes() + large.read_bytes())
    marked = tmp / "marked.mp4"
    ffmpeg("-i", busy, "-c", "copy", "-bsf:v", "h264_metadata=display_orientation=insert:rotate=90", marked)
    listing = tmp / "listing.mp4"
    listing.write_text(f"ffconcat version 1.0\nfile {busy.name}\n")
    wanted = {"a recording that changes size": "changes size", "a recording whose video says to turn it": "turns or flips"}
    for name, more in {
        "a recording that changes size": {"input": str(changes)},
        "a recording whose video says to turn it": {"input": str(marked)},
        "a list that names another file": {"input": str(listing)},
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
        check(wanted.get(name, "") in end["message"], "the message says why")
        if name == "a model that does not load":
            check("can't be used" in end["message"] and len(end["message"]) > 50, "the message has the model's own reason")
        check(not out.exists() or not list(out.iterdir()), "and nothing is left behind")

sys.exit(1 if failures else 0)
