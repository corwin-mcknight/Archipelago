#include <ktl/string_view>

namespace {
using ktl::string_view;

constexpr string_view empty;
static_assert(empty.empty() && empty.size() == 0 && empty.data() == nullptr);
static_assert(empty.find('a') == string_view::npos && empty == string_view{});

constexpr string_view text("kernel");
static_assert(text[0] == 'k' && text[3] == 'n' && text[text.size() - 1] == 'l');
static_assert([] {
    size_t n  = 0;
    char last = 0;
    for (char c : string_view("abc")) {
        last = c;
        ++n;
    }
    return n == 3 && last == 'c';
}());

constexpr string_view search("safety");
static_assert(search.find('f') == 2);
static_assert(search.find('s', search.size()) == string_view::npos);
static_assert(search.find('z') == string_view::npos);

constexpr string_view name("archipelago");
static_assert(name.substr(4, 3) == "ipe" && name.substr(4, 50) == "ipelago");
static_assert([] {
    char out[4] = {'x', 'x', 'x', 'x'};
    if (name.copy(out, 3, 4) != 3 || string_view(out, 4) != "ipex") { return false; }
    if (text.copy(out, 3) != 3 || string_view(out, 4) != "kerx") { return false; }
    return text.copy(out, sizeof(out), text.size()) == 0 && string_view(out, 4) == "kerx";
}());

static_assert(text.compare("kernel") == 0 && text.compare("kern") > 0 && text.compare("kernelz") < 0);
static_assert(!string_view("arch").starts_with("archipelago") && string_view("arch").starts_with("ar"));
static_assert(text == string_view("kernel") && text != string_view("kern"));
static_assert(text.substr(0, 4) == string_view("kern") && string_view("abc") != "abd");

// Equality must stop at the view boundary even without a terminator.
constexpr char buffer[] = "kernelspace";
constexpr string_view middle(buffer + 3, 3);
static_assert(middle == string_view("nel") && middle != string_view("nels"));
}  // namespace
