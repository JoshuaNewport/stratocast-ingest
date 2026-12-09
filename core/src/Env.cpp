#include "sci/core/Env.h"

#include <cstdlib>
#include <iostream>
#include <mutex>
#include <set>
#include <string>

namespace sci::core {

const char* getenv_compat(const char* name, const char* legacy_name) {
    if (const char* value = std::getenv(name)) return value;
    if (legacy_name == nullptr) return nullptr;

    const char* legacy = std::getenv(legacy_name);
    if (legacy != nullptr) {
        static std::mutex warned_mutex;
        static std::set<std::string> warned;
        std::lock_guard<std::mutex> lock(warned_mutex);
        if (warned.insert(legacy_name).second) {
            std::cerr << "⚠️  " << legacy_name << " is deprecated; set " << name
                      << " instead" << std::endl;
        }
    }
    return legacy;
}

} // namespace sci::core
