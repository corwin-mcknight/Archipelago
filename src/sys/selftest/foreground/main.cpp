#include <streams.h>

namespace {
bool same(const char* a, const char* b) {
    if (!a) { return false; }
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

bool environment(const startup* packet) {
    const auto& record   = packet->record;
    const auto view      = startup_handle(packet, record.view);
    const auto directory = startup_handle(packet, record.directory);
    char local[ABI_REGISTRY_NAME_MAX + 1];
    if ((sys_obj_info(view) >> 32) != ABI_RIGHT_READ || sys_registry_name_at(view, 0, local, sizeof(local)) != 6 ||
        !same(local, "runner") ||
        sys_registry_name_at(view, 1, local, sizeof(local)) != static_cast<uint64_t>(ABI_ERR_NOT_FOUND) ||
        ((sys_obj_info(directory) >> 32) & (ABI_RIGHT_WRITE | ABI_RIGHT_TRANSFER))) {
        return false;
    }
    constexpr auto reader = ABI_RIGHT_WAIT | ABI_RIGHT_READ;
    constexpr auto writer = ABI_RIGHT_WAIT | ABI_RIGHT_WRITE;
    return record.handle_count == 5 && (sys_obj_info(streams::input) >> 32) == reader &&
           (sys_obj_info(streams::output) >> 32) == writer && (sys_obj_info(streams::diagnostic) >> 32) == writer;
}
}  // namespace

// This fixture lives outside the command search path. The same image with
// unsatisfied declarations must fail before this entry point runs.
extern "C" int app_main(const startup* packet) {
    if (!environment(packet)) { return 2; }
    const auto* mode = startup_argument(packet, 0);
    if (same(mode, "fault")) { __builtin_trap(); }
    if (same(mode, "race")) { return streams::error("exiting\n") ? 0 : 3; }
    if (same(mode, "spin")) {
        if (!streams::error("spinning\n")) { return 3; }
        for (;;) { __asm__ volatile(""); }
    }
    if (same(mode, "wait")) {
        if (!streams::error("ready\n")) { return 3; }
        return streams::read_char() == 'x' && streams::print("finished\n") ? 37 : 4;
    }
    if (same(mode, "arguments") && packet->record.argument_count == 3 && same(startup_argument(packet, 1), "first") &&
        same(startup_argument(packet, 2), "second")) {
        return streams::print("arguments ok\n") ? 0 : 5;
    }
    return 1;
}
