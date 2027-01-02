# Worker control protocol (zm-api ↔ zm-core)

Status: **Phase 1 in progress** (zm-next), 2026-09-14: authentication, hello, schemas, configure,
redaction, status codes and exit codes are built; contract transcripts remain. Proposed 2026-09-13. Sections marked
*Implemented* are built; the rest is still proposal. It replaces how zm-api configures,
supervises and talks to zm-next workers; media and analysis events keep the canonical stream-socket
protocol unchanged.

## Summary

zm-api configures a zm-next worker once, at spawn, by writing a plugin graph to its stdin, and learns
about it only from events and its exit status. That works, but the two sides each keep their own idea
of the contract and nothing checks one against the other. This proposal turns the existing worker
socket into a proper control session:

1. The worker starts **unconfigured**, with only `--monitor-id` and `--socket`.
2. It **authenticates** the connecting peer by kernel credentials.
3. It sends a **worker hello**: versions, installed plugins with config schemas, hardware backends,
   current state.
4. zm-api validates its graph against those schemas and sends **configure**, with secrets in a
   separate map. The worker answers with structured errors or applies it.
5. The worker reports typed **status** (streaming, auth failed, camera unreachable, degraded) on the
   canonical health codes.
6. zm-api **owns worker lifetime**: workers are its children, not services of their own, and stop
   with it (decided 2026-09-14, see Worker lifetime).

## How it works today

Checked against zm-api `03e30b2` and zm-next `9217bdf`.

| Channel | Today |
|---|---|
| Spawn | zm-api's daemon manager runs `zm-core --monitor-id <id> --pipeline - --socket <path>` and writes the full plugin graph, camera credentials included, to stdin (`zm-api src/daemon/manager.rs`). |
| Socket | zm-core listens on `stream_<id>.sock` (`chmod 0660`); zm-api connects. Out: HELLO / MEDIA / KEYFRAME / STATS / EVENT (canonical, same as zmc). In: zm-next extension types Subscribe `0x10`, Command `0x11` (→ Response `0x12`), Talkback `0x13`. |
| Files | `store` writes clips into the ZoneMinder events tree after the `recording_opening` → `assign_recording` handshake. |
| Reload | "Reload" regenerates the graph from the database and restarts the worker. There is no in-process reconfigure. |
| Errors | zm-core exits `1`–`5` for bad arguments or a pipeline that fails to load. zm-api logs the status and restarts with 5 s – 15 min backoff. |
| Lifetime | zm-api's systemd unit has `KillMode=mixed`, and `kill_orphan_daemons()` runs `pkill -9` on `zm-core` (and zmc etc.) at startup, so restarting zm-api restarts every worker. |

## Problems this fixes

Each of these is a property of the interface, not a one-off bug.

- **Contract drift.** zm-api keeps a hand-maintained `KNOWN_KINDS` list of zm-next plugins. At the
  time of writing it still lists `output_webrtc` and `output_mse` (removed from zm-next 2026-09-13)
  and `plate_export` (never existed). The same drift left zm-next unable to read `--pipeline -` or
  the `username`/`password` fields zm-api has sent since June (fixed in zm-next `2148992`).
- **Every failure looks like a crash.** A graph with a typo restart-loops forever with backoff
  instead of being reported once as invalid.
- **Camera lockout.** `capture_rtsp_multi` retries a `401` like any other failure. With
  `max_retry_attempts: -1` a wrong password is retried indefinitely, which locks many camera accounts.
  It publishes `StreamDisconnected` but none of the canonical health codes zmc uses.
- **No introspection.** zm-api cannot ask a worker its version, which plugins are installed, which
  hardware backend it found, or whether it is actually streaming.
- **Unauthenticated control.** Any process in the socket's group can send `stop`, `describe_now` or
  talkback audio. There is no peer credential check.
- **Config changes cost recording.** Changing a zone, a threshold or a password restarts the worker,
  losing its pre-event buffer.
- **Secrets are redacted by pattern.** zm-next scrubs `scheme://user:pass@` from logs, but the MQTT
  password, webhook `auth_header` and LLM `api_key` have no protection, and any plugin that logs its
  config would leak them.

## Goals and non-goals

Goals: one authoritative contract that both sides test against; configuration errors reported, not
crash-looped; typed worker and camera status; secrets scrubbed by value everywhere; room for in-place
reconfiguration.

Not goals: changing the media or analysis event wire (zmc and zm-api must keep sharing it); moving
the database into zm-next; putting several monitors in one worker (rejected in
`zm-api/docs/ZMNEXT_SHARED_INFERENCE_PLAN.md` for fault isolation); a network API on the worker;
running zm-next as a service of its own, outside zm-api.

## Design

### Transport

Same Unix socket, same 24-byte header, same additive rule: new types and codes are skipped by
consumers that don't know them. zm-core stays the listener (zm-api already reads zmc sockets as a
client, and a worker that listens can be reconnected to after a zm-api restart).

| Type | Direction | Status | Payload |
|---|---|---|---|
| `0x10` Subscribe | client → worker | exists | JSON `{video, audio, events}`. Turning video on sends the last keyframe straight away |
| `0x11` Command | client → worker | exists | JSON `{cmd, request_id, ...}` |
| `0x12` Response | worker → client | exists | JSON `{request_id, ok, message, data}` |
| `0x13` Talkback | client → worker | exists | `u32 codec` + audio |
| **`0x14` WorkerHello** | worker → client | **new** | JSON, see below |

STATS (`0x04`), sent to every client every 5 seconds, ends with a TLV list after its two canonical
u64 counts (sent, dropped). zmc sends the counts alone, and a reader that checks for at least 16 bytes
ignores the rest.

| Tag | Value | Meaning |
|---|---|---|
| `0x01` | u32, thousandths | Captured frames per second, on the stream the socket carries. When the camera doesn't send that stream (a masked live view comes from the encoder), its fastest stream |
| `0x02` | u32, thousandths | Frames per second checked for motion or objects. With several such plugins, the busiest. 0 without any |

A plugin that checks pictures calls `zm_frame_analysed()` for each one, whatever it finds.

Session state and camera health travel as EVENT (`0x06`) frames, reusing canonical codes where they
exist and adding a `0x04xx` worker range.

### Authentication

On accept, zm-core reads the peer's uid with `SO_PEERCRED` (Linux) / `getpeereid` (macOS).

- **Control peers**: uid equal to the worker's own euid, or a uid passed as `--control-uid` (zm-api's
  service user). They may send any Command, Configure and Talkback.
- **Observers**: any other peer allowed by the socket's file mode. They receive media and events.
  Their Commands and Talkback get `{"ok":false,"message":"forbidden"}` and are not dispatched.

The socket stays `0660`; the uid check is what separates observing from controlling.

*Implemented 2026-09-14:* `WorkerLink::Config::control_uids` (empty = own euid) and
`zm-core --control-uid <uid>` (repeatable; own euid always included). A peer whose uid can't be read
is an observer. It gates every Command, including configure, and Talkback.

**Windows.** There are no uids, so the same rule uses user SIDs. On accept, zm-core asks the socket
for the peer's process id (`SIO_AF_UNIX_GETPEERPID`), opens that process's token and reads its user
SID. Control peers run as the worker's own user or one passed as `--control-sid`, which takes a SID
(`S-1-5-80-...`) or an account name (`"NT SERVICE\zm-api"`, `HOST\user`) and is repeatable.
`--control-uid` is rejected on Windows. A peer zm-core can't open (another user's process it has no
query right to) is an observer. The socket file has no `0660`: who may connect at all is the
file's ACL, inherited from its directory, so put the socket in a directory only zm-api's and the
worker's accounts can write (`C:\ProgramData\zm-next\` with a tightened ACL, for example). AF_UNIX
paths are limited to 108 bytes.

*Implemented 2026-12-05:* `WorkerLink::Config::control_sids` (empty = own SID) and
`zm-core --control-sid` (own SID always included).

### Worker hello

Sent to every peer right after accept, before the cached HELLO/snapshot/keyframe replay.

```json
{
  "protocol": {"canonical": 1, "control": 1},
  "zm_next": {"version": "0.2.0", "commit": "525a391", "plugin_abi": 1},
  "monitor_id": 21,
  "state": "running",
  "pipeline_hash": "sha256:fa7a5e2e…",
  "plugins": [
    {"kind": "capture_file", "origin": "bundled", "version": "0.2.0", "schema_sha256": null},
    {"kind": "capture_rtsp_multi", "origin": "bundled", "version": "1.0.0", "schema_sha256": "sha256:9ab2…"}
  ],
  "hw": {"backends": ["metal"]},
  "secrets_fingerprint": "sha256:8489f816…",
  "control_peer": true
}
```

- `state`: `unconfigured` | `configuring` | `running` | `failed` (the pipeline
  would not load, or the camera input, a recorder or a stage in front of a recorder did not start;
  the worker has no pipeline until the next configure). Any other plugin that doesn't start is left
  out: the state is `running` and a `worker_degraded` names it.
- `pipeline_hash`: SHA-256 of the active pipeline (keys sorted, compact) with every secret value
  replaced by `"<secret>"`. Secret values are those at keys marked `x-secret` in the plugin's schema,
  at `password`, `username`, `auth_header`, `api_key`, `token`, `secret` for any plugin, and wherever
  configure gave a `$secret` reference. Safe for any peer; unchanged by a password change.
- `secrets_fingerprint` (**control peers only**): SHA-256 of `salt` + the pipeline's secret values
  in a stable order, or `null` if the pipeline has none. It tells zm-api whether a running worker
  already has the secrets it would send. The salt is `secrets_salt` from the last configure (empty
  when the worker was started with `--pipeline`). Observers never receive it: unsalted, a hash of
  a short password can be brute-forced.
- `plugins`: every installed plugin the worker can use, sorted by `kind`, whether or not the
  pipeline uses it (see Plugin folders). `origin` is `bundled` or `third_party`. `version` is the
  plugin's own, from its `plugin.json`. `schema_sha256` is `null` for a plugin without a schema.
  Schemas are fetched on demand (below) so the hello stays small. The list is read once, when the
  worker starts.
- `plugins_rejected`: present only when a plugin folder can't be used. Each entry has the folder's
  name as `kind`, its `origin`, its `dir` and the `reason`.
- `hw.backends`: hardware detection backends compiled in (`cuda`, `metal`, `vaapi`, `vulkan`,
  `openvino`). Available decoders aren't reported yet.
- `catalog_error`: present only if the bundled plugin directory couldn't be read.

*Implemented 2026-09-14:* message type `0x14`, `zm/WorkerHello.{hpp,cpp}`, `WorkerLink::setWorkerHello`.
zm-core rebuilds it on every state change; peers already connected see the change as a
`worker_state` event. `commit` is taken when CMake configures, so it can lag a rebuild without
reconfiguring.

### Plugin folders

*Implemented 2026-12-28, zm-next 0.2.0.* A plugin is one folder that describes itself:

```
plugins/tracker/
  plugin.json            written by the build (cmake/ZmPlugin.cmake)
  tracker.so             .dylib on macOS, .dll on Windows
  tracker.schema.json    settings schema, optional
```

```json
{"kind": "tracker", "version": "1.0.0", "plugin_abi": 1,
 "zm_next_min": "0.2.0", "requires": ["decode_ffmpeg"], "vendor": "zm-next"}
```

A plugin kept outside this tree is built into the same folder by the dev kit
(`cmake --install build --component devkit`; guide in `sdk/README.md`).

| Key | Required | Meaning |
|---|---|---|
| `kind` | yes | The plugin's name. It must be the folder's name: lower-case letters, digits and `_`. |
| `version` | yes | The plugin's own version. For ours it is the schema's `x-plugin-version`, or the zm-next version without a schema. |
| `plugin_abi` | yes | The `ZM_PLUGIN_ABI_VERSION` it was built with. |
| `zm_next_min` | no | The oldest zm-next it works with. |
| `requires` | no | Other plugin kinds it loads itself. `decode_detect` lists `decode_ffmpeg`. |
| `vendor` | no | Text for display. Nothing trusts it. |

zm-core looks in two directories beside its executable:

- `plugins/` holds the plugins from zm-next's own packages. Their origin is `bundled`.
- `plugins-third-party/` holds everything else. Their origin is `third_party`. The directory need
  not exist.

The directory decides the origin, never the plugin. Installing a plugin adds a folder, removing one
deletes it, upgrading replaces it. A worker reads the folders once, at start, so a change takes
effect when that worker restarts.

A folder with a `plugin.json` is rejected, and reported with the reason, when:

- `plugin.json` is not JSON or lacks a required key,
- `kind` is not the folder's name,
- `plugin_abi` is not the host's,
- `zm_next_min` is newer than this zm-next,
- the library is missing,
- it is in `plugins-third-party/` and `plugins/` has a folder of that name, a plugin or not,
- a kind in `requires` is not installed.

A folder without a `plugin.json` is not a plugin and is skipped.

A pipeline node's `kind` opens the library the catalog listed for it, so what runs is what the hello
described.

The host also checks the ABI of every library it loads, whatever named it: one whose
`zm_plugin_t.version` is not `ZM_PLUGIN_ABI_VERSION` is closed and the pipeline does not start.
The ABI number changes only for a breaking change. New host functions go in the reserved slots and
plugins check them for null, as they do `frame_analysed`.

`zm-core --catalog` prints what is installed and exits, for a reader with no worker running:

```json
{
  "zm_next": {"version": "0.2.0", "commit": "525a391", "plugin_abi": 1},
  "hw": {"backends": ["cuda"]},
  "plugins": [
    {"kind": "tracker", "version": "1.0.0", "origin": "bundled", "vendor": "zm-next",
     "dir": "/usr/lib/zm-next/plugins/tracker", "requires": [],
     "schema_sha256": "sha256:…", "schema": {…}}
  ],
  "plugins_rejected": [
    {"kind": "acme_counter", "origin": "third_party",
     "dir": "/usr/lib/zm-next/plugins-third-party/acme_counter",
     "reason": "built for plugin ABI 2, this zm-next has 1"}
  ]
}
```

`plugins/manifest.json` is still written by the build for zm-api up to 3.0.0-alpha.3, which reads
it. zm-core does not, and it lists no third-party plugin. zm-api should call `--catalog` instead.

### Plugin schemas

Each plugin ships `plugins/<kind>/<kind>.schema.json`, a JSON Schema (2020-12 subset: `type`,
`properties`, `required`, `enum`, `minimum`/`maximum`, `items`, `additionalProperties`, `default`,
`description`, `oneOf`), copied next to the built library and installed with it. Extra keywords:
`x-plugin-kind`, `x-plugin-version`, `"x-secret": true` on secret properties, `x-not-config`,
the keys the plugin's source reads that aren't config (event fields, server responses), and
`x-frames`, the video a plugin takes and sends on: `{"in": "compressed" | "decoded", "out": ...}`,
either side optional. `configure` rejects a node whose `in` differs from what its parent sends (an
input sends compressed video; a plugin with no `out` passes on what it received). So `privacy_mask`
under a capture, or `store` under a decoder or a mask with no encoder between, is an
`invalid_config` error and no longer a pipeline that runs and silently does nothing.
`"x-privacy": "mask"` marks a plugin that hides parts of the picture and `"x-privacy": "sink"` one
that writes video or stills to disk. `"x-privacy-when": "<key>"` makes it a sink only while that
config key is set (`lpr` with `log_dir`). A pipeline with a mask may not have a sink outside the masked
branch, or a `worker_stream` that is not a masked encoder's output, without the overrides listed
under **privacy_mask** in `docs/Plugin_Config_Reference.md`.
`tools/check_plugin_schemas.py` (ctest `PluginSchemaCheck`) fails when a schema property isn't read
by the source or the source reads a key the schema doesn't account for.

For an editor that builds its forms from the schemas (zm-web's pipeline configurator), each one also has:

| Keyword | On | Meaning |
|---|---|---|
| `x-ui` | plugin | `label`, one-line `summary`, and `group`: `source`, `video`, `motion`, `detect`, `track`, `understand`, `output` or `record`. A plugin without it (`hello`, `capture_file`) is not for users. |
| `x-events` | plugin | `out`: event types it publishes. `in`: event types it acts on; unless another stage publishes at least one of them, it does nothing. Events reach every stage wherever it sits, so this is worth a warning, not an error. A plugin that acts on any event, or can work without one, has an empty `in`. |
| `x-frames.pixels` | plugin | Pixel formats it reads. The decoder above must have one of them as `output_format` (`gray8` is `gray`). `configure` doesn't check this. |
| `title` | setting | Short label. |
| `description` | setting | Help line for someone who runs cameras: short, and other settings go by their title. Developer detail goes in `$comment`. |
| `x-auto` | setting | The value that lets zm-next choose, always the default. Show it as "Automatic", not as a number. |
| `x-advanced` | setting | Most people should leave it alone. |
| `x-unit` | setting | Unit to show, such as `s`, `px` or `fps`. |
| `x-server` | setting | zm-api sets it. Never offer it, and refuse it from a client. `frame_width` and `frame_height` are the size of the pictures the stage gets; many stages do nothing while they are 0. |
| `x-choices` | setting | Values come from zm-api's model list: `models`, or `classes` for the chosen model's class ids. |
| `deprecated` | setting | Read, but does nothing. |

The same check fails when any of these is missing or an `in` event has no publisher, when a plugin has no
schema, and when an example in `pipelines/` is one `configure` would refuse.

`{"cmd":"describe_plugins","kinds":["tracker"]}` returns `data: {"tracker": {"version": "…",
"schema": {…}}}`; omitting `kinds` returns every plugin with a schema, and a kind without one maps
to `null`. zm-api caches by `schema_sha256` and replaces `KNOWN_KINDS` and its hand-written
validation with schema validation.

*Implemented 2026-09-14:* schemas for the 16 kinds zm-api's generator emits: `analytics_rules`,
`capture_rtsp_multi`, `decode_detect`, `decode_ffmpeg`, `detect_onnx`, `encode_ffmpeg`,
`llm_event_review`, `motion_pixel_diff`, `output_mqtt`, `output_webhook`, `privacy_mask`,
`review_export`, `store`, `store_snapshot`, `tracker`, `zones`. *2026-12-26:* every plugin except
`hello` and `capture_file`.

### Configure

```json
{
  "cmd": "configure",
  "request_id": 17,
  "pipeline": {
    "plugins": [
      {"id": "capture", "kind": "capture_rtsp_multi",
       "cfg": {"streams": [{"url": "rtsp://10.0.0.5/Streaming/Channels/102",
                            "username": {"$secret": "cam.user"},
                            "password": {"$secret": "cam.pass"}}]},
       "children": [ … ]}
    ]
  },
  "secrets": {"cam.user": "admin", "cam.pass": "p@ss:w/d"},
  "secrets_salt": "c2FsdC1mcm9tLXptLWFwaQ",
  "apply": "restart"
}
```

The worker:

1. **Validates** every node against its plugin's schema, checks that every `$secret` reference exists
   and that every `x-secret` key is given as a reference, not a literal. On failure it changes
   nothing and responds `ok:false` with `data.errors`:
   ```json
   [{"path": "plugins[0].children[1].cfg.iou_threshold", "message": "must be <= 1"},
    {"path": "plugins[0].cfg.streams[0].password", "message": "secret must be a $secret reference"}]
   ```
2. **Resolves** references into the config each plugin receives, so the plugin ABI is unchanged,
   and keeps `secrets_salt` (chosen by zm-api, stored with the monitor) for the hello's
   `secrets_fingerprint`.
3. **Registers** every secret value with core's redaction set (below).
4. **Applies**. `apply: "restart"` stops the running pipeline and starts the new one inside the same
   process: the socket, its clients and the worker's state survive. A later `apply: "hot"` lets
   plugins that implement an optional `reconfigure` hook change settings without stopping.
5. Responds `ok:true` with `data.pipeline_hash`, then emits `worker_state` `running`. If the pipeline
   can't record as configured it responds `apply_failed` with `data.error` naming the plugin, and
   emits `failed`.

The same message rotates a password: configure again with a new `secrets` map.

*Implemented 2026-09-14* (`zm/WorkerConfig.{hpp,cpp}`, `src/zm-core.cpp`), with these specifics:

- `zm-core --socket <path> --monitor-id <id>` without `--pipeline` starts `unconfigured`.
  `--pipeline <file|->` still starts `running`; a later configure replaces that pipeline.
- The validator covers the keywords the plugin schemas use (`type`, `enum`, `minimum`, `maximum`,
  `exclusiveMinimum`, `exclusiveMaximum`, `properties`, `required`, `additionalProperties`,
  `items`); others are ignored. A plugin without a schema only has its `$secret` references checked.
  Node keys are limited to `id`, `kind`, `cfg`/`config`, `children`, `queue_depth`, and
  `worker_stream` and `allow_unmasked_live` (top-level node only; see
  `docs/Plugin_Config_Reference.md`); `path` is
  rejected, so a control peer can't make the worker load an arbitrary library. Error messages never
  include the rejected value.
- Other failures: `message` `"apply_failed"` with `data.error` when the pipeline validates but a
  plugin library won't load or was built for another plugin ABI (state becomes `failed`;
  `data.error` names the library), and `"stopping"` if a stop is in progress.
- A `kind` that isn't installed is `invalid_config` with "plugin 'x' is not installed", or
  "plugin 'x' is installed but can't be used: <reason>" for a rejected folder.
- Events: `worker_state` `configuring` (reason `configure`), then `running` (reason `configured`)
  or `failed` (reason = the error). They are enqueued before the Response.
- Apply restarts the plugins in the same process; the socket and its clients stay connected. The
  capture connection and pre-event buffer do not survive yet (Open questions).
- `apply` accepts only `"restart"`.

### Secret redaction

Core already sits on every plugin output path: the host `log` function, `publish_evt`, and
`WorkerLink::publishEventJson`. Each passes its text through one filter that replaces:

- every registered secret value (exact match, including its percent-encoded form), and
- any `scheme://user:pass@` userinfo (the existing `redact_text`).

This covers all plugins, including ones not written yet, and the MQTT, webhook and LLM keys. The
per-call-site redaction in `capture_rtsp_multi` stays as a second layer.

*Implemented 2026-09-14:* `zm/Redactor.{hpp,cpp}`, applied in the host `log` and `publish_evt`
(`PluginManager.cpp`) and `WorkerLink::publishEventJson`. Registered values: every secret the
pipeline holds by key name or reference, from configure or `--pipeline`, each in raw,
percent-encoded and JSON-escaped form, replaced by `***`. Limits:

- Values shorter than 4 characters are not matched in free text (replacing every `"1"` would
  corrupt events). They still never reach the hello, and URL userinfo is still scrubbed.
- Text written straight to stdout/stderr instead of through the host log is not filtered. Plugins
  log through the host; the remaining source is libraries such as FFmpeg's own `av_log` output.

### Status

EVENT frames, `StreamId::Monitor`. The detail is a JSON object: in the JSON detail TLV `0x10` for
the zm-next `0x04xx` codes, and in the message TLV `0x02` for the canonical lifecycle codes (as
zmc-compatible consumers already read them). Status codes, unlike `0x03xx` analysis events, replace
the on-connect snapshot.

*Implemented 2026-09-14:* the `0x0101`/`0x0102`/`0x0105`/`0x0106`/`0x0402` rows, emitted by
`capture_rtsp_multi` (`plugins/capture_rtsp_multi/reconnect_policy.hpp`), the `0x0401`–`0x0403`
constants and WorkerLink mapping, and `0x0401` worker_state from zm-core (reasons `started`,
`command_line`, `configure`, `configured`, or the apply error). A connecting client gets the latest
worker_state and then the latest other status event, so one doesn't hide the other. `connection_failed` also carries `attempt`; it is sent once per
outage and then at most once a minute.

| Code | Name | When | Detail |
|---|---|---|---|
| `0x0001` | snapshot | on connect (exists) | now also includes `worker_state` |
| `0x0101` | connection_failed | a stream cannot connect (canonical, now emitted by zm-next) | `stream_id`, `error`, `retry_in_sec` |
| `0x0102` | connection_restored | canonical | `stream_id` |
| `0x0105` | capture_failed | stream dropped after streaming | `stream_id`, `error` |
| `0x0106` | capture_resumed | canonical | `stream_id` |
| `0x0201` | state_changed | the alarm state changes (canonical, emitted by zm-next since 2026-12-05) | see "Trigger and alarm state" |
| **`0x0401`** | worker_state | state changes | `state`, `pipeline_hash`, `reason` |
| **`0x0402`** | stream_auth_failed | camera answered 401/403 | `stream_id`, `retry_in_sec` |
| **`0x0403`** | worker_degraded | a dependency is down (the shared inference daemon, the GPU, a model, the video encoder) or a plugin did not start, and a stage is skipped | `component`, `effect`, `degraded`, `reason` |

**Auth backoff.** On 401/403 capture stops normal reconnect backoff and waits 60 s, doubling to 15
min, publishing `stream_auth_failed` each time. A successful login, or (once built) a configure with
new secrets, resets it. `max_retry_attempts` counts consecutive failures of both kinds; `-1` retries
forever. Measured on a mediamtx camera with a wrong password: 2 logins in 126 s (60 s apart), where
the network backoff would have made one every 1-30 s.

### Trigger and alarm state

*Implemented 2026-12-05* (`core/include/zm/AlarmState.hpp`, wired in `src/zm-core.cpp`).

The worker keeps ZoneMinder's alarm state for its monitor and reports each change as the
canonical `0x0201` state_changed event, the same one zmc sends:

| TLV | Value |
|---|---|
| `0x03` state id, `0x04` previous state id | ZoneMinder's `Monitor::State`: 1 IDLE, 3 ALARM, 4 ALERT (2 PREALARM is not used) |
| `0x06` state name | `IDLE`, `ALARM`, `ALERT` |
| `0x02` message | the cause, worded as ZoneMinder does: `Object:person, dog`, `Motion`, `Audio`, another trigger's type, or the forced cause; empty on a timeout |
| `0x10` JSON detail | `{type, state, state_id, prev_state_id, cause, score, forced}` |

`score` is 0-100 from the best detection confidence, the trigger event's own `score` when it has
one, 0 when it carries neither, or the forced score. A connecting client gets the latest state_changed after worker_state, in its
own slot, so it does not hide stream health.

How the state moves:

- A trigger event from a plugin raises ALARM. Triggers are the recorder's: the `store` node's
  `trigger_types`, or motion, detection, audio_event and tracked_detection when it sets none.
- A detection event in which every object has `"still": true` or `"tentative": true` is not a
  trigger, for the alarm or the recorder. The detector marks an object still once it has been seen in
  one place for `still_after` seconds: a parked car is detected again whenever something moves near
  it. With `confirm_looks` above 1 it marks an object tentative until it has been found in that many
  pictures and has moved, or is a person who has been there for 3 s. Something smaller than 1/36 of the
  picture stays tentative, unless it is a person who has moved. The boxes go out at once either way.
- 2 s after the last trigger the state drops to ALERT, and after the recorder's `post_roll_sec`
  (10 s without a `store` node) to IDLE. A trigger during ALERT returns to ALARM.

The `trigger` command forces the state, as zmtrigger and zmu do for zmc. It needs a control peer.

```json
{"cmd":"trigger","request_id":7,"action":"on","cause":"Forced Web","score":200}
```

| `action` | Effect |
|---|---|
| `on` | ALARM until `off` or `cancel`, whatever the plugins report. `store` records a clip for as long as it lasts, even if `trigger_types` would not match, with `cause` as the event cause. |
| `off` | IDLE until `on` or `cancel`. `store` ignores triggers; a clip already open runs out its post-roll. |
| `cancel` | Back to following the plugins. A forced alarm winds down through ALERT. |

`cause` defaults to `Forced` and `score` (0-255) to 255. The response is
`{"ok":true,"message":"triggered","data":{"state":"ALARM","state_id":3}}`, or `bad_request` for
any other action. A forced state survives a `configure`; it ends with the process.

### Worker lifetime

zm-next is not a service of its own. zm-api spawns each worker as its child and is its only
supervisor; a zm-api restart or upgrade restarts the workers, and recording pauses for that long.
An earlier draft of this document proposed separate systemd units that outlive zm-api and are
adopted on restart; that was dropped on 2026-09-14.

What the protocol still provides within that model:

- `pipeline_hash` and `secrets_fingerprint` let zm-api check that a running worker has the
  configuration it expects (after a configure, or when a monitor's settings change) without
  restarting it.
- `configure` changes a running worker's pipeline in place, so a settings change no longer needs a
  new process.
- zm-api stops workers it spawned by pid (`stop` command, then a signal), not by `pkill` pattern.

### Exit codes

With configuration moved to the socket, the worker exits only on `stop`, a signal, or a fatal startup
error. Fixed codes so a supervisor can decide whether a restart can help:

| Code | Meaning | Restart? |
|---|---|---|
| 0 | stopped on request | no |
| 64 | bad command line, or a `--pipeline` that doesn't parse, names a plugin that isn't installed or was rejected (stderr names it and says why), or whose plugins don't load | no |
| 69 | socket path unusable (permissions, in use) | after operator action |
| 70 | internal error / crash | yes, with backoff |

*Implemented 2026-09-14.* Unknown command-line arguments are now an error (64) instead of being
ignored. A crash by signal still shows as a signal, not 70.

## Migration

**Phase 1, zm-next** (backward compatible):
- peer credential check and the `forbidden` response;
- `0x14` WorkerHello, `describe_plugins`, schemas for every plugin (start with the ones zm-api's
  generator emits);
- `configure` with `apply: "restart"`, `$secret` resolution, core-wide redaction;
- capture: canonical health codes, `0x0402` and auth backoff;
- `--pipeline <file|->` still accepted: the worker starts `running` with that pipeline, exactly as today.

**Phase 2, zm-api:**
- read the worker hello; validate graphs against schemas; drop `KNOWN_KINDS`;
- send `configure` instead of stdin, falling back to `--pipeline -` when no hello arrives (older zm-next);
- surface `worker_state`, `stream_auth_failed`, `worker_degraded` in the API and UI;
- stop workers by the pid it spawned, not by `pkill` pattern.

**Phase 3:** hot reconfigure for plugins that support it; remove the stdin path.

## Testing

- zm-next ships `tests/contract/` with the schemas and golden transcripts: hello; configure accepted;
  configure rejected with each error kind; secret references; status sequences for auth failure and
  recovery.
- zm-api's CI replays the transcripts against its client and runs its generated graphs through
  schema validation. zm-next's CI runs the same graphs through a real `zm-core` against a
  password-protected test camera.
- Integration (see the ZoneMinder-install CI discussion): reconfigure a recording zm-next monitor
  through zm-api; the socket stays connected and recording resumes without a new worker process.

## ZoneMinder upstream

Message type `0x14` and EVENT codes `0x0401`–`0x0403` must be reserved in the canonical spec
(`docs/stream_socket.rst` on the fork branch) alongside the existing zm-next extensions. zmc could
adopt the worker hello and typed health codes later; nothing here requires it.

## Alternatives considered

| Option | Why not |
|---|---|
| Keep stdin, add schemas only | Fixes drift but not error reporting, reconfigure, credential rotation or lifetime. |
| gRPC or HTTP control API in zm-core | Adds a large dependency and a network surface to a deliberately small C++ worker. |
| Separate control socket | Two connections to authenticate and supervise per monitor for no functional gain. Worth revisiting only if ZoneMinder upstream objects to zm-next types in the shared protocol. |
| Worker pulls config from zm-api or the database | Breaks "zm-next has no database" and gives the worker a credential of its own to protect. |
| Secrets over a separate fd or systemd credentials | Secure, but ties zm-next to systemd and still leaves errors, reconfigure and drift unsolved. |
| One worker for many monitors | Widens the blast radius of a crash; already rejected in the shared inference plan. |

## Open questions

- Whether `apply: "restart"` keeps the capture connection and pre-event buffer when only downstream
  stages change (desirable; needs a pipeline diff).
- Schema coverage for nested plugin configs that are free-form today (`analytics_rules.rules`,
  `privacy_mask.dynamic`).
- More than one control peer at once (zm-api plus an admin tool): serialise configures, or reject a
  second controller.
- Whether the shared inference daemon (`zm-infer`) gets the same hello/configure session. *(Its
  reporting is settled: a worker whose daemon is unreachable publishes `worker_degraded`
  `{component:"zm-infer", effect:"detections_dropped", degraded:true, reason}` once, and
  `degraded:false` on recovery.)*
