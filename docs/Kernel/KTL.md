# KTL

The Kernel Template Library is a freestanding C++ container library that replaces the standard library.
Headers live in `src/sys/kernel/includes/ktl/`.
There are no exceptions, no RTTI, and no libc dependency.
See the headers for full API details.

## Containers
### `ktl::vector<T>`
Dynamic array with doubling growth strategy.
Move-only (no copy).
Supports `push_back`, `pop_back`, `operator[]`, iterators, `size`, `capacity`, `reserve`, and `clear`.
Variadic `emplace_back` constructs in vector storage and returns `false` without changing the vector if growth fails.

Checked `at`, `front`, and `back` return `maybe<T&>` (`maybe<const T&>` on a const vector). Out-of-range indexes and empty vectors return `nothing`. These accessors require an lvalue vector and no longer copy elements: copy explicitly if the value must survive reallocation or the end of the element's lifetime.

### `ktl::deque<T>`
Block-based queue. `push_back`, `pop_front`, `pop_back`, `back`, `reserve` (pushes within reserved
capacity never allocate).

### `ktl::string`
Mutable, heap-allocated string. Concatenation, comparison, substring operations.

### `ktl::string_view`
Non-owning, `constexpr`-compatible string reference. Does not allocate.

### `ktl::fixed_string<N>`
Fixed-capacity string that stores up to `N` characters inline.
Used by the [[Device Drivers|logging system]] for log messages (240 bytes).

### `ktl::static_array<T, N>`
Fixed-size array. Equivalent to `std::array`.

### `ktl::static_vector<T, N>`
Fixed-capacity vector with dynamic count. No heap allocation.

## Utilities
### `ktl::maybe<T>`
Optional value type.

`has_value()`, `value()`, `map(fn)`, `or_else(fn)`, `map_or(fn, default)`, `inspect(fn)`, `take()`.

### `ktl::result<T, E>`
Error handling type.

`is_ok()`, `is_err()`, `unwrap()`, `map(fn)`, `and_then(fn)`.

### `ktl::fmt`
Printf-style formatting. Custom types specialize `kfmt_printer<T>`. Used throughout the kernel for log output.

### Type Support
`ktl::type_traits`, `ktl::algorithm`, `ktl::utility` provide metaprogramming and algorithm foundations
(`move`, `forward`, `min`, `max`, etc.).

## Views & Non-owning Types
### `ktl::span<T>`
Non-owning `{ptr, size}` view over contiguous memory. Constructed from raw pointers or C-arrays.
Supports prefix slicing via `first(n)`, which clamps to the actual span size (forgiving style).

### Lazy ranges (`ktl::views`)
CRTP-based closure framework for zero-cost lazy view pipelines:
- **`enumerate`** -- yields `pair<size_t, Elem&>` (index + write-through reference)
- **`filter(Pred)`** -- lazy predicate filtering; iterator skips non-matching elements
