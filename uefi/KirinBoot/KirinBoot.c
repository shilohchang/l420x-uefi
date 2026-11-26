/** KirinBoot - L420X Windows chainloader (version 6.1).

  Loads \EFI\BOOT\pe.efi (the Windows boot manager) from the volume this
  program was started from.

  Version 6.1 is quiet. Version 6.0 printed about fifty lines on the firmware
  console and flushed the log file after every one of them; scrolling a
  2880x1920 text console and fifty FAT flushes on a USB stick were most of the
  time this program took. Now:
    * nothing is printed; a small status panel is drawn straight into the
      framebuffer instead (same look as the KirinEbsGuard panel that follows
      it later in the boot);
    * the complete trace still goes to \EFI\BOOT\logs\KIRINBOOT.TXT, but is
      collected in memory and written in two goes (before and after loading
      the boot manager);
    * "KirinBoot.efi -v" gives the old line-by-line console output back.
**/
#include <Uefi.h>
#include <Guid/Acpi.h>
#include <Guid/FileInfo.h>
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

STATIC EFI_FILE_PROTOCOL *LogFile = NULL;
STATIC EFI_HANDLE DeviceHandle = NULL;
STATIC BOOLEAN mVerbose = FALSE;
STATIC BOOLEAN mAcpiFound = FALSE;
STATIC BOOLEAN mLogWriteFailed = FALSE;

// Trace text waits here until FlushLog() writes it out in one piece.
STATIC CHAR8 mLog[32 * 1024];
STATIC UINTN mLogUsed = 0;      // bytes collected
STATIC UINTN mLogWritten = 0;   // bytes already in the file

STATIC UINT32 *mFb = NULL;
STATIC UINT32 mW, mH, mStride;

STATIC VOID LogAppend(CONST CHAR8 *Buf, UINTN Len) {
  if (Len > sizeof(mLog) - mLogUsed) return;      // full: drop, never overflow
  CopyMem(mLog + mLogUsed, Buf, Len);
  mLogUsed += Len;
}
STATIC VOID FlushLog(VOID) {
  UINTN Len = mLogUsed - mLogWritten;
  if (LogFile == NULL || Len == 0) return;
  if (EFI_ERROR(LogFile->Write(LogFile, &Len, mLog + mLogWritten)) ||
      EFI_ERROR(LogFile->Flush(LogFile))) {
    mLogWriteFailed = TRUE;
  }
  mLogWritten = mLogUsed;
}
STATIC VOID Trace(CONST CHAR8 *Tag, EFI_STATUS Status) {
  CHAR8 Buf[192];
  UINTN Len = AsciiSPrint(Buf, sizeof(Buf), "[KirinBoot] %a status=0x%lx\r\n", Tag, (UINT64)Status);
  LogAppend(Buf, Len);
  if (mVerbose) Print(L"[KirinBoot] %a status=%r (0x%lx)\n", Tag, Status, (UINT64)Status);
}
STATIC VOID TraceValue(CONST CHAR8 *Tag, UINT64 V1, UINT64 V2) {
  CHAR8 Buf[192];
  UINTN Len = AsciiSPrint(Buf, sizeof(Buf), "[KirinBoot] %a 0x%lx 0x%lx\r\n", Tag, V1, V2);
  LogAppend(Buf, Len);
  if (mVerbose) Print(L"[KirinBoot] %a 0x%lx 0x%lx\n", Tag, V1, V2);
}
STATIC EFI_STATUS OpenLog(EFI_HANDLE ImageHandle) {
  EFI_STATUS S;
  EFI_LOADED_IMAGE_PROTOCOL *Li;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL *Root = NULL, *Efi = NULL, *Boot = NULL, *Logs = NULL;
  S = gBS->HandleProtocol(ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Li);
  if (EFI_ERROR(S)) return S;
  DeviceHandle = Li->DeviceHandle;
  S = gBS->HandleProtocol(DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
  if (EFI_ERROR(S)) return S;
  S = Fs->OpenVolume(Fs, &Root);
  if (EFI_ERROR(S)) return S;
  S = Root->Open(Root, &Efi, L"EFI", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (EFI_ERROR(S)) goto Done;
  S = Efi->Open(Efi, &Boot, L"BOOT", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (EFI_ERROR(S)) goto Done;
  S = Boot->Open(Boot, &Logs, L"logs", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, EFI_FILE_DIRECTORY);
  if (EFI_ERROR(S)) goto Done;
  S = Logs->Open(Logs, &LogFile, L"KIRINBOOT.TXT", EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
  if (!EFI_ERROR(S)) S = LogFile->SetPosition(LogFile, MAX_UINT64);
Done:
  if (Logs != NULL) Logs->Close(Logs);
  if (Boot != NULL) Boot->Close(Boot);
  if (Efi != NULL) Efi->Close(Efi);
  if (Root != NULL) Root->Close(Root);
  return S;
}
STATIC VOID DumpAcpi(VOID) {
  UINTN I;
  for (I=0; I<gST->NumberOfTableEntries; ++I) {
    EFI_CONFIGURATION_TABLE *T = &gST->ConfigurationTable[I];
    if (CompareGuid(&T->VendorGuid, &gEfiAcpi20TableGuid)) {
      TraceValue("ACPI_20_RSDP", (UINTN)T->VendorTable, 0);
      mAcpiFound = TRUE;
    }
    if (CompareGuid(&T->VendorGuid, &gEfiAcpi10TableGuid)) {
      TraceValue("ACPI_10_RSDP", (UINTN)T->VendorTable, 0);
    }
  }
}
STATIC VOID DumpGop(VOID) {
  EFI_STATUS S;
  EFI_HANDLE *Handles = NULL;
  UINTN Count = 0, I;
  S = gBS->LocateHandleBuffer(ByProtocol, &gEfiGraphicsOutputProtocolGuid,
                              NULL, &Count, &Handles);
  Trace("LocateAllGOP", S);
  if (EFI_ERROR(S)) return;
  TraceValue("GOP_Count", Count, 0);
  for (I = 0; I < Count; ++I) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL *Gop = NULL;
    EFI_DEVICE_PATH_PROTOCOL *Dp = NULL;
    TraceValue("GOP_Handle_Index", I, (UINTN)Handles[I]);
    S = gBS->HandleProtocol(Handles[I], &gEfiDevicePathProtocolGuid, (VOID **)&Dp);
    Trace("GOP_DevicePath", S);
    S = gBS->HandleProtocol(Handles[I], &gEfiGraphicsOutputProtocolGuid, (VOID **)&Gop);
    Trace("GOP_HandleProtocol", S);
    if (EFI_ERROR(S) || Gop == NULL || Gop->Mode == NULL || Gop->Mode->Info == NULL) continue;
    TraceValue("GOP_Mode_Max", Gop->Mode->Mode, Gop->Mode->MaxMode);
    TraceValue("GOP_Resolution", Gop->Mode->Info->HorizontalResolution,
               Gop->Mode->Info->VerticalResolution);
    TraceValue("GOP_PixelFormat_Stride", Gop->Mode->Info->PixelFormat,
               Gop->Mode->Info->PixelsPerScanLine);
    TraceValue("GOP_FB_Base_Size", Gop->Mode->FrameBufferBase,
               Gop->Mode->FrameBufferSize);
  }
  if (Handles != NULL) FreePool(Handles);
}
STATIC VOID DumpMemoryMap(VOID) {
  EFI_STATUS S;
  EFI_MEMORY_DESCRIPTOR *Map = NULL, *D;
  UINTN Size = 0, Key=0, DescSize=0, Count=0, I;
  UINT32 Version=0;
  S = gBS->GetMemoryMap(&Size, Map, &Key, &DescSize, &Version);
  Trace("GetMemoryMap_probe", S);
  if (S != EFI_BUFFER_TOO_SMALL || DescSize < sizeof(EFI_MEMORY_DESCRIPTOR)) return;
  Size += 16 * DescSize + 4096;
  Map = AllocatePool(Size);
  if (Map == NULL) { Trace("MemoryMap_Allocate", EFI_OUT_OF_RESOURCES); return; }
  S = gBS->GetMemoryMap(&Size, Map, &Key, &DescSize, &Version);
  Trace("GetMemoryMap_actual", S);
  if (!EFI_ERROR(S) && DescSize) {
    Count = Size / DescSize;
    TraceValue("MemoryMap_Count_Version", Count, Version);
    for (I = 0; I < Count; ++I) {
      D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)Map + I * DescSize);
      // Dump runtime and the memory descriptor containing the known L420x framebuffer.
      if ((D->Attribute & EFI_MEMORY_RUNTIME) ||
          (D->PhysicalStart <= 0x51DD0000ULL &&
           D->NumberOfPages > 0 &&
           (0x51DD0000ULL - D->PhysicalStart) / 4096 < D->NumberOfPages)) {
        TraceValue("MAP_Type_Addr", D->Type, D->PhysicalStart);
        TraceValue("MAP_Pages_Attrs", D->NumberOfPages, D->Attribute);
      }
    }
  }
  FreePool(Map);
}

// ---- status panel (drawing code shared in spirit with KirinEbsGuard) ----

// 5x7 font for the status panel: space, A-Z, 0-9, ':', '.', '-', '/'.
// One byte per row, bit 4 = leftmost pixel.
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

#define PANEL_X   48U
#define PANEL_Y   48U
#define PANEL_W   1100U
#define PANEL_H   330U
#define SCALE     3U                // one font pixel = 3x3 screen pixels
#define CELL_W    (6U * SCALE)
#define LINE_H    (10U * SCALE)
#define COL_BG    0x00101820U
#define COL_TEXT  0x00F0F0F0U
#define COL_OK    0x0030D060U
#define COL_WARN  0x00FFB020U
#define COL_BAD   0x00FF4040U
#define COL_DIM   0x00405060U
#define BAR_STEPS 4U

STATIC
VOID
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

STATIC
VOID
DrawText (
  IN UINT32       X,
  IN UINT32       Y,
  IN CONST CHAR8  *Text,
  IN UINT32       Colour
  )
{
  UINT32  G, R, C;

  for ( ; *Text != 0; Text++, X += CELL_W) {
    for (G = 0; mGlyphOrder[G] != 0 && mGlyphOrder[G] != *Text; G++) {
    }
    if (mGlyphOrder[G] == 0) {
      G = 0;                                  // unknown character: blank
    }
    for (R = 0; R < 7; R++) {
      for (C = 0; C < 5; C++) {
        if ((mGlyph[G][R] & (0x10U >> C)) != 0) {
          FillRect (X + C * SCALE, Y + R * SCALE, SCALE, SCALE, Colour);
        }
      }
    }
  }
}

// Append an unsigned decimal number to a zero-terminated buffer.
STATIC
VOID
AppendNum (
  IN OUT CHAR8  *Buf,
  IN     UINTN  Value
  )
{
  CHAR8  Tmp[24];
  UINTN  N = 0;

  while (*Buf != 0) {
    Buf++;
  }
  do {
    Tmp[N++] = (CHAR8)('0' + Value % 10);
    Value /= 10;
  } while (Value != 0 && N < sizeof (Tmp));
  while (N != 0) {
    *Buf++ = Tmp[--N];
  }
  *Buf = 0;
}

STATIC
VOID
AppendStr (
  IN OUT CHAR8        *Buf,
  IN     CONST CHAR8  *Str
  )
{
  while (*Buf != 0) {
    Buf++;
  }
  while (*Str != 0) {
    *Buf++ = *Str++;
  }
  *Buf = 0;
}

// One status line: "<what> ............ <result>", result in its own colour.
STATIC
VOID
StatusLine (
  IN UINT32       Row,
  IN CONST CHAR8  *What,
  IN CONST CHAR8  *Result,
  IN UINT32       Colour
  )
{
  UINT32  Y = PANEL_Y + 20 + (Row + 1) * LINE_H;

  FillRect (PANEL_X + 8, Y, PANEL_W - 16, LINE_H - 2, COL_BG);
  DrawText (PANEL_X + 20, Y + 3, What, COL_TEXT);
  DrawText (PANEL_X + 20 + 30 * CELL_W, Y + 3, Result, Colour);
}

STATIC
VOID
ProgressBar (
  IN UINT32  Done,
  IN UINT32  Colour
  )
{
  UINT32  X = PANEL_X + 20, Y = PANEL_Y + PANEL_H - 50, W = PANEL_W - 40, H = 26, I, Seg;

  Seg = W / BAR_STEPS;
  for (I = 0; I < BAR_STEPS; I++) {
    FillRect (X + I * Seg, Y, Seg - 6, H, I < Done ? Colour : COL_DIM);
  }
}

// Find the framebuffer and draw the empty panel. Returns FALSE (and leaves
// mFb NULL, which turns every drawing call into a no-op) if there is no
// usable display; the caller then falls back to console text.
STATIC BOOLEAN PanelInit(VOID) {
  EFI_HANDLE *Handles = NULL;
  UINTN Count = 0, I;
  EFI_GRAPHICS_OUTPUT_PROTOCOL *G;

  if (EFI_ERROR(gBS->LocateHandleBuffer(ByProtocol, &gEfiGraphicsOutputProtocolGuid,
                                        NULL, &Count, &Handles))) {
    return FALSE;
  }
  for (I = 0; I < Count; I++) {
    G = NULL;
    if (!EFI_ERROR(gBS->HandleProtocol(Handles[I], &gEfiGraphicsOutputProtocolGuid, (VOID **)&G)) &&
        G != NULL && G->Mode != NULL && G->Mode->Info != NULL && G->Mode->FrameBufferBase != 0 &&
        G->Mode->Info->PixelFormat == PixelBlueGreenRedReserved8BitPerColor) {
      // BGR = KirinGopPin is active and the address is final. The stock GOP
      // (RGB, two alternating buffers) is not drawn on; text mode is used then.
      mFb     = (UINT32 *)(UINTN)G->Mode->FrameBufferBase;
      mW      = G->Mode->Info->HorizontalResolution;
      mH      = G->Mode->Info->VerticalResolution;
      mStride = G->Mode->Info->PixelsPerScanLine;
      break;
    }
  }
  FreePool(Handles);
  if (mFb == NULL || mW < PANEL_X + PANEL_W + 8 || mH < PANEL_Y + PANEL_H + 8) {
    mFb = NULL;
    return FALSE;
  }
  if (gST->ConOut != NULL) gST->ConOut->ClearScreen(gST->ConOut);
  FillRect(PANEL_X, PANEL_Y, PANEL_W, PANEL_H, COL_BG);
  DrawText(PANEL_X + 20, PANEL_Y + 20, "L420X WINDOWS BOOT - LOADER 6.1", COL_TEXT);
  ProgressBar(0, COL_OK);
  return TRUE;
}
// Put the text cursor below the panel so that an error message does not land on it.
STATIC VOID CursorBelowPanel(VOID) {
  UINTN Cols = 0, Rows = 0;
  if (mFb == NULL || gST->ConOut == NULL || gST->ConOut->Mode == NULL) return;
  if (EFI_ERROR(gST->ConOut->QueryMode(gST->ConOut, (UINTN)gST->ConOut->Mode->Mode, &Cols, &Rows))) return;
  if (Rows > 24) gST->ConOut->SetCursorPosition(gST->ConOut, 0, 22);
}
// TRUE if the command line contains the switch "-v" (or "-V").
STATIC BOOLEAN WantVerbose(EFI_LOADED_IMAGE_PROTOCOL *Li) {
  CHAR16 *P;
  UINTN N, I;
  if (Li == NULL || Li->LoadOptions == NULL) return FALSE;
  P = (CHAR16 *)Li->LoadOptions;
  N = Li->LoadOptionsSize / sizeof(CHAR16);
  for (I = 0; I + 1 < N && P[I] != 0; I++) {
    if (P[I] == L'-' && (P[I + 1] == L'v' || P[I + 1] == L'V') &&
        (I + 2 >= N || P[I + 2] == 0 || P[I + 2] == L' ')) {
      return TRUE;
    }
  }
  return FALSE;
}
EFI_STATUS EFIAPI UefiMain(IN EFI_HANDLE ImageHandle, IN EFI_SYSTEM_TABLE *SystemTable) {
  EFI_STATUS S, LogStatus;
  EFI_LOADED_IMAGE_PROTOCOL *Li = NULL;
  EFI_DEVICE_PATH_PROTOCOL *Path;
  EFI_HANDLE Child = NULL;
  EFI_TIME Now;
  UINTN ExitDataSize = 0;
  CHAR16 *ExitData = NULL;
  CHAR8 Text[48];
  BOOLEAN Panel = FALSE;

  if (!EFI_ERROR(gBS->HandleProtocol(ImageHandle, &gEfiLoadedImageProtocolGuid, (VOID **)&Li))) {
    mVerbose = WantVerbose(Li);
  }
  if (mVerbose) {
    Print(L"\nKirinBoot 6.1 - verbose\n");
  } else {
    Panel = PanelInit();
    if (!Panel) Print(L"KirinBoot: no usable display for the status panel, continuing in text mode.\n");
  }
  LogStatus = OpenLog(ImageHandle);
  Trace("START_NEW_RUN", EFI_SUCCESS);
  Trace("OpenLog", LogStatus);
  TraceValue("UEFI_Revision", gST->Hdr.Revision, gST->FirmwareRevision);
  TraceValue("BootServicesPtr", (UINTN)gBS, (UINTN)gRT);
  if (gRT != NULL && !EFI_ERROR(gRT->GetTime(&Now, NULL))) {
    TraceValue("UTC_TIME_YYYYMMDD", Now.Year * 10000ULL + Now.Month * 100 + Now.Day,
               Now.Hour * 10000ULL + Now.Minute * 100 + Now.Second);
  }

  DumpAcpi();
  StatusLine(0, "1 ACPI TABLES", mAcpiFound ? "PUBLISHED" : "NOT FOUND",
             mAcpiFound ? COL_OK : COL_BAD);
  ProgressBar(1, mAcpiFound ? COL_OK : COL_BAD);

  DumpGop();
  Text[0] = 0;
  AppendNum(Text, mW); AppendStr(Text, " X "); AppendNum(Text, mH);
  StatusLine(1, "2 DISPLAY", Text, COL_OK);
  ProgressBar(2, COL_OK);

  DumpMemoryMap();
  if (DeviceHandle == NULL) {
    Trace("NO_VOLUME_DEVICE", EFI_NOT_FOUND);
    CursorBelowPanel();
    Print(L"[KirinBoot] cannot find the volume this program was started from.\n");
    return EFI_NOT_FOUND;
  }
  Path = FileDevicePath(DeviceHandle, L"\\EFI\\BOOT\\pe.efi");
  if (Path == NULL) { Trace("FileDevicePath", EFI_OUT_OF_RESOURCES); FlushLog(); return EFI_OUT_OF_RESOURCES; }
  Trace("BEFORE_LoadImage", EFI_SUCCESS);
  FlushLog();                       // first write: everything up to here
  StatusLine(2, "3 BOOT LOG",
             (LogFile != NULL && !mLogWriteFailed) ? "SAVED" : "NOT SAVED",
             (LogFile != NULL && !mLogWriteFailed) ? COL_OK : COL_WARN);
  ProgressBar(3, COL_OK);

  S = gBS->LoadImage(FALSE, ImageHandle, Path, NULL, 0, &Child);
  Trace("AFTER_LoadImage", S);
  FreePool(Path);
  if (EFI_ERROR(S)) {
    StatusLine(3, "4 WINDOWS BOOT MANAGER", "LOAD FAILED", COL_BAD);
    ProgressBar(4, COL_BAD);
    CursorBelowPanel();
    Print(L"[KirinBoot] loading \\EFI\\BOOT\\pe.efi failed: %r\n", S);
    goto End;
  }
  StatusLine(3, "4 WINDOWS BOOT MANAGER", "LOADED", COL_OK);
  ProgressBar(4, COL_OK);
  StatusLine(4, "STARTING WINDOWS BOOT MANAGER", "", COL_TEXT);
  Trace("BEFORE_StartImage", EFI_SUCCESS);
  FlushLog();                       // second write: nothing is pending at hand-off
  if (mVerbose) Print(L"[KirinBoot] HANDOFF TO WINDOWS PE NOW\n");
  S = gBS->StartImage(Child, &ExitDataSize, &ExitData);
  // This executes only if the boot manager returns control.
  Trace("AFTER_StartImage_returned", S);
  CursorBelowPanel();
  Print(L"[KirinBoot] the Windows boot manager returned: %r\n", S);
  if (ExitData != NULL) {
    Print(L"[KirinBoot] ExitData: %s\n", ExitData);
    FreePool(ExitData);
  }
  if (Child != NULL) gBS->UnloadImage(Child);
End:
  Trace("FINISHED", S);
  FlushLog();
  if (LogFile != NULL) { LogFile->Close(LogFile); }
  return S;
}
