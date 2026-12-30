# File Service

The **`files` namespace daemon** owns the fixed mountpoints. It binds the writable RAM provider (`ramfs`) at `/` and the immutable initrd provider (`initrd_fs`) at `/boot`. Each provider owns its fnodes and serves their channels directly. A RAM fnode can hold bytes and named children. Its contents survive closing every client handle and live for the lifetime of that RAM instance.

**Bootstrap.** Init starts the three processes as siblings. Only `initrd_fs` receives the original read-only archive VMO and its exact length after executable extraction. It validates and indexes the archive before signaling readiness. For each provider, init creates two independent root connections, keeps one client end, and passes the other to `files`. The daemon registers the public service name once both roots are installed. Init sends all endowments before it waits on the designated child mailboxes for provider readiness and daemon registration. See [[Initrd]] for the archive profile.

**Routing.** A public root connection terminates at `files`. A lookup of `boot` returns a new channel to the archive root with the requested rights. A lookup of `boot/hello.txt` passes the suffix to the archive provider. Other root names go to RAM. In either case the daemon transfers the resulting fnode handle to the client. Reads, writes and relative opens through that handle go directly to the provider. Byte operations on the public root go to the RAM root. Each forwarded request carries its own reply channel. The daemon watches that channel on its port while it serves other clients. A lost reply closes the affected public connection. Later requests can still use the mount, and a failed mutation is never replayed.

**Mountpoint ownership.** Only the daemon supplies the root entry `boot`. It rejects exclusive creation of that name and merges the entry into each live root listing in byte order. When paging, it requests a RAM page with room for the mount entry and carries its insertion state in the opaque continuation. The name `Boot` remains available in RAM.

## Names and authority

A brokered connection grants a full-access root handle under the coordinator’s open discovery policy. Clients resolve user-facing absolute paths relative to this handle. Each lookup accepts a relative path of up to 255 bytes. Clients can continue from a child handle to reach deeper nodes. Paths use printable ASCII, with nonempty components and no backslash, `.`, or `..`. Create takes one component. Names are case-sensitive and exclusive within their parent. Creating `hello` twice returns `ALREADY_EXISTS` on the second attempt. Creating `Hello` adds a distinct sibling.

Each handle carries two masks. Its **rights** govern operations on this node. Its **descendant ceiling** limits both masks a caller can request when opening or creating a child. Lookup through several components also requires Lookup in the ceiling for intermediate steps. Two handles to the same node can have different rights.

| Right or mode | Permitted operation |
| --- | --- |
| Read-only | Read bytes by offset. |
| Write-only append | Add bytes at the current end. The server chooses the position when processing each request. |
| Read-write | Read, overwrite or extend from a specified offset, or append. |
| List | Page through child names. |
| Lookup | Open an existing child by name. |
| Create | Add a new child and receive its first handle with the requested rights and ceiling. |

List, Lookup, and Create are independent. A handle can have any combination of these, including with no byte access. For example, Create alone on a parent with an append-only ceiling lets a client create a child and append through its first handle. A separate reader with Lookup and a read-only ceiling can open that child and read it. Exceeding the ceiling returns `ACCESS_DENIED`. A create denied by the ceiling leaves the requested name available for a retry.

## Protocol

Messages are at most 2048 bytes including the existing 16-byte `abi_message_header`. Fields are native endian and packed. Requests carry status zero and a nonzero transaction ID. Replies echo the opcode and transaction ID. Stable opcode, status, and kind constants live in `<fileservice/protocol.h>`. Requests carry zero handles. An operation error is a header-only reply with nonzero status.

| Operation | Request payload | Successful reply payload |
| --- | --- | --- |
| `OPEN` | `u32` flags, then relative path bytes | Empty payload, one file or directory channel |
| `OPEN_RIGHTS` | `u32` rights, `u32` descendant ceiling, then relative path bytes | Empty payload, one node channel |
| `CREATE` | Same masks, then one child name | Empty payload, one new node channel |
| `WRITE` | `u64` offset followed by raw bytes | Empty payload after the entire write succeeds |
| `STAT` | Empty | `u64` byte size, `u32` kind, `u32` reserved zero |
| `READ` | `u64` offset, `u32` maximum bytes | Raw bytes, capped by the message budget and remaining file length. At or beyond EOF, or for a zero-length request, the payload is empty |
| `SNAPSHOT` | Empty | `u64` exact byte count and one independent read-only VMO |
| `READ_DIR` | `u64` cursor | `u64` next cursor, `u32` end flag, then complete entries of `u16` name length, `u8` kind, and name bytes |

The original `OPEN` with zero flags requests read access, plus List and Lookup when the parent ceiling permits them. `WRITE_ACCESS` additionally requests read-write access. The resulting ceiling equals the granted rights. Clients use `OPEN_RIGHTS` to request independent masks. Unsupported byte-mode combinations, unknown rights bits, flags and operations return `UNSUPPORTED`. Every handle supports `STAT`. Writable nodes report the compatibility kind `DIRECTORY` when they have children and `FILE` when empty of children. Both kinds support byte and child operations subject to the handle rights. The initrd subtree retains its archive kinds and read-only behavior, including `WRONG_KIND` for a byte read on an archive directory and `READ_ONLY` for a write or create.

`WRITE` carries up to 2024 bytes. The reserved offset `APPEND_OFFSET` selects append. An append-only handle rejects a positional write. Positional writes preserve bytes outside their range, can extend at EOF, and reject a gap with `INVALID_OFFSET`. An acknowledged write is visible to a subsequent read through another handle. The node table and writable bytes grow on demand. If allocation fails, the service returns `RESOURCE_EXHAUSTED`. Existing names, handles, and bytes remain usable.

A `READ_DIR` cursor of zero starts a listing. Entries sort by filename bytes. Each nonfinal page returns an opaque cursor identifying the next child. A cursor from another provider instance or outside the relevant parent returns `INVALID_CURSOR`. The final page has end flag one and cursor zero. A listing of a mutable node is live across pages. Children inserted before a saved continuation are skipped on resume, and a fresh listing includes them.

## Snapshots and executable delivery

**SNAPSHOT** requires the same byte-read authority as READ. It returns `ACCESS_DENIED` without that right and `WRONG_KIND` for archive directories. RAM nodes can have both bytes and children, including the public root. The provider copies the bytes as it processes the request, starting at VMO offset zero. It unmaps the writable view and restricts the handle to `ABI_RIGHT_READ` before queuing the reply. The final page has zero padding. Empty files return one zeroed page with logical length zero. Failure to create, map or restrict the snapshot returns `RESOURCE_EXHAUSTED` without a handle.

The recipient owns the VMO independently of the original file. Later writes and endpoint closure leave its bytes unchanged. The [executor](Service%20Coordination.md#running-a-foreground-program) opens an absolute path and uses the same snapshot for manifest resolution and loading. The [bootstrap self-test](Service%20Coordination.md#bootstrap-snapshot-launch) still passes an image and exact byte count directly to init. File providers do not parse ELF or confer execution authority.

## Scoped file acquisition

**Accepted design.** Acquiring a connection or using a working directory must not restore unrestricted access to the public root. A manifest can bind `cat`'s read scope to its file arguments. For `cat /boot/hello.txt` the service must allow that read and deny opening a different file, even when the caller can read both. Check the resolved resource. A prefix match, an informational working path or a different spelling cannot establish authorization.

Apply the same limits to legacy and explicit opens, root operations, snapshots and traversal through directory handles. Enforce both the rights on the returned node and the ceiling on what can be requested below it. A permitted read of one file need not authorize listing siblings, reading directory bytes or opening another child. The working directory supplied for this launch must not independently endow a broader read capability.

The namespace daemon sees the [actual sender](Entitlements.md#requests-and-delegated-resources). A provider sees the daemon on a forwarded request and may subsequently see a client directly. Preserve the checked scope when crossing the mount, stripping `boot/` or issuing a child endpoint. Forwarding with the daemon's mount authority cannot expand the client's request.

Deliberately passing an already authorized file handle can convey access to that specific object. This is distinct from authorizing fresh path lookup. The file protocol defines which operations also check live entitlements. A claim about all data accessible to an application must account for separately endowed handles.

## Ordering and lifetime

Requests and replies are FIFO within each endpoint. Clients may pipeline requests and match results by transaction ID. An accepted channel send only enqueues a message. The server runs one request at a time per endpoint and retains at most one pending reply there. When the reply queue fills, it waits for that endpoint's writable signal and continues serving other endpoints. If an attempted send fails despite writability, the endpoint closes and any remaining resources are released. A failed handle transfer is never replayed.

Each of the three processes has a 64-slot endpoint table. A provider uses one slot for the root retained by init and a separate port binding for the mount channel. It returns `RESOURCE_EXHAUSTED` when it cannot allocate an opened fnode endpoint. At capacity the daemon closes newly brokered public root connections. Closing an endpoint abandons its outstanding requests and pending reply. A previously received child capability remains independent. A client that keeps an endpoint open after a timeout still drains late replies and closes any unused handles. Bad framing or unexpected handles close the affected endpoint. Ordinary operation errors preserve it.

The two-client demo runs in the guest with `make test-verbose ARCH=x86_64 TEST=coordinator_boot` or `ARCH=riscv64`. The writer checks that `hello` is absent in the fresh service, creates it, appends `Hello, world!\n`, closes its handles, and signals the reader through the coordinator. The reader opens `hello` from its own root and verifies all 14 bytes. The reader keeps a snapshot across an overwrite and file closure, checks that writable mapping fails, then verifies that init rejects a text file and launches `/boot/bin/probe`. The probe connects back to the reader to demonstrate execution.
