#include <startup.h>

int shell_main(const startup* packet);

extern "C" int app_main(const startup* packet) { return shell_main(packet); }
