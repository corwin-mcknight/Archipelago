# Task entitlements

Each task has one **EntitlementSet**. It holds immutable launch limits and mutable uses of grants. A task starts with no declared entitlements unless its loader binds a profile during construction. Service discovery, task identity, transferred grant handles and the right to use a channel confer no implicit grants.

The [design](../Design/Entitlements.md) specifies policy. The [public records](../../src/sys/kernel/includes/abi/entitlement.h) and [CRT wrappers](../../src/lib/crt/include/sys.h) implement a bounded mechanism. Applications and services use these byte records and handles. Kernel classes, object type numbers, grant storage and service-specific interpretations of scope bytes are internal details.

## Authority and construction

Boot init can call `sys_grant_admin_create(factory)` while it holds its boot TaskFactory with WRITE. A loader that receives the factory can build tasks but cannot mint an admin. Init can use `sys_handle_duplicate(admin, ABI_RIGHT_READ)` to give the executor ordinary launch authority.

| Object | Rights used by this interface |
| --- | --- |
| GrantAdmin | READ derives an ordinary set from a sealed source. WRITE creates independent profiles and root grants. |
| EntitlementSet | READ inspects and watches. WRITE declares before binding and manages local use. TRANSFER binds the set once with a TaskFactory. |
| Grant | READ inspects, WRITE allows installation into an administered set, READ and WRITE together derive a child grant, SIGNAL revokes this grant and all descendants. |

Each full handle also carries DUPLICATE. Restriction and duplication affect that entry only. Moving an entry over a channel preserves its rights. A grant or set identifier in a record cannot substitute for a handle.

For an ordinary launch, call `sys_entitlement_create(admin, source)` with the authenticated sender's read-only set. This retains the live source branches, including all inherited restrictions and references to the original grants. Relinquishing the sender's use later leaves this lineage intact. Revoking a source invalidates the lineage. A replacement grant to the sender cannot revive it. Only a WRITE-capable admin can specify `ABI_ENTITLEMENT_INDEPENDENT`, which omits the inherited limits. Userspace must check separate independent-launch policy before choosing this option.

Stage an `abi_entitlement_rule` in the IPC buffer with `sys_copy_out` and call `sys_entitlement_declare(set, offset, activate)` for each ceiling alternative. With `activate = 1`, the declaration also grants initial use within that alternative. An ordinary declaration requiring use fails when the sender has no live source of that name. With `activate = 0`, the ceiling alone permits no use. An ordinary ceiling without a matching source can never grant access. **A successful declaration does not establish a resource match.** The executor must verify required scopes using the service's rules before launching.

Pass the loader a duplicate narrowed to TRANSFER. After CREATE and before START, the loading thread calls `sys_task_build_set(factory, set)`. Binding seals the declarations permanently and the dormant construction retains a reference. A second bind, including through another duplicate, fails. ABORT and worker teardown release the construction's reference. No grant or administration handle is installed in the child's handle table. The task may obtain its own read-only set handle with `sys_entitlement_self()`.

## Authenticated channel requests

Services that need sender authority call `sys_channel_recv_context(channel, offset, capacity, handles_offset, handle_capacity, context_offset)`. The last argument selects a separate `abi_sender_context` in the receiving thread's IPC buffer. The three nonempty windows must be disjoint across their full capacities. Offset zero is valid. On success the return value still packs the delivered handle count above the byte count. The context consumes none of the four handle slots.

The kernel stamps each send with the calling task's **boot-unique object ID** and pins its **live entitlement set**. Kernel bootstrap messages identify the kernel task, whose empty set gives no implicit privilege. The queue retains no reference to a sender task or its handle table through this attribution. Previously queued messages keep their original sender across endpoint transfers and task exit. Each forward identifies the forwarding task. Bytes and transported handles, even a real set from an earlier receive, cannot change the authenticated sender.

Read `task_id` and `entitlements` only after success. Use `sys_entitlement_get(sender.entitlements, index, info_offset)` to evaluate the current branches, or pass the handle to `sys_entitlement_create` for an ordinary launch. A grant revoked while the request waited is already invalid. A stored context also observes later changes. The ID is for attribution alone. Services must never infer authorization from an ID, the endpoint's history or missing context. Call `sys_handle_close(sender.entitlements)` after use, including for an empty set. The legacy `sys_channel_recv` discards this metadata and installs no extra handle.

Invalid output windows fail before dequeue. Truncation or failure to install the sender handle consumes the message, releases its sender reference and closes any escrow, leaving no delivered handles. Ignore all output windows on error. After successful context installation, the existing cargo rules still apply. Only installed handles count as delivered. Check the exact expected count and close all delivered handles on a malformed request. An unread message releases both context and escrow when its receiving endpoint closes, even if the sending endpoint survives.

## Live branches

`sys_entitlement_get(handle, index, offset)` writes one `abi_entitlement_info` and returns 1 for a live branch. Start at index 0. Return 0 ends enumeration. A negative result is an error. In either case discard any previous output at that offset. An explicit grant handle has at most one branch. The 1904-byte record fits in the second half of a one-page IPC buffer.

A service compares the exact name and evaluates **every scope on one branch** for the same operation. A match on any complete live branch suffices. No clauses means unrestricted within that branch. A zero-byte clause matches nothing. Missing names, no live grants, failed inspection, malformed scopes and unrecognized restrictions never justify access. A service that stores the result of an earlier inspection must recheck current state before exercising authority.

Names have up to 128 bytes. Each rule supplies up to four conjunctive opaque clauses of up to 256 bytes each. An effective branch holds up to six clauses and eight provenance records. Each source record identifies its issuer, grant, kind and number of consecutive clauses. The set supports up to 64 ceiling alternatives and 64 active branches after intersection. Construction or installation exceeding any bound fails without publishing a partial result. Supplying several declarations for one name creates a **union**. Put independent restrictions on the same alternative to require all of them.

For an individually revocable source, declare a ceiling with activation off, call `sys_grant_create(admin, rule_offset)` and install it with `sys_entitlement_add(set, grant)`. Use `sys_grant_derive(grant, rule_offset)` to delegate a further restriction of the same name. Installation intersects a grant with every eligible launch alternative. It never edits a ceiling. Grant validity depends on its sources, independently of the issuing task's lifetime.

`sys_entitlement_remove(set, grant_id)` drops local use of that leaf, including all its matching ceiling alternatives. A task can relinquish its own use through its read-only self handle. Other tasks need WRITE on the set. `sys_grant_revoke(grant)` permanently invalidates the grant and all descendants. Use a fresh grant to restore authority within a surviving ceiling. Local removal and closing a handle never revoke a descendant.

## Change packets

For ongoing operations, retain the read-only set handle and subscribe **before** evaluating the initial request with `sys_entitlement_watch(set, port, key)`. A WRITE-capable port receives `ABI_ENTITLEMENT_SIGNAL_CHANGED` under that key when use changes or a source is revoked. Use a distinct key for each subscription. At completion call `sys_port_unbind(port, key)` and close the set handle.

Each binding reserves a single pending packet. Multiple changes coalesce independently for each subscriber. Dequeue the packet, re-evaluate the operation from index zero and act on current authority. A concurrent change queues another packet, even if another subscriber has yet to consume its first one. Enumeration gives a consistent branch per call and indices can change between calls. The owning service is responsible for cutting off ongoing operations. A packet is neither an acknowledgement of cutoff nor a history of mutations.

One kernel mutex serializes grant mutations, inheritance, single-branch inspection and change publication. Revocation scans watched memberships for affected lineages and allocates no packets. Sets retain source grants without retaining ancestor tasks, handle tables or channels. Dropping the last set reference unlinks its membership even if a port still owns a binding to the separate notification event.
