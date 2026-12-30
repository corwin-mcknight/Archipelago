#pragma once

#include <stdint.h>

// Bounded, length-delimited bytes. The owner of the entitlement interprets scopes.
// A rule with no clauses is unrestricted. A zero-length clause matches nothing.
// Each declaration is one alternative. All clauses on a single live branch must match.
#define ABI_ENTITLEMENT_NAME_BYTES 128u
#define ABI_ENTITLEMENT_SCOPE_BYTES 256u
#define ABI_ENTITLEMENT_RULE_SCOPES 4u
#define ABI_ENTITLEMENT_MAX_SCOPES 6u
#define ABI_ENTITLEMENT_MAX_SOURCES 8u
#define ABI_ENTITLEMENT_MAX_BRANCHES 64u
// Outside the handle range and distinct from invalid-handle and syscall error sentinels.
#define ABI_ENTITLEMENT_INDEPENDENT (1ull << 63)
#define ABI_ENTITLEMENT_SIGNAL_CHANGED 1ull

typedef struct abi_entitlement_scope {
    uint32_t size;
    char bytes[ABI_ENTITLEMENT_SCOPE_BYTES];
} abi_entitlement_scope;

typedef struct abi_entitlement_rule {
    uint32_t name_size;
    char name[ABI_ENTITLEMENT_NAME_BYTES];
    uint32_t scope_count;
    abi_entitlement_scope scopes[ABI_ENTITLEMENT_RULE_SCOPES];
} abi_entitlement_rule;

// Source records partition scopes in order. Identities are never handles.
#define ABI_ENTITLEMENT_CEILING 1u
#define ABI_ENTITLEMENT_GRANT 2u
#define ABI_ENTITLEMENT_DERIVED 3u
typedef struct abi_entitlement_source {
    uint64_t grant_id;
    uint64_t issuer_id;
    uint32_t kind;
    uint32_t scope_count;
} abi_entitlement_source;

typedef struct abi_entitlement_info {
    uint32_t name_size;
    char name[ABI_ENTITLEMENT_NAME_BYTES];
    uint32_t scope_count;
    abi_entitlement_scope scopes[ABI_ENTITLEMENT_MAX_SCOPES];
    uint64_t grant_id;
    uint32_t source_count;
    uint32_t reserved;
    abi_entitlement_source sources[ABI_ENTITLEMENT_MAX_SOURCES];
} abi_entitlement_info;

// CHANNEL_RECV_CONTEXT publishes this separately from untrusted bytes and cargo.
// task_id is a boot-unique object identity. Close the READ-only set handle after use.
typedef struct abi_sender_context {
    uint64_t task_id;
    uint64_t entitlements;
} abi_sender_context;

// ABI_SYS_ENTITLEMENT takes an operation and up to three operands. All offsets refer
// to the current thread's IPC buffer. Unless stated otherwise, success returns zero.
#define ABI_ENTITLEMENT_ADMIN_CREATE 0ull  // boot coordinator's TaskFactory (WRITE) -> admin
#define ABI_ENTITLEMENT_CREATE 1ull        // admin, sender set or ABI_ENTITLEMENT_INDEPENDENT -> unsealed set
#define ABI_ENTITLEMENT_DECLARE 2ull       // set, rule offset, activate (0/1)
#define ABI_ENTITLEMENT_GET 3ull           // set or grant, live index, info offset -> 1 if present, 0 at end
#define ABI_ENTITLEMENT_SELF 4ull          // -> read-only set for the calling task
#define ABI_ENTITLEMENT_ADD 5ull           // set, grant
#define ABI_ENTITLEMENT_REMOVE 6ull        // set, grant_id (local use only)
#define ABI_ENTITLEMENT_WATCH 7ull         // set, port, key (unbind with PORT_UNBIND)
#define ABI_GRANT_CREATE 8ull              // admin, rule offset -> root grant
#define ABI_GRANT_DERIVE 9ull              // source grant, rule offset -> derived grant
#define ABI_GRANT_REVOKE 10ull             // grant (SIGNAL)
