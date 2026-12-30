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

A system builder supplies **ordered phases** in [`etc/bootstrap.conf`](../../src/sys/init/bootstrap.conf) inside the initrd. The kernel still hands over two [boot inputs](Initrd.md). The configuration selects a machine's initial services. Each executable's manifest describes what that provider offers and needs.

Each `phase` line lists one or more unique bootstrap basenames. Blank lines and `#` comments are allowed. The first line of commands must be `phase elf_loader` alone. Place both `ramfs` and `initrd_fs` before `files`. An optional final `batch` line names clients to start after all phases on a detached boot. These clients never participate in readiness. The file fits in 4096 bytes and selects at most 16 entries beyond the loader, including batch clients.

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

The interactive terminal supplies socket pairs. Init passes the shell its [standard streams](Standard%20Streams.md). The shell shares directional socket copies with foreground applications.

Limine supplies two userspace boot inputs: `init.bin` and `initrd.tar`. The kernel loads init, wraps the opaque initrd bytes in a read-only wired VMO, and sends one INITRD message after init's bootstrap handles. Its payload carries the exact byte size. The first handle supplies the content. An interactive launch adds three [[Standard Streams|terminal streams]] and a second message carrying the terminal control socket. The kernel does not read archive entries or executable names.

Init validates the complete uncompressed archive, bootstrap names, configuration and selected ELF images before launch. See [Initrd](Initrd.md) for packaging rules. Init copies each selected image into a temporary VMO, removes write authority and hands it to the loader. Init moves the original read-only archive handle and exact length to `initrd_fs`, retaining a mapping through bootstrap. It supplies two independent channels to each file provider and transfers one client for each to the namespace daemon.

Readiness uses each child's private channel. The loader and ordinary servers send a header-only `READY` with zero status and transaction ID. File providers acknowledge the root handoff with `PROVIDER_READY` and its transaction ID. The deadline for each receive is five seconds. Before starting the next phase, init checks that all earlier tasks and their channels are still live. It identifies a failing member and stops the children on failure. A malformed configuration reports the offending line.

### Starting the userspace shell

The default configuration starts **executor** in its own phase after `files`. Once startup completes, init gives executor a fresh connection to the namespace daemon and the absolute path `/boot/bin/shell.elf` in a private **PREPARE** request. Init retains responsibility for starting the shell. Only the private ELF loader holds the task factory.

Executor opens the path with byte-read access and no descendant rights. It asks for one read-only **SNAPSHOT**, maps the rounded extent and checks the ELF and optional manifest against the exact logical length. It returns that same VMO and length to init, which forwards them to the loader. The path is never reopened. Missing files, denied access, invalid paths, invalid executables and malformed manifests have distinct reply statuses. Failure leaves init serving other requests. A configuration without executor cannot launch the shell.

Init creates the registry and GrantAdmin before handing off the factory. It gives the configured shell a **native startup record** with a directory connection for `/` and a read-only RegistryView containing `files` and `run`. The loader binds the shell’s initial `com.archipelago.task.run` profile during construction.

The launcher restricts its task handle to Read, Write and Wait. If delivery fails, it stops the new task. On success init closes its copy of the task handle and the shell continues independently. The CRT closes the startup channel before calling `app_main`, so init does not track this channel as a service mailbox.

With terminal sockets attached, init passes all three streams and the [interrupt control socket](Standard%20Streams.md#foreground-execution) to the shell and skips the selftest and writer fixtures. The shell handles `help`, `cd`, `ls`, `cat`, `write`, `append` and `exit` itself. Closing the terminal ends the shell and leaves init running. A bare program name selects a file in `/boot/bin`. A command containing a slash skips search and resolves against the working directory unless it is absolute. For example, after `cd /boot/bin`, the commands `pwd`, `./pwd` and `/boot/bin/pwd` all run the same packaged program.

**The shell owns the working directory.** It starts at `/`. Bare `cd` returns there. File commands accept relative and absolute paths. The shell folds repeated separators, `.` and `..` before issuing a request, with parent navigation bounded at the root. Before changing directories, it verifies the candidate can list children. An empty RAM node can still have children, while an archive file rejects listing. If the operation fails the previous directory stays current. The shell keeps its original namespace connection and opens a fresh connection for the current directory on each launch. The path in the startup record is informational.

With no terminal, init supplies `/boot/etc/shell.rc` as the first string argument and omits the streams. The shell reads that script through its directory connection, uses debug output and exits at end of file.

### Running a foreground program

Init publishes **com.archipelago.executable.run** for executor. The provider receives the offer channel, a service view and a Read-only GrantAdmin. Init also publishes **com.archipelago.files.v1**. It forwards each offered file endpoint to the existing namespace daemon. After that handoff the client talks directly to the daemon.

The shell acquires a fresh connection through its local `run` alias. [RUN](../../src/lib/elf/include/elf/run.h) carries a message envelope, the used bytes of a native startup record and an absolute path of up to 256 bytes without a trailing NUL. The record names a directory, its informational path, string arguments and optional stream copies. The executor supplies the view. An incoming view, capability argument or named endowment is invalid in this version. The executor watches up to 16 waiting connections on a port and consumes one request per connection.

The executor reads the sender's entitlement set from the kernel receive context. An ordinary caller needs an active unscoped `com.archipelago.task.run` branch. The executor derives an ordinary profile from that caller. It opens the executable once, checks the ELF and manifest on its read-only snapshot, resolves requested aliases into a fresh view and narrows the view to Read. A declared required run entitlement can be inherited. Unsupported required entitlements fail launch and unavailable optional declarations are omitted. This interface cannot request an independent profile.

**File access remains limited.** Until the file service enforces application scopes, the executor omits optional file service bindings, declines required ones and removes Write and Transfer from the supplied directory channel. An application can report its working directory without issuing file requests on it. The shell's own file commands still use its separate directory connection.

The executor sends the same snapshot and a Transfer-only profile over its private channel to init. The loader binds the profile before starting the task. Init returns its parent endpoint and a task handle with Read, Write and Wait. The executor sends the complete startup record before replying to the caller. Failed startup delivery stops the child. After successful delivery the program can outlive both caller and executor. The shell waits for termination and reports nonzero exits, faults or interruption before reading another line.

### Bootstrap snapshot launch

A bootstrap client with a coordinator mailbox can still send **LAUNCH** for the image-based self-test. Ordinary applications receive only a startup channel, which the runtime closes before `app_main`. It transfers one VMO with exactly the Read right and an `abi_image_payload` giving the exact byte count from VMO offset zero. The request has status zero, a nonzero transaction ID and no trailing name. Init checks the size against the loader limit, takes a private copy to isolate the loader from writable aliases, and supplies the fixed task label `user-program`. The label cannot match a bootstrap service name. It carries no authority or proof of file provenance. The caller receives no task or factory handle.

The header-only reply echoes the opcode and transaction ID. Zero means the loader started the child and init bound its mailbox. It does not indicate program completion. Invalid requests, invalid images, exhausted child slots and construction failures return `ABI_ERR_INVALID_OPERATION`. Init releases incoming handles even on failure. As with other coordinator replies, a full or closed mailbox can lose the reply. A timeout leaves the launch outcome unknown, so the caller should avoid automatic retries.

### Executable loading
The kernel loads only init, once, from a fixed-layout non-ELF boot image. Init finds the ELF loader in the initrd and bootstraps it using `lib/elf`, then transfers its TaskFactory capability to the service.

For each subsequent image, init sends the loader an image VMO, its exact byte size, and its name. The loader starts a worker thread that parses ELF, prepares private mappings in a dormant container, and starts the child through the construction syscalls. The reply returns the task handle and parent bootstrap endpoint to init. Init keeps that endpoint for bootstrap services and hands it to the startup sender for ordinary programs.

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
Init indexes the embedded manifests in `bootstrap/*.elf` while the initrd is mapped. The **boot catalog** matches exact provider names. The configured phases still choose what starts. Init rejects ambiguous declarations, required cycles, missing required versions and dependencies that would start too late. Optional services do not constrain phase order. Providers marked `on-launch` or `on-demand` can remain installed outside the schedule. Init does not start them automatically yet.

Each configured child gets local aliases copied from its manifest, bounded by the coordinator's 31-byte name limit. Only the copied names and references to the parsed configuration survive as active bindings after init releases the archive. The executor declares `com.archipelago.executable.run` in its boot manifest and receives its own registry publication. The private ELF loader remains a separate task.

**QUERY** takes a local alias as its payload and returns a status with the same transaction ID and no handles. A live target returns zero. An undeclared alias returns `ABI_ERR_RIGHTS_VIOLATION`, a missing version returns `ABI_ERR_NOT_FOUND`, and an installed provider without a current registration returns `ABI_ERR_UNAVAILABLE`. The query reports discovery only. It grants no operation rights.

**Register** claims a flat name. Init reserves configured service names for their startup handshakes. After a provider exits, the reservation persists and its registration disappears.
No handle accompanies it; a name is a claim, not an endpoint.
Init associates the registration with a mailbox and removes its names on `PEER_CLOSED`. Channel closure and task termination are distinct observations.

**Connect** asks for a name.
The coordinator mints a fresh channel pair, replies to the client with one end, and sends the registrant a new-connection message carrying the other end.
Every client gets a private channel: per-client hangup, per-client flow control, and -- later -- per-client rights, since the coordinator can restrict either end before handing it over.
A server's event loop learns of new clients as messages on the mailbox it already watches, and binds each arriving channel to its [[IPC Primitives#Ports|port]].

For a declared alias, **CONNECT** uses the selected provider's current registration and fails immediately if absent. The executor supports bootstrap **QUERY** and accepts application requests through the registry. The self-test queries `run` and `storage`, then connects to `storage` to read a file through `com.archipelago.files.v1`. The executor constructs application RegistryViews separately.

A legacy connect for an undeclared name nobody has registered parks until the name appears; the txid makes the late reply unambiguous.
Boot ordering therefore does not matter -- a client may connect before its server has started.
A name that never appears parks the request forever, which is acceptable while clients wait with bounded timeouts; a negative-reply policy can be added as an opcode later.

## Policy
Today any task with the coordinator channel may claim a free name or ask to connect. The coordinator logs requests. It knows which child received a mailbox initially, but channel endpoints can move. That association cannot authenticate the current sender of a message.

Under the accepted design, [per-message authority](Entitlements.md#requests-and-delegated-resources) follows the sender and all ordinary discovery goes through authorized views. The current open `REGISTER`, `CONNECT` and image-based `LAUNCH` requests cannot remain an unrestricted alternate route for applications. Boot-only delivery, init's kernel-facing `IMAGE` path and the loader's private construction protocol have different callers and authority. Preserve the [bootstrap channel constraints](Accepted%20Constraints.md).

## Relationship to the Type System
[[Server Lifecycle]] describes servers that register *object types* with the kernel; that machinery is unimplemented and unchanged by this design.
Service publication routes connections. Object type registration describes how the kernel dispatches operations on an object. One server may do both. A protocol version in a service name is independent of a type ID and of the message envelope's opcode space.

See [Task Model](Task%20Model.md), [IPC Primitives](IPC%20Primitives.md), [Executable Loading](Executable%20Loading.md) and [Application Execution](Application%20Execution.md) for the related contracts.
