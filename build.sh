#!/usr/bin/env bash
# Build the all-in-one BOOTAA64.EFI that goes on the USB stick / Windows ESP:
#
#   artifacts/usb/EFI/BOOT/BOOTAA64.EFI
#
# It embeds AcpiTableDxe, KirinAcpiLoader, KirinGopPin, KirinEbsGuard and the
# EDK II UEFI Shell (entered via ESC or on boot error), then directly launches
# Windows bootmgfw.efi.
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
BOOTDIR="$OUT/EFI/BOOT"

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

# 3. Build stock AcpiTableDxe, stock UEFI Shell, and our Kirin modules
# Clear Kirin/KirinLauncher cache so switching between repos never mixes ACPI tables.
rm -rf "$EDK2/Build/Kirin" "$EDK2/Build/KirinLauncher"
build -a AARCH64 -t "$TOOLCHAIN" -b "$TARGET" -p MdeModulePkg/MdeModulePkg.dsc \
      -m MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf
build -a AARCH64 -t "$TOOLCHAIN" -b "$TARGET" -p ShellPkg/ShellPkg.dsc \
      -m ShellPkg/Application/Shell/Shell.inf
build -a AARCH64 -t "$TOOLCHAIN" -b "$TARGET" -p uefi/Kirin.dsc

# 4. Pack all payloads into uefi/KirinLauncher/EmbeddedPayload.h and build BOOTAA64.EFI
ACPIDXE="$EDK2/Build/MdeModule/${TARGET}_${TOOLCHAIN}/AARCH64/AcpiTableDxe.efi"
SHELL_EFI="$EDK2/Build/Shell/${TARGET}_${TOOLCHAIN}/AARCH64/Shell_7C04A583-9E3E-4f1c-AD65-E05268D0B4D1.efi"
if [[ ! -f "$SHELL_EFI" ]]; then
  SHELL_EFI="$EDK2/Build/Shell/${TARGET}_${TOOLCHAIN}/AARCH64/Shell.efi"
fi
KIRIN_OUT="$EDK2/Build/Kirin/${TARGET}_${TOOLCHAIN}/AARCH64"

python3 "$ROOT/uefi/pack_payload.py" "$ROOT/uefi/KirinLauncher/EmbeddedPayload.h" \
  "kAcpiTableDxe=$ACPIDXE" \
  "kKirinAcpiLoader=$KIRIN_OUT/KirinAcpiLoader.efi" \
  "kKirinGopPin=$KIRIN_OUT/KirinGopPin.efi" \
  "kKirinEbsGuard=$KIRIN_OUT/KirinEbsGuard.efi" \
  "kUefiShell=$SHELL_EFI"

build -a AARCH64 -t "$TOOLCHAIN" -b "$TARGET" -p uefi/KirinLauncher.dsc

# 5. Collect single-file output
rm -rf "$OUT"
mkdir -p "$BOOTDIR"
cp "$EDK2/Build/KirinLauncher/${TARGET}_${TOOLCHAIN}/AARCH64/KirinLauncher.efi" "$BOOTDIR/BOOTAA64.EFI"

echo
echo "Copy the contents of $OUT to the root of the USB stick (or Windows ESP):"
(cd "$OUT" && find . -type f | sort | sed 's|^\./|  |')
ls -lh "$BOOTDIR/BOOTAA64.EFI"
