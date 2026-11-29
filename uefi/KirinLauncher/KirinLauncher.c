/** KirinLauncher - All-in-one BOOTAA64.EFI for Huawei QingYun L420X (Kirin 9000C).

  Packs and orchestrates the full boot sequence in a single EFI binary:
    1. KirinGopPin      (resident UEFI driver - pins BGRX framebuffer)
    2. AcpiTableDxe     (resident DXE driver  - publishes ACPI table protocol)
    3. KirinAcpiLoader  (UEFI application     - installs DSDT/FADT/MADT/GTDT)
    4. KirinEbsGuard    (resident UEFI driver - ExitBootServices hand-off)
    5. Built-in Shell   (embedded UEFI Shell  - entered on ESC or boot failure)
    6. Windows Boot Mgr (bootmgfw.efi         - direct chainload)

  Publishes KIRIN_BOOT_UI_STATE via a UEFI protocol so KirinEbsGuard redraws
  the SAME unified 10-step "L420X WINDOWS BOOTLOADER" window (Stage 1 + Stage 2)
  after Windows draws its boot logo.
**/
#include <Uefi.h>
#include <Guid/Acpi.h>
#include <Guid/FileInfo.h>
#include <Protocol/AcpiTable.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/DevicePath.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiRuntimeServicesTableLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DevicePathLib.h>
#include <Library/PrintLib.h>
#include "../KirinBootUi.h"
#include "EmbeddedPayload.h"

#define SHELL_WAIT_MS  1500U
#define POLL_STEP_MS   50U

typedef struct {
  MEMMAP_DEVICE_PATH        MemMap;
  EFI_DEVICE_PATH_PROTOCOL  End;
} EMBEDDED_MEM_DP;

STATIC EFI_GUID             mKirinBootUiGuid = KIRIN_BOOT_UI_PROTOCOL_GUID;
STATIC KIRIN_BOOT_UI_STATE  *mUiState        = NULL;

// ---- boot log & console capture ----

STATIC EFI_FILE_PROTOCOL  *mLogFile         = NULL;
STATIC EFI_HANDLE         mDeviceHandle     = NULL;
STATIC BOOLEAN            mLogWriteFailed   = FALSE;
STATIC BOOLEAN            mAcpiFound        = FALSE;

STATIC CHAR8              mLog[64 * 1024];
STATIC UINTN              mLogUsed          = 0;
STATIC UINTN              mLogWritten       = 0;

STATIC EFI_TEXT_STRING    mOrigOutputString = NULL;
STATIC BOOLEAN            mConCaptured      = FALSE;

STATIC VOID
LogAppend (
  IN CONST CHAR8  *Buf,
  IN UINTN        Len
  )
{
  if (Len > sizeof (mLog) - mLogUsed) {
    return;
  }
  CopyMem (mLog + mLogUsed, Buf, Len);
  mLogUsed += Len;
}

STATIC VOID
LogAsciiLine (
  IN CONST CHAR8  *Line
  )
{
  UINTN  Len = AsciiStrLen (Line);
  LogAppend (Line, Len);
  LogAppend ("\r\n", 2);
}

STATIC VOID
FlushLog (
  VOID
  )
{
  UINTN  Len = mLogUsed - mLogWritten;
  if (mLogFile == NULL || Len == 0) {
    return;
  }
  if (EFI_ERROR (mLogFile->Write (mLogFile, &Len, mLog + mLogWritten)) ||
      EFI_ERROR (mLogFile->Flush (mLogFile))) {
    mLogWriteFailed = TRUE;
  }
  mLogWritten = mLogUsed;
}

STATIC VOID
Trace (
  IN CONST CHAR8  *Tag,
  IN EFI_STATUS   Status
  )
{
  CHAR8  Buf[192];
  UINTN  Len = AsciiSPrint (Buf, sizeof (Buf), "[KirinLauncher] %a status=0x%lx\r\n", Tag, (UINT64)Status);
  LogAppend (Buf, Len);
}

STATIC VOID
TraceValue (
  IN CONST CHAR8  *Tag,
  IN UINT64       V1,
  IN UINT64       V2
  )
{
  CHAR8  Buf[192];
  UINTN  Len = AsciiSPrint (Buf, sizeof (Buf), "[KirinLauncher] %a 0x%lx 0x%lx\r\n", Tag, V1, V2);
  LogAppend (Buf, Len);
}

STATIC EFI_STATUS
EFIAPI
CapturedOutputString (
  IN EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL  *This,
  IN CHAR16                           *String
  )
{
  CHAR8  Buf[128];
  UINTN  N = 0;

  if (String == NULL) {
    return EFI_SUCCESS;
  }
  while (*String != 0) {
    CHAR16  Ch = *String++;
    Buf[N++] = (Ch < 0x80) ? (CHAR8)Ch : '?';
    if (N == sizeof (Buf)) {
      LogAppend (Buf, N);
      N = 0;
    }
  }
  if (N != 0) {
    LogAppend (Buf, N);
  }
  return EFI_SUCCESS;
}

STATIC VOID
BeginConsoleCapture (
  VOID
  )
{
  if (!mConCaptured && gST->ConOut != NULL && gST->ConOut->OutputString != NULL) {
    mOrigOutputString         = gST->ConOut->OutputString;
    gST->ConOut->OutputString = CapturedOutputString;
    mConCaptured              = TRUE;
  }
}

STATIC VOID
EndConsoleCapture (
  VOID
  )
{
  if (mConCaptured && gST->ConOut != NULL && mOrigOutputString != NULL) {
    gST->ConOut->OutputString = mOrigOutputString;
    mConCaptured              = FALSE;
  }
}

STATIC EFI_STATUS
OpenLog (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS                       S;
  EFI_LOADED_IMAGE_PROTOCOL        *Li;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs;
  EFI_FILE_PROTOCOL                *Root = NULL, *Efi = NULL, *Boot = NULL, *Logs = NULL;

  S = gBS->HandleProtocol (ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Li);
  if (EFI_ERROR (S)) {
    return S;
  }
  mDeviceHandle = Li->DeviceHandle;
  if (mDeviceHandle == NULL) {
    return EFI_NOT_FOUND;
  }
  S = gBS->HandleProtocol (mDeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR (S)) {
    return S;
  }
  S = Fs->OpenVolume (Fs, &Root);
  if (EFI_ERROR (S)) {
    return S;
  }
  S = Root->Open (Root, &Efi, L"EFI", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, EFI_FILE_DIRECTORY);
  if (EFI_ERROR (S)) {
    goto Done;
  }
  S = Efi->Open (Efi, &Boot, L"BOOT", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, EFI_FILE_DIRECTORY);
  if (EFI_ERROR (S)) {
    goto Done;
  }
  S = Boot->Open (Boot, &Logs, L"logs", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, EFI_FILE_DIRECTORY);
  if (EFI_ERROR (S)) {
    goto Done;
  }
  S = Logs->Open (Logs, &mLogFile, L"KIRINBOOT.TXT", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
  if (!EFI_ERROR (S)) {
    S = mLogFile->SetPosition (mLogFile, MAX_UINT64);
  }
Done:
  if (Logs != NULL) { Logs->Close (Logs); }
  if (Boot != NULL) { Boot->Close (Boot); }
  if (Efi  != NULL) { Efi->Close (Efi); }
  if (Root != NULL) { Root->Close (Root); }
  return S;
}

STATIC VOID
DumpAcpi (
  VOID
  )
{
  UINTN  I;
  for (I = 0; I < gST->NumberOfTableEntries; ++I) {
    EFI_CONFIGURATION_TABLE  *T = &gST->ConfigurationTable[I];
    if (CompareGuid (&T->VendorGuid, &gEfiAcpi20TableGuid)) {
      TraceValue ("ACPI_20_RSDP", (UINTN)T->VendorTable, 0);
      mAcpiFound = TRUE;
    }
    if (CompareGuid (&T->VendorGuid, &gEfiAcpi10TableGuid)) {
      TraceValue ("ACPI_10_RSDP", (UINTN)T->VendorTable, 0);
    }
  }
}

STATIC VOID
DumpGop (
  VOID
  )
{
  EFI_STATUS  S;
  EFI_HANDLE  *Handles = NULL;
  UINTN       Count = 0, I;

  S = gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &Count, &Handles);
  Trace ("LocateAllGOP", S);
  if (EFI_ERROR (S)) {
    return;
  }
  TraceValue ("GOP_Count", Count, 0);
  for (I = 0; I < Count; ++I) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL  *Gop = NULL;
    S = gBS->HandleProtocol (Handles[I], &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop);
    if (EFI_ERROR (S) || Gop == NULL || Gop->Mode == NULL || Gop->Mode->Info == NULL) {
      continue;
    }
    TraceValue ("GOP_Resolution", Gop->Mode->Info->HorizontalResolution, Gop->Mode->Info->VerticalResolution);
    TraceValue ("GOP_PixelFormat_Stride", Gop->Mode->Info->PixelFormat, Gop->Mode->Info->PixelsPerScanLine);
    TraceValue ("GOP_FB_Base_Size", Gop->Mode->FrameBufferBase, Gop->Mode->FrameBufferSize);
  }
  if (Handles != NULL) {
    FreePool (Handles);
  }
}

STATIC VOID
DumpMemoryMap (
  VOID
  )
{
  EFI_STATUS             S;
  EFI_MEMORY_DESCRIPTOR  *Map = NULL, *D;
  UINTN                  Size = 0, Key = 0, DescSize = 0, Count = 0, I;
  UINT32                 Version = 0;

  S = gBS->GetMemoryMap (&Size, Map, &Key, &DescSize, &Version);
  if (S != EFI_BUFFER_TOO_SMALL || DescSize < sizeof (EFI_MEMORY_DESCRIPTOR)) {
    return;
  }
  Size += 16 * DescSize + 4096;
  Map = AllocatePool (Size);
  if (Map == NULL) {
    return;
  }
  S = gBS->GetMemoryMap (&Size, Map, &Key, &DescSize, &Version);
  if (!EFI_ERROR (S) && DescSize != 0) {
    Count = Size / DescSize;
    TraceValue ("MemoryMap_Count_Version", Count, Version);
    for (I = 0; I < Count; ++I) {
      D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + I * DescSize);
      if ((D->Attribute & EFI_MEMORY_RUNTIME) ||
          (D->PhysicalStart <= 0x51DD0000ULL &&
           D->NumberOfPages > 0 &&
           (0x51DD0000ULL - D->PhysicalStart) / 4096 < D->NumberOfPages)) {
        TraceValue ("MAP_Type_Addr", D->Type, D->PhysicalStart);
        TraceValue ("MAP_Pages_Attrs", D->NumberOfPages, D->Attribute);
      }
    }
  }
  FreePool (Map);
}

// ---- unified status panel (10 steps: 01-05 pre-boot, 06-10 hand-off) ----

STATIC UINT32  *mFb    = NULL;
STATIC UINT32  mW      = 0;
STATIC UINT32  mH      = 0;
STATIC UINT32  mStride = 0;

STATIC CONST CHAR8  mGlyphOrder[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:.-/";
STATIC CONST UINT8  mGlyph[][7] = {
  { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },   // space
  { 0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 },   // A
  { 0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E },   // B
  { 0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E },   // C
  { 0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E },   // D
  { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F },   // E
  { 0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10 },   // F
  { 0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F },   // G
  { 0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11 },   // H
  { 0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E },   // I
  { 0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C },   // J
  { 0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11 },   // K
  { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F },   // L
  { 0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11 },   // M
  { 0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11 },   // N
  { 0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E },   // O
  { 0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10 },   // P
  { 0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D },   // Q
  { 0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11 },   // R
  { 0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E },   // S
  { 0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04 },   // T
  { 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E },   // U
  { 0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04 },   // V
  { 0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11 },   // W
  { 0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11 },   // X
  { 0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04 },   // Y
  { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F },   // Z
  { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E },   // 0
  { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E },   // 1
  { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F },   // 2
  { 0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E },   // 3
  { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 },   // 4
  { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E },   // 5
  { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E },   // 6
  { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },   // 7
  { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E },   // 8
  { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C },   // 9
  { 0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00 },   // :
  { 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x06 },   // .
  { 0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00 },   // -
  { 0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10 },   // /
};

STATIC VOID
CopyAsciiFit (
  OUT CHAR8        *Dst,
  IN  UINTN        DstSize,
  IN  CONST CHAR8  *Src
  )
{
  UINTN  I = 0;
  if (DstSize == 0) {
    return;
  }
  while (I + 1 < DstSize && Src[I] != 0) {
    Dst[I] = Src[I];
    I++;
  }
  Dst[I] = 0;
}

STATIC VOID
FillRect (
  IN UINT32  X,
  IN UINT32  Y,
  IN UINT32  W,
  IN UINT32  H,
  IN UINT32  Colour
  )
{
  UINT32  Yy, *Row;
  UINT64  Ctr;
  UINTN   Line, Addr, End;

  if (mFb == NULL || W == 0 || H == 0 || X + W > mW || Y + H > mH) {
    return;
  }
  __asm__ __volatile__ ("mrs %0, ctr_el0" : "=r" (Ctr));
  Line = (UINTN)4 << ((Ctr >> 16) & 0xF);
  for (Yy = Y; Yy < Y + H; Yy++) {
    Row = mFb + (UINTN)Yy * mStride + X;
    SetMem32 (Row, (UINTN)W * 4, Colour);
    End = (UINTN)Row + (UINTN)W * 4;
    for (Addr = (UINTN)Row & ~(Line - 1); Addr < End; Addr += Line) {
      __asm__ __volatile__ ("dc cvac, %0" : : "r" (Addr));
    }
  }
  __asm__ __volatile__ ("dsb sy");
}

STATIC VOID
DrawText (
  IN UINT32       X,
  IN UINT32       Y,
  IN CONST CHAR8  *Text,
  IN UINT32       Colour
  )
{
  UINT32  G, R, C;

  for ( ; *Text != 0; Text++, X += KIRIN_UI_CELL_W) {
    for (G = 0; mGlyphOrder[G] != 0 && mGlyphOrder[G] != *Text; G++) {
    }
    if (mGlyphOrder[G] == 0) {
      G = 0;
    }
    for (R = 0; R < 7; R++) {
      for (C = 0; C < 5; C++) {
        if ((mGlyph[G][R] & (0x10U >> C)) != 0) {
          FillRect (X + C * KIRIN_UI_SCALE, Y + R * KIRIN_UI_SCALE, KIRIN_UI_SCALE, KIRIN_UI_SCALE, Colour);
        }
      }
    }
  }
}

STATIC VOID
AppendNum (
  IN OUT CHAR8  *Buf,
  IN     UINTN  Value
  )
{
  CHAR8  Tmp[24];
  UINTN  N = 0;

  while (*Buf != 0) { Buf++; }
  do {
    Tmp[N++] = (CHAR8)('0' + Value % 10);
    Value /= 10;
  } while (Value != 0 && N < sizeof (Tmp));
  while (N != 0) { *Buf++ = Tmp[--N]; }
  *Buf = 0;
}

STATIC VOID
AppendStr (
  IN OUT CHAR8        *Buf,
  IN     CONST CHAR8  *Str
  )
{
  while (*Buf != 0) { Buf++; }
  while (*Str != 0) { *Buf++ = *Str++; }
  *Buf = 0;
}

STATIC VOID
StatusLine (
  IN UINT32       Row,
  IN CONST CHAR8  *What,
  IN CONST CHAR8  *Result,
  IN UINT32       Colour
  )
{
  UINT32  Y = KIRIN_PANEL_Y + 56 + Row * KIRIN_UI_LINE_H;

  if (mUiState != NULL && Row < KIRIN_UI_TOTAL_STEPS) {
    CopyAsciiFit (mUiState->Rows[Row].Label, sizeof (mUiState->Rows[Row].Label), What);
    CopyAsciiFit (mUiState->Rows[Row].Result, sizeof (mUiState->Rows[Row].Result), Result);
    mUiState->Rows[Row].Colour = Colour;
    mUiState->Rows[Row].Used   = TRUE;
  }

  FillRect (KIRIN_PANEL_X + 8, Y, KIRIN_PANEL_W - 16, KIRIN_UI_LINE_H - 2, KIRIN_UI_COL_BG);
  DrawText (KIRIN_PANEL_X + 20, Y + 3, What, KIRIN_UI_COL_TEXT);
  DrawText (KIRIN_PANEL_X + 20 + 27 * KIRIN_UI_CELL_W, Y + 3, Result, Colour);
}

STATIC VOID
FooterHint (
  IN CONST CHAR8  *Hint,
  IN UINT32       Colour
  )
{
  UINT32  Y = KIRIN_PANEL_Y + 382;

  FillRect (KIRIN_PANEL_X + 8, Y, KIRIN_PANEL_W - 16, KIRIN_UI_LINE_H - 2, KIRIN_UI_COL_BG);
  DrawText (KIRIN_PANEL_X + 20, Y + 3, Hint, Colour);
}

STATIC VOID
ProgressBar (
  IN UINT32  Done,
  IN UINT32  Colour
  )
{
  UINT32  X = KIRIN_PANEL_X + 20, Y = KIRIN_PANEL_Y + 422, W = KIRIN_PANEL_W - 40, H = 26, I, Seg;

  if (mUiState != NULL) {
    mUiState->CompletedSteps = Done;
  }
  Seg = W / KIRIN_UI_TOTAL_STEPS;
  for (I = 0; I < KIRIN_UI_TOTAL_STEPS; I++) {
    FillRect (X + I * Seg, Y, Seg - 6, H, I < Done ? Colour : KIRIN_UI_COL_DIM);
  }
}

STATIC BOOLEAN
PanelInit (
  VOID
  )
{
  EFI_HANDLE                    *Handles = NULL;
  UINTN                         Count = 0, I;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *G = NULL;

  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &Count, &Handles))) {
    return FALSE;
  }
  for (I = 0; I < Count; I++) {
    G = NULL;
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiGraphicsOutputProtocolGuid, (VOID **)&G)) &&
        G != NULL && G->Mode != NULL && G->Mode->Info != NULL && G->Mode->FrameBufferBase != 0 &&
        G->Mode->Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
      mFb     = (UINT32 *)(UINTN)G->Mode->FrameBufferBase;
      mW      = G->Mode->Info->HorizontalResolution;
      mH      = G->Mode->Info->VerticalResolution;
      mStride = G->Mode->Info->PixelsPerScanLine;
      break;
    }
  }
  FreePool (Handles);
  if (mFb == NULL || mW < KIRIN_PANEL_X + KIRIN_PANEL_W + 8 || mH < KIRIN_PANEL_Y + KIRIN_PANEL_H + 8) {
    mFb = NULL;
    return FALSE;
  }

  // Clear the entire pinned framebuffer cleanly (wipes firmware text & GopPin's self-test bar).
  FillRect (0, 0, mW, mH, 0);

  // Draw unified window frame, title, dividers, and pending Stage-2 rows.
  FillRect (KIRIN_PANEL_X - 2, KIRIN_PANEL_Y - 2, KIRIN_PANEL_W + 4, KIRIN_PANEL_H + 4, KIRIN_UI_COL_BORDER);
  FillRect (KIRIN_PANEL_X, KIRIN_PANEL_Y, KIRIN_PANEL_W, KIRIN_PANEL_H, KIRIN_UI_COL_BG);
  DrawText (KIRIN_PANEL_X + 20, KIRIN_PANEL_Y + 18, "L420X WINDOWS BOOTLOADER", KIRIN_UI_COL_TEXT);
  FillRect (KIRIN_PANEL_X + 16, KIRIN_PANEL_Y + 46, KIRIN_PANEL_W - 32, 2, KIRIN_UI_COL_DIV);
  FillRect (KIRIN_PANEL_X + 16, KIRIN_PANEL_Y + 368, KIRIN_PANEL_W - 32, 2, KIRIN_UI_COL_DIV);

  StatusLine (5, "06 EXIT BOOT SERVICES", "PENDING", KIRIN_UI_COL_DIM);
  StatusLine (6, "07 FIRMWARE HANDLERS", "PENDING", KIRIN_UI_COL_DIM);
  StatusLine (7, "08 CPU EL2 PATCH", "PENDING", KIRIN_UI_COL_DIM);
  StatusLine (8, "09 FIRMWARE EXIT", "PENDING", KIRIN_UI_COL_DIM);
  StatusLine (9, "10 INPUT BUS HAND-OFF", "PENDING", KIRIN_UI_COL_DIM);

  FooterHint ("PRESS ESC FOR UEFI SHELL", KIRIN_UI_COL_HINT);
  ProgressBar (0, KIRIN_UI_COL_OK);
  return TRUE;
}

STATIC VOID
CursorBelowPanel (
  VOID
  )
{
  UINTN  Cols = 0, Rows = 0;
  if (mFb == NULL || gST->ConOut == NULL || gST->ConOut->Mode == NULL) {
    return;
  }
  if (EFI_ERROR (gST->ConOut->QueryMode (gST->ConOut, (UINTN)gST->ConOut->Mode->Mode, &Cols, &Rows))) {
    return;
  }
  if (Rows > 36) {
    gST->ConOut->SetCursorPosition (gST->ConOut, 6, 34);
  }
}

// ---- embedded PE image loader ----

STATIC EFI_STATUS
LoadAndStartMemImage (
  IN EFI_HANDLE    ParentImageHandle,
  IN CONST CHAR8   *Name,
  IN CONST UINT8   *Buffer,
  IN UINTN         Size,
  IN CONST CHAR16  *LoadOptions OPTIONAL
  )
{
  EFI_STATUS                 S;
  EFI_HANDLE                 Child = NULL;
  EFI_LOADED_IMAGE_PROTOCOL  *ChildLi = NULL;
  EMBEDDED_MEM_DP            Dp;
  UINTN                      ExitDataSize = 0;
  CHAR16                     *ExitData = NULL;

  Dp.MemMap.Header.Type      = HARDWARE_DEVICE_PATH;
  Dp.MemMap.Header.SubType   = HW_MEMMAP_DP;
  Dp.MemMap.Header.Length[0] = (UINT8)sizeof (MEMMAP_DEVICE_PATH);
  Dp.MemMap.Header.Length[1] = (UINT8)(sizeof (MEMMAP_DEVICE_PATH) >> 8);
  Dp.MemMap.MemoryType       = EfiBootServicesData;
  Dp.MemMap.StartingAddress  = (EFI_PHYSICAL_ADDRESS)(UINTN)Buffer;
  Dp.MemMap.EndingAddress    = (EFI_PHYSICAL_ADDRESS)((UINTN)Buffer + Size - 1);

  Dp.End.Type      = END_DEVICE_PATH_TYPE;
  Dp.End.SubType   = END_ENTIRE_DEVICE_PATH_SUBTYPE;
  Dp.End.Length[0] = (UINT8)sizeof (EFI_DEVICE_PATH_PROTOCOL);
  Dp.End.Length[1] = 0;

  S = gBS->LoadImage (FALSE, ParentImageHandle, &Dp.MemMap.Header, (VOID *)Buffer, Size, &Child);
  Trace (Name, S);
  if (EFI_ERROR (S)) {
    return S;
  }

  if (!EFI_ERROR (gBS->HandleProtocol (Child, &gEfiLoadedImageProtocolGuid, (VOID **)&ChildLi)) && ChildLi != NULL) {
    if (ChildLi->DeviceHandle == NULL && mDeviceHandle != NULL) {
      ChildLi->DeviceHandle = mDeviceHandle;
    }
    if (LoadOptions != NULL) {
      ChildLi->LoadOptions     = (VOID *)LoadOptions;
      ChildLi->LoadOptionsSize = (UINT32)((StrLen (LoadOptions) + 1) * sizeof (CHAR16));
    }
  }

  S = gBS->StartImage (Child, &ExitDataSize, &ExitData);
  if (ExitData != NULL) {
    FreePool (ExitData);
  }
  Trace (Name, S);
  return S;
}

STATIC VOID
LaunchEmbeddedShell (
  IN EFI_HANDLE  ImageHandle
  )
{
  EFI_STATUS     S;
  STATIC CHAR16  ShellOpts[] = L"Shell.efi -nostartup";

  StatusLine (4, "05 WINDOWS BOOTMGR", "UEFI SHELL", KIRIN_UI_COL_WARN);
  FooterHint ("ENTERING BUILT-IN UEFI SHELL...", KIRIN_UI_COL_WARN);
  FlushLog ();
  EndConsoleCapture ();

  if (gST->ConOut != NULL) {
    gST->ConOut->ClearScreen (gST->ConOut);
    gST->ConOut->SetCursorPosition (gST->ConOut, 6, 4);
  }
  Print (L"L420X Windows Bootloader - Built-in UEFI Shell\n");
  Print (L"      Type 'exit' to leave the shell.\n\n");

  S = LoadAndStartMemImage (ImageHandle, "Shell.efi", kUefiShell, sizeof (kUefiShell), ShellOpts);
  if (EFI_ERROR (S)) {
    Print (L"\n[KirinLauncher] Failed to start embedded UEFI Shell: %r\n", S);
  }
  FlushLog ();
}

STATIC BOOLEAN
PollEscPressed (
  OUT BOOLEAN  *FastContinue OPTIONAL
  )
{
  EFI_INPUT_KEY  Key;

  if (FastContinue != NULL) {
    *FastContinue = FALSE;
  }
  if (gST->ConIn == NULL) {
    return FALSE;
  }
  while (!EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
    if (Key.ScanCode == SCAN_ESC) {
      return TRUE;
    }
    if (Key.UnicodeChar == CHAR_CARRIAGE_RETURN || Key.UnicodeChar == L' ') {
      if (FastContinue != NULL) {
        *FastContinue = TRUE;
      }
    }
  }
  return FALSE;
}

STATIC VOID
OfferShellOnError (
  IN EFI_HANDLE    ImageHandle,
  IN CONST CHAR16  *Message,
  IN EFI_STATUS    ErrStatus
  )
{
  EFI_INPUT_KEY  Key;
  UINTN          Index;

  FooterHint ("BOOT FAILED - PRESS ESC FOR SHELL", KIRIN_UI_COL_BAD);
  FlushLog ();
  EndConsoleCapture ();
  CursorBelowPanel ();
  Print (L"\n      [L420X Bootloader] %s (%r)\n", Message, ErrStatus);
  Print (L"      Press ESC to enter built-in UEFI Shell, or any other key to exit.\n");

  if (gST->ConIn != NULL) {
    gBS->WaitForEvent (1, &gST->ConIn->WaitForKey, &Index);
    if (!EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key)) && Key.ScanCode == SCAN_ESC) {
      LaunchEmbeddedShell (ImageHandle);
    }
  }
}

// ---- Windows boot manager locator ----

STATIC BOOLEAN
FileExistsOnVolume (
  IN EFI_HANDLE    FsHandle,
  IN CONST CHAR16  *RelPath
  )
{
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL  *Fs = NULL;
  EFI_FILE_PROTOCOL                *Root = NULL, *File = NULL;
  EFI_STATUS                       S;

  if (FsHandle == NULL) {
    return FALSE;
  }
  if (EFI_ERROR (gBS->HandleProtocol (FsHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || Fs == NULL) {
    return FALSE;
  }
  if (EFI_ERROR (Fs->OpenVolume (Fs, &Root)) || Root == NULL) {
    return FALSE;
  }
  S = Root->Open (Root, &File, (CHAR16 *)RelPath, EFI_FILE_MODE_READ, 0);
  if (!EFI_ERROR (S) && File != NULL) {
    File->Close (File);
    Root->Close (Root);
    return TRUE;
  }
  Root->Close (Root);
  return FALSE;
}

STATIC CONST CHAR16 * CONST  mWinCandidates[] = {
  L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi",
  L"\\EFI\\BOOT\\bootmgfw.efi",
  L"\\bootmgfw.efi",
  L"\\EFI\\BOOT\\pe.efi"
};

STATIC BOOLEAN
LocateWindowsBootMgr (
  OUT EFI_HANDLE    *OutVolume,
  OUT CONST CHAR16  **OutPath
  )
{
  UINTN       I, Count = 0;
  EFI_HANDLE  *Handles = NULL;

  if (mDeviceHandle != NULL) {
    for (I = 0; I < sizeof (mWinCandidates) / sizeof (mWinCandidates[0]); I++) {
      if (FileExistsOnVolume (mDeviceHandle, mWinCandidates[I])) {
        *OutVolume = mDeviceHandle;
        *OutPath   = mWinCandidates[I];
        return TRUE;
      }
    }
  }

  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles))) {
    for (I = 0; I < Count; I++) {
      if (Handles[I] == mDeviceHandle) {
        continue;
      }
      if (FileExistsOnVolume (Handles[I], L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi")) {
        *OutVolume = Handles[I];
        *OutPath   = L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi";
        FreePool (Handles);
        return TRUE;
      }
    }
    FreePool (Handles);
  }
  return FALSE;
}

// ---- entry point ----

EFI_STATUS
EFIAPI
UefiMain (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS                S, LogStatus;
  EFI_ACPI_TABLE_PROTOCOL   *AcpiProto = NULL;
  EFI_DEVICE_PATH_PROTOCOL  *WinDp = NULL;
  EFI_HANDLE                WinVol = NULL, WinHandle = NULL;
  CONST CHAR16              *WinPath = NULL;
  EFI_TIME                  Now;
  UINTN                     ExitDataSize = 0;
  CHAR16                    *ExitData = NULL;
  CHAR8                     Text[64];
  BOOLEAN                   EscPressed = FALSE;
  BOOLEAN                   FastBoot = FALSE;
  UINT32                    Elapsed, SecsLeft, LastSecs = 0xFFFFFFFFU;

  // Publish shared UI state protocol so KirinEbsGuard can redraw Stage 1 + Stage 2
  // together in the same window after Windows draws its boot logo.
  mUiState = AllocateZeroPool (sizeof (*mUiState));
  if (mUiState != NULL) {
    mUiState->Version = KIRIN_UI_VERSION;
    gBS->InstallProtocolInterface (&ImageHandle, &mKirinBootUiGuid, EFI_NATIVE_INTERFACE, mUiState);
  }

  LogStatus = OpenLog (ImageHandle);
  LogAsciiLine ("=== L420X WINDOWS BOOTLOADER ===");
  Trace ("OpenLog", LogStatus);
  TraceValue ("UEFI_Revision", gST->Hdr.Revision, gST->FirmwareRevision);
  TraceValue ("BootServicesPtr", (UINTN)gBS, (UINTN)gRT);
  if (gRT != NULL && !EFI_ERROR (gRT->GetTime (&Now, NULL))) {
    TraceValue ("UTC_TIME_YYYYMMDD", Now.Year * 10000ULL + Now.Month * 100 + Now.Day,
                Now.Hour * 10000ULL + Now.Minute * 100 + Now.Second);
  }

  if (PollEscPressed (NULL)) {
    EscPressed = TRUE;
  }

  // Step 01: Load and start KirinGopPin.efi BEFORE capturing ConOut so its
  // internal Print() triggers Huawei's double-buffer flip onto the pinned buffer.
  if (gST->ConOut != NULL) {
    gST->ConOut->ClearScreen (gST->ConOut);
  }
  S = LoadAndStartMemImage (ImageHandle, "KirinGopPin.efi", kKirinGopPin, sizeof (kKirinGopPin), NULL);

  BeginConsoleCapture ();
  PanelInit ();

  if (EFI_ERROR (S) && S != EFI_ALREADY_STARTED) {
    StatusLine (0, "01 DISPLAY", "PIN FAILED", KIRIN_UI_COL_BAD);
    ProgressBar (1, KIRIN_UI_COL_BAD);
    OfferShellOnError (ImageHandle, L"KirinGopPin failed", S);
    if (mLogFile != NULL) { mLogFile->Close (mLogFile); }
    return S;
  }
  Text[0] = 0;
  AppendNum (Text, mW);
  AppendStr (Text, " X ");
  AppendNum (Text, mH);
  AppendStr (Text, " BGRX");
  StatusLine (0, "01 DISPLAY", (mW != 0) ? Text : "PINNED", KIRIN_UI_COL_OK);
  ProgressBar (1, KIRIN_UI_COL_OK);

  // Step 02: Load AcpiTableDxe if not already present.
  StatusLine (1, "02 ACPI SERVICE", "LOADING...", KIRIN_UI_COL_WARN);
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiProto)) || AcpiProto == NULL) {
    S = LoadAndStartMemImage (ImageHandle, "AcpiTableDxe.efi", kAcpiTableDxe, sizeof (kAcpiTableDxe), NULL);
    if (EFI_ERROR (S)) {
      StatusLine (1, "02 ACPI SERVICE", "FAILED", KIRIN_UI_COL_BAD);
      ProgressBar (2, KIRIN_UI_COL_BAD);
      OfferShellOnError (ImageHandle, L"AcpiTableDxe failed to start", S);
      if (mLogFile != NULL) { mLogFile->Close (mLogFile); }
      return S;
    }
    StatusLine (1, "02 ACPI SERVICE", "READY", KIRIN_UI_COL_OK);
  } else {
    StatusLine (1, "02 ACPI SERVICE", "PRESENT", KIRIN_UI_COL_OK);
  }
  ProgressBar (2, KIRIN_UI_COL_OK);

  // Step 03: Install L420X ACPI tables (DSDT/FADT/MADT/GTDT).
  StatusLine (2, "03 ACPI TABLES", "INSTALLING...", KIRIN_UI_COL_WARN);
  S = LoadAndStartMemImage (ImageHandle, "KirinAcpiLoader.efi", kKirinAcpiLoader, sizeof (kKirinAcpiLoader), NULL);
  DumpAcpi ();
  if (EFI_ERROR (S) && S != EFI_ALREADY_STARTED) {
    StatusLine (2, "03 ACPI TABLES", "FAILED", KIRIN_UI_COL_BAD);
    ProgressBar (3, KIRIN_UI_COL_BAD);
    OfferShellOnError (ImageHandle, L"KirinAcpiLoader failed", S);
    if (mLogFile != NULL) { mLogFile->Close (mLogFile); }
    return S;
  }
  StatusLine (2, "03 ACPI TABLES",
              (S == EFI_ALREADY_STARTED) ? "ALREADY PRESENT" : (mAcpiFound ? "PUBLISHED" : "NOT FOUND"),
              (S == EFI_ALREADY_STARTED) ? KIRIN_UI_COL_WARN : (mAcpiFound ? KIRIN_UI_COL_OK : KIRIN_UI_COL_BAD));
  ProgressBar (3, KIRIN_UI_COL_OK);

  // Step 04: Arm ExitBootServices guard (picks up our KIRIN_BOOT_UI_STATE protocol).
  StatusLine (3, "04 EBS GUARD", "INSTALLING...", KIRIN_UI_COL_WARN);
  S = LoadAndStartMemImage (ImageHandle, "KirinEbsGuard.efi", kKirinEbsGuard, sizeof (kKirinEbsGuard), NULL);
  if (EFI_ERROR (S) && S != EFI_ALREADY_STARTED) {
    StatusLine (3, "04 EBS GUARD", "FAILED", KIRIN_UI_COL_BAD);
    ProgressBar (4, KIRIN_UI_COL_BAD);
    OfferShellOnError (ImageHandle, L"KirinEbsGuard failed", S);
    if (mLogFile != NULL) { mLogFile->Close (mLogFile); }
    return S;
  }
  StatusLine (3, "04 EBS GUARD", (S == EFI_ALREADY_STARTED) ? "ALREADY ARMED" : "ARMED", KIRIN_UI_COL_OK);
  ProgressBar (4, KIRIN_UI_COL_OK);

  DumpGop ();
  DumpMemoryMap ();
  FlushLog ();

  // Brief hotkey window: ESC enters the built-in UEFI Shell; Enter/Space skips wait.
  if (!EscPressed && PollEscPressed (&FastBoot)) {
    EscPressed = TRUE;
  }
  if (!EscPressed && !FastBoot) {
    for (Elapsed = 0; Elapsed < SHELL_WAIT_MS; Elapsed += POLL_STEP_MS) {
      SecsLeft = (SHELL_WAIT_MS - Elapsed + 999U) / 1000U;
      if (SecsLeft != LastSecs) {
        LastSecs = SecsLeft;
        Text[0] = 0;
        AppendStr (Text, "AUTO IN ");
        AppendNum (Text, SecsLeft);
        AppendStr (Text, "S - ESC:SHELL");
        StatusLine (4, "05 WINDOWS BOOTMGR", Text, KIRIN_UI_COL_WARN);
      }
      if (PollEscPressed (&FastBoot)) {
        EscPressed = TRUE;
        break;
      }
      if (FastBoot) {
        break;
      }
      gBS->Stall (POLL_STEP_MS * 1000U);
    }
  }

  if (EscPressed) {
    LaunchEmbeddedShell (ImageHandle);
    if (mLogFile != NULL) { mLogFile->Close (mLogFile); }
    return EFI_SUCCESS;
  }

  // Step 05: Locate and start Windows bootmgfw.efi.
  StatusLine (4, "05 WINDOWS BOOTMGR", "SEARCHING...", KIRIN_UI_COL_WARN);
  if (!LocateWindowsBootMgr (&WinVol, &WinPath)) {
    StatusLine (4, "05 WINDOWS BOOTMGR", "NOT FOUND", KIRIN_UI_COL_BAD);
    ProgressBar (5, KIRIN_UI_COL_BAD);
    OfferShellOnError (ImageHandle, L"Could not find bootmgfw.efi", EFI_NOT_FOUND);
    if (mLogFile != NULL) { mLogFile->Close (mLogFile); }
    return EFI_NOT_FOUND;
  }

  WinDp = FileDevicePath (WinVol, WinPath);
  if (WinDp == NULL) {
    StatusLine (4, "05 WINDOWS BOOTMGR", "OUT OF MEMORY", KIRIN_UI_COL_BAD);
    ProgressBar (5, KIRIN_UI_COL_BAD);
    OfferShellOnError (ImageHandle, L"FileDevicePath failed", EFI_OUT_OF_RESOURCES);
    if (mLogFile != NULL) { mLogFile->Close (mLogFile); }
    return EFI_OUT_OF_RESOURCES;
  }

  {
    CHAR8  LogBuf[192];
    UINTN  Len = AsciiSPrint (LogBuf, sizeof (LogBuf), "[KirinLauncher] BootTarget=%s\r\n", WinPath);
    LogAppend (LogBuf, Len);
  }
  StatusLine (4, "05 WINDOWS BOOTMGR", "LOADING...", KIRIN_UI_COL_WARN);
  S = gBS->LoadImage (FALSE, ImageHandle, WinDp, NULL, 0, &WinHandle);
  FreePool (WinDp);
  Trace ("LoadImage_bootmgfw", S);
  if (EFI_ERROR (S)) {
    StatusLine (4, "05 WINDOWS BOOTMGR", "LOAD FAILED", KIRIN_UI_COL_BAD);
    ProgressBar (5, KIRIN_UI_COL_BAD);
    OfferShellOnError (ImageHandle, L"Loading bootmgfw.efi failed", S);
    if (mLogFile != NULL) { mLogFile->Close (mLogFile); }
    return S;
  }

  StatusLine (4, "05 WINDOWS BOOTMGR", "STARTED", KIRIN_UI_COL_OK);
  FooterHint ("LOADING WINDOWS - HAND-OFF FOLLOWS", KIRIN_UI_COL_OK);
  ProgressBar (5, KIRIN_UI_COL_OK);
  Trace ("StartImage_bootmgfw", EFI_SUCCESS);
  FlushLog ();

  EndConsoleCapture ();
  S = gBS->StartImage (WinHandle, &ExitDataSize, &ExitData);

  Trace ("StartImage_bootmgfw_returned", S);
  if (ExitData != NULL) {
    FreePool (ExitData);
  }
  if (WinHandle != NULL) {
    gBS->UnloadImage (WinHandle);
  }
  StatusLine (4, "05 WINDOWS BOOTMGR", "RETURNED", KIRIN_UI_COL_BAD);
  OfferShellOnError (ImageHandle, L"Windows boot manager returned", S);
  if (mLogFile != NULL) {
    mLogFile->Close (mLogFile);
  }
  return S;
}
