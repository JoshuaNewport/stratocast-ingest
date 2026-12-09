#include "sci/core/DataRoot.h"

#include <cstdlib>

namespace fs = std::filesystem;

namespace sci::core {

fs::path data_root_base() {
    const char* env = std::getenv("SC_DATA_ROOT");
    if (env != nullptr && *env != '\0') return fs::path(env);
    return fs::path(kDefaultDataRoot);
}

fs::path resolve_data_dir(const std::string& family, const std::string& cli_override) {
    if (!cli_override.empty()) return fs::path(cli_override);
    return data_root_base() / family;
}

} // namespace sci::core
