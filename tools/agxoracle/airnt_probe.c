// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Lists the targets the M1 AGXCompilerCore (AIRNT API) can compile for: 14 archs incl. 355 (G17X). arm64e build: clang -arch arm64e -o airnt_probe airnt_probe.c
#include <dlfcn.h>
#include <stdio.h>
#include <stdint.h>
int main(){ setvbuf(stdout,0,_IONBF,0);
 void*h=dlopen("/System/Library/PrivateFrameworks/AGXCompilerCore.framework/Versions/A/AGXCompilerCore",RTLD_NOW);
 void*(*init)(void)=dlsym(h,"AIRNTInit");
 void (*defarch)(void*,uint32_t*,uint32_t*)=dlsym(h,"AIRNTGetDefaultArch");
 void (*sup)(void*,uint32_t**,uint32_t**,uint64_t*)=dlsym(h,"AIRNTGetSupportedArchs");
 const char*(*ver)(void)=dlsym(h,"AIRNTGetVersion");
 void*nt=init(); printf("nt %p\n",nt);
 uint32_t t=0,a=0; defarch(nt,&t,&a); printf("default target %08x arch %u\n",t,a);
 uint32_t*ts=0,*as=0; uint64_t n=0; sup(nt,&ts,&as,&n); printf("n=%llu\n",n);
 for(uint64_t i=0;i<n;i++) printf("  target %08x arch %u\n",ts[i],as[i]);
 return 0;}
