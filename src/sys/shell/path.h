#pragma once

#include <stddef.h>

namespace shell {

struct Path {
    char text[257] = "/";

    // Resolve lexically. Keep the previous path intact on failure, including
    // when the caller uses this path as its own working directory.
    bool resolve(const char* cwd, const char* input) {
        if (!cwd || *cwd != '/' || !input || !*input) { return false; }
        char next[sizeof(text)];
        next[0]     = '/';
        size_t used = 1;
        auto append = [&](const char* path, bool canonical) {
            while (*path) {
                const char* start = path;
                while (*path && *path != '/') {
                    const auto c = static_cast<unsigned char>(*path++);
                    if (c < 32 || c > 126 || c == '\\') { return false; }
                }
                const auto length = static_cast<size_t>(path - start);
                if (*path) {
                    ++path;
                    if (canonical && !*path) { return false; }
                }
                if (!length || (length == 1 && start[0] == '.')) {
                    if (canonical) { return false; }
                    continue;
                }
                if (length == 2 && start[0] == '.' && start[1] == '.') {
                    if (canonical) { return false; }
                    while (used > 1 && next[used - 1] != '/') { --used; }
                    if (used > 1) { --used; }
                    continue;
                }
                if (length + (used > 1) > sizeof(next) - 1 - used) { return false; }
                if (used > 1) { next[used++] = '/'; }
                for (size_t i = 0; i < length; ++i) { next[used++] = start[i]; }
            }
            return true;
        };
        if (!append(cwd + 1, true)) { return false; }
        if (*input == '/') { used = 1; }
        if (!append(input, false)) { return false; }
        for (size_t i = 0; i < used; ++i) { text[i] = next[i]; }
        text[used] = 0;
        return true;
    }
};

}  // namespace shell
