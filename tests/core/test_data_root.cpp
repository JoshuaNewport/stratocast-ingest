/**
 * test_data_root.cpp - sci::core data directory resolution and ownership
 */

#include "sci/core/DataRoot.h"

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace sci::core;

int main() {
    const fs::path base = fs::temp_directory_path() /
                          ("sci_data_root_test_" + std::to_string(::getpid()));
    fs::remove_all(base);

    // Resolution: SC_DATA_ROOT, default, and --data-dir override.
    ::unsetenv("SC_DATA_ROOT");
    ::setenv("XDG_DATA_HOME", (base / "xdg").c_str(), 1);
    assert(user_data_root() == base / "xdg" / "stratocast-ingest");
    if (is_writable_or_creatable(kDefaultDataRoot)) {
        assert(resolve_data_dir("l2") == fs::path(kDefaultDataRoot) / "l2");
        assert(data_dir_source() == "default root");
    } else {
        // Without SC_DATA_ROOT an unwritable /srv falls back to the user root.
        assert(resolve_data_dir("l2") == base / "xdg" / "stratocast-ingest" / "l2");
        assert(data_dir_source().rfind("per-user fallback", 0) == 0);
    }
    // A relative XDG_DATA_HOME is ignored in favour of $HOME.
    ::setenv("XDG_DATA_HOME", "relative/dir", 1);
    ::setenv("HOME", (base / "home").c_str(), 1);
    assert(user_data_root() == base / "home" / ".local" / "share" / "stratocast-ingest");
    ::unsetenv("XDG_DATA_HOME");

    // Writability: an existing writable dir, a creatable child, and a path
    // under a regular file.
    fs::create_directories(base);
    assert(is_writable_or_creatable(base));
    assert(is_writable_or_creatable(base / "not" / "yet"));
    std::ofstream(base / "file") << "x";
    assert(!is_writable_or_creatable(base / "file" / "child"));

    // An explicit SC_DATA_ROOT is used as given, even if unwritable.
    ::setenv("SC_DATA_ROOT", "/proc/sci_not_writable", 1);
    assert(resolve_data_dir("l2") == fs::path("/proc/sci_not_writable") / "l2");
    assert(data_dir_source() == "from SC_DATA_ROOT");
    assert(data_dir_source("/x") == "from --data-dir");
    ::setenv("SC_DATA_ROOT", base.c_str(), 1);
    assert(resolve_data_dir("l3") == base / "l3");
    assert(resolve_data_dir("l3", "/elsewhere") == fs::path("/elsewhere"));

    std::string error;

    // Fresh roots are created and claimed; claiming again is idempotent.
    assert(claim_data_root(base / "l2", "l2", &error));
    assert(read_data_root_owner(base / "l2") == "l2");
    assert(claim_data_root(base / "l2", "l2", &error));
    assert(claim_data_root(base / "l3", "l3", &error));

    // Another daemon's root is refused.
    assert(!claim_data_root(base / "l2", "l3", &error));
    std::cout << "refused (owner): " << error << std::endl;

    // A root inside another daemon's root is refused.
    assert(!claim_data_root(base / "l2" / "KTLX", "mrms", &error));
    std::cout << "refused (inside): " << error << std::endl;
    assert(!fs::exists(base / "l2" / "KTLX"));

    // A root that contains another daemon's root is refused.
    assert(!claim_data_root(base, "mrms", &error));
    std::cout << "refused (contains): " << error << std::endl;
    assert(!fs::exists(base / kOwnerFileName));

    // Two levels down is still found.
    const fs::path deep = base / "deep";
    fs::create_directories(deep / "a" / "b");
    std::ofstream(deep / "a" / "b" / kOwnerFileName) << "l3\n";
    assert(!claim_data_root(deep, "l2", &error));

    fs::remove_all(base);
    std::cout << "✅ DataRoot tests passed" << std::endl;
    return 0;
}
