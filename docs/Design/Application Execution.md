# Application Execution

> [!info] Accepted design
> The current [coordinator](Service%20Coordination.md) starts the shell and accepts image VMOs. Today `cat` runs inside the shell. This page specifies the replacement contract for ordinary applications. It defines behavior. Manifest encoding, numeric ABI constants and the tool's command syntax remain implementation choices.

## Running a command

When the user enters `cat /boot/hello.txt`, **the shell chooses an executable, the executor opens it, and the file service authorizes the data read**. These are separate decisions.

1. The shell searches its configured directories, initially `/boot/bin`, for the extensionless filename `cat`. An explicit absolute executable path skips search. Only the shell does command lookup. Neither an application ID nor a service alias names a command.
2. The shell calls the **executor** through its RegistryView with `/boot/bin/cat`, the string argument `/boot/hello.txt`, its working directory, shared streams and any launch restrictions. The caller supplies an absolute executable path. It never has to open or snapshot the image.
3. The executor opens the image through the file service. It obtains a stable, read-only [snapshot](File%20Service.md#snapshots-and-executable-delivery) with an exact byte length. Manifest inspection and loading use the same bytes. Where a writable alias is possible, take a private copy before validation. Never reopen a path between checking and loading.
4. It resolves the manifest against the provider catalog, arranges required activation and builds the child's [RegistryView](Capability%20Registry.md). It calculates the [entitlement ceiling and grants](Entitlements.md#ordinary-and-independent-execution) from the authenticated caller, declared requirements, arguments and explicit restrictions. A file service alias alone conveys no read entitlement.
5. The [ELF loader](Executable%20Loading.md) maps the image using construction authority. The kernel enforces address and permission checks. The launch path must bind the child's authority before it can act, and the runtime must receive the complete startup record before application entry. No ordinary application receives TaskFactory.
6. Success returns the caller a **task handle**. The shell waits while `cat` requests the file, writes to its endowed output and returns from `main`. The kernel publishes termination after teardown. The shell reads the result and resumes input.

The executor is a discoverable **userspace service**. A view can expose it as `com.archipelago.executable.run`. The entitlements `com.archipelago.task.run` and `com.archipelago.task.run.independent` distinguish ordinary and independent launches. Discovery selects an interface. The service checks the requested operation separately.

A missing executable, invalid image, malformed manifest, unavailable required provider or unsatisfied required entitlement must produce a distinguishable failure. An error should identify the failed requirement where possible. Do not retry a launch of uncertain outcome automatically. The executor cleans up temporary handles and unfinished construction. Once started, a task can outlive both executor and caller.

## Executable manifests

An application carries a **versioned binary descriptor** in an Archipelago ELF `PT_NOTE` segment. See [Application manifests](Application%20Manifests.md) for the implemented v1 format and host commands. The descriptor can be generated independently of Plume and the application's source language.

| Information | Meaning |
| --- | --- |
| Application ID, display name, version and description | Descriptive metadata. The ID alone cannot establish publisher identity or privileges. |
| Required and optional services | Bind application-visible names to exact registered names. Application and service protocol versions can change independently. |
| Required and optional entitlements | Declare what must be active at launch and what may be requested later. Static restrictions and argument bindings narrow the maximum scope. |
| Provided services and lifecycle | Advertise provider names and activation policy for catalog discovery. Publication still requires the corresponding authority. |

For example, `cat` can require local `com.archipelago.files` bound to `com.archipelago.files.v2` and require `com.archipelago.files.read` restricted to its file arguments. It needs no run entitlement. A compatibility service can provide `.v1` while consuming `.v2` under its own local alias. Exact service names are illustrative. Manifest fields must distinguish missing declarations, unrestricted declarations and empty scopes.

**No manifest** means no declared services or entitlements. The runtime can still receive its ordinary startup data and explicitly endowed handles. A malformed descriptor fails launch. The loader must continue to reject invalid loadable segments independently of manifest validity.

The initial system trusts declarations for dependency resolution. It has no persistent permission database or publisher verification. It can demonstrate enforcement of supplied constraints on trusted images. It cannot establish the trustworthiness of arbitrary executables. When local identity is needed, use a digest of the complete executable including its manifest. Editing the note changes that identity.

## Native startup contract

The runtime presents a **versioned plain-data record** usable from any language. The transport uses explicit sizes, offsets and handle references. Only the receiving runtime constructs process-local pointers. The ABI must define field sizes, alignment, encodings, ownership and storage lifetime without depending on C++ types, constructors or allocation conventions.

| Field | Contract |
| --- | --- |
| Version and size | Permit validated parsing and compatible extensions. |
| Ordered arguments | Each is a length-delimited UTF-8 string or a transferred capability, tagged explicitly. Shell arguments start as strings only. |
| Working directory | A caller-supplied directory capability and informational absolute path. Only the handle conveys authority. |
| Standard streams | Explicit input, output and error socket ends with directional rights. |
| RegistryView | The initial service view. A task can also hold other views. |
| Additional endowments | Explicit named capabilities, separate from argument positions and service discovery. |

**There are no environment variables.** The shell owns `cd`, its current directory and its command search configuration. Callers choose a working directory for each launch. Relative paths and parent navigation are userspace conventions. The informational path cannot authorize an operation. Filesystem isolation is a separate namespace concern.

### Native record v1

The [public C header](../../src/lib/crt/include/startup.h) and [checked decoder](../../src/lib/crt/record.c) define the same fixed-width representation on both architectures. The first message is `startup_record`, aligned to four bytes, using little-endian integers. Only `size` bytes are transmitted. The fixed prefix occupies 220 bytes. Up to 1536 bytes of string data follow it.

| Offset | Layout |
| --- | --- |
| 0 | 32-bit magic `APST`, 16-bit version 1, 16-bit size |
| 8 | Three 16-bit counts for handles, arguments and endowments |
| 14 | Five 16-bit slots for the working directory, view, input, output and diagnostics |
| 24 | Working directory string, encoded as two 16-bit integers giving byte offset from the text area and byte length |
| 28 | 16 argument entries, each holding a 16-bit tag, 16-bit slot and string pair |
| 156 | Eight endowment entries with the same layout, using the string as the name |

Strings are well-formed UTF-8 with a checked trailing NUL outside their length and no embedded NUL. Tag 1 denotes a string with slot zero. Tag 2 denotes a capability with an empty string pair for positional arguments or a unique nonempty name for endowments. Slot zero means absent. Every transferred handle occupies exactly one slot numbered from one. The working directory uses an absolute path and a channel. The application entry adapter requires both directory and view. Input may be absent. Output and diagnostics arrive together, or both are absent for detached diagnostics. The receiver checks socket types and directional rights.

**Delivery and lifetime.** The kernel's initial self handles arrive separately. The [startup transport](../../src/lib/crt/startup.c) attaches up to four handles to the first message and sends any remainder in groups of four, with a possibly shorter final group. Each continuation has the same 32-bit magic and 16-bit version followed by the 16-bit first slot of that group. A maximum-size packet fills the eight-message queue. Senders wait at most two seconds per frame for space, allowing the runtime to consume its self message. Missing, malformed, out-of-order or oversized frames discard the partial record and close received handles. A successful add transfers ownership to the packet. Sending consumes the packet even on failure.

The ordinary CRT adapter calls `int app_main(const startup*)` only after complete validation. It holds the local record and handle vector in static storage. Applications own their received handles and can close or transfer them. Returning an integer supplies the exit status. Bootstrap services that define `main(void)` retain their private protocols. No pointer or process-local handle number crosses the wire.

## Foreground completion

The launcher receives `WAIT` for completion, `READ` for the structured result and `WRITE` for termination. It can attenuate or transfer those rights. Inspecting memory or constructing tasks requires separate authority. See [Task Model](Task%20Model.md#application-lifetime) for task lifetime and [Standard Streams](Standard%20Streams.md#foreground-execution) for terminal sharing and Ctrl-C.

The observable contract is a usable prompt after a successful return, a nonzero exit, a rejected launch, a fault or an interruption. A command's output alone does not prove execution. A standalone `cat` must run as a distinct task, be denied an undeclared second file even through its working directory, and return an observable status.
