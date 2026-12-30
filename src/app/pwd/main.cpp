#include <streams.h>

extern "C" int app_main(const startup* packet) {
    const auto& record = packet->record;
    if (record.argument_count) {
        streams::error("pwd: expected no arguments\n");
        return 1;
    }
    return streams::write(record.text + record.cwd.offset, record.cwd.length) && streams::print("\n") ? 0 : 1;
}
