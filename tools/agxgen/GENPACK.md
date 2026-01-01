# genpack: field-description language and generator

`genpack.py` reads an XML description of GPU command words and writes a Python
module (`gen/agx3_pack.py`) and a C99 header (`gen/agx3_pack.h`). Python 3 standard library only.

    python3 tools/agxgen/genpack.py --all      # regenerate gen/ from agx3_cmd.xml, agx3_user.xml and agx3_desc.xml (also: python3 -m tools.agxgen genpack --all)
    python3 tools/agxgen/genpack.py            # one file: agx3_cmd.xml -> gen/agx3_pack.{py,h}; another XML -> gen/<its module name>.{py,h}
    python3 tools/agxgen/genpack.py in.xml --check          # validate the XML only
    python3 tools/agxgen/genpack.py in.xml --stats          # bits per struct by status P / H / U / zero_* / gap, and the sum of the rows
    python3 tools/agxgen/genpack.py in.xml --py out.py --h out.h

Tests (`tests/test_genpack_all.py`, `tests/test_genpack.py`) fail if the committed `gen/` files are stale: rerun the first command and commit.

## XML

Root element is arbitrary; children are `<import>`, `<fragment>`, `<enum>` and `<struct>`.

### Shared field blocks (families of near-identical structs)

    <fragment name="attach_tail"> <field .../> <address .../> ... </fragment>
    <struct name="AttachSet2" size="768"> <field .../> <include fragment="attach_tail"/> <field .../> </struct>

A `<fragment>` (top level, `field` and `address` children only, no nesting) is a block of fields with absolute bit positions; `<include fragment="X"/>`
inside a struct is replaced by those fields at that place in the field order. Fragments are expanded before any check, so the struct is
validated like a hand-written one (overlaps, gaps, duplicate names). `agx3_desc.xml` uses it for `AttachSet0..4` / `StoreSet0..4`
(one struct per render-target count, `desc.py` picks `AttachSet<n>` by name): the shared head, sampler block and tail are written once,
what differs between the counts stays in the struct. A fragment is not a macro with parameters; where counts differ (`count="n"` of the
texture-state array) the struct says so itself.

### Importing another file

    <import file="agx3_cmd.xml"/>          <!-- path relative to this XML file -->

The structs and enums of the imported file (not what it imports itself) can be used as field types (a nested struct, an enum) as if
they were defined here; they are not redefined. A name defined in both files, an import cycle and the same file imported twice are errors;
a nested imported struct is checked against its size like any nested struct. Generated output:

* Python: the module imports its sibling generated module (`from . import agx3_pack as _i0`, falling back to `import agx3_pack` when the
  generated modules are on `sys.path`) and binds the classes it uses (`Sampler = _i0.Sampler`), so there is one class per struct.
  `STRUCTS` / `ENUMS` list only the types defined by the file itself; `ALL_STRUCTS` / `ALL_ENUMS` also hold everything imported
  (transitively).
* C: `#include "agx3_pack.h"` (the header of the imported file, same naming rule) after `agx3_packrt.h`.
* The generated file names follow the XML name: `agx3_cmd.xml` -> `agx3_pack.{py,h}`, `agx3_<x>.xml` -> `agx3_<x>_pack.{py,h}`.
  Regenerate imported files first (or all together: `genpack.py --all`); the self-check of `genpack.py` does not read the committed `gen/` files.

Runtime: every generated module imports `packrt.py` (Sym, RawFloat, Reloc, GapError, UnresolvedSymbol, the struct base class) and every
generated header includes `gen/agx3_packrt.h`; copy both with the generated files.

    <enum name="ZFunc"><value name="Less" value="1"/> ... </enum>

    <struct name="Sampler" size="8" allow_gaps="false">     <!-- size in bytes, multiple of 4 -->
      <field name="max_lod" start="10" size="10" type="ufixed" frac="6" default="0" status="P"/>
    </struct>

* Layout: the struct is little-endian 32-bit words; `start` is a bit offset from the struct start
  (a field may cross words, up to 64 bits wide). `start="W:B"` means word W, bit B.
* `status`: MANDATORY on every `<field>` and `<address>` (a missing status is a generation error, there is no default): `P` proven, `H` inference, `U` unknown. Unknown bits are
  fields named `unk_*` with `status="U"` (zero in every captured object: `zero_*`). P needs a source, written as the optional `evidence="..."` attribute (free text: render_state row,
  reference statement, ANSWER block, fact number, scene pair); it is carried into `fields()` metadata (`f['evidence']`, '' when absent). An `<enum>` `<value>` may carry `status="H"` /
  `"U"` (values seen in the corpus have none); the generated module lists them in `ENUM_STATUS`.
* No raw residue: every bit must belong to a field; uncovered bits, overlaps and fields beyond `size`
  are generation errors (messages name file, struct, field). `allow_gaps="true"` permits gaps: they pack as
  zero and `unpack` raises `GapError` on a non-zero gap bit (`strict=False` records them in `obj.gap_bits` instead).
* `default`: value used when the object is built without the field. Without it the default is what raw 0 decodes to.

Types:

| type | Python value | notes |
|---|---|---|
| `uint`, `hex` | int | `hex` only changes printing |
| `int` | int | two's complement |
| `bool` | bool | 1 bit |
| `float` | float | 32-bit IEEE; patterns that do not survive float<->bytes (signalling NaN) are kept as `RawFloat(bits)`; NaN payloads and -0.0 round-trip bit-exactly |
| enum name | name (str), or int when the value has no name | unnamed values unpack losslessly |
| `ufixed`, `sfixed` | float | `frac="N"`, field width at most 53 bits |
| `va64` | VA | 64-bit VA |
| `va_lo32` | VA | low 32 bits of a VA (packing truncates; unpack gives a value below 2^32) |
| `va_hi8` | VA | bits 39:32 in an 8-bit field (shift 32, truncating) |
| `va_sh4` | VA | field = VA >> 4 (alignment checked) |
| `va_vdm6` | VA | field = (VA - 2^40) >> 6 |
| `address` | VA | generic: `shift="N"` `bias="0x.."` `trunc="true"`; field = (VA - bias) >> shift; the named forms are shorthands |
| `<OtherStruct>` | nested object | word-aligned, size inferred |

Other field attributes: `nullable="true"` (address types only: a raw 0 means "none" and is never symbolised; the plain base address packs as 0), `count="N"` (array of scalars or nested structs; optional `stride` in bits, default the element size),
`modifier=` for uint/hex/int: `log2` (value = 1 << raw), `minus(N)` (raw = value - N), `shl(N)` (raw = value >> N, must be aligned).

Split address, one logical address over two fields:

    <field name="sp_hi" start="224" size="8"  type="uint"/>
    <field name="sp_lo" start="256" size="32" type="uint"/>
    <address name="split" hi="sp_hi" lo="sp_lo" [shift= bias= trunc= status= default=]/>

The two pieces must be plain `uint` fields; they are consumed by the address (not attributes of the object).
value = ((hi << lo.size | lo) << shift) + bias.

## Python API (generated module)

* `Name(**fields)`, attributes per field; `STRUCTS = {name: class}`, `ENUMS`, `unknown_fields()` (status U or H).
* `obj.pack(addr_map=None) -> bytes`; `obj.pack_ex(addr_map) -> (bytes, relocs)`; `obj.relocs` holds the sites of the last pack.
  A `Sym(role, offset)` address resolves through `{role: base VA}`; each Sym-valued address yields
  `Reloc(offset, field, form, sym, va, parts)` (byte offset in the outermost struct, dotted field path, form name
  (`va64 va_lo32 va_hi8 va_sh4 va_vdm6 address split`), symbol, resolved VA, ((bit start, size), ...) low piece first).
  Plain int VAs are packed without a relocation record.
* `Name.unpack(data, symbolizer=None, strict=True)`; `symbolizer(va) -> Sym | None`.
* `Name.fields()` metadata (name, start, size, type, status, kind, count, ...), `to_dict()` / `from_dict()`
  (JSON-able: enums as names, symbols as `{"sym": role, "offset": n}`, non-finite or raw floats as `{"f32_bits": "0x.."}`),
  `__eq__` (bitwise for floats), `__repr__`.
* Range errors raise `ValueError` naming struct and field; unresolved symbol roles raise `UnresolvedSymbol` (a `KeyError`).

## C API (generated header)

`struct agx3_<snake_name>`, `#define AGX3_<SNAKE_NAME>_LENGTH <bytes>`,
`agx3_<name>_pack(uint32_t *out, const struct agx3_<name> *in)` and
`agx3_<name>_unpack(struct agx3_<name> *out, const uint32_t *in)`; enums as `enum agx3_<name> { AGX3_<ENUM>_<VALUE> = n }`.
Words are host-endian `uint32_t`. The C side takes final VAs (no symbols), masks instead of range-checking, and ignores gap bits on unpack.
Fixed point is `double`; floats round-trip through `memcpy`.
