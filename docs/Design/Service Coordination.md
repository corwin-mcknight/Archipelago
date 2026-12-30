# Service Coordination

> [!info] Current system and accepted design
> Init currently combines bootstrap, service brokering and launch. The next two sections describe the accepted separation. The sections from [The Coordinator](#the-coordinator) onward document the implementation that ships today.

## Responsibilities

| Owner | Contract |
| --- | --- |
| Kernel | Maintain the task inventory and [Capability Registry](Capability%20Registry.md), handle rights, sender identity, grant provenance, waits and notifications. |
| Init | Supervise foundational services. Start them, monitor task handles and facilitate recovery under userspace policy. |
| Service manager | Discover installed providers at runtime, resolve dependencies and decide when to activate or restart providers. |
| Executor | Open absolute executable paths, resolve requirements and construct the [application environment](Application%20Execution.md). |
| ELF loader | Use private construction authority to map and start tasks from immutable image contents. |

Executable loading leaves ELF parsing, manifests and filesystem paths in userspace. Providers interpret entitlement scopes. Ordinary applications can keep running if the executor exits. A program becomes supervised through explicit authority held by a supervisor. Launch alone creates no permanent parent relationship.

## Configured bootstrap

A system builder supplies init with **ordered phases** containing the initial executables. The configuration selects the bootstrap set for a particular machine. A provider manifest instead describes an executable's services, requirements and preferred activation. Preserve the two [boot inputs](Initrd.md) and the kernel's opaque handoff. The configuration can travel inside the archive. Its encoding and location are packaging choices.

Init reads the initial configuration directly from boot data before file access exists. It can bootstrap the loader with its initial construction authority. Every phase starts its members concurrently and advances only after every member explicitly sends **`READY`** to init. Place prerequisites in earlier phases. Registration or a successful task start alone cannot satisfy readiness. No provider can wait on a later phase to become ready.

Every configured member is required. Failure to start, death during startup or expiry of a readiness timeout stops bootstrap. Report the phase, executable and available cause, unwind partial startup and return control to the kernel diagnostic environment. This does not authorize a second kernel launch of init in that boot. Normal runtime activation and recovery are separate from failed bootstrap.

After bootstrap, the service manager can scan designated locations and direct init to start providers according to the [activation contract](Capability%20Registry.md#providers-and-activation). The system builder can place the manager and file providers in the initial phases without requiring init to solve the full dependency graph.

## The Coordinator

The kernel launches init directly. For each subsequent task the loader returns the parent end of its bootstrap channel to init. The coordinator protocol on this channel is independent of [registry discovery](../Kernel/Capability%20Registry.md) through `SYS_REGISTRY`.

After successful bootstrap, the coordinator serves for the lifetime of the system.
Until task restart and supervision exist, it is a single point of failure; this is accepted, as it is for the kernel itself.
A task observes loss of the opposite mailbox endpoint as `PEER_CLOSED`. The task's own lifetime is independent.

## Spawning

The coordinator sends executable-content VMOs to the ELF loader service. A successful reply returns the new task's handle and the parent end of its bootstrap channel.
The VMO supplies content. The loader's separate TaskFactory capability supplies construction authority. The kernel tracks live tasks independently of init. It has no executable catalog.

The interactive terminal supplies socket pairs. Init passes the shell its [standard streams](Standard%20Streams.md). Today there is no shared console server or general endowment for programs launched by the shell.

Limine supplies two userspace boot inputs: `init.bin` and `initrd.tar`. The kernel loads init, wraps the opaque initrd bytes in a read-only wired VMO, and sends one INITRD message after init's bootstrap handles. Its payload carries the exact byte size. The first handle supplies the content. An interactive launch adds three [[Standard Streams|terminal sockets]]. The kernel does not read archive entries or executable names.

Init validates the complete uncompressed ustar archive, then discovers bootstrap executables at `bootstrap/<service>.elf`. Service names contain at most 31 lowercase letters, digits, or underscores and start with a letter. `init` is reserved. Every regular file in this namespace must follow the convention; the required `bootstrap/elf_loader.elf` starts first, followed by the other bootstrap entries in path order. The current limit is eight bootstrap children in addition to the loader. The bootstrap scan skips ordinary files outside this namespace, including programs under `bin/`. See [[Initrd]] for the archive profile.

Archive structure, bootstrap identities, and every bootstrap ELF are validated before any service starts. A bootstrap failure stops any services already started and exits init. Init copies each selected executable into a temporary VMO, removes its write authority, and hands it to the loader. After extracting the bootstrap programs it unmaps the archive and hands the original read-only VMO and exact byte length to the designated initrd filesystem provider. Init endows both providers and the [[File Service|namespace daemon]] with their channels, then waits for provider readiness and daemon registration before completing bootstrap. IMAGE messages remain available for explicit executable delivery after bootstrap; they are not boot modules.

### Starting the userspace shell

Once both providers report readiness and the namespace daemon registers, init opens `bin/shell.elf` relative to its retained `/boot` capability. It requests byte-read access with no descendant rights, obtains a read-only SNAPSHOT and closes the file channel. Init passes the exact length and the provider’s VMO to the ELF loader. The coordinator has nine ordinary child slots, leaving room for the shell even after eight bootstrap children. A missing or invalid shell produces a diagnostic and leaves the coordinator serving other applications.

Init sends the shell a **STDIO** message before serving requests. With terminal sockets attached, init skips the selftest and writer fixtures so the user starts with an empty RAM filesystem. The shell connects to the public `files` service and accepts `help`, `ls`, `cat`, `write`, `append` and `exit`. Closing the terminal ends the shell and leaves init running. Launching arbitrary programs from the prompt is still unsupported.

With no attached terminal, init sends an empty STDIO message. The shell reads commands from `/boot/etc/shell.rc`, uses the debug output syscall and exits at end of file.

### Launching a file snapshot

A child may send **LAUNCH** on its bootstrap channel under the current open policy. It transfers one VMO with exactly the Read right and an `abi_image_payload` giving the exact byte count from VMO offset zero. The request has status zero, a nonzero transaction ID and no trailing name. Init checks the size against the loader limit, takes a private copy to isolate the loader from writable aliases, and supplies the fixed task label `user-program`. The label cannot match a bootstrap service name. It carries no authority or proof of file provenance. The caller receives no task or factory handle.

The header-only reply echoes the opcode and transaction ID. Zero means the loader started the child and init bound its mailbox. It does not indicate program completion. Invalid requests, invalid images, exhausted child slots and construction failures return `ABI_ERR_INVALID_OPERATION`. Init releases incoming handles even on failure. As with other coordinator replies, a full or closed mailbox can lose the reply. A timeout leaves the launch outcome unknown, so the caller should avoid automatic retries.

### Executable loading
The kernel loads only init, once, from a fixed-layout non-ELF boot image. Init finds the ELF loader in the initrd and bootstraps it using `lib/elf`, then transfers its TaskFactory capability to the service.

For each subsequent image, init sends the loader an image VMO, its exact byte size, and its name. The loader starts a worker thread that parses ELF, prepares private mappings in a dormant container, and starts the child through the construction syscalls. The reply returns the task handle and parent bootstrap endpoint to init. The child therefore reaches the coordinator through its original bootstrap endpoint, even though a loader worker performed construction.

The loader is available before other bootstrap images or subsequent IMAGE messages are processed. Applications receive no construction authority. Routine loading errors return failure; an unexpected worker fault ends the loader service so its task-owned temporary resources are reclaimed. Restart remains part of future supervision policy. See [[Executable Loading]].

## Message Envelope
Every message on a coordinator channel -- and by convention, on any service channel -- begins with one fixed envelope, defined in the ABI headers alongside the syscall interface: an opcode, a status, and a transaction id, followed by a per-opcode packed struct.
Structs are native-endian and packed; same-machine IPC on a single architecture needs no serialization.
Evolution is append-only: opcodes are never reused or renumbered, and a protocol grows by adding opcodes rather than versioning.
Opcode spaces are per-protocol -- the coordinator protocol owns its own numbers, and a service's protocol owns its own.

The transaction id is what makes one channel carry many conversations.
A reply carries the request's txid, so replies can arrive arbitrarily late and interleave with unsolicited messages without ambiguity.
The [[IPC Primitives#Messages|message header region]] of the full design maps onto this envelope when type registration arrives; until then the envelope is a convention between peers.
The kernel leaves envelopes in transit opaque. It originates INITRD as init's parent and CONNECTION on dedicated registry publication channels.

## Names and Connections
The coordinator handles two requests for service discovery, REGISTER and CONNECT.

**Register** claims a name -- a flat lowercase string, no hierarchy.
No handle accompanies it; a name is a claim, not an endpoint.
Init associates the registration with a mailbox and removes its names on `PEER_CLOSED`. Channel closure and task termination are distinct observations.

**Connect** asks for a name.
The coordinator mints a fresh channel pair, replies to the client with one end, and sends the registrant a new-connection message carrying the other end.
Every client gets a private channel: per-client hangup, per-client flow control, and -- later -- per-client rights, since the coordinator can restrict either end before handing it over.
A server's event loop learns of new clients as messages on the mailbox it already watches, and binds each arriving channel to its [[IPC Primitives#Ports|port]].

A connect for a name nobody has registered parks until the name appears; the txid makes the late reply unambiguous.
Boot ordering therefore does not matter -- a client may connect before its server has started.
A name that never appears parks the request forever, which is acceptable while clients wait with bounded timeouts; a negative-reply policy can be added as an opcode later.

## Policy
Today any task with the coordinator channel may claim a free name or ask to connect. The coordinator logs requests. It knows which child received a mailbox initially, but channel endpoints can move. That association cannot authenticate the current sender of a message.

Under the accepted design, [per-message authority](Entitlements.md#requests-and-delegated-resources) follows the sender and all ordinary discovery goes through authorized views. The current open `REGISTER`, `CONNECT` and image-based `LAUNCH` requests cannot remain an unrestricted alternate route for applications. Boot-only delivery, init's kernel-facing `IMAGE` path and the loader's private construction protocol have different callers and authority. Preserve the [bootstrap channel constraints](Accepted%20Constraints.md).

## Relationship to the Type System
[[Server Lifecycle]] describes servers that register *object types* with the kernel; that machinery is unimplemented and unchanged by this design.
Service publication routes connections. Object type registration describes how the kernel dispatches operations on an object. One server may do both. A protocol version in a service name is independent of a type ID and of the message envelope's opcode space.

See [Task Model](Task%20Model.md), [IPC Primitives](IPC%20Primitives.md), [Executable Loading](Executable%20Loading.md) and [Application Execution](Application%20Execution.md) for the related contracts.
