#pragma once

#include <string>

#if defined(_WIN32)
#define ZM_PLUGIN_EXT ".dll"
#elif defined(__APPLE__)
#define ZM_PLUGIN_EXT ".dylib"
#else
#define ZM_PLUGIN_EXT ".so"
#endif

namespace zm {

// Directory plugins are loaded from: "<dir of the running executable>/plugins"
// when that directory exists (zm-core at build/zm-core, plugins at
// build/plugins/...), so a worker spawned from any working directory finds
// them; otherwise "plugins", relative to the working directory as before.
// Resolved once per process.
const std::string& plugins_dir();

// Directory for plugins that don't come from zm-next's own packages: the
// "plugins-third-party" directory beside plugins_dir(). It need not exist.
const std::string& third_party_plugins_dir();

// The library a pipeline node's `kind` names when there is no catalog to ask:
// <kind>/<kind><ZM_PLUGIN_EXT> in plugins_dir() when that directory has a folder
// named <kind>, else the same in third_party_plugins_dir() when the file is
// there, else the plugins_dir() path (so the load error names where it was
// looked for). A bundled folder owns its name, as in the catalog.
std::string plugin_library_path(const std::string& kind);

}  // namespace zm
