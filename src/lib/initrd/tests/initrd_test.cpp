#include <fileservice/protocol.h>
#include <initrd/initrd.h>
#include <kernel/testing/testing.h>

#include "../../../srv/files/access.h"
#include "../../../srv/files/archive.h"

KTEST_MODULE("userspace/initrd");

namespace {

using initrd::BLOCK_SIZE;
using initrd::Entry;
using initrd::Reader;
using initrd::Result;

void copy_text(uint8_t* dest, const char* text) {
    for (size_t i = 0; text[i] != 0; i++) { dest[i] = static_cast<uint8_t>(text[i]); }
}

bool equal_text(const char* a, const char* b) { return __builtin_strcmp(a, b) == 0; }

void write_octal(uint8_t* dest, size_t size, uint64_t value) {
    dest[size - 1] = 0;
    for (size_t i = size - 1; i != 0; i--) {
        dest[i - 1] = static_cast<uint8_t>('0' + value % 8);
        value /= 8;
    }
}

void checksum(uint8_t* header) {
    for (size_t i = 148; i < 156; i++) { header[i] = ' '; }
    uint64_t sum = 0;
    for (size_t i = 0; i < BLOCK_SIZE; i++) { sum += header[i]; }
    write_octal(header + 148, 7, sum);
}

// Synthetic headers let each test reach one malformed condition that a normal tar writer refuses
// to produce. A fixture uses trailing zero blocks matching ordinary tar record padding.
struct Archive {
    uint8_t bytes[8192] = {};
    size_t used         = 0;
    size_t size         = 2 * BLOCK_SIZE;

    uint8_t* add(const char* path, const char* data = "", char type = '0', const char* prefix = "") {
        uint8_t* header = bytes + used;
        copy_text(header, path);
        write_octal(header + 100, 8, 0755);
        write_octal(header + 108, 8, 0);
        write_octal(header + 116, 8, 0);
        const auto data_size = __builtin_strlen(data);
        write_octal(header + 124, 12, data_size);
        write_octal(header + 136, 12, 0);
        header[156] = static_cast<uint8_t>(type);
        copy_text(header + 257, "ustar");
        copy_text(header + 263, "00");
        copy_text(header + 345, prefix);
        copy_text(header + BLOCK_SIZE, data);
        checksum(header);
        used += BLOCK_SIZE + (data_size + BLOCK_SIZE - 1) / BLOCK_SIZE * BLOCK_SIZE;
        size = used + 2 * BLOCK_SIZE;
        return header;
    }

    bool valid() { return Reader(bytes, size).validate(); }
};

template <typename F> bool rejects(F mutate) {
    Archive archive;
    uint8_t* header = archive.add("bootstrap/elf_loader.elf", "elf bytes");
    mutate(header);
    checksum(header);
    return !archive.valid();
}

bool valid_entry(const char* path, char type = '0', const char* prefix = "") {
    Archive archive;
    archive.add(path, "", type, prefix);
    return archive.valid();
}

bool name_valid(const char* path, bool directory = false) {
    Entry entry     = {};
    entry.directory = directory;
    copy_text(reinterpret_cast<uint8_t*>(entry.path), path);
    char name[initrd::BOOTSTRAP_NAME_MAX + 1];
    return initrd::bootstrap_name(entry, name);
}

}  // namespace

KTEST_CASE(initrd_reads_sorted_files_and_directories) {
    Archive archive;
    archive.add("bootstrap/", "", '5');
    archive.add("bootstrap/echo.elf", "echo bytes");

    Reader reader(archive.bytes, archive.size);
    KTEST_REQUIRE_TRUE(reader.validate());
    Entry entry;
    KTEST_REQUIRE_TRUE(reader.next(entry) == Result::ENTRY);
    KTEST_EXPECT_ALL(entry.directory, entry.size == 0, equal_text(entry.path, "bootstrap"));
    KTEST_EXPECT_FALSE(initrd::is_bootstrap_path(entry));
    KTEST_REQUIRE_TRUE(reader.next(entry) == Result::ENTRY);
    KTEST_EXPECT_ALL(!entry.directory, entry.size == 10, equal_text(entry.path, "bootstrap/echo.elf"));
    KTEST_EXPECT_TRUE(initrd::is_bootstrap_path(entry));
    KTEST_EXPECT_EQUAL(entry.data[0], static_cast<uint8_t>('e'));
    KTEST_EXPECT_EQUAL(entry.data[9], static_cast<uint8_t>('s'));
    char name[initrd::BOOTSTRAP_NAME_MAX + 1];
    KTEST_REQUIRE_TRUE(initrd::bootstrap_name(entry, name));
    KTEST_EXPECT_TRUE(equal_text(name, "echo"));
    KTEST_EXPECT_TRUE(reader.next(entry) == Result::END);
    KTEST_EXPECT_ALL(entry.data == nullptr, entry.size == 0, entry.path[0] == 0);
    KTEST_EXPECT_TRUE(reader.next(entry) == Result::END);
    reader.reset();
    KTEST_EXPECT_TRUE(reader.next(entry) == Result::ENTRY);
}

KTEST_CASE(initrd_accepts_empty_archives_and_record_padding) {
    Archive archive;
    KTEST_EXPECT_TRUE(archive.valid());
    archive.add("config", "", 0, "etc/archipelago");
    // Read the padded archive from an intentionally unaligned address.
    alignas(8) uint8_t unaligned[sizeof(archive.bytes) + 1] = {};
    __builtin_memcpy(unaligned + 1, archive.bytes, archive.size);
    Reader reader(unaligned + 1, sizeof(archive.bytes));
    KTEST_REQUIRE_TRUE(reader.validate());
    Entry entry;
    KTEST_REQUIRE_TRUE(reader.next(entry) == Result::ENTRY);
    KTEST_EXPECT_EQUAL(entry.size, 0u);
    KTEST_EXPECT_TRUE(equal_text(entry.path, "etc/archipelago/config"));
    KTEST_EXPECT_TRUE(reader.next(entry) == Result::END);
}

KTEST_CASE(initrd_rejects_bad_magic_versions_and_checksums) {
    KTEST_EXPECT_TRUE(rejects([](uint8_t* h) { h[257] = 'x'; }));
    KTEST_EXPECT_TRUE(rejects([](uint8_t* h) { h[262] = ' '; }));
    KTEST_EXPECT_TRUE(rejects([](uint8_t* h) { h[264] = '1'; }));
    Archive archive;
    auto* header = archive.add("file", "data");
    header[0]    = 'g';  // Do not recalculate checksum for this corruption.
    KTEST_EXPECT_FALSE(archive.valid());
    checksum(header);
    header[148] = '8';
    KTEST_EXPECT_FALSE(archive.valid());
}

KTEST_CASE(initrd_rejects_extensions_links_devices_and_directory_payloads) {
    constexpr char unsupported[] = {'1', '2', '3', '4', '6', '7', 'g', 'x', 'L', 'K', 'S'};
    for (char type : unsupported) {
        KTEST_EXPECT_TRUE(rejects([type](uint8_t* h) { h[156] = static_cast<uint8_t>(type); }));
    }
    KTEST_EXPECT_TRUE(rejects([](uint8_t* h) { h[156] = '5'; }));
    KTEST_EXPECT_TRUE(rejects([](uint8_t* h) { h[157] = 'x'; }));
    KTEST_EXPECT_TRUE(rejects([](uint8_t* h) { h[500] = 'x'; }));
}

KTEST_CASE(initrd_requires_strict_octal_fields) {
    constexpr size_t fields[] = {100, 108, 116, 124, 136, 329, 337};
    for (size_t offset : fields) {
        KTEST_EXPECT_TRUE(rejects([offset](uint8_t* h) { h[offset] = '8'; }));
        KTEST_EXPECT_TRUE(rejects([offset](uint8_t* h) { h[offset] = 0x80; }));
        KTEST_EXPECT_TRUE(rejects([offset](uint8_t* h) { h[offset] = '-'; }));
        KTEST_EXPECT_TRUE(rejects([offset](uint8_t* h) {
            h[offset]     = '0';
            h[offset + 1] = 0;
            h[offset + 2] = '1';
        }));
    }
    KTEST_EXPECT_TRUE(rejects([](uint8_t* h) {
        for (size_t i = 124; i < 136; i++) { h[i] = 0; }
    }));
    KTEST_EXPECT_TRUE(rejects([](uint8_t* h) {
        for (size_t i = 124; i < 136; i++) { h[i] = '7'; }
    }));
    // Conventional leading spaces and mixed NUL/space padding remain accepted.
    Archive archive;
    auto* header = archive.add("file", "data");
    header[100]  = ' ';
    header[107]  = ' ';
    checksum(header);
    KTEST_EXPECT_TRUE(archive.valid());
}

KTEST_CASE(initrd_rejects_noncanonical_paths) {
    const char* paths[] = {"",      "/file",   "../file", "a/../file", "./file", "a/./file", "a//file",
                           "file/", "a\\file", "a\nfile", "a\x7f",     "a\x80",  ".",        ".."};
    for (const char* path : paths) { KTEST_EXPECT_FALSE(valid_entry(path)); }
    KTEST_EXPECT_TRUE(rejects([](uint8_t* h) { h[99] = 'x'; }));
    KTEST_EXPECT_FALSE(valid_entry("file", '0', "../prefix"));
    KTEST_EXPECT_FALSE(valid_entry("file", '0', "prefix/"));
    KTEST_EXPECT_FALSE(valid_entry("/", '5'));
    KTEST_EXPECT_FALSE(valid_entry("directory//", '5'));
}

KTEST_CASE(initrd_bounds_reconstructed_paths) {
    char prefix[156] = {}, name[101] = {};
    __builtin_memset(prefix, 'a', 155);
    __builtin_memset(name, 'b', 100);
    KTEST_EXPECT_TRUE(valid_entry(name));
    KTEST_EXPECT_FALSE(valid_entry(name, '0', prefix));
    name[99] = 0;
    KTEST_EXPECT_TRUE(valid_entry(name, '0', prefix));
    name[99] = '/';
    KTEST_EXPECT_TRUE(valid_entry(name, '5', prefix));
}

KTEST_CASE(initrd_rejects_duplicate_and_unsorted_paths) {
    Archive unsorted;
    unsorted.add("z", "first");
    unsorted.add("a", "second");
    KTEST_EXPECT_FALSE(unsorted.valid());
    Archive directory_alias;
    directory_alias.add("directory", "", '5');
    directory_alias.add("directory/", "", '5');
    KTEST_EXPECT_FALSE(directory_alias.valid());
    Archive prefix_alias;
    prefix_alias.add("a/b", "first");
    prefix_alias.add("b", "second", '0', "a");
    KTEST_EXPECT_FALSE(prefix_alias.valid());
}

KTEST_CASE(initrd_rejects_truncated_and_oversized_archives) {
    Archive archive;
    archive.add("file", "payload");
    KTEST_EXPECT_FALSE(Reader(nullptr, archive.size).validate());
    KTEST_EXPECT_FALSE(Reader(archive.bytes, initrd::MAX_ARCHIVE_BYTES + BLOCK_SIZE).validate());
    for (size_t size = 0; size < archive.size; size++) { KTEST_REQUIRE_FALSE(Reader(archive.bytes, size).validate()); }
    write_octal(archive.bytes + 124, 12, sizeof(archive.bytes));
    checksum(archive.bytes);
    KTEST_EXPECT_FALSE(archive.valid());
}

KTEST_CASE(initrd_validates_payload_padding_and_the_complete_trailer) {
    Archive padding;
    auto* first           = padding.add("file", "data");
    first[BLOCK_SIZE + 4] = 1;
    KTEST_EXPECT_FALSE(padding.valid());
    Archive trailer;
    trailer.add("file", "data");
    trailer.bytes[trailer.size - 1] = 1;
    KTEST_EXPECT_FALSE(trailer.valid());
    // A zero block followed by another header cannot prematurely end validation.
    Archive hidden;
    hidden.add("a", "");
    hidden.used += BLOCK_SIZE;
    hidden.add("b", "");
    KTEST_EXPECT_FALSE(hidden.valid());
}

KTEST_CASE(initrd_validation_finds_late_corruption_before_iteration) {
    Archive archive;
    archive.add("bootstrap/elf_loader.elf", "loader");
    auto* second = archive.add("bootstrap/selftest.elf", "test");
    second[0]    = 'X';
    Reader reader(archive.bytes, archive.size);
    KTEST_EXPECT_FALSE(reader.validate());
    Entry entry;
    KTEST_REQUIRE_TRUE(reader.next(entry) == Result::ENTRY);
    KTEST_EXPECT_TRUE(reader.next(entry) == Result::ERROR);
    KTEST_EXPECT_ALL(entry.data == nullptr, entry.path[0] == 0, entry.size == 0);
    KTEST_EXPECT_TRUE(reader.next(entry) == Result::ERROR);
}

KTEST_CASE(initrd_bootstrap_names_match_coordinator_limits) {
    KTEST_EXPECT_TRUE(name_valid("bootstrap/elf_loader.elf"));
    KTEST_EXPECT_TRUE(name_valid("bootstrap/server_12.elf"));
    KTEST_EXPECT_TRUE(name_valid("bootstrap/abcdefghijklmnopqrstuvwxyzabcde.elf"));
    const char* invalid[] = {"bootstrap",
                             "bootstrap/",
                             "bootstrap/.elf",
                             "bootstrap/.hidden.elf",
                             "bootstrap/Elf_loader.elf",
                             "bootstrap/12server.elf",
                             "bootstrap/server-name.elf",
                             "bootstrap/nested/server.elf",
                             "bootstrap/server",
                             "bootstrap/server.ELF",
                             "bootstrap/abcdefghijklmnopqrstuvwxyzabcdef.elf",
                             "other/server.elf"};
    for (const char* path : invalid) { KTEST_EXPECT_FALSE(name_valid(path)); }
    KTEST_EXPECT_FALSE(name_valid("bootstrap/server.elf", true));
    Entry nested = {};
    copy_text(reinterpret_cast<uint8_t*>(nested.path), "bootstrap/subdir/server.elf");
    KTEST_EXPECT_TRUE(initrd::is_bootstrap_path(nested));
}

KTEST_CASE(file_archive_index_confines_lookup_and_orders_siblings) {
    Archive fixture;
    fixture.add("a", "", '5');
    fixture.add("a-", "sibling");
    fixture.add("a/z", "child");
    fixture.add("ab", "another sibling");
    fileservice::NodeStore index;
    KTEST_REQUIRE_TRUE(index.load(fixture.bytes, fixture.size));

    fileservice::NodeId directory;
    KTEST_REQUIRE_EQUAL(index.lookup(fileservice::ROOT, "a", 1, directory), 0u);
    fileservice::NodeId file;
    KTEST_REQUIRE_EQUAL(index.lookup(directory, "z", 1, file), 0u);
    KTEST_EXPECT_EQUAL(index.node(file).entry.size, 5u);
    KTEST_EXPECT_EQUAL(index.write(file, 0, "x", 1), fileservice::READ_ONLY);
    KTEST_EXPECT_EQUAL(index.create(fileservice::ROOT, "other", 5, file), fileservice::READ_ONLY);
    KTEST_EXPECT_EQUAL(index.lookup(directory, "../ab", 5, file), fileservice::INVALID_PATH);
    KTEST_EXPECT_EQUAL(index.lookup(directory, "missing/..", 10, file), fileservice::INVALID_PATH);
    KTEST_EXPECT_EQUAL(index.lookup(directory, "ab", 2, file), fileservice::NOT_FOUND);

    const auto sibling = index.node(directory).next;
    KTEST_REQUIRE_TRUE(index.contains(sibling));
    KTEST_EXPECT_TRUE(equal_text(index.node(sibling).entry.path, "a-"));
    const auto last = index.node(sibling).next;
    KTEST_REQUIRE_TRUE(index.contains(last));
    KTEST_EXPECT_TRUE(equal_text(index.node(last).entry.path, "ab"));
    KTEST_EXPECT_EQUAL(index.node(last).next, 0u);
}

KTEST_CASE(file_archive_index_requires_directory_parents) {
    const bool cases[] = {false, true};
    for (bool file_parent : cases) {
        Archive fixture;
        if (file_parent) { fixture.add("a", "file"); }
        fixture.add("a/b", "file");
        KTEST_REQUIRE_TRUE(fixture.valid());
        fileservice::NodeStore index;
        KTEST_EXPECT_FALSE(index.load(fixture.bytes, fixture.size));
    }
}

KTEST_CASE(file_nodes_store_bytes_and_nested_children) {
    using namespace fileservice;
    fileservice::NodeStore index;
    KTEST_REQUIRE_TRUE(index.initialize_ram());
    NodeId hello, upper, drafts, today, found;
    KTEST_REQUIRE_EQUAL(index.create(ROOT, "hello", 5, hello), 0u);
    KTEST_REQUIRE_EQUAL(index.create(ROOT, "Hello", 5, upper), 0u);
    KTEST_EXPECT_EQUAL(index.node(ROOT).first_child, upper);
    KTEST_EXPECT_EQUAL(index.node(upper).next, hello);
    KTEST_REQUIRE_EQUAL(index.write(hello, 0, "hello", 5), 0u);
    KTEST_REQUIRE_EQUAL(index.create(hello, "drafts", 6, drafts), 0u);
    KTEST_REQUIRE_EQUAL(index.create(drafts, "today", 5, today), 0u);
    KTEST_REQUIRE_EQUAL(index.lookup(ROOT, "hello/drafts/today", 18, found), 0u);
    KTEST_EXPECT_EQUAL(found, today);
    KTEST_EXPECT_ALL(index.node(hello).entry.directory, !index.node(today).entry.directory);
    KTEST_EXPECT_EQUAL(index.lookup(today, "none", 4, found), NOT_FOUND);
    const auto& entry = index.node(hello).entry;
    KTEST_REQUIRE_EQUAL(entry.size, 5u);
    KTEST_EXPECT_EQUAL(__builtin_memcmp(entry.data, "hello", 5), 0);
    KTEST_EXPECT_EQUAL(index.node(upper).entry.size, 0u);
}

KTEST_CASE(file_nodes_grow_preserving_names_and_ids) {
    using namespace fileservice;
    fileservice::NodeStore index;
    KTEST_REQUIRE_TRUE(index.initialize_ram());
    NodeId created;
    KTEST_EXPECT_EQUAL(index.create(ROOT, "", 0, created), INVALID_PATH);
    KTEST_EXPECT_EQUAL(index.create(ROOT, "..", 2, created), INVALID_PATH);
    KTEST_EXPECT_EQUAL(index.create(ROOT, "a/b", 3, created), INVALID_PATH);
    KTEST_EXPECT_EQUAL(index.create(ROOT, "nul\0byte", 8, created), INVALID_PATH);
    char longest[initrd::MAX_PATH_BYTES];
    for (char& byte : longest) { byte = 'x'; }
    KTEST_REQUIRE_EQUAL(index.create(ROOT, longest, sizeof(longest), created), 0u);
    const NodeId parent = created;
    KTEST_REQUIRE_EQUAL(index.create(parent, "x", 1, created), 0u);
    const NodeId nested = created;
    for (size_t i = 1; i <= 512; ++i) {
        const char name[] = {static_cast<char>('a' + (i / 26) % 26), static_cast<char>('a' + i % 26)};
        KTEST_REQUIRE_EQUAL(index.create(ROOT, name, sizeof(name), created), 0u);
    }
    KTEST_REQUIRE_EQUAL(index.lookup(parent, "x", 1, created), 0u);
    KTEST_EXPECT_EQUAL(created, nested);
    KTEST_REQUIRE_EQUAL(index.lookup(ROOT, longest, sizeof(longest), created), 0u);
    KTEST_EXPECT_EQUAL(created, parent);
    KTEST_EXPECT_EQUAL(index.create(ROOT, longest, sizeof(longest), created), ALREADY_EXISTS);
}

KTEST_CASE(file_nodes_grow_byte_storage_and_preserve_contents_on_overflow) {
    using namespace fileservice;
    fileservice::NodeStore index;
    KTEST_REQUIRE_TRUE(index.initialize_ram());
    NodeId created;
    KTEST_REQUIRE_EQUAL(index.create(ROOT, "log", 3, created), 0u);
    KTEST_EXPECT_EQUAL(index.write(created, UINT64_MAX, "x", 1), INVALID_OFFSET);
    KTEST_REQUIRE_EQUAL(index.write(created, 0, "abc", 3), 0u);
    static constexpr char block[1024] = {};
    for (size_t i = 0; i < 1025; ++i) {
        KTEST_REQUIRE_EQUAL(index.write(ROOT, index.node(ROOT).entry.size, block, sizeof(block)), 0u);
    }
    KTEST_EXPECT_EQUAL(index.node(ROOT).entry.size, 1025u * sizeof(block));
    KTEST_EXPECT_EQUAL(index.write(created, 1, "x", SIZE_MAX), RESOURCE_EXHAUSTED);
    KTEST_EXPECT_EQUAL(index.write(created, 3, "", 0), 0u);
    KTEST_REQUIRE_EQUAL(index.node(created).entry.size, 3u);
    KTEST_EXPECT_EQUAL(__builtin_memcmp(index.node(created).entry.data, "abc", 3), 0);
    KTEST_EXPECT_EQUAL(index.write(created, 2, "X", 1), 0u);
    KTEST_EXPECT_EQUAL(index.node(created).entry.data[2], static_cast<uint8_t>('X'));
}

KTEST_CASE(file_handles_limit_operations_and_descendant_grants) {
    using namespace fileservice;
    const Access inbox{CREATE_CHILD, APPEND_BYTES};
    KTEST_EXPECT_TRUE(inbox.allows(CREATE_CHILD));
    KTEST_EXPECT_FALSE(inbox.allows(LOOKUP));
    KTEST_EXPECT_FALSE(inbox.allows(APPEND_BYTES));
    KTEST_EXPECT_EQUAL(inbox.grant({APPEND_BYTES, 0}), 0u);
    KTEST_EXPECT_EQUAL(inbox.grant({READ_WRITE, 0}), ACCESS_DENIED);
    KTEST_EXPECT_EQUAL(inbox.grant({APPEND_BYTES, READ_WRITE}), ACCESS_DENIED);
    const Access root{ALL_RIGHTS, ALL_RIGHTS};
    KTEST_EXPECT_EQUAL(root.grant({LOOKUP, READ_BYTES}), 0u);
    KTEST_EXPECT_EQUAL(root.grant({READ_BYTES | APPEND_BYTES, 0}), UNSUPPORTED);
    KTEST_EXPECT_EQUAL(root.grant({0, ~ALL_RIGHTS}), UNSUPPORTED);
}
