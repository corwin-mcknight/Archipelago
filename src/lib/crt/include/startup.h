#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Wire format. All offsets are relative to text, lengths exclude the checked trailing NUL.
// A slot is a one-based index into the separately transferred handles. Zero means absent.
#define STARTUP_MAGIC 0x54535041u /* APST */
#define STARTUP_VERSION 1u
#define STARTUP_STR 1u
#define STARTUP_CAP 2u
#define STARTUP_ARGS 16u
#define STARTUP_ENDOWMENTS 8u
#define STARTUP_HANDLES (5u + STARTUP_ARGS + STARTUP_ENDOWMENTS)
#define STARTUP_NONE UINT64_MAX
typedef struct startup_string {
    uint16_t offset, length;
} startup_string;
typedef struct startup_item {
    uint16_t tag, slot;
    startup_string text;
} startup_item;
typedef struct startup_record {
    uint32_t magic;
    uint16_t version, size;
    uint16_t handle_count, argument_count, endowment_count;
    uint16_t directory, view, input, output, diagnostic;
    startup_string cwd;
    startup_item arguments[STARTUP_ARGS];
    startup_item endowments[STARTUP_ENDOWMENTS];
    char text[1536];
} startup_record;

typedef struct startup_frame {
    uint32_t magic;
    uint16_t version, first_slot;
} startup_frame;

// Local storage only. Contents stay alive through app_main. A successful add moves ownership
// of a handle to the packet. startup_send consumes all owned handles on success or failure.
typedef struct startup {
    startup_record record;
    uint64_t handles[STARTUP_HANDLES];
} startup;

void startup_init(startup* packet);
int startup_valid(const startup_record* record, size_t length);
int startup_directory(startup* packet, const char* absolute, uint64_t directory);
int startup_add_string(startup* packet, const char* value);
int startup_add_argument(startup* packet, uint64_t handle);
int startup_endow(startup* packet, const char* name, uint64_t handle);
int startup_attach(startup* packet, uint16_t* slot, uint64_t handle);
uint64_t startup_handle(const startup* packet, uint16_t slot);
uint64_t startup_named(const startup* packet, const char* name);
const char* startup_argument(const startup* packet, size_t position);
void startup_close(startup* packet);
int startup_send(uint64_t channel, startup* packet);
int startup_receive(uint64_t channel, startup* packet);
// Validate the attachments of an already structurally validated record.
int startup_types(const startup* packet);

// Supply this entry point for ordinary applications. Bootstrap services supply main(void).
int app_main(const startup* packet);
#ifdef __cplusplus
}
#endif
