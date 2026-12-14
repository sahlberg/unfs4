/* -*-  mode:c; tab-width:8; c-basic-offset:8; indent-tabs-mode:nil;  -*- */
/*
 * Copyright (c) 2026, Ronnie Sahlberg <ronniesahlberg@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * What the parts of NFS.EXE share. NFS.EXE is laid out as
 *
 *   PSP | code | data | stack | arena | install code   (see Makefile.freedos)
 *
 * and keeps all but the install code (init.c) when it goes resident, and
 * of the arena only what the drives it is set up for need. The install
 * code calls the rest only through the __far functions here.
 */
#ifndef _NFS_H_
#define _NFS_H_

#include <stdint.h>

#define NFS_VERSION "0.2"

/* Drives that can be mounted at once, each with its own connection */
#define NFS_MAX_MOUNTS 4

/* Seconds to wait for a connection, and for the server to answer */
#define NFS_CONNECT_TIMEOUT 5
#define NFS_TIMEOUT 15

/* What a socket keeps of the server's replies: the TCP window we offer */
#ifndef NFS_RCVBUF
#define NFS_RCVBUF 1536
#endif

/* Our largest packet, whatever MTU mTCP's other programs use: we send
 * segments of 536 bytes, and keep only small transmit buffers */
#ifndef NFS_MTU
#define NFS_MTU 576
#endif

/* Our INT 2Fh multiplex functions, AH = our id */
#define API_CHECK       0x00    /* AL=FFh, BX:CX = signature */
#define API_SHARED      0x01    /* DX:AX -> struct shared */
#define API_MOUNT       0x02    /* ES:DI -> struct mount_req, AX = error */
#define API_UMOUNT      0x03    /* BL = drive, FFh all */
#define API_SHUTDOWN    0x04    /* unmount all, let go of the network */
#define SIG_BX          0x554e  /* "UN" */
#define SIG_CX          0x4634  /* "F4" */

struct mount {
        uint8_t used;
        uint32_t ip;            /* network byte order */
        uint32_t uid;
        uint32_t gid;
        char path[128];         /* the export */
        struct unfs4_context *u;
};

struct mount_req {
        uint8_t drive;          /* 0 = A: */
        uint32_t ip;
        uint32_t uid;
        uint32_t gid;
        char path[128];         /* the export */
        uint32_t status;        /* out: the NFS status of a failed mount */
};

/* What the resident copy shares with the others, through API_SHARED */
struct shared {
        uint16_t psp;
        uint8_t mux;
        uint8_t drive_map[26];  /* mount slot, or 0xff */
        struct mount mounts[NFS_MAX_MOUNTS];
        void (__interrupt __far *old2f)(void);
        void (__interrupt __far *new2f)(void);
        void (__interrupt __far *new1c)(void);
        uint32_t calls;         /* redirector calls served */
        uint16_t resident;      /* paragraphs */
        uint16_t arena;         /* bytes of buffers */
        uint16_t stack_lo;      /* our stack in DGROUP, for STATUS */
        uint16_t stack_hi;
};

/* The network settings, from the mTCP configuration file */
struct net_cfg {
        uint8_t pktint;
        uint8_t ip[4];
        uint8_t mask[4];
        uint8_t gw[4];
        uint16_t mtu;
        uint8_t drives;         /* to have buffers for */
};

#ifdef __cplusplus
extern "C" {
#endif

/* nfs.c */
extern struct shared sh;
extern uint8_t busy;
extern uint16_t stack_top;
struct sda;
extern struct sda __far *sda;
extern uint8_t __far *lol;
extern uint16_t heap_len;
void __interrupt __far int_2f();
int __far res_mount(struct mount_req __far *req);

/* seg.asm: the arena, NFS_ARENA bytes, and the end of the program */
extern uint8_t __far arena[];
extern uint8_t __far image_end[];

/* net.cpp, on mTCP */
uint16_t __far net_arena_size(const struct net_cfg __far *cfg);
int __far net_start(const struct net_cfg __far *cfg);
void __far net_stop(void);

/* init.c */
int __far nfs_main(void);

#ifdef __cplusplus
}
#endif

#endif /* !_NFS_H_ */
