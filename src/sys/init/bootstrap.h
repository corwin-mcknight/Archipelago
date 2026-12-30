#pragma once

#include <abi/message.h>
#include <stddef.h>

namespace bootstrap {
constexpr size_t MAX_SERVICES     = 16;  // In addition to the boot loader.
constexpr size_t MAX_CONFIG_BYTES = 4096;

inline bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

struct Member {
    char name[ABI_COORD_NAME_MAX + 1];
    size_t length;
    size_t phase;  // zero denotes post-bootstrap batch clients
};

struct Configuration {
    Member members[MAX_SERVICES + 1];
    size_t count;
    size_t phases;
    size_t error_line;

    const Member* find(const char* name) const {
        for (size_t i = 0; i < count; ++i) {
            if (equal(members[i].name, name)) { return &members[i]; }
        }
        return nullptr;
    }

    bool parse(const char* data, size_t size) {
        count = phases = 0;
        error_line     = 1;
        if (!data || !size || size > MAX_CONFIG_BYTES) { return false; }
        bool batch = false;
        size_t pos = 0;
        while (pos < size) {
            bool directive = false;
            size_t before  = count;
            while (pos < size && data[pos] != '\n') {
                if (data[pos] == ' ' || data[pos] == '\t' || data[pos] == '\r') {
                    ++pos;
                    continue;
                }
                if (data[pos] == '#') {
                    while (pos < size && data[pos] != '\n') {
                        const unsigned char c = static_cast<unsigned char>(data[pos++]);
                        if (c != '\r' && c != '\t' && (c < 32 || c > 126)) { return false; }
                    }
                    break;
                }
                char word[ABI_COORD_NAME_MAX + 1];
                size_t length = 0;
                while (pos < size && data[pos] != ' ' && data[pos] != '\t' && data[pos] != '\r' && data[pos] != '\n') {
                    char c = data[pos++];
                    if (length == ABI_COORD_NAME_MAX ||
                        !((c >= 'a' && c <= 'z') || (length && (c == '_' || (c >= '0' && c <= '9'))))) {
                        return false;
                    }
                    word[length++] = c;
                }
                word[length] = 0;
                if (!directive) {
                    if (batch) { return false; }
                    if (equal(word, "batch") && phases) {
                        batch = true;
                    } else if (equal(word, "phase")) {
                        ++phases;
                    } else {
                        return false;
                    }
                    directive = true;
                    continue;
                }
                if (count == MAX_SERVICES + 1 || find(word) || equal(word, "init") ||
                    (count == 0) != equal(word, "elf_loader") || (count && phases == 1 && !batch)) {
                    return false;
                }
                auto& member  = members[count++];
                member.length = length;
                member.phase  = batch ? 0 : phases;
                for (size_t i = 0; i <= length; ++i) { member.name[i] = word[i]; }
            }
            if (directive && before == count) { return false; }
            if (pos < size) {
                ++pos;
                ++error_line;
            }
        }
        if (!phases) { return false; }
        error_line = 0;
        return true;
    }
};
}  // namespace bootstrap
