#!/usr/bin/env python3
"""zm-core's plugin catalog, on the built binary.

Copies zm-core and the hello plugin into an install tree of its own and checks
what `zm-core --catalog` says as plugin folders are added to it:

  * a bundled plugin is listed with its version, origin and folder
  * a folder in plugins-third-party is listed as third_party
  * a third-party folder with a bundled plugin's name is rejected, with the reason
  * a plugin.json that asks for another plugin ABI is rejected
  * a pipeline on stdin that names a plugin which isn't installed, or one that
    was rejected, exits 64 and names it, before anything loads
  * a pipeline may use a third-party plugin
  * a bundled folder that isn't a plugin still owns its name
  * an odd schema in one third-party folder stops nothing

Usage: catalog_cli.py <build_dir>
"""

from __future__ import annotations

import json
import pathlib
import shutil
import subprocess
import sys
import tempfile

EXT = {"darwin": ".dylib", "win32": ".dll"}.get(sys.platform, ".so")
failures: list[str] = []


def check(ok: bool, what: str) -> None:
    print(("  PASS: " if ok else "  FAIL: ") + what)
    if not ok:
        failures.append(what)


def main() -> int:
    build = pathlib.Path(sys.argv[1]).resolve()
    core = build / "zm-core"
    hello = build / "plugins" / "hello"
    if not core.is_file() or not (hello / ("hello" + EXT)).is_file():
        print(f"SKIP: zm-core or the hello plugin isn't built in {build}")
        return 0

    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        exe = root / "zm-core"
        shutil.copy2(core, exe)
        shutil.copytree(hello, root / "plugins" / "hello")
        third = root / "plugins-third-party"

        def add_third_party(kind: str, **meta) -> None:
            """The hello library under another name, as a third-party plugin."""
            folder = third / kind
            folder.mkdir(parents=True)
            shutil.copy2(hello / ("hello" + EXT), folder / (kind + EXT))
            (folder / "plugin.json").write_text(json.dumps({"kind": kind, "version": "3.1.4", "plugin_abi": 1, **meta}))

        def catalog() -> dict:
            out = subprocess.run([exe, "--catalog"], capture_output=True, text=True, timeout=30)
            if out.returncode != 0:
                check(False, f"--catalog exits 0 (got {out.returncode}: {out.stderr.strip()})")
                return {"plugins": [], "plugins_rejected": []}
            return json.loads(out.stdout)

        def run_pipeline(pipeline: dict) -> subprocess.CompletedProcess:
            return subprocess.run([exe, "--pipeline", "-"], input=json.dumps(pipeline), capture_output=True,
                                  text=True, timeout=30)

        print("bundled plugin")
        cat = catalog()
        check(cat.get("zm_next", {}).get("plugin_abi") == 1, "the catalog gives the plugin ABI")
        check(bool(cat.get("zm_next", {}).get("version")), "the catalog gives the zm-next version")
        kinds = {p["kind"]: p for p in cat["plugins"]}
        check(list(kinds) == ["hello"], f"only hello is listed (got {list(kinds)})")
        if "hello" in kinds:
            check(kinds["hello"]["origin"] == "bundled", "hello is bundled")
            check(kinds["hello"]["version"] == cat["zm_next"]["version"],
                  "a plugin without a schema has the zm-next version")
            check(pathlib.Path(kinds["hello"]["dir"]).resolve() == (root / "plugins" / "hello").resolve(),
                  "the folder is the one beside the executable")
        check(cat["plugins_rejected"] == [], "nothing is rejected")
        check("catalog_error" not in cat, "no catalog error without a plugins-third-party directory")

        print("third-party plugins")
        add_third_party("extra", vendor="Acme")
        add_third_party("hello")                 # a bundled plugin's name
        add_third_party("future", plugin_abi=2)
        # A bundled folder that is no plugin (a library left behind) still owns its name.
        (root / "plugins" / "ghost").mkdir()
        shutil.copy2(hello / ("hello" + EXT), root / "plugins" / "ghost" / ("ghost" + EXT))
        add_third_party("ghost")
        # A schema nobody checked must cost nothing but its own plugin's secret marking.
        add_third_party("odd")
        (third / "odd" / "odd.schema.json").write_text('{"properties": {"a": {"x-secret": "true"}}, "items": 3}')
        cat = catalog()
        kinds = {p["kind"]: p for p in cat["plugins"]}
        check(sorted(kinds) == ["extra", "hello", "odd"], f"extra and odd are listed beside hello (got {sorted(kinds)})")
        if "extra" in kinds:
            check(kinds["extra"]["origin"] == "third_party", "extra is third_party")
            check(kinds["extra"]["version"] == "3.1.4" and kinds["extra"]["vendor"] == "Acme",
                  "its version and vendor come from its plugin.json")
        check(kinds.get("hello", {}).get("origin") == "bundled", "hello is still the bundled one")
        rejected = {pathlib.Path(r["dir"]).name: r["reason"] for r in cat["plugins_rejected"]}
        check("ships with zm-next" in rejected.get("hello", ""), "the third-party hello is rejected by name")
        check("plugin ABI 2" in rejected.get("future", ""), "a plugin for another ABI is rejected")
        check("ships with zm-next" in rejected.get("ghost", ""),
              "a third-party plugin can't take the name of a bundled folder that isn't a plugin")
        ghost = run_pipeline({"plugins": [{"kind": "ghost"}]})
        check(ghost.returncode == 64 and "plugin 'ghost' is installed but can't be used" in ghost.stderr,
              f"and a pipeline can't reach the library in that folder (exit {ghost.returncode})")

        print("a pipeline that names a plugin")
        gone = run_pipeline({"plugins": [{"kind": "hello", "children": [{"kind": "nope"}]}]})
        check(gone.returncode == 64, f"a missing plugin exits 64 (got {gone.returncode})")
        check("plugin 'nope' is not installed" in gone.stderr, "and names it")
        refused = run_pipeline({"plugins": [{"kind": "future"}]})
        check(refused.returncode == 64, f"a rejected plugin exits 64 (got {refused.returncode})")
        check("plugin 'future' is installed but can't be used" in refused.stderr and "plugin ABI 2" in refused.stderr,
              "and says why")
        # No input plugin, so the pipeline can't start, but both libraries load first:
        # the error is about starting, not about finding or loading "extra".
        loaded = run_pipeline({"plugins": [{"kind": "hello", "children": [{"kind": "extra"}]}]})
        check("is not installed" not in loaded.stderr and "could not be loaded" not in loaded.stderr,
              f"a third-party plugin is found and loaded (stderr: {loaded.stderr.strip()[-200:]})")

    print(f"{len(failures)} failure(s)" if failures else "all passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
