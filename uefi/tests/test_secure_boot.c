// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host test for the pure secure-boot logic (signature-list bounds, the
 * single-entry PK rule, the one-shot decision and the AUTHINFO2 update
 * builder). Compiles SecureBootLogic.c directly, like the other uefi host
 * tests. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <Base.h>
#include <Library/BaseLib.h>

/* The edk2 memory/GUID libraries are not linked here: the logic file only
 * uses CopyGuid/CopyMem/gEfiCertPkcs7Guid, supplied below against libc. */
#include "../OpenBootPkg/Drivers/OpenBootSecureBootDxe/SecureBootLogic.c"

VOID *
EFIAPI
CopyMem (
  OUT VOID       *DestinationBuffer,
  IN  CONST VOID *SourceBuffer,
  IN  UINTN      Length
  )
{
  return memmove (DestinationBuffer, SourceBuffer, Length);
}

GUID *
EFIAPI
CopyGuid (
  OUT GUID       *DestinationGuid,
  IN  CONST GUID *SourceGuid
  )
{
  return memcpy (DestinationGuid, SourceGuid, sizeof (GUID));
}

EFI_GUID  gEfiCertPkcs7Guid = { 0x4aafd29d, 0x68df, 0x49ee, { 0x8a, 0xa9, 0x34, 0x7d, 0x37, 0x56, 0x65, 0xa7 } };

BOOLEAN
EFIAPI
CompareGuid (
  IN CONST GUID  *Guid1,
  IN CONST GUID  *Guid2
  )
{
  return memcmp (Guid1, Guid2, sizeof (GUID)) == 0;
}

#include <Library/AuthVariableLib.h>

static UINT8  Storage[4096];

/* One well-formed list: header + two 48-byte (owner GUID + 32-byte hash)
 * entries, as the Microsoft dbx payload is shaped. */
static UINTN
build_valid_list (
  UINT8   *Out,
  UINT32  Entries
  )
{
  EFI_SIGNATURE_LIST  *List;
  UINTN               Size;

  Size = sizeof (EFI_SIGNATURE_LIST) + Entries * 48;
  memset (Out, 0, Size);
  List                      = (EFI_SIGNATURE_LIST *)Out;
  List->SignatureListSize   = (UINT32)Size;
  List->SignatureHeaderSize = 0;
  List->SignatureSize       = 48;
  for (UINT32 i = 0; i < Entries; i++) {
    memset (Out + sizeof (EFI_SIGNATURE_LIST) + i * 48, 0xA0 + i, 48);
  }

  return Size;
}

static void
siglist_validate_tests (void)
{
  UINTN   Size;
  UINTN   Entries;
  UINT8   *p;

  /* NULL / zero */
  assert (ObSbSigListValidate (NULL, 10, NULL) == EFI_INVALID_PARAMETER);
  assert (ObSbSigListValidate (Storage, 0, NULL) == EFI_INVALID_PARAMETER);

  /* a valid 2-entry list */
  Size = build_valid_list (Storage, 2);
  assert (ObSbSigListValidate (Storage, Size, &Entries) == EFI_SUCCESS);
  assert (Entries == 2);
  assert (ObSbSigListValidate (Storage, Size, NULL) == EFI_SUCCESS);

  /* truncated inside the header */
  assert (ObSbSigListValidate (Storage, 10, NULL) == EFI_INVALID_PARAMETER);

  /* ListSize larger than the buffer */
  p = Storage;
  ((EFI_SIGNATURE_LIST *)p)->SignatureListSize += 8;
  assert (ObSbSigListValidate (Storage, Size, NULL) == EFI_INVALID_PARAMETER);
  ((EFI_SIGNATURE_LIST *)p)->SignatureListSize -= 8;

  /* ListSize smaller than the header itself */
  ((EFI_SIGNATURE_LIST *)p)->SignatureListSize = 20;
  assert (ObSbSigListValidate (Storage, Size, NULL) == EFI_INVALID_PARAMETER);
  ((EFI_SIGNATURE_LIST *)p)->SignatureListSize = (UINT32)Size;

  /* SignatureSize below the owner GUID */
  ((EFI_SIGNATURE_LIST *)p)->SignatureSize = 12;
  assert (ObSbSigListValidate (Storage, Size, NULL) == EFI_INVALID_PARAMETER);
  ((EFI_SIGNATURE_LIST *)p)->SignatureSize = 48;

  /* entries not a multiple of SignatureSize */
  ((EFI_SIGNATURE_LIST *)p)->SignatureListSize = (UINT32)Size - 1;
  assert (ObSbSigListValidate (Storage, Size - 1, NULL) == EFI_INVALID_PARAMETER);
  ((EFI_SIGNATURE_LIST *)p)->SignatureListSize = (UINT32)Size;

  /* trailing garbage after a well-formed list */
  Storage[Size] = 0;
  assert (ObSbSigListValidate (Storage, Size + 1, NULL) == EFI_INVALID_PARAMETER);

  /* two concatenated lists count together */
  {
    UINTN  Second;

    Second = build_valid_list (Storage + Size, 3);
    assert (ObSbSigListValidate (Storage, Size + Second, &Entries) == EFI_SUCCESS);
    assert (Entries == 5);
  }

  /* signature header space is honoured */
  {
    UINTN  Hdr;

    Size = build_valid_list (Storage, 1);
    Hdr  = 16;
    ((EFI_SIGNATURE_LIST *)Storage)->SignatureHeaderSize = (UINT32)Hdr;
    ((EFI_SIGNATURE_LIST *)Storage)->SignatureListSize   = (UINT32)(Size + Hdr);
    assert (ObSbSigListValidate (Storage, Size + Hdr, &Entries) == EFI_SUCCESS);
    assert (Entries == 1);
    /* header larger than the list */
    ((EFI_SIGNATURE_LIST *)Storage)->SignatureHeaderSize = (UINT32)(Size + Hdr);
    assert (ObSbSigListValidate (Storage, Size + Hdr, NULL) == EFI_INVALID_PARAMETER);
  }
}

static void
pk_single_entry_tests (void)
{
  UINTN  Size;

  /* one list, one entry: a PK */
  Size = build_valid_list (Storage, 1);
  assert (ObSbSigListIsSingleEntry (Storage, Size));

  /* two entries: not a PK */
  Size = build_valid_list (Storage, 2);
  assert (!ObSbSigListIsSingleEntry (Storage, Size));

  /* one entry followed by an empty second list: still not a PK */
  Size = build_valid_list (Storage, 1);
  {
    EFI_SIGNATURE_LIST  *Second = (EFI_SIGNATURE_LIST *)(Storage + Size);

    Second->SignatureListSize   = sizeof (EFI_SIGNATURE_LIST);
    Second->SignatureHeaderSize = 0;
    Second->SignatureSize       = 48;
    assert (!ObSbSigListIsSingleEntry (Storage, Size + sizeof (EFI_SIGNATURE_LIST)));
  }

  /* garbage never is */
  assert (!ObSbSigListIsSingleEntry (Storage, 3));
  assert (!ObSbSigListIsSingleEntry (NULL, 48));
}

static void
oneshot_decision_tests (void)
{
  OPENBOOT_SECBOOT_EXTENSION  Sb;

  memset (&Sb, 0, sizeof (Sb));
  /* absent record: OFF */
  assert (!ObSbSecureBootRequested (NULL));

  /* ON request */
  Sb.Version = OPENBOOT_SECBOOT_VERSION;
  Sb.Request = OPENBOOT_SECBOOT_REQ_ON;
  assert (ObSbSecureBootRequested (&Sb));

  /* explicit OFF */
  Sb.Request = OPENBOOT_SECBOOT_REQ_OFF;
  assert (!ObSbSecureBootRequested (&Sb));

  /* unknown version of an ON-flavoured record: OFF (the full validator
   * refuses the handoff outright; this is the consumer-side backstop) */
  Sb.Version = 2;
  Sb.Request = OPENBOOT_SECBOOT_REQ_ON;
  assert (!ObSbSecureBootRequested (&Sb));

  /* out-of-range request */
  Sb.Version = OPENBOOT_SECBOOT_VERSION;
  Sb.Request = 2;
  assert (!ObSbSecureBootRequested (&Sb));
}

static void
auth_update_builder_tests (void)
{
  UINT8        Payload[96];
  UINT8        Buffer[512];
  UINTN        UpdateSize;
  EFI_STATUS  Status;
  CONST EFI_VARIABLE_AUTHENTICATION_2  *Update;

  memset (Payload, 0x5A, sizeof (Payload));

  /* size query */
  Status = ObSbBuildTimeBasedUpdate (Payload, sizeof (Payload), NULL, 0, &UpdateSize);
  assert (Status == EFI_BUFFER_TOO_SMALL);
  assert (UpdateSize == OB_SB_AUTH_UPDATE_SIZE (sizeof (Payload)));

  /* exact fit */
  Status = ObSbBuildTimeBasedUpdate (Payload, sizeof (Payload), Buffer, sizeof (Buffer), &UpdateSize);
  assert (Status == EFI_SUCCESS);
  assert (UpdateSize == OB_SB_AUTH_UPDATE_SIZE (sizeof (Payload)));

  Update = (CONST EFI_VARIABLE_AUTHENTICATION_2 *)Buffer;
  /* header shape: AUTHINFO2_SIZE must land exactly on the payload */
  assert ((UINTN)AUTHINFO2_SIZE (Buffer) == UpdateSize - sizeof (Payload));
  assert (Update->AuthInfo.Hdr.dwLength == OFFSET_OF (WIN_CERTIFICATE_UEFI_GUID, CertData));
  assert (Update->AuthInfo.Hdr.wRevision == 0x0200);
  assert (Update->AuthInfo.Hdr.wCertificateType == WIN_CERT_TYPE_EFI_GUID);
  assert (CompareGuid (&Update->AuthInfo.CertType, &gEfiCertPkcs7Guid));
  assert (Update->TimeStamp.Year == 2026 && Update->TimeStamp.Month == 11 &&
          Update->TimeStamp.Day == 15);
  assert (!memcmp (Update->AuthInfo.CertData, Payload, sizeof (Payload)));

  /* too-small buffer */
  Status = ObSbBuildTimeBasedUpdate (Payload, sizeof (Payload), Buffer, UpdateSize - 1, &UpdateSize);
  assert (Status == EFI_BUFFER_TOO_SMALL);

  /* bad arguments */
  assert (ObSbBuildTimeBasedUpdate (NULL, 8, Buffer, sizeof (Buffer), &UpdateSize) == EFI_INVALID_PARAMETER);
  assert (ObSbBuildTimeBasedUpdate (Payload, 0, Buffer, sizeof (Buffer), &UpdateSize) == EFI_INVALID_PARAMETER);
  assert (ObSbBuildTimeBasedUpdate (Payload, 8, Buffer, sizeof (Buffer), NULL) == EFI_INVALID_PARAMETER);
}

/* A8 (recon-a8-trust-malformed): the exact compiled-in trust set. Every X.509
 * list here is deliberately 4-unaligned (list size = 28 + 16 + len(DER), DER
 * lengths are arbitrary); the UEFI spec and edk2's AuthVariableLib accept such
 * lists (the integration test enrolls these very bytes with EFI_SUCCESS), so
 * the validator must too. This case reproduces the hardware OFF line
 * "compiled-in trust set malformed (Invalid Parameter)" on the pre-fix code. */
#include "../OpenBootPkg/Drivers/OpenBootSecureBootDxe/SecureBootCerts.inc"

static void
compiled_in_trust_set_tests (void)
{
  UINTN  Entries;

  /* PK: one list, one entry */
  assert (ObSbSigListValidate (mOpenBootPkSigList, mOpenBootPkSigListSize, &Entries) == EFI_SUCCESS);
  assert (Entries == 1);
  assert (ObSbSigListIsSingleEntry (mOpenBootPkSigList, mOpenBootPkSigListSize));

  /* KEK (3 lists, all unaligned), db (3 lists, all unaligned), dbx (22 SHA-256 entries) */
  assert (ObSbSigListValidate (mOpenBootKekSigList, mOpenBootKekSigListSize, &Entries) == EFI_SUCCESS);
  assert (Entries == 3);
  assert (ObSbSigListValidate (mOpenBootDbSigList, mOpenBootDbSigListSize, &Entries) == EFI_SUCCESS);
  assert (Entries == 3);
  assert (ObSbSigListValidate (mOpenBootDbxSigList, mOpenBootDbxSigListSize, &Entries) == EFI_SUCCESS);
  assert (Entries == 22);
}

/* A8 (PHASE-A-PLAN 6): the passive bootmgfw trace must identify the reviewed
 * stock bootmgfw by its SHA-256 and must never claim "db/dbx verification
 * accepted" for an OFF boot or a failed load. These helpers carry exactly
 * that mapping; the crypto itself (Sha256HashAll) stays in the DXE driver. */

static void
bootmgfw_trace_mapping_tests (void)
{
  /* SHA-256("abc"), a public test vector. */
  static CONST UINT8  AbcSha256[32] = {
    0xba, 0x78, 0x16, 0xbf, 0x8f, 0x01, 0xcf, 0xea,
    0x41, 0x41, 0x40, 0xde, 0x5d, 0xae, 0x22, 0x23, 0xb0,
    0x03, 0x61, 0xa3, 0x96, 0x17, 0x7a, 0x9c, 0xb4, 0x10,
    0xff, 0x61, 0xf2, 0x00, 0x15, 0xad
  };
  static CONST UINT8  Edge[4] = { 0x00, 0x01, 0xab, 0xff };
  CHAR8               Hex[2 * 32 + 1];

  /* lowercase hex encoding, no separators, NUL-terminated */
  memset (Hex, 0x7F, sizeof (Hex));
  ObSbDigestToLowerHex (AbcSha256, sizeof (AbcSha256), Hex);
  assert (strcmp (Hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
  assert (Hex[64] == '\0');
  ObSbDigestToLowerHex (Edge, sizeof (Edge), Hex);
  assert (strcmp (Hex, "0001abff") == 0);

  /* the reviewed stock bootmgfw hash is recognised exactly; anything else is not */
  assert (ObSbHexIsReviewedBootmgfw ("fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e1"));
  assert (!ObSbHexIsReviewedBootmgfw ("fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e2"));
  assert (!ObSbHexIsReviewedBootmgfw ("fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e1aa"));
  assert (!ObSbHexIsReviewedBootmgfw ("fae47d78487e781aa06466775cb461adeb7ff7f887fe2c15295bb2eb4f4954e"));
  assert (!ObSbHexIsReviewedBootmgfw (""));
  /* only lowercase: a case difference means the line was not produced by us */
  assert (!ObSbHexIsReviewedBootmgfw ("FAE47D78487E781AA06466775CB461ADEB7FF7F887FE2C15295BB2EB4F4954E1"));

  /* "accepted" may only be claimed when Secure Boot is ON and LoadImage succeeded */
  assert (ObSbBootmgfwAccepted (1, EFI_SUCCESS));
  assert (!ObSbBootmgfwAccepted (1, EFI_ACCESS_DENIED));
  assert (!ObSbBootmgfwAccepted (1, EFI_SECURITY_VIOLATION));
  assert (!ObSbBootmgfwAccepted (0, EFI_SUCCESS));
  assert (!ObSbBootmgfwAccepted (0, EFI_ACCESS_DENIED));
}

int
main (void)
{
  siglist_validate_tests ();
  pk_single_entry_tests ();
  oneshot_decision_tests ();
  auth_update_builder_tests ();
  compiled_in_trust_set_tests ();
  bootmgfw_trace_mapping_tests ();
  puts ("OpenBoot secure-boot logic tests OK");
  return 0;
}
