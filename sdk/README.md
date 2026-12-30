# Writing a zm-next plugin outside the zm-next tree

A plugin is one folder that zm-core finds beside its executable:

```
plugins-third-party/
  my_plugin/
    my_plugin.so              .dylib on macOS, .dll on Windows
    plugin.json               kind, version, plugin ABI
    my_plugin.schema.json     the settings it takes (optional, but see below)
```

The dev kit builds that folder for you. It holds:

| File | What it is |
|---|---|
| `include/zm-next/zm_plugin.h` | The plugin interface. The only header a plugin needs. |
| `share/cmake/zm-next/` | `find_package(zm-next)` and the `zm_plugin()` function. |
| `share/zm-next/sdk/plugin_utils.cpp` | The code behind `zm_plugin_log_*` and `zm_plugin_publish_*`. `zm_plugin()` compiles it into your plugin, so a plugin links no zm-next library. |
| `share/zm-next/sdk/check_plugin_schemas.py` | Checks a schema against the plugin's source. |
| `share/zm-next/sdk/template/` | `example_tally`, a small working plugin to copy. |

Install it from a zm-next build with
`cmake --install build --prefix <prefix> --component devkit`.

## Start from the template

```bash
cp -r <prefix>/share/zm-next/sdk/template my_plugin && cd my_plugin
# rename example_tally to my_plugin: the two files, and every use inside them and CMakeLists.txt
cmake -B build -DCMAKE_PREFIX_PATH=<prefix>
cmake --build build
cmake --build build --target my_plugin_check_schema
```

`build/my_plugin/` is now a complete plugin folder. The name is the plugin's kind: lower-case
letters, digits and `_`, the same for the folder, the library and the schema. A third-party plugin
can't use the name of a plugin that ships with zm-next.

The template needs nlohmann-json to read its settings and events. Nothing in the dev kit does, so
use whatever JSON library you like.

## Try it

Copy the folder into `plugins-third-party` beside `zm-core`, or install it there:

```bash
cmake --install build --prefix /usr     # to /usr/lib/zm-next/plugins-third-party/my_plugin
```

## Package it

```cmake
zm_plugin_package(my_plugin MAINTAINER "Your name <you@example.com>" SUMMARY "What it does")
```

after `zm_plugin()`, and then in the build folder:

```bash
cpack -G DEB        # zm-next-plugin-my-plugin_<version>_<arch>.deb
cpack -G RPM        # zm-next-plugin-my-plugin-<version>-1.<arch>.rpm
```

The package installs the plugin's folder and depends on `zm-next-plugin-abi-<n>`, which the
`zm-next` package provides. The package manager then refuses to install it beside a zm-next with
another plugin ABI, and removing the package removes the plugin. The package version is the
plugin's version.

Build the package on the system it is for, as zm-next's own packages are. A plugin built on
Ubuntu 26.04 can need a newer C library than Ubuntu 24.04 has, and then it won't load there. A
plugin that uses FFmpeg builds against the system's FFmpeg, the one zm-next uses, and its package
picks up that dependency by itself. CMake writes no Arch packages; on
Arch, write a PKGBUILD that runs `cmake --install` and has `depends=('zm-next-plugin-abi-<n>')`.

`ZM_PLUGIN_INSTALL_DIR` (default `lib/zm-next/plugins-third-party`) is the folder under the prefix.

```bash
zm-core --catalog
```

lists the plugin with `"origin": "third_party"`, or lists its folder under `plugins_rejected` with
the reason. Then name it in a pipeline as any other plugin: `{"id": "tally", "kind": "my_plugin",
"cfg": {...}}`. A worker reads the folders once, when it starts, so a new or upgraded plugin is
picked up by the next worker start.

## `zm_plugin()`

```cmake
zm_plugin(<kind> SOURCES <file>...
          [SCHEMA <kind>.schema.json] [VERSION <v>]
          [VENDOR <text>] [REQUIRES <kind>...] [ZM_NEXT_MIN <v>])
```

- `SCHEMA`: copied into the folder. The plugin's version is its `x-plugin-version`.
- `VERSION`: for a plugin without a schema. With a schema, leave it out.
- `VENDOR`: who made it. Shown wherever the plugin is listed.
- `REQUIRES`: other plugin kinds this one loads itself. zm-core lists a plugin only when all of
  them are installed.
- `ZM_NEXT_MIN`: the oldest zm-next it works with. zm-core rejects the folder on an older one.

The target is named `<kind>`. Link your own libraries to it with `target_link_libraries`. If the
plugin brings shared libraries of its own, put them in the plugin's folder: the plugin is built
to look for its libraries there.

## The interface in one page

`zm_plugin.h` has the detail. The outline:

- The library exports one symbol, `zm_plugin_init`, marked `ZM_PLUGIN_EXPORT`. It fills in a
  `zm_plugin_t`: `version` (always `ZM_PLUGIN_ABI_VERSION`), `type`, and the functions `start`,
  `stop` and `on_frame`. zm-core refuses a plugin whose `version` is not its own ABI number.
- `start` gets the host's function table and the plugin's settings as JSON text. Return 0, or
  non-zero to stop the pipeline from starting. Call `zm_plugin_set_log_context` first; the
  `ZM_LOG_*` macros write to the worker's log after that.
- `on_frame` gets one buffer per call: a `zm_frame_hdr_t`, then the packet or picture. It runs on
  the plugin's own thread, behind a queue that drops the oldest frames when the plugin is slow.
  Call the host's `on_frame` to pass the frame to the stages below.
- Events are JSON text with a `type`. Publish with the host's `publish_evt`, listen with
  `subscribe_evt`. A callback runs on the thread of the plugin that published, so guard what it
  shares with `on_frame`. `docs/Plugin_Config_Reference.md` in the zm-next tree lists the events
  the bundled plugins publish.
- Never reach into zm-next's own classes. A plugin is a separate library and shares no object
  with the worker; everything goes through the host's function table.

## The schema

zm-core checks a pipeline's settings against the schema when zm-api sends them, lists the schema
in its catalog, and treats settings marked `"x-secret": true` as secrets it keeps out of logs and
events. Editors build their forms from it. So ship one, even for a plugin with two settings.

The check target fails when the schema names a setting the source never reads, when the source
reads a key the schema doesn't have (list event fields and the like in `x-not-config`), or when a
setting has no title or description. "Plugin schemas" in `docs/Worker_Control_Protocol.md`
explains every keyword.

## Versions

- The plugin's own version is yours to number. It is what `--catalog` and zm-api show.
- The plugin ABI is the number in `zm_plugin.h`. A plugin built with one dev kit works with every
  zm-next that has the same ABI number, and with no other.
- An upgrade is a new folder in place of the old one. Running workers keep the library they
  loaded; the new one is used from the next worker start.

## Not there yet

- zm-api and zm-web: today zm-api builds pipelines only from the plugins and settings on its
  own list, so a third-party plugin runs in a pipeline given to zm-core directly but can't yet be
  added to a monitor from the web interface. That is the next piece of work on the zm-api side.
- Event shapes: the events the bundled plugins publish are described in prose, not as schemas
  with versions.

## Trust and licence

A plugin runs inside the worker. It sees the camera's address and password in the pipeline, every
frame, and every event. Whoever installs one is trusting its author with all of that.

zm-next is licensed under the AGPL-3.0. That covers `zm_plugin.h` and `plugin_utils.cpp`, which
become part of your plugin. Terms for plugins under any other licence have not been decided; ask
before you ship one.
