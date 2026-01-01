// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// dxasm IN OUT : a DXIL program part (program header + bitcode, as agxumd's AGXUMD_SHADERDUMP writes it) -> a DXIL container (IDxcAssembler, signatures from the metadata); sign with dxv afterwards
#include <windows.h>
#include <stdio.h>
#include <vector>
#include <dxcapi.h>
int main(int argc, char **argv)
{
    if (argc < 3) return 2;
    FILE *f = fopen(argv[1], "rb"); if (!f) return 3;
    std::vector<unsigned char> b; unsigned char t[65536]; size_t n;
    while ((n = fread(t, 1, sizeof t, f)) > 0) b.insert(b.end(), t, t + n);
    fclose(f);
    size_t off = 0;
    if (b.size() > 24 && memcmp(&b[8], "DXIL", 4) == 0) off = 8 + *(unsigned *)&b[12 + 4];   // program header: version, size, 'DXIL', dxil version, bitcode offset (from +8), size
    printf("input %zu bytes, bitcode at +%zu (%02x %02x)\n", b.size(), off, b[off], b[off + 1]);
    HMODULE m = LoadLibraryA("dxcompiler.dll"); if (!m) { printf("no dxcompiler.dll\n"); return 4; }
    DxcCreateInstanceProc cr = (DxcCreateInstanceProc)GetProcAddress(m, "DxcCreateInstance");
    IDxcLibrary *lib = nullptr; IDxcAssembler *as = nullptr;
    if (FAILED(cr(CLSID_DxcLibrary, __uuidof(IDxcLibrary), (void **)&lib)) || FAILED(cr(CLSID_DxcAssembler, __uuidof(IDxcAssembler), (void **)&as))) { printf("create failed\n"); return 5; }
    IDxcBlobEncoding *in = nullptr;
    lib->CreateBlobWithEncodingFromPinned(&b[off], (UINT32)(b.size() - off), 0, &in);
    IDxcOperationResult *r = nullptr;
    HRESULT hr = as->AssembleToContainer(in, &r);
    HRESULT st = E_FAIL; if (r) r->GetStatus(&st);
    if (FAILED(hr) || FAILED(st)) {
        IDxcBlobEncoding *e = nullptr; if (r) r->GetErrorBuffer(&e);
        printf("assemble failed hr 0x%08lx status 0x%08lx: %s\n", hr, st, e ? (const char *)e->GetBufferPointer() : "");
        return 6;
    }
    IDxcBlob *o = nullptr; r->GetResult(&o);
    f = fopen(argv[2], "wb"); fwrite(o->GetBufferPointer(), 1, o->GetBufferSize(), f); fclose(f);
    printf("container %zu bytes -> %s\n", (size_t)o->GetBufferSize(), argv[2]);
    return 0;
}
