/* psp5 authentic – unpacking archives for the File Manager (see unpack.h): ZIP, TAR, TAR.GZ / TGZ and GZ, with zlib. */
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <zlib.h>
#include "unpack.h"

#define IO_BUF     (32 * 1024)
#define OUT_BUF    (64 * 1024)
#define PATH_BYTES 511  /* a whole path that the File Manager can handle (its MAX_PATH is 512, with the end of the string) */
#define NAME_BYTES 255  /* a FAT name has at most 255 characters; 255 bytes is the safe side of it */
#define NAME_RAW   1100 /* an entry whose name is longer than this (in the archive's own bytes) cannot make a path of 511 bytes: it is left out */
#define MAX_2G     0x7FFFFFFFu

static u32 le16(const unsigned char *p) { return (u32)p[0] | ((u32)p[1] << 8); }
static u32 le32(const unsigned char *p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u64 le64(const unsigned char *p) { return (u64)le32(p) | ((u64)le32(p + 4) << 32); }

/* ---------------------------------------------------------------------- */
/* names */

static int ends_with(const char *s, const char *suffix)
{
    size_t n = strlen(s), m = strlen(suffix);
    return n >= m && !strcasecmp(s + n - m, suffix);
}

int unpack_kind(const char *name)
{
    if (!name)
        return UP_NONE;
    if (ends_with(name, ".tar.gz") || ends_with(name, ".tgz"))
        return UP_TGZ;
    if (ends_with(name, ".zip"))
        return UP_ZIP;
    if (ends_with(name, ".tar"))
        return UP_TAR;
    if (ends_with(name, ".gz"))
        return UP_GZ;
    if (ends_with(name, ".rar") || ends_with(name, ".7z"))
        return UP_ARK;
    return UP_NONE;
}

static const char *last_part(const char *path)
{
    const char *p = strrchr(path, '/');
    const char *c = strchr(path, ':');
    if (!p || (c && c > p))
        p = c;
    return p ? p + 1 : path;
}

void unpack_folder_name(char *out, int size, const char *name)
{
    static const char *const ends[] = { ".tar.gz", ".tgz", ".zip", ".tar", ".gz", ".rar", ".7z" };
    const char *base = last_part(name ? name : "");
    int n = (int)strlen(base);
    for (unsigned i = 0; i < sizeof(ends) / sizeof(ends[0]); i++)
        if (ends_with(base, ends[i])) {
            n -= (int)strlen(ends[i]);
            break;
        }
    if (n <= 0) {
        snprintf(out, size, "archive");
        return;
    }
    if (n > size - 1)
        n = size - 1;
    memcpy(out, base, n);
    out[n] = 0;
}

/* one part of a path: a character that a FAT name cannot have (or a control code) becomes '_', at most NAME_BYTES bytes (cut between characters), the end is trimmed of dots and spaces; the length, 0 = nothing left */
static int clean_component(char *out, const char *in, int n)
{
    int k = n < NAME_BYTES ? n : NAME_BYTES;
    if (k < n)
        while (k > 0 && ((unsigned char)in[k] & 0xC0) == 0x80)
            k--; /* (not in the middle of a character) */
    for (int i = 0; i < k; i++) {
        unsigned char c = (unsigned char)in[i];
        out[i] = (c < 0x20 || c == 0x7F || strchr("\\/:*?\"<>|", c)) ? '_' : (char)c;
    }
    while (k > 0 && (out[k - 1] == '.' || out[k - 1] == ' '))
        k--;
    return k;
}

/* The name of an entry as a path in the folder, "a/b/c" made of safe parts (separators of both kinds, "." and empty parts dropped, no "..": an entry with one is not made, as one that
 * starts with "/" or a drive is made inside the folder). 1 = it is in out; 0 = nothing is left of it (the "./" that tar starts with: the folder itself); -1 = it cannot be made safe, or it is too long. */
static int clean_path(char *out, int size, const char *name, int len, int *is_dir)
{
    int o = 0, i = 0;
    *is_dir = len > 0 && (name[len - 1] == '/' || name[len - 1] == '\\');
    while (i < len) {
        while (i < len && (name[i] == '/' || name[i] == '\\'))
            i++;
        if (i >= len)
            break;
        int s = i;
        while (i < len && name[i] != '/' && name[i] != '\\')
            i++;
        int n = i - s;
        if (n == 1 && name[s] == '.')
            continue;
        if (n == 2 && name[s] == '.' && name[s + 1] == '.')
            return -1;
        char part[NAME_BYTES + 1];
        int k = clean_component(part, name + s, n);
        if (k == 0)
            continue;
        if (o + (o ? 1 : 0) + k > size - 1)
            return -1;
        if (o)
            out[o++] = '/';
        memcpy(out + o, part, k);
        o += k;
    }
    out[o] = 0;
    return o > 0;
}

static int valid_utf8(const unsigned char *s, int n)
{
    int i = 0;
    while (i < n) {
        unsigned char c = s[i];
        int k = c < 0x80 ? 0 : (c >= 0xC2 && c <= 0xDF) ? 1 : (c >= 0xE0 && c <= 0xEF) ? 2 : (c >= 0xF0 && c <= 0xF4) ? 3 : -1;
        if (k < 0 || i + k >= n + (k ? 0 : 1))
            return 0;
        for (int j = 1; j <= k; j++)
            if ((s[i + j] & 0xC0) != 0x80)
                return 0;
        if (k && ((c == 0xE0 && s[i + 1] < 0xA0) || (c == 0xED && s[i + 1] > 0x9F) || (c == 0xF0 && s[i + 1] < 0x90) || (c == 0xF4 && s[i + 1] > 0x8F)))
            return 0; /* a form that is too long, a surrogate, or beyond U+10FFFF */
        i += k + 1;
    }
    return 1;
}

static const unsigned short CP437[128] = {
    0x00C7, 0x00FC, 0x00E9, 0x00E2, 0x00E4, 0x00E0, 0x00E5, 0x00E7, 0x00EA, 0x00EB, 0x00E8, 0x00EF, 0x00EE, 0x00EC, 0x00C4, 0x00C5,
    0x00C9, 0x00E6, 0x00C6, 0x00F4, 0x00F6, 0x00F2, 0x00FB, 0x00F9, 0x00FF, 0x00D6, 0x00DC, 0x00A2, 0x00A3, 0x00A5, 0x20A7, 0x0192,
    0x00E1, 0x00ED, 0x00F3, 0x00FA, 0x00F1, 0x00D1, 0x00AA, 0x00BA, 0x00BF, 0x2310, 0x00AC, 0x00BD, 0x00BC, 0x00A1, 0x00AB, 0x00BB,
    0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255D, 0x255C, 0x255B, 0x2510,
    0x2514, 0x2534, 0x252C, 0x251C, 0x2500, 0x253C, 0x255E, 0x255F, 0x255A, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256C, 0x2567,
    0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256B, 0x256A, 0x2518, 0x250C, 0x2588, 0x2584, 0x258C, 0x2590, 0x2580,
    0x03B1, 0x00DF, 0x0393, 0x03C0, 0x03A3, 0x03C3, 0x00B5, 0x03C4, 0x03A6, 0x0398, 0x03A9, 0x03B4, 0x221E, 0x03C6, 0x03B5, 0x2229,
    0x2261, 0x00B1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00F7, 0x2248, 0x00B0, 0x2219, 0x00B7, 0x221A, 0x207F, 0x00B2, 0x25A0, 0x00A0,
};

/* the name of a ZIP entry as UTF-8 (the flag of bit 11 says that it is; without the flag, a name that is valid UTF-8 is taken as that, as unzip does on a PC, and anything else is the old DOS code page 437) */
static int zip_name(char *out, int size, const unsigned char *raw, int n, int utf8_flag)
{
    int high = 0;
    for (int i = 0; i < n; i++)
        high |= raw[i] >= 0x80;
    if (!high || valid_utf8(raw, n)) {
        if (n > size - 1)
            return -1;
        memcpy(out, raw, n);
        out[n] = 0;
        return n;
    }
    (void)utf8_flag; /* (a name with the flag that is not valid UTF-8 is read as code page 437 as well: better than a name that breaks) */
    int o = 0;
    for (int i = 0; i < n; i++) {
        unsigned c = raw[i] < 0x80 ? raw[i] : CP437[raw[i] - 0x80];
        int need = c < 0x80 ? 1 : c < 0x800 ? 2 : 3;
        if (o + need > size - 1)
            return -1;
        if (need == 1)
            out[o++] = (char)c;
        else if (need == 2) {
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            out[o++] = (char)(0xE0 | (c >> 12));
            out[o++] = (char)(0x80 | ((c >> 6) & 0x3F));
            out[o++] = (char)(0x80 | (c & 0x3F));
        }
    }
    out[o] = 0;
    return o;
}

/* ---------------------------------------------------------------------- */
/* files and folders */

static int make_dirs(const char *dest, const char *rel, UnpackJob *job)
{
    char path[PATH_BYTES + 1];
    int dl = (int)strlen(dest);
    if (dl > PATH_BYTES)
        return -1;
    memcpy(path, dest, dl + 1);
    while (dl > 0 && path[dl - 1] == '/')
        path[--dl] = 0;
    const char *p = rel;
    while (*p) {
        const char *e = strchr(p, '/');
        int n = e ? (int)(e - p) : (int)strlen(p);
        if (dl + 1 + n > PATH_BYTES)
            return -1;
        path[dl++] = '/';
        memcpy(path + dl, p, n);
        dl += n;
        path[dl] = 0;
        int r = sceIoMkdir(path, 0777);
        if (r >= 0)
            job->dirs++;
        else {
            SceIoStat st;
            memset(&st, 0, sizeof(st));
            if (sceIoGetstat(path, &st) < 0 || !FIO_S_ISDIR(st.st_mode)) {
                job->io_code = r;
                return -1; /* (a file is in the way, or the folder cannot be made) */
            }
        }
        p = e ? e + 1 : p + n;
    }
    return 0;
}

/* dest + "/" + rel, 0 when it does not fit */
static int join_path(char *out, int size, const char *dest, const char *rel)
{
    int dl = (int)strlen(dest);
    while (dl > 0 && dest[dl - 1] == '/')
        dl--;
    int rl = (int)strlen(rel);
    if (dl + 1 + rl > size - 1)
        return 0;
    memcpy(out, dest, dl);
    out[dl] = '/';
    memcpy(out + dl + 1, rel, rl + 1);
    return 1;
}

/* the folder that holds rel (without the last part) is made, then the path of the file itself is made: 0 = ok, 1 = this entry cannot be made (a file is in the way, the name is bad) and goes
 * on, -1 = the card refuses (job->io_code) */
static int make_parent(const char *dest, const char *rel, UnpackJob *job)
{
    const char *slash = strrchr(rel, '/');
    if (!slash)
        return 0;
    char dir[PATH_BYTES + 1];
    int n = (int)(slash - rel);
    memcpy(dir, rel, n);
    dir[n] = 0;
    return make_dirs(dest, dir, job) < 0 ? 1 : 0;
}

static int write_all(SceUID fd, const void *buf, u32 n, UnpackJob *job)
{
    const unsigned char *p = buf;
    while (n) {
        int w = sceIoWrite(fd, p, n);
        if (w <= 0) {
            job->io_code = w < 0 ? w : -1;
            return -1;
        }
        p += w;
        n -= (u32)w;
    }
    return 0;
}

static void prog(UnpackJob *job, const char *name, u64 done, u64 total)
{
    if (job->progress)
        job->progress(job->ctx, name, done, total);
}

static int cancelled(const UnpackJob *job) { return job->cancel && *job->cancel; }

/* ---------------------------------------------------------------------- */
/* ZIP */

typedef struct {
    SceUID fd;
    u32 fsize;
    unsigned char rb[8192]; /* a buffer for the central directory, which is read a little at a time */
    u32 rb_off;             /* the place in the file of rb[0] */
    int rb_have;
    u32 off;                /* the place that the next read starts at */
    u32 cd_off, cd_size;
    u64 count;
    u64 index;
    u32 cd_used;
    unsigned char *extra;   /* NAME_RAW .. 65535 bytes of an entry's extra data */
    unsigned char *name;    /* the name of an entry, as it is in the file */
} Zip;

static int zr_read(Zip *z, void *dst, u32 n)
{
    unsigned char *d = dst;
    while (n) {
        if (z->off < z->rb_off || z->off >= z->rb_off + (u32)z->rb_have) {
            if (sceIoLseek32(z->fd, (int)z->off, PSP_SEEK_SET) < 0)
                return -1;
            int got = sceIoRead(z->fd, z->rb, sizeof(z->rb));
            if (got <= 0)
                return -1;
            z->rb_off = z->off;
            z->rb_have = got;
        }
        u32 at = z->off - z->rb_off, k = (u32)z->rb_have - at;
        if (k > n)
            k = n;
        memcpy(d, z->rb + at, k);
        d += k;
        z->off += k;
        n -= k;
    }
    return 0;
}

/* n bytes at `off` of the file, straight (not through the buffer) */
static int raw_read(SceUID fd, u32 off, void *dst, u32 n)
{
    if (sceIoLseek32(fd, (int)off, PSP_SEEK_SET) < 0)
        return -1;
    unsigned char *d = dst;
    while (n) {
        int got = sceIoRead(fd, d, n);
        if (got <= 0)
            return -1;
        d += got;
        n -= (u32)got;
    }
    return 0;
}

static void zip_close(Zip *z)
{
    if (z->fd >= 0)
        sceIoClose(z->fd);
    free(z->extra);
    free(z->name);
    free(z);
}

static Zip *zip_open(const char *path, int *err)
{
    *err = UPR_IO;
    Zip *z = calloc(1, sizeof(*z));
    if (!z)
        return NULL;
    z->fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
    z->extra = malloc(65536);
    z->name = malloc(65536 + 1);
    if (z->fd < 0 || !z->extra || !z->name) {
        zip_close(z);
        return NULL;
    }
    int size = sceIoLseek32(z->fd, 0, PSP_SEEK_END);
    *err = UPR_BAD;
    if (size < 22) {
        zip_close(z);
        return NULL;
    }
    z->fsize = (u32)size;
    /* the end of central directory record: the last 22 bytes, or before a comment of up to 64 KB */
    u32 tail = z->fsize < 22 + 65535 ? z->fsize : 22 + 65535;
    unsigned char *t = malloc(tail);
    if (!t) {
        *err = UPR_IO;
        zip_close(z);
        return NULL;
    }
    int found = -1;
    if (raw_read(z->fd, z->fsize - tail, t, tail) == 0)
        for (int i = (int)tail - 22; i >= 0; i--)
            if (le32(t + i) == 0x06054B50 && (u32)i + 22 + le16(t + i + 20) <= tail) {
                found = i;
                break;
            }
    if (found < 0) {
        free(t);
        zip_close(z);
        return NULL;
    }
    u64 count = le16(t + found + 10), cd_size = le32(t + found + 12), cd_off = le32(t + found + 16);
    u32 eocd_at = z->fsize - tail + (u32)found;
    free(t);
    if (count == 0xFFFF || cd_size == 0xFFFFFFFFu || cd_off == 0xFFFFFFFFu) { /* ZIP64: a locator 20 bytes before, which says where the 64-bit record is */
        unsigned char loc[20], rec[56];
        if (eocd_at >= 20 && raw_read(z->fd, eocd_at - 20, loc, 20) == 0 && le32(loc) == 0x07064B50) {
            u64 at = le64(loc + 8);
            if (at + 56 <= z->fsize && raw_read(z->fd, (u32)at, rec, 56) == 0 && le32(rec) == 0x06064B50) {
                count = le64(rec + 32);
                cd_size = le64(rec + 40);
                cd_off = le64(rec + 48);
            }
        }
    }
    if (cd_off > MAX_2G || cd_size > MAX_2G || cd_off + cd_size > z->fsize || count > 0x10000000ull || (count && cd_size < 46)) {
        zip_close(z);
        return NULL;
    }
    z->cd_off = (u32)cd_off;
    z->cd_size = (u32)cd_size;
    z->count = count;
    *err = UPR_OK;
    return z;
}

typedef struct {
    u32 flags, method, crc, host, attr;
    u64 csize, usize, lho;
    int name_len, too_big;
} ZEnt;

/* the next entry of the central directory: 1 = it is in e (and z->name), 0 = no more, -1 = damaged */
static int zip_next(Zip *z, ZEnt *e)
{
    if (z->index >= z->count)
        return 0;
    if (z->index == 0) {
        z->off = z->cd_off;
        z->cd_used = 0;
    }
    unsigned char h[46];
    if (z->cd_used + 46 > z->cd_size || zr_read(z, h, 46) < 0 || le32(h) != 0x02014B50)
        return -1;
    u32 nl = le16(h + 28), xl = le16(h + 30), cl = le16(h + 32);
    if (z->cd_used + 46 + nl + xl + cl > z->cd_size)
        return -1;
    if (zr_read(z, z->name, nl) < 0 || zr_read(z, z->extra, xl) < 0)
        return -1;
    z->name[nl] = 0;
    z->off += cl; /* (the comment is not read) */
    z->cd_used += 46 + nl + xl + cl;
    z->index++;
    e->host = h[5];
    e->flags = le16(h + 8);
    e->method = le16(h + 10);
    e->crc = le32(h + 16);
    e->csize = le32(h + 20);
    e->usize = le32(h + 24);
    e->attr = le32(h + 38);
    e->lho = le32(h + 42);
    e->name_len = (int)nl;
    e->too_big = 0;
    if (e->csize == 0xFFFFFFFFu || e->usize == 0xFFFFFFFFu || e->lho == 0xFFFFFFFFu) { /* the 64-bit sizes are in the extra data (id 1), in this order */
        u32 at = 0;
        while (at + 4 <= xl) {
            u32 id = le16(z->extra + at), len = le16(z->extra + at + 2), p = at + 4;
            if (id == 1 && p + len <= xl) {
                if (e->usize == 0xFFFFFFFFu && p + 8 <= at + 4 + len) {
                    e->usize = le64(z->extra + p);
                    p += 8;
                }
                if (e->csize == 0xFFFFFFFFu && p + 8 <= at + 4 + len) {
                    e->csize = le64(z->extra + p);
                    p += 8;
                }
                if (e->lho == 0xFFFFFFFFu && p + 8 <= at + 4 + len)
                    e->lho = le64(z->extra + p);
                break;
            }
            at += 4 + len;
        }
    }
    if (e->csize > MAX_2G || e->usize > 0xFFFFFFFFull || e->lho > MAX_2G)
        e->too_big = 1; /* (the file calls here have 32 bits, and a FAT file is at most 4 GB) */
    return 1;
}

int unpack_need(const char *archive, int kind, u64 *need)
{
    *need = 0;
    if (kind == UP_ZIP) {
        int err;
        Zip *z = zip_open(archive, &err);
        if (!z)
            return err;
        ZEnt e;
        int r;
        while ((r = zip_next(z, &e)) > 0)
            if (!(e.name_len && (z->name[e.name_len - 1] == '/' || z->name[e.name_len - 1] == '\\')))
                *need += e.usize;
        zip_close(z);
        return r < 0 ? UPR_BAD : UPR_OK;
    }
    SceUID fd = sceIoOpen(archive, PSP_O_RDONLY, 0777);
    if (fd < 0)
        return UPR_IO;
    int size = sceIoLseek32(fd, 0, PSP_SEEK_END);
    int ret = UPR_OK;
    if (size < 0)
        ret = UPR_BAD;
    else if (kind == UP_TGZ || kind == UP_GZ) { /* the last four bytes of a gzip file are the size of what is inside, mod 4 GB */
        unsigned char t[4];
        if (size >= 18 && raw_read(fd, (u32)size - 4, t, 4) == 0)
            *need = le32(t);
    } else if (kind == UP_TAR) {
        u32 at = 0;
        unsigned char h[512];
        while (at + 512 <= (u32)size && raw_read(fd, at, h, 512) == 0 && h[0]) {
            u64 sz = 0;
            if (h[124] & 0x80) {
                for (int i = 125; i < 136; i++)
                    sz = (sz << 8) | h[i];
            } else
                for (int i = 124; i < 135; i++)
                    if (h[i] >= '0' && h[i] <= '7')
                        sz = (sz << 3) | (u64)(h[i] - '0');
            char tf = (char)h[156];
            if (tf == '0' || tf == 0 || tf == '7')
                *need += sz;
            u64 next = (u64)at + 512 + ((sz + 511) & ~511ull);
            if (next > MAX_2G)
                break;
            at = (u32)next;
        }
    }
    sceIoClose(fd);
    return ret;
}

/* the data of one file of a ZIP, into path; 0 = made, 1 = taken away again (its size or CRC was wrong, or the data could not be unpacked), -1 = it all ends (*stop: UPR_CANCELLED, UPR_IO, or UPR_BAD when
 * the archive is cut off before the data) */
static int zip_unpack_file(Zip *z, const ZEnt *e, const char *path, const char *shown, UnpackJob *job, u64 *done, u64 total, unsigned char *ibuf, unsigned char *obuf, int *stop)
{
    unsigned char lh[30];
    *stop = UPR_OK;
    if (raw_read(z->fd, (u32)e->lho, lh, 30) < 0 || le32(lh) != 0x04034B50) {
        *stop = UPR_BAD;
        return -1;
    }
    u64 data = e->lho + 30 + le16(lh + 26) + le16(lh + 28);
    if (data + e->csize > z->fsize) {
        *stop = UPR_BAD;
        return -1;
    }
    SceUID out = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (out < 0) {
        job->io_code = out;
        *stop = UPR_IO;
        return -1;
    }
    u64 remaining = e->csize, written = 0;
    u32 crc = (u32)crc32(0L, Z_NULL, 0);
    int bad = 0, failed = 0, deflated = e->method == 8, inited = 0;
    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (deflated) {
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
            sceIoClose(out);
            sceIoRemove(path);
            job->io_code = -1;
            *stop = UPR_IO;
            return -1;
        }
        inited = 1;
    }
    if (sceIoLseek32(z->fd, (int)data, PSP_SEEK_SET) < 0)
        bad = 1;
    while (!bad && !failed) {
        if (cancelled(job)) {
            *stop = UPR_CANCELLED;
            failed = 1;
            break;
        }
        u32 produced = 0;
        int end = 0;
        if (!deflated) { /* stored: the bytes as they are */
            if (!remaining)
                break;
            int got = sceIoRead(z->fd, obuf, remaining < OUT_BUF ? (u32)remaining : OUT_BUF);
            if (got <= 0) {
                bad = 1;
                break;
            }
            remaining -= (u64)got;
            produced = (u32)got;
        } else {
            if (zs.avail_in == 0 && remaining) {
                int got = sceIoRead(z->fd, ibuf, remaining < IO_BUF ? (u32)remaining : IO_BUF);
                if (got <= 0) {
                    bad = 1;
                    break;
                }
                remaining -= (u64)got;
                zs.next_in = ibuf;
                zs.avail_in = (uInt)got;
            }
            zs.next_out = obuf;
            zs.avail_out = OUT_BUF;
            int r = inflate(&zs, Z_NO_FLUSH);
            produced = OUT_BUF - zs.avail_out;
            if (r == Z_STREAM_END)
                end = 1;
            else if (r != Z_OK) { /* (Z_BUF_ERROR too: the data is all given and the stream has not ended) */
                bad = 1;
                break;
            }
        }
        if (produced) {
            if (written + produced > e->usize) { /* more than the archive says it holds: not a thing to believe */
                bad = 1;
                break;
            }
            if (write_all(out, obuf, produced, job) < 0) {
                *stop = UPR_IO;
                failed = 1;
                break;
            }
            crc = (u32)crc32(crc, obuf, produced);
            written += produced;
            *done += produced;
            prog(job, shown, *done, total);
        }
        if (end || (!deflated && !remaining))
            break;
    }
    if (inited)
        inflateEnd(&zs);
    sceIoClose(out);
    if (failed) {
        sceIoRemove(path); /* (cancelled, or the card is full: what is half written is not left) */
        return -1;
    }
    if (bad || written != e->usize || crc != e->crc) {
        sceIoRemove(path);
        *done += e->usize > written ? e->usize - written : 0; /* (the bar goes on) */
        job->damaged++;
        return 1;
    }
    job->files++;
    return 0;
}

static int zip_extract(const char *archive, const char *dest, UnpackJob *job)
{
    int err, ret = UPR_OK;
    Zip *z = zip_open(archive, &err);
    if (!z)
        return err;
    u64 total = 0, done = 0;
    ZEnt e;
    int r;
    while ((r = zip_next(z, &e)) > 0)
        if (!(e.name_len && (z->name[e.name_len - 1] == '/' || z->name[e.name_len - 1] == '\\')))
            total += e.usize;
    z->index = 0;
    unsigned char *ibuf = malloc(IO_BUF), *obuf = malloc(OUT_BUF);
    if (r < 0 || !ibuf || !obuf) {
        free(ibuf);
        free(obuf);
        zip_close(z);
        return r < 0 ? UPR_BAD : UPR_IO;
    }
    prog(job, "", 0, total);
    while (ret == UPR_OK && (r = zip_next(z, &e)) > 0) {
        if (cancelled(job)) {
            ret = UPR_CANCELLED;
            break;
        }
        char utf[NAME_RAW * 3 + 4], rel[PATH_BYTES + 1], path[PATH_BYTES + 1];
        int is_dir = 0;
        if (e.name_len > NAME_RAW || zip_name(utf, sizeof(utf), z->name, e.name_len, (int)(e.flags & 0x800)) < 0) {
            job->skipped++;
            continue;
        }
        int cp = clean_path(rel, sizeof(rel), utf, (int)strlen(utf), &is_dir);
        if (cp == 0 && is_dir)
            continue; /* (the folder itself) */
        if (cp <= 0 || !join_path(path, sizeof(path), dest, rel)) {
            job->skipped++; /* (".." in it, nothing left of a file, or too long) */
            continue;
        }
        if (is_dir) {
            if (make_dirs(dest, rel, job) < 0)
                job->skipped++;
            continue;
        }
        int symlink = e.host == 3 && ((e.attr >> 16) & 0170000) == 0120000;
        if ((e.flags & 1) || (e.method != 0 && e.method != 8) || e.too_big || symlink) {
            job->skipped++; /* (a password, a kind of packing that is not done here, more than 4 GB, a link) */
            done += e.usize;
            continue;
        }
        int pr = make_parent(dest, rel, job);
        if (pr != 0) {
            job->skipped++;
            done += e.usize;
            continue;
        }
        prog(job, rel, done, total);
        int stop = UPR_OK;
        int fr = zip_unpack_file(z, &e, path, rel, job, &done, total, ibuf, obuf, &stop);
        if (fr < 0) {
            ret = stop == UPR_OK ? UPR_BAD : stop;
            break;
        }
    }
    if (ret == UPR_OK && r < 0)
        ret = UPR_BAD;
    free(ibuf);
    free(obuf);
    zip_close(z);
    if (ret == UPR_OK && (job->skipped || job->damaged))
        ret = UPR_PARTIAL;
    return ret;
}

/* ---------------------------------------------------------------------- */
/* TAR, TAR.GZ and GZ: the bytes come from a source that is the file or the file unzipped */

typedef struct {
    SceUID fd;
    int gz;
    int eof;
    z_stream zs;
    unsigned char *in;
    u32 size;       /* the size of the file */
    u32 consumed;   /* how much of it has been read into the buffer */
} Src;

static int src_open(Src *s, const char *path, int gz)
{
    memset(s, 0, sizeof(*s));
    s->fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
    if (s->fd < 0)
        return UPR_IO;
    int size = sceIoLseek32(s->fd, 0, PSP_SEEK_END);
    sceIoLseek32(s->fd, 0, PSP_SEEK_SET);
    s->gz = gz;
    if (size < 0)
        return UPR_BAD;
    s->size = (u32)size;
    if (gz) {
        s->in = malloc(IO_BUF);
        if (!s->in)
            return UPR_IO;
        if (inflateInit2(&s->zs, 15 + 16) != Z_OK) {
            free(s->in);
            s->in = NULL;
            return UPR_IO;
        }
    }
    return UPR_OK;
}

static void src_close(Src *s)
{
    if (s->gz && s->in) {
        inflateEnd(&s->zs);
        free(s->in);
    }
    if (s->fd >= 0)
        sceIoClose(s->fd);
}

/* how far into the file the reading is (what is read into the buffer but not used yet does not count) */
static u32 src_pos(const Src *s) { return s->gz ? s->consumed - s->zs.avail_in : s->consumed; }

/* n bytes (fewer at the end of the data; -1 = damaged) */
static int src_read(Src *s, void *dst, u32 n)
{
    unsigned char *d = dst;
    u32 got = 0;
    if (!s->gz) {
        while (got < n) {
            int r = sceIoRead(s->fd, d + got, n - got);
            if (r < 0)
                return -1;
            if (r == 0)
                break;
            got += (u32)r;
            s->consumed += (u32)r;
        }
        return (int)got;
    }
    while (got < n && !s->eof) {
        if (s->zs.avail_in == 0) {
            int r = sceIoRead(s->fd, s->in, IO_BUF);
            if (r < 0)
                return -1;
            if (r == 0)
                return got ? (int)got : -1; /* (the file ends before the gzip data does) */
            s->consumed += (u32)r;
            s->zs.next_in = s->in;
            s->zs.avail_in = (uInt)r;
        }
        s->zs.next_out = d + got;
        s->zs.avail_out = n - got;
        int r = inflate(&s->zs, Z_NO_FLUSH);
        got = n - s->zs.avail_out;
        if (r == Z_STREAM_END)
            s->eof = 1;
        else if (r != Z_OK && r != Z_BUF_ERROR)
            return -1;
    }
    return (int)got;
}

static int src_skip(Src *s, u64 n, unsigned char *tmp, u32 tmp_size)
{
    while (n) {
        u32 k = n < tmp_size ? (u32)n : tmp_size;
        int r = src_read(s, tmp, k);
        if (r != (int)k)
            return -1;
        n -= k;
    }
    return 0;
}

static u64 tar_number(const unsigned char *p, int n)
{
    u64 v = 0;
    if (p[0] & 0x80) { /* the GNU form for a number too big for octal: base 256 */
        for (int i = 1; i < n; i++)
            v = (v << 8) | p[i];
        return v;
    }
    for (int i = 0; i < n; i++) {
        if (p[i] >= '0' && p[i] <= '7')
            v = (v << 3) | (u64)(p[i] - '0');
        else if (p[i] != ' ' && p[i] != 0)
            break;
        else if (v)
            break;
    }
    return v;
}

static int tar_checksum_ok(const unsigned char *h)
{
    u32 sum = 0;
    for (int i = 0; i < 512; i++)
        sum += (i >= 148 && i < 156) ? ' ' : h[i];
    return sum == (u32)tar_number(h + 148, 8);
}

/* the data of one file from the source into path: 0 = made, -1 = ended (*stop says how) */
static int tar_write_file(Src *s, const char *path, const char *shown, u64 size, UnpackJob *job, unsigned char *buf, int *stop)
{
    *stop = UPR_OK;
    SceUID out = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (out < 0) {
        job->io_code = out;
        *stop = UPR_IO;
        return -1;
    }
    u64 left = size;
    int failed = 0;
    while (left && !failed) {
        if (cancelled(job)) {
            *stop = UPR_CANCELLED;
            failed = 1;
            break;
        }
        u32 want = left < OUT_BUF ? (u32)left : OUT_BUF;
        int r = src_read(s, buf, want);
        if (r != (int)want) {
            *stop = UPR_BAD; /* (cut off) */
            failed = 1;
            break;
        }
        if (write_all(out, buf, want, job) < 0) {
            *stop = UPR_IO;
            failed = 1;
            break;
        }
        left -= want;
        prog(job, shown, src_pos(s), s->size);
    }
    sceIoClose(out);
    if (failed) {
        sceIoRemove(path);
        return -1;
    }
    job->files++;
    return 0;
}

static int tar_extract(const char *archive, int gz, const char *dest, UnpackJob *job)
{
    Src s;
    int ret = src_open(&s, archive, gz);
    if (ret != UPR_OK) {
        src_close(&s);
        return ret;
    }
    unsigned char *buf = malloc(OUT_BUF);
    if (!buf) {
        src_close(&s);
        return UPR_IO;
    }
    char longname[PATH_BYTES + 1] = "", paxname[PATH_BYTES + 1] = "";
    u64 paxsize = 0;
    int have_long = 0, have_pax = 0, have_paxsize = 0;
    prog(job, "", 0, s.size);
    while (ret == UPR_OK) {
        if (cancelled(job)) {
            ret = UPR_CANCELLED;
            break;
        }
        unsigned char h[512];
        int r = src_read(&s, h, 512);
        if (r == 0)
            break; /* (the data ends where a header would begin: some writers leave out the two empty blocks) */
        if (r != 512) {
            ret = UPR_BAD;
            break;
        }
        int zero = 1;
        for (int i = 0; i < 512 && zero; i++)
            zero = h[i] == 0;
        if (zero)
            break;
        if (!tar_checksum_ok(h)) {
            ret = UPR_BAD;
            break;
        }
        char tf = (char)h[156];
        u64 size = tar_number(h + 124, 12);
        if (have_paxsize)
            size = paxsize;
        have_paxsize = 0;
        u64 padded = (size + 511) & ~511ull;
        if (tf == 'L' || tf == 'x') { /* GNU long name / pax header: the data is for the next entry */
            if (size > 65536) {
                ret = UPR_BAD;
                break;
            }
            unsigned char *d = malloc((size_t)padded + 1);
            if (!d || src_read(&s, d, (u32)padded) != (int)padded) {
                free(d);
                ret = UPR_BAD;
                break;
            }
            if (tf == 'L') {
                u32 n = size < PATH_BYTES ? (u32)size : PATH_BYTES;
                memcpy(longname, d, n);
                longname[n] = 0;
                have_long = 1;
            } else { /* "<length> <key>=<value>\n" records */
                u32 at = 0;
                while (at < size) {
                    u32 len = 0, p = at;
                    while (p < size && d[p] >= '0' && d[p] <= '9')
                        len = len * 10 + (u32)(d[p++] - '0');
                    if (!len || at + len > size || p >= size || d[p] != ' ')
                        break;
                    p++;
                    u32 end = at + len - 1; /* (the newline) */
                    if (end > p && end - p > 5 && !memcmp(d + p, "path=", 5)) {
                        u32 n = end - p - 5 < PATH_BYTES ? end - p - 5 : PATH_BYTES;
                        memcpy(paxname, d + p + 5, n);
                        paxname[n] = 0;
                        have_pax = 1;
                    } else if (end > p && end - p > 5 && !memcmp(d + p, "size=", 5)) {
                        u64 v = 0;
                        for (u32 q = p + 5; q < end && d[q] >= '0' && d[q] <= '9'; q++)
                            v = v * 10 + (u64)(d[q] - '0');
                        paxsize = v;
                        have_paxsize = 1;
                    }
                    at += len;
                }
            }
            free(d);
            continue;
        }
        if (tf == 'g' || tf == 'K') { /* global pax data, a long link name: not used */
            if (src_skip(&s, padded, buf, OUT_BUF) < 0)
                ret = UPR_BAD;
            continue;
        }
        char name[PATH_BYTES + 1];
        if (have_pax)
            snprintf(name, sizeof(name), "%s", paxname);
        else if (have_long)
            snprintf(name, sizeof(name), "%s", longname);
        else {
            char base[101], prefix[156];
            memcpy(base, h, 100);
            base[100] = 0;
            prefix[0] = 0;
            if (!memcmp(h + 257, "ustar", 5)) {
                memcpy(prefix, h + 345, 155);
                prefix[155] = 0;
            }
            if (prefix[0])
                snprintf(name, sizeof(name), "%s/%s", prefix, base);
            else
                snprintf(name, sizeof(name), "%s", base);
        }
        have_long = have_pax = 0;
        char rel[PATH_BYTES + 1], path[PATH_BYTES + 1];
        int is_dir = 0;
        int cp = clean_path(rel, sizeof(rel), name, (int)strlen(name), &is_dir);
        int ok = cp > 0 && join_path(path, sizeof(path), dest, rel);
        if (tf == '5')
            is_dir = 1;
        int itself = cp == 0 && is_dir; /* (the "./" that tar starts with) */
        if (tf == '0' || tf == 0 || tf == '7') {
            if (!ok || is_dir) {
                job->skipped++;
                if (src_skip(&s, padded, buf, OUT_BUF) < 0)
                    ret = UPR_BAD;
                continue;
            }
            if (make_parent(dest, rel, job) != 0) {
                job->skipped++;
                if (src_skip(&s, padded, buf, OUT_BUF) < 0)
                    ret = UPR_BAD;
                continue;
            }
            prog(job, rel, src_pos(&s), s.size);
            int stop = UPR_OK;
            if (tar_write_file(&s, path, rel, size, job, buf, &stop) < 0) {
                ret = stop == UPR_OK ? UPR_BAD : stop;
                break;
            }
            if (padded > size && src_skip(&s, padded - size, buf, OUT_BUF) < 0)
                ret = UPR_BAD;
        } else if (tf == '5') {
            if (!itself && (!ok || make_dirs(dest, rel, job) < 0))
                job->skipped++;
        } else { /* a link, a device, a pipe: not made */
            job->skipped++;
            if (src_skip(&s, padded, buf, OUT_BUF) < 0)
                ret = UPR_BAD;
        }
    }
    free(buf);
    src_close(&s);
    if (ret == UPR_OK && job->skipped)
        ret = UPR_PARTIAL;
    return ret;
}

/* a single .gz file: it becomes a file of the archive's name without ".gz" */
static int gz_extract(const char *archive, const char *dest, UnpackJob *job)
{
    Src s;
    int ret = src_open(&s, archive, 1);
    if (ret != UPR_OK) {
        src_close(&s);
        return ret;
    }
    char base[NAME_BYTES + 1], rel[NAME_BYTES + 1], path[PATH_BYTES + 1];
    unpack_folder_name(base, sizeof(base), last_part(archive));
    int is_dir;
    if (!clean_path(rel, sizeof(rel), base, (int)strlen(base), &is_dir) || !join_path(path, sizeof(path), dest, rel)) {
        src_close(&s);
        return UPR_BAD;
    }
    unsigned char *buf = malloc(OUT_BUF);
    if (!buf) {
        src_close(&s);
        return UPR_IO;
    }
    SceUID out = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (out < 0) {
        job->io_code = out;
        free(buf);
        src_close(&s);
        return UPR_IO;
    }
    prog(job, rel, 0, s.size);
    for (;;) {
        if (cancelled(job)) {
            ret = UPR_CANCELLED;
            break;
        }
        int r = src_read(&s, buf, OUT_BUF);
        if (r < 0) {
            ret = UPR_BAD;
            break;
        }
        if (r > 0 && write_all(out, buf, (u32)r, job) < 0) {
            ret = UPR_IO;
            break;
        }
        prog(job, rel, src_pos(&s), s.size);
        if (r < OUT_BUF) {
            if (!s.eof)
                ret = UPR_BAD; /* (cut off) */
            break;
        }
    }
    sceIoClose(out);
    if (ret != UPR_OK)
        sceIoRemove(path);
    else
        job->files++;
    free(buf);
    src_close(&s);
    return ret;
}

int unpack_extract(const char *archive, int kind, const char *dest, UnpackJob *job)
{
    job->files = job->dirs = job->skipped = job->damaged = 0;
    job->io_code = 0;
    switch (kind) {
    case UP_ZIP: return zip_extract(archive, dest, job);
    case UP_TAR: return tar_extract(archive, 0, dest, job);
    case UP_TGZ: return tar_extract(archive, 1, dest, job);
    case UP_GZ:  return gz_extract(archive, dest, job);
    }
    return UPR_BAD;
}
