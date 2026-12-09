#include "sci/core/AtomicFile.h"

#include <fstream>
#include <system_error>

namespace fs = std::filesystem;

namespace sci::core {

fs::path atomic_temp_path(const fs::path& final_path) {
    fs::path temp = final_path;
    temp += ".tmp";
    return temp;
}

bool atomic_publish(const fs::path& final_path,
                    const std::function<bool(const fs::path&)>& writer,
                    std::string* error) {
    const fs::path temp_path = atomic_temp_path(final_path);
    std::error_code ec;

    bool written = false;
    try {
        written = writer(temp_path);
    } catch (const std::exception& e) {
        if (error) *error = "writer threw for " + temp_path.string() + ": " + e.what();
        fs::remove(temp_path, ec);
        return false;
    }
    if (!written) {
        if (error) *error = "failed to write " + temp_path.string();
        fs::remove(temp_path, ec);
        return false;
    }

    fs::rename(temp_path, final_path, ec);
    if (ec) {
        if (error) *error = "failed to publish " + final_path.string() + ": " + ec.message();
        std::error_code remove_ec;
        fs::remove(temp_path, remove_ec);
        return false;
    }
    return true;
}

bool atomic_write_file(const fs::path& final_path, const void* data, std::size_t size,
                       std::string* error) {
    return atomic_publish(final_path, [&](const fs::path& temp_path) {
        std::ofstream file(temp_path, std::ios::binary | std::ios::trunc);
        if (!file.is_open()) return false;
        file.write(static_cast<const char*>(data), static_cast<std::streamsize>(size));
        file.close();
        return !file.fail();
    }, error);
}

} // namespace sci::core
