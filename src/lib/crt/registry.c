#include <abi/syscall.h>
#include <sys.h>

static int copy_name(abi_registry_name* out, const char* name) {
    if (!name || !name[0]) { return 0; }
    while (name[out->size] != '\0') {
        if (out->size == ABI_REGISTRY_NAME_MAX) { return 0; }
        out->bytes[out->size] = name[out->size];
        ++out->size;
    }
    return 1;
}

static uint64_t invoke(uint64_t op, const abi_registry_request* request) {
    if (sys_ipc_size() < sizeof(*request)) { return (uint64_t)ABI_ERR_OUT_OF_RANGE; }
    size_t offset = sys_ipc_size() - sizeof(*request);
    sys_copy_out(offset, request, sizeof(*request));
    return sys_registry(op, offset);
}

uint64_t sys_registry_create(uint64_t factory) {
    return invoke(ABI_REGISTRY_CREATE, &(abi_registry_request){.view = factory});
}

uint64_t sys_registry_reserve(uint64_t admin, const char* name) {
    abi_registry_request request = {.view = admin};
    if (!copy_name(&request.name, name)) { return (uint64_t)ABI_ERR_OUT_OF_RANGE; }
    return invoke(ABI_REGISTRY_RESERVE, &request);
}

uint64_t sys_registry_publish_service(uint64_t admin, const char* name, uint64_t endpoint) {
    abi_registry_request request = {.view = admin, .other = endpoint};
    if (!copy_name(&request.name, name)) { return (uint64_t)ABI_ERR_OUT_OF_RANGE; }
    return invoke(ABI_REGISTRY_PUBLISH_SERVICE, &request);
}

uint64_t sys_registry_publish_object(uint64_t admin, const char* name, uint64_t object, uint64_t rights) {
    abi_registry_request request = {.view = admin, .other = object, .rights = rights};
    if (!copy_name(&request.name, name)) { return (uint64_t)ABI_ERR_OUT_OF_RANGE; }
    return invoke(ABI_REGISTRY_PUBLISH_OBJECT, &request);
}

uint64_t sys_registry_new_view(uint64_t source) {
    return invoke(ABI_REGISTRY_NEW_VIEW, &(abi_registry_request){.view = source});
}

uint64_t sys_registry_derive(uint64_t source) {
    return invoke(ABI_REGISTRY_DERIVE, &(abi_registry_request){.view = source});
}

uint64_t sys_registry_alias(uint64_t target, const char* local, uint64_t source, const char* source_name) {
    abi_registry_request request = {.view = target, .other = source};
    if (!copy_name(&request.name, local) || !copy_name(&request.source, source_name)) {
        return (uint64_t)ABI_ERR_OUT_OF_RANGE;
    }
    return invoke(ABI_REGISTRY_ALIAS, &request);
}

uint64_t sys_registry_remove(uint64_t target, const char* local) {
    abi_registry_request request = {.view = target};
    if (!copy_name(&request.name, local)) { return (uint64_t)ABI_ERR_OUT_OF_RANGE; }
    return invoke(ABI_REGISTRY_REMOVE, &request);
}

uint64_t sys_registry_acquire(uint64_t view, const char* local) {
    abi_registry_request request = {.view = view};
    if (!copy_name(&request.name, local)) { return (uint64_t)ABI_ERR_OUT_OF_RANGE; }
    return invoke(ABI_REGISTRY_ACQUIRE, &request);
}

uint64_t sys_registry_name_at(uint64_t view, uint64_t index, char* name, size_t capacity) {
    abi_registry_request request = {.view = view, .other = index};
    uint64_t size                = invoke(ABI_REGISTRY_NAME_AT, &request);
    if (sys_is_error(size)) { return size; }
    if (!name || size >= capacity) { return (uint64_t)ABI_ERR_TRUNCATED; }
    size_t offset = sys_ipc_size() - sizeof(request) + offsetof(abi_registry_request, name.bytes);
    sys_copy_in(name, offset, size);
    name[size] = '\0';
    return size;
}
