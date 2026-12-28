#!/usr/bin/env python3
"""The plugin dev kit, used the way a plugin author would use it.

Installs the dev kit from the build tree into a prefix of its own, copies the
template plugin out of it, and builds that copy against the prefix alone: no
path into the zm-next source or build tree is given to it. Then:

  * the build leaves a complete plugin folder: library, plugin.json, schema
  * plugin.json has the kind, the schema's version, the vendor and the plugin
    ABI of the installed header
  * the schema check target passes, and the checker fails a schema that names a
    setting the source never reads
  * (not on Windows) installed beside a copy of zm-core, the plugin is listed as
    third_party, and in a pipeline fed from a file it counts the detections a
    second out-of-tree plugin publishes and its totals come back through the host

Usage: devkit_template.py <build_dir> <source_dir> <cmake> <config> [-D... for the plugin builds]
"""

from __future__ import annotations

import json
import pathlib
import shutil
import subprocess
import sys
import tempfile
import time

EXT = {"darwin": ".dylib", "win32": ".dll"}.get(sys.platform, ".so")
failures: list[str] = []


def check(ok: bool, what: str) -> None:
    print(("  PASS: " if ok else "  FAIL: ") + what)
    if not ok:
        failures.append(what)


def run(cmd: list, what: str, **kw) -> subprocess.CompletedProcess:
    out = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, timeout=240, **kw)
    if out.returncode != 0:
        check(False, f"{what} (exit {out.returncode})\n{(out.stdout + out.stderr)[-3000:]}")
    return out


def main() -> int:
    build, source, cmake, config = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]).resolve(), sys.argv[3], sys.argv[4]
    extra = sys.argv[5:]

    # Not TemporaryDirectory: on Windows the compiler's PDB server can still hold
    # the build folder when the test ends, and a failed clean-up is not a failure.
    root = pathlib.Path(tempfile.mkdtemp()).resolve()
    try:
        prefix = root / "prefix"

        print("install the dev kit")
        if run([cmake, "--install", build, "--prefix", prefix, "--component", "devkit", "--config", config],
               "cmake --install --component devkit").returncode != 0:
            return 1
        sdk = prefix / "share" / "zm-next" / "sdk"
        for f in (prefix / "include" / "zm-next" / "zm_plugin.h", prefix / "share" / "cmake" / "zm-next" / "zm-nextConfig.cmake",
                  sdk / "plugin_utils.cpp", sdk / "check_plugin_schemas.py", sdk / "template" / "CMakeLists.txt"):
            check(f.is_file(), f"{f.relative_to(prefix)} is installed")
        installed = [p for p in prefix.rglob("*") if p.is_file()]
        check(len(installed) < 20, f"and little else ({len(installed)} files)")

        def build_plugin(src: pathlib.Path, tree: pathlib.Path) -> pathlib.Path | None:
            """Configure and build one plugin against the prefix; installs go to `tree`."""
            out = src / "build"
            args = [cmake, "-S", src, "-B", out, f"-Dzm-next_DIR={prefix / 'share' / 'cmake' / 'zm-next'}",
                    f"-DCMAKE_BUILD_TYPE={config}", f"-DCMAKE_INSTALL_PREFIX={tree}",
                    "-DZM_PLUGIN_INSTALL_DIR=plugins-third-party", *extra]
            if run(args, f"configure {src.name}").returncode != 0:
                return None
            if run([cmake, "--build", out, "--config", config], f"build {src.name}").returncode != 0:
                return None
            return out

        print("build the template outside the tree")
        mine = root / "mine"
        shutil.copytree(sdk / "template", mine)
        tree = root / "tree"
        out = build_plugin(mine, tree)
        if out is None:
            return 1
        folder = out / "example_tally"
        check((folder / ("example_tally" + EXT)).is_file(), "the build leaves example_tally" + EXT + " in its plugin folder")
        check((folder / "example_tally.schema.json").is_file(), "with its schema")
        meta = json.loads((folder / "plugin.json").read_text()) if (folder / "plugin.json").is_file() else {}
        header = (prefix / "include" / "zm-next" / "zm_plugin.h").read_text()
        abi = int(header.split("#define ZM_PLUGIN_ABI_VERSION ")[1].split("u")[0])
        check(meta.get("kind") == "example_tally" and meta.get("version") == "1.0.0" and meta.get("vendor"),
              f"plugin.json has the kind, the schema's version and a vendor (got {meta})")
        check(meta.get("plugin_abi") == abi, f"and the installed header's plugin ABI, {abi}")

        print("the schema checker")
        check(run([cmake, "--build", out, "--config", config, "--target", "example_tally_check_schema"],
                  "the template passes its schema check").returncode == 0, "the template passes its schema check")
        broken = root / "broken"
        shutil.copytree(mine, broken, ignore=shutil.ignore_patterns("build"))
        schema = broken / "example_tally.schema.json"
        schema.write_text(schema.read_text().replace('"count_frames"', '"count_pictures"'))
        bad = subprocess.run([sys.executable, sdk / "check_plugin_schemas.py", "--plugin", broken],
                             capture_output=True, text=True, timeout=60)
        check(bad.returncode == 1 and "count_pictures" in bad.stdout and "count_frames" in bad.stdout,
              f"a setting renamed in the schema alone fails it both ways (exit {bad.returncode})")

        if sys.platform == "win32":
            print("SKIP: loading it in zm-core (the copy of zm-core would need every DLL beside it)")
        else:
            load_in_worker(build, source, root, tree, config, cmake, build_plugin)
    finally:
        shutil.rmtree(root, ignore_errors=True)

    print(f"{len(failures)} failure(s)" if failures else "all passed")
    return 1 if failures else 0


def load_in_worker(build, source, root, tree, config, cmake, build_plugin) -> None:
    core, capture = build / "zm-core", build / "plugins" / "capture_file"
    clip = source / "packaging" / "windows" / "smoke.mp4"
    if not core.is_file() or not (capture / ("capture_file" + EXT)).is_file() or not clip.is_file():
        print("SKIP: loading it in zm-core (zm-core, capture_file or the test clip is missing)")
        return

    print("install both plugins beside zm-core")
    probe_src = root / "probe"
    shutil.copytree(source / "tests" / "integration" / "devkit_probe", probe_src)
    probe = build_plugin(probe_src, tree)
    if probe is None:
        return
    for out in (root / "mine" / "build", probe):
        run([cmake, "--install", out, "--config", config], f"install {out.parent.name}")
    exe = tree / "zm-core"
    shutil.copy2(core, exe)
    shutil.copytree(capture, tree / "plugins" / "capture_file")

    cat = subprocess.run([exe, "--catalog"], capture_output=True, text=True, timeout=30)
    plugins = {p["kind"]: p for p in json.loads(cat.stdout).get("plugins", [])} if cat.returncode == 0 else {}
    tally = plugins.get("example_tally", {})
    check(tally.get("origin") == "third_party" and tally.get("version") == "1.0.0",
          f"zm-core lists example_tally 1.0.0 as third_party (catalog: {sorted(plugins)}, {cat.stderr.strip()[-300:]})")
    check(isinstance(tally.get("schema"), dict) and "report_every" in tally.get("schema", {}).get("properties", {}),
          "with its schema")
    check(plugins.get("devkit_probe", {}).get("version") == "0.1.0", "and the plugin without a schema, with the version it gave")

    print("run them in a pipeline")
    pipeline = {"plugins": [{"id": "in", "kind": "capture_file",
                             "cfg": {"path": str(clip), "stream_id": 0, "loop": False, "realtime": False},
                             "children": [{"id": "probe", "kind": "devkit_probe", "children": [
                                 {"id": "tally", "kind": "example_tally", "cfg": {"report_every": 3, "count_frames": True}}]}]}]}
    log = root / "worker.log"
    with open(log, "w") as sink:
        worker = subprocess.Popen([exe, "--pipeline", "-"], stdin=subprocess.PIPE, stdout=sink, stderr=subprocess.STDOUT, text=True)
        worker.stdin.write(json.dumps(pipeline))
        worker.stdin.close()
        deadline = time.time() + 30
        while time.time() < deadline and worker.poll() is None and "devkit_probe saw" not in log.read_text(errors="replace"):
            time.sleep(0.2)
        time.sleep(0.5)
        worker.terminate()
        try:
            worker.wait(timeout=15)
        except subprocess.TimeoutExpired:
            worker.kill()
            check(False, "zm-core stops when asked")
    text = log.read_text(errors="replace")
    check("example_tally: reporting every 3 detections" in text, "example_tally starts with its settings")
    seen = [line for line in text.splitlines() if "devkit_probe saw" in line]
    check(bool(seen), f"its totals reach another plugin through the host\n{text[-1500:] if not seen else ''}")
    if seen:
        event = json.loads(seen[0][seen[0].index("{"):])
        check(event.get("counts") == {"car": 3, "person": 3} and event.get("detections") == 3,
              f"three detections of a person and a car are counted as that ({event})")
        check(event.get("frames", 0) >= 1, "and it saw the pictures pass through")


if __name__ == "__main__":
    sys.exit(main())
