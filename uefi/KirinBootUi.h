/** KirinBootUi.h - Shared status window geometry and Stage-1/Stage-2 state.

  Installed as a UEFI protocol by KirinLauncher (BOOTAA64.EFI) and consumed by
  KirinEbsGuard so that when Windows clears the screen and draws its boot logo,
  KirinEbsGuard redraws the ENTIRE unified "L420X WINDOWS BOOTLOADER" window
  with all Stage-1 steps preserved alongside live Stage-2 hand-off progress.
**/
#ifndef KIRIN_BOOT_UI_H_
#define KIRIN_BOOT_UI_H_

#include <Uefi.h>

// {D7A1B2C3-4E5F-4678-9ABC-1234567890EF}
#define KIRIN_BOOT_UI_PROTOCOL_GUID \
  { 0xD7A1B2C3, 0x4E5F, 0x4678, { 0x9A, 0xBC, 0x12, 0x34, 0x56, 0x78, 0x90, 0xEF } }

#define KIRIN_UI_VERSION      1U
#define KIRIN_UI_TOTAL_STEPS  10U
#define KIRIN_UI_STAGE1_STEPS 5U

// Panel geometry: safely inset from all four rounded screen corners on the
// 2880x1920 L420X display, and completely above/left of the centered boot logo.
#define KIRIN_PANEL_X       120U
#define KIRIN_PANEL_Y       100U
#define KIRIN_PANEL_W       1120U
#define KIRIN_PANEL_H       480U
#define KIRIN_UI_SCALE      3U
#define KIRIN_UI_CELL_W     (6U * KIRIN_UI_SCALE)
#define KIRIN_UI_LINE_H     (10U * KIRIN_UI_SCALE)
#define KIRIN_UI_COL_BG     0x00101820U
#define KIRIN_UI_COL_BORDER 0x00304860U
#define KIRIN_UI_COL_DIV    0x00243444U
#define KIRIN_UI_COL_TEXT   0x00F0F0F0U
#define KIRIN_UI_COL_HINT   0x0090A8C0U
#define KIRIN_UI_COL_OK     0x0030D060U
#define KIRIN_UI_COL_WARN   0x00FFB020U
#define KIRIN_UI_COL_BAD    0x00FF4040U
#define KIRIN_UI_COL_DIM    0x00506478U

typedef struct {
  CHAR8    Label[32];
  CHAR8    Result[36];
  UINT32   Colour;
  BOOLEAN  Used;
} KIRIN_UI_ROW;

typedef struct {
  UINT32        Version;
  UINT32        CompletedSteps;
  KIRIN_UI_ROW  Rows[KIRIN_UI_TOTAL_STEPS];
} KIRIN_BOOT_UI_STATE;

#endif /* KIRIN_BOOT_UI_H_ */
