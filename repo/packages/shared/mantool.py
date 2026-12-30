"""Compile the Archipelago manifest and edit the ELF program headers of a linked program."""

import argparse
import json
import os
from pathlib import Path
import re
import struct
import tempfile

ELF = struct.Struct("<16sHHIQQQIHHHHHH")
PH = struct.Struct("<IIQQQQQQ")
SH = struct.Struct("<IIQQQQIIQQ")
NOTE = struct.Struct("<III")
OWNER = b"Archipelago\0"
HEADER = struct.Struct("<4sHH")
RECORD = struct.Struct("<BBHHH")
METADATA, SERVICE, ENTITLEMENT, PROVIDER, LIFECYCLE = range(1, 6)
OPTIONAL, ARGUMENTS, SCOPED = 1, 2, 4
NAME = re.compile(r"[A-Za-z0-9_.-]{1,127}")


def check(condition, reason):
    if not condition:
        raise ValueError(reason)


def fields(mapping, allowed=None):
    check(isinstance(mapping, dict), "expected an object")
    if allowed is not None:
        unknown = mapping.keys() - set(allowed)
        check(not unknown, f"unknown fields: {sorted(unknown)}")
    return mapping.items()


def name(value):
    check(isinstance(value, str) and NAME.fullmatch(value), f"invalid identifier {value!r}")
    return value


def text(value):
    check(isinstance(value, str) and value.isascii() and value.isprintable() and 0 < len(value) <= 255,
          "expected 1..255 printable ASCII characters")
    return value.encode("ascii") + b"\0"


def compile_manifest(obj):
    fields(obj, ("application", "requires", "optional", "entitlements", "provides", "activation"))
    records = {}

    def add(kind, key, flags=0, value=b""):
        ident = kind, name(key)
        check(ident not in records, f"duplicate declaration {key!r}")
        key = text(key)
        check(len(value) <= 65535, "oversized value")
        records[ident] = RECORD.pack(kind, flags, len(key), len(value), 0) + key + value

    for key, value in fields(obj.get("application", {}), ("id", "name", "version", "description")):
        add(METADATA, key, value=text(name(value) if key == "id" else value))
    for group, flags in (("requires", 0), ("optional", OPTIONAL)):
        for key, canonical in fields(obj.get(group, {})):
            add(SERVICE, key, flags, text(name(canonical)))
    for group, entitlements in fields(obj.get("entitlements", {}), ("required", "optional")):
        for key, scope in fields(entitlements):
            flags = OPTIONAL if group == "optional" else 0
            if scope is True:
                add(ENTITLEMENT, key, flags)
            elif isinstance(scope, list):
                values = sorted(text(s) for s in scope)
                check(len(values) == len(set(values)), "duplicate scope")
                add(ENTITLEMENT, key, flags | SCOPED, b"".join(values))
            else:
                fields(scope, ("arguments",))
                index = scope.get("arguments")
                check(index == "all" or type(index) is int and 0 <= index <= 255, "invalid argument binding")
                add(ENTITLEMENT, key, flags | ARGUMENTS, text(str(index)))
    providers = obj.get("provides", [])
    check(isinstance(providers, list), "provides must be a list")
    for service in providers:
        add(PROVIDER, service)
    if "activation" in obj:
        check(providers and obj["activation"] in ("boot", "on-launch", "on-demand"),
              "activation requires a provider and a valid mode")
        add(LIFECYCLE, "activation", value=text(obj["activation"]))
    check(len(records) <= 64, "too many manifest records")
    return HEADER.pack(b"AMNF", 1, len(records)) + b"".join(records[k] for k in sorted(records))


def decode(data):
    check(len(data) >= HEADER.size, "missing descriptor header")
    magic, version, count = HEADER.unpack_from(data)
    check(magic == b"AMNF" and version == 1 and count <= 64, "invalid descriptor header")
    pos = HEADER.size
    obj = {}
    for _ in range(count):
        check(pos + RECORD.size <= len(data), "truncated record")
        kind, flags, nk, nv, reserved = RECORD.unpack_from(data, pos)
        pos += RECORD.size
        check(not reserved and nk and pos + nk + nv <= len(data), "bad record lengths or padding")
        key = data[pos:pos+nk-1].decode("ascii")
        pos += nk
        values = data[pos:pos+nv-1].decode("ascii").split("\0") if nv else []
        pos += nv
        value = values[0] if values else None
        if kind == METADATA:
            obj.setdefault("application", {})[key] = value
        elif kind == SERVICE:
            obj.setdefault("optional" if flags & OPTIONAL else "requires", {})[key] = value
        elif kind == ENTITLEMENT:
            group = "optional" if flags & OPTIONAL else "required"
            if flags & ARGUMENTS:
                check(value is not None, "missing argument")
                scope = {"arguments": value if value == "all" else int(value)}
            else:
                scope = values if flags & SCOPED else True
            obj.setdefault("entitlements", {}).setdefault(group, {})[key] = scope
        elif kind == PROVIDER:
            obj.setdefault("provides", []).append(key)
        elif kind == LIFECYCLE:
            obj["activation"] = value
        else:
            raise ValueError("unknown record")
    check(compile_manifest(obj) == data, "noncanonical or malformed descriptor")
    return obj


def align4(length):
    return (length + 3) & ~3


def scan(image):
    check(len(image) >= ELF.size, "truncated ELF")
    ident, kind, machine, version, _, phoff, _, _, ehsize, stride, count, *_ = ELF.unpack_from(image)
    check(ident.startswith(b"\x7fELF\x02\x01\x01") and kind == 2 and machine in (62, 243)
          and version == 1 and ehsize == ELF.size, "expected an Archipelago ELF64 executable")
    end = phoff + stride * count
    check(stride == PH.size and 0 < count < 65535 and phoff >= ELF.size and phoff % 8 == 0
          and end <= len(image), "invalid program header table")
    manifest = None
    segments = list(PH.iter_unpack(image[phoff:end]))
    for idx, (ptype, _, start, _, _, size, *_) in enumerate(segments):
        check(start + size <= len(image), "segment outside executable")
        if ptype != 4:
            continue
        pos, limit = start, start + size
        while pos < limit:
            check(pos + NOTE.size <= limit, "truncated ELF note")
            namesz, descsz, tag = NOTE.unpack_from(image, pos)
            pos += NOTE.size
            desc = pos + align4(namesz)
            next_pos = desc + align4(descsz)
            check(next_pos <= limit, "invalid ELF note extent")
            if image[pos:pos+namesz] == OWNER and tag == 1:
                check(manifest is None, "multiple Archipelago manifests")
                manifest = idx, decode(image[desc:desc+descsz])
            pos = next_pos
    return end, segments, manifest


def inspect(image):
    _, _, manifest = scan(image)
    return manifest[1] if manifest else None


def layout(image, segments, program_end):
    # Only edit standalone notes in the spare header space left by the user linker.
    # Do not overwrite a linker section, extend a PT_PHDR or change any mapped byte.
    extents = [(p[2], p[5]) for p in segments if p[5]]
    check(all(p[0] != 6 for p in segments), "cannot extend PT_PHDR")
    _, _, _, _, _, _, shoff, _, _, _, _, stride, count, _ = ELF.unpack_from(image)
    if shoff or count:
        check(count and shoff and stride == SH.size and shoff + stride * count <= len(image),
              "invalid section table")
        extents.append((shoff, stride * count))
        for section in SH.iter_unpack(image[shoff:shoff+stride*count]):
            if section[1] not in (0, 8) and section[5]:
                extents.append((section[4], section[5]))
    check(all(off >= program_end and off + size <= len(image) for off, size in extents),
          "ELF has no safe program header space")
    return max([program_end] + [off + size for off, size in extents])


def strip(image):
    end, segments, manifest = scan(image)
    if manifest is None:
        return image
    idx, obj = manifest
    note = segments.pop()
    offset = note[2]
    check(idx == len(segments) and offset + note[5] == len(image)
          and note[5] == NOTE.size + len(OWNER) + align4(len(compile_manifest(obj))),
          "editing requires a dedicated trailing manifest")
    content = layout(image, segments, end)
    check(content <= offset, "overlapping manifest")
    if align4(content) == offset and not any(image[content:offset]):
        offset = content
    result = bytearray(image[:offset])
    result[end-PH.size:end] = bytes(PH.size)
    struct.pack_into("<H", result, 56, len(segments))
    return bytes(result)


def attach(image, obj):
    image = strip(image)
    end, segments, _ = scan(image)
    layout(image, segments, end + PH.size)
    check(len(segments) < 65534 and end + PH.size <= len(image) and not any(image[end:end+PH.size]),
          "no free program header slot")
    descriptor = compile_manifest(obj)
    note = NOTE.pack(len(OWNER), len(descriptor), 1) + OWNER + descriptor.ljust(align4(len(descriptor)), b"\0")
    result = bytearray(image.ljust(align4(len(image)), b"\0"))
    PH.pack_into(result, end, 4, 4, len(result), 0, 0, len(note), 0, 4)
    struct.pack_into("<H", result, 56, len(segments) + 1)
    return bytes(result) + note


def unique(pairs):
    obj = dict(pairs)
    check(len(obj) == len(pairs), "duplicate JSON key")
    return obj


def publish(path, data, mode):
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        tmp = Path(stream.name)
        try:
            stream.write(data)
            stream.flush()
            tmp.chmod(mode & 0o777)
            os.replace(tmp, path)
        finally:
            tmp.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(prog="mantool")
    commands = parser.add_subparsers(dest="command", required=True)
    for op in ("inspect", "validate", "strip", "attach", "extract", "compile"):
        command = commands.add_parser(op)
        command.add_argument("path", type=Path)
        if op in ("attach", "extract", "compile"):
            command.add_argument("other", type=Path)
    args = parser.parse_args()
    try:
        path = args.path
        if args.command in ("attach", "compile"):
            source = args.other if args.command == "attach" else path
            obj = json.loads(source.read_text(encoding="utf-8"), object_pairs_hook=unique)
            if args.command == "compile":
                publish(args.other, compile_manifest(obj), 0o644)
            else:
                publish(path, attach(path.read_bytes(), obj), path.stat().st_mode)
        elif args.command == "strip":
            publish(path, strip(path.read_bytes()), path.stat().st_mode)
        else:
            obj = inspect(path.read_bytes())
            if args.command == "inspect":
                print(json.dumps(obj, indent=2))
            elif args.command == "extract":
                check(obj is not None, "no manifest")
                publish(args.other, (json.dumps(obj, indent=2) + "\n").encode(), 0o644)
    except (OSError, ValueError) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
