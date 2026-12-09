/**
 * test_atomic_file.cpp - sci::core AtomicFile behaviour
 */

#include "sci/core/AtomicFile.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace sci::core;

static std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

int main() {
    const fs::path dir = fs::temp_directory_path() /
                         ("sci_atomic_test_" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const fs::path target = dir / "0.5.RDA";

    // 1. Fresh write publishes the bytes and leaves no temporary behind.
    const std::string first = "first payload";
    assert(atomic_write_file(target, first.data(), first.size()));
    assert(slurp(target) == first);
    assert(!fs::exists(atomic_temp_path(target)));

    // 2. Overwrite replaces the content in one step.
    const std::string second = "second, longer payload";
    assert(atomic_write_file(target, second.data(), second.size()));
    assert(slurp(target) == second);

    // 3. A failing writer leaves the previous file untouched and cleans up.
    std::string error;
    bool ok = atomic_publish(target, [](const fs::path& tmp) {
        std::ofstream(tmp) << "partial";
        return false;
    }, &error);
    assert(!ok);
    assert(!error.empty());
    assert(slurp(target) == second);
    assert(!fs::exists(atomic_temp_path(target)));

    // 4. A throwing writer behaves the same way.
    ok = atomic_publish(target, [](const fs::path&) -> bool {
        throw std::runtime_error("boom");
    }, &error);
    assert(!ok);
    assert(slurp(target) == second);

    // 5. A missing parent directory is reported, not thrown.
    const fs::path missing = dir / "no_such_dir" / "x.RDA";
    assert(!atomic_write_file(missing, first.data(), first.size(), &error));

    fs::remove_all(dir);
    std::cout << "✅ AtomicFile tests passed" << std::endl;
    return 0;
}
