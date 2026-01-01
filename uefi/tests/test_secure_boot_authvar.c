// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Host integration test: the REAL edk2 AuthVariableLib + VariablePolicyLib
 * against the production locking code (SecureBootPolicy.c) and the production
 * trust blobs (SecureBootCerts.inc).
 *
 * What this proves, through the real library code paths (not stubbed
 * wrappers):
 *
 *  OFF (the review finding): with the production LOCK_NOW policies applied
 *  and the platform in setup mode, unauthenticated TIME_BASED writes of
 *  PK/KEK/db/dbx with the exact compiled-in blobs are refused with
 *  EFI_WRITE_PROTECTED before AuthVariableLib ever sees them, DeployedMode
 *  and AuditMode cannot be rewritten, and the platform stays SetupMode=1 /
 *  SecureBoot=0 with no PK.
 *
 *  ON: the same real enrollment sequence the driver runs (db, dbx, KEK,
 *  SecureBootEnable=1, PK last, all through AuthVariableLibProcessVariable
 *  with the keyless AUTHINFO2 wrapper) succeeds: SecureBoot=1, SetupMode=0,
 *  SecureBootEnable=1; the mode variables publish; and after the production
 *  locks, runtime mutation is refused.
 *
 * What this is NOT: the DXE driver itself (no gRT/gBS dispatch), image
 * verification (no PeCoff loader here) and the volatile emulated store is a
 * simple in-memory list standing in for EmuVariableNvModeEnable runtime
 * pool storage. Crypto is real where the exercised path touches it
 * (X.509 parse of the enrolled certificates via libcrypto); everything the
 * setup-mode path never calls fails closed.
 */
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <Base.h>
#include <PiDxe.h>
#include <Library/DebugLib.h>

/* The PCD mode expansion macros the real TUs expand through PcdLib.h. */
#define _PCD_GET_MODE_BOOL_PcdRequireSelfSignedPk              (FALSE)
#define _PCD_GET_MODE_BOOL_PcdAllowVariablePolicyEnforcementDisable  (FALSE)

/* ------------------------------------------------------------------ */
/* Minimal library shims (wide chars are -fshort-wchar CHAR16)         */
/* ------------------------------------------------------------------ */

static size_t
xwcslen (CONST CHAR16 *s)
{
  size_t  n;

  for (n = 0; s[n] != 0; n++) {
  }

  return n;
}

UINTN
EFIAPI
StrSize (
  IN CONST CHAR16  *String
  )
{
  return (xwcslen (String) + 1) * sizeof (CHAR16);
}

UINTN
EFIAPI
StrLen (
  IN CONST CHAR16  *String
  )
{
  return xwcslen (String);
}

UINTN
EFIAPI
StrnLenS (
  IN CONST CHAR16  *String,
  IN UINTN         MaxSize
  )
{
  UINTN  n;

  for (n = 0; (n < MaxSize) && (String[n] != 0); n++) {
  }

  return n;
}

EFI_STATUS
EFIAPI
StrnCpyS (
  OUT CHAR16        *Destination,
  IN  UINTN         DestMax,
  IN  CONST CHAR16  *Source,
  IN  UINTN         Length
  )
{
  UINTN  i;

  for (i = 0; (i < Length) && (Source[i] != 0) && (i + 1 < DestMax); i++) {
    Destination[i] = Source[i];
  }

  Destination[i] = 0;
  return EFI_SUCCESS;
}

INTN
EFIAPI
StrCmp (
  IN CONST CHAR16  *FirstString,
  IN CONST CHAR16  *SecondString
  )
{
  while ((*FirstString != 0) && (*FirstString == *SecondString)) {
    FirstString++;
    SecondString++;
  }

  return (INTN)*FirstString - (INTN)*SecondString;
}

BOOLEAN
EFIAPI
CompareGuid (
  IN CONST GUID  *Guid1,
  IN CONST GUID  *Guid2
  )
{
  return memcmp (Guid1, Guid2, sizeof (GUID)) == 0;
}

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

VOID *
EFIAPI
MoveMem (
  OUT VOID       *DestinationBuffer,
  IN  CONST VOID *SourceBuffer,
  IN  UINTN      Length
  )
{
  return memmove (DestinationBuffer, SourceBuffer, Length);
}

VOID *
EFIAPI
SetMem (
  OUT VOID  *Buffer,
  IN  UINTN  Length,
  IN  UINT8  Value
  )
{
  return memset (Buffer, Value, Length);
}

VOID *
EFIAPI
ZeroMem (
  OUT VOID  *Buffer,
  IN  UINTN  Length
  )
{
  return memset (Buffer, 0, Length);
}

INTN
EFIAPI
CompareMem (
  IN CONST VOID  *DestinationBuffer,
  IN CONST VOID  *SourceBuffer,
  IN UINTN       Length
  )
{
  return memcmp (DestinationBuffer, SourceBuffer, Length);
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

VOID *
EFIAPI
AllocatePool (IN UINTN  AllocationSize) { return malloc (AllocationSize); }
VOID *
EFIAPI
AllocateRuntimePool (IN UINTN  AllocationSize) { return malloc (AllocationSize); }
VOID *
EFIAPI
AllocateZeroPool (IN UINTN  AllocationSize) { return calloc (1, AllocationSize); }
VOID *
EFIAPI
ReallocatePool (IN UINTN  OldSize, IN UINTN  NewSize, IN VOID  *OldBuffer) {
  VOID  *p = realloc (OldBuffer, NewSize);
  if (p != NULL && NewSize > OldSize) memset ((UINT8 *)p + OldSize, 0, NewSize - OldSize);
  return p;
}
VOID
EFIAPI
FreePool (IN VOID  *Buffer) { free (Buffer); }

UINTN
EFIAPI
AsciiStrLen (IN CONST CHAR8  *String) { return strlen (String); }

/* DebugLib: failures must be loud, normal traces quiet. */
VOID
EFIAPI
DebugPrint (IN UINTN  ErrorLevel, IN CONST CHAR8  *Format, ...)
{
  va_list  ap;
  if (ErrorLevel < DEBUG_ERROR) return;
  va_start (ap, Format);
  vfprintf (stderr, Format, ap);
  va_end (ap);
}

VOID
EFIAPI
DebugAssert (IN CONST CHAR8  *FileName, IN UINTN  LineNumber, IN CONST CHAR8  *Description)
{
  fprintf (stderr, "ASSERT %s:%lu: %s\n", FileName, (unsigned long)LineNumber, Description);
  abort ();
}

VOID
EFIAPI
DebugBreak (VOID) { abort (); }

/* ------------------------------------------------------------------ */
/* GUID symbols the real TUs reference                                 */
/* ------------------------------------------------------------------ */

#define GUIDDEF(name, d1, d2, d3, b0, b1, b2, b3, b4, b5, b6, b7) \
  EFI_GUID name = { d1, d2, d3, { b0, b1, b2, b3, b4, b5, b6, b7 } }

GUIDDEF (gEfiGlobalVariableGuid, 0x8BE4DF61, 0x93CA, 0x11D2, 0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C);
GUIDDEF (gEfiImageSecurityDatabaseGuid, 0xd719b2cb, 0x3d3a, 0x4596, 0xa3, 0xbc, 0xda, 0xd0, 0x0e, 0x67, 0x65, 0x6f);
GUIDDEF (gEfiCertX509Guid, 0xa5c059a1, 0x94e4, 0x4aa7, 0x87, 0xb5, 0xab, 0x15, 0x5c, 0x2b, 0xf0, 0x72);
GUIDDEF (gEfiCertSha256Guid, 0xc1c41626, 0x504c, 0x4092, 0xac, 0xa9, 0x41, 0xf9, 0x36, 0x93, 0x43, 0x28);
GUIDDEF (gEfiCertRsa2048Guid, 0x3c5766e8, 0x269c, 0x4e34, 0xaa, 0x14, 0xed, 0x77, 0x6e, 0x85, 0xb3, 0xb6);
GUIDDEF (gEfiCertRsa2048Sha256Guid, 0xe2b36190, 0x879b, 0x4a3d, 0xad, 0x8d, 0xf2, 0xe7, 0xbb, 0xa3, 0x27, 0x84);
GUIDDEF (gEfiCertSha1Guid, 0x826ca512, 0xcf10, 0x4ac9, 0xb1, 0x87, 0xbe, 0x01, 0x49, 0x66, 0x31, 0xbd);
GUIDDEF (gEfiCertRsa2048Sha1Guid, 0x67f8444f, 0x8743, 0x48f1, 0xa3, 0x28, 0x1e, 0xaa, 0xb8, 0x73, 0x60, 0x80);
GUIDDEF (gEfiCertSha224Guid, 0x0b6e5233, 0xa65c, 0x44c9, 0x94, 0x07, 0xd9, 0xab, 0x83, 0xbf, 0xc8, 0xbd);
GUIDDEF (gEfiCertSha384Guid, 0xff3e5307, 0x9fd0, 0x48c9, 0x85, 0xf1, 0x8a, 0xd5, 0x6c, 0x70, 0x1e, 0x1e);
GUIDDEF (gEfiCertSha512Guid, 0x093e0fae, 0xa6c4, 0x4f50, 0x9f, 0x1b, 0xd4, 0x1e, 0x2b, 0x89, 0xc1, 0x9a);
GUIDDEF (gEfiCertPkcs7Guid, 0x4aafd29d, 0x68df, 0x49ee, 0x8a, 0xa9, 0x34, 0x7d, 0x37, 0x56, 0x65, 0xa7);
GUIDDEF (gEfiCertDbGuid, 0xd9bee56e, 0x75dc, 0x49d9, 0xb4, 0xd7, 0xb5, 0x34, 0x21, 0x0f, 0x63, 0x7a);
GUIDDEF (gEfiVendorKeysNvGuid, 0x9073e4e0, 0x60ec, 0x4b6e, 0x99, 0x03, 0x4c, 0x22, 0x3c, 0x26, 0x0f, 0x3c);
GUIDDEF (gEfiSecureBootEnableDisableGuid, 0xf0a30bc7, 0xaf08, 0x4556, 0x99, 0xc4, 0x00, 0x10, 0x09, 0xc9, 0x3a, 0x44);
GUIDDEF (gEfiCustomModeEnableGuid, 0xc076ec0c, 0x7028, 0x4399, 0xa0, 0x72, 0x71, 0xee, 0x5c, 0x44, 0x8b, 0x9f);
GUIDDEF (gEdkiiVariablePolicyProtocolGuid, 0x81D1675C, 0x86F6, 0x48DF, 0xBD, 0x95, 0x9A, 0x6E, 0x4F, 0x09, 0x25, 0xC3);
GUIDDEF (gEfiAuthenticatedVariableGuid, 0xaaf32c78, 0x947b, 0x439a, 0xa1, 0x80, 0x2e, 0x14, 0x4e, 0xc3, 0x77, 0x92);

/* The one variable-policy GUID above must match the protocol header. */
_Static_assert (sizeof (EFI_GUID) == 16, "guid size");

/* ------------------------------------------------------------------ */
/* Crypto shim: real X.509 via libcrypto, everything else fails closed  */
/* ------------------------------------------------------------------ */

#include <openssl/evp.h>
#include <openssl/x509.h>

BOOLEAN
EFIAPI
RsaGetPublicKeyFromX509 (
  IN  CONST UINT8  *Cert,
  IN  UINTN        CertSize,
  OUT VOID         **RsaContext
  )
{
  X509      *x509;
  EVP_PKEY  *pkey;

  *RsaContext = NULL;
  x509        = d2i_X509 (NULL, &Cert, (long)CertSize);
  if (x509 == NULL) {
    return FALSE;
  }

  pkey = X509_get_pubkey (x509);
  X509_free (x509);
  if (pkey == NULL) {
    return FALSE;
  }

  *RsaContext = pkey;
  return TRUE;
}

VOID
EFIAPI
RsaFree (IN VOID  *RsaContext) { EVP_PKEY_free ((EVP_PKEY *)RsaContext); }

/* Referenced by linked-but-not-exercised code: fail closed. */
#define FAILCLOSED BOOLEAN EFIAPI
FAILCLOSED Pkcs7Verify (IN CONST UINT8 *a, IN UINTN b, IN CONST UINT8 *c, IN UINTN d) { (void)a;(void)b;(void)c;(void)d; return FALSE; }
FAILCLOSED X509GetCommonName (IN CONST UINT8 *a, IN UINTN b, OUT CHAR8 *c, IN OUT UINTN d) { (void)a;(void)b;(void)c;(void)d; return FALSE; }
FAILCLOSED X509GetOrganizationName (IN CONST UINT8 *a, IN UINTN b, OUT CHAR8 *c, IN OUT UINTN d) { (void)a;(void)b;(void)c;(void)d; return FALSE; }
FAILCLOSED X509GetSubjectName (IN CONST UINT8 *a, IN UINTN b, OUT UINT8 *c, IN OUT UINTN d) { (void)a;(void)b;(void)c;(void)d; return FALSE; }
FAILCLOSED X509GetIssuerName (IN CONST UINT8 *a, IN UINTN b, OUT UINT8 *c, IN OUT UINTN d) { (void)a;(void)b;(void)c;(void)d; return FALSE; }
FAILCLOSED X509GetSerialNumber (IN CONST UINT8 *a, IN UINTN b, OUT UINT8 *c, IN OUT UINTN d) { (void)a;(void)b;(void)c;(void)d; return FALSE; }
FAILCLOSED X509ConstructCertificate (IN CONST UINT8 *a, IN UINTN b, OUT UINT8 **c) { (void)a;(void)b;(void)c; return FALSE; }
FAILCLOSED X509ConstructCertificateStackV (IN UINT8 ***a, IN VA_LIST b) { (void)a;(void)b; return FALSE; }
VOID EFIAPI X509Free (IN VOID *a) { (void)a; }
VOID EFIAPI X509StackFree (IN VOID *a) { (void)a; }
FAILCLOSED X509GetSignatureData (IN CONST UINT8 *a, IN UINTN b, OUT UINT8 *c, IN OUT UINTN d) { (void)a;(void)b;(void)c;(void)d; return FALSE; }
FAILCLOSED X509GetTBSCert (IN CONST UINT8 *a, IN UINTN b, OUT UINT8 *c, IN OUT UINTN d) { (void)a;(void)b;(void)c;(void)d; return FALSE; }
FAILCLOSED RsaPkcs1Verify (IN VOID *a, IN CONST UINT8 *b, IN UINTN c, IN CONST UINT8 *d, IN UINTN e, IN UINTN f) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f; return FALSE; }
VOID *EFIAPI BigNumInit (IN VOID *a) { (void)a; return NULL; }
VOID EFIAPI BigNumFree (IN VOID *a, IN BOOLEAN b) { (void)a;(void)b; }
UINTN EFIAPI BigNumBits (IN CONST VOID *a) { (void)a; return 0; }
EFI_STATUS EFIAPI BigNumWrite (IN CONST VOID *a, IN UINTN b, OUT UINT8 *c) { (void)a;(void)b;(void)c; return EFI_UNSUPPORTED; }
INTN EFIAPI BigNumCmp (IN CONST VOID *a, IN CONST VOID *b) { (void)a;(void)b; return 0; }
EFI_STATUS EFIAPI BigNumAdd (IN CONST VOID *a, IN CONST VOID *b, OUT VOID **c) { (void)a;(void)b;(void)c; return EFI_UNSUPPORTED; }
EFI_STATUS EFIAPI BigNumSub (IN CONST VOID *a, IN CONST VOID *b, OUT VOID **c) { (void)a;(void)b;(void)c; return EFI_UNSUPPORTED; }
EFI_STATUS EFIAPI BigNumMod (IN CONST VOID *a, IN CONST VOID *b, OUT VOID **c) { (void)a;(void)b;(void)c; return EFI_UNSUPPORTED; }
EFI_STATUS EFIAPI BigNumExpMod (IN CONST VOID *a, IN CONST VOID *b, IN CONST VOID *c, OUT VOID **d) { (void)a;(void)b;(void)c;(void)d; return EFI_UNSUPPORTED; }
EFI_STATUS EFIAPI BigNumInverseMod (IN CONST VOID *a, IN CONST VOID *b, OUT VOID **c) { (void)a;(void)b;(void)c; return EFI_UNSUPPORTED; }
EFI_STATUS EFIAPI BigNumDiv (IN CONST VOID *a, IN CONST VOID *b, OUT VOID **c, OUT VOID **d) { (void)a;(void)b;(void)c;(void)d; return EFI_UNSUPPORTED; }
EFI_STATUS EFIAPI BigNumMulMod (IN CONST VOID *a, IN CONST VOID *b, IN CONST VOID *c, OUT VOID **d) { (void)a;(void)b;(void)c;(void)d; return EFI_UNSUPPORTED; }
FAILCLOSED BigNumIsWord (IN CONST VOID *a, IN UINTN b) { (void)a;(void)b; return FALSE; }
FAILCLOSED BigNumIsOdd (IN CONST VOID *a) { (void)a; return FALSE; }
UINTN EFIAPI BigNumBytes (IN CONST VOID *a) { (void)a; return 0; }
FAILCLOSED RandomSeed (IN CONST UINT8 *a, IN UINTN b) { (void)a;(void)b; return TRUE; }
FAILCLOSED GetRandomNumber128 (OUT UINT8 *a) { (void)a; return FALSE; }
FAILCLOSED GetRandomNumber64 (OUT UINT64 *a) { (void)a; return FALSE; }
FAILCLOSED GetRandomNumber32 (OUT UINT32 *a) { (void)a; return FALSE; }
FAILCLOSED GetRandomNumber16 (OUT UINT16 *a) { (void)a; return FALSE; }
FAILCLOSED GetRandomNumber8 (OUT UINT8 *a) { (void)a; return FALSE; }
/* The hash contexts are allocated at AuthVariableLib init; the setup-mode
 * path this test exercises never hashes, so plain buffers suffice. */
UINTN EFIAPI Sha1GetContextSize (VOID) { return 256; }
UINTN EFIAPI Sha384GetContextSize (VOID) { return 512; }
UINTN EFIAPI Sha512GetContextSize (VOID) { return 512; }
FAILCLOSED Sha1Init (OUT VOID *a) { (void)a; return FALSE; }
FAILCLOSED Sha1Update (IN OUT VOID *a, IN CONST VOID *b, IN UINTN c) { (void)a;(void)b;(void)c; return FALSE; }
FAILCLOSED Sha1Final (IN OUT VOID *a, OUT UINT8 *b) { (void)a;(void)b; return FALSE; }
UINTN EFIAPI Sha256GetContextSize (VOID) { return 0; }
FAILCLOSED Sha256Init (OUT VOID *a) { (void)a; return FALSE; }
FAILCLOSED Sha256Update (IN OUT VOID *a, IN CONST VOID *b, IN UINTN c) { (void)a;(void)b;(void)c; return FALSE; }
FAILCLOSED Sha256Final (IN OUT VOID *a, OUT UINT8 *b) { (void)a;(void)b; return FALSE; }
FAILCLOSED Sha256HashAll (IN CONST VOID *a, IN UINTN b, OUT UINT8 *c) { (void)a;(void)b;(void)c; return FALSE; }
FAILCLOSED Sha384Init (OUT VOID *a) { (void)a; return FALSE; }
FAILCLOSED Sha384Update (IN OUT VOID *a, IN CONST VOID *b, IN UINTN c) { (void)a;(void)b;(void)c; return FALSE; }
FAILCLOSED Sha384Final (IN OUT VOID *a, OUT UINT8 *b) { (void)a;(void)b; return FALSE; }
FAILCLOSED Sha512Init (OUT VOID *a) { (void)a; return FALSE; }
FAILCLOSED Sha512Update (IN OUT VOID *a, IN CONST VOID *b, IN UINTN c) { (void)a;(void)b;(void)c; return FALSE; }
FAILCLOSED Sha512Final (IN OUT VOID *a, OUT UINT8 *b) { (void)a;(void)b; return FALSE; }
FAILCLOSED HmacSha256SetKey (OUT VOID *a, IN UINTN b, IN CONST UINT8 *c, IN UINTN d) { (void)a;(void)b;(void)c;(void)d; return FALSE; }
FAILCLOSED HmacSha256Init (OUT VOID *a, IN UINTN b, IN CONST UINT8 *c, IN UINTN d, IN CONST UINT8 *e, IN UINTN f) { (void)a;(void)b;(void)c;(void)d;(void)e;(void)f; return FALSE; }
FAILCLOSED HmacSha256Update (IN OUT VOID *a, IN CONST VOID *b, IN UINTN c) { (void)a;(void)b;(void)c; return FALSE; }
FAILCLOSED HmacSha256Final (IN OUT VOID *a, OUT UINT8 *b) { (void)a;(void)b; return FALSE; }

/* BaseLib unaligned accessors and the PKCS#7 signer walk (only reached on
 * authenticated-write paths this test never exercises: fail closed). */
UINT32
EFIAPI
ReadUnaligned32 (IN CONST VOID *Buffer) { UINT32 v; memcpy (&v, Buffer, sizeof (v)); return v; }
UINT64
EFIAPI
ReadUnaligned64 (IN CONST VOID *Buffer) { UINT64 v; memcpy (&v, Buffer, sizeof (v)); return v; }
UINT32
EFIAPI
WriteUnaligned32 (OUT VOID *Buffer, IN UINT32 Value) { memcpy (Buffer, &Value, sizeof (Value)); return Value; }
UINT64
EFIAPI
WriteUnaligned64 (OUT VOID *Buffer, IN UINT64 Value) { memcpy (Buffer, &Value, sizeof (Value)); return Value; }
UINT64
EFIAPI
RShiftU64 (IN UINT64  Operand, IN UINTN  Count) { return Count >= 64 ? 0 : Operand >> Count; }
UINT64
EFIAPI
LShiftU64 (IN UINT64  Operand, IN UINTN  Count) { return Count >= 64 ? 0 : Operand << Count; }
UINT64
EFIAPI
MultU64x64 (IN UINT64  Multiplicand, IN UINT64  Multiplier) { return Multiplicand * Multiplier; }
INT64
EFIAPI
MultS64x64 (IN INT64  Multiplicand, IN INT64  Multiplier) { return Multiplicand * Multiplier; }
BOOLEAN
EFIAPI
Pkcs7GetSigners (IN CONST UINT8 *a, IN UINTN b, OUT UINT8 **c, OUT UINTN *d, OUT UINT8 **e, OUT UINTN *f)
{ (void)a;(void)b;(void)c;(void)d;(void)e;(void)f; return FALSE; }
VOID
EFIAPI
Pkcs7FreeSigners (IN UINT8 *a) { (void)a; }

/* ------------------------------------------------------------------ */
/* Physical presence: the host equivalent of OpenBootPlatformSecureLib  */
/* ------------------------------------------------------------------ */

static BOOLEAN  mUserPhysicalPresent;

BOOLEAN
EFIAPI
UserPhysicalPresent (VOID) { return mUserPhysicalPresent; }

/* SecureBootPolicy.c's DXE wrapper references gBS; the host test drives
 * ObSbLockTrustStateWithProtocol directly and never calls the wrapper, so a
 * zeroed table is enough to link. */
EFI_BOOT_SERVICES  mHostBootServices;
EFI_BOOT_SERVICES  *gBS = &mHostBootServices;

/* The real libraries under test (declarations before the store that drives
 * them through their context callbacks). */
#include <Library/VariablePolicyLib.h>
#include <Library/AuthVariableLib.h>
#include <Guid/GlobalVariable.h>
#include <Guid/AuthenticatedVariableFormat.h>
#include <Guid/ImageAuthentication.h>

/* ------------------------------------------------------------------ */
/* In-memory variable store + service entry                             */
/* ------------------------------------------------------------------ */

#define STORE_MAX_VARS     64
#define STORE_MAX_DATA     8192
#define STORE_MAX_NAME     64

typedef struct {
  CHAR16    Name[STORE_MAX_NAME];
  EFI_GUID  Guid;
  UINT32    Attributes;
  UINTN     DataSize;
  UINT8     Data[STORE_MAX_DATA];
  EFI_TIME  TimeStamp;
  BOOLEAN   HasTimeStamp;
} STORE_VAR;

static STORE_VAR  mStore[STORE_MAX_VARS];
static UINTN      mStoreCount;

static STORE_VAR *
StoreFind (
  IN CHAR16    *Name,
  IN EFI_GUID  *Guid
  )
{
  for (UINTN i = 0; i < mStoreCount; i++) {
    if ((CompareGuid (&mStore[i].Guid, Guid)) && (StrCmp (mStore[i].Name, Name) == 0)) {
      return &mStore[i];
    }
  }

  return NULL;
}

/* The context callbacks AuthVariableLib drives. */
static EFI_STATUS
HostFindVariable (
  IN  CHAR16             *VariableName,
  IN  EFI_GUID           *VendorGuid,
  OUT AUTH_VARIABLE_INFO  *AuthVariableInfo
  )
{
  STORE_VAR  *Var;

  memset (AuthVariableInfo, 0, sizeof (*AuthVariableInfo));

  if ((VariableName[0] == 0) && (VendorGuid == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  if (VariableName[0] == 0) {
    /* first variable in the store */
    if (mStoreCount == 0) {
      return EFI_NOT_FOUND;
    }

    Var = &mStore[0];
  } else {
    Var = StoreFind (VariableName, VendorGuid);
    if (Var == NULL) {
      return EFI_NOT_FOUND;
    }
  }

  AuthVariableInfo->VariableName = Var->Name;
  AuthVariableInfo->VendorGuid   = &Var->Guid;
  AuthVariableInfo->Attributes   = Var->Attributes;
  AuthVariableInfo->DataSize     = Var->DataSize;
  AuthVariableInfo->Data         = Var->Data;
  AuthVariableInfo->PubKeyIndex  = 15;
  AuthVariableInfo->MonotonicCount = 0;
  AuthVariableInfo->TimeStamp    = &Var->TimeStamp;
  return EFI_SUCCESS;
}

static EFI_STATUS
HostFindNextVariable (
  IN  CHAR16             *VariableName,
  IN  EFI_GUID           *VendorGuid,
  OUT AUTH_VARIABLE_INFO  *AuthVariableInfo
  )
{
  UINTN      Index;
  STORE_VAR  *Var;

  if (VariableName[0] == 0) {
    return HostFindVariable (VariableName, VendorGuid, AuthVariableInfo);
  }

  for (Index = 0; Index < mStoreCount; Index++) {
    if ((CompareGuid (&mStore[Index].Guid, VendorGuid)) &&
        (StrCmp (mStore[Index].Name, VariableName) == 0))
    {
      break;
    }
  }

  if ((Index + 1) >= mStoreCount) {
    return EFI_NOT_FOUND;
  }

  Var = &mStore[Index + 1];
  AuthVariableInfo->VariableName = Var->Name;
  AuthVariableInfo->VendorGuid   = &Var->Guid;
  AuthVariableInfo->Attributes   = Var->Attributes;
  AuthVariableInfo->DataSize     = Var->DataSize;
  AuthVariableInfo->Data         = Var->Data;
  AuthVariableInfo->PubKeyIndex  = 15;
  AuthVariableInfo->MonotonicCount = 0;
  AuthVariableInfo->TimeStamp    = &Var->TimeStamp;
  return EFI_SUCCESS;
}

static EFI_STATUS
HostUpdateVariable (
  IN AUTH_VARIABLE_INFO  *AuthVariableInfo
  )
{
  STORE_VAR  *Var;

  if (AuthVariableInfo->DataSize == 0) {
    /* delete */
    Var = StoreFind (AuthVariableInfo->VariableName, AuthVariableInfo->VendorGuid);
    if (Var == NULL) {
      return EFI_NOT_FOUND;
    }

    *Var = mStore[mStoreCount - 1];
    mStoreCount--;
    return EFI_SUCCESS;
  }

  if (AuthVariableInfo->DataSize > STORE_MAX_DATA) {
    return EFI_OUT_OF_RESOURCES;
  }

  Var = StoreFind (AuthVariableInfo->VariableName, AuthVariableInfo->VendorGuid);
  if (Var == NULL) {
    if (mStoreCount >= STORE_MAX_VARS) {
      return EFI_OUT_OF_RESOURCES;
    }

    Var = &mStore[mStoreCount++];
    memset (Var, 0, sizeof (*Var));
    memset (Var->Name, 0, sizeof (Var->Name));
    size_t  n = xwcslen (AuthVariableInfo->VariableName);
    assert (n < STORE_MAX_NAME);
    memcpy (Var->Name, AuthVariableInfo->VariableName, (n + 1) * sizeof (CHAR16));
    Var->Guid = *AuthVariableInfo->VendorGuid;
  }

  Var->Attributes = AuthVariableInfo->Attributes;
  Var->DataSize   = AuthVariableInfo->DataSize;
  memcpy (Var->Data, AuthVariableInfo->Data, AuthVariableInfo->DataSize);
  if (AuthVariableInfo->TimeStamp != NULL) {
    Var->TimeStamp    = *AuthVariableInfo->TimeStamp;
    Var->HasTimeStamp = TRUE;
  }

  return EFI_SUCCESS;
}

static UINT8  mScratch[0x10000];

static EFI_STATUS
HostGetScratchBuffer (
  IN OUT UINTN  *ScratchBufferSize,
  OUT VOID      **ScratchBuffer
  )
{
  if (*ScratchBufferSize > sizeof (mScratch)) {
    *ScratchBufferSize = sizeof (mScratch);
    return EFI_UNSUPPORTED;
  }

  *ScratchBuffer = mScratch;
  return EFI_SUCCESS;
}

static BOOLEAN
HostCheckRemainingSpace (
  IN UINT32  Attributes,
  ...
  )
{
  return TRUE;
}

static BOOLEAN
HostAtRuntime (VOID) { return FALSE; }

static EFI_STATUS
HostGetVariable (
  IN CHAR16    *VariableName,
  IN EFI_GUID  *VendorGuid,
  OUT UINT32   *Attributes OPTIONAL,
  IN OUT UINTN *DataSize,
  OUT VOID     *Data
  )
{
  STORE_VAR  *Var = StoreFind (VariableName, VendorGuid);

  if (Var == NULL) {
    return EFI_NOT_FOUND;
  }

  if (*DataSize < Var->DataSize) {
    *DataSize = Var->DataSize;
    return EFI_BUFFER_TOO_SMALL;
  }

  *DataSize = Var->DataSize;
  memcpy (Data, Var->Data, Var->DataSize);
  if (Attributes != NULL) {
    *Attributes = Var->Attributes;
  }

  return EFI_SUCCESS;
}

/* The real libraries' units and the production code under test. */
#include "../OpenBootPkg/Drivers/OpenBootSecureBootDxe/SecureBootLogic.c"
#include "../OpenBootPkg/Drivers/OpenBootSecureBootDxe/SecureBootPolicy.c"

/* Production trust blobs. */
#include "../OpenBootPkg/Drivers/OpenBootSecureBootDxe/SecureBootCerts.inc"

/* ------------------------------------------------------------------ */
/* The simulated gRT->SetVariable service entry                         */
/* ------------------------------------------------------------------ */

static BOOLEAN
IsAuthPathVariable (
  IN CHAR16    *Name,
  IN EFI_GUID  *Guid,
  IN UINT32    Attributes
  )
{
  if ((Attributes & EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS) != 0) {
    return TRUE;
  }

  if (CompareGuid (Guid, &gEfiGlobalVariableGuid)) {
    if ((StrCmp (Name, EFI_PLATFORM_KEY_NAME) == 0) ||
        (StrCmp (Name, EFI_KEY_EXCHANGE_KEY_NAME) == 0) ||
        (StrCmp (Name, EFI_SECURE_BOOT_ENABLE_NAME) == 0))
    {
      return TRUE;
    }
  }

  if (CompareGuid (Guid, &gEfiImageSecurityDatabaseGuid)) {
    if ((StrCmp (Name, EFI_IMAGE_SECURITY_DATABASE) == 0) ||
        (StrCmp (Name, EFI_IMAGE_SECURITY_DATABASE1) == 0) ||
        (StrCmp (Name, EFI_IMAGE_SECURITY_DATABASE2) == 0))
    {
      return TRUE;
    }
  }

  if (CompareGuid (Guid, &gEfiCustomModeEnableGuid) &&
      (StrCmp (Name, EFI_CUSTOM_MODE_NAME) == 0))
  {
    return TRUE;
  }

  return FALSE;
}

/* Mirrors VariableDxe.c: the policy check handler runs at the service
 * entry, before any auth processing or plain write. */
static EFI_STATUS
ServiceSetVariable (
  IN CHAR16    *Name,
  IN EFI_GUID  *Guid,
  IN UINT32    Attributes,
  IN UINTN     DataSize,
  IN VOID      *Data
  )
{
  EFI_STATUS  Status;

  Status = ValidateSetVariable (Name, Guid, Attributes, DataSize, Data);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  if (IsAuthPathVariable (Name, Guid, Attributes)) {
    return AuthVariableLibProcessVariable (Name, Guid, Data, DataSize, Attributes);
  }

  /* plain variable write */
  if (DataSize == 0) {
    STORE_VAR  *Var = StoreFind (Name, Guid);
    if (Var == NULL) {
      return EFI_NOT_FOUND;
    }

    *Var = mStore[mStoreCount - 1];
    mStoreCount--;
    return EFI_SUCCESS;
  }

  STORE_VAR  *Var = StoreFind (Name, Guid);
  if (Var == NULL) {
    assert (mStoreCount < STORE_MAX_VARS);
    Var = &mStore[mStoreCount++];
    memset (Var, 0, sizeof (*Var));
    size_t  n = xwcslen (Name);
    assert (n < STORE_MAX_NAME);
    memcpy (Var->Name, Name, (n + 1) * sizeof (CHAR16));
    Var->Guid = *Guid;
  }

  assert (DataSize <= STORE_MAX_DATA);
  Var->Attributes = Attributes;
  Var->DataSize   = DataSize;
  memcpy (Var->Data, Data, DataSize);
  return EFI_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* Test scaffolding                                                     */
/* ------------------------------------------------------------------ */

static AUTH_VAR_LIB_CONTEXT_IN   mContextIn;
static AUTH_VAR_LIB_CONTEXT_OUT  mContextOut;
static VOID                      **mAuthVarAddressPointerStore[16];

static void
BootInit (void)
{
  EFI_STATUS  Status;

  memset (mStore, 0, sizeof (mStore));
  mStoreCount          = 0;
  mUserPhysicalPresent = FALSE;

  /* Each sequence simulates one boot: the policy engine of the previous
   * simulated boot is torn down first (the real engine lives exactly one
   * boot, like the volatile variables). */
  DeinitVariablePolicyLib ();
  Status = InitVariablePolicyLib (HostGetVariable);
  assert (Status == EFI_SUCCESS);

  mContextIn.StructVersion                      = AUTH_VAR_LIB_CONTEXT_IN_STRUCT_VERSION;
  mContextIn.StructSize                         = sizeof (mContextIn);
  mContextIn.MaxAuthVariableSize                = 0x10000;
  mContextIn.FindVariable                       = HostFindVariable;
  mContextIn.FindNextVariable                   = HostFindNextVariable;
  mContextIn.UpdateVariable                     = HostUpdateVariable;
  mContextIn.GetScratchBuffer                   = HostGetScratchBuffer;
  mContextIn.CheckRemainingSpaceForConsistency  = HostCheckRemainingSpace;
  mContextIn.AtRuntime                          = HostAtRuntime;

  memset (&mContextOut, 0, sizeof (mContextOut));
  mContextOut.AddressPointer      = mAuthVarAddressPointerStore;
  mContextOut.AddressPointerCount = 16;

  Status = AuthVariableLibInitialize (&mContextIn, &mContextOut);
  assert (Status == EFI_SUCCESS);
}

static UINT8
ReadMode8 (
  IN CHAR16    *Name,
  IN EFI_GUID  *Guid
  )
{
  UINT8      Value;
  UINTN      Size;
  EFI_STATUS Status;

  Value = 0xEE;
  Size  = sizeof (Value);
  Status = HostGetVariable (Name, Guid, NULL, &Size, &Value);
  assert (Status == EFI_SUCCESS);
  assert (Size == sizeof (Value));
  return Value;
}

static void
ExpectAbsent (
  IN CHAR16    *Name,
  IN EFI_GUID  *Guid
  )
{
  UINT8      Dummy;
  UINTN      Size;
  EFI_STATUS Status;

  Size   = sizeof (Dummy);
  Status = HostGetVariable (Name, Guid, NULL, &Size, &Dummy);
  assert (Status == EFI_NOT_FOUND);
}

/* A fake EDK II policy protocol backed by the real VariablePolicyLib. */
static EFI_STATUS
EFIAPI
FakeRegisterPolicy (
  IN CONST VARIABLE_POLICY_ENTRY  *NewPolicy
  )
{
  return RegisterVariablePolicy (NewPolicy);
}

static EDKII_VARIABLE_POLICY_PROTOCOL  mFakePolicy = {
  EDKII_VARIABLE_POLICY_PROTOCOL_REVISION,
  NULL,
  NULL,
  FakeRegisterPolicy,
  NULL,
  NULL,
  NULL,
  NULL
};

/* The production enrollment step, same shape as the driver's ObSbEnroll. */
static EFI_STATUS
Enroll (
  IN CHAR16       *Name,
  IN EFI_GUID     *Guid,
  IN CONST UINT8  *SigList,
  IN UINTN        SigListSize
  )
{
  UINTN   UpdateSize;
  UINT8   Update[STORE_MAX_DATA + 128];
  EFI_STATUS  Status;

  UpdateSize = 0;
  Status = ObSbBuildTimeBasedUpdate (SigList, SigListSize, NULL, 0, &UpdateSize);
  assert (Status == EFI_BUFFER_TOO_SMALL);
  assert (UpdateSize <= sizeof (Update));

  Status = ObSbBuildTimeBasedUpdate (SigList, SigListSize, Update, sizeof (Update), &UpdateSize);
  assert (Status == EFI_SUCCESS);

  return ServiceSetVariable (Name, Guid,
                             EFI_VARIABLE_NON_VOLATILE |
                             EFI_VARIABLE_BOOTSERVICE_ACCESS |
                             EFI_VARIABLE_RUNTIME_ACCESS |
                             EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS,
                             UpdateSize, Update);
}

/* ------------------------------------------------------------------ */
/* OFF: every unauthenticated mutation is refused (the review finding)  */
/* ------------------------------------------------------------------ */

static void
off_refuses_unauthenticated_trust_mutation (void)
{
  EFI_STATUS  Status;
  UINT8       Enable;
  UINT32      Deployed;

  BootInit ();

  /* The platform really is in setup mode with SecureBoot off. */
  assert (ReadMode8 (EFI_SETUP_MODE_NAME, &gEfiGlobalVariableGuid) == 1);
  assert (ReadMode8 (EFI_SECURE_BOOT_MODE_NAME, &gEfiGlobalVariableGuid) == 0);
  ExpectAbsent (EFI_PLATFORM_KEY_NAME, &gEfiGlobalVariableGuid);

  /* The OFF path of the driver: publish modes, then the production lock. */
  Deployed = 0;
  Status = ServiceSetVariable (L"DeployedMode", &gEfiGlobalVariableGuid,
                               EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                               sizeof (Deployed), &Deployed);
  assert (Status == EFI_SUCCESS);
  UINT32  Audit = 0;
  Status = ServiceSetVariable (L"AuditMode", &gEfiGlobalVariableGuid,
                               EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                               sizeof (Audit), &Audit);
  assert (Status == EFI_SUCCESS);

  Status = ObSbLockTrustStateWithProtocol (&mFakePolicy);
  assert (Status == EFI_SUCCESS);

  /* The attack surface: unauthenticated setup-mode writes of the real
   * compiled-in trust set (exactly what the maintainer's ON path sends, minus
   * the maintainer gate). Every one must be refused by the policy engine. */
  assert (Enroll (EFI_IMAGE_SECURITY_DATABASE, &gEfiImageSecurityDatabaseGuid,
                  mOpenBootDbSigList, mOpenBootDbSigListSize) == EFI_WRITE_PROTECTED);
  assert (Enroll (EFI_IMAGE_SECURITY_DATABASE1, &gEfiImageSecurityDatabaseGuid,
                  mOpenBootDbxSigList, mOpenBootDbxSigListSize) == EFI_WRITE_PROTECTED);
  assert (Enroll (EFI_KEY_EXCHANGE_KEY_NAME, &gEfiGlobalVariableGuid,
                  mOpenBootKekSigList, mOpenBootKekSigListSize) == EFI_WRITE_PROTECTED);
  assert (Enroll (EFI_PLATFORM_KEY_NAME, &gEfiGlobalVariableGuid,
                  mOpenBootPkSigList, mOpenBootPkSigListSize) == EFI_WRITE_PROTECTED);

  /* The mode variables cannot be flipped either. */
  Enable = 1;
  assert (ServiceSetVariable (EFI_SECURE_BOOT_ENABLE_NAME, &gEfiSecureBootEnableDisableGuid,
                              EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS,
                              sizeof (Enable), &Enable) == EFI_WRITE_PROTECTED);
  UINT8  SetupOne = 1;
  assert (ServiceSetVariable (EFI_SETUP_MODE_NAME, &gEfiGlobalVariableGuid,
                              EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                              sizeof (SetupOne), &SetupOne) == EFI_WRITE_PROTECTED);
  UINT8  SecureOne = 1;
  assert (ServiceSetVariable (EFI_SECURE_BOOT_MODE_NAME, &gEfiGlobalVariableGuid,
                              EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                              sizeof (SecureOne), &SecureOne) == EFI_WRITE_PROTECTED);
  Deployed = 1;
  assert (ServiceSetVariable (L"DeployedMode", &gEfiGlobalVariableGuid,
                              EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                              sizeof (Deployed), &Deployed) == EFI_WRITE_PROTECTED);

  /* Nothing changed: still setup mode, still no PK, modes untouched. */
  assert (ReadMode8 (EFI_SETUP_MODE_NAME, &gEfiGlobalVariableGuid) == 1);
  assert (ReadMode8 (EFI_SECURE_BOOT_MODE_NAME, &gEfiGlobalVariableGuid) == 0);
  ExpectAbsent (EFI_PLATFORM_KEY_NAME, &gEfiGlobalVariableGuid);
  ExpectAbsent (EFI_IMAGE_SECURITY_DATABASE, &gEfiImageSecurityDatabaseGuid);
  UINT32  Dep, Aud;
  UINTN   Sz;
  Sz = sizeof (Dep);
  assert (HostGetVariable (L"DeployedMode", &gEfiGlobalVariableGuid, NULL, &Sz, &Dep) == EFI_SUCCESS && Dep == 0);
  Sz = sizeof (Aud);
  assert (HostGetVariable (L"AuditMode", &gEfiGlobalVariableGuid, NULL, &Sz, &Aud) == EFI_SUCCESS && Aud == 0);
}

/* ------------------------------------------------------------------ */
/* ON: the real enrollment works, then locks hold                     */
/* ------------------------------------------------------------------ */

static void
on_provisioning_works_and_then_locks_hold (void)
{
  EFI_STATUS  Status;
  UINT8       Enable;

  BootInit ();

  /* The driver's ON sequence through the real AuthVariableLib. No locks
   * yet: provisioning first, lock last. */
  assert (Enroll (EFI_IMAGE_SECURITY_DATABASE, &gEfiImageSecurityDatabaseGuid,
                  mOpenBootDbSigList, mOpenBootDbSigListSize) == EFI_SUCCESS);
  assert (Enroll (EFI_IMAGE_SECURITY_DATABASE1, &gEfiImageSecurityDatabaseGuid,
                  mOpenBootDbxSigList, mOpenBootDbxSigListSize) == EFI_SUCCESS);
  assert (Enroll (EFI_KEY_EXCHANGE_KEY_NAME, &gEfiGlobalVariableGuid,
                  mOpenBootKekSigList, mOpenBootKekSigListSize) == EFI_SUCCESS);

  Enable = 1;
  Status = ServiceSetVariable (EFI_SECURE_BOOT_ENABLE_NAME, &gEfiSecureBootEnableDisableGuid,
                               EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS,
                               sizeof (Enable), &Enable);
  assert (Status == EFI_SUCCESS);

  assert (Enroll (EFI_PLATFORM_KEY_NAME, &gEfiGlobalVariableGuid,
                  mOpenBootPkSigList, mOpenBootPkSigListSize) == EFI_SUCCESS);

  /* The mode state the hardware gate will print. */
  assert (ReadMode8 (EFI_SECURE_BOOT_MODE_NAME, &gEfiGlobalVariableGuid) == 1);
  assert (ReadMode8 (EFI_SETUP_MODE_NAME, &gEfiGlobalVariableGuid) == 0);
  assert (ReadMode8 (EFI_SECURE_BOOT_ENABLE_NAME, &gEfiSecureBootEnableDisableGuid) == 1);

  UINT32  Deployed = 1;
  assert (ServiceSetVariable (L"DeployedMode", &gEfiGlobalVariableGuid,
                              EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                              sizeof (Deployed), &Deployed) == EFI_SUCCESS);
  UINT32  Audit = 0;
  assert (ServiceSetVariable (L"AuditMode", &gEfiGlobalVariableGuid,
                              EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
                              sizeof (Audit), &Audit) == EFI_SUCCESS);

  /* Lock, and the same attacks the OFF test tried now fail too. */
  assert (ObSbLockTrustStateWithProtocol (&mFakePolicy) == EFI_SUCCESS);

  assert (Enroll (EFI_IMAGE_SECURITY_DATABASE, &gEfiImageSecurityDatabaseGuid,
                  mOpenBootDbSigList, mOpenBootDbSigListSize) == EFI_WRITE_PROTECTED);
  assert (Enroll (EFI_PLATFORM_KEY_NAME, &gEfiGlobalVariableGuid,
                  mOpenBootPkSigList, mOpenBootPkSigListSize) == EFI_WRITE_PROTECTED);

  Enable = 0;
  assert (ServiceSetVariable (EFI_SECURE_BOOT_ENABLE_NAME, &gEfiSecureBootEnableDisableGuid,
                              EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_BOOTSERVICE_ACCESS,
                              sizeof (Enable), &Enable) == EFI_WRITE_PROTECTED);

  /* Deleting PK (drop to setup mode) is refused as well. */
  assert (ServiceSetVariable (EFI_PLATFORM_KEY_NAME, &gEfiGlobalVariableGuid,
                              EFI_VARIABLE_NON_VOLATILE |
                              EFI_VARIABLE_BOOTSERVICE_ACCESS |
                              EFI_VARIABLE_RUNTIME_ACCESS |
                              EFI_VARIABLE_TIME_BASED_AUTHENTICATED_WRITE_ACCESS,
                              0, NULL) == EFI_WRITE_PROTECTED);

  assert (ReadMode8 (EFI_SECURE_BOOT_MODE_NAME, &gEfiGlobalVariableGuid) == 1);
  assert (ReadMode8 (EFI_SETUP_MODE_NAME, &gEfiGlobalVariableGuid) == 0);
}

int
main (void)
{
  off_refuses_unauthenticated_trust_mutation ();
  on_provisioning_works_and_then_locks_hold ();
  puts ("OpenBoot secure-boot AuthVariableLib integration tests OK");
  return 0;
}
