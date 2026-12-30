#pragma once

#include <stddef.h>
#include <stdint.h>

namespace elf {

enum class Field : uint8_t { METADATA = 1, SERVICE, ENTITLEMENT, PROVIDER, ACTIVATION };

struct Declaration {
    Field field;
    uint8_t flags;
    uint16_t value_size;
    const char* key;
    // NUL-terminated string, or packed list of NUL-terminated alternatives for SCOPED.
    // Zero bytes are significant: SCOPED with no alternatives grants nothing.
    const char* value;

    static constexpr uint8_t OPTIONAL  = 1;
    static constexpr uint8_t ARGUMENTS = 2;
    static constexpr uint8_t SCOPED    = 4;
};

// Borrowed view into an immutable image. Inspect it only while the mapping is alive.
struct Manifest {
    static constexpr size_t MAX_RECORDS = 64;
    bool present;
    size_t count;
    Declaration entries[MAX_RECORDS];

    const Declaration* begin() const { return entries; }
    const Declaration* end() const { return entries + count; }
    const Declaration* find(Field kind, const char* key) const;
};

// A missing note is a valid empty descriptor. Loadability is checked independently by parse_image.
[[nodiscard]] bool parse_manifest(const void* data, size_t size, Manifest& result);

}  // namespace elf
