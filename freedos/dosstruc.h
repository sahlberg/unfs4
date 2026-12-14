/* -*-  mode:c; tab-width:8; c-basic-offset:8; indent-tabs-mode:nil;  -*- */
/*
 * Copyright (c) 2026, Ronnie Sahlberg <ronniesahlberg@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The DOS kernel structures a network redirector works with, as DOS 4 and
 * later and FreeDOS lay them out. See Ralf Brown's Interrupt List, INT 2Fh
 * AH=11h, and INT 21h AX=5D06h for the swappable data area.
 */
#ifndef _DOSSTRUC_H_
#define _DOSSTRUC_H_

#include <stdint.h>

#pragma pack(push, 1)

/* Current directory structure, one per drive up to LASTDRIVE */
#define CDS_NET 0x8000
#define CDS_PHYS 0x4000
struct cds {
        char path[67];          /* "N:\DIR", the current directory */
        uint16_t flags;
        void __far *dpb;
        uint8_t redir[6];       /* for the redirector, unused here */
        uint16_t root;          /* offset of the root backslash in path, 2 */
        uint8_t dos4[7];
};

/* The search state DOS keeps in the DTA between FINDFIRST and FINDNEXT */
struct sdb {
        uint8_t drive;          /* bit 7 set for a network drive */
        char tmpl[11];          /* "FILE????TXT" */
        uint8_t attr;           /* search attributes */
        uint16_t pos;           /* ours: entries returned so far */
        uint16_t id;            /* ours: the search slot */
        uint8_t res[4];
};

/* A directory entry, as FINDFIRST returns it after the sdb */
struct dirent {
        char name[11];
        uint8_t attr;
        uint8_t res[10];
        uint16_t time;
        uint16_t date;
        uint16_t cluster;
        uint32_t size;
};

/* The swappable data area: only what we use */
struct sda {
        uint8_t f0[12];
        void __far *dta;        /* 0Ch: current DTA */
        uint8_t f1[0x9e - 0x10];
        char fn1[128];          /* 9Eh: first fully qualified name */
        char fn2[128];          /* 11Eh: second, for RENAME */
        struct sdb sdb;         /* 19Eh */
        struct dirent found;    /* 1B3h: the entry FINDFIRST found */
        struct cds cds_copy;    /* 1D3h */
        char fcb_fn1[11];       /* 22Bh */
        uint8_t f3;
        char fcb_fn2[11];
        uint8_t f4[11];
        uint8_t srch_attr;      /* 24Dh: search attributes */
        uint8_t open_mode;      /* 24Eh */
        uint8_t f5[0x282 - 0x24f];
        struct cds __far *cds;  /* 282h: the CDS of the drive */
        uint8_t f6[0x2dd - 0x286];
        uint16_t ext_action;    /* 2DDh: extended open action */
        uint16_t ext_attr;      /* 2DFh: extended open attributes */
        uint16_t ext_mode;      /* 2E1h: extended open mode */
};

/* System file table entry, as a redirector fills it in */
struct sft {
        uint16_t handles;       /* handles referring to it */
        uint16_t mode;          /* open mode, bit 15 for an FCB open */
        uint8_t attr;
        uint16_t dev_info;      /* bit 15 network, bit 6 not written, drive */
        void __far *dev;
        uint16_t start;         /* ours: the open file slot */
        uint32_t datetime;      /* time in the low word, date in the high */
        uint32_t size;
        uint32_t pos;
        uint16_t rel_cluster;
        uint16_t abs_cluster;
        uint16_t dir_sector;
        uint8_t dir_entry;
        char name[11];
};

#pragma pack(pop)

/* DOS file attributes */
#define A_RDONLY 0x01
#define A_HIDDEN 0x02
#define A_SYSTEM 0x04
#define A_LABEL  0x08
#define A_DIR    0x10
#define A_ARCH   0x20

/* DOS error codes */
#define DE_INVFUNC      1
#define DE_NOFILE       2
#define DE_NOPATH       3
#define DE_TOOMANY      4
#define DE_ACCESS       5
#define DE_BADHANDLE    6
#define DE_CURDIR       16
#define DE_NOMORE       18
#define DE_WRITEPROT    19
#define DE_DISKFULL     39
#define DE_NETERR       59
#define DE_EXISTS       80

#endif /* !_DOSSTRUC_H_ */
