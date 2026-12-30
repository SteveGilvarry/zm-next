#!/usr/bin/env python3
"""Keep plugin JSON Schemas honest against the plugin source.

Each plugin that ships plugins/<kind>/<kind>.schema.json is checked both ways:

  * every property named anywhere in the schema must be read by the plugin's
    source (a renamed or removed key fails), and
  * every string key the source reads with value("k") / contains("k") /
    at("k") / find("k") / ["k"] must be a schema property or listed in the
    schema's "x-not-config" array (keys of events it parses or builds, JSON
    responses from servers, etc.), so a new config key can't ship undocumented.

The extraction is lexical, so "x-not-config" is where non-config keys are named
explicitly. That list is the price of catching drift automatically.

A pipeline editor builds its forms from these schemas, so each one must also say
what the plugin is for (x-ui), title and describe every setting in words for
someone who runs cameras (developer detail goes in "$comment"), and name the
events it acts on by names some plugin really publishes (x-events). Every plugin
the build makes needs a schema, bar the two in NO_SCHEMA. And the example
pipelines must be ones `configure` would accept.
docs/Worker_Control_Protocol.md explains the keywords.

A plugin kept outside the zm-next tree is checked on its own with --plugin:
its schema against its source, and what an editor needs. That is the only mode
of the copy in the plugin dev kit. Which events other plugins publish isn't
known there, so the names in x-events "in" are not checked.

Usage:
  tools/check_plugin_schemas.py              check every plugin with a schema (exit 1 on drift)
  tools/check_plugin_schemas.py --dump KIND  print each key the source reads, with file:line
  tools/check_plugin_schemas.py --kinds A,B  check only these
  check_plugin_schemas.py --plugin DIR       check the one plugin whose source and
                                             <kind>.schema.json are in DIR
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
PLUGINS = ROOT / "plugins"
SOURCE_SUFFIXES = {".cpp", ".cc", ".hpp", ".h", ".mm"}
KEY_RE = re.compile(
    r"""(?:\.(?:value|contains|at|find|count)\s*\(\s*|\[\s*)"([A-Za-z_][A-Za-z0-9_]*)"\s*[,)\]]"""
)
SHARED_RE = re.compile(r'^\s*#include\s+"(\.\./[^"]+)"', re.M)

# hello is a test fixture; capture_file is for tests and demos, not offered to anyone.
NO_SCHEMA = {"hello", "capture_file"}
GROUPS = {"source", "video", "motion", "detect", "track", "understand", "output", "record"}
CHOICES = {"models", "classes"}
PIXELS = {"rgb24", "gray", "yuv420p"}


def shown(path: pathlib.Path) -> str:
    """A path as short as it can be said: from the zm-next tree, or from here."""
    for base in (ROOT, pathlib.Path.cwd()):
        try:
            return str(path.resolve().relative_to(base.resolve()))
        except ValueError:
            pass
    return str(path)


def plugin_sources(base: pathlib.Path) -> list[pathlib.Path]:
    """The plugin's own source under `base`: not its tests, and not a build
    tree inside the folder, which can hold fetched libraries."""
    found = []
    for path in sorted(base.rglob("*")):
        if path.suffix not in SOURCE_SUFFIXES or not path.is_file():
            continue
        inside = path.relative_to(base).parts[:-1]
        if "tests" in inside or ".git" in inside:
            continue
        if any((base.joinpath(*inside[:n]) / "CMakeCache.txt").is_file() for n in range(1, len(inside) + 1)):
            continue
        found.append(path)
    return found


def shared_headers(sources: list[pathlib.Path]) -> list[pathlib.Path]:
    """Headers of other plugins these files include by path ("../other/x.hpp"),
    and those headers' own. What they read, the including plugin reads."""
    found: list[pathlib.Path] = []
    waiting = list(sources)
    while waiting:
        path = waiting.pop()
        for name in SHARED_RE.findall(path.read_text(errors="replace")):
            header = (path.parent / name).resolve()
            if header.is_file() and header not in found and header not in sources:
                found.append(header)
                waiting.append(header)
    return sorted(found)


def source_keys(kind: str, base: pathlib.Path | None = None) -> dict[str, list[str]]:
    """key -> ["file:line  text", ...]"""
    found: dict[str, list[str]] = {}
    sources = plugin_sources((base or PLUGINS / kind).resolve())
    for path in sources + shared_headers(sources):
        for lineno, line in enumerate(path.read_text(errors="replace").splitlines(), 1):
            stripped = line.strip()
            if stripped.startswith("//") or stripped.startswith("*"):
                continue
            for m in KEY_RE.finditer(line):
                found.setdefault(m.group(1), []).append(
                    f"{shown(path)}:{lineno}  {stripped[:110]}"
                )
    return found


def schema_properties(node) -> set[str]:
    names: set[str] = set()
    if isinstance(node, dict):
        for name, sub in (node.get("properties") or {}).items():
            names.add(name)
            names |= schema_properties(sub)
        for key in ("items", "additionalProperties", "patternProperties"):
            sub = node.get(key)
            if isinstance(sub, dict):
                names |= schema_properties(sub if key != "patternProperties" else {"properties": sub})
        for key in ("oneOf", "anyOf", "allOf"):
            for sub in node.get(key) or []:
                names |= schema_properties(sub)
    return names


def check(kind: str, base: pathlib.Path | None = None) -> list[str]:
    base = base or PLUGINS / kind
    schema_path = base / f"{kind}.schema.json"
    try:
        schema = json.loads(schema_path.read_text())
    except json.JSONDecodeError as e:
        return [f"{shown(schema_path)}: invalid JSON: {e}"]
    problems = []
    if schema.get("x-plugin-kind") != kind:
        problems.append(f"{kind}: x-plugin-kind is {schema.get('x-plugin-kind')!r}, expected {kind!r}")
    if not isinstance(schema.get("x-plugin-version"), str):
        problems.append(f"{kind}: x-plugin-version (string) is required")
    props = schema_properties(schema)
    not_config = set(schema.get("x-not-config") or [])
    keys = source_keys(kind, base)
    for name in sorted(props - set(keys)):
        problems.append(f"{kind}: schema property '{name}' is never read by the source")
    for name in sorted(set(keys) - props - not_config):
        where = keys[name][0]
        problems.append(f"{kind}: source reads '{name}' but the schema has no such property "
                        f"(add it, or list it in x-not-config)  [{where}]")
    for name in sorted(not_config & props):
        problems.append(f"{kind}: '{name}' is both a schema property and in x-not-config")
    return problems


def check_for_editor(kind: str, schema: dict) -> list[str]:
    problems = []
    ui = schema.get("x-ui") or {}
    if not ui.get("label") or not ui.get("summary"):
        problems.append(f"{kind}: x-ui needs a label and a summary")
    if ui.get("group") not in GROUPS:
        problems.append(f"{kind}: x-ui group {ui.get('group')!r} is not one of {sorted(GROUPS)}")
    ev = schema.get("x-events")
    if not isinstance(ev, dict) or any(not isinstance(ev.get(side), list) for side in ("in", "out")):
        problems.append(f"{kind}: x-events needs the lists in and out")
    for f in (schema.get("x-frames") or {}).get("pixels", []):
        if f not in PIXELS:
            problems.append(f"{kind}: x-frames pixels {f!r} is not one of {sorted(PIXELS)}")

    all_names = schema_properties(schema)
    if ui.get("group") in ("source", "record"):
        all_names = set()   # zm-api makes these stages; nobody fills in their form

    def walk(node: dict, path: str, shown: bool = True) -> None:
        for name, sub in (node.get("properties") or {}).items():
            seen = shown and not sub.get("x-server") and not sub.get("deprecated")
            at = f"{path}{name}"
            for want in ("title", "description"):
                if not sub.get(want):
                    problems.append(f"{kind}: {at} has no {want}")
            if "x-choices" in sub and sub["x-choices"] not in CHOICES:
                problems.append(f"{kind}: {at} x-choices {sub['x-choices']!r} is not one of {sorted(CHOICES)}")
            if "x-auto" in sub and sub["x-auto"] != sub.get("default"):
                problems.append(f"{kind}: {at} x-auto is not its default")
            if seen:
                help_text = sub.get("description", "")
                named = sorted(n for n in all_names if "_" in n and re.search(rf"\b{n}\b", help_text))
                if named:
                    problems.append(f"{kind}: {at} description names the key {named[0]}; use its title")
                if len(help_text) > 220:
                    problems.append(f"{kind}: {at} description is long for a help line; move detail to $comment")
            walk(sub, at + ".", seen)
            if isinstance(sub.get("items"), dict):
                walk(sub["items"], at + "[].", seen)
    walk(schema, "")
    return problems


def check_together(schemas: dict[str, dict]) -> list[str]:
    built = set(re.findall(r"^\s*zm_add_plugin\((\w+)\)", (PLUGINS / "CMakeLists.txt").read_text(), re.M))
    problems = [f"{k}: has no schema" for k in sorted(built - NO_SCHEMA - set(schemas))]
    published = {e for s in schemas.values() for e in (s.get("x-events") or {}).get("out") or []}
    for kind, s in schemas.items():
        for e in (s.get("x-events") or {}).get("in") or []:
            if e not in published:
                problems.append(f"{kind}: acts on '{e}', which no plugin publishes")
    return problems


def check_template(path: pathlib.Path, schemas: dict[str, dict]) -> list[str]:
    problems = []

    def keys(cfg: dict, schema: dict, at: str) -> None:
        props = schema.get("properties") or {}
        for name, value in cfg.items():
            if name not in props:
                if schema.get("additionalProperties") is False:
                    problems.append(f"{path.name}: {at} has no setting '{name}'")
                continue
            if isinstance(value, dict):
                keys(value, props[name], f"{at}.{name}")
            for item in value if isinstance(value, list) else []:
                if isinstance(item, dict) and isinstance(props[name].get("items"), dict):
                    keys(item, props[name]["items"], f"{at}.{name}[]")

    def walk(node: dict, incoming: str) -> None:
        kind = node.get("kind", "?")
        schema = schemas.get(kind) or {}
        frames = schema.get("x-frames") or {}
        if incoming and frames.get("in", incoming) != incoming:
            problems.append(f"{path.name}: {kind} takes {frames['in']} video but gets {incoming}")
        keys(node.get("cfg") or node.get("config") or {}, schema, kind)
        for child in node.get("children") or []:
            walk(child, frames.get("out", incoming))

    for node in json.loads(path.read_text()).get("plugins", []):
        walk(node, "compressed")
    return problems


def check_plugin_json(plugins_dir: pathlib.Path, kind: str, zm_next_version: str) -> list[str]:
    """The plugin.json a build wrote for `kind` (cmake/ZmPlugin.cmake)."""
    path = plugins_dir / kind / "plugin.json"
    if not path.is_file():
        return [f"{kind}: plugin.json is missing from {path.parent}"]
    try:
        meta = json.loads(path.read_text())
    except json.JSONDecodeError as e:
        return [f"{kind}: plugin.json is not valid JSON ({e})"]
    problems = []
    if meta.get("kind") != kind:
        problems.append(f"{kind}: plugin.json kind is {meta.get('kind')!r}")
    if type(meta.get("plugin_abi")) is not int:
        problems.append(f"{kind}: plugin.json plugin_abi must be a whole number")
    schema_path = PLUGINS / kind / f"{kind}.schema.json"
    want = zm_next_version
    if schema_path.is_file():
        try:
            want = json.loads(schema_path.read_text()).get("x-plugin-version")
        except json.JSONDecodeError:
            want = None   # check() reported it
    if want is not None and meta.get("version") != want:
        problems.append(f"{kind}: plugin.json version is {meta.get('version')!r}, expected {want!r}")
    for needed in meta.get("requires", []):
        if not (plugins_dir / needed / "plugin.json").is_file():
            problems.append(f"{kind}: plugin.json requires {needed!r}, which this build doesn't have")
    return problems


def check_plugin_dir(base: pathlib.Path) -> int:
    """One plugin outside the zm-next tree."""
    if not base.is_dir():
        print(f"{base}: not a folder")
        return 2
    schemas = sorted(p for p in base.glob("*.schema.json"))
    if len(schemas) != 1:
        print(f"{base}: expected one <kind>.schema.json, found {len(schemas)}")
        return 2
    kind = schemas[0].name[: -len(".schema.json")]
    problems = check(kind, base)
    try:
        problems += check_for_editor(kind, json.loads(schemas[0].read_text()))
    except json.JSONDecodeError:
        pass   # check() reported it
    for p in problems:
        print(p)
    print(f"checked {kind}: {'OK' if not problems else f'{len(problems)} problem(s)'}")
    return 1 if problems else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--dump", metavar="KIND")
    ap.add_argument("--kinds")
    ap.add_argument("--manifest", type=pathlib.Path, help="also check the manifest.json a build wrote")
    ap.add_argument("--version", help="the zm-next version that manifest should give")
    ap.add_argument("--plugins-dir", type=pathlib.Path,
                    help="with --manifest: the build's plugins directory, to check each plugin.json")
    ap.add_argument("--plugin", type=pathlib.Path, metavar="DIR",
                    help="check the one plugin in DIR, a folder outside the zm-next tree")
    args = ap.parse_args()

    if args.plugin:
        return check_plugin_dir(args.plugin.resolve())
    if not PLUGINS.is_dir():
        print("this copy checks one plugin at a time: give --plugin DIR")
        return 2

    if args.dump:
        for key, uses in sorted(source_keys(args.dump).items()):
            print(key)
            for u in uses:
                print("    " + u)
        return 0

    kinds = sorted(p.parent.name for p in PLUGINS.glob("*/*.schema.json"))
    if args.kinds:
        wanted = set(args.kinds.split(","))
        kinds = [k for k in kinds if k in wanted]
    problems = [p for k in kinds for p in check(k)]
    schemas = {}
    for k in kinds:
        try:
            schemas[k] = json.loads((PLUGINS / k / f"{k}.schema.json").read_text())
        except json.JSONDecodeError:
            continue   # check() reported it
        problems += check_for_editor(k, schemas[k])
    if not args.kinds:
        problems += check_together(schemas)
        for t in sorted((ROOT / "pipelines").glob("*.template.json")):
            problems += check_template(t, schemas)
    if args.manifest:
        manifest = json.loads(args.manifest.read_text())
        if manifest.get("version") != args.version:
            problems.append(f"manifest.json: version is {manifest.get('version')!r}, expected {args.version!r}")
        if not manifest.get("plugins"):
            problems.append("manifest.json: lists no plugins")
        if args.plugins_dir:
            # The manifest names every registered kind; one that builds nothing on
            # this platform (decode_detect on Windows) has no library and no plugin.json.
            for entry in manifest.get("plugins", []):
                folder = args.plugins_dir / entry["kind"]
                if any((folder / (entry["kind"] + ext)).is_file() for ext in (".so", ".dylib", ".dll")):
                    problems += check_plugin_json(args.plugins_dir, entry["kind"], args.version)
    for p in problems:
        print(p)
    print(f"checked {len(kinds)} plugin schema(s): {'OK' if not problems else f'{len(problems)} problem(s)'}")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
