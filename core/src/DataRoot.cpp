#include "sci/core/DataRoot.h"

#include "sci/core/AtomicFile.h"

#include <cstdlib>
#include <fstream>
#include <system_error>
#include <unistd.h>

namespace fs = std::filesystem;

namespace sci::core {

namespace {

const char* nonempty_env(const char* name) {
    const char* value = std::getenv(name);
    return (value != nullptr && *value != '\0') ? value : nullptr;
}

} // namespace

fs::path user_data_root() {
    if (const char* xdg = nonempty_env("XDG_DATA_HOME"); xdg && fs::path(xdg).is_absolute())
        return fs::path(xdg) / "stratoform-ingest";
    if (const char* home = nonempty_env("HOME"))
        return fs::path(home) / ".local" / "share" / "stratoform-ingest";
    return {};
}

bool is_writable_or_creatable(const fs::path& dir) {
    std::error_code ec;
    fs::path probe = dir;
    while (!probe.empty() && !fs::exists(probe, ec)) {
        if (probe == probe.parent_path()) break;
        probe = probe.parent_path();
    }
    if (probe.empty() || !fs::is_directory(probe, ec)) return false;
    return ::access(probe.c_str(), W_OK | X_OK) == 0;
}

fs::path data_root_base() {
    if (const char* env = nonempty_env("SC_DATA_ROOT")) return fs::path(env);
    if (is_writable_or_creatable(kDefaultDataRoot)) return fs::path(kDefaultDataRoot);
    fs::path user = user_data_root();
    return user.empty() ? fs::path(kDefaultDataRoot) : user;
}

std::string data_dir_source(const std::string& cli_override) {
    if (!cli_override.empty()) return "from --data-dir";
    if (nonempty_env("SC_DATA_ROOT")) return "from SC_DATA_ROOT";
    if (data_root_base() == fs::path(kDefaultDataRoot)) return "default root";
    return std::string("per-user fallback: ") + kDefaultDataRoot +
           " is not writable by this user; set SC_DATA_ROOT to choose";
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
        std::string message = "cannot create data directory " + check_root.string() + ": " +
                              ec.message();
        if (ec == std::errc::permission_denied) {
            message += " (set SC_DATA_ROOT or --data-dir to a writable directory, or create "
                       "the parent first: sudo install -d -o \"$USER\" " +
                       check_root.parent_path().string() + ")";
        }
        set_error(error, message);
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
