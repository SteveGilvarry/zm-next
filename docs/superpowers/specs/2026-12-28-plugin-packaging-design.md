# Plugins as separate, versioned units

**Why.** zm-next goes to client sites beside ZoneMinder, zm-api and zm-web. Its plugins are meant to
be modular, and outside authors are meant to write their own. Today the plugin set is fixed when
zm-next is built: one `plugins/manifest.json` lists them, the ABI version is checked with a warning
only, and a plugin can't be built outside the source tree.

**Goal.** A plugin is a unit with its own version that an admin can install, upgrade and remove
without rebuilding or reinstalling zm-next. That holds for the plugins we ship and for third-party ones.

**Not a goal, for now.** A plugin store or one-click install in zm-web. A sandbox for plugins.
Loading a plugin into a running worker without a restart of that worker.

**Would make it a failure.** A plugin built for another ABI loads and crashes a worker at a client
site. Removing a plugin a camera uses makes its worker restart in a loop. A third-party plugin
replaces one of ours by reusing its name.

## Approaches

How a client gets a third-party plugin decides most of the design.

1. **A package from the author (chosen by Steve, 2026-12-28).** The plugin is a deb or RPM that
   depends on a zm-next ABI version. `apt` and `dnf` already do upgrade, removal and dependency
   checks. We host nothing and review nothing.
2. **A catalog in zm-web with one-click install.** Easier for users. It needs hosting, signing and
   review, and it makes zm-api write executable code to disk as the web user. Not ruled out later:
   approach 1 leaves the same plugin folders on disk that a catalog would write.
3. **Keep one bundle and add an enable list.** Smallest change, but a plugin is then never upgraded
   or removed on its own, and third parties still can't ship anything.

## Design

### A plugin is one folder

```
plugins/tracker/
  plugin.json            identity, written by the build
  tracker.so             .dylib on macOS, .dll on Windows
  tracker.schema.json    settings schema, optional
  (its own libraries, on Windows)
```

`plugin.json`:

```json
{"kind": "tracker", "version": "1.0.0", "plugin_abi": 1,
 "zm_next_min": "0.2.0", "vendor": "zm-next"}
```

- `kind`, `version` and `plugin_abi` are required. `kind` must equal the folder name and match
  `[a-z0-9_]+`.
- `zm_next_min` is optional: the oldest zm-next the plugin works with.
- `requires` is optional: other plugin kinds this one loads itself. `decode_detect` opens
  `decode_ffmpeg` on its own, so it lists `["decode_ffmpeg"]`.
- `vendor` is optional free text for display. Nothing trusts it.
- One CMake function writes the file, for our plugins and for outside authors. Our plugins take
  `version` from the schema's `x-plugin-version`, so the number has one source. `hello` and
  `capture_file` have no schema and take the zm-next version.

Installing a plugin adds a folder, removing one deletes it, upgrading replaces it. No shared file
changes.

### Two directories

- `<dir of zm-core>/plugins` holds the plugins from zm-next's own packages.
- `<dir of zm-core>/plugins-third-party` holds everything else.

The directory a plugin sits in is what marks it third-party, not anything the plugin says about
itself. A third-party folder whose `kind` is also in the first directory is rejected.

### The catalog is a scan

zm-core builds its plugin list at start by reading every `plugin.json` in the two directories,
sorted by `kind`. `manifest.json` is no longer read. A folder is rejected, with a reason, when:

- `plugin.json` doesn't parse or lacks a required field,
- `kind` differs from the folder name,
- `plugin_abi` differs from the host's,
- `zm_next_min` is newer than this zm-next,
- the library file is missing,
- it is a third-party copy of a first-party `kind`,
- a kind in its `requires` is not installed.

A folder with no `plugin.json` is ignored, as a stale library is today.

The scan runs once, when the worker starts, and the list stays fixed for the life of that process.
A `configure` does not rescan. A plugin changed on disk is picked up when the worker restarts, and
the hello reports what the worker found at start.

The worker hello gains `"origin": "bundled" | "third_party"` on each plugin, and a
`plugins_rejected` list of `{kind, dir, reason}` when there are any. `version` is now set for every
plugin, schema or not.

### The host refuses a wrong ABI

Today a plugin whose `zm_plugin_t.version` differs from `ZM_PLUGIN_ABI_VERSION` loads with a
warning. It becomes an error: the library is closed and the pipeline does not start. `hello` never
sets the field and must be fixed first.

The ABI number changes only for a breaking change. New host functions go in the reserved slots and
are null-checked by plugins, as `frame_analysed` is now.

`decode_detect` makes the same check on the `decode_ffmpeg` it opens.

A pipeline file on the command line may still name a library by `path`. That is a developer's tool:
the stdin pipeline zm-api sends and `configure` both refuse `path` already. The ABI check applies
to a library loaded that way too.

### One way to ask what is installed

`zm-core --catalog` prints the catalog as JSON and exits: the zm-next version, commit and ABI, the
hardware backends, every plugin with its origin, version and schema, and the rejected folders.

zm-api reads `plugins/manifest.json` and the schema files itself today. It should call `--catalog`
instead, so the rules above live in one place. Until it does, CMake keeps writing `manifest.json`
for the first-party directory and nothing in zm-next reads it. zm-api won't see third-party plugins
before it switches.

### Removing a plugin that is in use

- `configure` already answers `invalid_config` for a kind it doesn't know. The message becomes
  "plugin 'x' is not installed".
- A pipeline given at start (`--pipeline`, which zm-api uses) is checked against the catalog before
  anything loads. The worker exits 64 as it does today for a plugin that won't load, and the error
  on stderr names the missing or rejected plugin and the reason.
- zm-api already stops restarting a worker that fails the same way three times.

### Upgrading

A new plugin version takes effect when that monitor's worker next starts. Packages don't restart
workers. zm-api can tell a restart is due by comparing the versions in a worker's hello with
`--catalog`.

### For plugin authors

A dev package with `zm_plugin.h`, the small helper library behind `zm_plugin_log_*` and
`zm_plugin_publish_*`, a CMake config that provides the `plugin.json` function, the schema checker,
and a template plugin. CI builds the template outside the source tree and loads it.

*Built 2026-12-28 as step 2* (`cmake/ZmDevKit.cmake`, `sdk/`). Two things differ from the lines
above. The helpers ship as source (`plugin_utils.cpp`, 170 lines that need only `zm_plugin.h`) and
`zm_plugin()` compiles them into each plugin: a built library would tie authors to our compiler and
to Release flags that are `-march=native -flto`. And the checker enforces for a third-party plugin
only what it enforces for ours; the extra marks in the next section wait on a decision.

The shapes of the events plugins exchange (`detection`, `tracked_detection`, ...) become versioned
JSON schemas in that package. They are a table in `Plugin_Config_Reference.md` today.

### What a third-party schema must say (for step 2, not decided)

Raised by the zm-api agent on 2026-12-28 after reading step 1. zm-api refuses any plugin or setting
that isn't on its own list (`KNOWN_KINDS` and `CFG_KEYS` in `src/service/zmnext/graph.rs`), so that
someone who may edit a monitor can't make the worker read or write any file, load a library or
connect to an address of their choosing. Reading `--catalog` does not lift that. For a third-party
plugin the schema has to carry the same information, and the dev kit's checker has to enforce it:

- a schema is required, with `additionalProperties: false`, nested objects included,
- `x-server` on every setting that names a file, folder or library,
- `x-secret` on secrets and `x-choices: "models"` on model files, as now,
- a new keyword for a setting that names a host to connect to (proposed: `x-destination`),
- a new keyword that says a free string is harmless (proposed: `x-text`). zm-api would refuse to set
  any string with no `enum` and none of these marks, so a forgotten mark gives a setting nobody can
  use, and not a hole.

Our own schemas have the same gap in places (`lpr.log_dir` has no `x-server`), covered today by
zm-api's list. These marks guard against mistakes and against users, not against a hostile plugin.

Also for later: a third-party plugin that writes video or stills without declaring
`x-privacy: "sink"` gets past the mask rules. Treating a third-party plugin that declares nothing as
a sink would be safer.

### Linux packages

- zm-next installs as one tree under `/usr/lib/zm-next`: `zm-core`, `zm-infer`, `plugins/`,
  `plugins-third-party/`, and `lib/` with its own FFmpeg and ONNX Runtime (Ubuntu 24.04 has FFmpeg
  6.1; the build needs 7).
- Our plugins ship in a few packages grouped by what they depend on. Each plugin keeps its own
  version inside its package.
- The core package provides `zm-next-plugin-abi-1`. Every plugin package depends on it, ours and
  third-party, so `apt` refuses a mismatched pair.
- A third-party package is named `zm-next-plugin-<kind>` and installs one folder into
  `plugins-third-party`.
- The core package adds a zm-api drop-in that points `APP_ZMNEXT__WORKER__BINARY` at
  `/usr/lib/zm-next/zm-core`.

*Built 2026-12-28 as step 3* (`packaging/linux/`). What was decided there:

- One set of packages per system, built on that system against its own FFmpeg: Debian 13 (7.1),
  Ubuntu 24.04 (6.1) and 26.04 (8.0), Rocky 9 and 10 (7.1 from RPM Fusion), Fedora 45 (9.0 from RPM
  Fusion), openSUSE Tumbleweed (9.1 from Packman) and Arch. These are the systems zm-api supports,
  less Ubuntu 22.04, whose FFmpeg is 4.4.
- FFmpeg is the system's and is never bundled. Two earlier versions shipped FFmpeg 7 built from
  source (inside `zm-next`, then as `zm-next-ffmpeg`). That made one build serve every system, but
  it meant shipping GPL code, owning FFmpeg's security fixes, and running a different FFmpeg from
  the ZoneMinder beside it. zm-next builds unchanged against FFmpeg 6.1 to 9.1, so there was no
  need.
- On Rocky, Fedora and openSUSE the distribution's own FFmpeg has no software H.264 or H.265
  decoder, and it answers to the same library names as the full one. The rpm asks for RPM Fusion's
  `ffmpeg-libs` by name on Rocky and Fedora. On openSUSE the names do not differ, so Packman has to
  be set up first; the build's own decode test fails without it.
- Three packages: `zm-next` (core and 20 plugins), `zm-next-plugins-ai` (the 8 plugins that link
  ONNX Runtime, and Microsoft's release of the runtime) and `zm-next-dev` (`zm-next-devel` as an
  rpm).
- Built with `-DZM_PORTABLE=ON`: no `-march=native`, so each system's own compiler baseline.
- Each format's own tool works out the system libraries a package needs (`dpkg-shlibdeps`, rpm's
  dependency generator). The Arch package is written by hand and names them through a short table.
- A third-party author gets the package from `zm_plugin_package()` and `cpack -G DEB` or
  `cpack -G RPM`; on Arch, from a PKGBUILD of their own. A plugin that links FFmpeg gets its
  FFmpeg dependency the same way zm-next does.

- The NVIDIA build is a second pair of packages, `zm-next-cuda` and `zm-next-plugins-ai-cuda`,
  for Ubuntu 24.04. Each provides and conflicts with the CPU package it replaces, so a
  third-party plugin package installs against either. It is a whole second build and not an
  add-on, because `ZM_WITH_CUDA` also changes zm-core (the backend list in the hello) and
  `decode_ffmpeg` (the wait for an NVDEC surface). Making it an add-on means zm-core working out
  its backends from the plugins installed, and `decode_ffmpeg` building its CUDA path without the
  CUDA toolkit. Neither is done.
- The CUDA and cuDNN libraries stay NVIDIA's packages, as dependencies. They are over 2 GB
  installed and NVIDIA updates them. The driver is not a dependency: a container gets it from
  its host, and a host may have it from NVIDIA's installer, which no package manager knows about.

Not done: NVIDIA packages for the other systems, models, signed packages and a package repository
to install from.

## Order of work

Each is its own plan and pull request.

1. **Catalog and ABI in zm-next.** `plugin.json`, the scan, two directories, the ABI refusal,
   `--catalog`, the start-time check. Version becomes 0.2.0.
2. **Dev kit.** Install rules, CMake config, template, out-of-tree build in CI.
3. **Linux packages.** Built and install-tested in CI. Exact package groups are decided there.
4. **Event schemas.**
5. **zm-api** (its own thread): read `--catalog`, list the monitors that use a plugin, show when a
   restart is due.
6. **zm-web** (its own thread): mark third-party plugins.

## Open, not blocking step 1

- **Licence.** The core is AGPL and plugins link its helper library. A closed-source plugin needs
  the commercial licence or a written exception for the plugin interface. Steve's decision.
- **Trust.** A plugin runs inside the worker with the camera password in its config, and the
  privacy rules rely on what its schema declares. Third-party plugins are trusted code the admin
  chose to install. zm-web should say so where it labels them.

## Left to the builder

File and function names, test layout, the exact JSON key order of `--catalog`, and how the Windows
install script and the bench install script copy the new files.
