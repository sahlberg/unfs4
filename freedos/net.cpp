/* -*-  mode:c; tab-width:8; c-basic-offset:8; indent-tabs-mode:nil;  -*- */
/*
 * Copyright (c) 2026, Ronnie Sahlberg <ronniesahlberg@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The sockets unfs4 talks to (UNFS4_FEATURE_EXTERN_SOCKET), on mTCP.
 *
 * Most of this runs inside DOS, when the redirector serves a call, so it
 * must not call DOS: mTCP is built without its idle calls (INT 28h) and
 * without tracing, see mtcpnfs.cfg. Its clock is its own INT 1Ch tick.
 * Its memory comes from nfs.c's arena, and so do its sockets' buffers.
 * mTCP and NFS.EXE together are GPLv3, as mTCP is.
 */
#include <dos.h>
#include <stdio.h>          /* for mTCP's headers */
#include <stdlib.h>
#include <string.h>

#include "types.h"
/* For TcpSocket::sendPureAck(), see unfs4_net_read() */
#define private public
#include "packet.h"
#include "arp.h"
#include "ip.h"
#include "tcp.h"
#include "tcpsockm.h"
#include "timer.h"

extern "C" {
#include "unfs4.h"
#include "nfs.h"
}

static TcpSocket *conns[NFS_MAX_MOUNTS];
static uint16_t next_port;

static void drive(void)
{
        PACKET_PROCESS_SINGLE;
        Arp::driveArp();
        Tcp::drivePackets();
}

/* Closes s and frees it, once the server has closed it too: mTCP gives up
 * on that after TCP_CLOSE_TIMEOUT, see mtcpnfs.cfg. Until then it keeps
 * its socket and receive buffer, which a new connection would need.
 */
static void drop(TcpSocket *s)
{
        s->closeNonblocking();
        while (!s->isCloseDone()) {
                drive();
        }
        TcpSocketMgr::freeSocket(s);
}

/* Transmit buffers: an 8k WRITE waits for its ACKs a segment or two at a time */
#define NFS_XMIT 2

/* What net_start() allocates for cfg->drives drives, and their mounts */
extern "C" uint16_t __far net_arena_size(const struct net_cfg __far *cfg)
{
        uint16_t mss = (cfg->mtu < NFS_MTU ? cfg->mtu : NFS_MTU) - 40, socks = cfg->drives;
        uint32_t n;

        n = (uint32_t)PACKET_BUFFERS * PACKET_BUFFER_LEN;
        n += NFS_XMIT * (uint32_t)(sizeof(TcpBuffer) + mss);
        n += socks * (uint32_t)sizeof(TcpSocket);
        n += socks * (uint32_t)(NFS_RCVBUF + 1);
        n += cfg->drives * (uint32_t)sizeof(struct unfs4_context);
        /* The size word and rounding of each block */
        n += (4 + 2 * socks) * 4;
        return n > 0xfff0u ? 0xfff0u : (uint16_t)n;
}

/* Starts mTCP, as its Utils::initStack does, without its stdio. Before
 * going resident: it allocates, and the packet driver starts calling us.
 */
extern "C" int __far net_start(const struct net_cfg __far *cfg)
{
        IpAddr_t a;

        memcpy(a, cfg->ip, 4);
        Ip::setMyIpAddr(a);
        memcpy(a, cfg->mask, 4);
        Ip::setMyNetmask(a);
        memcpy(Gateway, cfg->gw, 4);
        MyMTU = cfg->mtu < NFS_MTU ? cfg->mtu : NFS_MTU;
        srand((unsigned)TIMER_GET_CURRENT());

        if (Buffer_init()) {
                return -1;
        }
        if (Packet_init(cfg->pktint)) {
                Buffer_stop();
                return -2;
        }
        Packet_get_addr(MyEthAddr);
        if (Packet_registerEtherType(0x0800, Ip::process) ||
            Packet_registerEtherType(0x0806, Arp::processArp)) {
                Packet_release_type();
                Buffer_stop();
                return -2;
        }
        Timer_start();
        Arp::init();
        if (TcpSocketMgr::init(cfg->drives) || TcpBuffer::init(NFS_XMIT)) {
                net_stop();
                return -1;
        }
        Buffer_startReceiving();
        next_port = 1024 + (uint16_t)(TIMER_GET_CURRENT() % 30000u);
        return 0;
}

/* And stops it, as Utils::endStack */
extern "C" void __far net_stop(void)
{
        int i;

        for (i = 0; i < NFS_MAX_MOUNTS; i++) {
                if (conns[i]) {
                        drop(conns[i]);
                        conns[i] = NULL;
                }
        }
        Buffer_stopReceiving();
        Packet_release_type();
        TcpSocketMgr::stop();
        TcpBuffer::stop();
        Timer_stop();
        Buffer_stop();
}

/* The socket for a descriptor */
static TcpSocket *sock(int fd)
{
        if (fd < 0 || fd >= NFS_MAX_MOUNTS) {
                return NULL;
        }
        return conns[fd];
}

/* Also when reconnecting inside DOS: the receive buffer it allocates is
 * the one the last connection freed.
 */
extern "C" int unfs4_net_connect(uint32_t ip, uint16_t port)
{
        TcpSocket *s;
        IpAddr_t host;
        int fd;

        for (fd = 0; fd < NFS_MAX_MOUNTS && conns[fd]; fd++) {
        }
        if (fd == NFS_MAX_MOUNTS) {
                return -1;
        }
        s = TcpSocketMgr::getSocket();
        if (s == NULL) {
                return -1;
        }
        if (s->setRecvBuffer(NFS_RCVBUF)) {
                TcpSocketMgr::freeSocket(s);
                return -1;
        }
        memcpy(host, &ip, 4);
        if (++next_port < 1024) {
                next_port = 1024;
        }
        if (s->connect(next_port, host, port, NFS_CONNECT_TIMEOUT * 1000ul)) {
                drop(s);
                return -1;
        }
        conns[fd] = s;
        return fd;
}

extern "C" int unfs4_net_read(int fd, void *buf, int len)
{
        TcpSocket *s = sock(fd);
        clockTicks_t start = TIMER_GET_CURRENT();
        int16_t n;

        uint16_t win;

        if (s == NULL) {
                return -1;
        }
        for (;;) {
                win = s->rcvBufSize - s->rcvBufEntries;
                n = s->recv((uint8_t *)buf, len);
                /* mTCP tells the server the window opened only if it was
                 * shut. One too small for a segment the server would not
                 * fill either (silly window avoidance): it waits, and
                 * reads stall. Tell it once there is room for one.
                 */
                if (n > 0 && win && win < NFS_MTU - 40 &&
                    s->rcvBufSize - s->rcvBufEntries >= NFS_MTU - 40) {
                        s->sendPureAck();
                }
                if (n) {
                        return n > 0 ? n : -1;
                }
                if (s->isRemoteClosed() ||
                    Timer_diff(start, TIMER_GET_CURRENT()) > TIMER_SECS_TO_TICKS(NFS_TIMEOUT)) {
                        return -1;
                }
                drive();
        }
}

extern "C" int unfs4_net_write(int fd, const void *buf, int len)
{
        TcpSocket *s = sock(fd);
        clockTicks_t start = TIMER_GET_CURRENT();
        int done = 0;
        int16_t n;

        if (s == NULL) {
                return -1;
        }
        while (done < len) {
                n = s->send((uint8_t *)buf + done, len - done);
                if (n < 0) {
                        return -1;
                }
                if (n) {
                        done += n;
                        start = TIMER_GET_CURRENT();
                } else if (Timer_diff(start, TIMER_GET_CURRENT()) > TIMER_SECS_TO_TICKS(NFS_TIMEOUT)) {
                        return -1;
                }
                drive();
        }
        return done;
}

extern "C" void unfs4_net_close(int fd)
{
        TcpSocket *s = sock(fd);

        if (s) {
                conns[fd] = NULL;
                drop(s);
        }
}
