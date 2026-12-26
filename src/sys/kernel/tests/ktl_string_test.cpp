#include <ktl/string>

static_assert(ktl::strlen("") == 0);
static_assert(ktl::strlen("ker\0XY") == 3);
static_assert(ktl::strlen(u"ABC\0Z") == 3);
