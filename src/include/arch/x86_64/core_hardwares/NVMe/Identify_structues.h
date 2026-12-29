#pragma once
#include "abi/base_types.h"

namespace NVMe {

struct __attribute__((packed)) ns_list_t {
    u32 nsid[1024];
};
static_assert(sizeof(ns_list_t) == 4096, "ns_list_t must be 4096 bytes");

struct __attribute__((packed)) lbaf_entry_t {
    u16 ms;
    u8  lbads;
    u8  rp_padding;
};
static_assert(sizeof(lbaf_entry_t) == 4, "lbaf_entry_t must be 4 bytes");

// Identify Namespace Data Structure (NVM Cmd Set) - 4096 bytes
struct __attribute__((packed)) identify_ns_nvm_t {
    u64 nsze;            // 000h
    u64 ncap;            // 008h
    u64 nuse;            // 010h
    u8  nsfeat;          // 018h
    u8  nlbaf;           // 019h
    u8  flbas;           // 01Ah
    u8  mc;              // 01Bh
    u8  dpc;             // 01Ch
    u8  dps;             // 01Dh
    u8  nmic;            // 01Eh
    u8  rescap;          // 01Fh
    u8  fpi;             // 020h
    u8  dlfeat;          // 021h
    u16 nawun;           // 022h
    u16 nawupf;          // 024h
    u16 nacwu;           // 026h
    u16 nabsn;           // 028h
    u16 nabo;            // 02Ah
    u16 nabspf;          // 02Ch
    u16 noiob;           // 02Eh
    u64 nvmcap[2];       // 030h
    u64 npwg;            // 040h
    u64 npwa;            // 048h
    u64 npdg;            // 050h
    u64 npda;            // 058h
    u32 nows;            // 060h
    u16 mssrl;           // 064h
    u32 mcl;             // 066h
    u8  msrc;            // 06Ah
    u8  nulbaf;          // 06Bh
    u8  _06c[3];         // 06Ch
    u8  kpiodaag;        // 06Fh
    u8  _070[4];         // 070h
    u32 anagrpid;        // 074h
    u8  _078[3];         // 078h
    u8  nsattr;          // 07Bh
    u16 nvmsetid;        // 07Ch
    u16 endgid;          // 07Eh
    u8  nguid[16];       // 080h
    u8  eui64[8];        // 090h
    u8  pad_098[3944];   // 098h-FFFh
};
static_assert(sizeof(identify_ns_nvm_t) == 4096, "identify_ns_nvm_t must be 4096 bytes");

// Identify Controller Data Structure - 4096 bytes
// Only the most commonly accessed fields are defined
struct __attribute__((packed)) identify_ctrl_t {
    u16 vid;              // 000h
    u16 ssvid;            // 002h
    u8  sn[20];           // 004h
    u8  mn[40];           // 018h
    u8  fr[8];            // 040h
    u8  rab;              // 048h
    u8  ieee[3];          // 049h
    u8  cmic;             // 04Ch
    u8  mdts;             // 04Dh
    u16 cntlid;           // 04Eh
    u32 ver;              // 050h
    u32 rtd3r;            // 054h
    u32 rtd3e;            // 058h
    u32 oaes;             // 05Ch
    u32 ctratt;           // 060h
    u8  rsv_064[28];      // 064h-07Fh
    u16 acl;              // 080h
    u8  aerl;             // 082h
    u8  oacs;              // 083h
    u8  rsv_084[380];     // 084h-1FFh
    u8  sqes;             // 200h
    u8  cqes;             // 201h
    u16 maxcmd;           // 202h
    u32 nn;               // 204h
    u16 oncs;             // 208h
    u16 fuses;            // 20Ah
    u8  fna;              // 20Ch
    u8  vwc;              // 20Dh
    u16 awun;             // 20Eh
    u16 awupf;            // 210h
    u8  icsvscc;          // 212h
    u8  nwpc;             // 213h
    u16 acwu;             // 214h
    u16 cdfs;             // 216h
    u32 sgls;             // 218h
    u32 mnan;             // 21Ch
    u8  pad_220[3552]; /**/   // 220h-FFFh
};
static_assert(sizeof(identify_ctrl_t) == 4096, "identify_ctrl_t must be 4096 bytes");

// All these structs are 4096 bytes as per NVMe spec
struct __attribute__((packed)) identify_ns_indep_t {
    u8  data[4096];
};
static_assert(sizeof(identify_ns_indep_t) == 4096, "identify_ns_indep_t must be 4096 bytes");

struct __attribute__((packed)) primary_ctrl_caps_t {
    u8  data[4096];
};
static_assert(sizeof(primary_ctrl_caps_t) == 4096, "primary_ctrl_caps_t must be 4096 bytes");

} // namespace NVMe
