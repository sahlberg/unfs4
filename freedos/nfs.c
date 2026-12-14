/* -*-  mode:c; tab-width:8; c-basic-offset:8; indent-tabs-mode:nil;  -*- */
/*
 * Copyright (c) 2026, Ronnie Sahlberg <ronniesahlberg@gmail.com>
 *
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * NFS.EXE: an NFSv4.0 client for DOS, a network redirector on unfs4 and
 * mTCP, as XFS and NetMount are on their own stacks.
 *
 * This is the part that stays resident: the INT 2Fh handler, the
 * redirector calls it serves, and the calls the other copies of NFS.EXE
 * make on our multiplex id. The commands are init.c's, which INSTALL
 * leaves behind.
 *
 * The redirector serves DOS from inside INT 21h, so nothing it does then
 * may call INT 21h, and it allocates nothing from DOS: what mTCP and
 * unfs4 allocate comes from the arena, sized at INSTALL for its drives.
 */
#include <dos.h>
#include <i86.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "unfs4.h"
#include "nfs.h"
#include "dosstruc.h"

/* NFSv4 status codes we tell apart, RFC 7530 */
#define NFS4ERR_PERM            1
#define NFS4ERR_NOENT           2
#define NFS4ERR_ACCESS          13
#define NFS4ERR_EXIST           17
#define NFS4ERR_NOTDIR          20
#define NFS4ERR_ISDIR           21
#define NFS4ERR_FBIG            27
#define NFS4ERR_NOSPC           28
#define NFS4ERR_ROFS            30
#define NFS4ERR_NAMETOOLONG     63
#define NFS4ERR_NOTEMPTY        66
#define NFS4ERR_DQUOT           69
#define NFS4ERR_STALE           70

#define NFS_MAX_FILES   20      /* files open on our drives */
#define NFS_MAX_SEARCH  8       /* FINDFIRSTs in progress, 3 bits of the id */
#define NFS_PATH        260     /* a path on the export */
#define NFS_IOSIZE      8192    /* largest READ or WRITE */
#define NFS_CACHE_TICKS 182     /* a resolved directory is good for 10s */

struct shared sh;

struct ofile {
        uint8_t used;
        uint8_t mount;
        uint8_t fh[4 + UNFS4_MAX_FH];
};

/* A search keeps where it is; it reads on in scan */
struct search {
        uint8_t used;
        uint8_t mount;
        uint8_t dots;           /* "." and ".." still to return */
        uint16_t gen;
        uint16_t pos;
        uint32_t last;          /* for LRU */
        uint32_t dirtime;
        uint8_t fh[4 + UNFS4_MAX_FH];
        uint8_t cookie[16];     /* after the last entry returned */
};

static struct ofile files[NFS_MAX_FILES];
static struct search searches[NFS_MAX_SEARCH];
static uint16_t search_gen;
static uint32_t search_clock;

/* The directory we read: a lookup's, or a search's */
static struct unfs4_dir scan;
static uint8_t scan_owner;      /* that search + 1, or 0 */

/* The last directory we resolved */
static struct {
        uint8_t valid;
        uint8_t mount;
        uint16_t len;
        uint32_t ticks;
        char dos[128];
        char nfs[NFS_PATH];
} dcache;

struct sda __far *sda;
uint8_t __far *lol;             /* DOS's List of Lists */

/* The request we are serving */
static union INTPACK g_r;       /* the caller's registers */
static uint16_t g_word;         /* the word on the caller's stack */
static uint8_t g_fn;            /* AL */
static uint8_t g_drive;
static uint8_t g_api;           /* a call on our multiplex id */
static struct mount *g_m;
static struct unfs4_context *g_u;
uint8_t busy = 1;               /* until INSTALL is done */

/* Ours is the program's stack, which INSTALL leaves us */
uint16_t stack_top;
static uint16_t old_ss, old_sp;

static char dpath[128];         /* the DOS path after "N:" */
static char dpath2[128];
static char npath[NFS_PATH];    /* and on the export */
static char npath2[NFS_PATH];

/* How we tell which drive a redirector call is for */
#define BY_NONE 0
#define BY_FN1  1
#define BY_SFT  2
#define BY_SDB  3
#define BY_CDS  4
static const uint8_t by[0x2f] = {
        BY_NONE, BY_FN1, BY_NONE, BY_FN1,       /* 00 RMDIR    MKDIR */
        BY_NONE, BY_FN1, BY_SFT,  BY_SFT,       /* 05 CHDIR CLOSE COMMIT */
        BY_SFT,  BY_SFT, BY_SFT,  BY_SFT,       /* 08 READ WRITE LOCK UNLOCK */
        BY_CDS,  BY_NONE, BY_FN1, BY_FN1,       /* 0C SPACE  SETATTR GETATTR */
        BY_NONE, BY_FN1, BY_NONE, BY_FN1,       /* 11 RENAME   13 DELETE */
        BY_NONE, BY_NONE, BY_FN1, BY_FN1,       /* 16 OPEN CREATE */
        BY_NONE, BY_NONE, BY_NONE, BY_FN1,      /* 1B FINDFIRST */
        BY_SDB,  BY_NONE, BY_NONE, BY_NONE,     /* 1C FINDNEXT */
        BY_NONE, BY_SFT,  BY_NONE, BY_NONE,     /* 21 SEEK FROM END */
        BY_NONE, BY_NONE, BY_NONE, BY_NONE,
        BY_NONE, BY_NONE, BY_NONE, BY_NONE,
        BY_NONE, BY_NONE, BY_FN1,               /* 2E EXTENDED OPEN */
};

/*
 * Helpers
 */
static uint32_t ticks(void)
{
        return *(volatile uint32_t __far *)MK_FP(0x40, 0x6c);
}

static char upper(char c)
{
        return (c >= 'a' && c <= 'z') ? c - 32 : c;
}

static char lower(char c)
{
        return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

/* A far pointer to p + n that does not wrap within the next 64k */
static uint8_t __far *huge_add(void __far *p, uint32_t n)
{
        uint32_t lin = ((uint32_t)FP_SEG(p) << 4) + FP_OFF(p) + n;

        return MK_FP((unsigned)(lin >> 4), (unsigned)(lin & 15));
}

static int has_wild(const char *s)
{
        return strchr(s, '?') != NULL || strchr(s, '*') != NULL;
}

/* The DOS error for the last failed call. notfound for NOENT. */
static int nfs_err(int notfound)
{
        switch (g_u->status) {
        case NFS4ERR_NOENT:
        case NFS4ERR_STALE:
                return notfound;
        case NFS4ERR_EXIST:
                return DE_EXISTS;
        case NFS4ERR_NOTDIR:
        case NFS4ERR_NAMETOOLONG:
                return DE_NOPATH;
        case NFS4ERR_NOSPC:
        case NFS4ERR_DQUOT:
        case NFS4ERR_FBIG:
                return DE_DISKFULL;
        case NFS4ERR_ROFS:
                return DE_WRITEPROT;
        case UNFS4_ERR_CONN:
                return DE_NETERR;
        }
        return DE_ACCESS;
}

/* Calls an unfs4 function that returns 0 or -1, and once more if the
 * connection was lost: unfs4 connects again first (UNFS4_FEATURE_RECONNECT)
 */
#define NFS(call) (((call) == 0 || (g_u->status == UNFS4_ERR_CONN && (call) == 0)) ? 0 : -1)

/*
 * DOS names. A server name that is a valid 8.3 name is shown in upper case.
 * Any other gets a made up one: up to 4 characters of it, ~ and 3 hex
 * digits of a hash of the whole name, and up to 3 of its extension, so
 * that we find it again from the DOS name alone.
 */
static int dos_char(char c)
{
        if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || (uint8_t)c >= 128) {
                return 1;
        }
        return c && strchr("!#$%&'()-@^_`{}~", c) != NULL;
}

static int dos_name(const char *name, char *fcb)
{
        const char *dot = strrchr(name, '.');
        int blen, elen, i, n;
        uint16_t h;

        if (dot == name) {
                dot = NULL;
        }
        blen = dot ? dot - name : strlen(name);
        elen = dot ? strlen(dot + 1) : 0;
        memset(fcb, ' ', 11);
        if (blen && blen <= 8 && elen <= 3 && !(dot && !elen)) {
                for (i = 0; i < blen && dos_char(upper(name[i])); i++) {
                        fcb[i] = upper(name[i]);
                }
                for (n = 0; n < elen && dos_char(upper(dot[1 + n])); n++) {
                        fcb[8 + n] = upper(dot[1 + n]);
                }
                if (i == blen && n == elen) {
                        return 1;
                }
                memset(fcb, ' ', 11);
        }
        for (i = 0, n = 0; i < blen && n < 4; i++) {
                char c = upper(name[i]);

                if (c != '.' && c != ' ') {
                        fcb[n++] = dos_char(c) ? c : '_';
                }
        }
        if (n == 0) {
                fcb[n++] = '_';
        }
        for (h = 2166, i = 0; name[i]; i++) {
                h = (h ^ (uint8_t)name[i]) * 403;
        }
        fcb[n++] = '~';
        fcb[n++] = "0123456789ABCDEF"[(h >> 8) & 15];
        fcb[n++] = "0123456789ABCDEF"[(h >> 4) & 15];
        fcb[n++] = "0123456789ABCDEF"[h & 15];
        for (i = 0, n = 8; i < elen && n < 11; i++) {
                char c = upper(dot[1 + i]);

                if (c != ' ') {
                        fcb[n++] = dos_char(c) ? c : '_';
                }
        }
        return 0;
}

/* A DOS name or pattern, "FILE.TXT" or "*.T?T", in FCB form */
static void make_fcb(const char *s, char *fcb)
{
        int i = 0;

        memset(fcb, ' ', 11);
        if (s[0] == '.') {
                fcb[0] = '.';
                if (s[1] == '.') {
                        fcb[1] = '.';
                }
                return;
        }
        for (; *s && *s != '.'; s++) {
                if (*s == '*') {
                        while (i < 8) {
                                fcb[i++] = '?';
                        }
                } else if (i < 8) {
                        fcb[i++] = upper(*s);
                }
        }
        if (*s == '.') {
                for (s++, i = 8; *s; s++) {
                        if (*s == '*') {
                                while (i < 11) {
                                        fcb[i++] = '?';
                                }
                        } else if (i < 11) {
                                fcb[i++] = upper(*s);
                        }
                }
        }
}

static int fcb_match(const char __far *tmpl, const char *fcb)
{
        int i;

        for (i = 0; i < 11; i++) {
                if (tmpl[i] != '?' && tmpl[i] != fcb[i]) {
                        return 0;
                }
        }
        return 1;
}

static uint8_t dos_attr(const struct unfs4_attr *a, const char *name)
{
        uint8_t attr = (a->type == NF4DIR) ? A_DIR : A_ARCH;

        if (name[0] == '.') {
                attr |= A_HIDDEN;
        }
        return attr;
}

/* Hidden, system and directory entries only if asked for */
static int attr_ok(uint8_t attr, uint8_t want)
{
        return !(attr & (A_HIDDEN | A_SYSTEM | A_DIR) & ~want);
}

/* Seconds since 1970, UTC, as DOS time in the low word, date in the high */
static const uint8_t month_days[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
};

static uint32_t dos_time(int64_t t)
{
        uint32_t s;
        uint16_t days, half, n, leap;
        uint8_t y, m;

        /* From 1980, as DOS, to the end of 32 bits, early in 2106 */
        if (t < 315532800L) {
                t = 315532800L;
        } else if (t > 0xffffffffLL) {
                t = 0xffffffffLL;
        }
        s = (uint32_t)t - 315532800UL;
        days = (uint16_t)(s / 86400);
        half = (uint16_t)(s % 86400 / 2);
        /* Every fourth year is a leap year here, but 2100 */
        for (y = 0;; y++) {
                leap = !(y & 3) && y != 120;
                n = 365 + leap;
                if (days < n)
                        break;
                days -= n;
        }
        for (m = 0;; m++) {
                n = month_days[m] + (m == 1 && leap);
                if (days < n)
                        break;
                days -= n;
        }
        return (uint32_t)((y << 9) | ((m + 1) << 5) | (days + 1)) << 16 |
                (half / 1800) << 11 | (half / 30 % 60) << 5 | half % 30;
}

static uint32_t dos_size(uint64_t size)
{
        return size > 0xffffffffUL ? 0xffffffffUL : (uint32_t)size;
}

/* Starts reading the directory path in scan */
static int dir_start(const char *path)
{
        scan_owner = 0;
        memset(scan.cookie, 0, sizeof(scan.cookie));
        scan.have = 0;
        scan.eof = 0;
        return NFS(unfs4_open_fh(g_u, path, 0, scan.fh));
}

/*
 * Resolving DOS paths to paths on the export
 */

/* Looks up the DOS name comp in the directory dir, a path on the export ("" for
 * its root), and appends "/" and the server's name for it. Returns 0 with
 * its attributes in st, or a DOS error. With create, a name that is not
 * there is appended in lower case, for the caller to create, and
 * DE_NOFILE returned.
 */
static int find_name(char *dir, const char *comp, struct unfs4_attr *st, int create)
{
        int len = strlen(dir), n = strlen(comp);
        char fcb[11], efcb[11];
        struct unfs4_dirent *e;

        if (len + 1 + n + 1 > NFS_PATH) {
                return DE_NOPATH;
        }
        make_fcb(comp, fcb);
        dir[len] = '/';
        for (n = 0; comp[n]; n++) {
                dir[len + 1 + n] = lower(comp[n]);
        }
        dir[len + 1 + n] = 0;

        /* Most names on a share for DOS are lower case 8.3: one LOOKUP */
        if (NFS(unfs4_stat(g_u, dir, st)) == 0) {
                return 0;
        }
        if (g_u->status != NFS4ERR_NOENT) {
                dir[len] = 0;
                return nfs_err(DE_NOFILE);
        }

        /* Otherwise the name is in another case, or made up: look for it */
        dir[len] = 0;
        if (dir_start(dir)) {
                return nfs_err(DE_NOPATH);
        }
        while ((e = unfs4_readdir(g_u, &scan)) != NULL) {
                dos_name(e->name, efcb);
                if (memcmp(fcb, efcb, 11) == 0) {
                        if (len + 1 + strlen(e->name) + 1 > NFS_PATH) {
                                return DE_NOPATH;
                        }
                        dir[len] = '/';
                        strcpy(dir + len + 1, e->name);
                        *st = e->attr;
                        return 0;
                }
        }
        if (g_u->status) {
                return nfs_err(DE_NOFILE);
        }
        if (create) {
                dir[len] = '/';
                for (n = 0; comp[n]; n++) {
                        dir[len + 1 + n] = lower(comp[n]);
                }
                dir[len + 1 + n] = 0;
        }
        return DE_NOFILE;
}

/* Resolves the DOS path dos, "\DIR\FILE.TXT", to out. Returns 0 with the
 * attributes in st, or a DOS error. With create see find_name().
 */
static int resolve_path(const char *dos, char *out, struct unfs4_attr *st, int create)
{
        const char *last = strrchr(dos, '\\'), *p, *e;
        struct unfs4_attr a;
        char comp[13];
        int rc, dirlen;

        out[0] = 0;
        if (last == NULL) {
                return DE_NOPATH;
        }
        dirlen = last - dos;
        if (dirlen) {
                if (dcache.valid && dcache.mount == sh.drive_map[g_drive] &&
                    dcache.len == dirlen && !memcmp(dcache.dos, dos, dirlen) &&
                    ticks() - dcache.ticks < NFS_CACHE_TICKS) {
                        strcpy(out, dcache.nfs);
                } else {
                        for (p = dos; p < last; p = e) {
                                for (e = ++p; e < last && *e != '\\'; e++) {
                                }
                                if (e - p > 12 || e == p) {
                                        return DE_NOPATH;
                                }
                                memcpy(comp, p, e - p);
                                comp[e - p] = 0;
                                rc = find_name(out, comp, &a, 0);
                                if (rc) {
                                        return rc == DE_NOFILE ? DE_NOPATH : rc;
                                }
                                if (a.type != NF4DIR) {
                                        return DE_NOPATH;
                                }
                        }
                        if (dirlen < sizeof(dcache.dos)) {
                                memcpy(dcache.dos, dos, dirlen);
                                dcache.len = dirlen;
                                strcpy(dcache.nfs, out);
                                dcache.mount = sh.drive_map[g_drive];
                                dcache.ticks = ticks();
                                dcache.valid = 1;
                        }
                }
        }
        if (!last[1]) {
                return NFS(unfs4_stat(g_u, out, st)) ? nfs_err(DE_NOPATH) : 0;
        }
        if (strlen(last + 1) > 12) {
                return DE_NOFILE;
        }
        return find_name(out, last + 1, st, create);
}

/* fn1 or fn2 without the "N:" */
static int get_path(const char __far *fn, char *dos)
{
        if (fn[1] != ':' || strlen(fn) >= 128) {
                return DE_NOPATH;
        }
        strcpy(dos, fn + 2);
        return 0;
}

/* The DOS name of the last component of a path, in FCB form */
static void last_fcb(const char *dos, char *fcb)
{
        const char *last = strrchr(dos, '\\');

        make_fcb(last ? last + 1 : dos, fcb);
}

/*
 * The redirector functions. Each returns 0 or a DOS error, and sets the
 * caller's registers in g_r.
 */
static int op_rmdir(void)
{
        struct unfs4_attr st;
        int rc;

        if (sda->cds && !strcmp(sda->fn1, sda->cds->path)) {
                return DE_CURDIR;
        }
        if ((rc = get_path(sda->fn1, dpath)) || (rc = resolve_path(dpath, npath, &st, 0))) {
                return rc == DE_NOFILE ? DE_NOPATH : rc;
        }
        if (st.type != NF4DIR) {
                return DE_NOPATH;
        }
        dcache.valid = 0;
        return NFS(unfs4_remove(g_u, npath)) ? nfs_err(DE_NOPATH) : 0;
}

static int op_mkdir(void)
{
        struct unfs4_attr st;
        int rc;

        if ((rc = get_path(sda->fn1, dpath))) {
                return rc;
        }
        rc = resolve_path(dpath, npath, &st, 1);
        if (rc == 0) {
                return DE_ACCESS;
        }
        if (rc != DE_NOFILE) {
                return rc;
        }
        return NFS(unfs4_mkdir(g_u, npath)) ? nfs_err(DE_NOPATH) : 0;
}

static int op_chdir(void)
{
        struct unfs4_attr st;
        int rc;

        if ((rc = get_path(sda->fn1, dpath)) || (rc = resolve_path(dpath, npath, &st, 0))) {
                return DE_NOPATH;
        }
        return st.type == NF4DIR ? 0 : DE_NOPATH;
}

static struct ofile *sft_file(struct sft __far *sft)
{
        if (sft->start >= NFS_MAX_FILES || !files[sft->start].used) {
                return NULL;
        }
        return &files[sft->start];
}

static int op_close(void)
{
        struct sft __far *sft = MK_FP(g_r.w.es, g_r.w.di);
        struct ofile *f = sft_file(sft);

        if (sft->handles) {
                sft->handles--;
        }
        if (sft->handles == 0 && f) {
                f->used = 0;
        }
        return 0;
}

static int op_read(void)
{
        struct sft __far *sft = MK_FP(g_r.w.es, g_r.w.di);
        struct ofile *f = sft_file(sft);
        uint16_t want = g_r.w.cx, done = 0;
        int32_t n;
        int chunk;

        if (f == NULL) {
                return DE_BADHANDLE;
        }
        if ((sft->mode & 3) == 1) {
                return DE_ACCESS;
        }
        while (done < want) {
                chunk = (want - done > NFS_IOSIZE) ? NFS_IOSIZE : want - done;
                n = unfs4_pread(g_u, f->fh, huge_add(sda->dta, done), chunk, sft->pos);
                if (n < 0 && g_u->status == UNFS4_ERR_CONN) {
                        n = unfs4_pread(g_u, f->fh, huge_add(sda->dta, done), chunk, sft->pos);
                }
                if (n < 0) {
                        return nfs_err(DE_ACCESS);
                }
                done += n;
                sft->pos += n;
                if (n < chunk) {
                        break;
                }
        }
        g_r.w.cx = done;
        return 0;
}

static int op_write(void)
{
        struct sft __far *sft = MK_FP(g_r.w.es, g_r.w.di);
        struct ofile *f = sft_file(sft);
        uint16_t want = g_r.w.cx, done = 0;
        int32_t n;
        int chunk;

        if (f == NULL) {
                return DE_BADHANDLE;
        }
        if ((sft->mode & 3) == 0) {
                return DE_ACCESS;
        }
        /* Writing nothing sets the size to where we are */
        if (want == 0) {
                if (NFS(unfs4_truncate(g_u, f->fh, sft->pos))) {
                        return nfs_err(DE_ACCESS);
                }
                sft->size = sft->pos;
                return 0;
        }
        while (done < want) {
                chunk = (want - done > NFS_IOSIZE) ? NFS_IOSIZE : want - done;
                n = unfs4_pwrite(g_u, f->fh, huge_add(sda->dta, done), chunk, sft->pos);
                if (n < 0 && g_u->status == UNFS4_ERR_CONN) {
                        n = unfs4_pwrite(g_u, f->fh, huge_add(sda->dta, done), chunk, sft->pos);
                }
                if (n <= 0) {
                        if (done) {
                                break;
                        }
                        return n < 0 ? nfs_err(DE_ACCESS) : DE_DISKFULL;
                }
                done += n;
                sft->pos += n;
                if (sft->pos > sft->size) {
                        sft->size = sft->pos;
                }
        }
        sft->dev_info &= ~0x40;
        g_r.w.cx = done;
        return 0;
}

static int op_space(void)
{
        /* 64 sectors of 512 bytes a cluster: 2 GB, all of it free */
        g_r.w.ax = 64;
        g_r.w.bx = 0xffff;
        g_r.w.cx = 512;
        g_r.w.dx = 0xffff;
        return 0;
}

static int op_setattr(void)
{
        struct unfs4_attr st;
        int rc;

        if ((rc = get_path(sda->fn1, dpath)) || (rc = resolve_path(dpath, npath, &st, 0))) {
                return rc;
        }
        return 0;
}

static int op_getattr(void)
{
        struct unfs4_attr st;
        uint32_t dt, size;
        int rc;

        if ((rc = get_path(sda->fn1, dpath)) || (rc = resolve_path(dpath, npath, &st, 0))) {
                return rc;
        }
        dt = dos_time(st.mtime);
        size = (st.type == NF4DIR) ? 0 : dos_size(st.size);
        g_r.w.ax = dos_attr(&st, strrchr(npath, '/') ? strrchr(npath, '/') + 1 : npath);
        g_r.w.cx = (uint16_t)dt;
        g_r.w.dx = (uint16_t)(dt >> 16);
        g_r.w.bx = (uint16_t)(size >> 16);
        g_r.w.di = (uint16_t)size;
        return 0;
}

static int op_rename(void)
{
        struct unfs4_attr st;
        int rc;

        if (sda->fn1[0] != sda->fn2[0]) {
                return DE_ACCESS;
        }
        if ((rc = get_path(sda->fn1, dpath)) || (rc = get_path(sda->fn2, dpath2))) {
                return rc;
        }
        if (has_wild(dpath) || has_wild(dpath2)) {
                return DE_NOFILE;
        }
        if ((rc = resolve_path(dpath, npath, &st, 0))) {
                return rc;
        }
        rc = resolve_path(dpath2, npath2, &st, 1);
        if (rc == 0 && strcmp(npath, npath2)) {
                return DE_ACCESS;
        }
        if (rc && rc != DE_NOFILE) {
                return rc;
        }
        dcache.valid = 0;
        return NFS(unfs4_rename(g_u, npath, npath2)) ? nfs_err(DE_NOFILE) : 0;
}

static int op_delete(void)
{
        struct unfs4_attr st;
        struct unfs4_dirent *e;
        char tmpl[11], fcb[11], *last;
        int rc, len, n = 0;

        if ((rc = get_path(sda->fn1, dpath))) {
                return rc;
        }
        if (!has_wild(dpath)) {
                if ((rc = resolve_path(dpath, npath, &st, 0))) {
                        return rc;
                }
                if (st.type == NF4DIR) {
                        return DE_ACCESS;
                }
                return NFS(unfs4_remove(g_u, npath)) ? nfs_err(DE_NOFILE) : 0;
        }

        /* DEL *.TXT: every file in the directory that matches */
        last = strrchr(dpath, '\\');
        if (has_wild(dpath) && has_wild(last)) {
                make_fcb(last + 1, tmpl);
                last[1] = 0;
        } else {
                return DE_NOPATH;
        }
        if ((rc = resolve_path(dpath, npath, &st, 0))) {
                return rc == DE_NOFILE ? DE_NOPATH : rc;
        }
        if (dir_start(npath)) {
                return nfs_err(DE_NOPATH);
        }
        len = strlen(npath);
        while ((e = unfs4_readdir(g_u, &scan)) != NULL) {
                dos_name(e->name, fcb);
                if (e->attr.type == NF4DIR || !fcb_match(tmpl, fcb) ||
                    len + 1 + strlen(e->name) + 1 > NFS_PATH) {
                        continue;
                }
                npath[len] = '/';
                strcpy(npath + len + 1, e->name);
                if (NFS(unfs4_remove(g_u, npath))) {
                        return nfs_err(DE_ACCESS);
                }
                npath[len] = 0;
                n++;
        }
        return n ? 0 : DE_NOFILE;
}

/* Fills in the SFT for the file we opened in files[i] */
static void open_sft(struct sft __far *sft, int i, struct unfs4_attr *st, uint8_t mode)
{
        files[i].used = 1;
        files[i].mount = sh.drive_map[g_drive];

        sft->attr = dos_attr(st, strrchr(npath, '/') + 1);
        sft->mode = (sft->mode & 0xff00) | mode;
        sft->dev_info = 0x8040 | g_drive;
        sft->dev = NULL;
        sft->start = i;
        sft->datetime = dos_time(st->mtime);
        sft->size = dos_size(st->size);
        sft->pos = 0;
        sft->rel_cluster = 0xffff;
        sft->abs_cluster = 0xffff;
        sft->dir_sector = 0;
        sft->dir_entry = 0xff;
        last_fcb(dpath, sft->name);
}

/* OPEN, CREATE and the extended open of DOS 4 */
static int op_open(void)
{
        struct sft __far *sft = MK_FP(g_r.w.es, g_r.w.di);
        struct unfs4_attr st;
        int rc, exists, action, result = 1, i;
        uint8_t mode, *fh;

        for (i = 0; i < NFS_MAX_FILES && files[i].used; i++) {
        }
        if (i == NFS_MAX_FILES) {
                return DE_TOOMANY;
        }
        fh = files[i].fh;
        if ((rc = get_path(sda->fn1, dpath))) {
                return rc;
        }
        if (has_wild(dpath)) {
                return DE_NOPATH;
        }
        rc = resolve_path(dpath, npath, &st, 1);
        if (rc && rc != DE_NOFILE) {
                return rc;
        }
        exists = (rc == 0);
        if (exists && st.type == NF4DIR) {
                return DE_ACCESS;
        }

        switch (g_fn) {
        case 0x16:      /* open */
                if (!exists) {
                        return DE_NOFILE;
                }
                action = 1;
                mode = (uint8_t)g_word;
                break;
        case 0x17:      /* create, or truncate */
                action = exists ? 2 : 0x10;
                mode = 2;
                break;
        default:        /* extended: what to do if it exists, and if not */
                action = exists ? (sda->ext_action & 0x0f) : (sda->ext_action & 0xf0);
                if (action == 0) {
                        return exists ? DE_EXISTS : DE_NOFILE;
                }
                mode = sda->ext_mode & 0x7f;
                break;
        }

        if (action == 0x10) {
                if (NFS(unfs4_open_fh(g_u, npath, O_CREAT | O_EXCL, fh))) {
                        return nfs_err(DE_NOPATH);
                }
                memset(&st, 0, sizeof(st));
                st.type = NF4REG;
                st.mtime = 0;
                result = 2;
        } else {
                if (NFS(unfs4_open_fh(g_u, npath, 0, fh))) {
                        return nfs_err(DE_NOFILE);
                }
                if (action == 2) {
                        if (NFS(unfs4_truncate(g_u, fh, 0))) {
                                return nfs_err(DE_ACCESS);
                        }
                        st.size = 0;
                        result = 3;
                }
        }
        open_sft(sft, i, &st, mode);
        if (g_fn == 0x2e) {
                g_r.w.cx = result;
        }
        return 0;
}

/* The directory entry FINDFIRST and FINDNEXT return, and where it goes */
static void found(struct sdb __far *d, const char *fcb, uint8_t attr,
                  uint32_t dt, uint32_t size)
{
        struct dirent __far *f = &sda->found;

        memcpy(f->name, fcb, 11);
        f->attr = attr;
        memset(f->res, 0, sizeof(f->res));
        f->time = (uint16_t)dt;
        f->date = (uint16_t)(dt >> 16);
        f->cluster = 0;
        f->size = size;
        /* the entry follows the 21 bytes of search state in the DTA */
        memcpy(d + 1, f, sizeof(*f));
}

/* Returns the next entry of a search that matches, or DE_NOMORE */
static int next_match(struct search *s, struct sdb __far *d)
{
        struct unfs4_dirent *e;
        char fcb[11];
        uint8_t attr;

        /* Read on from the last entry we returned, if scan has moved on */
        if (scan_owner != s - searches + 1) {
                memcpy(scan.fh, s->fh, sizeof(scan.fh));
                memcpy(scan.cookie, s->cookie, sizeof(scan.cookie));
                scan.have = 0;
                scan.eof = 0;
                scan_owner = s - searches + 1;
        }
        s->last = ++search_clock;
        while (s->dots) {
                memset(fcb, ' ', 11);
                fcb[0] = '.';
                if (s->dots-- == 1) {
                        fcb[1] = '.';
                }
                if (fcb_match(d->tmpl, fcb) && attr_ok(A_DIR, d->attr)) {
                        found(d, fcb, A_DIR, s->dirtime, 0);
                        d->pos = ++s->pos;
                        return 0;
                }
        }
        while ((e = unfs4_readdir(g_u, &scan)) != NULL) {
                dos_name(e->name, fcb);
                attr = dos_attr(&e->attr, e->name);
                if (fcb_match(d->tmpl, fcb) && attr_ok(attr, d->attr)) {
                        memcpy(s->cookie, scan.cookie, sizeof(s->cookie));
                        found(d, fcb, attr, dos_time(e->attr.mtime),
                              attr & A_DIR ? 0 : dos_size(e->attr.size));
                        d->pos = ++s->pos;
                        return 0;
                }
        }
        s->used = 0;
        scan_owner = 0;
        return (g_u->status == UNFS4_ERR_CONN) ? DE_NETERR : DE_NOMORE;
}

static int op_findfirst(void)
{
        struct sdb __far *d = sda->dta;
        struct unfs4_attr st;
        struct search *s;
        char *last;
        int i, rc;

        if ((rc = get_path(sda->fn1, dpath))) {
                return rc;
        }
        /* Only volume labels: we have none */
        if (sda->srch_attr == A_LABEL) {
                return DE_NOMORE;
        }
        last = strrchr(dpath, '\\');
        if (last == NULL) {
                return DE_NOPATH;
        }
        d->drive = g_drive | 0x80;
        make_fcb(last + 1, d->tmpl);
        d->attr = sda->srch_attr;
        d->pos = 0;
        d->id = 0xffff;

        /* One name: look it up */
        if (!has_wild(last + 1)) {
                if (last[1] == 0) {
                        return DE_NOFILE;
                }
                if ((rc = resolve_path(dpath, npath, &st, 0))) {
                        return rc;
                }
                if (!attr_ok(dos_attr(&st, last + 1), d->attr)) {
                        return DE_NOFILE;
                }
                found(d, d->tmpl, dos_attr(&st, strrchr(npath, '/') + 1),
                      dos_time(st.mtime), st.type == NF4DIR ? 0 : dos_size(st.size));
                return 0;
        }

        /* Search the directory, in the free slot or the oldest */
        last[1] = 0;
        if ((rc = resolve_path(dpath, npath, &st, 0))) {
                return rc == DE_NOFILE ? DE_NOPATH : rc;
        }
        for (i = 0, s = &searches[0]; i < NFS_MAX_SEARCH; i++) {
                if (!searches[i].used) {
                        s = &searches[i];
                        break;
                }
                if (searches[i].last < s->last) {
                        s = &searches[i];
                }
        }
        if (dir_start(npath)) {
                return nfs_err(DE_NOPATH);
        }
        memcpy(s->fh, scan.fh, sizeof(s->fh));
        memset(s->cookie, 0, sizeof(s->cookie));
        s->used = 1;
        s->mount = sh.drive_map[g_drive];
        s->dots = npath[0] ? 2 : 0;
        s->dirtime = dos_time(st.mtime);
        s->gen = ++search_gen & 0x1fff;
        s->pos = 0;
        d->id = (s->gen << 3) | (s - searches);
        return next_match(s, d);
}

static int op_findnext(void)
{
        struct sdb __far *d = MK_FP(g_r.w.es, g_r.w.di);
        struct search *s = &searches[d->id & 7];

        if (d->id == 0xffff || !s->used || s->gen != (d->id >> 3) ||
            s->pos != d->pos || s->mount != sh.drive_map[g_drive]) {
                return DE_NOMORE;
        }
        return next_match(s, d);
}

static int op_seek_end(void)
{
        struct sft __far *sft = MK_FP(g_r.w.es, g_r.w.di);
        struct ofile *f = sft_file(sft);
        int32_t off = ((int32_t)g_r.w.cx << 16) | g_r.w.dx;
        int64_t size;

        if (f == NULL) {
                return DE_BADHANDLE;
        }
        size = unfs4_size(g_u, f->fh);
        if (size < 0 && g_u->status == UNFS4_ERR_CONN) {
                size = unfs4_size(g_u, f->fh);
        }
        if (size < 0) {
                return nfs_err(DE_ACCESS);
        }
        sft->size = dos_size(size);
        size += off;
        if (size < 0) {
                size = 0;
        }
        sft->pos = dos_size(size);
        g_r.w.ax = (uint16_t)sft->pos;
        g_r.w.dx = (uint16_t)(sft->pos >> 16);
        return 0;
}

static int redirect(void)
{
        g_m = &sh.mounts[sh.drive_map[g_drive]];
        g_u = g_m->u;
        g_r.w.ax = 0;
        sh.calls++;

        switch (g_fn) {
        case 0x01: return op_rmdir();
        case 0x03: return op_mkdir();
        case 0x05: return op_chdir();
        case 0x06: return op_close();
        case 0x07: return 0;            /* commit: our writes are FILE_SYNC */
        case 0x08: return op_read();
        case 0x09: return op_write();
        case 0x0a: return 0;            /* lock, unlock: no locking */
        case 0x0b: return 0;
        case 0x0c: return op_space();
        case 0x0e: return op_setattr();
        case 0x0f: return op_getattr();
        case 0x11: return op_rename();
        case 0x13: return op_delete();
        case 0x16:
        case 0x17:
        case 0x2e: return op_open();
        case 0x1b: return op_findfirst();
        case 0x1c: return op_findnext();
        case 0x21: return op_seek_end();
        }
        return DE_INVFUNC;
}

/*
 * Mounting, for INSTALL and the MOUNT call
 */
static struct cds __far *get_cds(int drive)
{
        if (drive >= lol[0x21] || *(uint32_t __far *)(lol + 0x16) == 0xffffffffUL) {
                return NULL;
        }
        return (struct cds __far *)(*(uint8_t __far * __far *)(lol + 0x16)) + drive;
}

static void umount_slot(int slot)
{
        struct mount *m = &sh.mounts[slot];
        struct cds __far *cds;
        int i;

        for (i = 0; i < 26; i++) {
                if (sh.drive_map[i] == slot) {
                        sh.drive_map[i] = 0xff;
                        if ((cds = get_cds(i)) != NULL) {
                                cds->flags = 0;
                        }
                }
        }
        for (i = 0; i < NFS_MAX_FILES; i++) {
                if (files[i].mount == slot) {
                        files[i].used = 0;
                }
        }
        for (i = 0; i < NFS_MAX_SEARCH; i++) {
                if (searches[i].mount == slot) {
                        searches[i].used = 0;
                }
        }
        scan_owner = 0;
        if (dcache.mount == slot) {
                dcache.valid = 0;
        }
        if (m->u) {
                if (m->u->fd >= 0) {
                        unfs4_net_close(m->u->fd);
                }
                free(m->u);
                m->u = NULL;
        }
        m->used = 0;
}

/* Returns 0, or a DOS error with the NFS status in req->status */
static int mount_drive(struct mount_req __far *req)
{
        struct cds __far *cds = get_cds(req->drive);
        struct mount *m;
        int slot;

        req->status = 0;
        if (req->drive >= 26 || cds == NULL) {
                return DE_NOPATH;       /* past LASTDRIVE */
        }
        if (sh.drive_map[req->drive] != 0xff || cds->flags) {
                return DE_ACCESS;       /* a drive already */
        }
        for (slot = 0; slot < NFS_MAX_MOUNTS && sh.mounts[slot].used; slot++) {
        }
        if (slot == NFS_MAX_MOUNTS) {
                return DE_TOOMANY;
        }
        m = &sh.mounts[slot];
        memset(m, 0, sizeof(*m));
        m->ip = req->ip;
        m->uid = req->uid;
        m->gid = req->gid;
        _fstrcpy(m->path, req->path);

        m->u = unfs4_init_context(m->ip, m->uid, m->gid);
        if (m->u == NULL) {
                req->status = UNFS4_ERR_CONN;
                return DE_NETERR;
        }
        /* xids, and the client name a file creation uses, from the clock */
        m->u->xid = ticks() * 54925UL + slot * 7919UL;
        if (unfs4_mount(m->u, m->path)) {
                req->status = m->u->status;
                g_u = m->u;
                slot = nfs_err(DE_NOPATH);
                umount_slot(m - sh.mounts);
                return slot;
        }
        m->used = 1;
        sh.drive_map[req->drive] = slot;
        cds->flags = CDS_NET | CDS_PHYS;
        cds->path[0] = 'A' + req->drive;
        cds->path[1] = ':';
        cds->path[2] = '\\';
        cds->path[3] = 0;
        cds->root = 2;
        return 0;
}

int __far res_mount(struct mount_req __far *req)
{
        return mount_drive(req);
}

/* Our multiplex calls, from the other copies of NFS.EXE: outside DOS */
static int api(void)
{
        int rc = 0, i;

        switch (g_fn) {
        case API_SHARED:
                g_r.w.ax = FP_OFF(&sh);
                g_r.w.dx = FP_SEG(&sh);
                break;
        case API_MOUNT:
                rc = mount_drive(MK_FP(g_r.w.es, g_r.w.di));
                break;
        case API_UMOUNT:
                rc = DE_NOPATH;
                for (i = 0; i < 26; i++) {
                        if ((g_r.h.bl == 0xff || g_r.h.bl == i) && sh.drive_map[i] != 0xff) {
                                umount_slot(sh.drive_map[i]);
                                rc = 0;
                        }
                }
                break;
        case API_SHUTDOWN:
                for (i = 0; i < NFS_MAX_MOUNTS; i++) {
                        if (sh.mounts[i].used || sh.mounts[i].u) {
                                umount_slot(i);
                        }
                }
                net_stop();
                break;
        default:
                rc = DE_INVFUNC;
        }
        return rc;
}

static void dispatch(void)
{
        int rc = g_api ? api() : redirect();

        if (rc) {
                g_r.w.ax = rc;
                g_r.w.flags |= INTR_CF;
        } else {
                g_r.w.flags &= ~INTR_CF;
        }
}

/*
 * INT 2Fh: the redirector calls for our drives, and our multiplex id. All
 * else goes on to the previous handler. Nothing here may use the stack
 * before we are on our own: DOS's is small, and only globals are used.
 */
void __interrupt __far int_2f(union INTPACK r)
{
        if (r.h.ah == 0x11) {
                if (r.h.al > 0x2e || (g_fn = by[r.h.al]) == BY_NONE) {
                        _chain_intr(sh.old2f);
                }
                switch (g_fn) {
                case BY_FN1:
                        g_drive = sda->fn1[0] - 'A';
                        break;
                case BY_SFT:
                        g_drive = ((struct sft __far *)MK_FP(r.w.es, r.w.di))->dev_info & 0x3f;
                        break;
                case BY_SDB:
                        g_drive = sda->sdb.drive & 0x1f;
                        break;
                default:
                        g_drive = ((struct cds __far *)MK_FP(r.w.es, r.w.di))->path[0] - 'A';
                        break;
                }
                if (g_drive >= 26 || sh.drive_map[g_drive] == 0xff) {
                        _chain_intr(sh.old2f);
                }
                g_api = 0;
        } else if (r.h.ah == sh.mux) {
                if (r.h.al == API_CHECK) {
                        r.h.al = 0xff;
                        r.w.bx = SIG_BX;
                        r.w.cx = SIG_CX;
                        return;
                }
                g_api = 1;
        } else {
                _chain_intr(sh.old2f);
        }
        if (busy) {
                r.w.ax = DE_NETERR;
                r.w.flags |= INTR_CF;
                return;
        }
        busy = 1;
        g_fn = r.h.al;
        g_r = r;
        g_word = *((uint16_t __far *)&r.w.flags + 1);
        /*
         * DS floats in the compact model: functions may return with it
         * pointing anywhere, so load it here and use SS (our DGROUP while
         * on our stack) to find the caller's stack on the way back.
         */
        _asm {
                mov ax, seg old_ss
                mov ds, ax
                cli
                mov old_ss, ss
                mov old_sp, sp
                mov ss, ax
                mov sp, stack_top
                sti
        }
        dispatch();
        _asm {
                mov ax, ss:old_ss
                mov bx, ss:old_sp
                cli
                mov ss, ax
                mov sp, bx
                sti
        }
        r = g_r;
        busy = 0;
}

/*
 * The memory mTCP and unfs4 allocate: first fit in the arena, each block
 * after a word of its size, odd while it is in use.
 */
uint16_t heap_len;

void *malloc(size_t n)
{
        uint16_t __far *p, __far *q;
        uint16_t off, size;

        if (n == 0 || n > 0xfff0) {
                return NULL;
        }
        n = (n + 3) & ~1;
        for (off = 0; off < heap_len; off += size & ~1) {
                p = (uint16_t __far *)(arena + off);
                size = *p;
                if (size & 1) {
                        continue;
                }
                /* Join the free blocks that follow */
                while (off + size < heap_len) {
                        q = (uint16_t __far *)(arena + off + size);
                        if (*q & 1) {
                                break;
                        }
                        size += *q;
                }
                *p = size;
                if (size < n) {
                        continue;
                }
                if (size - n >= 8) {
                        *(uint16_t __far *)(arena + off + n) = size - n;
                        size = n;
                }
                *p = size | 1;
                return p + 1;
        }
        return NULL;
}

void *calloc(size_t n, size_t size)
{
        void *p = malloc(n * size);

        if (p) {
                _fmemset(p, 0, n * size);
        }
        return p;
}

void free(void *p)
{
        if (p) {
                ((uint16_t __far *)p)[-1] &= ~1;
        }
}

/* mTCP's ARP keeps the time it learnt an address: our ticks will do, and
 * do not call DOS */
time_t time(time_t *t)
{
        time_t now = ticks() / 18;

        if (t) {
                *t = now;
        }
        return now;
}

/* mTCP's ARP asks for MTCPSLIP: not SLIP, and the environment is gone */
char *getenv(const char *name)
{
        (void)name;
        return NULL;
}
