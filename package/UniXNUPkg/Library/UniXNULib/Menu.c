/** @file
  Menu loop: input, countdown and idle rotation.

  Degradation rules (see README):
  - No input device: the timeout always runs (fallback_timeout replaces a
    negative timeout) and the highlight rotates through the entries.
  - Any key press stops both the countdown and the rotation.
  - The countdown always boots the default entry; rotation is display only.

  Copyright (c) 2026, UniXNU contributors. All rights reserved.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include "Internal.h"

#if T733_USB_MENU
#define TICK_MS             5
#else
#define TICK_MS             100
#endif
#define DEFAULT_ROTATE_SEC  2

#ifndef SCAN_SUSPEND
#define SCAN_SUSPEND  0x0102
#endif

// Samsung's T733 ButtonsDxe reports the power button as scan code 0x80.
#define SCAN_SAMSUNG_POWER  0x0080

// RecoveryPayloadDxe owns this NUL-terminated CHAR16[192] buffer.
STATIC EFI_GUID  mRecoveryStatusGuid = {
  0x71a8180b, 0xb15b, 0x470a, { 0x91, 0x88, 0x8c, 0xd4, 0xa8, 0x04, 0x44, 0x16 }
};

STATIC
BOOLEAN
IsConfirmKey (
  IN CONST EFI_INPUT_KEY  *Key
  )
{
  return (Key->UnicodeChar == CHAR_CARRIAGE_RETURN) ||
         (Key->UnicodeChar == CHAR_LINEFEED) ||
         (Key->UnicodeChar == L' ') ||
         (Key->ScanCode == SCAN_RIGHT) ||
         (Key->ScanCode == SCAN_SUSPEND) ||
         ((Key->ScanCode == SCAN_SAMSUNG_POWER) && (Key->UnicodeChar == 0));
}

STATIC
VOID
DrawKeyValue (
  IN UNIXNU_UI           *Ui,
  IN CONST EFI_INPUT_KEY *Key
  )
{
  CHAR16  Line[96];

  UnicodeSPrint (
    Line,
    sizeof (Line),
    L"Key scan=0x%04x char=0x%04x    Power/Enter: confirm",
    (UINT32)Key->ScanCode,
    (UINT32)Key->UnicodeChar
    );
  UniXNUUiDrawStatus (Ui, 1, Line);
  UniXNULog ("menu: key scan=0x%04x char=0x%04x", (UINT32)Key->ScanCode, (UINT32)Key->UnicodeChar);
}

STATIC
VOID
DrawRecoveryStatus (
  IN     UNIXNU_UI      *Ui,
  IN OUT CHAR16         *Previous
  )
{
  CHAR16  *Text;
  CHAR16  Current[192];

  if (EFI_ERROR (gBS->LocateProtocol (&mRecoveryStatusGuid, NULL, (VOID **)&Text))) {
    StrCpyS (Current, ARRAY_SIZE (Current), L"Recovery status protocol not present");
  } else {
    StrnCpyS (Current, ARRAY_SIZE (Current), Text, ARRAY_SIZE (Current) - 1);
  }

  if (StrCmp (Previous, Current) != 0) {
    StrCpyS (Previous, ARRAY_SIZE (Current), Current);
    UniXNUUiDrawStatus (Ui, 2, Current);
  }
}

//
// Physical input = a SimpleTextIn instance that sits on a device path; the
// ConSplitter's virtual handle has none.
//
STATIC
UINTN
CountInputDevices (
  VOID
  )
{
  EFI_STATUS  Status;
  EFI_HANDLE  *Handles;
  UINTN       Count;
  UINTN       Index;
  UINTN       Physical;
  VOID        *Path;

  if (gST->ConIn == NULL) {
    return 0;
  }

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleTextInProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return 0;
  }

  Physical = 0;
  for (Index = 0; Index < Count; Index++) {
    if (!EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiDevicePathProtocolGuid, &Path))) {
      Physical++;
    }
  }

  FreePool (Handles);
  return Physical;
}

STATIC
VOID
DrawCountdown (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config,
  IN INTN       RemainingMs,
  IN BOOLEAN    HasInput
  )
{
  CHAR16  Line[128];

  if (RemainingMs >= 0) {
    UnicodeSPrint (
      Line,
      sizeof (Line),
      L"Booting %s in %u s",
      Config->Entries[Config->DefaultIndex].Title,
      (UINT32)((RemainingMs + 999) / 1000)
      );
  } else {
    UnicodeSPrint (Line, sizeof (Line), L"Select an entry");
  }

  UniXNUUiDrawStatus (Ui, 0, Line);
}

// The visible entry range follows selection; cards retain their entry numbers.
STATIC
VOID
DrawSelection (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config,
  IN UINTN          Selected,
  IN UINTN          Previous,
  IN BOOLEAN        Redraw
  )
{
  UINTN  First;
  UINTN  Index;

  if (Ui->VisibleRows == 0) {
    return;
  }

  First = Ui->FirstVisible;
  if (Selected < First) {
    First = Selected;
  } else if (Selected - First >= Ui->VisibleRows) {
    First = Selected - Ui->VisibleRows + 1;
  }

  First = MIN (First, Config->EntryCount - Ui->VisibleRows);
  if (Redraw || (First != Ui->FirstVisible)) {
    Ui->FirstVisible = First;
    for (Index = First; Index < First + Ui->VisibleRows; Index++) {
      UniXNUUiDrawEntry (Ui, Config, Index, Index == Selected);
    }
  } else {
    UniXNUUiDrawEntry (Ui, Config, Previous, FALSE);
    UniXNUUiDrawEntry (Ui, Config, Selected, TRUE);
  }
}

UINTN
UniXNUMenuRun (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config,
  IN BOOLEAN    Countdown
  )
{
  EFI_STATUS     Status;
  EFI_EVENT      Timer;
  EFI_EVENT      Events[2];
  UINTN          EventCount;
  UINTN          Signaled;
  EFI_INPUT_KEY  Key;
  UINTN          Selected;
  UINTN          Previous;
  BOOLEAN        HasInput;
  BOOLEAN        UserActive;
  INTN           RemainingMs;
  UINTN          RotateMs;
  UINTN          RotateAccum;
  INTN           LastShownSecond;
  UINTN          Count;
  BOOLEAN        Builtin;
  CHAR16         RecoveryStatus[192];

  Count    = Config->EntryCount;
  Selected = Config->DefaultIndex;
  HasInput = (CountInputDevices () > 0);
  Builtin  = (Config->SourceLabel != NULL) && (StrCmp (Config->SourceLabel, L"built-in configuration") == 0);
  RecoveryStatus[0] = L'\0';

  if (!Countdown) {
    RemainingMs = HasInput ? -1 : (INTN)Config->FallbackTimeout * 1000;
  } else if (Config->Timeout < 0) {
    RemainingMs = HasInput ? -1 : (INTN)Config->FallbackTimeout * 1000;
  } else {
    RemainingMs = Config->Timeout * 1000;
  }

  RotateMs = Config->RotateSeconds * 1000;
  if (!HasInput && (RotateMs == 0)) {
    RotateMs = DEFAULT_ROTATE_SEC * 1000;
  }

  UniXNUUiDrawFrame (Ui, Config);
  DrawSelection (Ui, Config, Selected, Selected, TRUE);

  UniXNUUiDrawStatus (
    Ui,
    1,
    HasInput ? L"Up/Down: select    Power/Enter: boot    1-9: boot entry"
             : L"No input device: the default entry boots when the timer ends"
    );
  if (Ui->Notice[0] != L'\0') {
    UniXNUUiDrawStatus (Ui, 2, Ui->Notice);
  }

  if (Builtin) {
    DrawRecoveryStatus (Ui, RecoveryStatus);
  }

  UniXNULog (
    "menu: shown %u entries, default %u '%a', timeout %d ms, input %a, rotate %u ms",
    (UINT32)Count,
    (UINT32)Config->DefaultIndex,
    (Config->Entries[Config->DefaultIndex].Id != NULL) ? Config->Entries[Config->DefaultIndex].Id : "?",
    (INT32)RemainingMs,
    HasInput ? "yes" : "no",
    (UINT32)RotateMs
    );

  if (RemainingMs == 0) {
    UniXNULog ("menu: timeout 0, booting default");
    return Config->DefaultIndex;
  }

  Status = gBS->CreateEvent (EVT_TIMER, TPL_CALLBACK, NULL, NULL, &Timer);
  if (EFI_ERROR (Status)) {
    return Config->DefaultIndex;
  }

  gBS->SetTimer (Timer, TimerPeriodic, EFI_TIMER_PERIOD_MILLISECONDS (TICK_MS));

  EventCount = 0;
  Events[EventCount++] = Timer;
  if (gST->ConIn != NULL) {
    Events[EventCount++] = gST->ConIn->WaitForKey;
  }

#if T733_USB_MENU
  // Serial selection remains limited to the initial menu. Consume the
  // diagnostic opportunity even if USB is unavailable on this invocation.
  BOOLEAN Diagnostic = !Countdown && T733TakeDiagnostic ();
  if ((Countdown || Diagnostic) && !Builtin && HasInput && T733UsbStart (Config)) {
    UniXNUUiDrawStatus (Ui, 2, Diagnostic ? L"USB last status only   |   Volume keys take local control"
                                         : L"USB menu ready   |   Volume keys take local control");
  }
#endif
  UserActive      = FALSE;
  RotateAccum     = 0;
  LastShownSecond = -2;
  for ( ; ;) {
    INTN  Second = (RemainingMs < 0) ? -1 : (RemainingMs + 999) / 1000;

    if (Second != LastShownSecond) {
      DrawCountdown (Ui, Config, RemainingMs, HasInput);
      LastShownSecond = Second;
    }

    Status = gBS->WaitForEvent (EventCount, Events, &Signaled);
    if (EFI_ERROR (Status)) {
#if T733_USB_MENU
      // A highlighted entry alone is never a request to reboot.
      Selected = Config->DefaultIndex;
#endif
      break;
    }

#if T733_USB_MENU
    if (Signaled == 0 && EventCount > 1 && !EFI_ERROR (gBS->CheckEvent (Events[1]))) {
      Signaled = 1;
    }
#endif
    Previous = Selected;
    if (Signaled == 0) {
#if T733_USB_MENU
      if (!UserActive && T733UsbPoll (&Selected)) {
        break;
      }
#endif
      if (Builtin) {
        DrawRecoveryStatus (Ui, RecoveryStatus);
      }

      if (RemainingMs > 0) {
        RemainingMs -= TICK_MS;
        if (RemainingMs <= 0) {
          UniXNULog ("menu: timeout, booting default %u", (UINT32)Config->DefaultIndex);
          Selected = Config->DefaultIndex;
          break;
        }
      }

      if (!UserActive && (RotateMs > 0) && (Count > 1)) {
        RotateAccum += TICK_MS;
        if (RotateAccum >= RotateMs) {
          RotateAccum = 0;
          Selected    = (Selected + 1) % Count;
        }
      }
    } else {
      if (EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
        continue;
      }

#if T733_USB_MENU
      if (!UserActive) {
        T733UsbStop ();
      }
#endif
      DrawKeyValue (Ui, &Key);

      if (!UserActive) {
        //
        // The first key takes over: no more countdown or rotation, and the
        // highlight returns to the default before the key applies.
        //
        UserActive  = TRUE;
        RemainingMs = -1;
        Selected    = Config->DefaultIndex;
      }

      if ((Key.ScanCode == SCAN_UP) || (Key.UnicodeChar == L'k')) {
        Selected = (Selected + Count - 1) % Count;
      } else if ((Key.ScanCode == SCAN_DOWN) || (Key.UnicodeChar == L'j')) {
        Selected = (Selected + 1) % Count;
      } else if (Key.ScanCode == SCAN_HOME) {
        Selected = 0;
      } else if (Key.ScanCode == SCAN_END) {
        Selected = Count - 1;
      } else if ((Key.UnicodeChar >= L'1') && (Key.UnicodeChar <= L'9') && ((UINTN)(Key.UnicodeChar - L'1') < Count)) {
        Selected = Key.UnicodeChar - L'1';
        UniXNULog ("menu: key %c, booting %u", Key.UnicodeChar, (UINT32)Selected);
        break;
      } else if (IsConfirmKey (&Key)) {
        UniXNULog ("menu: enter, booting %u", (UINT32)Selected);
        break;
      }
    }

    if (Selected != Previous) {
      DrawSelection (Ui, Config, Selected, Previous, FALSE);
    }
  }

  gBS->SetTimer (Timer, TimerCancel, 0);
  gBS->CloseEvent (Timer);
#if T733_USB_MENU
  if (!T733UsbStop ()) {
    UniXNUUiDrawStatus (Ui, 2, L"USB did not stop. Power off before booting.");
    gRT->ResetSystem (EfiResetShutdown, EFI_DEVICE_ERROR, 0, NULL);
    CpuDeadLoop ();
  }
#endif
  return Selected;
}

//
// The Tools submenu reuses the ordinary menu loop against a temporary config
// whose entries are the installed menu plugins plus a leading Back entry. The
// selected plugin draws between the header and footer; DrawStatus lets it
// update the footer without owning it.
//
STATIC UNIXNU_UI  *mToolsUi;

STATIC
VOID
EFIAPI
ToolsDrawStatus (
  IN CONST UNIXNU_MENU_PLUGIN_PROTOCOL  *This,
  IN UINTN                              Line,
  IN CONST CHAR16                       *Text
  )
{
  (VOID)This;
  if (mToolsUi != NULL) {
    UniXNUUiDrawStatus (mToolsUi, Line, Text);
  }
}

VOID
UniXNUMenuRunTools (
  IN UNIXNU_UI      *Ui,
  IN UNIXNU_CONFIG  *Config
  )
{
  EFI_STATUS                   Status;
  EFI_HANDLE                   *Handles;
  UINTN                        HandleCount;
  UINTN                        Index;
  UINTN                        PluginCount;
  UNIXNU_MENU_PLUGIN_PROTOCOL  **Plugins;
  UNIXNU_ENTRY                 *Entries;
  UNIXNU_CONFIG                Tools;
  UNIXNU_PLUGIN_RECT           Content;
  UINTN                        Selected;
  CHAR16                       SavedNotice[sizeof (Ui->Notice) / sizeof (Ui->Notice[0])];

  if (Ui->Mode != UniXNUUiGraphics) {
    return;
  }

  Handles     = NULL;
  Plugins     = NULL;
  Entries     = NULL;
  PluginCount = 0;

  Status = gBS->LocateHandleBuffer (
                  ByProtocol,
                  &gUniXNUMenuPluginProtocolGuid,
                  NULL,
                  &HandleCount,
                  &Handles
                  );
  if (EFI_ERROR (Status) || (HandleCount == 0)) {
    UniXNULog ("tools: no menu plugins installed");
    goto Done;
  }

  Plugins = AllocateZeroPool (HandleCount * sizeof (*Plugins));
  if (Plugins == NULL) {
    goto Done;
  }

  for (Index = 0; Index < HandleCount; Index++) {
    UNIXNU_MENU_PLUGIN_PROTOCOL  *Plugin;

    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gUniXNUMenuPluginProtocolGuid, (VOID **)&Plugin)) ||
        (Plugin == NULL) ||
        (Plugin->Signature != UNIXNU_MENU_PLUGIN_PROTOCOL_SIGNATURE) ||
        (Plugin->Version != UNIXNU_MENU_PLUGIN_PROTOCOL_VERSION) ||
        (Plugin->Run == NULL))
    {
      continue;
    }

    Plugins[PluginCount++] = Plugin;
  }

  if (PluginCount == 0) {
    UniXNULog ("tools: %u handle(s), none usable", (UINT32)HandleCount);
    goto Done;
  }

  Entries = AllocateZeroPool ((PluginCount + 1) * sizeof (*Entries));
  if (Entries == NULL) {
    goto Done;
  }

  //
  // Back is first so a first key press cannot launch a tool; the default
  // highlight starts on Back and any Up/Down/Enter press takes over cleanly.
  //
  Entries[0].Id     = "back";
  Entries[0].Title  = L"Back";
  Entries[0].Type   = UniXNUEntryAction;
  Entries[0].Action = UniXNUActionNone;
  for (Index = 0; Index < PluginCount; Index++) {
    Entries[Index + 1].Id     = "tool";
    Entries[Index + 1].Title  = (CHAR16 *)Plugins[Index]->Title;
    Entries[Index + 1].Type   = UniXNUEntryAction;
    Entries[Index + 1].Action = UniXNUActionNone;
  }

  Tools              = *Config;
  Tools.Entries      = Entries;
  Tools.EntryCount   = PluginCount + 1;
  Tools.DefaultIndex = 0;
  Tools.Timeout      = -1;
  Tools.Error[0]     = '\0';
  Tools.Notice[0]    = '\0';

  CopyMem (SavedNotice, Ui->Notice, sizeof (SavedNotice));
  Ui->Notice[0] = L'\0';
  for ( ; ;) {
    Selected = UniXNUMenuRun (Ui, &Tools, FALSE);
    if ((Selected == 0) || (Selected > PluginCount)) {
      break;
    }

    Content.X      = 0;
    Content.Y      = (UINT32)Ui->ContentTop;
    Content.Width  = Ui->Width;
    Content.Height = (UINT32)((Ui->ContentBottom > Ui->ContentTop) ? Ui->ContentBottom - Ui->ContentTop : 0);

    mToolsUi = Ui;
    Plugins[Selected - 1]->Run (
                            Plugins[Selected - 1],
                            Ui->Gop,
                            &Content,
                            ToolsDrawStatus
                            );
    mToolsUi = NULL;
  }

  CopyMem (Ui->Notice, SavedNotice, sizeof (SavedNotice));

Done:
  if (Entries != NULL) {
    FreePool (Entries);
  }

  if (Plugins != NULL) {
    FreePool (Plugins);
  }

  if (Handles != NULL) {
    FreePool (Handles);
  }
}

BOOLEAN
UniXNUMenuConfirm (
  IN  UNIXNU_UI      *Ui,
  IN  UNIXNU_ENTRY   *Entry,
  OUT UINTN      *Choice
  )
{
  EFI_INPUT_KEY  Key;
  UINTN          Index;
  UINTN          Shown;
  UINTN          Items;
  CHAR16         Line[160];

  *Choice = 0;
  if ((gST->ConIn == NULL) || (CountInputDevices () == 0)) {
    UniXNULog ("menu: confirmation needs an input device, cancelled");
    return FALSE;
  }

  //
  // With choices the items are the choices and then Cancel, and Cancel is shown first, so the first press cannot confirm anything.
  //
  Items = (Entry->ConfirmCount > 0) ? Entry->ConfirmCount + 1 : 0;
  Shown = Items > 0 ? Items - 1 : 0;

  UnicodeSPrint (Line, sizeof (Line), L"%s", Entry->Confirm);
  UniXNUUiDrawStatus (Ui, 0, Line);
  UniXNUUiDrawStatus (Ui, 2, Items > 0 ? L"Volume keys: choose     Power key: confirm" : L"Power key = confirm     any other key = cancel");

  //
  // The press that chose the entry, and anything typed since, must not answer the question.
  //
  gBS->Stall (500000);
  while (!EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
  }

  for ( ; ;) {
    if (Items > 0) {
      UnicodeSPrint (Line, sizeof (Line), L"<  %s  >", (Shown + 1 == Items) ? L"Cancel" : Entry->ConfirmTitles[Shown]);
      UniXNUUiDrawStatus (Ui, 1, Line);
    } else {
      UniXNUUiDrawStatus (Ui, 1, L"");
    }

    if (EFI_ERROR (gBS->WaitForEvent (1, &gST->ConIn->WaitForKey, &Index))) {
      return FALSE;
    }

    if (EFI_ERROR (gST->ConIn->ReadKeyStroke (gST->ConIn, &Key))) {
      continue;
    }

    DrawKeyValue (Ui, &Key);

    if (Items > 0) {
      if (Key.ScanCode == SCAN_UP) {
        Shown = (Shown + Items - 1) % Items;
        continue;
      }

      if (Key.ScanCode == SCAN_DOWN) {
        Shown = (Shown + 1) % Items;
        continue;
      }
    }

    if (IsConfirmKey (&Key)) {
      if (Items > 0) {
        if (Shown + 1 == Items) {
          return FALSE;
        }

        *Choice = Shown;
      }

      UniXNULog ("menu: confirmed '%a' choice %u", (Entry->Id != NULL) ? Entry->Id : "?", (UINT32)*Choice);
      return TRUE;
    }

    return FALSE;
  }
}
