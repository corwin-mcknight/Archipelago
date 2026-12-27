# JH7110 Board
The StarFive JH7110 (Orange Pi RV, VisionFive 2) is the first physical board Archipelago runs on: four SiFive U74 cores at 1.5 GHz, LPDDR4, a 16550-compatible UART0, and an SPI-flash vendor U-Boot (2021.10 + OpenSBI v1.2). This page records what is true only of that board; the generic boot chain is in [[Boot Process]] and build commands are in `BUILDING.md`.

## Development Loop
The board is never flashed during iteration. Its SPI U-Boot environment runs `archi_netboot` from `bootcmd`: DHCP on the wired port, `tftpboot` a `boot.scr` from the development host, and source it, falling through to the vendor Debian on the SD card if anything fails. `tools/netboot.py` generates that script and `limine-netboot.conf` into `build/riscv64/jh7110/`, which the host serves over TFTP (`dnsmasq --port=0 --enable-tftp`). The script fetches the kernel, modules, config, and Limine EFI binary and writes them onto the SD card's FAT partition, then `bootefi`s Limine from there. Loading Limine from a real volume matters: booted straight from RAM under the vendor U-Boot it hits a broken PXE path and stops at a "no boot volume" keypress gate.

- `make netboot` rebuilds the image and refreshes the TFTP root; `reboot` at the kernel shell then netboots the new build in about ten seconds.
- `make console` attaches an interactive serial session (Ctrl-] detaches).
- `make board-test [TEST=name]` runs the QEMU test tiers on the board over serial (`tools/board_test.py`).

Serial uses a local TCP bridge: `socat` exposes the USB-UART adapter on `127.0.0.1:5555`, and `tools/serial_mux.py` fans that single connection out to local clients on port 5556 so automation and an interactive console can share it. `make console` starts the mux if needed and attaches through it. Only one client may talk to the raw bridge at a time -- multiple clients race for received bytes. Set `SERIAL_UPSTREAM_HOST` when the bridge runs on another host; the native default uses loopback.

## Reset and Watchdog
SBI system reset does not work on this board: OpenSBI's reset path talks to the AXP15060 PMIC over I2C, and U-Boot gates those clocks off at EFI handoff, so the call fails. The kernel instead reboots by arming the hardware watchdog (an SP805-style block in `riscv64/platforms/jh7110/watchdog.cpp`) with an immediate timeout. The same watchdog runs all the time with a 60 s timeout and a feeder thread, so a hang or panic resets the board and netboots again without intervention. The power button is needed only after a true power cut; the PMIC's configuration is volatile and cannot be fixed in firmware.

## Memory
The vendor U-Boot clamps `ram_top` to 4 GiB and reports the DRAM above it as EFI boot-services data: never offered to EFI allocations, but never reported free either. Limine passes that through as bootloader-reclaimable memory, which the kernel otherwise leaves alone because Limine's own data lives in that class. The board reports the 4 GiB line through `kernel::platform::firmware_fenced_memory_base()`, and the Limine boot code hands any reclaimable memory above it to the page pool, so the 4 GiB board sees its full DRAM (the top gigabyte at 0x100000000). The firmware DTB is no help here: its `/memory` node describes 2 GiB regardless of the fitted DRAM.

## Serial Console
Use UART0 at 115200 baud for kernel logs, crash reports, and the interactive shell. Netboot leaves display shutdown to U-Boot.

## UART Quirks
The 16550 driver originally failed the board's loopback self-test because it read the echoed byte without waiting (instant only in emulators), and wrote the line-control register while U-Boot's transmit FIFO was still draining, which the DesignWare UART rejects. Both are fixed in `core/drivers/uart_16550.cpp`; keep them in mind when touching that driver.
