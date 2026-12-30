# Capability registry

The [registry syscall](../../src/sys/kernel/includes/abi/syscall.h) resolves exact names through an explicit **RegistryView** handle. Each view exposes only its local mappings. The kernel neither searches hidden canonical names nor interprets dots, slashes, case, versions or prefixes. The registry and the [task inventory](Tasks.md) are separate. A lookup conveys the returned handle's rights. The service still decides which operations to accept.

## Authority and view lifetime

Boot init can call `sys_registry_create(factory)` once with its WRITE-capable TaskFactory **before transferring the factory to the loader**. During bootstrap the kernel binds this one creation grant to init's task identity on that factory. Duplicating or transferring the factory cannot give another task a second registry. An allocation failure leaves the grant available for retry.

The returned administrative view contains the unique canonical registrations. Only WRITE on this view permits reservation and publication. A canonical entry cannot be removed, renamed or replaced with a different kind of capability. A derived view never inherits publication authority.

| Operation | Required view rights | Effect |
| --- | --- | --- |
| `sys_registry_acquire(view, local)` | READ | Return a kernel handle or a fresh client channel. |
| `sys_registry_name_at(view, index, out, capacity)` | READ | Enumerate a local name by zero-based index. |
| `sys_registry_new_view(source)` | READ and DUPLICATE | Create an empty view. |
| `sys_registry_derive(source)` | READ and DUPLICATE | Copy all current local mappings into a new view. |
| `sys_registry_alias(target, local, source, name)` | WRITE on target, READ and DUPLICATE on source | Add one exact mapping accessible through the source. |
| `sys_registry_remove(target, local)` | WRITE | Remove one local mapping. |

Both creation operations on a source view preserve the source handle's rights. To give an application one service, create an empty view, add an alias and transfer a READ-only duplicate through an ordinary channel. A manager retaining WRITE can edit the shared view. Only future lookups see edits. A **derived snapshot** keeps its mappings across source edits and resolves each against the live registration. Enumeration returns only local names, ends with `ABI_ERR_NOT_FOUND` and can change order after edits.

[RegistryView](../../src/sys/kernel/obj/registry_view.cpp) owns a reference to each selected registration. Views share a registry lock for edits and snapshots. A lookup pins the selected object or publication endpoint before releasing the lock. Dropping the last mapping releases the registration. Already acquired handles have independent lifetimes.

## Publication and failure

`sys_registry_publish_object(admin, name, handle, rights)` requires DUPLICATE on the source handle and an exact subset of its rights. The publisher retains the source handle. Every acquisition installs a separate handle to the same object with the published rights. Views, tasks and threads are excluded because they can retain the registry through a handle table.

For a service, create a dedicated channel pair. `sys_registry_publish_service(admin, name, endpoint)` requires WRITE and TRANSFER on the supplied end, a live peer and two empty queues. Success moves the supplied end into the registry and makes the other end receive-only. Failure leaves the handle with the caller. A provider can be declared dormant first with `sys_registry_reserve(admin, name)`. A collision with a live or incompatible registration returns `ABI_ERR_ALREADY_REGISTERED`.

Acquisition queues a [CONNECTION envelope](../../src/sys/kernel/includes/abi/message.h) with zero status and transaction ID, the **canonical name** without a terminator, and one fresh server endpoint. The caller receives the matching client endpoint. An absent or hidden name returns `ABI_ERR_NOT_FOUND`. A reserved name without a live provider returns `ABI_ERR_UNAVAILABLE`. A full publication queue returns `ABI_ERR_CAPACITY_EXHAUSTED` and releases both new endpoints. No lookup parks for activation.

Closing the provider endpoint drops any unaccepted offers. The corresponding clients observe peer closure. While an offer is queued, sending the provider endpoint through that connection would create an ownership cycle. The channel rejects this transfer and closes its escrow. Accepted channels remain independent until their own peers close. The name stays reserved, so only an administrative publisher can supply a replacement. A **new acquisition** through an existing alias reaches the replacement. The kernel never reconnects old endpoints or replays messages. Ordinary bootstrap channels retain their [parent closure semantics](../Design/Accepted%20Constraints.md).

## ABI and validation

`ABI_SYS_REGISTRY` is syscall 31. It takes an operation and an IPC-buffer offset to a 280-byte `abi_registry_request`. Names contain 1 to 127 opaque bytes with explicit lengths. The [CRT helpers](../../src/lib/crt/include/sys.h) take NUL-terminated names, reject oversized input and use the final 280 bytes of the IPC buffer as scratch. The raw `sys_registry` entry accepts an explicit descriptor offset. Check returned words with `sys_is_error` before treating them as handles.

Run `make host-test` for [authority, sharing, replacement and escrow tests](../../src/sys/kernel/tests/registry_view_test.cpp). Run `make test ARCH=x86_64 TEST=registry_user_acquires_object_and_service` and repeat with `ARCH=riscv64`. The [guest fixture](../../src/sys/kernel/tests/freestanding/registry_test.cpp) receives the fourth bootstrap handle, creates an administrative view in user mode, then sends READ-only views to separate user tasks to exercise kernel and service acquisition through each architecture's syscall entry.
