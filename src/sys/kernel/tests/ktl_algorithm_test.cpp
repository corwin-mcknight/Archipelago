#include <ktl/algorithm>
#include <ktl/maybe>

namespace {
constexpr int values[] = {3, 5, 8, 13};
constexpr auto end     = values + ktl::size(values);
constexpr auto even    = [](int n) { return n % 2 == 0; };
static_assert(ktl::size(values) == 4);
static_assert(*ktl::find_index_if(values, end, even) == 2);
static_assert(&*ktl::find_if(values, end, even) == &values[2]);
static_assert(!ktl::find_if(values, values + 2, even).has_value());
static_assert(!ktl::find_index_if(values, values + 2, even));
static_assert(!ktl::find_if(end, end, even).has_value() && !ktl::find_index_if(end, end, even));
static_assert([] {
    int data[]                          = {1, 2, 4};
    *ktl::find_if(data, data + 3, even) = 9;
    return data[1] == 9;
}());
}  // namespace
