#include <elf/executable.h>
#include <elf/loader.h>
#include <elf/manifest.h>
#include <kernel/testing/testing.h>

using namespace elf;

KTEST_MODULE("userspace/elf_loader");

namespace {

// A synthetic ELF64 image, valid by default, that each case damages in exactly one way. Building
// images by hand rather than by linking one keeps the malformed cases reachable -- a linker will not
// emit a segment whose p_filesz exceeds its p_memsz, but an attacker will.
//
// alignas matters: parse_image() rejects a misaligned image outright, so an under-aligned buffer
// would make every case fail for the wrong reason.
struct Image {
    static constexpr size_t PHOFF            = sizeof(Elf64_Ehdr);
    static constexpr size_t MAX_PH           = MAX_SEGMENTS + 1;
    static constexpr size_t DATA_OFF         = PHOFF + MAX_PH * sizeof(Elf64_Phdr);

    alignas(8) uint8_t bytes[DATA_OFF + 512] = {};
    size_t size                              = sizeof(bytes);

    explicit Image(uint16_t phnum = 1) {
        auto& h = header();
        for (size_t i = 0; i < sizeof(ELF_MAGIC); i++) { h.e_ident[i] = ELF_MAGIC[i]; }
        h.e_ident[EI_CLASS]   = ELFCLASS64;
        h.e_ident[EI_DATA]    = ELFDATA2LSB;
        h.e_ident[EI_VERSION] = EV_CURRENT;
        h.e_type              = ET_EXEC;
        h.e_machine           = EM_NATIVE;
        h.e_version           = EV_CURRENT;
        h.e_entry             = 0x400000;
        h.e_phoff             = PHOFF;
        h.e_phentsize         = sizeof(Elf64_Phdr);
        h.e_phnum             = phnum;
        h.e_ehsize            = sizeof(Elf64_Ehdr);

        for (uint16_t i = 0; i < phnum; i++) { set_load(i, 0x400000 + static_cast<uint64_t>(i) * 0x1000); }
    }

    Elf64_Ehdr& header() { return *reinterpret_cast<Elf64_Ehdr*>(bytes); }
    Elf64_Phdr& phdr(size_t i) { return reinterpret_cast<Elf64_Phdr*>(bytes + PHOFF)[i]; }

    void set_load(size_t i, uint64_t vaddr) {
        auto& p    = phdr(i);
        p.p_type   = PT_LOAD;
        p.p_flags  = PF_R | PF_X;
        p.p_offset = DATA_OFF;
        p.p_vaddr  = vaddr;
        p.p_filesz = 0x40;
        p.p_memsz  = 0x1000;
        p.p_align  = 0x1000;
    }

    ParseResult parse() { return parse_image(bytes, size); }
};

template <typename F> bool rejects_with(elf_error expected, F mutate, uint16_t phnum = 1) {
    Image img(phnum);
    mutate(img);
    return img.parse().error == expected;
}

static_assert(region_in_bounds(8, 8, 16));
static_assert(!region_in_bounds(8, 9, 16));
static_assert(!region_in_bounds(UINT64_MAX - 15, 32, 16));

}  // namespace

KTEST_CASE(elf_loader_accepts_a_well_formed_image) {
    Image img(2);
    img.phdr(1).p_flags = PF_R | PF_W;

    auto parsed         = img.parse();
    KTEST_REQUIRE_TRUE(parsed.is_ok());

    auto loaded = parsed.unwrap();
    KTEST_REQUIRE_EQUAL(loaded.count, 2u);
    KTEST_EXPECT_EQUAL(loaded.entry, 0x400000ull);
    KTEST_EXPECT_EQUAL(loaded.segments[0].vaddr, 0x400000ull);
    KTEST_EXPECT_EQUAL(loaded.segments[0].filesz, 0x40ull);
    KTEST_EXPECT_EQUAL(loaded.segments[0].memsz, 0x1000ull);
    KTEST_EXPECT_EQUAL(loaded.segments[1].vaddr, 0x401000ull);
    KTEST_EXPECT_ALL((loaded.segments[0].flags & PF_X) != 0, (loaded.segments[1].flags & PF_W) != 0);
}

KTEST_CASE(executor_requires_absolute_file_paths) {
    constexpr char path[] = "/boot/bin/cat";
    KTEST_EXPECT_TRUE(executor::absolute(path, sizeof(path) - 1));
    KTEST_EXPECT_FALSE(executor::absolute(path, sizeof(path)));
    const char* invalid[] = {"", "/", "cat", "/boot/", "/boot//cat", "/./cat", "/boot/../cat"};
    for (auto* value : invalid) { KTEST_EXPECT_FALSE(executor::absolute(value, __builtin_strlen(value))); }
}

KTEST_CASE(executor_distinguishes_image_and_manifest_errors) {
    using executor::Status;
    Image img(2);
    Manifest manifest{};
    KTEST_REQUIRE_TRUE(executor::inspect(img.bytes, img.size, manifest) == Status::OK);
    KTEST_EXPECT_FALSE(manifest.present);
    KTEST_EXPECT_TRUE(executor::inspect(img.bytes, Image::DATA_OFF, manifest) == Status::INVALID_ELF);
    auto& note = img.phdr(1);
    note.p_type = PT_NOTE;
    note.p_filesz = 1;
    KTEST_REQUIRE_TRUE(img.parse().is_ok());
    KTEST_EXPECT_TRUE(executor::inspect(img.bytes, img.size, manifest) == Status::INVALID_MANIFEST);
}

KTEST_CASE(manifest_note_matches_host_tool) {
    // Compile tests/manifest.json using the same host tool that packages the guest.
    constexpr uint8_t bytes[] = {
#include "manifest.inc"
    };
    Image img(2);
    Manifest manifest;
    KTEST_REQUIRE_TRUE(parse_manifest(img.bytes, img.size, manifest));
    KTEST_EXPECT_FALSE(manifest.present);
    auto& h             = img.header();
    const auto& payload = img.phdr(0);
    auto& note          = img.phdr(1);
    note.p_type         = PT_NOTE;
    note.p_offset       = payload.p_offset + 128;
    note.p_filesz       = 24 + ((sizeof(bytes) + 3) & ~size_t{3});
    KTEST_REQUIRE_TRUE(note.p_filesz <= img.size - note.p_offset);
    auto* data                  = img.bytes + note.p_offset;
    constexpr uint32_t header[] = {12, sizeof(bytes), 1};
    __builtin_memcpy(data, header, 12);
    __builtin_memcpy(data + 12, "Archipelago", 12);
    __builtin_memcpy(data + 24, bytes, sizeof(bytes));
    KTEST_REQUIRE_TRUE(executor::inspect(img.bytes, img.size, manifest) == executor::Status::OK);
    KTEST_EXPECT_TRUE(manifest.present);
    KTEST_EXPECT_EQUAL(manifest.count, 11u);
    auto* service = manifest.find(Field::SERVICE, "files");
    KTEST_REQUIRE_TRUE(service != nullptr);
    KTEST_EXPECT_TRUE(__builtin_strcmp(service->value, "com.archipelago.files.v2") == 0);
    auto* empty = manifest.find(Field::ENTITLEMENT, "camera");
    KTEST_REQUIRE_TRUE(empty != nullptr);
    KTEST_EXPECT_EQUAL(empty->flags, Declaration::OPTIONAL | Declaration::SCOPED);
    KTEST_EXPECT_EQUAL(empty->value_size, 0u);
    KTEST_EXPECT_TRUE(manifest.find(Field::SERVICE, "missing") == nullptr);
    KTEST_EXPECT_TRUE(img.parse().is_ok());
    h.e_phnum   = 3;
    img.phdr(2) = note;
    KTEST_EXPECT_FALSE(parse_manifest(img.bytes, img.size, manifest));
    KTEST_EXPECT_FALSE(manifest.present);
    h.e_phnum = 2;
    for (size_t i = 0; i < note.p_filesz; ++i) {
        KTEST_EXPECT_FALSE(parse_manifest(img.bytes, note.p_offset + i, manifest));
    }
    constexpr size_t invalid[] = {0, 4, 6, 8, 9, 10, 12, 14, 16, 18};
    for (size_t pos : invalid) {
        data[24 + pos] ^= 0xff;
        KTEST_EXPECT_FALSE(parse_manifest(img.bytes, img.size, manifest));
        data[24 + pos] ^= 0xff;
    }
    data[12] = 'X';  // A foreign note is not a manifest.
    KTEST_EXPECT_TRUE(parse_manifest(img.bytes, img.size, manifest));
    KTEST_EXPECT_FALSE(manifest.present);
    data[12] = 'A';
    data[7]  = 0xff;
    KTEST_EXPECT_FALSE(parse_manifest(img.bytes, img.size, manifest));
}

KTEST_CASE(elf_loader_rejects_malformed_headers) {
    KTEST_EXPECT_ERR(parse_image(nullptr, 4096), elf_error::not_elf);
    KTEST_EXPECT_TRUE(rejects_with(elf_error::not_elf, [](Image& i) { i.size = sizeof(Elf64_Ehdr) - 1; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::not_elf, [](Image& i) { i.header().e_ident[1] = 'X'; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::not_elf, [](Image& i) { i.header().e_ident[EI_CLASS] = 1; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::not_elf, [](Image& i) { i.header().e_ident[EI_DATA] = 2; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::wrong_machine, [](Image& i) {
        i.header().e_machine = EM_NATIVE == EM_RISCV ? EM_X86_64 : EM_RISCV;
    }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::not_executable, [](Image& i) { i.header().e_type = ET_DYN; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::dynamic, [](Image& i) { i.phdr(1).p_type = PT_INTERP; }, 2));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::dynamic, [](Image& i) { i.phdr(1).p_type = PT_DYNAMIC; }, 2));
}

KTEST_CASE(elf_loader_enforces_segment_policy) {
    KTEST_EXPECT_TRUE(rejects_with(elf_error::wx_segment, [](Image& i) { i.phdr(0).p_flags |= PF_W; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::unaligned_segment, [](Image& i) { i.phdr(0).p_vaddr++; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::bad_segment, [](Image& i) { i.phdr(0).p_memsz = 1; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::bad_segment, [](Image& i) { i.phdr(0).p_vaddr = UINT64_MAX - 4095; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::no_segments, [](Image& i) { i.phdr(0).p_type = 4; }));  // PT_NOTE
    KTEST_EXPECT_ERR(Image(Image::MAX_PH).parse(), elf_error::too_many_segments);
}

KTEST_CASE(elf_loader_caps_mapped_size) {
    Image img;
    img.phdr(0).p_memsz = MAX_IMAGE_BYTES;
    KTEST_EXPECT_TRUE(img.parse().is_ok());
    img.phdr(0).p_memsz++;
    KTEST_EXPECT_ERR(img.parse(), elf_error::image_too_large);

    // Each segment is legal alone. Together they exceed the cap.
    Image summed(2);
    summed.phdr(0).p_memsz = MAX_IMAGE_BYTES;
    summed.phdr(1).p_vaddr = summed.phdr(0).p_vaddr + MAX_IMAGE_BYTES;
    KTEST_EXPECT_ERR(summed.parse(), elf_error::image_too_large);
}

KTEST_CASE(elf_loader_rejects_out_of_bounds_offsets) {
    KTEST_EXPECT_TRUE(rejects_with(elf_error::truncated, [](Image& i) { i.header().e_phoff = i.size + 1; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::truncated, [](Image& i) { i.header().e_phnum = 4096; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::truncated, [](Image& i) { i.header().e_phentsize--; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::truncated, [](Image& i) { i.phdr(0).p_offset = i.size - 8; }));
    KTEST_EXPECT_TRUE(rejects_with(elf_error::truncated, [](Image& i) { i.phdr(0).p_offset = UINT64_MAX - 15; }));
}

KTEST_CASE(elf_loader_validates_program_header_alignment_and_stride) {
    KTEST_EXPECT_TRUE(rejects_with(elf_error::truncated, [](Image& i) { i.header().e_phoff++; }));
    // The first header is aligned; the declared stride would misalign the second one.
    KTEST_EXPECT_TRUE(rejects_with(elf_error::truncated, [](Image& i) { i.header().e_phentsize++; }, 2));

    Image padded(2);
    const Elf64_Phdr second = padded.phdr(1);
    padded.phdr(1)          = {};
    padded.header().e_phentsize += alignof(Elf64_Phdr);
    auto* next  = reinterpret_cast<Elf64_Phdr*>(padded.bytes + Image::PHOFF + padded.header().e_phentsize);
    *next       = second;
    auto parsed = padded.parse();
    KTEST_REQUIRE_TRUE(parsed.is_ok());
    KTEST_REQUIRE_EQUAL(parsed.unwrap().count, 2u);
    KTEST_EXPECT_EQUAL(parsed.unwrap().segments[1].vaddr, second.p_vaddr);
}

KTEST_CASE(elf_loader_requires_executable_entry) {
    constexpr uint32_t nonexec[] = {PF_R, PF_R | PF_W};
    for (uint32_t flags : nonexec) {
        Image img(2);
        img.phdr(0).p_flags = flags;
        KTEST_EXPECT_ERR(img.parse(), elf_error::bad_entry);
        img.header().e_entry = img.phdr(1).p_vaddr;
        KTEST_EXPECT_TRUE(img.parse().is_ok());
    }
    Image img;
    img.phdr(0).p_memsz = 0x80;
    img.header().e_entry += 0x7f;
    KTEST_EXPECT_TRUE(img.parse().is_ok());
    img.header().e_entry++;
    KTEST_EXPECT_ERR(img.parse(), elf_error::bad_entry);
}

KTEST_CASE(elf_loader_validates_empty_load_segments) {
    Image img(2);
    img.phdr(1).p_memsz = 0;
    KTEST_EXPECT_ERR(img.parse(), elf_error::bad_segment);
    img.phdr(1).p_filesz = 0;
    img.phdr(1).p_flags  = 0;
    auto parsed          = img.parse();
    KTEST_REQUIRE_TRUE(parsed.is_ok());
    KTEST_EXPECT_EQUAL(parsed.unwrap().count, 1u);
}

KTEST_CASE(elf_loader_requires_representable_permissions) {
    constexpr uint32_t unreadable[] = {0u, PF_W, PF_X};
    for (uint32_t flags : unreadable) {
        Image img;
        img.phdr(0).p_flags = flags;
        KTEST_EXPECT_ERR(img.parse(), elf_error::unsupported_permissions);
    }
}
