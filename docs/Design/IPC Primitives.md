# IPC Primitives

> [!info] Design
> Channels, per-message sender attribution, stream sockets, waits, ports and handle transfer are implemented. The full server dispatch model is planned.

The kernel provides several IPC primitives for communication between processes and between processes and servers.
These [[Object Model|kernel objects]] are accessed through capability handles. The planned [[Object Model#Three-Path Dispatch|three-path dispatch model]] uses IPC when [[Object Transaction Programs]] cannot reject or complete an operation in the kernel.
See [[Design Principles#Performance through avoidance, not speed]].

## Messages
Today [channel receive](../../src/sys/kernel/syscalls/channel.cpp) returns the delivered handle count and byte count. A message can carry [four handles](../../src/sys/kernel/includes/abi/syscall.h). A partial handle delivery must not become a valid application startup record.

Every send captures the **actual sending task** and a reference to its live entitlement set. Moving a channel endpoint changes who can send subsequent messages. It leaves earlier messages attributed to their original sender. Forwarding is a fresh send by the intermediary, even if it copies every byte and passes on a handle to the earlier set.

[Context-aware receive](../Kernel/Entitlements.md#authenticated-channel-requests) delivers the sender identity and a read-only set handle separately from application bytes, transaction IDs and transferred objects. Services that need sender authority use this form and inspect current grants before acting. Ordinary receive discards the attribution without installing a handle.

The full dispatch design divides a message into three regions.

- **Metadata** -- kernel-owned fields that describe the message.
  Includes the opcode, total message size, handle count, the invoking handle's rights, signal mask, and queue depth.
  Always available to [[Object Transaction Programs#Data access|transaction programs]] and immutable for the duration of a syscall.
- **Header** -- the first N bytes of the message payload,
  where N is declared by the server at [[Object Model#Type Registration|type registration]].
  The kernel treats these bytes as opaque, but [[Object Transaction Programs]] can inspect them on the fast path
  to make dispatch decisions without full IPC.
- **Payload** -- the remaining bytes after the header. Arbitrary data, opaque to the kernel.

Messages can also carry handles in a fixed number of **handle slots**, enabling [[#Handle Transfer|capability transfer]] between processes.
The maximum message size and maximum handle count per message are system-defined limits.

Messages on a given channel are delivered in FIFO order.
When a kernel-completed operation (path 2) is followed by a dispatched operation (path 3) on the same object, the kernel flushes any kernel-held state before dispatching.
See [[Object Model#Ordering guarantee]].

## Channels
A channel is a bidirectional, point-to-point message-passing primitive.
Creating a channel yields a pair of handles -- one for each endpoint.
Each endpoint is a separate kernel object with its own signal state.

Messages written to one endpoint are readable from the other.
Each direction maintains FIFO ordering independently.
Channels have a bounded message queue per direction.
When the queue is full, writes fail immediately with an error -- the kernel never blocks on behalf of a caller.
The `WRITABLE` signal clears when the peer's queue is full and re-asserts when space becomes available.
A sender that wants to wait for space waits on the `WRITABLE` signal rather than retrying in a loop.
This keeps the kernel non-blocking on IPC and lets each task choose its own flow control strategy -- wait, retry, drop, or buffer.

### Signals
The kernel automatically manages signal bits on channel endpoints:
- `READABLE` -- set when the endpoint's incoming queue is non-empty
- `WRITABLE` -- set when the peer's incoming queue is not full
- `PEER_CLOSED` -- set when the last handle to the opposite endpoint is closed

These signals integrate with [[#Signal/Wait]] and can be inspected by [[Object Transaction Programs]].

### Server dispatch
When an operation on a server-typed object reaches path 3 of the [[Object Model#Three-Path Dispatch|three-path dispatch]],
the kernel constructs a message from the operation and writes it to the server's endpoint of a type-specific channel.
The server reads from its endpoint to receive operations.
The server processes the request and writes a response message back on the channel,
which the kernel delivers to the waiting client.

A server that manages many object types or many objects can bind its channel endpoints to a [[#Ports|port]] for multiplexed waiting.

## Sockets
A socket is a bidirectional, point-to-point byte-stream primitive -- the streaming counterpart to a channel.
Creating a socket yields a pair of handles, one per endpoint, each a separate kernel object with its own signal state.
Bytes written to one endpoint are readable from the other, in order, with no message boundaries: a read returns whatever bytes are available up to the caller's limit, independent of how they were written.

Sockets exist because streams are not messages.
A channel imposes a boundary, a per-message queue slot, and a handle-slot capability on every write; a stream of text has none of those needs and should not pay for them.
The two primitives split the work: channels carry protocol -- envelopes, requests, handles -- and sockets carry bytes.
A protocol that needs both moves handles over a channel and bulk bytes over a socket end sent through that channel once.
Sockets carry bytes only and have no handle slots.

Each direction has a bounded byte buffer.
A write to a full buffer fails immediately, under the same [[Syscall Interface#Scheduling and IPC|non-blocking contract]] as channels: `WRITABLE` clears when the peer's buffer is full and re-asserts when the reader drains it.
`READABLE`, `WRITABLE`, and `PEER_CLOSED` behave as they do on channel endpoints, so sockets bind to [[#Ports|ports]] and multiplex into server event loops the same way.

Direction is a property of the handle, not the object.
An endpoint handle without the write right is a read-only stream, so one primitive covers both UNIX shapes: a socketpair is two full-rights handles, and a pipe is the same pair with the opposing right stripped from each side before the ends are handed over.
There is no separate pipe type.

## Ports
A port is a multi-producer, single-consumer message queue.
Unlike channels (which are point-to-point), ports aggregate events from multiple sources into a single waitable queue.

### Signal binding
Processes can bind an object's signals to a port, supplying a caller-chosen 64-bit **binding key**.
When a bound object's signal state transitions to match the registered mask (or already matches it at bind time), the kernel queues a **packet** on the port.
Each packet contains:
- The binding key -- the kernel never interprets it, so a server typically uses the address or index of its own per-source state, making dispatch a lookup-free step
- The signal bits that triggered the packet, with repeats before the dequeue coalesced in
- Optional server-defined payload

A binding holds a reference to its object, so a bound object stays alive until it is unbound. Only the atomic empty-list check runs outside the port lock. Delivery pins a live destination while holding that lock, then releases the lock before waking the consumer. Closing the final handle during the wake is safe. Port destruction unlinks each subscription under the same lock.
The port becomes `READABLE` when it has pending packets.
The process waits on the port handle rather than individual objects.

### Use case
Ports are the server-side multiplexing point.
A server that owns many objects binds their signals to a single port and runs an event loop reading packets.
This replaces the `select()`/`poll()` pattern -- rather than a syscall that takes a list of handles, the kernel delivers events through the object model.
Packets are delivered in arrival order.
The binding itself is the packet's storage, allocated once at bind time, so signal delivery never allocates and a port cannot be flooded into memory exhaustion by a noisy source -- repeats coalesce instead of queueing. A single transition visits each binding at most once, even if a woken consumer drains its packet before the producer finishes notifying other bindings.

## Signal/Wait
Every [[Object Model|kernel object]] carries a set of signal bits -- a bitmask where multiple signals can be active simultaneously.

### Kernel-managed signals
The lower bits are managed by the kernel automatically based on object state. Examples:
- `READABLE`, `WRITABLE`, `PEER_CLOSED` on [[#Channels|channel]] and [[#Sockets|socket]] endpoints
- `READABLE` on [[#Ports|ports]] with pending packets
- Interrupt signals on [[Interrupt Model|interrupt objects]]

### Server-defined signals
The upper bits are reserved for server-defined semantics.
The kernel sets and clears them on behalf of the server -- via [[Object Transaction Programs#Signals|OFP signal instructions]] or explicit syscalls -- but never interprets what they mean.
A server could use the same signal bit to mean "data available" or "connection closed."
See [[Design Principles#The Kernel Is Taught]].

### Waiting
A process waits on a handle by specifying a set of signal bits it is interested in.
The wait blocks the calling thread until any of the requested bits are asserted on the object, or a timeout expires.
This is the mechanism that unblocks driver servers when [[Interrupt Model|interrupt objects]] fire.

For waiting on multiple objects simultaneously, processes use [[#Ports|ports]].
Binding objects to a port converts signal transitions into port packets, enabling a single wait point for arbitrarily many sources.

### OFP integration
[[Object Transaction Programs]] can set and clear signals as part of completing an operation in-kernel (path 2).
For example, a write that fills a buffer can atomically set `READABLE` on a paired output object
using [[Object Transaction Programs#Cross-object operations|cross-object signal instructions]],
completing the entire write-read notification cycle without IPC.

## Polling
Polling checks an object's current signal state without blocking.
It returns immediately with the active signal bits, regardless of whether any match the caller's interest.
Polling is the non-blocking counterpart to [[#Waiting|waiting]].

The kernel never spins on a condition internally.
All waiting is event-driven -- signal transitions wake blocked waiters directly.

## Handle Transfer
Handles are transferred between tasks through [[#Channels|channel]] messages.
A message can carry up to a system-defined maximum number of handles alongside its data payload.

### Transfer via kernel escrow
Handle transfer uses the kernel's own handle table as escrow.
The kernel is [[Task Model#The Kernel as Task Zero|task zero]] and has its own [[Handle Table]].
When a handle is sent through a channel:

1. The handle is removed from the sender's handle table
2. The handle is placed in the kernel's handle table
3. When the receiver dequeues the message, the handle moves from the kernel's table to the receiver's table

The object stays alive throughout because the kernel's reference keeps it pinned.
There is no special "in-flight" state -- a handle in transit is just a handle in a table, the same as always.
Closing an endpoint releases every unread message addressed to it, including escrow and sender references. The surviving endpoint can still drain messages already sent to it. `PEER_CLOSED` reports endpoint lifetime independently of task termination.

The transferred handle arrives with a new handle ID but the same rights.
The object's reference count is unaffected during transfer because the reference moves rather than being copied and released.

On types that support [duplication](Handle%20Table.md#creation-and-duplication), a sender with `RIGHT_DUPLICATE` can keep its own handle and send a narrower duplicate. Channel ends remain move-only. [Shared foreground streams](Standard%20Streams.md#foreground-execution) use socket duplicates. All copies refer to one endpoint, so peers can drain buffered bytes and observe closure after its last reference disappears.

A transfer right on the channel handle gates whether handle transfer is permitted through that channel.
A channel without transfer rights can carry data messages but not handles.
Transfer never creates rights -- the transferred handle has at most the rights the sender held,
preserving the capability model's [[Object Model#What is a handle?|monotonic rights property]].

## Relationship to Other Subsystems
- [[Object Model]] -- IPC primitives are kernel objects in the object model
- [[Object Model#Three-Path Dispatch]] -- the dispatch pipeline that terminates at IPC
- [[Object Transaction Programs]] -- programmable layer that can avoid IPC entirely
- [[Handle Table]] -- handle lookup is the entry point for dispatch; handle transfer modifies tables across processes
- [[Server Lifecycle]] -- servers receive operations via IPC; pending IPC is discarded on crash
- [[Interrupt Model]] -- interrupts as objects use signal/wait to notify driver servers
- [[Design Principles#Performance through avoidance, not speed]] -- IPC is the fallback, not the fast path
