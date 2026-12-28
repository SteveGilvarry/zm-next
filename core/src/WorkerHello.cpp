#include "zm/WorkerHello.hpp"
#include "zm/platform.hpp"   // ZM_PLUGIN_EXT
#include "zm/sha256.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace zm::worker {

using json = nlohmann::json;

const PluginInfo* Catalog::find(const std::string& kind) const {
    for (const auto& p : plugins)
        if (p.kind == kind) return &p;
    return nullptr;
}

const std::set<std::string>& default_secret_keys() {
    static const std::set<std::string> keys = {"password", "username", "auth_header",
                                               "api_key", "token", "secret"};
    return keys;
}

namespace {

bool read_file(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::ostringstream ss;
    ss << f.rdbuf();
    out = ss.str();
    return true;
}

void collect_secret_keys(const json& node, std::set<std::string>& out) {
    if (!node.is_object()) return;
    if (node.contains("properties") && node["properties"].is_object()) {
        for (const auto& [name, sub] : node["properties"].items()) {
            if (sub.is_object() && sub.contains("x-secret") && sub["x-secret"].is_boolean() &&
                sub["x-secret"].get<bool>())
                out.insert(name);
            collect_secret_keys(sub, out);
        }
    }
    for (const char* k : {"items", "additionalProperties"})
        if (node.contains(k)) collect_secret_keys(node[k], out);
    for (const char* k : {"oneOf", "anyOf", "allOf"})
        if (node.contains(k) && node[k].is_array())
            for (const auto& sub : node[k]) collect_secret_keys(sub, out);
}

// Replace secret values inside one plugin's cfg, recording them with their path.
void redact_cfg(json& value, const std::set<std::string>& secret, const std::string& path,
                std::vector<std::pair<std::string, std::string>>* secrets) {
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            const std::string child = path + "/" + it.key();
            if (secret.count(it.key()) && (it->is_string() || it->is_number())) {
                if (secrets) secrets->emplace_back(child, it->is_string() ? it->get<std::string>() : it->dump());
                *it = "<secret>";
            } else {
                redact_cfg(*it, secret, child, secrets);
            }
        }
    } else if (value.is_array()) {
        for (size_t i = 0; i < value.size(); ++i)
            redact_cfg(value[i], secret, path + "/" + std::to_string(i), secrets);
    }
}

void redact_nodes(json& nodes, const Catalog& catalog, const std::string& path,
                  std::vector<std::pair<std::string, std::string>>* secrets) {
    if (!nodes.is_array()) return;
    for (size_t i = 0; i < nodes.size(); ++i) {
        json& node = nodes[i];
        if (!node.is_object()) continue;
        const std::string here = path + "/" + std::to_string(i);
        std::set<std::string> secret = default_secret_keys();
        if (node.contains("kind") && node["kind"].is_string())
            if (const auto* p = catalog.find(node["kind"].get<std::string>()))
                secret.insert(p->secret_keys.begin(), p->secret_keys.end());
        for (const char* cfgKey : {"cfg", "config"})
            if (node.contains(cfgKey)) redact_cfg(node[cfgKey], secret, here + "/" + cfgKey, secrets);
        if (node.contains("children")) redact_nodes(node["children"], catalog, here + "/children", secrets);
    }
}

}  // namespace

namespace {

namespace fs = std::filesystem;

// Dotted whole numbers, "0.2.0" -> {0, 2, 0}. Empty when `text` isn't one.
std::vector<unsigned long> version_parts(const std::string& text) {
    std::vector<unsigned long> parts;
    size_t at = 0;
    while (at <= text.size()) {
        const size_t dot = std::min(text.find('.', at), text.size());
        const std::string part = text.substr(at, dot - at);
        if (part.empty() || part.size() > 9 || part.find_first_not_of("0123456789") != std::string::npos)
            return {};
        parts.push_back(std::stoul(part));
        at = dot + 1;
    }
    return parts;
}

bool plain_name(const std::string& name) {
    return !name.empty() && name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_") == std::string::npos;
}

// The plugin in `folder`, or the reason it can't be used.
bool read_plugin(const fs::path& folder, const Host& host, PluginInfo& info, std::string& reason) {
    const std::string name = folder.filename().string();
    std::string text;
    if (!read_file((folder / "plugin.json").string(), text)) {
        reason = "plugin.json can't be read";
        return false;
    }
    const json meta = json::parse(text, nullptr, false);
    if (meta.is_discarded()) {
        reason = "plugin.json is not valid JSON";
        return false;
    }
    const auto is_text = [&](const char* key) { return meta.contains(key) && meta[key].is_string(); };
    bool shaped = meta.is_object() && is_text("kind") && is_text("version") && meta.contains("plugin_abi") &&
                  meta["plugin_abi"].is_number_unsigned();
    for (const char* key : {"zm_next_min", "vendor"})
        if (shaped && meta.contains(key) && !meta[key].is_string()) shaped = false;
    if (shaped && meta.contains("requires")) {
        shaped = meta["requires"].is_array();
        if (shaped)
            for (const auto& k : meta["requires"]) shaped = shaped && k.is_string();
    }
    if (!shaped) {
        reason = "plugin.json needs kind, version and plugin_abi (zm_next_min and vendor are text, "
                 "requires is a list of plugin names)";
        return false;
    }
    if (!plain_name(name)) {
        reason = "folder name must be lower-case letters, digits and _";
        return false;
    }
    info.kind = meta["kind"].get<std::string>();
    if (info.kind != name) {
        reason = "kind '" + info.kind + "' does not match its folder";
        return false;
    }
    const auto abi = meta["plugin_abi"].get<uint64_t>();
    if (abi != host.plugin_abi) {
        reason = "built for plugin ABI " + std::to_string(abi) + ", this zm-next has " +
                 std::to_string(host.plugin_abi);
        return false;
    }
    if (meta.contains("zm_next_min")) {
        const std::string min = meta["zm_next_min"].get<std::string>();
        if (version_parts(min).empty()) {
            reason = "zm_next_min '" + min + "' is not a version";
            return false;
        }
        if (!version_at_least(host.version, min)) {
            reason = "needs zm-next " + min + " or newer, this is " + host.version;
            return false;
        }
    }
    std::error_code ec;
    if (!fs::is_regular_file(folder / (name + ZM_PLUGIN_EXT), ec)) {
        reason = name + ZM_PLUGIN_EXT + " is missing";
        return false;
    }
    info.version = meta["version"].get<std::string>();
    info.vendor = meta.value("vendor", std::string());
    if (meta.contains("requires")) info.needs = meta["requires"].get<std::vector<std::string>>();
    info.dir = folder.string();
    info.library = (folder / (name + ZM_PLUGIN_EXT)).string();

    std::string schemaText;
    if (read_file((folder / (name + ".schema.json")).string(), schemaText)) {
        info.schema = json::parse(schemaText, nullptr, false);
        if (info.schema.is_discarded()) {
            info.schema = nullptr;
        } else {
            info.schema_sha256 = "sha256:" + Sha256::hex(schemaText);
            collect_secret_keys(info.schema, info.secret_keys);
        }
    }
    return true;
}

// The folders of `dir` that hold a plugin.json, by name. False if `dir` can't be listed.
bool plugin_folders(const std::string& dir, std::vector<fs::path>& out) {
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) return false;
    for (const fs::directory_iterator end; it != end; it.increment(ec)) {
        if (ec) break;
        std::error_code skip;
        if (it->is_directory(skip) && fs::is_regular_file(it->path() / "plugin.json", skip))
            out.push_back(it->path());
    }
    std::sort(out.begin(), out.end());
    return true;
}

}  // namespace

const char* origin_name(Origin origin) { return origin == Origin::ThirdParty ? "third_party" : "bundled"; }

const RejectedPlugin* Catalog::find_rejected(const std::string& kind) const {
    if (find(kind)) return nullptr;
    for (const auto& r : rejected)
        if (r.kind == kind) return &r;
    return nullptr;
}

bool version_at_least(const std::string& have, const std::string& want) {
    auto a = version_parts(have), b = version_parts(want);
    if (a.empty() || b.empty()) return false;
    a.resize(std::max(a.size(), b.size()));
    b.resize(a.size());
    return a >= b;
}

Catalog load_catalog(const CatalogDirs& dirs, const Host& host) {
    Catalog cat;
    std::vector<fs::path> bundled, thirdParty;
    if (!plugin_folders(dirs.bundled, bundled)) cat.error = "can't read the plugin directory " + dirs.bundled;
    if (!dirs.third_party.empty()) plugin_folders(dirs.third_party, thirdParty);   // absent is normal

    const auto take = [&](const fs::path& folder, Origin origin) {
        PluginInfo info;
        std::string name, reason;
        // Whatever a folder holds, it costs that folder only.
        try {
            name = folder.filename().string();
            std::error_code ec;
            // The loader opens plugins/<kind>/ first, so a bundled folder owns its
            // name even when it isn't a usable plugin.
            if (origin == Origin::ThirdParty && fs::exists(fs::path(dirs.bundled) / name, ec))
                reason = "a plugin named '" + name + "' ships with zm-next";
            else if (read_plugin(folder, host, info, reason))
                info.origin = origin;
        } catch (const std::exception& e) {
            reason = std::string("can't be read: ") + e.what();
        }
        if (reason.empty()) cat.plugins.push_back(std::move(info));
        else cat.rejected.push_back({name, folder.string(), reason, origin});
    };
    for (const auto& folder : bundled) take(folder, Origin::Bundled);
    for (const auto& folder : thirdParty) take(folder, Origin::ThirdParty);

    // A plugin that loads another one itself is no use without it. Dropping one
    // can leave another without what it needs, so go round until nothing changes.
    for (bool dropped = true; dropped;) {
        dropped = false;
        for (auto it = cat.plugins.begin(); it != cat.plugins.end(); ++it) {
            const auto missing = std::find_if(it->needs.begin(), it->needs.end(),
                                              [&](const std::string& k) { return !cat.find(k); });
            if (missing == it->needs.end()) continue;
            cat.rejected.push_back(
                {it->kind, it->dir, "needs plugin '" + *missing + "', which is not installed", it->origin});
            cat.plugins.erase(it);
            dropped = true;
            break;
        }
    }
    std::sort(cat.plugins.begin(), cat.plugins.end(),
              [](const PluginInfo& a, const PluginInfo& b) { return a.kind < b.kind; });
    std::sort(cat.rejected.begin(), cat.rejected.end(), [](const RejectedPlugin& a, const RejectedPlugin& b) {
        if (a.origin != b.origin) return a.origin == Origin::Bundled;
        return a.dir < b.dir;
    });
    return cat;
}

json redact_pipeline(const json& pipeline, const Catalog& catalog,
                     std::vector<std::pair<std::string, std::string>>* secrets, const SecretPaths* extra) {
    json copy = pipeline;
    if (copy.is_object() && copy.contains("plugins")) redact_nodes(copy["plugins"], catalog, "/plugins", secrets);
    if (extra) {
        for (const auto& pointer : *extra) {
            const json::json_pointer ptr(pointer);
            if (!copy.contains(ptr)) continue;
            json& v = copy[ptr];
            if (v.is_string() && v.get<std::string>() == "<secret>") continue;  // already taken by key name
            if (secrets) secrets->emplace_back(pointer, v.is_string() ? v.get<std::string>() : v.dump());
            v = "<secret>";
        }
    }
    return copy;
}

std::string pipeline_hash(const json& pipeline, const Catalog& catalog, const SecretPaths* extra) {
    return "sha256:" + Sha256::hex(redact_pipeline(pipeline, catalog, nullptr, extra).dump());
}

std::string secrets_fingerprint(const json& pipeline, const Catalog& catalog, const std::string& salt,
                                const SecretPaths* extra) {
    std::vector<std::pair<std::string, std::string>> secrets;
    redact_pipeline(pipeline, catalog, &secrets, extra);
    if (secrets.empty()) return "";
    std::sort(secrets.begin(), secrets.end());
    json list = json::array();
    for (const auto& [path, value] : secrets) list.push_back({path, value});
    return "sha256:" + Sha256::hex(salt + list.dump());
}

namespace {
json rejected_json(const Catalog& catalog) {
    json out = json::array();
    for (const auto& r : catalog.rejected)
        out.push_back({{"kind", r.kind}, {"origin", origin_name(r.origin)}, {"dir", r.dir}, {"reason", r.reason}});
    return out;
}
}  // namespace

json hello_public(const HelloFacts& facts, const Catalog& catalog, const json* pipeline,
                  const SecretPaths* extra) {
    json plugins = json::array();
    for (const auto& p : catalog.plugins) {
        json entry = {{"kind", p.kind}, {"origin", origin_name(p.origin)}};
        entry["version"] = p.version.empty() ? json(nullptr) : json(p.version);
        entry["schema_sha256"] = p.schema_sha256.empty() ? json(nullptr) : json(p.schema_sha256);
        plugins.push_back(std::move(entry));
    }
    json hello = {
        {"protocol", {{"canonical", 1}, {"control", 1}}},
        {"zm_next", {{"version", facts.version}, {"commit", facts.commit}, {"plugin_abi", facts.plugin_abi}}},
        {"monitor_id", facts.monitor_id},
        {"state", facts.state},
        {"plugins", std::move(plugins)},
        {"hw", {{"backends", facts.hw_backends}}},
    };
    hello["pipeline_hash"] = pipeline ? json(pipeline_hash(*pipeline, catalog, extra)) : json(nullptr);
    if (!catalog.rejected.empty()) hello["plugins_rejected"] = rejected_json(catalog);
    if (!catalog.error.empty()) hello["catalog_error"] = catalog.error;
    return hello;
}

json catalog_json(const HelloFacts& facts, const Catalog& catalog) {
    json plugins = json::array();
    for (const auto& p : catalog.plugins) {
        plugins.push_back({{"kind", p.kind},
                           {"version", p.version},
                           {"origin", origin_name(p.origin)},
                           {"vendor", p.vendor.empty() ? json(nullptr) : json(p.vendor)},
                           {"dir", p.dir},
                           {"requires", p.needs},
                           {"schema_sha256", p.schema_sha256.empty() ? json(nullptr) : json(p.schema_sha256)},
                           {"schema", p.schema}});
    }
    json out = {
        {"zm_next", {{"version", facts.version}, {"commit", facts.commit}, {"plugin_abi", facts.plugin_abi}}},
        {"hw", {{"backends", facts.hw_backends}}},
        {"plugins", std::move(plugins)},
        {"plugins_rejected", rejected_json(catalog)},
    };
    if (!catalog.error.empty()) out["catalog_error"] = catalog.error;
    return out;
}

json hello_control_extra(const Catalog& catalog, const json* pipeline, const std::string& salt,
                         const SecretPaths* extra) {
    json out = json::object();
    if (pipeline) {
        const std::string fp = secrets_fingerprint(*pipeline, catalog, salt, extra);
        out["secrets_fingerprint"] = fp.empty() ? json(nullptr) : json(fp);
    }
    return out;
}

std::string dump_lossy(const json& value, int indent) {
    return value.dump(indent, ' ', false, json::error_handler_t::replace);
}

json describe_plugins(const Catalog& catalog, const std::vector<std::string>& kinds) {
    json out = json::object();
    if (kinds.empty()) {
        for (const auto& p : catalog.plugins)
            if (!p.schema.is_null()) out[p.kind] = {{"version", p.version}, {"schema", p.schema}};
        return out;
    }
    for (const auto& k : kinds) {
        const auto* p = catalog.find(k);
        if (!p || p->schema.is_null()) out[k] = nullptr;
        else out[k] = {{"version", p->version}, {"schema", p->schema}};
    }
    return out;
}

}  // namespace zm::worker
