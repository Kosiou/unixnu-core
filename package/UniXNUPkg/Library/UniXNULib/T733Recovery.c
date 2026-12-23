/** @file
  T733 only. PMK8350 SDAM2 restart_reason, as in usb-return02.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include "Internal.h"
#if T733_USB_MENU
#include <Library/IoLib.h>

// NativeQcomSpmi v5. EE0, SID0, peripheral 0x71, offset 0x48.
// There is deliberately no caller-selectable address or reset target.
STATIC EFI_STATUS
ReasonByte (UINTN Apid, BOOLEAN Write, UINT8 *Value)
{
  UINTN Base = Write ? 0x0C600000 + Apid * 0x10000 : 0x0E600000 + Apid * 0x80;
  if (Write) {
    MmioWrite32 (Base + 0x10, *Value);
  }
  MmioWrite32 (Base, (Write ? 0 : BIT27) | (0x48U << 4));
  for (UINTN I = 0; I < 1000; ++I) {
    UINT32 Status = MmioRead32 (Base + 8);
    if ((Status & 14) != 0) {
      return EFI_DEVICE_ERROR;
    }
    if ((Status & 1) != 0) {
      if (!Write) {
        *Value = (UINT8)MmioRead32 (Base + 0x18);
      }
      return EFI_SUCCESS;
    }
    gBS->Stall (1);
  }
  return EFI_TIMEOUT;
}

STATIC EFI_STATUS
SetRecoveryReason (BOOLEAN *Attempted, UINTN *SelectedApid, UINT8 *Expected)
{
  UINTN Apid = MAX_UINTN;
  UINT8 Old, Current, Wanted;
  EFI_STATUS Status;

  *Attempted = FALSE;
  if (MmioRead32 (0x0C440000) != 0x50020000) {
    return EFI_UNSUPPORTED;
  }
  for (UINTN I = 0; I < 512; ++I) {
    if (((MmioRead32 (0x0C440900 + 4 * I) >> 8) & 0xFFF) != 0x71 ||
        (MmioRead32 (0x0C40A700 + 4 * I) & 7) != 0) {
      continue;
    }
    if (Apid != MAX_UINTN) {
      return EFI_DEVICE_ERROR;
    }
    Apid = I;
  }
  if (Apid == MAX_UINTN) {
    return EFI_ACCESS_DENIED;
  }
  Status = ReasonByte (Apid, FALSE, &Old);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  // Only idle and NORMALBOOT may be replaced. Preserve the unrelated bit 0.
  if ((Old >> 1) != 0 && (Old >> 1) != 0x14) {
    return EFI_ACCESS_DENIED;
  }
  Status = ReasonByte (Apid, FALSE, &Current);
  if (EFI_ERROR (Status) || Current != Old) {
    return EFI_NOT_READY;
  }
  Wanted = (Old & 1) | 2;
  *SelectedApid = Apid;
  *Expected = Wanted;
  *Attempted = TRUE;
  Status = ReasonByte (Apid, TRUE, &Wanted);
  if (EFI_ERROR (Status)) {
    return Status;
  }
  Status = ReasonByte (Apid, FALSE, &Current);
  if (EFI_ERROR (Status) || Current != Wanted) {
    return EFI_DEVICE_ERROR;
  }
  return EFI_SUCCESS;
}

EFI_STATUS
T733RebootRecovery (BOOLEAN *Attempted, T733_PROGRESS Show, VOID *Context)
{
  UINTN Apid = 0;
  UINT8 Expected = 0, Current = 0;
  EFI_TPL OldTpl;
  EFI_STATUS Status;

  Show (Context, L"TWRP 1/3: USB stopped. Checking PMK8350...");
  gBS->Stall (1000000);
  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  Status = SetRecoveryReason (Attempted, &Apid, &Expected);
  gBS->RestoreTPL (OldTpl);
  if (EFI_ERROR (Status)) {
    if (*Attempted) {
      Show (Context, L"TWRP stopped: write or first readback failed.");
    }
    return Status;
  }
  // Leave an observable checkpoint after USB disconnect. Do not retry a write.
  Show (Context, L"TWRP 2/3: recovery flag read back. Checking stability...");
  gBS->Stall (2000000);
  OldTpl = gBS->RaiseTPL (TPL_NOTIFY);
  Status = ReasonByte (Apid, FALSE, &Current);
  gBS->RestoreTPL (OldTpl);
  if (EFI_ERROR (Status) || Current != Expected) {
    Show (Context, L"TWRP stopped: delayed readback failed.");
    return EFI_DEVICE_ERROR;
  }
  Show (Context, L"TWRP 3/3: flag verified twice. Resetting...");
  gBS->Stall (1000000);
  gRT->ResetSystem (EfiResetCold, EFI_SUCCESS, 0, NULL);
  Show (Context, L"TWRP stopped: firmware reset returned.");
  return EFI_DEVICE_ERROR;
}
#endif
