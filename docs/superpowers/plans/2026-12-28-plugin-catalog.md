# Plugin catalog and ABI check: implementation plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** zm-core finds its plugins by scanning self-describing folders in two directories, refuses a plugin built for another ABI, and can print what is installed.

**Architecture:** The build writes a `plugin.json` into each plugin folder. `load_catalog` reads those files from `plugins/` and `plugins-third-party/` beside the executable and returns accepted plugins plus rejected folders with reasons. The hello, `configure` validation, a new `--catalog` flag and a start-time check all read that one catalog. `PluginManager` turns its ABI warning into an error.

**Tech stack:** C++20, nlohmann-json, CMake (`string(JSON)`, needs 3.19), GoogleTest, Python 3 for the schema checker and the CLI test.

**Spec:** `docs/superpowers/specs/2026-12-28-plugin-packaging-design.md`, step 1 of "Order of work".

## Global constraints

- `plugin.json` keys: `kind`, `version`, `plugin_abi` required; `zm_next_min`, `requires`, `vendor` optional.
- `kind` equals the folder name and matches `[a-z0-9_]+`.
- Directories: `<dir of zm-core>/plugins` (origin `bundled`) and `<dir of zm-core>/plugins-third-party` (origin `third_party`).
- zm-next version becomes `0.2.0`. `ZM_PLUGIN_ABI_VERSION` stays `1`.
- `manifest.json` is still written by CMake and no longer read by zm-next.
- A pipeline that names a missing or rejected plugin at start exits 64.
- Core builds with `-Wall -Werror`. Every plugin config key change needs its schema updated (none here).

## Review focus

1. `plugin.json` that parses but has wrong types (`"kind": 5`, `"plugin_abi": "1"`): rejected with a reason, no exception.
2. Entries in a plugins directory that are not plugin folders (`manifest.json`, `.DS_Store`, a folder with no `plugin.json`): ignored, not rejected.
3. No `plugins-third-party` directory, which is the normal install: no error and no `catalog_error`.
4. `requires` chains where the required plugin is itself rejected, and two plugins that require each other with one missing a library: all dependants rejected, and the scan ends.
5. Folder names outside `[a-z0-9_]+` (`Tracker`, `my.plugin`): rejected, naming the rule.

Each has a test in Task 2.

---

### Task 1: the build writes `plugin.json`

**Files:**
- Create: `cmake/ZmPlugin.cmake`
- Modify: `CMakeLists.txt` (version `0.2.0`, include the module), `plugins/CMakeLists.txt` (`zm_add_plugin` calls it), `plugins/hello/hello.cpp` (set `plugin->version = ZM_PLUGIN_ABI_VERSION`), `tools/check_plugin_schemas.py`
- Test: ctest `PluginSchemaCheck`

**Interfaces:**
- Produces: `zm_write_plugin_json(<kind> DIR <output dir> [VERSION <v>] [REQUIRES <kind>...] [VENDOR <text>] [ZM_NEXT_MIN <v>])`. Writes `<output dir>/plugin.json` at configure time with `plugin_abi` read from `ZM_PLUGIN_ABI_VERSION` in `core/include/zm_plugin.h`, and adds an `install(FILES ...)` beside the schema's.
- Produces: `build/plugins/<kind>/plugin.json` for every kind `zm_add_plugin` registers. `VERSION` is the schema's `x-plugin-version`; without a schema it is `${CMAKE_PROJECT_VERSION}`. `VENDOR` is `zm-next`. `decode_detect` gets `REQUIRES decode_ffmpeg`.

- [ ] **Step 1: make the check fail.** Add `--plugins-dir <dir>` to `check_plugin_schemas.py`: for every kind in the manifest, `<dir>/<kind>/plugin.json` must exist, have `kind == <kind>`, an integer `plugin_abi`, and a `version` equal to the schema's `x-plugin-version` when the plugin has a schema. Pass `--plugins-dir ${CMAKE_CURRENT_BINARY_DIR}` in the `PluginSchemaCheck` test. Run `ctest -R PluginSchemaCheck`: fails with "plugin.json is missing" per kind.
- [ ] **Step 2: write `cmake/ZmPlugin.cmake`** and call it from `zm_add_plugin`. Set the project version to `0.2.0`. Fix `hello`.
- [ ] **Step 3:** `ctest -R PluginSchemaCheck` passes; `cat build/plugins/decode_detect/plugin.json` shows `"requires": ["decode_ffmpeg"]`.
- [ ] **Step 4: commit.**

### Task 2: the catalog is a scan

**Files:**
- Modify: `core/include/zm/WorkerHello.hpp`, `core/src/WorkerHello.cpp`, `core/include/zm/platform.hpp`, `core/src/platform.cpp`, `core/src/PipelineLoader.cpp`, `src/zm-core.cpp` (call site only)
- Test: `core/tests/test_worker_hello.cpp`, `core/tests/test_pipeloader.cpp`

**Interfaces:**
- Produces, in `zm::worker`:

```cpp
enum class Origin { Bundled, ThirdParty };
const char* origin_name(Origin);                 // "bundled" | "third_party"

struct PluginInfo {                              // existing fields, plus:
    Origin origin = Origin::Bundled;
    std::string dir;                             // the plugin's folder
    std::vector<std::string> needs;              // plugin.json "requires"
};
struct RejectedPlugin { std::string kind, dir, reason; };   // kind = folder name
struct Catalog {
    std::vector<PluginInfo> plugins;             // sorted by kind
    std::vector<RejectedPlugin> rejected;        // sorted by dir
    std::string error;                           // the bundled directory can't be read
    const PluginInfo* find(const std::string& kind) const;
    const RejectedPlugin* find_rejected(const std::string& kind) const;
};
struct CatalogDirs { std::string bundled, third_party; };   // third_party may be "" or absent
struct Host { uint32_t plugin_abi; std::string version; };

Catalog load_catalog(const CatalogDirs& dirs, const Host& host);
bool version_at_least(const std::string& have, const std::string& want);  // dotted numbers
```

- Produces, in `zm`: `const std::string& third_party_plugins_dir();` (sibling of `plugins_dir()`, named `plugins-third-party`) and `std::string plugin_library_path(const std::string& kind);` (the bundled library if that file exists, else the third-party one if it exists, else the bundled path).
- `PipelineLoader` resolves `kind` through `plugin_library_path`.

Reject reasons, exact text (tests match on the quoted part):
- `"plugin.json is not valid JSON"`
- `"plugin.json needs kind, version and plugin_abi"` (missing or wrong type)
- `"kind 'X' does not match its folder"`
- `"folder name must be lower-case letters, digits and _"`
- `"built for plugin ABI N, this zm-next has M"`
- `"needs zm-next X or newer, this is Y"` and `"zm_next_min 'X' is not a version"`
- `"<kind><ext> is missing"`
- `"a plugin named 'X' ships with zm-next"`
- `"needs plugin 'X', which is not installed"`

- [ ] **Step 1: write failing tests** in `test_worker_hello.cpp`. Change the fixture to write `plugin.json` and an empty `<kind><ZM_PLUGIN_EXT>` file per plugin under `dir/"plugins"`, with a helper `add(root, kind, json_text)`. Tests:
  - `CatalogReadsPluginFolders`: three bundled kinds come back sorted, with version from `plugin.json`, `origin == Bundled`, schema hash set where a schema exists.
  - `ThirdPartyPluginsAreMarked`: a kind under the third-party dir has `origin == ThirdParty`.
  - `MissingThirdPartyDirIsFine`: no error, no rejects.
  - `MissingBundledDirIsReported`: `error` non-empty, no throw.
  - `IgnoresWhatIsNotAPluginFolder`: `manifest.json`, `.DS_Store` and a folder with only a library: no plugin, no reject.
  - `RejectsBadPluginJson`: one case per reason above, including wrong types and `Tracker` / `my.plugin` folder names.
  - `ThirdPartyCannotTakeABundledName`: bundled stays, third-party copy rejected.
  - `RejectsPluginsWhoseRequirementIsGone`: `a` requires `b`, `b` requires `c`, `c` has no library: all three rejected; `d` requires `e` and `e` requires `d`, both present: both accepted.
  - `VersionAtLeast`: `("0.2.0","0.2.0")`, `("0.10.0","0.9.9")` true; `("0.1.9","0.2.0")` false; `("0.2","0.2.0")` true; `("x","0.1")` false.
- [ ] **Step 2: run** `ctest -R WorkerHelloTest`: does not compile.
- [ ] **Step 3: implement.** The `requires` pass repeats until no plugin is removed.
- [ ] **Step 4: write the failing `PipelineLoaderTest.KindResolvesThroughPluginLibraryPath`**: with no such file on disk, the path equals `plugins_dir() + "/hello/hello" + ZM_PLUGIN_EXT` as before. Implement `plugin_library_path` and use it.
- [ ] **Step 5:** update the `load_catalog` call in `zm-core.cpp` to pass both directories and the host facts. `ctest -R "WorkerHelloTest|PipelineLoaderTest|WorkerConfigTest"` passes.
- [ ] **Step 6: commit.**

### Task 3: hello and configure say where a plugin came from

**Files:**
- Modify: `core/src/WorkerHello.cpp`, `core/src/WorkerConfig.cpp`
- Test: `core/tests/test_worker_hello.cpp`, `core/tests/test_worker_config.cpp`

**Interfaces:**
- `hello_public`: each plugin entry gains `"origin"`; top-level `"plugins_rejected": [{kind, dir, reason}]` only when non-empty.
- `validate_node` message for an unknown kind: `"plugin 'X' is not installed"`, or `"plugin 'X' is installed but can't be used: <reason>"` when `find_rejected` has it.
- Produces: `std::vector<ConfigError> missing_plugins(const nlohmann::json& pipeline, const Catalog&)` in `zm/WorkerConfig.hpp`: one error per node whose `kind` the catalog lacks, same paths and messages as `validate_node`. Nodes with no `kind` are skipped.

- [ ] **Step 1: failing tests**: `HelloMarksOriginAndListsRejects`, `HelloOmitsRejectsWhenThereAreNone`, `UnknownKindSaysNotInstalled`, `RejectedKindSaysWhy`, `MissingPluginsWalksChildren`.
- [ ] **Step 2: run, see them fail. Step 3: implement. Step 4: pass. Step 5: commit.**

### Task 4: the host refuses a wrong ABI

**Files:**
- Modify: `core/include/zm/PluginManager.hpp`, `core/src/PluginManager.cpp`, `core/CMakeLists.txt` (a `fixture_bad_abi` library: `fixture_plugin.cpp` with `-DFIXTURE_ABI=99`), `core/tests/fixture_plugin.cpp`, `src/zm-core.cpp`, `plugins/decode_detect/decode_detect.cpp`
- Test: `core/tests/test_plugin_manager.cpp`

**Interfaces:**
- `bool PluginManager::loadPipeline(const std::vector<PluginConfig>&, std::string* error = nullptr);` On an ABI mismatch it closes the library, returns false and sets `error` to `"<file name> was built for plugin ABI N, this zm-next has M"`. A library that won't open sets `"<file name> could not be loaded: <dlerror>"`.
- `Worker::start` in `zm-core.cpp` passes that text on as its error.

- [ ] **Step 1: failing test** `RefusesAPluginBuiltForAnotherAbi`: `loadPipeline({fixture("bad_abi", "{}")}, &error)` is false and `error` contains `"plugin ABI 99"`. Also `LoadErrorNamesTheLibrary` for a path that doesn't exist.
- [ ] **Step 2: run, fails (loads with a warning). Step 3: implement, and add the same check after `init(&c->dec)` in `decode_detect`. Step 4: `ctest -R PluginManagerTest` passes. Step 5: commit.**

### Task 5: `--catalog` and the start-time check

**Files:**
- Modify: `core/include/zm/WorkerHello.hpp`, `core/src/WorkerHello.cpp`, `src/zm-core.cpp`, `CMakeLists.txt`
- Create: `tests/integration/catalog_cli.py`
- Test: `core/tests/test_worker_hello.cpp`, ctest `CatalogCliTest` (not on Windows)

**Interfaces:**
- Produces: `nlohmann::json catalog_json(const HelloFacts&, const Catalog&)`: `{"zm_next": {version, commit, plugin_abi}, "hw": {"backends": [...]}, "plugins": [{kind, version, origin, dir, schema_sha256, schema, requires}], "plugins_rejected": [...]}`, plus `catalog_error` when set. `schema` and `schema_sha256` are null without a schema.
- `zm-core --catalog` prints it, indented, and exits 0. It needs no other argument.
- With `--pipeline`, zm-core runs `missing_plugins` before opening the socket. Any result: each message on stderr as `plugin 'X' ...`, exit 64.

- [ ] **Step 1: failing unit test** `CatalogJsonHasSchemasAndRejects`.
- [ ] **Step 2: failing CLI test.** `catalog_cli.py <build dir>` copies `zm-core` and `plugins/hello` into a temp tree, then checks:
  - `--catalog` exits 0 and lists `hello` as `bundled` with `plugin_abi` 1;
  - with `plugins-third-party/extra` (a copy of hello renamed) it lists `extra` as `third_party`;
  - with `plugins-third-party/hello` it reports that folder under `plugins_rejected`;
  - `--pipeline -` given `{"plugins":[{"kind":"nope"}]}` exits 64 and stderr contains `plugin 'nope' is not installed`.
- [ ] **Step 3: implement. Step 4: both pass, and `IntegrationSmoke` still passes. Step 5: commit.**

### Task 6: install scripts and documents

**Files:**
- Modify: `packaging/windows/install-zmnext.ps1` (copy `plugin.json`), `bench/compare/install_zmnext_opt.sh` (comment only: its `*.json` copy already takes the file), `docs/Worker_Control_Protocol.md` (hello fields, catalog, `--catalog`, the not-installed message), `README.md` and `CLAUDE.md` (plugin folder, two directories).

- [ ] **Step 1: edit. Step 2: full `ctest` passes. Step 3: commit.**
