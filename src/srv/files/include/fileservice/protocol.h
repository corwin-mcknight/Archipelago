#pragma once

#include <stddef.h>
#include <stdint.h>

namespace fileservice {
inline constexpr char NAME[]           = "files";
inline constexpr size_t MAX_PATH_BYTES = 255;
inline constexpr size_t MESSAGE_BYTES  = 2048;
inline constexpr uint32_t OPEN = 1, STAT = 2, READ = 3, READ_DIR = 4, OPEN_RIGHTS = 5, CREATE = 6, WRITE = 7,
                          SNAPSHOT  = 8;
inline constexpr uint32_t NOT_FOUND = 1, INVALID_PATH = 2, WRONG_KIND = 3, READ_ONLY = 4, UNSUPPORTED = 5,
                          RESOURCE_EXHAUSTED = 6, INVALID_CURSOR = 7, ACCESS_DENIED = 8, ALREADY_EXISTS = 9,
                          INVALID_OFFSET = 10;
inline constexpr uint32_t FILE = 1, DIRECTORY = 2, WRITE_ACCESS = 1;

// OPEN_RIGHTS and CREATE take two masks followed by the relative name/path.
inline constexpr uint32_t READ_BYTES = 1, APPEND_BYTES = 2, OVERWRITE_BYTES = 4, LIST = 8, LOOKUP = 16,
                          CREATE_CHILD  = 32;
inline constexpr uint32_t READ_WRITE    = READ_BYTES | APPEND_BYTES | OVERWRITE_BYTES;
inline constexpr uint32_t ALL_RIGHTS    = READ_WRITE | LIST | LOOKUP | CREATE_CHILD;
inline constexpr uint64_t APPEND_OFFSET = UINT64_MAX;

// ARCHIVE carries the archive VMO and exact size; NAMESPACE_ROOTS carries the RAM and initrd clients.
// PROVIDER_ROOT endows two server ends. Its txid is a nonzero 31-bit provider instance ID,
// echoed by PROVIDER_READY and placed in cursor bits 32..62. Bit 63 belongs to the daemon.
inline constexpr uint32_t PROVIDER_ROOT = 0x46530001, PROVIDER_READY = 0x46530002, NAMESPACE_ROOTS = 0x46530003;
// Only a private provider root accepts these: open that root with attenuated rights,
// or list children with a caller-supplied total reply byte budget.
inline constexpr uint32_t OPEN_SELF = 0x46530004, LIST_PAGE = 0x46530005;
inline constexpr uint32_t ARCHIVE            = 0x46494c45;
inline constexpr uint64_t ARCHIVE_TXID       = 1;
inline constexpr uint64_t STARTUP_TIMEOUT_NS = 5'000'000'000;
}  // namespace fileservice
