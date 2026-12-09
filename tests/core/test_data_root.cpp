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
    assert(resolve_data_dir("l2") == fs::path(kDefaultDataRoot) / "l2");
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
