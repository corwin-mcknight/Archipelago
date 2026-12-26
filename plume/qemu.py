"""QEMU machine arguments shared by interactive sessions and isolated tests."""


def machine_args(arch, iso, firmware=None, exit_device: bool = False) -> list[str]:
    """QEMU machine/media stanza per architecture; the single source, reused
    by plume's cmd_run so the two launchers cannot drift.

    riscv64 boots UEFI on virt: EDK2 code flash is read-only and the vars
    flash is snapshotted so parallel workers never contend on writes. The ISO
    must be a real SCSI CD-ROM -- a virtio-blk disk (what --cdrom degrades to
    on virt) never gets its El Torito boot image parsed. The guest-exit
    channel is virt's built-in sifive_test finisher, so no exit device is
    attached.
    """
    if arch == "riscv64":
        if not firmware:
            raise ValueError("riscv64 requires --firmware (EDK2 RISCV_VIRT_CODE.fd)")
        vars_fd = str(firmware).replace("_CODE.fd", "_VARS.fd")
        return [
            # Archipelago uses the device tree. QEMU 8.2's ACPI RHCT lacks
            # MMU nodes required by Limine, despite its valid DT MMU metadata.
            "-M", "virt,acpi=off", "-smp", "4",
            "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={firmware}",
            "-drive", f"if=pflash,unit=1,format=raw,snapshot=on,file={vars_fd}",
            "-device", "virtio-scsi-pci,id=scsi0",
            "-drive", f"file={iso},format=raw,if=none,id=cd0,media=cdrom,read-only=on",
            "-device", "scsi-cd,drive=cd0,bus=scsi0.0",
        ]

    args = ["-smp", "6", "--cdrom", str(iso)]
    if exit_device:
        args.extend(["-device", "isa-debug-exit,iobase=0x604,iosize=0x02"])
    return args
