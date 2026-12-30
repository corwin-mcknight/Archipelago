#pragma once
#include <elf/loader.h>
#include <elf/manifest.h>

namespace executor {
inline constexpr char RUN_GRANT[] = "com.archipelago.task.run";
inline constexpr char SERVICE[]   = "com.archipelago.executable.run";
inline constexpr char FILES[]     = "com.archipelago.files.v1";
// Private init request: absolute path bytes and a fresh namespace connection.
// Success returns abi_image_payload and one read-only snapshot. Failures carry only status.
constexpr uint32_t PREPARE        = 0x45584501;
enum class Status : uint32_t {
    OK,
    INVALID_PATH,
    MISSING,
    DENIED,
    IO,
    INVALID_ELF,
    INVALID_MANIFEST,
    INVALID_INPUT,
    MISSING_SERVICE,
    START_FAILED
};

inline bool absolute(const char* path, size_t size) {
    if (size < 2 || path[0] != '/') { return false; }
    size_t begin = 1;
    for (size_t i = 1; i <= size; ++i) {
        if (i < size && !path[i]) { return false; }
        if (i < size && path[i] != '/') { continue; }
        const auto length = i - begin;
        if (!length || (path[begin] == '.' && (length == 1 || (length == 2 && path[begin + 1] == '.')))) {
            return false;
        }
        begin = i + 1;
    }
    return true;
}

inline Status inspect(const void* bytes, size_t size, elf::Manifest& manifest) {
    if (elf::parse_image(bytes, size).is_err()) { return Status::INVALID_ELF; }
    return elf::parse_manifest(bytes, size, manifest) ? Status::OK : Status::INVALID_MANIFEST;
}
}  // namespace executor
