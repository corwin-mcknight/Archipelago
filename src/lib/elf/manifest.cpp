#include <elf/format.h>
#include <elf/manifest.h>

namespace elf {
namespace {
uint16_t word(const uint8_t* data) { return static_cast<uint16_t>(data[0] | (data[1] << 8)); }
uint32_t dword(const uint8_t* data) { return word(data) | (static_cast<uint32_t>(word(data + 2)) << 16); }
size_t padded(size_t size) { return (size + 3) & ~size_t{3}; }

int compare(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a - *b;
}

bool string(const char* bytes, size_t size, bool name = false) {
    if (size < 2 || size > (name ? 128u : 256u) || bytes[size - 1] != 0) { return false; }
    for (size_t i = 0; i + 1 < size; ++i) {
        const auto c = bytes[i];
        if (c < 32 || c > 126) { return false; }
        if (name && !(('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') || ('0' <= c && c <= '9') || c == '.' ||
                      c == '-' || c == '_')) {
            return false;
        }
    }
    return true;
}

bool scopes(const char* bytes, size_t size) {
    const char* previous = nullptr;
    while (size) {
        size_t n = 0;
        while (n < size && bytes[n]) { ++n; }
        if (n == size || !string(bytes, n + 1) || (previous && compare(previous, bytes) >= 0)) { return false; }
        previous = bytes;
        bytes += n + 1;
        size -= n + 1;
    }
    return true;
}

bool valid(const Declaration& d, bool has_provider) {
    const auto key  = d.key;
    const char* v   = d.value;
    const auto n    = d.value_size;
    const auto mode = d.flags & ~Declaration::OPTIONAL;
    switch (d.field) {
        case Field::METADATA:
            if (d.flags) { return false; }
            if (!compare(key, "id")) { return string(v, n, true); }
            return (!compare(key, "name") || !compare(key, "version") || !compare(key, "description")) && string(v, n);
        case Field::SERVICE: return !mode && string(v, n, true);
        case Field::PROVIDER: return !d.flags && !n;
        case Field::ACTIVATION:
            return !d.flags && has_provider && !compare(key, "activation") && string(v, n) &&
                   (!compare(v, "boot") || !compare(v, "on-demand") || !compare(v, "on-launch"));
        case Field::ENTITLEMENT:
            if (!mode) { return !n; }
            if (mode == Declaration::SCOPED) { return scopes(v, n); }
            if (mode != Declaration::ARGUMENTS || n > 4 || !string(v, n)) { return false; }
            if (!compare(v, "all")) { return true; }
            if (n > 2 && v[0] == '0') { return false; }
            unsigned index = 0;
            for (; *v; ++v) {
                if (*v < '0' || *v > '9') { return false; }
                index = index * 10 + static_cast<unsigned>(*v - '0');
            }
            return index <= 255;
    }
    return false;
}

bool descriptor(const uint8_t* data, size_t size, Manifest& out) {
    if (size < 8 || dword(data) != 0x464e4d41 || word(data + 4) != 1) { return false; }  // AMNF
    const size_t count = word(data + 6);
    if (count > Manifest::MAX_RECORDS) { return false; }
    bool provider = false;
    size_t pos    = 8;
    for (size_t i = 0; i < count; ++i) {
        if (size - pos < 8 || word(data + pos + 6)) { return false; }
        const auto* record = data + pos;
        pos += 8;
        const auto nk = word(record + 2);
        const auto nv = word(record + 4);
        if (size - pos < static_cast<size_t>(nk) + nv) { return false; }
        const auto* key = reinterpret_cast<const char*>(data + pos);
        if (!string(key, nk, true)) { return false; }
        Declaration d{static_cast<Field>(record[0]), record[1], nv, key, key + nk};
        if (!valid(d, provider)) { return false; }
        if (i) {
            const auto& prev = out.entries[i - 1];
            if (prev.field > d.field || (prev.field == d.field && compare(prev.key, key) >= 0)) { return false; }
        }
        out.entries[i] = d;
        provider |= d.field == Field::PROVIDER;
        pos += nk + nv;
    }
    if (pos != size) { return false; }
    out.count   = count;
    out.present = true;
    return true;
}

bool parse_notes(const uint8_t* note, size_t size, Manifest& out) {
    constexpr char OWNER[] = "Archipelago";
    while (size) {
        if (size < 12) { return false; }
        const auto namesz   = dword(note);
        const auto descsz   = dword(note + 4);
        const size_t offset = 12 + padded(namesz);
        const size_t total  = offset + padded(descsz);
        if (total > size) { return false; }
        bool ours = namesz == sizeof(OWNER) && dword(note + 8) == 1;
        for (size_t i = 0; ours && i < sizeof(OWNER); ++i) { ours = note[12 + i] == OWNER[i]; }
        if (ours && (out.present || !descriptor(note + offset, descsz, out))) { return false; }
        note += total;
        size -= total;
    }
    return true;
}
}  // namespace

const Declaration* Manifest::find(Field kind, const char* key) const {
    for (const auto& d : *this) {
        if (d.field == kind && !compare(d.key, key)) { return &d; }
    }
    return nullptr;
}

bool parse_manifest(const void* data, size_t size, Manifest& result) {
    result.count   = 0;
    result.present = false;
    const auto* h  = header_of(data, size);
    if (!h || h->e_type != ET_EXEC || h->e_machine != EM_NATIVE || h->e_version != EV_CURRENT ||
        h->e_ehsize != sizeof(Elf64_Ehdr) || h->e_phoff < sizeof(Elf64_Ehdr) || h->e_phoff % alignof(Elf64_Phdr) ||
        h->e_phentsize != sizeof(Elf64_Phdr) || !h->e_phnum || h->e_phnum == 0xffff ||
        !region_in_bounds(h->e_phoff, h->e_phnum * sizeof(Elf64_Phdr), size)) {
        return false;
    }
    const auto* base  = static_cast<const uint8_t*>(data);
    const auto* table = reinterpret_cast<const Elf64_Phdr*>(base + h->e_phoff);
    for (size_t i = 0; i < h->e_phnum; ++i) {
        const auto& ph = table[i];
        if (!region_in_bounds(ph.p_offset, ph.p_filesz, size) ||
            (ph.p_type == PT_NOTE && !parse_notes(base + ph.p_offset, ph.p_filesz, result))) {
            result.count   = 0;
            result.present = false;
            return false;
        }
    }
    return true;
}
}  // namespace elf
