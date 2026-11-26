@echo -off
# L420X boot script. Put it in the root of the USB stick, together with
#   \EFI\BOOT\tools\AcpiTableDxe.efi, KirinAcpiLoader.efi, KirinGopPin.efi,
#                    KirinEbsGuard.efi, KirinBoot.efi   (from build.sh)
#   \EFI\BOOT\pe.efi   copy of the Windows boot manager (bootmgfw.efi)
# Always start from a cold boot.

set -v kirinfs none
for %i in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19
  if exist fs%i:\EFI\BOOT\tools\KirinBoot.efi then
    set -v kirinfs fs%i:
  endif
endfor
if %kirinfs% == none then
  echo ERROR: no volume with \EFI\BOOT\tools\KirinBoot.efi found
  goto END
endif
echo INFO: using %kirinfs%
%kirinfs%

if not exist \EFI\BOOT\tools\AcpiTableDxe.efi then
  echo ERROR: \EFI\BOOT\tools\AcpiTableDxe.efi missing
  goto END
endif
if not exist \EFI\BOOT\tools\KirinAcpiLoader.efi then
  echo ERROR: \EFI\BOOT\tools\KirinAcpiLoader.efi missing
  goto END
endif
if not exist \EFI\BOOT\tools\KirinGopPin.efi then
  echo ERROR: \EFI\BOOT\tools\KirinGopPin.efi missing
  goto END
endif
if not exist \EFI\BOOT\tools\KirinEbsGuard.efi then
  echo ERROR: \EFI\BOOT\tools\KirinEbsGuard.efi missing
  goto END
endif
if not exist \EFI\BOOT\pe.efi then
  echo ERROR: \EFI\BOOT\pe.efi missing (copy of bootmgfw.efi that KirinBoot starts)
  goto END
endif

load \EFI\BOOT\tools\AcpiTableDxe.efi
\EFI\BOOT\tools\KirinAcpiLoader.efi
if not %lasterror% == 0 then
  echo ERROR: ACPI install failed - cold boot and retry
  goto END
endif

load -nc \EFI\BOOT\tools\KirinGopPin.efi
load -nc \EFI\BOOT\tools\KirinEbsGuard.efi
\EFI\BOOT\tools\KirinBoot.efi
:END
