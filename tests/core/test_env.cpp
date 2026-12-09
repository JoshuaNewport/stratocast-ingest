/**
 * test_env.cpp - sci::core::getenv_compat fallback behaviour
 */

#include "sci/core/Env.h"

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <iostream>

using namespace sci::core;

int main() {
    ::unsetenv("SC_TEST_VALUE");
    ::unsetenv("LEGACY_TEST_VALUE");
    assert(getenv_compat("SC_TEST_VALUE", "LEGACY_TEST_VALUE") == nullptr);

    // Legacy name is used (with a warning) when the new one is unset.
    ::setenv("LEGACY_TEST_VALUE", "old", 1);
    assert(std::strcmp(getenv_compat("SC_TEST_VALUE", "LEGACY_TEST_VALUE"), "old") == 0);

    // The new name wins, even when set to an empty string.
    ::setenv("SC_TEST_VALUE", "", 1);
    const char* value = getenv_compat("SC_TEST_VALUE", "LEGACY_TEST_VALUE");
    assert(value != nullptr && *value == '\0');
    ::setenv("SC_TEST_VALUE", "new", 1);
    assert(std::strcmp(getenv_compat("SC_TEST_VALUE", "LEGACY_TEST_VALUE"), "new") == 0);

    std::cout << "✅ Env tests passed" << std::endl;
    return 0;
}
