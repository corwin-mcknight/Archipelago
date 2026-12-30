# Capability Registry

> [!info] Accepted design
> The [kernel interface](../Kernel/Capability%20Registry.md) implements named registrations, transferable views and immediate acquisition. Provider activation and catalog policy belong to userspace. [Service Coordination](Service%20Coordination.md) describes coordinator traffic on bootstrap mailboxes.

The **global registry** maps each canonical name to one registration. A **RegistryView** is a capability that presents selected names to a client. An [entitlement](Entitlements.md) authorizes a particular operation. A handle carries rights over a particular object. Possessing one of these does not imply the others.

## Names and views

The kernel matches complete, opaque names. Reverse-domain spelling, dots, versions and ownership conventions have no path, prefix or inheritance semantics. Kernel-provided capabilities and userspace services participate in the same lookup mechanism. The kernel can return a rights-limited object handle or establish a new channel to a provider. The interface behind the name defines how to use the result.

For example, the installed system can provide several versions of the file protocol. An executor constructing a view for `cat` needs just one mapping.

| Registered name | Name visible to this instance of `cat` |
| --- | --- |
| `com.archipelago.files.v2` | `com.archipelago.files` |
| `com.archipelago.files.v1` | Hidden |
| `com.archipelago.audio.v1` | Hidden |

Lookup and enumeration use the local names. Knowing the hidden spelling never grants a fallback lookup. An alias selects an exact provider name. It does not negotiate versions or translate protocols. A compatibility server can implement an older protocol and depend on a newer one. Different applications can use the same local name with different providers.

A view is an **ordinary transferable kernel capability**. A task may hold several. Distinguish three operations.

- **Share** a handle to the same view. An authorized edit becomes visible through every handle to that view. A manager can retain edit authority while handing an application connection authority only.
- **Derive** a new view by selecting, dropping or aliasing entries already accessible through the source. The result snapshots those mappings. Subsequent source edits do not add or remove entries in the derived view. It continues to resolve the chosen names against the live registry.
- **Modify** a view at runtime. For example, a permission manager can add `org.mozilla.firefox` to a running editor's view. Editing authority alone cannot import an inaccessible registration. The editor still needs any entitlements required by the new interface.

Removing a mapping affects future discovery through that view. Existing object rights, independent copies of mappings and ongoing service operations have their own lifetimes. To withdraw an operation grant, use the [revocation protocol](Entitlements.md#revocation-and-ongoing-work).

The **interactive shell** receives a read-only view with local aliases `files` and `run`. The [executor](Service%20Coordination.md#running-a-foreground-program) builds a new read-only view for each application from its declared dependencies. For example, `pwd` has an empty view. The foreground test program sees its single `runner` alias.

## Providers and activation

The **userspace catalog** describes installed providers. The **kernel registry** associates unique names with publication authority and current availability. A known provider can be dormant. When a provider dies the name stays reserved for authorized publication. An unrelated task cannot seize the name during restart. A view binds to that name across service instances.

A fresh acquisition after successful restart reaches the replacement. Existing connections observe peer closure. Nothing silently reconnects an object, resurrects a stale file handle or replays a request that might already have taken effect. Type registration for kernel-mediated operations in [Server Lifecycle](Server%20Lifecycle.md) is a separate mechanism.

The service manager scans configured locations for [manifest declarations](Application%20Execution.md#executable-manifests) and resolves provider dependencies. A provider chooses boot activation, activation when a dependent launches, or activation on first use. Init performs supervision and start or restart operations. For first use the registry reports demand to userspace. A pending requester must learn whether activation succeeded or failed. The kernel never interprets an executable, computes a dependency graph or chooses a compatibility provider.

A missing required version, a known but unavailable provider and a denied entitlement are different outcomes. Never substitute another version silently. A failed optional dependency can leave its local name absent. Installing a provider, authorizing it to publish and granting a client access to its operations are separate decisions.

## Coordination boundaries

The **task registry** is the kernel's inventory of running tasks. The capability registry can expose controlled access to task services. A task ID identifies an entry. Obtaining a handle through lookup requires appropriate registry authority. Enumeration alone conveys no right to terminate, inspect memory or construct another task.

A RegistryView is independent of a working directory and of any future filesystem namespace. Only init's own bootstrap parent endpoint belongs to the kernel. The registry interface does not repurpose arbitrary bootstrap messages as kernel control traffic. See [Accepted Constraints](Accepted%20Constraints.md).
