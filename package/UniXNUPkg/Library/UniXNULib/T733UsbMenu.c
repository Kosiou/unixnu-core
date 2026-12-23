/** @file
  SM-T733 boot menu CDC ACM. No shell, storage or arbitrary menu indices.
  SPDX-License-Identifier: BSD-2-Clause-Patent
**/
#include "Internal.h"
#if T733_USB_MENU
#include <Protocol/UsbFunctionIo.h>

#define RX EfiUsbEndpointDirectionDeviceRx
#define TX EfiUsbEndpointDirectionDeviceTx
#define CAPACITY 512

STATIC EFI_USB_DEVICE_DESCRIPTOR Device = {
  18, 1, 0x0200, 2, 0, 0, 64, 0x1209, 0x0001, 0x0100, 1, 2, 3, 1
};
STATIC EFI_USB_CONFIG_DESCRIPTOR Config = {9, 2, 67, 2, 1, 0, 0x80, 250};
STATIC EFI_USB_INTERFACE_DESCRIPTOR Acm = {9, 4, 0, 0, 1, 2, 2, 1, 0};
STATIC EFI_USB_INTERFACE_DESCRIPTOR Data = {9, 4, 1, 0, 2, 10, 0, 0, 0};
STATIC CONST UINT8 Functional[] = {
  5, 0x24, 0, 0x10, 1,  5, 0x24, 1, 0, 1,
  4, 0x24, 2, 2,        5, 0x24, 6, 0, 1
};
STATIC EFI_USB_ENDPOINT_DESCRIPTOR Notification = {7, 5, 0x82, 3, 16, 4};
STATIC EFI_USB_ENDPOINT_DESCRIPTOR Out = {7, 5, 1, 2, 512, 0};
STATIC EFI_USB_ENDPOINT_DESCRIPTOR In = {7, 5, 0x81, 2, 512, 0};
STATIC EFI_USB_ENDPOINT_DESCRIPTOR *Interrupts[] = {&Notification};
STATIC EFI_USB_ENDPOINT_DESCRIPTOR *Streams[] = {&Out, &In};
STATIC EFI_USB_INTERFACE_INFO ControlInfo = {&Acm, Interrupts};
STATIC EFI_USB_INTERFACE_INFO DataInfo = {&Data, Streams};
STATIC EFI_USB_INTERFACE_INFO *Interfaces[] = {&ControlInfo, &DataInfo};
STATIC EFI_USB_CONFIG_INFO ConfigInfo = {&Config, Interfaces};
STATIC EFI_USB_CONFIG_INFO *Configs[] = {&ConfigInfo};
STATIC EFI_USB_DEVICE_INFO Info = {&Device, Configs};

typedef enum {Idle, DataIn, LineOut, StatusIn, StatusOut} CONTROL;
typedef enum {Waiting, Receiving, Sending} STREAM;
STATIC struct {
  EFI_USBFN_IO_PROTOCOL *Io;
  UINT8 *Ep0;
  UINT8 *Bulk;
  UINT8 Line[7];
  UINT8 Configuration;
  UINT8 Next;
  BOOLEAN Change;
  BOOLEAN HighSpeed;
  BOOLEAN Started;
  BOOLEAN Failed;
  BOOLEAN Armed;
  BOOLEAN BadLine;
  CONTROL Control;
  STREAM Stream;
  UINTN Expected;
  UINTN ReplyLength;
  CHAR8 Command[32];
  UINTN Used;
  UINTN Pending;
  UINTN Chosen;
  UINTN Stock;
  UINTN Test;
  UINTN Recovery;
} Port;

STATIC UNIXNU_ENTRY *mRecovery;

STATIC UINTN
FindEntry (UNIXNU_CONFIG *Menu, CONST CHAR8 *Id, CONST CHAR16 *Path)
{
  UINTN Found = MAX_UINTN;
  for (UINTN I = 0; I < Menu->EntryCount; I++) {
    UNIXNU_ENTRY *E = &Menu->Entries[I];
    if (E->Id == NULL || AsciiStrCmp (E->Id, Id) != 0) {
      continue;
    }
    if (Found != MAX_UINTN || E->Type != UniXNUEntryXnu || E->Confirm != NULL ||
        E->ConfirmCount != 0 || E->Path == NULL || StrCmp (E->Path, Path) != 0 ||
        E->Args == NULL || StrStr (E->Args, L"sheng-data-reset") != NULL) {
      return MAX_UINTN;
    }
    Found = I;
  }
  return Found;
}

// Append only to this board's normal interactive menu. No TOML action or
// user-supplied name can designate a recovery entry.
UNIXNU_ENTRY *
T733AppendRecovery (UNIXNU_CONFIG *Menu)
{
  UINTN Count = Menu->EntryCount;
  UNIXNU_ENTRY *Entries;
  mRecovery = NULL;
  if (Menu->Volume == NULL || Menu->Timeout >= 0 || Menu->DefaultIndex >= Count ||
      Count >= MAX_UINTN / sizeof (*Entries) ||
      FindEntry (Menu, "xnu", L"\\EFI\\UniXNU\\Payloads\\kernel.macho") != Menu->DefaultIndex) {
    return NULL;
  }
  Entries = ReallocatePool (Count * sizeof (*Entries), (Count + 1) * sizeof (*Entries), Menu->Entries);
  if (Entries == NULL) {
    return NULL;
  }
  Menu->Entries = Entries;
  Menu->EntryCount = Count + 1;
  mRecovery = &Entries[Count];
  ZeroMem (mRecovery, sizeof (*mRecovery));
  mRecovery->Type = UniXNUEntryAction;
  mRecovery->Title = L"Reboot to TWRP";
  return mRecovery;
}

STATIC VOID
ResetStream (VOID)
{
  Port.Stream = Waiting;
  Port.Pending = Port.Chosen = MAX_UINTN;
  Port.Used = 0;
  Port.Armed = Port.BadLine = FALSE;
}

STATIC VOID
Transfer (UINT8 Ep, EFI_USBFN_ENDPOINT_DIRECTION Direction, UINTN Length)
{
  UINTN Size = Length;
  if (EFI_ERROR (Port.Io->Transfer (Port.Io, Ep, Direction, &Size, Ep ? Port.Bulk : Port.Ep0)) ||
      Size != Length) {
    Port.Failed = TRUE;
  }
}

STATIC VOID
ControlTransfer (CONTROL State, UINTN Length)
{
  Port.Expected = Length;
  Port.Control = State;
  Transfer (0, (State == StatusOut || State == LineOut) ? RX : TX, Length);
}

STATIC UINTN
Descriptor (UINT16 Value)
{
  CONST CHAR16 *Strings[] = {NULL, L"T733", L"T733 Boot Menu", L"T733UEFI001"};
  CONST UINT8 Qualifier[] = {10, 6, 0, 2, 2, 0, 0, 64, 1, 0};
  UINT8 *B = Port.Ep0;
  UINT8 Index = (UINT8)Value;
  BOOLEAN High;
  switch (Value) {
    case 0x100:
      CopyMem (B, &Device, sizeof (Device));
      return sizeof (Device);
    case 0x600:
      CopyMem (B, Qualifier, sizeof (Qualifier));
      return sizeof (Qualifier);
    case 0x200:
    case 0x700:
      High = Value == 0x200 ? Port.HighSpeed : !Port.HighSpeed;
      CopyMem (B, &Config, 9);
      B[1] = (UINT8)(Value >> 8);
      CopyMem (B + 9, &Acm, 9);
      CopyMem (B + 18, Functional, sizeof (Functional));
      CopyMem (B + 37, &Notification, 7);
      B[43] = High ? 4 : 1;
      CopyMem (B + 44, &Data, 9);
      CopyMem (B + 53, &Out, 7);
      CopyMem (B + 60, &In, 7);
      B[57] = B[64] = High ? 0 : 64;
      B[58] = B[65] = High ? 2 : 0;
      return Config.TotalLength;
    case 0x300:
      B[0] = 4; B[1] = 3; B[2] = 9; B[3] = 4;
      return 4;
    case 0x301:
    case 0x302:
    case 0x303:
      B[0] = (UINT8)StrSize (Strings[Index]);
      B[1] = 3;
      CopyMem (B + 2, Strings[Index], B[0] - 2);
      return B[0];
    default:
      return 0;
  }
}

STATIC VOID
Setup (EFI_USB_DEVICE_REQUEST *R)
{
  BOOLEAN Stall = TRUE;
  UINT16 Key = (UINT16)((R->RequestType << 8) | R->Request);
  UINT16 V = R->Value, I = R->Index, L = R->Length;
  UINTN Size = 0;
  Port.Control = Idle;
  Port.Change = FALSE;
  ZeroMem (Port.Ep0, CAPACITY);
  if (Key == 0x8006 && L > 0) {
    Size = Descriptor (V);
  } else if (Key == 0x8008 && I == 0 && V == 0 && L == 1) {
    Port.Ep0[0] = Port.Configuration;
    Size = 1;
  } else if ((Key == 0x8000 || Key == 0x8100 || Key == 0x8200) && L == 2 && V == 0) {
    Size = 2;
  } else if (Key == 0x810A && I <= 1 && V == 0 && L == 1 && Port.Configuration) {
    Size = 1;
  } else if ((Key == 9 && V <= 1 && I == 0 && L == 0) ||
             (Key == 0x010B && V == 0 && I <= 1 && L == 0 && Port.Configuration)) {
    // USBFN resets non-control endpoints on either request.
    ResetStream ();
    Port.Next = Key == 9 ? (UINT8)V : Port.Configuration;
    Port.Configuration = 0;
    Port.Change = TRUE;
    ControlTransfer (StatusIn, 0);
    return;
  } else if (Key == 0x2120 && I == 0 && V == 0 && L == 7 && Port.Configuration) {
    ControlTransfer (LineOut, 7);
    return;
  } else if (Key == 0xA121 && I == 0 && V == 0 && L == 7 && Port.Configuration) {
    CopyMem (Port.Ep0, Port.Line, 7);
    Size = 7;
  } else if (Key == 0x2122 && I == 0 && L == 0 && Port.Configuration) {
    if (!(V & 1)) {
      Port.Armed = FALSE;
      Port.Used = 0;
      Port.Pending = MAX_UINTN;
    }
    ControlTransfer (StatusIn, 0);
    return;
  }
  if (Size != 0) {
    ControlTransfer (DataIn, MIN (Size, L));
  } else if (EFI_ERROR (Port.Io->SetEndpointStallState (Port.Io, 0, RX, &Stall))) {
    Port.Failed = TRUE;
  }
}

STATIC VOID
ControlDone (EFI_USBFN_TRANSFER_RESULT *Result)
{
  CONTROL State = Port.Control;
  if (State == Idle || Result->Buffer != Port.Ep0 || Port.Expected != Result->BytesTransferred ||
      Result->Direction != ((State == StatusOut || State == LineOut) ? RX : TX)) {
    Port.Failed = TRUE;
    return;
  }
  if (State == DataIn) {
    ControlTransfer (StatusOut, 0);
  } else if (State == LineOut) {
    CopyMem (Port.Line, Port.Ep0, 7);
    ControlTransfer (StatusIn, 0);
  } else {
    Port.Control = Idle;
    if (Port.Change) {
      Port.Change = FALSE;
      Port.Configuration = Port.Next;
    }
  }
}

// One printable line at a time. A boot request requires a preceding query
// in this USB session. Framing errors discard the entire line, including suffixes.
// Application lifetime only. A new instance cannot report a previous
// invocation. Never persist status, touch firmware variables or echo args.
STATIC CHAR8 mLast[] = "T733 LAST RETURNED 0 0000000000000000\n";
STATIC BOOLEAN mReturned;
STATIC BOOLEAN mRemoteXnu;
STATIC BOOLEAN mLastOnly;

// The initial serial choice is consumed. If the XNU loader actually returned,
// allow only a status read on the immediately following menu. A physical
// selection, a tools menu, and recovery actions never enable this path.
BOOLEAN
T733TakeDiagnostic (VOID)
{
  mLastOnly = mRemoteXnu && mReturned;
  mRemoteXnu = FALSE;
  return mLastOnly;
}

VOID
T733BootStage (UINTN Stage)
{
  mReturned = FALSE;
  mLast[sizeof ("T733 LAST RETURNED ") - 1] = (CHAR8)('0' + Stage);
}

VOID
T733BootReturned (EFI_STATUS Status)
{
  for (UINTN I = 0; I < 16; ++I) {
    mLast[sizeof (mLast) - 3 - I] = "0123456789ABCDEF"[Status & 15];
    Status >>= 4;
  }
  mReturned = TRUE;
}

STATIC CONST CHAR8 *
Parse (UINT8 *Bytes, UINTN Size)
{
  CONST CHAR8 *Reply = "T733 REJECT\n";
  for (UINTN I = 0; I < Size; ++I) {
    UINT8 C = Bytes[I];
    if (C != '\n') {
      if (C < 32 || C > 126 || Port.Used >= sizeof (Port.Command) - 1) {
        Port.BadLine = TRUE;
      } else if (!Port.BadLine) {
        Port.Command[Port.Used++] = (CHAR8)C;
      }
      continue;
    }
    Port.Command[Port.Used] = 0;
    Port.Pending = MAX_UINTN;
    if (!Port.BadLine && I + 1 == Size) {
      if (AsciiStrCmp (Port.Command, "T733 LAST") == 0) {
        Port.Armed = FALSE;
        Port.Used = 0;
        return mReturned ? mLast : "T733 LAST FRESH\n";
      }
      if (mLastOnly) {
        Port.Armed = FALSE;
        Port.Used = 0;
        return Reply;
      }
      if (AsciiStrCmp (Port.Command, "T733 STATUS") == 0) {
        Port.Armed = TRUE;
        Port.Used = 0;
        if (Port.Recovery != MAX_UINTN) {
          return Port.Test == MAX_UINTN ? "T733 MENU 2 STOCK TWRP\n" : "T733 MENU 2 STOCK TEST TWRP\n";
        }
        return Port.Test == MAX_UINTN ? "T733 MENU 1 STOCK\n" : "T733 MENU 1 STOCK TEST\n";
      }
      if (Port.Armed && AsciiStrCmp (Port.Command, "T733 BOOT STOCK") == 0) {
        Port.Pending = Port.Stock;
        Reply = "T733 OK STOCK\n";
      } else if (Port.Armed && Port.Test != MAX_UINTN &&
                 AsciiStrCmp (Port.Command, "T733 BOOT TEST") == 0) {
        Port.Pending = Port.Test;
        Reply = "T733 OK TEST\n";
      } else if (Port.Armed && Port.Recovery != MAX_UINTN &&
                 AsciiStrCmp (Port.Command, "T733 BOOT TWRP") == 0) {
        Port.Pending = Port.Recovery;
        Reply = "T733 OK TWRP\n";
      }
    }
    Port.Armed = FALSE;
    Port.Used = 0;
    Port.BadLine = I + 1 != Size && Bytes[Size - 1] != '\n';
    return Reply;
  }
  return NULL;
}

STATIC VOID
BulkDone (EFI_USBFN_TRANSFER_RESULT *Result)
{
  CONST CHAR8 *Reply;
  if (Result->Buffer != Port.Bulk || Result->BytesTransferred > CAPACITY) {
    Port.Failed = TRUE;
  } else if (Port.Stream == Receiving && Result->Direction == RX) {
    Reply = Parse (Port.Bulk, Result->BytesTransferred);
    Port.Stream = Waiting;
    if (Reply != NULL) {
      Port.ReplyLength = AsciiStrLen (Reply);
      CopyMem (Port.Bulk, Reply, Port.ReplyLength);
      Port.Stream = Sending;
      Transfer (1, TX, Port.ReplyLength);
    }
  } else if (Port.Stream == Sending && Result->Direction == TX &&
             Port.ReplyLength == Result->BytesTransferred) {
    Port.Stream = Waiting;
    Port.Chosen = Port.Pending;
    Port.Pending = MAX_UINTN;
  } else {
    Port.Failed = TRUE;
  }
}

BOOLEAN
T733UsbStop (VOID)
{
  if (Port.Io != NULL) {
    if (Port.Started) {
      // Never release a DMA buffer or hand off to the OS while USB is active.
      if (Port.Stream != Waiting) {
        Port.Io->AbortTransfer (Port.Io, 1, Port.Stream == Receiving ? RX : TX);
      }
      if (EFI_ERROR (Port.Io->StopController (Port.Io))) {
        return FALSE;
      }
    }
    if (Port.Ep0 != NULL) {
      Port.Io->FreeTransferBuffer (Port.Io, Port.Ep0);
    }
    if (Port.Bulk != NULL) {
      Port.Io->FreeTransferBuffer (Port.Io, Port.Bulk);
    }
  }
  ZeroMem (&Port, sizeof (Port));
  return TRUE;
}

BOOLEAN
T733UsbStart (UNIXNU_CONFIG *Menu)
{
  CONST UINT8 DefaultLine[] = {0, 0xc2, 1, 0, 0, 0, 8};
  if (Port.Io != NULL) {
    return FALSE;
  }
  Port.Recovery = Menu->EntryCount != 0 && mRecovery == &Menu->Entries[Menu->EntryCount - 1]
                  ? Menu->EntryCount - 1 : MAX_UINTN;
  Port.Stock = FindEntry (Menu, "xnu", L"\\EFI\\UniXNU\\Payloads\\kernel.macho");
  Port.Test = FindEntry (Menu, "xnu-wpss-probe", L"\\EFI\\UniXNU\\Payloads\\wpss.macho");
  if (Port.Stock == MAX_UINTN || Menu->Timeout >= 0 ||
      EFI_ERROR (gBS->LocateProtocol (&gEfiUsbFunctionIoProtocolGuid, NULL, (VOID **)&Port.Io))) {
    return FALSE;
  }
  CopyMem (Port.Line, DefaultLine, 7);
  Port.HighSpeed = TRUE;
  ResetStream ();
  if (EFI_ERROR (Port.Io->AllocateTransferBuffer (Port.Io, CAPACITY, (VOID **)&Port.Ep0)) ||
      EFI_ERROR (Port.Io->AllocateTransferBuffer (Port.Io, CAPACITY, (VOID **)&Port.Bulk)) ||
      EFI_ERROR (Port.Io->StartController (Port.Io))) {
    T733UsbStop ();
    return FALSE;
  }
  Port.Started = TRUE;
  if (EFI_ERROR (Port.Io->ConfigureEnableEndpoints (Port.Io, &Info))) {
    T733UsbStop ();
    return FALSE;
  }
  return TRUE;
}

BOOLEAN
T733UsbPoll (UINTN *Selected)
{
  EFI_USBFN_MESSAGE Message;
  EFI_USBFN_MESSAGE_PAYLOAD Payload;
  EFI_STATUS Status;
  if (!Port.Started || Port.Failed) {
    return FALSE;
  }
  for (UINTN Budget = 0; Budget < 32; ++Budget) {
    UINTN Size = sizeof (Payload);
    Status = Port.Io->EventHandler (Port.Io, &Message, &Size, &Payload);
    if (Status == EFI_NOT_READY || (!EFI_ERROR (Status) && Message == EfiUsbMsgNone)) {
      break;
    }
    if (EFI_ERROR (Status)) {
      Port.Failed = TRUE;
      break;
    }
    switch (Message) {
      case EfiUsbMsgSetupPacket:
        Setup (&Payload.udr);
        break;
      case EfiUsbMsgEndpointStatusChangedRx:
      case EfiUsbMsgEndpointStatusChangedTx:
        if (Payload.utr.TransferStatus == UsbTransferStatusComplete) {
          if (Payload.utr.EndpointIndex == 0) {
            ControlDone (&Payload.utr);
          } else if (Payload.utr.EndpointIndex == 1) {
            BulkDone (&Payload.utr);
          }
        } else if (Payload.utr.TransferStatus != UsbTransferStatusActive &&
                   Payload.utr.TransferStatus != UsbTransferStatusAborted) {
          Port.Failed = TRUE;
        }
        break;
      case EfiUsbMsgBusEventReset:
      case EfiUsbMsgBusEventDetach:
        ResetStream ();
        Port.Configuration = 0;
        Port.Control = Idle;
        Port.Change = FALSE;
        break;
      case EfiUsbMsgBusEventSpeed:
        Port.HighSpeed = Payload.ubs == UsbBusSpeedHigh;
        Port.Failed = !Port.HighSpeed && Payload.ubs != UsbBusSpeedFull;
        break;
      default:
        break;
    }
    if (Port.Failed || Port.Chosen != MAX_UINTN) {
      break;
    }
  }
  if (!Port.Failed && Port.Configuration && Port.Stream == Waiting &&
      Port.Chosen == MAX_UINTN && Port.Control == Idle) {
    Port.Stream = Receiving;
    Transfer (1, RX, CAPACITY);
  }
  if (Port.Failed) {
    T733UsbStop ();
  } else if (Port.Chosen != MAX_UINTN) {
    if (mLastOnly) {
      Port.Chosen = MAX_UINTN;
      return FALSE;
    }
    mRemoteXnu = Port.Chosen == Port.Stock || Port.Chosen == Port.Test;
    *Selected = Port.Chosen;
    return TRUE;
  }
  return FALSE;
}
#endif
