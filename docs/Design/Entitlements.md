# Entitlements

> [!info] Accepted design
> The [kernel grant interface](../Kernel/Entitlements.md) implements task ceilings, live grants, provenance and change packets. [Channel receive](../Kernel/Entitlements.md#authenticated-channel-requests) exposes the actual sender’s live set on each message. The examples specify authorization behavior without fixing a service’s scope encoding.

A service decides which operations need **an entitlement**, **rights on an object**, or **both**. The [Capability Registry](Capability%20Registry.md) governs discovery. Binding an alias to the file service does not authorize a read. Passing a file handle can intentionally convey access to that file without permission to open arbitrary paths.

## Declarations, ceilings and grants

An executable declares its **required** and **optional** entitlements. A required entitlement must be granted before application entry. An optional declaration allows a later request without conferring a grant. An undeclared entitlement is unavailable. Declaring an entitlement without restrictions allows any scope *within the other limits*. Once restrictions are supplied only matching resources qualify. An empty set of matches allows nothing.

A developer can limit a network entitlement to a particular server. User-specific folders belong in runtime grants. A manifest can also bind an entitlement to argument positions. The executor derives the actual scope from those arguments for every launch, regardless of which caller supplied them. Missing or invalid bindings must never become unrestricted access.

For each entitlement and requested operation, apply these two rules.

1. **Intersect the ceilings.** The operation must satisfy the manifest, argument bindings, immutable launch restrictions and any inherited limits. Independent restrictions can only narrow the result.
2. **Find a live grant.** At least one applicable grant must cover the operation within every restriction along its own delegation chain. Independent grants form a union. No grants means no authorization.

For example, an editor can hold separate grants for two documents. Revoking one leaves the other intact. If another grant also covers the first document, that access continues. A grant for a whole directory can never override a launch ceiling of one file. The kernel retains the constraints and their provenance. The owning service evaluates file identities, destinations and other domain-specific scopes.

## Ordinary and independent execution

Application policy defines the program's own authority. A caller can impose both an immutable ceiling for this execution and a mutable initial grant. An authorized manager can add or restore grants within the ceiling. Launching a program never authorizes the caller to exercise all of that program's services.

**Ordinary execution** also constrains the new task by the caller's authority. Inherited grants retain their original provenance. Suppose a caller cannot read `/private` but can launch `cat` and capture its output. Binding `cat` to just `/private` limits the choice of file but supplies no authority to read it. The executor cannot use its own file access to supply the missing data grant.

**Independent execution** requires separate privilege. A trusted launcher can start an application under its own authorized profile without itself possessing camera access. This exception removes the ordinary caller ceiling only. The application's own ceilings and grant checks still apply. Declaring an entitlement in an editable binary cannot establish trust in a launcher. In particular, an ordinary launch cannot manufacture independent-run authority from a manifest.

In the [initial trust model](Application%20Execution.md#executable-manifests), the executor and services still enforce the supplied ceilings and grants. A permissions service can later distinguish automatically granted operations from those requiring approval.

## Example of ordinary execution

Suppose the shell can read both `/notes` and `/draft`. It launches `cat /notes` with a manifest binding read scope to the file arguments. The file service checks all applicable constraints for each acquisition.

| Request | Result | Reason |
| --- | --- | --- |
| Open `/notes` | Allow | The argument scope and a live inherited grant cover the same resource. |
| Open `/draft` through the root or working directory | Deny | The argument ceiling excludes it, even though the shell can read it. |
| Add a runtime grant for `/draft` and try again | Deny | A new grant cannot widen the ceiling. |
| Revoke the only source grant for `/notes`, then reopen it | Deny | The original argument still matches but there is no live grant. |

These outcomes concern new acquisitions. For an already opened object, the service defines whether use also requires a live entitlement.

## Grants and delegation

A **grant** is a kernel object. A task ordinarily uses its active grants implicitly through its **EntitlementSet**. Explicit handles carry limited authority to inspect, administer, revoke or delegate grants. Use does not imply delegation. A derived grant can narrow its source. Passing a grant handle does not widen the receiving task's ceiling.

A grant is independent of the lifetime of its issuer and consumers. Consider a camera grant shared by a browser and its video processor. Closing the browser leaves the processor running. Relinquishing the browser's own use does not revoke the processor's grant. Revoking their shared source invalidates both branches. A new grant to the browser does not revive the old processor branch. This differs from deriving an independent snapshot of registry mappings.

## Requests and delegated resources

Every IPC message carries **kernel-authenticated context for its actual sender**. A receiver can evaluate the sender's effective entitlements even if the channel has changed hands. Neither a caller-provided task ID nor the identity of the original connector is sufficient. The kernel preserves attribution through queuing. Services check current grant validity when exercising authority.

An intermediary is the sender of its own requests. A file provider can use storage authority unavailable to the original client. It must constrain the operation it performs on that client's behalf. There is no implicit intersection of unrelated entitlements across an entire service chain.

Prefer an explicit capability when the caller chooses a resource. A document converter accepts an authorized input handle and returns a new output handle. It needs no general filesystem access. Asking a more privileged converter to open an arbitrary caller-supplied path risks exercising its authority for the wrong client. The [file service](File%20Service.md#scoped-file-acquisition) must also protect alternate acquisition routes through directory handles.

## Revocation and ongoing work

Revoking a grant invalidates authority derived from it. The kernel **sends a change message** to interested services. A service re-evaluates the affected operation against current grants and decides what to stop. For example, the camera server must cease delivering frames if authorization has ended. Waiting for the next client request is insufficient for a running stream.

The message is asynchronous. Delivery alone does not prove that the server has stopped, withdrawn a mapping or erased data already delivered. The notification protocol needs a way to recover current state under backpressure. Restricting one ordinary handle affects that entry only. Grant revocation, removing a service alias and closing an already authorized object are separate operations.
