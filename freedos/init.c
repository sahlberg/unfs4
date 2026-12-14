/* -*-  mode:c; tab-width:8; c-basic-offset:8; indent-tabs-mode:nil;  -*- */
/*
 * Copyright (c) 2026, Ronnie Sahlberg <ronniesahlberg@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * The commands of NFS.EXE, and INSTALL:
 *
 *   NFS INSTALL      goes resident: mTCP from %MTCPCFG%, INT 2Fh, and
 *                    mounts the NFS_MOUNT lines of that file
 *   NFS MOUNT N: server:/export [/UID:n] [/GID:n]
 *   NFS UMOUNT N: | /ALL
 *   NFS STATUS
 *   NFS UNINSTALL
 *
 * Every command but INSTALL runs as an ordinary program that finds the
 * resident copy on its INT 2Fh multiplex id and calls it there.
 *
 * This code is in a segment of its own, ITEXT, after everything that
 * stays resident, and INSTALL leaves it behind. Its calls within ITEXT
 * are near; it calls the resident part only through its __far functions
 * (nfs.h) and so cannot call the C library either: it calls DOS through
 * seg.asm, and has the little else it needs here. Its strings are in
 * ITEXT too (-zc), and it keeps nothing in static variables.
 */
#include <dos.h>
#include <i86.h>
#include <stddef.h>

#include "unfs4.h"
#include "nfs.h"
#include "dosstruc.h"

/* From the C library's startup: the program's stack, which we leave to
 * the resident part, and our PSP */
extern unsigned _STACKLOW, _STACKTOP;
extern unsigned _psp;

#define STACK_FILL 0x5a5a

struct xregs {
        uint16_t ax, bx, cx, dx, si, di, ds, es;
        uint16_t cflag;
};
void xint21(struct xregs __far *r);
void xint2f(struct xregs __far *r);

static void zero(void __far *p, uint16_t n)
{
        uint8_t __far *b = p;

        while (n--) {
                *b++ = 0;
        }
}

static uint16_t slen(const char __far *s)
{
        uint16_t n = 0;

        while (s[n]) {
                n++;
        }
        return n;
}

static char upper(char c)
{
        return (c >= 'a' && c <= 'z') ? c - 32 : c;
}

/* Case-insensitive: does s start with the word w, all of it? */
static int is_word(const char __far *s, const char __far *w)
{
        while (*w) {
                if (upper(*s++) != *w++) {
                        return 0;
                }
        }
        return *s == 0 || *s == ' ' || *s == '\t';
}

/*
 * Output, to standard output so that it can be redirected
 */
static void write_out(const char __far *s, uint16_t n)
{
        struct xregs r;

        if (n == 0) {
                return;
        }
        r.ax = 0x4000;
        r.bx = 1;
        r.cx = n;
        r.ds = FP_SEG(s);
        r.dx = FP_OFF(s);
        xint21(&r);
}

static void say(const char __far *s)
{
        uint16_t n;

        while (*s) {
                for (n = 0; s[n] && s[n] != '\n'; n++) {
                }
                write_out(s, n);
                if (s[n] == '\n') {
                        write_out("\r\n", 2);
                        n++;
                }
                s += n;
        }
}

static void say_char(char c)
{
        write_out(&c, 1);
}

/* v / 10, and v % 10 returned, in 16-bit divisions: no C library */
static uint16_t div10(uint32_t *v)
{
        uint16_t hi = (uint16_t)(*v >> 16), lo = (uint16_t)*v;
        uint16_t qh, qm, ql, r;

        qh = hi / 10;
        r = hi % 10;
        r = (r << 8) | (lo >> 8);
        qm = r / 10;
        r = (r % 10 << 8) | (lo & 0xff);
        ql = r / 10;
        *v = ((uint32_t)qh << 16) | ((uint16_t)qm << 8) | ql;
        return r % 10;
}

static void say_num(uint32_t v)
{
        char b[11];
        int i = 10;

        b[i] = 0;
        do {
                b[--i] = '0' + div10(&v);
        } while (v);
        say(b + i);
}

static void say_ip(uint32_t ip)
{
        uint8_t *b = (uint8_t *)&ip;
        int i;

        for (i = 0; i < 4; i++) {
                if (i) {
                        say_char('.');
                }
                say_num(b[i]);
        }
}

static const char __far *dos_error(int e)
{
        switch (e) {
        case DE_NOFILE:   return "not found";
        case DE_NOPATH:   return "no such path, or drive past LASTDRIVE";
        case DE_TOOMANY:  return "no free drive: see NFS_DRIVES";
        case DE_ACCESS:   return "access denied, or the drive is in use";
        case DE_NETERR:   return "cannot reach the server";
        case DE_INVFUNC:  return "not supported";
        }
        return "failed";
}

static void usage(void)
{
        say("NFS " NFS_VERSION ", an NFSv4 client for DOS on unfs4 and mTCP\n\n"
            "NFS INSTALL                  go resident\n"
            "NFS MOUNT d: server:/export [/UID:n] [/GID:n]\n"
            "NFS UMOUNT d: | /ALL\n"
            "NFS STATUS\n"
            "NFS UNINSTALL\n\n"
            "The mTCP configuration file, %MTCPCFG%, sets the network (PACKETINT,\n"
            "IPADDR, NETMASK, GATEWAY and MTU, or DHCP.EXE does) and NFS.EXE's:\n"
            "  NFS_UID 1000\n"
            "  NFS_GID 1000\n"
            "  NFS_MOUNT N: 192.168.124.1:/data\n"
            "  NFS_DRIVES 2      buffers for this many drives, if more than mounted\n"
            "The server is given by its IP address.\n");
}

/*
 * Parsing
 */
static const char __far *skip_space(const char __far *s)
{
        while (*s == ' ' || *s == '\t') {
                s++;
        }
        return s;
}

/* Decimal, or hex after 0x. Returns the end, or NULL if there is no number */
static const char __far *parse_num(const char __far *s, uint32_t *v)
{
        const char __far *start;
        int hex = 0, d;

        *v = 0;
        if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
                hex = 1;
                s += 2;
        }
        for (start = s;; s++) {
                char c = upper(*s);

                if (c >= '0' && c <= '9') {
                        d = c - '0';
                } else if (hex && c >= 'A' && c <= 'F') {
                        d = c - 'A' + 10;
                } else {
                        break;
                }
                if (hex) {
                        *v = (*v << 4) | d;
                } else {
                        *v = (*v << 3) + (*v << 1) + d;
                }
        }
        return s == start ? NULL : s;
}

/* "192.168.1.2" to an address in network byte order */
static const char __far *parse_ip(const char __far *s, uint8_t *ip)
{
        uint32_t v;
        int i;

        for (i = 0; i < 4; i++) {
                if (i && *s++ != '.') {
                        return NULL;
                }
                if ((s = parse_num(s, &v)) == NULL || v > 255) {
                        return NULL;
                }
                ip[i] = (uint8_t)v;
        }
        return s;
}

/* "N:", or "N" */
static int parse_drive(const char __far *s)
{
        char c = upper(s[0]);

        if (c < 'A' || c > 'Z' || (s[1] != ':' && s[1] != ' ' && s[1]) ||
            (s[1] == ':' && s[2] && s[2] != ' ' && s[2] != '\t')) {
                return -1;
        }
        return c - 'A';
}

/* "d: server:/export" or "server:/export": the server is an IP address */
static int parse_target(const char __far *s, struct mount_req *req)
{
        int n;

        if ((s = parse_ip(s, (uint8_t *)&req->ip)) == NULL || s[0] != ':' || s[1] != '/') {
                return -1;
        }
        for (s++, n = 0; *s && *s != ' ' && *s != '\t' && *s != '"'; s++) {
                if (n == sizeof(req->path) - 1) {
                        return -1;
                }
                req->path[n++] = *s;
        }
        req->path[n] = 0;
        return 0;
}

/*
 * The mTCP configuration file, %MTCPCFG%
 */
struct cfgfile {
        uint16_t h;
        uint16_t pos, len;
        char buf[256];
};

static int cfg_open(struct cfgfile *f)
{
        const char __far *env = MK_FP(*(uint16_t __far *)MK_FP(_psp, 0x2c), 0);
        struct xregs r;

        const char __far *name = "MTCPCFG=";
        int i;

        while (*env) {
                for (i = 0; name[i] && upper(env[i]) == name[i]; i++) {
                }
                if (name[i] == 0) {
                        r.ax = 0x3d00;
                        r.ds = FP_SEG(env);
                        r.dx = FP_OFF(env) + i;
                        xint21(&r);
                        if (r.cflag) {
                                return -1;
                        }
                        f->h = r.ax;
                        f->pos = f->len = 0;
                        return 0;
                }
                env += slen(env) + 1;
        }
        return -1;
}

static void cfg_close(struct cfgfile *f)
{
        struct xregs r;

        r.ax = 0x3e00;
        r.bx = f->h;
        xint21(&r);
}

/* The next line, without its end; -1 at the end of the file */
static int cfg_line(struct cfgfile *f, char *line, int max)
{
        struct xregs r;
        int n = 0;
        char c;

        for (;;) {
                if (f->pos == f->len) {
                        r.ax = 0x3f00;
                        r.bx = f->h;
                        r.cx = sizeof(f->buf);
                        r.ds = FP_SEG((void __far *)f->buf);
                        r.dx = FP_OFF((void __far *)f->buf);
                        xint21(&r);
                        if (r.cflag || r.ax == 0) {
                                line[n] = 0;
                                return n ? n : -1;
                        }
                        f->pos = 0;
                        f->len = r.ax;
                }
                c = f->buf[f->pos++];
                if (c == '\n') {
                        line[n] = 0;
                        return n;
                }
                if (c != '\r' && c != 0x1a && n < max - 1) {
                        line[n++] = c;
                }
        }
}

struct config {
        struct net_cfg net;
        uint32_t uid, gid;
        int mounts;             /* NFS_MOUNT lines */
        int drives;             /* NFS_DRIVES */
        int have_ip;
};

/* The value of the key at the start of line, or NULL */
static const char __far *cfg_value(const char *line, const char __far *key)
{
        const char __far *s = skip_space(line);

        if (!is_word(s, key)) {
                return NULL;
        }
        return skip_space(s + slen(key));
}

/* The network and the NFS_ settings, all but the mounts */
static int read_config(struct config *c)
{
        struct cfgfile f;
        char line[160];
        const char __far *v;
        uint32_t n;

        if (cfg_open(&f)) {
                say("Cannot read the mTCP configuration file: is MTCPCFG set?\n");
                return -1;
        }
        while (cfg_line(&f, line, sizeof(line)) >= 0) {
                if ((v = cfg_value(line, "PACKETINT")) && parse_num(v, &n)) {
                        c->net.pktint = (uint8_t)n;
                } else if ((v = cfg_value(line, "IPADDR"))) {
                        c->have_ip = parse_ip(v, c->net.ip) != NULL;
                } else if ((v = cfg_value(line, "NETMASK"))) {
                        parse_ip(v, c->net.mask);
                } else if ((v = cfg_value(line, "GATEWAY"))) {
                        parse_ip(v, c->net.gw);
                } else if ((v = cfg_value(line, "MTU")) && parse_num(v, &n) &&
                           n >= 576 && n <= 1500) {
                        c->net.mtu = (uint16_t)n;
                } else if ((v = cfg_value(line, "NFS_UID")) && parse_num(v, &n)) {
                        c->uid = n;
                } else if ((v = cfg_value(line, "NFS_GID")) && parse_num(v, &n)) {
                        c->gid = n;
                } else if ((v = cfg_value(line, "NFS_DRIVES")) && parse_num(v, &n)) {
                        c->drives = (int)n;
                } else if (cfg_value(line, "NFS_MOUNT")) {
                        c->mounts++;
                }
        }
        cfg_close(&f);
        if (c->net.pktint < 0x60 || c->net.pktint > 0x80 || !c->have_ip) {
                say("The mTCP configuration file needs PACKETINT and IPADDR\n");
                return -1;
        }
        return 0;
}

static void say_mount(int rc, struct mount_req *req)
{
        say_char('A' + req->drive);
        say(": ");
        say_ip(req->ip);
        say_char(':');
        say(req->path);
        if (rc) {
                say(": ");
                say(dos_error(rc));
                if (req->status && req->status != UNFS4_ERR_CONN) {
                        say(" (NFS error ");
                        say_num(req->status);
                        say_char(')');
                }
        }
        say("\n");
}

/* The NFS_MOUNT lines */
static void mount_config(struct config *c)
{
        struct cfgfile f;
        struct mount_req req;
        char line[160];
        const char __far *v;
        int rc;

        if (cfg_open(&f)) {
                return;
        }
        while (cfg_line(&f, line, sizeof(line)) >= 0) {
                if ((v = cfg_value(line, "NFS_MOUNT")) == NULL) {
                        continue;
                }
                if (*v == '"') {
                        v++;
                }
                zero(&req, sizeof(req));
                req.uid = c->uid;
                req.gid = c->gid;
                rc = parse_drive(v);
                if (rc < 0 || v[1] != ':' || parse_target(skip_space(v + 2), &req)) {
                        say("NFS_MOUNT ");
                        say(v);
                        say(": not d: server:/export, with the server's IP address\n");
                        continue;
                }
                req.drive = (uint8_t)rc;
                say_mount(res_mount(&req), &req);
        }
        cfg_close(&f);
}

/*
 * The resident copy
 */

/* Our multiplex id, if we are resident, else 0 and a free one in *free_id */
static uint8_t find_resident(uint8_t *free_id)
{
        struct xregs r;
        int id;

        *free_id = 0;
        for (id = 0xc0; id <= 0xff; id++) {
                r.ax = id << 8;
                r.bx = 0;
                r.cx = 0;
                xint2f(&r);
                if ((r.ax & 0xff) == 0) {
                        if (!*free_id) {
                                *free_id = id;
                        }
                } else if ((r.ax & 0xff) == 0xff && r.bx == SIG_BX && r.cx == SIG_CX) {
                        return id;
                }
        }
        return 0;
}

static int call_resident(uint8_t mux, uint8_t fn, uint8_t bl, void __far *p, struct xregs *out)
{
        struct xregs r;

        r.ax = (mux << 8) | fn;
        r.bx = bl;
        r.es = FP_SEG(p);
        r.di = FP_OFF(p);
        xint2f(&r);
        if (out) {
                *out = r;
        }
        return r.cflag ? r.ax : 0;
}

static struct shared __far *get_shared(uint8_t mux)
{
        struct xregs r;

        call_resident(mux, API_SHARED, 0, NULL, &r);
        return MK_FP(r.dx, r.ax);
}

static void (__interrupt __far *get_vect(uint8_t n))()
{
        struct xregs r;

        r.ax = 0x3500 | n;
        xint21(&r);
        return MK_FP(r.es, r.bx);
}

static void set_vect(uint8_t n, void (__interrupt __far *f)())
{
        struct xregs r;

        r.ax = 0x2500 | n;
        r.ds = FP_SEG(f);
        r.dx = FP_OFF(f);
        xint21(&r);
}

/*
 * INSTALL
 */
static int install(void)
{
        struct xregs r;
        struct config c;
        uint16_t __far *stack, i, paras;
        uint8_t mux;
        int rc;

        if (find_resident(&mux)) {
                say("NFS is already installed\n");
                return 1;
        }
        if (mux == 0) {
                say("No free INT 2Fh multiplex id\n");
                return 1;
        }
        r.ax = 0x3000;
        xint21(&r);
        if ((r.ax & 0xff) < 4) {
                say("NFS needs DOS 4 or later\n");
                return 1;
        }
        r.ax = 0x1100;
        xint2f(&r);
        if ((r.ax & 0xff) == 1) {
                say("Network redirectors are not allowed here\n");
                return 1;
        }

        zero(&c, sizeof(c));
        c.net.mtu = 576;
        if (read_config(&c)) {
                return 1;
        }
        c.net.drives = (uint8_t)(c.drives > c.mounts ? c.drives : c.mounts);
        if (c.net.drives == 0) {
                c.net.drives = 1;
        }
        if (c.net.drives > NFS_MAX_MOUNTS) {
                c.net.drives = NFS_MAX_MOUNTS;
        }
        heap_len = net_arena_size(&c.net) & ~1;
        if (heap_len > NFS_ARENA) {
                say("Too many drives for NFS_ARENA\n");
                return 1;
        }
        *(uint16_t __far *)arena = heap_len;
        rc = net_start(&c.net);
        if (rc) {
                say(rc == -2 ? "No packet driver at PACKETINT\n" :
                    "Not enough memory for the network buffers\n");
                return 1;
        }

        say("NFS " NFS_VERSION ": IP ");
        say_ip(*(uint32_t *)c.net.ip);
        say(", uid ");
        say_num(c.uid);
        say(" gid ");
        say_num(c.gid);
        say("\n");

        /* The SDA, where DOS tells us about the call, and the List of Lists */
        r.ax = 0x5d06;
        xint21(&r);
        sda = MK_FP(r.ds, r.si);
        r.ax = 0x5200;
        xint21(&r);
        lol = MK_FP(r.es, r.bx);

        for (i = 0; i < 26; i++) {
                sh.drive_map[i] = 0xff;
        }
        sh.psp = _psp;
        sh.mux = mux;
        sh.arena = heap_len;
        stack_top = _STACKTOP & ~1;
        sh.stack_lo = _STACKLOW;
        sh.stack_hi = stack_top;

        mount_config(&c);

        sh.new1c = get_vect(0x1c);
        sh.old2f = get_vect(0x2f);
        sh.new2f = (void (__interrupt __far *)())int_2f;
        set_vect(0x2f, sh.new2f);

        /* Free the environment, then stay with all but ITEXT and the
         * arena we do not need
         */
        r.ax = 0x4900;
        r.es = *(uint16_t __far *)MK_FP(_psp, 0x2c);
        xint21(&r);
        *(uint16_t __far *)MK_FP(_psp, 0x2c) = 0;

        paras = FP_SEG(arena) - _psp + (heap_len + 15) / 16;
        sh.resident = paras;
        say("Resident, ");
        say_num((uint32_t)paras << 4);
        say(" bytes\n");

        /* A TSR keeps its handles: let go of ours, or a file that stdout
         * went to would never be closed
         */
        for (i = 0; i < 5; i++) {
                r.ax = 0x3e00;
                r.bx = i;
                xint21(&r);
        }

        /* Mark the resident part's stack, for STATUS to see how much of
         * it is used: the install has a stack of its own
         */
        stack = MK_FP(FP_SEG((void __far *)&sh), 0);
        for (i = sh.stack_lo; i < sh.stack_hi; i += 2) {
                stack[i / 2] = STACK_FILL;
        }

        busy = 0;
        r.ax = 0x3100;
        r.dx = paras;
        xint21(&r);
        return 0;
}

static int status(uint8_t mux)
{
        struct shared __far *p = get_shared(mux);
        uint16_t __far *stack = MK_FP(FP_SEG(p), 0);
        uint16_t lo;
        int i, n = 0;

        for (lo = p->stack_lo; lo < p->stack_hi && stack[lo / 2] == STACK_FILL; lo += 2) {
        }
        say("NFS " NFS_VERSION ", ");
        say_num((uint32_t)p->resident << 4);
        say(" bytes resident, ");
        say_num(p->arena);
        say(" of them buffers; ");
        say_num(p->calls);
        say(" calls served, ");
        say_num(p->stack_hi - lo);
        say(" of ");
        say_num(p->stack_hi - p->stack_lo);
        say(" bytes of stack used\n");
        for (i = 0; i < 26; i++) {
                struct mount __far *m;

                if (p->drive_map[i] == 0xff) {
                        continue;
                }
                m = &p->mounts[p->drive_map[i]];
                say("  ");
                say_char('A' + i);
                say(": ");
                say_ip(m->ip);
                say_char(':');
                say(m->path);
                say(" (uid ");
                say_num(m->uid);
                say(" gid ");
                say_num(m->gid);
                say(")\n");
                n++;
        }
        if (n == 0) {
                say("  nothing mounted\n");
        }
        return 0;
}

/* Frees every memory block the resident copy owns */
static void free_resident(uint16_t psp)
{
        struct xregs r;
        uint16_t mcb;

        r.ax = 0x5200;
        xint21(&r);
        mcb = *(uint16_t __far *)MK_FP(r.es, r.bx - 2);
        for (;;) {
                uint8_t __far *p = MK_FP(mcb, 0);

                if (*(uint16_t __far *)(p + 1) == psp && mcb + 1 != psp) {
                        r.ax = 0x4900;
                        r.es = mcb + 1;
                        xint21(&r);
                }
                if (p[0] != 'M') {
                        break;
                }
                mcb += *(uint16_t __far *)(p + 3) + 1;
        }
        r.ax = 0x4900;
        r.es = psp;
        xint21(&r);
}

static int uninstall(uint8_t mux)
{
        struct shared __far *p = get_shared(mux);

        if (get_vect(0x2f) != p->new2f || get_vect(0x1c) != p->new1c) {
                say("Cannot uninstall: another program hooked INT 2Fh or 1Ch after NFS\n");
                return 1;
        }
        call_resident(mux, API_SHUTDOWN, 0, NULL, NULL);
        set_vect(0x2f, p->old2f);
        free_resident(p->psp);
        say("NFS uninstalled\n");
        return 0;
}

static int need_resident(uint8_t *mux)
{
        uint8_t free_id;

        *mux = find_resident(&free_id);
        if (*mux == 0) {
                say("NFS is not installed, run NFS INSTALL first\n");
                return 1;
        }
        return 0;
}

static int mount(const char __far *args)
{
        struct mount_req req;
        uint32_t n;
        uint8_t mux;
        int rc;

        zero(&req, sizeof(req));
        rc = parse_drive(args);
        args = skip_space(args + (args[1] == ':' ? 2 : 1));
        if (rc < 0 || parse_target(args, &req)) {
                usage();
                return 1;
        }
        req.drive = (uint8_t)rc;
        while (*args && *args != ' ' && *args != '\t') {
                args++;
        }
        /* /UID:n and /GID:n */
        for (args = skip_space(args); *args; args = skip_space(args)) {
                char c = upper(args[1]);

                if (args[0] != '/' || (c != 'U' && c != 'G') || upper(args[2]) != 'I' ||
                    upper(args[3]) != 'D' || args[4] != ':' ||
                    (args = parse_num(args + 5, &n)) == NULL) {
                        usage();
                        return 1;
                }
                if (c == 'U') {
                        req.uid = n;
                } else {
                        req.gid = n;
                }
        }
        if (need_resident(&mux)) {
                return 1;
        }
        rc = call_resident(mux, API_MOUNT, 0, &req, NULL);
        say_mount(rc, &req);
        return rc != 0;
}

int __far nfs_main(void)
{
        struct xregs r;
        char __far *tail = MK_FP(_psp, 0x81);
        const char __far *a;
        uint8_t mux;
        int i, rc;

        /* DOS gave us all the memory it had: keep the image, up to the end
         * of the install code's stack, and give the rest back
         */
        r.ax = 0x4a00;
        r.es = _psp;
        r.bx = FP_SEG(image_end) - _psp + 1;
        xint21(&r);
        if (r.cflag) {
                say("Not enough memory\n");
                return 1;
        }

        tail[*(uint8_t __far *)MK_FP(_psp, 0x80)] = 0;
        a = skip_space(tail);
        if (is_word(a, "INSTALL")) {
                return install();
        }
        if (is_word(a, "MOUNT")) {
                return mount(skip_space(a + 5));
        }
        if (is_word(a, "UMOUNT")) {
                a = skip_space(a + 6);
                if (is_word(a, "/ALL")) {
                        i = 0xff;
                } else if ((i = parse_drive(a)) < 0) {
                        usage();
                        return 1;
                }
                if (need_resident(&mux)) {
                        return 1;
                }
                rc = call_resident(mux, API_UMOUNT, i, NULL, NULL);
                if (rc) {
                        say("Nothing mounted there\n");
                }
                return rc != 0;
        }
        if (is_word(a, "STATUS")) {
                return need_resident(&mux) ? 1 : status(mux);
        }
        if (is_word(a, "UNINSTALL")) {
                return need_resident(&mux) ? 1 : uninstall(mux);
        }
        usage();
        return 1;
}
