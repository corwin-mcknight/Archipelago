#include <streams.h>

int shell_main();

extern "C" int main() {
    if (!streams::bootstrap()) { return 1; }
    return shell_main();
}
