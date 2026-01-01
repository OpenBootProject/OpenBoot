// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host shim: the BaseLib / BaseMemoryLib / MemoryAllocationLib symbols that AmlLib and AcpiHelperLib link against,
 * on libc. DebugLib and PcdLib need none (MDEPKG_NDEBUG, and the one fixed PCD is -include'd by test.sh). */
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/BaseLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/MemoryAllocationLib.h>

VOID *EFIAPI AllocatePool(UINTN Size) { return malloc(Size); }
VOID *EFIAPI AllocateZeroPool(UINTN Size) { return calloc(1, Size); }
VOID *EFIAPI AllocateCopyPool(UINTN Size, CONST VOID *Buffer)
{
    VOID *Copy = malloc(Size);
    if (Copy != NULL)
        memcpy(Copy, Buffer, Size);
    return Copy;
}
VOID EFIAPI FreePool(VOID *Buffer) { free(Buffer); }

VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }
VOID *EFIAPI SetMem(VOID *Buffer, UINTN Length, UINT8 Value) { return memset(Buffer, Value, Length); }
INTN EFIAPI CompareMem(CONST VOID *A, CONST VOID *B, UINTN Length) { return memcmp(A, B, Length); }

UINTN EFIAPI AsciiStrLen(CONST CHAR8 *String) { return strlen(String); }
UINTN EFIAPI StrSize(CONST CHAR16 *String)
{
    UINTN Length = 0;
    while (String[Length] != 0)
        Length++;
    return (Length + 1) * sizeof(CHAR16);
}
UINT32 EFIAPI SwapBytes32(UINT32 Value) { return __builtin_bswap32(Value); }

LIST_ENTRY *EFIAPI InitializeListHead(LIST_ENTRY *List)
{
    List->ForwardLink = List;
    List->BackLink = List;
    return List;
}
BOOLEAN EFIAPI IsListEmpty(CONST LIST_ENTRY *List) { return List->ForwardLink == List; }
LIST_ENTRY *EFIAPI InsertHeadList(LIST_ENTRY *Head, LIST_ENTRY *Entry)
{
    Entry->ForwardLink = Head->ForwardLink;
    Entry->BackLink = Head;
    Entry->ForwardLink->BackLink = Entry;
    Head->ForwardLink = Entry;
    return Head;
}
LIST_ENTRY *EFIAPI InsertTailList(LIST_ENTRY *Head, LIST_ENTRY *Entry)
{
    Entry->ForwardLink = Head;
    Entry->BackLink = Head->BackLink;
    Entry->BackLink->ForwardLink = Entry;
    Head->BackLink = Entry;
    return Head;
}
LIST_ENTRY *EFIAPI RemoveEntryList(CONST LIST_ENTRY *Entry)
{
    Entry->ForwardLink->BackLink = Entry->BackLink;
    Entry->BackLink->ForwardLink = Entry->ForwardLink;
    return Entry->ForwardLink;
}
BOOLEAN EFIAPI IsNodeInList(CONST LIST_ENTRY *List, CONST LIST_ENTRY *Node)
{
    CONST LIST_ENTRY *Entry = List->ForwardLink;
    while (Entry != List) {
        if (Entry == Node)
            return TRUE;
        Entry = Entry->ForwardLink;
    }
    return FALSE;
}
