# L420X UEFI

Boots Windows on the Huawei QingYun L420X (Kirin 9000C) from a USB stick.
Nothing in the stock firmware is changed: a UEFI shell script loads a few EFI
programs that add ACPI tables and fix the hand-off, then starts the Windows
boot manager. Current state: [docs/STATUS.md](docs/STATUS.md).

## Layout

```
startup.nsh            USB boot script (UEFI shell)
build.sh               builds everything for the USB stick
acpi/
  dsdt.asl             DSDT: CPUs, USB
  tables.py            builds FADT/MADT/GTDT, embeds all tables for KirinAcpiLoader
uefi/
  Kirin.dsc            EDK II platform file for the modules below
  KirinAcpiLoader/     installs the ACPI tables
  KirinGopPin/         pins the display to one BGR framebuffer
  KirinEbsGuard/       ExitBootServices hand-off: panel/USB stay alive,
                       secondary-CPU EL2 fix, I2C bus hand-off
  KirinBoot/           starts \EFI\BOOT\pe.efi, status panel and boot log
docs/STATUS.md         what works, partitions, findings
```

## Boot sequence

`startup.nsh` runs, in this order:

| Step | File | What it does |
|---|---|---|
| 1 | `AcpiTableDxe.efi` | stock EDK II driver, provides the ACPI table protocol |
| 2 | `KirinAcpiLoader.efi` | installs DSDT, FADT, MADT, GTDT |
| 3 | `KirinGopPin.efi` | resident: one fixed BGRX framebuffer for Windows |
| 4 | `KirinEbsGuard.efi` | resident: hooks ExitBootServices |
| 5 | `KirinBoot.efi` | starts `\EFI\BOOT\pe.efi` (copy of `bootmgfw.efi`) |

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
artifacts/usb/startup.nsh
artifacts/usb/EFI/BOOT/tools/AcpiTableDxe.efi
artifacts/usb/EFI/BOOT/tools/KirinAcpiLoader.efi
artifacts/usb/EFI/BOOT/tools/KirinGopPin.efi
artifacts/usb/EFI/BOOT/tools/KirinEbsGuard.efi
artifacts/usb/EFI/BOOT/tools/KirinBoot.efi
```

Copy it to the root of the USB stick. `\EFI\BOOT\pe.efi` (the Windows boot
manager) and the Windows image are not part of this repository.

To change the ACPI tables, edit `acpi/dsdt.asl` (devices) or `acpi/tables.py`
(CPUs, interrupt controller, timers) and run `build.sh` again.

## Older experiments

Diagnostic programs, probes and earlier versions of every component
(GOP V2-V5, EbsGuard 1-2, ACPI V1-V4, GIC/PSCI probes, ...) were
removed from the tree to keep it readable. They are still in the Git history
up to commit `6853174`.
