// PipelineLoader.hpp
#pragma once
#include "zm/PluginManager.hpp" // for PluginConfig
#include <functional>
#include <string>
#include <vector>

namespace zm {

// Loads a plugin pipeline from a JSON file. zm-next has no DB connection — the
// orchestrating daemon (zm-api) generates the pipeline config and pushes it to
// the worker as a JSON file via --pipeline.
class PipelineLoader {
public:
    explicit PipelineLoader(const std::string& path);
    ~PipelineLoader();

    // Parse the pipeline file into a flat vector of PluginConfig.
    bool load();

    // Same, from a JSON document already in memory (the configure command's
    // pipeline). `path` is unused.
    bool loadText(const std::string& json_text);

    // How a node's `kind` becomes the library to open. Unset, it is
    // zm::plugin_library_path. zm-core sets it to its catalog's answer, so the
    // library opened is the one the catalog listed. Set before load().
    void setKindResolver(std::function<std::string(const std::string& kind)> resolver) {
        kind_resolver_ = std::move(resolver);
    }

    // Get parsed pipeline (vector of PluginConfig)
    const std::vector<PluginConfig>& getPipeline() const;

    // The whole pipeline document as loaded (compact JSON), e.g. for the worker
    // hello's pipeline_hash. Contains secrets: never log it.
    const std::string& rawJson() const { return raw_json_; }

    // Progress info for last load
    void printProgress() const;
private:
    std::string path_;
    std::vector<PluginConfig> pipeline_;
    std::string raw_json_;
    std::function<std::string(const std::string&)> kind_resolver_;
    // For progress/debug
    std::vector<std::string> progress_msgs_;
};

} // namespace zm
