# Service Coordination

> [!info] Partial Implementation
> The coordinator (`sys/init`), initrd bootstrap, the task-construction syscalls and ELF loader service, the message envelope, and the register/connect/CONNECTION protocol are implemented, with open logged policy. Manifest-based policy and connection timeouts remain planned.

Service coordination is how a program reaches a service it was not endowed with at creation.
The kernel provides no naming: names, registration, and connection policy live in one userspace task, the coordinator.
This is the name-to-channel layer only.
It is deliberately smaller than the full [[Object Model]] endgame -- no type registration, no [[Object Transaction Programs|transaction programs]], no three-path dispatch.
Those arrive later and subsume none of this: the coordinator routes *connections*; the type system will route *operations*.

## The Coordinator
The coordinator is the first and only task the kernel launches -- it is the program named init.
It is both process manager and service broker, and the two roles are one mechanism: because the coordinator spawns every other task, it already holds the parent end of every task's bootstrap channel, so **the parent mailbox is the coordinator channel**.
There is no separate broker endowment and no discovery syscall.
A task that can talk to anything at all can talk to the coordinator, because the bootstrap channel is the one channel every task is born holding.

After successful bootstrap, the coordinator serves for the lifetime of the system.
Until task restart and supervision exist, it is a single point of failure; this is accepted, as it is for the kernel itself.
A task observes coordinator death as `PEER_CLOSED` on its mailbox -- the existing orphan signal.

## Spawning
The coordinator sends executable-content VMOs to the ELF loader service. A successful reply returns the new task's handle and the parent end of its bootstrap channel.
The VMO supplies content; the loader's separate TaskFactory capability supplies construction authority. There is no kernel-side list of programs.

Spawning is also where [[Standard Streams|stdio]] is wired: the coordinator mints the socket pairs behind a new task's input, output, and error streams, mails the task its ends, and routes the read ends of output and error to the console server.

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
The kernel never inspects envelopes in transit -- it speaks the convention only where it is itself a peer, as the coordinator's parent mailing its INITRD message.

## Names and Connections
The coordinator handles two requests for service discovery, REGISTER and CONNECT.

**Register** claims a name -- a flat lowercase string, no hierarchy.
No handle accompanies it; a name is a claim, not an endpoint.
A registration lives exactly as long as its claimant: when a task's mailbox reports `PEER_CLOSED`, the coordinator removes its names.
Exit, crash, and kill are indistinguishable here, which is the point.

**Connect** asks for a name.
The coordinator mints a fresh channel pair, replies to the client with one end, and sends the registrant a new-connection message carrying the other end.
Every client gets a private channel: per-client hangup, per-client flow control, and -- later -- per-client rights, since the coordinator can restrict either end before handing it over.
A server's event loop learns of new clients as messages on the mailbox it already watches, and binds each arriving channel to its [[IPC Primitives#Ports|port]].

A connect for a name nobody has registered parks until the name appears; the txid makes the late reply unambiguous.
Boot ordering therefore does not matter -- a client may connect before its server has started.
A name that never appears parks the request forever, which is acceptable while clients wait with bounded timeouts; a negative-reply policy can be added as an opcode later.

## Policy
Registration and connection are open: any task may claim any free name, any task may connect to anything, and the coordinator logs every request.
What this design builds is not the rules but the enforcement point.
Every request arrives on a mailbox whose provenance the coordinator knows -- it spawned the sender from a named image -- so identity is unforgeable without any kernel involvement.
When program manifests exist, per-program rules (which names a program may register, which services it may reach) drop into the coordinator without new mechanism.
See [[Design Principles#Bricks and houses]]: naming and policy are a house, and the kernel supplies only the bricks it already had.

## Relationship to the Type System
[[Server Lifecycle]] describes servers that register *object types* with the kernel; that machinery is unimplemented and unchanged by this design.
Name registration with the coordinator is a different, earlier layer: it routes a client to a channel, and everything after that is convention between the two peers.
When type registration lands, a server will likely do both -- claim a name for discovery, register types for kernel-mediated dispatch -- and the coordinator's manifest is the natural place to record who may do which.

## Relationship to Other Subsystems
- [[Task Model]] -- the coordinator is every task's parent; spawn, kill, and exit status are task operations
- [[IPC Primitives]] -- channels carry the protocol; ports multiplex server event loops; handle transfer moves the minted ends
- [[Syscall Interface]] -- spawn is a handle syscall on a VMO; there are no discovery syscalls
- [[Server Lifecycle]] -- the future type-registration layer this design deliberately does not touch
- [[Design Principles]] -- bricks and houses; the kernel is taught, not grown
