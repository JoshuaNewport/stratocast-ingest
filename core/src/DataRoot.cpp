#include "sci/core/DataRoot.h"

#include "sci/core/AtomicFile.h"

#include <cstdlib>
#include <fstream>
#include <system_error>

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

bool is_data_root(const fs::path& dir) {
    std::error_code ec;
    return fs::is_regular_file(dir / kOwnerFileName, ec);
}

std::string read_data_root_owner(const fs::path& dir) {
    std::ifstream in(dir / kOwnerFileName);
    if (!in) return {};
    std::string owner;
    std::getline(in, owner);
    const auto first = owner.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = owner.find_last_not_of(" \t\r\n");
    return owner.substr(first, last - first + 1);
}

namespace {

void set_error(std::string* error, const std::string& message) {
    if (error) *error = message;
}

// Looks for a data root strictly below `dir`, at most `depth` levels down.
// Symlinks are not followed so a link to another tree is never searched.
bool find_nested_root(const fs::path& dir, int depth, fs::path& found) {
    if (depth <= 0) return false;
    std::error_code ec;
    fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
    for (fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
        std::error_code type_ec;
        if (it->is_symlink(type_ec) || !it->is_directory(type_ec)) continue;
        if (is_data_root(it->path())) {
            found = it->path();
            return true;
        }
        if (find_nested_root(it->path(), depth - 1, found)) return true;
    }
    return false;
}

} // namespace

bool claim_data_root(const fs::path& root, const std::string& owner, std::string* error) {
    // Every check runs before anything is created, so a refused root is
    // left exactly as it was.
    std::error_code ec;
    const fs::path canonical_root = fs::weakly_canonical(fs::absolute(root, ec), ec);
    const fs::path& check_root = ec ? root : canonical_root;

    const std::string current = read_data_root_owner(check_root);
    if (!current.empty() && current != owner) {
        set_error(error, check_root.string() + " belongs to the " + current +
                         " daemon (" + kOwnerFileName + "), not " + owner);
        return false;
    }

    for (fs::path parent = check_root.parent_path();
         !parent.empty() && parent != parent.root_path();
         parent = parent.parent_path()) {
        if (is_data_root(parent)) {
            set_error(error, check_root.string() + " is inside " + parent.string() +
                             ", the data directory of the " + read_data_root_owner(parent) +
                             " daemon");
            return false;
        }
    }

    fs::path nested;
    if (find_nested_root(check_root, kNestedRootSearchDepth, nested)) {
        set_error(error, check_root.string() + " contains " + nested.string() +
                         ", the data directory of the " + read_data_root_owner(nested) +
                         " daemon");
        return false;
    }

    fs::create_directories(check_root, ec);
    if (ec && !fs::is_directory(check_root)) {
        set_error(error, "cannot create data directory " + check_root.string() + ": " +
                         ec.message());
        return false;
    }

    if (current.empty()) {
        const std::string content = owner + "\n";
        std::string write_error;
        if (!atomic_write_file(check_root / kOwnerFileName, content.data(), content.size(),
                               &write_error)) {
            set_error(error, "cannot write ownership marker: " + write_error);
            return false;
        }
    }
    return true;
}

} // namespace sci::core
