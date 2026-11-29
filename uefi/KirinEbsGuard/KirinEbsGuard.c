/** KirinEbsGuard - keep the L420X panel alive across ExitBootServices
    WITHOUT starving the firmware's runtime drivers.

  History on this device:
    * the stock firmware powers the panel down from an "exit boot services"
      notification;
    * holding back ALL such notifications keeps the panel, but the firmware's
      runtime drivers then never learn that boot services are gone and Windows
      bugchecks (0x1E / C0000005 reading gBS+0x18) on its first runtime call;
    * the panel driver and the runtime drivers use the same priority level, so
      they cannot be separated by priority.

  So this version separates them by OWNER instead. When the OS loader calls
  ExitBootServices, the wrapper walks the firmware's pending "exit boot
  services" event records and, for every record whose handler does NOT live in
  runtime-services code, swaps the handler for an empty function. Runtime
  drivers keep their notification; boot-time drivers (panel, USB, ...) do not
  get to run their shutdown code. No priority tricks any more.

  Version 3 adds the multi-processor fix. Windows' loader leaves a small
  resident routine in memory that every CPU uses to step down from EL2 to EL1.
  For the boot CPU a separate code path clears HCR_EL2.TSC ("trap the OS's SMC
  calls into EL2"); the resident routine used by secondary CPUs does not. On
  ordinary firmware that does not matter because secondaries arrive with a
  zero HCR_EL2. On this machine the secure firmware delivers every secondary
  with HCR_EL2 = 0x30080080007 (TSC set), and reloads that at each CPU_ON, so
  each secondary would run Windows with its SMC calls trapped: it comes
  "online" and then hangs (bugcheck 0x1D5 after 360 s).
  The wrapper therefore finds that routine in memory (unique 5-instruction
  sequence) and replaces its first instruction "mrs x6, HCR_EL2" by
  "mov x6, #0", so the routine always ends up writing HCR_EL2 = 0x80000000
  on every CPU. Done in RAM only, at hand-off time; no file is modified.

  Status display:
    (status panel, top left - see version 3.2 below)

  Version 3.2 replaces the five coloured squares by a status panel drawn
  straight into the framebuffer (own 5x7 font, no firmware services): one line
  per step with its result, and a five-segment progress bar. Counters are
  totals over all ExitBootServices attempts - the loader legitimately calls it
  twice when the memory map changed in between, and with the squares the second
  attempt overwrote the first one's colour (handlers square turning white).

  Version 3.1 adds peripheral bus clock and pad hand-off after ExitBootServices.

  Load after KirinGopPin, with `load -nc`. Cannot be unloaded; cold boot to undo.
**/
#include <Uefi.h>
#include <Protocol/GraphicsOutput.h>
#include <Protocol/DevicePath.h>
#include <Guid/EventGroup.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>
#include "../KirinBootUi.h"


// Layout of the DXE core's private event record (EDK II, 64-bit). Only the
// leading fields are needed; this has been stable for many years.
#define KIRIN_EVENT_SIGNATURE  0x746E7665ULL        // 'e','v','n','t'
typedef struct {
  UINT64               Signature;
  UINT32               Type;
  UINT32               SignalCount;
  LIST_ENTRY           SignalLink;
  UINT64               NotifyTpl;
  EFI_EVENT_NOTIFY     NotifyFunction;
  VOID                 *NotifyContext;
  EFI_GUID             EventGroup;
} KIRIN_EVENT_HEAD;

STATIC EFI_EXIT_BOOT_SERVICES  mOriginalExit;
STATIC UINT32                  *mFb;
STATIC UINT32                  mW, mH, mStride;
STATIC EFI_MEMORY_DESCRIPTOR   *mMap;
STATIC UINTN                   mMapCapacity;

STATIC
VOID
EFIAPI
EmptyNotify (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
}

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

#define PANEL_X    KIRIN_PANEL_X
#define PANEL_Y    KIRIN_PANEL_Y
#define PANEL_W    KIRIN_PANEL_W
#define PANEL_H    KIRIN_PANEL_H
#define SCALE      KIRIN_UI_SCALE
#define CELL_W     KIRIN_UI_CELL_W
#define LINE_H     KIRIN_UI_LINE_H
#define COL_BG     KIRIN_UI_COL_BG
#define COL_BORDER KIRIN_UI_COL_BORDER
#define COL_DIV    KIRIN_UI_COL_DIV
#define COL_TEXT   KIRIN_UI_COL_TEXT
#define COL_OK     KIRIN_UI_COL_OK
#define COL_WARN   KIRIN_UI_COL_WARN
#define COL_BAD    KIRIN_UI_COL_BAD
#define COL_DIM    KIRIN_UI_COL_DIM
#define BAR_STEPS  KIRIN_UI_TOTAL_STEPS

STATIC EFI_GUID             mKirinBootUiGuid = KIRIN_BOOT_UI_PROTOCOL_GUID;
STATIC KIRIN_BOOT_UI_STATE  *mUiState        = NULL;
STATIC BOOLEAN              mPanelDrawn;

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
  UINT32  Y = PANEL_Y + 56 + Row * LINE_H;

  FillRect (PANEL_X + 8, Y, PANEL_W - 16, LINE_H - 2, COL_BG);
  DrawText (PANEL_X + 20, Y + 3, What, COL_TEXT);
  DrawText (PANEL_X + 20 + 27 * CELL_W, Y + 3, Result, Colour);
}

STATIC
VOID
FooterHint (
  IN CONST CHAR8  *Hint,
  IN UINT32       Colour
  )
{
  UINT32  Y = PANEL_Y + 382;

  FillRect (PANEL_X + 8, Y, PANEL_W - 16, LINE_H - 2, COL_BG);
  DrawText (PANEL_X + 20, Y + 3, Hint, Colour);
}

STATIC
VOID
ProgressBar (
  IN UINT32  Done,
  IN UINT32  Colour
  )
{
  UINT32  X = PANEL_X + 20, Y = PANEL_Y + 422, W = PANEL_W - 40, H = 26, I, Seg;

  Seg = W / BAR_STEPS;
  for (I = 0; I < BAR_STEPS; I++) {
    FillRect (X + I * Seg, Y, Seg - 6, H, I < Done ? Colour : COL_DIM);
  }
}

STATIC
VOID
PanelInit (
  VOID
  )
{
  UINT32  I;

  if (mPanelDrawn || mFb == NULL || mW < PANEL_X + PANEL_W + 8 || mH < PANEL_Y + PANEL_H + 8) {
    return;
  }
  FillRect (PANEL_X - 2, PANEL_Y - 2, PANEL_W + 4, PANEL_H + 4, COL_BORDER);
  FillRect (PANEL_X, PANEL_Y, PANEL_W, PANEL_H, COL_BG);
  DrawText (PANEL_X + 20, PANEL_Y + 18, "L420X WINDOWS BOOTLOADER", COL_TEXT);
  FillRect (PANEL_X + 16, PANEL_Y + 46, PANEL_W - 32, 2, COL_DIV);
  FillRect (PANEL_X + 16, PANEL_Y + 368, PANEL_W - 32, 2, COL_DIV);

  // Re-render all Stage-1 steps preserved by KirinLauncher so the unified
  // window stays intact right alongside the Windows boot logo.
  if (mUiState != NULL && mUiState->Version == KIRIN_UI_VERSION) {
    for (I = 0; I < KIRIN_UI_STAGE1_STEPS; I++) {
      if (mUiState->Rows[I].Used) {
        StatusLine (I, mUiState->Rows[I].Label, mUiState->Rows[I].Result, mUiState->Rows[I].Colour);
      }
    }
  } else {
    StatusLine (0, "01 DISPLAY", "PINNED", COL_OK);
    StatusLine (1, "02 ACPI SERVICE", "READY", COL_OK);
    StatusLine (2, "03 ACPI TABLES", "PUBLISHED", COL_OK);
    StatusLine (3, "04 EBS GUARD", "ARMED", COL_OK);
    StatusLine (4, "05 WINDOWS BOOTMGR", "STARTED", COL_OK);
  }
  StatusLine (5, "06 EXIT BOOT SERVICES", "RUNNING...", COL_WARN);
  StatusLine (6, "07 FIRMWARE HANDLERS", "PENDING", COL_DIM);
  StatusLine (7, "08 CPU EL2 PATCH", "PENDING", COL_DIM);
  StatusLine (8, "09 FIRMWARE EXIT", "PENDING", COL_DIM);
  StatusLine (9, "10 INPUT BUS HAND-OFF", "PENDING", COL_DIM);
  FooterHint ("COMPLETING FIRMWARE HAND-OFF...", COL_WARN);
  ProgressBar (KIRIN_UI_STAGE1_STEPS, COL_OK);
  mPanelDrawn = TRUE;
}

// Memory type of the map entry that contains Addr, or EfiMaxMemoryType.
STATIC
UINT32
TypeOf (
  IN UINT64  Addr,
  IN UINTN   MapSize,
  IN UINTN   DescSize
  )
{
  UINTN                  I;
  EFI_MEMORY_DESCRIPTOR  *D;

  for (I = 0; I + DescSize <= MapSize; I += DescSize) {
    D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mMap + I);
    if (Addr >= D->PhysicalStart && Addr < D->PhysicalStart + LShiftU64 (D->NumberOfPages, 12)) {
      return D->Type;
    }
  }
  return EfiMaxMemoryType;
}

/* Walk every boot-services-data region looking for "exit boot services" event
   records. Patch = FALSE only counts. Returns the number of boot-time handlers
   (found or neutralised); *RuntimeKept gets the number left alone. */
STATIC
UINTN
SweepEvents (
  IN  BOOLEAN  Patch,
  OUT UINTN    *RuntimeKept
  )
{
  UINTN                  MapSize, Key, DescSize, I, Boot = 0;
  UINT32                 Ver, HandlerType;
  EFI_MEMORY_DESCRIPTOR  *D;
  UINT64                 *P, *End;
  KIRIN_EVENT_HEAD       *E;

  *RuntimeKept = 0;
  MapSize = mMapCapacity;
  if (mMap == NULL || EFI_ERROR (gBS->GetMemoryMap (&MapSize, mMap, &Key, &DescSize, &Ver)) || DescSize == 0) {
    return 0;
  }
  for (I = 0; I + DescSize <= MapSize; I += DescSize) {
    D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mMap + I);
    if (D->Type != EfiBootServicesData || D->NumberOfPages == 0) {
      continue;
    }
    P   = (UINT64 *)(UINTN)D->PhysicalStart;
    End = (UINT64 *)(UINTN)(D->PhysicalStart + LShiftU64 (D->NumberOfPages, 12) - sizeof (KIRIN_EVENT_HEAD));
    for ( ; P <= End; P++) {
      if (*P != KIRIN_EVENT_SIGNATURE) {
        continue;
      }
      E = (KIRIN_EVENT_HEAD *)P;
      if (E->NotifyFunction == NULL || E->NotifyFunction == EmptyNotify ||
          E->NotifyTpl == 0 || E->NotifyTpl > TPL_HIGH_LEVEL ||
          E->SignalLink.ForwardLink == NULL || E->SignalLink.BackLink == NULL ||
          !CompareGuid (&E->EventGroup, &gEfiEventExitBootServicesGuid)) {
        continue;
      }
      HandlerType = TypeOf ((UINT64)(UINTN)E->NotifyFunction, MapSize, DescSize);
      if (HandlerType == EfiRuntimeServicesCode) {
        (*RuntimeKept)++;                      // runtime driver: must still be told
        continue;
      }
      if (HandlerType != EfiBootServicesCode && HandlerType != EfiLoaderCode) {
        continue;                              // not a plausible handler address: stale record
      }
      Boot++;
      if (Patch) {
        E->NotifyFunction = EmptyNotify;
      }
    }
  }
  return Boot;
}

// mrs x6,HCR_EL2 ; mov x7,#0x39 ; orr x7,x7,#0x8000000 ; bic x6,x6,x7 ; orr x6,x6,#0x80000000
// Stored XOR-ed so that this table itself can never match the search.
#define PAT_KEY  0x5A5A5A5AU
STATIC CONST UINT32  mPattern[5] = {
  0xD53C1106U ^ PAT_KEY, 0xD2800727U ^ PAT_KEY, 0xB26500E7U ^ PAT_KEY, 0x8A2700C6U ^ PAT_KEY, 0xB26100C6U ^ PAT_KEY
};
#define INSN_MOV_X6_ZERO  0xD2800006U

STATIC UINTN  mPatched;
STATIC UINTN  mNeutralised;      // totals over all ExitBootServices attempts
STATIC UINTN  mKeptTotal;
STATIC UINTN  mCalls;

#define CRG_PEREN1     0xFFB85010ULL     // write-1-to-set clock enable
#define CRG_PERCLKEN1  0xFFB85018ULL     // status
#define I2C_CLOCKS     0xC0000000U       // peripheral bus clocks

STATIC CONST UINT64  mI2cPad[2] = { 0xFB229794ULL, 0xFB229798ULL };   // pad function, 4 = I2C
STATIC CONST UINT64  mI2cCfg[2] = { 0xFB229F94ULL, 0xFB229F98ULL };   // electrical config, bit 0 = pull-up

// Runs after ExitBootServices succeeded: plain register writes only.
STATIC
BOOLEAN
PrepareI2c (
  VOID
  )
{
  UINTN    I;
  UINT32   V;
  BOOLEAN  Ok;

  *(volatile UINT32 *)(UINTN)CRG_PEREN1 = I2C_CLOCKS;
  for (I = 0; I < 2; I++) {
    V = *(volatile UINT32 *)(UINTN)mI2cCfg[I];
    if ((V & 3U) != 1U) {
      *(volatile UINT32 *)(UINTN)mI2cCfg[I] = (V & ~3U) | 1U;
    }
    if (*(volatile UINT32 *)(UINTN)mI2cPad[I] != 4U) {
      *(volatile UINT32 *)(UINTN)mI2cPad[I] = 4U;
    }
  }
  Ok = (BOOLEAN)((*(volatile UINT32 *)(UINTN)CRG_PERCLKEN1 & I2C_CLOCKS) == I2C_CLOCKS);
  for (I = 0; I < 2; I++) {
    Ok = (BOOLEAN)(Ok && *(volatile UINT32 *)(UINTN)mI2cPad[I] == 4U);
  }
  return Ok;
}

/* Search the memory an OS loader can own for the routine and patch each copy.
   Patch = FALSE only counts. */
STATIC
UINTN
SweepEl2Routine (
  IN BOOLEAN  Patch
  )
{
  UINTN                  MapSize, Key, DescSize, I, Found = 0;
  UINT32                 Ver;
  EFI_MEMORY_DESCRIPTOR  *D;
  volatile UINT32        *P;
  UINT32                 *End;
  UINT32                 First = mPattern[0] ^ PAT_KEY;

  MapSize = mMapCapacity;
  if (mMap == NULL || EFI_ERROR (gBS->GetMemoryMap (&MapSize, mMap, &Key, &DescSize, &Ver)) || DescSize == 0) {
    return 0;
  }
  for (I = 0; I + DescSize <= MapSize; I += DescSize) {
    D = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)mMap + I);
    // Only memory that an OS loader can own: loader code/data, boot-services
    // code/data and OS-defined types. Never free, reserved, runtime or device memory.
    if (D->NumberOfPages == 0 ||
        !(D->Type == EfiLoaderCode || D->Type == EfiLoaderData ||
          D->Type == EfiBootServicesCode || D->Type == EfiBootServicesData ||
          D->Type >= 0x70000000U)) {
      continue;
    }
    P   = (volatile UINT32 *)(UINTN)D->PhysicalStart;
    End = (UINT32 *)(UINTN)(D->PhysicalStart + LShiftU64 (D->NumberOfPages, 12) - sizeof (mPattern));
    for ( ; (UINT32 *)P <= End; P++) {
      if (P[0] != First) {
        continue;
      }
      if (P[1] != (mPattern[1] ^ PAT_KEY) || P[2] != (mPattern[2] ^ PAT_KEY) ||
          P[3] != (mPattern[3] ^ PAT_KEY) || P[4] != (mPattern[4] ^ PAT_KEY)) {
        continue;
      }
      Found++;
      if (Patch) {
        P[0] = INSN_MOV_X6_ZERO;
        __asm__ __volatile__ ("dc cvau, %0" : : "r" ((UINTN)P));
      }
    }
  }
  if (Patch && Found != 0) {
    __asm__ __volatile__ ("dsb ish\n\tic ialluis\n\tdsb ish\n\tisb");
  }
  return Found;
}

STATIC
EFI_STATUS
EFIAPI
GuardExitBootServices (
  IN EFI_HANDLE  ImageHandle,
  IN UINTN       MapKey
  )
{
  EFI_STATUS  Status;
  UINTN       Kept = 0, Now;
  BOOLEAN     I2cOk;
  CHAR8       Txt[64];

  // The OS loader may call ExitBootServices more than once: if the memory map
  // changed after it fetched the map key, the firmware refuses the first call
  // and the loader simply tries again. Everything below copes with that; the
  // counters are totals over all attempts.
  mCalls++;
  PanelInit ();

  Txt[0] = 0;
  AppendStr (Txt, "ATTEMPT ");
  AppendNum (Txt, mCalls);
  StatusLine (5, "06 EXIT BOOT SERVICES", Txt, COL_OK);
  ProgressBar (6, COL_OK);

  Now = SweepEvents (TRUE, &Kept);
  mNeutralised += Now;
  if (Kept > mKeptTotal) {
    mKeptTotal = Kept;
  }
  Txt[0] = 0;
  AppendNum (Txt, mNeutralised);
  AppendStr (Txt, " DISABLED  ");
  AppendNum (Txt, mKeptTotal);
  AppendStr (Txt, " KEPT");
  StatusLine (6, "07 FIRMWARE HANDLERS", Txt, mNeutralised != 0 ? COL_OK : COL_WARN);
  ProgressBar (7, COL_OK);

  mPatched += SweepEl2Routine (TRUE);
  StatusLine (7, "08 CPU EL2 PATCH", mPatched != 0 ? "APPLIED" : "NOT FOUND", mPatched != 0 ? COL_OK : COL_BAD);
  ProgressBar (8, mPatched != 0 ? COL_OK : COL_BAD);

  Status = mOriginalExit (ImageHandle, MapKey);
  if (EFI_ERROR (Status)) {
    // Normal on a first attempt; the loader retries with a fresh map key.
    StatusLine (8, "09 FIRMWARE EXIT", "RETRYING...", COL_WARN);
    return Status;
  }
  StatusLine (8, "09 FIRMWARE EXIT", "OK", COL_OK);
  ProgressBar (9, COL_OK);

  I2cOk = PrepareI2c ();
  StatusLine (9, "10 INPUT BUS HAND-OFF", I2cOk ? "CLOCKS AND PINS OK" : "READ-BACK MISMATCH", I2cOk ? COL_OK : COL_BAD);
  ProgressBar (10, (I2cOk && mPatched != 0) ? COL_OK : COL_WARN);
  FooterHint ("STARTING WINDOWS KERNEL", (I2cOk && mPatched != 0) ? COL_OK : COL_WARN);
  return Status;
}

EFI_STATUS
EFIAPI
KirinEbsGuardEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_HANDLE                    *Handles = NULL;
  UINTN                         Count = 0, I, Key, DescSize, Boot, Kept;
  UINT32                        Ver, Crc = 0;
  EFI_GRAPHICS_OUTPUT_PROTOCOL  *G;
  EFI_DEVICE_PATH_PROTOCOL      *Dp;

  if (gBS->ExitBootServices == GuardExitBootServices) {
    Print (L"KirinEbsGuard: already installed in this boot.\n");
    return EFI_ALREADY_STARTED;
  }

  // Pick up Stage-1 UI state from KirinLauncher if present so we can redraw
  // the complete unified window after Windows draws its boot logo.
  gBS->LocateProtocol (&mKirinBootUiGuid, NULL, (VOID **)&mUiState);

  if (!EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiGraphicsOutputProtocolGuid, NULL, &Count, &Handles))) {
    for (I = 0; I < Count; I++) {
      G = NULL; Dp = NULL;
      if (!EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiGraphicsOutputProtocolGuid, (VOID **)&G)) &&
          !EFI_ERROR (gBS->HandleProtocol (Handles[I], &gEfiDevicePathProtocolGuid, (VOID **)&Dp)) &&
          G != NULL && G->Mode != NULL && G->Mode->Info != NULL && G->Mode->FrameBufferBase != 0) {
        mFb     = (UINT32 *)(UINTN)G->Mode->FrameBufferBase;
        mW      = G->Mode->Info->HorizontalResolution;
        mH      = G->Mode->Info->VerticalResolution;
        mStride = G->Mode->Info->PixelsPerScanLine;
        break;
      }
    }
    FreePool (Handles);
  }

  // The memory map buffer must exist beforehand: nothing may be allocated
  // inside the wrapper. The OS loader adds many entries, so be generous.
  mMapCapacity = 0;
  gBS->GetMemoryMap (&mMapCapacity, NULL, &Key, &DescSize, &Ver);
  mMapCapacity = mMapCapacity * 4 + 0x10000;
  mMap = AllocatePool (mMapCapacity);
  if (mMap == NULL) {
    return EFI_OUT_OF_RESOURCES;
  }

  Boot = SweepEvents (FALSE, &Kept);     // dry run, only to report
  Print (L"KirinEbsGuard: exit-boot-services handlers found now: %u boot-time (will be neutralised), %u runtime (kept).\n",
         (UINT32)Boot, (UINT32)Kept);
  if (Boot == 0 && Kept == 0) {
    Print (L"WARNING: none found - this firmware may use a different event layout. Report this.\n");
  }

  mOriginalExit         = gBS->ExitBootServices;
  gBS->ExitBootServices = GuardExitBootServices;
  gBS->Hdr.CRC32 = 0;
  gBS->CalculateCrc32 (gBS, gBS->Hdr.HeaderSize, &Crc);
  gBS->Hdr.CRC32 = Crc;

  Print (L"KirinEbsGuard 3.2 installed (multi-processor fix + I2C hand-off + status panel). Framebuffer=%lx\n", (UINT64)(UINTN)mFb);
  return EFI_SUCCESS;
}
