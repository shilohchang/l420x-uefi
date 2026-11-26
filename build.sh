#!/usr/bin/env bash
# Build everything that goes on the USB stick:
#
#   artifacts/usb/startup.nsh
#   artifacts/usb/EFI/BOOT/tools/AcpiTableDxe.efi
#   artifacts/usb/EFI/BOOT/tools/KirinAcpiLoader.efi
#   artifacts/usb/EFI/BOOT/tools/KirinGopPin.efi
#   artifacts/usb/EFI/BOOT/tools/KirinEbsGuard.efi
#   artifacts/usb/EFI/BOOT/tools/KirinBoot.efi
#
# Needs: an EDK II checkout at ./edk2 (or EDK2=/path), BaseTools built,
# iasl (acpica-tools) and an AArch64 cross compiler.
#
# Environment:
#   EDK2       EDK II checkout           (default: ./edk2)
#   TOOLCHAIN  EDK II tool chain tag      (default: GCC; CLANGDWARF also works)
#   TARGET     RELEASE or DEBUG           (default: RELEASE)
set -Eeuo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EDK2="$(cd "${EDK2:-$ROOT/edk2}" 2>/dev/null && pwd)" || { echo "No EDK II checkout at ${EDK2:-$ROOT/edk2}" >&2; exit 1; }
TOOLCHAIN="${TOOLCHAIN:-GCC}"
TARGET="${TARGET:-RELEASE}"
OUT="$ROOT/artifacts/usb"
TOOLS="$OUT/EFI/BOOT/tools"

[[ -f "$EDK2/edksetup.sh" ]] || { echo "$EDK2 is not an EDK II checkout" >&2; exit 1; }
command -v iasl >/dev/null || { echo "iasl not found (apt install acpica-tools)" >&2; exit 1; }

# 1. ACPI tables -> uefi/KirinAcpiLoader/EmbeddedTables.h
GEN="$ROOT/artifacts/acpi"
mkdir -p "$GEN"
iasl -p "$GEN/dsdt" "$ROOT/acpi/dsdt.asl" >/dev/null
python3 "$ROOT/acpi/tables.py" "$GEN/dsdt.aml" "$ROOT/uefi/KirinAcpiLoader/EmbeddedTables.h"

# 2. EDK II environment
export WORKSPACE="$EDK2"
export PACKAGES_PATH="$EDK2:$ROOT"
export PYTHON_COMMAND="${PYTHON_COMMAND:-python3}"
export GCC_AARCH64_PREFIX="${GCC_AARCH64_PREFIX:-aarch64-linux-gnu-}"
cd "$EDK2"
set +u; source edksetup.sh >/dev/null; set -u

# 3. Stock AcpiTableDxe (provides the ACPI table protocol) and our modules
build -a AARCH64 -t "$TOOLCHAIN" -b "$TARGET" -p MdeModulePkg/MdeModulePkg.dsc \
      -m MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf
build -a AARCH64 -t "$TOOLCHAIN" -b "$TARGET" -p uefi/Kirin.dsc

# 4. Collect
rm -rf "$OUT"
mkdir -p "$TOOLS"
cp "$EDK2/Build/MdeModule/${TARGET}_${TOOLCHAIN}/AARCH64/AcpiTableDxe.efi" "$TOOLS/"
for m in KirinAcpiLoader KirinGopPin KirinEbsGuard KirinBoot; do
  cp "$EDK2/Build/Kirin/${TARGET}_${TOOLCHAIN}/AARCH64/$m.efi" "$TOOLS/"
done
cp "$ROOT/startup.nsh" "$OUT/"

echo
echo "Copy the contents of $OUT to the root of the USB stick:"
(cd "$OUT" && find . -type f | sort | sed 's|^\./|  |')
