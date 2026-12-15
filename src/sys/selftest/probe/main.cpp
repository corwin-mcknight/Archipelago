#include "../file_client.h"

// Installed outside bootstrap/. Only the file-service launch test runs this image.
extern "C" int main() {
    using namespace file_test;
    const auto got = sys_channel_recv(ABI_BOOTSTRAP_HANDLE, 0, HEADER, HANDLES_AT, 3);
    if (sys_is_error(got)) { return 1; }
    sys_close_arrived(got, HANDLES_AT);
    Endpoint reader;
    return got == (uint64_t{3} << 32) && connect(reader, PROBE_READY) ? 0 : 1;
}
