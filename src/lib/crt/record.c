#include <startup.h>

_Static_assert(sizeof(startup_item) == 8 && sizeof(startup_frame) == 8, "startup layout");
_Static_assert(offsetof(startup_record, text) == 220 && sizeof(startup_record) == 1756, "startup layout");

static int equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

// Reject embedded NULs, non-shortest forms, surrogates and values past U+10FFFF.
static int utf8(const char* bytes, size_t length) {
    const unsigned char* p = (const unsigned char*)bytes;
    while (length) {
        unsigned first = *p++;
        --length;
        if (first == 0) { return 0; }
        if (first < 0x80) { continue; }
        if (first < 0xc2 || first > 0xf4) { return 0; }
        unsigned n = first < 0xe0 ? 1u : first < 0xf0 ? 2u : 3u;
        if (length < n || (first == 0xe0 && *p < 0xa0) || (first == 0xed && *p >= 0xa0) ||
            (first == 0xf0 && *p < 0x90) || (first == 0xf4 && *p >= 0x90)) {
            return 0;
        }
        length -= n;
        while (n--) {
            if ((*p++ & 0xc0) != 0x80) { return 0; }
        }
    }
    return 1;
}

static int valid_text(const startup_record* r, startup_string s) {
    const size_t end = (size_t)s.offset + s.length;
    return end < r->size - offsetof(startup_record, text) && !r->text[end] && utf8(r->text + s.offset, s.length);
}

static int claim(uint32_t* used, uint16_t slot, uint16_t count) {
    if (!slot || slot > count || (*used & (1u << slot))) { return 0; }
    *used |= 1u << slot;
    return 1;
}

int startup_valid(const startup_record* r, size_t length) {
    if (length < offsetof(startup_record, text) || length > sizeof(*r) || r->magic != STARTUP_MAGIC ||
        r->version != STARTUP_VERSION || r->size != length || r->argument_count > STARTUP_ARGS ||
        r->endowment_count > STARTUP_ENDOWMENTS || r->handle_count > STARTUP_HANDLES) {
        return 0;
    }
    if (r->directory) {
        if (!valid_text(r, r->cwd) || r->text[r->cwd.offset] != '/') { return 0; }
    } else if (r->cwd.offset || r->cwd.length) {
        return 0;
    }
    if (!!r->output != !!r->diagnostic || (r->input && !r->output)) { return 0; }
    uint32_t used          = 1;
    const uint16_t slots[] = {r->directory, r->view, r->input, r->output, r->diagnostic};
    for (size_t i = 0; i < 5; ++i) {
        if (slots[i] && !claim(&used, slots[i], r->handle_count)) { return 0; }
    }
    for (size_t i = 0; i < r->argument_count; ++i) {
        const startup_item* item = &r->arguments[i];
        if (item->tag == STARTUP_STR) {
            if (item->slot || !valid_text(r, item->text)) { return 0; }
        } else if (item->tag != STARTUP_CAP || item->text.offset || item->text.length ||
                   !claim(&used, item->slot, r->handle_count)) {
            return 0;
        }
    }
    for (size_t i = 0; i < r->endowment_count; ++i) {
        const startup_item* item = &r->endowments[i];
        if (item->tag != STARTUP_CAP || !item->text.length || !valid_text(r, item->text) ||
            !claim(&used, item->slot, r->handle_count)) {
            return 0;
        }
        for (size_t j = 0; j < i; ++j) {
            if (equal(r->text + item->text.offset, r->text + r->endowments[j].text.offset)) { return 0; }
        }
    }
    return used == (1u << (1 + r->handle_count)) - 1;
}

void startup_init(startup* s) {
    *s                = (startup){0};
    s->record.magic   = STARTUP_MAGIC;
    s->record.version = STARTUP_VERSION;
    s->record.size    = offsetof(startup_record, text);
}

static int put(startup_record* r, startup_string* dest, const char* text) {
    if (!text) { return 0; }
    size_t left = sizeof(*r) - r->size;
    size_t len  = 0;
    while (len < left && text[len]) { ++len; }
    if (len == left || !utf8(text, len)) { return 0; }
    dest->offset = (uint16_t)(r->size - offsetof(startup_record, text));
    dest->length = (uint16_t)len;
    for (size_t i = 0; i <= len; ++i) { r->text[dest->offset + i] = text[i]; }
    r->size += (uint16_t)(len + 1);
    return 1;
}

int startup_attach(startup* s, uint16_t* slot, uint64_t handle) {
    if (*slot || s->record.handle_count >= STARTUP_HANDLES || (int64_t)handle < 0) { return 0; }
    for (size_t i = 0; i < s->record.handle_count; ++i) {
        if (s->handles[i] == handle) { return 0; }
    }
    s->handles[s->record.handle_count++] = handle;
    *slot                                = s->record.handle_count;
    return 1;
}

int startup_directory(startup* s, const char* absolute, uint64_t directory) {
    startup_record* r = &s->record;
    if (!absolute || *absolute != '/' || r->directory || !put(r, &r->cwd, absolute)) { return 0; }
    if (startup_attach(s, &r->directory, directory)) { return 1; }
    r->size -= (uint16_t)(r->cwd.length + 1);
    r->cwd = (startup_string){0};
    return 0;
}

int startup_add_string(startup* s, const char* value) {
    startup_record* r = &s->record;
    if (r->argument_count >= STARTUP_ARGS) { return 0; }
    startup_item* item = &r->arguments[r->argument_count];
    if (!put(r, &item->text, value)) { return 0; }
    item->tag = STARTUP_STR;
    ++r->argument_count;
    return 1;
}

int startup_add_argument(startup* s, uint64_t handle) {
    startup_record* r = &s->record;
    if (r->argument_count >= STARTUP_ARGS) { return 0; }
    startup_item* item = &r->arguments[r->argument_count];
    if (!startup_attach(s, &item->slot, handle)) { return 0; }
    item->tag = STARTUP_CAP;
    ++r->argument_count;
    return 1;
}

int startup_endow(startup* s, const char* name, uint64_t handle) {
    startup_record* r = &s->record;
    if (r->endowment_count >= STARTUP_ENDOWMENTS || !name || !*name || startup_named(s, name) != STARTUP_NONE) {
        return 0;
    }
    startup_item* item = &r->endowments[r->endowment_count];
    if (!put(r, &item->text, name)) { return 0; }
    if (!startup_attach(s, &item->slot, handle)) {
        r->size -= (uint16_t)(item->text.length + 1);
        *item = (startup_item){0};
        return 0;
    }
    item->tag = STARTUP_CAP;
    ++r->endowment_count;
    return 1;
}

uint64_t startup_handle(const startup* s, uint16_t slot) {
    return slot && slot <= s->record.handle_count && slot <= STARTUP_HANDLES ? s->handles[slot - 1] : STARTUP_NONE;
}

uint64_t startup_named(const startup* s, const char* name) {
    const startup_record* r = &s->record;
    for (size_t i = 0; i < r->endowment_count; ++i) {
        const startup_item* item = &r->endowments[i];
        if (equal(r->text + item->text.offset, name)) { return startup_handle(s, item->slot); }
    }
    return STARTUP_NONE;
}

const char* startup_argument(const startup* s, size_t position) {
    const startup_record* r = &s->record;
    if (position >= r->argument_count || r->arguments[position].tag != STARTUP_STR) { return NULL; }
    return r->text + r->arguments[position].text.offset;
}
