# Application Manifests

A linked program can carry a binary descriptor in a read-only `PT_NOTE` segment. The build uses the same [mantool implementation](../../repo/packages/shared/mantool.py) as a developer editing an image after linking. The [userspace reader](../../src/lib/elf/manifest.cpp) borrows strings from the immutable image. Manifest validation is independent of ELF loadability and [authorization](Entitlements.md).

## Developer workflow

Use `make build ARCH=x86_64` or `ARCH=riscv64`. Plume's `install_program` recipe copies the linked image into the package staging tree, then compiles and attaches its descriptor. The original linked image stays unchanged. To inspect and edit a copy from the repository root, run the following commands.

```sh
cp build/x86_64/sysroot/usr/share/initrd/bin/probe build/probe
tools/mantool inspect build/probe
tools/mantool extract build/probe build/probe.json
tools/mantool compile build/probe.json build/probe.bin
tools/mantool attach build/probe build/probe.json
tools/mantool validate build/probe
tools/mantool strip build/probe
```

`compile` emits only the descriptor. Edit the JSON and repeat `attach` to replace it. The editor requires room for an additional zero-filled program header outside any occupied section or mapped segment, as provided by [user.ld](../../src/lib/crt/user.ld). Removal and replacement require a dedicated trailing note as emitted by the tool. Unsupported layouts fail before replacing the file. The reader accepts other well-formed notes alongside the manifest. No descriptor is a valid empty declaration and `inspect` prints `null`.

## Source example

```json
{
  "application": {"id": "com.archipelago.cat", "name": "Cat", "version": "1"},
  "requires": {"com.archipelago.files": "com.archipelago.files.v2"},
  "entitlements": {
    "required": {"com.archipelago.files.read": {"arguments": "all"}}
  }
}
```

Service keys are local aliases and values are canonical names. An entitlement value of `true` leaves the scope unrestricted by the descriptor. A list gives alternatives and `[]` permits nothing. The executor binds `{"arguments": 0}` to the first program argument, excluding the command name, and `{"arguments": "all"}` to all supplied arguments. The [full example](../../src/lib/elf/tests/manifest.json) exercises optional requirements, providers and activation.

## Binary format v1

All integers are unsigned little-endian. The ELF64 note has `namesz=12`, owner `Archipelago` followed by a NUL, type 1, and `descsz` equal to the exact descriptor length. Name and descriptor occupy separate four-byte-aligned regions. Padding is outside the declared sizes. At most one such note may occur in the program headers.

The descriptor starts with four ASCII bytes `AMNF`, a 16-bit version of 1 and a 16-bit record count up to 64. Each record consists of an 8-bit kind, 8-bit flags, 16-bit key size, 16-bit value size, a zero 16-bit reserved field, then the key and value bytes without alignment padding. Records are strictly ordered by (kind, key). The final record ends exactly at `descsz`.

Strings are 1–255 printable ASCII bytes followed by a NUL, included in lengths. Identifiers are 1–127 characters from `[A-Za-z0-9_.-]`. Every key is an identifier. Unknown kinds, flags, duplicate keys within a kind, embedded NULs in individual strings, malformed extents and unsupported versions fail validation.

| Kind | Key | Value and permitted flags |
| --- | --- | --- |
| 1 | `id`, `name`, `version` or `description` | One string. The ID must be an identifier. |
| 2 | Local service name | Canonical identifier. Flag 1 selects `optional` in place of `requires`. |
| 3 | Entitlement name | Flag 1 means optional. No scope flag and zero value bytes means unrestricted. Flag 2 encodes the string `all` or a decimal index 0–255 without leading zeros. Flag 4 encodes a sorted, duplicate-free sequence of strings, possibly empty. Flags 2 and 4 are mutually exclusive. |
| 4 | Provided service name | Zero value bytes. |
| 5 | `activation` | One of `boot`, `on-launch` or `on-demand`. Requires a provider record. |

The reader validates structure before exposing declarations. A service interprets its own scope strings. [Application Execution](Application%20Execution.md) defines the launch semantics.
