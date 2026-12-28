#pragma once
// WorkerHello — what a zm-next worker tells each peer that connects to its
// socket (message type 0x14, docs/Worker_Control_Protocol.md "Worker hello").
//
// Built from three inputs: the plugin catalog (the plugin.json and
// <kind>.schema.json of each installed plugin folder), the active pipeline
// JSON, and static facts (version, monitor id, hardware backends compiled in).
//
// Secrets never appear in the hello. pipeline_hash covers the pipeline with
// secret values replaced, so it is safe to show any peer. Whether the secrets
// changed is reported separately, only to control peers, as
// secrets_fingerprint = sha256(salt + secrets); zm-api holds the secrets anyway.
// A peer that could see the fingerprint unsalted could brute-force weak
// passwords, which is why observers never get it.

#include <nlohmann/json.hpp>

#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace zm::worker {

// Where a plugin was found. Bundled: the plugins directory beside zm-core, which
// zm-next's own packages fill. ThirdParty: the plugins-third-party directory
// beside it. The directory decides this, never what the plugin says of itself.
enum class Origin { Bundled, ThirdParty };
const char* origin_name(Origin origin);   // "bundled" | "third_party"

struct PluginInfo {
    std::string kind;
    std::string version;                 // plugin.json "version"
    std::string schema_sha256;           // "" without a schema
    nlohmann::json schema;               // null without a schema
    std::set<std::string> secret_keys;   // property names marked x-secret anywhere in the schema
    Origin origin = Origin::Bundled;
    std::string dir;                     // the plugin's folder
    std::string library;                 // <dir>/<kind><ZM_PLUGIN_EXT>: what a pipeline node of this kind opens
    std::string vendor;                  // plugin.json "vendor": for display, trusted by nothing
    std::vector<std::string> needs;      // plugin.json "requires": kinds this plugin loads itself
};

// A plugin folder that is installed but can't be used, and why.
struct RejectedPlugin {
    std::string kind;                    // the folder's name
    std::string dir;
    std::string reason;
    Origin origin = Origin::Bundled;     // which directory it is in
};

struct Catalog {
    std::vector<PluginInfo> plugins;     // sorted by kind
    std::vector<RejectedPlugin> rejected;   // bundled folders first, then by dir
    std::string error;                   // non-empty if the bundled directory couldn't be read
    const PluginInfo* find(const std::string& kind) const;
    // The rejected folder named `kind`, when no usable plugin has that name. The
    // bundled one when both directories have it.
    const RejectedPlugin* find_rejected(const std::string& kind) const;
};

// Key names treated as secret for plugins without a schema (or in addition to
// x-secret ones): values of these are never hashed into pipeline_hash.
const std::set<std::string>& default_secret_keys();

struct CatalogDirs {
    std::string bundled;
    std::string third_party;             // "" or a directory that doesn't exist: none
};

// What a plugin is checked against.
struct Host {
    uint32_t plugin_abi = 0;             // ZM_PLUGIN_ABI_VERSION
    std::string version;                 // the zm-next version
};

// Every folder in the two directories that holds a plugin.json:
//
//   {"kind": "tracker", "version": "1.0.0", "plugin_abi": 1,
//    "zm_next_min": "0.2.0", "requires": ["decode_ffmpeg"], "vendor": "zm-next"}
//
// kind, version and plugin_abi are required. A folder is rejected, with the
// reason, when the file doesn't hold them, kind isn't the folder's name (lower-
// case letters, digits and _), plugin_abi isn't the host's, zm_next_min is newer
// than the host, <kind><ZM_PLUGIN_EXT> is missing, a third-party folder has the
// name of any folder in the bundled directory, or a kind in requires isn't
// installed. A folder without a plugin.json is not a plugin and is skipped.
// Never throws: a file it can't make sense of costs that folder only.
// <kind>.schema.json, when the folder has one, is the plugin's settings schema.
Catalog load_catalog(const CatalogDirs& dirs, const Host& host);

// Dotted whole numbers: is `have` the same as or newer than `want`? A missing
// part counts as 0 ("0.2" is "0.2.0"). False when either isn't such a version.
bool version_at_least(const std::string& have, const std::string& want);

// Secret locations in a pipeline beyond the key names above: JSON pointers of
// values that arrived as {"$secret": name} references in configure.
using SecretPaths = std::set<std::string>;

// Copy of `pipeline` (the {"plugins":[...]} tree) with every secret value under
// a node's cfg/config, and at each of `extra`, replaced by "<secret>"; the
// removed values are appended to `secrets` as {path, value} pairs.
nlohmann::json redact_pipeline(const nlohmann::json& pipeline, const Catalog& catalog,
                               std::vector<std::pair<std::string, std::string>>* secrets = nullptr,
                               const SecretPaths* extra = nullptr);

// "sha256:<hex>" of the redacted pipeline (keys sorted, compact). A pipeline
// configured with references and the same pipeline with literal values at
// x-secret keys hash the same.
std::string pipeline_hash(const nlohmann::json& pipeline, const Catalog& catalog,
                          const SecretPaths* extra = nullptr);

// "sha256:<hex>" of salt + the pipeline's secrets in stable order; "" when the
// pipeline has none.
std::string secrets_fingerprint(const nlohmann::json& pipeline, const Catalog& catalog,
                                const std::string& salt, const SecretPaths* extra = nullptr);

struct HelloFacts {
    std::string version;
    std::string commit;
    uint32_t plugin_abi = 0;
    int64_t monitor_id = 0;
    std::string state;                   // unconfigured | configuring | running | failed
    std::vector<std::string> hw_backends;
};

// Hello fields every peer may see.
nlohmann::json hello_public(const HelloFacts& facts, const Catalog& catalog,
                            const nlohmann::json* pipeline, const SecretPaths* extra = nullptr);

// Fields added for control peers only (currently secrets_fingerprint).
nlohmann::json hello_control_extra(const Catalog& catalog, const nlohmann::json* pipeline,
                                   const std::string& salt, const SecretPaths* extra = nullptr);

// What `zm-core --catalog` prints, for a reader with no worker running (zm-api):
// {"zm_next": {version, commit, plugin_abi}, "hw": {"backends": [...]},
//  "plugins": [{kind, version, origin, vendor, dir, requires, schema_sha256, schema}],
//  "plugins_rejected": [{kind, origin, dir, reason}]}, and "catalog_error" when set.
// Uses only the version, commit, ABI and backends of `facts`.
nlohmann::json catalog_json(const HelloFacts& facts, const Catalog& catalog);

// dump() for JSON that carries text from the file system or the OS (folder
// names, install paths, a loader's error): bytes that aren't UTF-8 are replaced
// where a plain dump() throws.
std::string dump_lossy(const nlohmann::json& value, int indent = -1);

// describe_plugins command result: {"<kind>": {"version":..., "schema": {...}}}.
// Empty `kinds` = every plugin with a schema. Unknown kinds map to null.
nlohmann::json describe_plugins(const Catalog& catalog, const std::vector<std::string>& kinds);

}  // namespace zm::worker
