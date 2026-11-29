# L420X UEFI

Boots Windows on the Huawei QingYun L420X (Kirin 9000C) from a USB stick or
Windows EFI partition. Nothing in the stock firmware is changed: a single
all-in-one `\EFI\BOOT\BOOTAA64.EFI` bundles all EFI drivers, ACPI tables, and a
built-in UEFI Shell fallback (`ESC`), displays a persistent `L420X WINDOWS
BOOTLOADER` status window, and launches Windows `bootmgfw.efi` directly.
Current state: [docs/STATUS.md](docs/STATUS.md).

## Layout

```
build.sh               builds the all-in-one BOOTAA64.EFI
startup.nsh            legacy UEFI shell boot script (kept for reference)
acpi/
  dsdt.asl             DSDT: CPUs, USB
  tables.py            builds FADT/MADT/GTDT, embeds all tables for KirinAcpiLoader
uefi/
  Kirin.dsc            EDK II platform file for the core modules below
  KirinLauncher.dsc    EDK II platform file for the all-in-one BOOTAA64.EFI
  pack_payload.py      embeds built .efi modules + Shell into KirinLauncher
  KirinLauncher/       all-in-one BOOTAA64.EFI with live status window & ESC shell
  KirinAcpiLoader/     installs the ACPI tables
  KirinGopPin/         pins the display to one BGR framebuffer
  KirinEbsGuard/       ExitBootServices hand-off: panel/USB stay alive,
                       secondary-CPU EL2 fix, I2C bus hand-off
  KirinBoot/           legacy standalone chainloader (kept for reference)
docs/STATUS.md         what works, partitions, findings
```

## Boot sequence

`\EFI\BOOT\BOOTAA64.EFI` (`KirinLauncher`) runs everything in one binary:

| Step | Embedded module | What it does |
|---|---|---|
| 1 | `KirinGopPin.efi` | resident: pins one fixed BGRX framebuffer, opens `L420X WINDOWS BOOTLOADER` window |
| 2 | `AcpiTableDxe.efi` | stock EDK II driver: provides the ACPI table protocol |
| 3 | `KirinAcpiLoader.efi` | installs DSDT, FADT, MADT, GTDT |
| 4 | `KirinEbsGuard.efi` | resident: hooks ExitBootServices |
| 5 | `Shell.efi` (on `ESC`) | optional built-in UEFI Shell (press `ESC` during 1.5 s window or on error) |
| 6 | Windows `bootmgfw.efi` | searches `\EFI\Microsoft\Boot\bootmgfw.efi` (with `\EFI\BOOT\bootmgfw.efi`, `\bootmgfw.efi`, `\EFI\BOOT\pe.efi` fallback) and starts it |

## Building (Linux / WSL)

Requirements: EDK II at commit `b9d8871d3432048a47371e39f5b7413a40e4a774`
(unmodified, with submodules and BaseTools built), `iasl` (acpica-tools),
`aarch64-linux-gnu-gcc`, Python 3.

```bash
git clone https://github.com/tianocore/edk2.git
cd edk2 && git checkout b9d8871d3432048a47371e39f5b7413a40e4a774
git submodule update --init && make -C BaseTools && cd ..
bash build.sh
```

`edk2` may also be a symlink, or set `EDK2=/path/to/edk2`. `TOOLCHAIN`
(default `GCC`) and `TARGET` (default `RELEASE`) can be overridden.

Output, laid out like the USB stick:

```
artifacts/usb/EFI/BOOT/BOOTAA64.EFI
```

Copy it to the root of the USB stick (replacing `\EFI\BOOT\BOOTAA64.EFI`).
Windows `bootmgfw.efi` and the Windows image are not part of this repository.

To change the ACPI tables, edit `acpi/dsdt.asl` (devices) or `acpi/tables.py`
(CPUs, interrupt controller, timers) and run `build.sh` again.

## Older experiments

Diagnostic programs, probes and earlier versions of every component
(GOP V2-V5, EbsGuard 1-2, ACPI V1-V4, GIC/PSCI probes, ...) were
removed from the tree to keep it readable. They are still in the Git history
up to commit `6853174`.
