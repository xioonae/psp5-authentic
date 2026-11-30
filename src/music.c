/* psp5 – made by Mille Weber */
/* The music player. The Music screen lists a folder of ms0:/MUSIC (or ef0:/MUSIC) at a time and plays the songs of the folder that is open; the sound is made by the
 * PSP's own decoders (sceMp3 here; more formats behind the same small interface, see Codec) in a thread of its own, through the SRC audio channel, which does 44.1 kHz,
 * 48 kHz and the others. The screen steers the thread with a small queue of commands, so that nothing has to be locked. The buffers are small (~50 KB), which is
 * enough for a PSP-1000. Only the song that is playing has its tags read (when it starts): there is no scan of the whole card. */
#include <pspkernel.h>
#include <pspaudio.h>
#include <psputility.h>
#include <pspmp3.h>
#include <pspatrac3.h>
#include <pspsysmem.h>
#include <psppower.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "music.h"
#include "playlist.h"
#include "logs.h"
#include "system.h"
#include "aac.h"
#include "downmix.h"
#include "equalizer.h"
#include "adts.h"
#include "mp4.h"

#define MAX_ENTRIES  1000   /* lines of one folder in the Music screen, and songs in a queue */
#define QNAME        128    /* a name in the queue (the same size as MusicEntry.name) */
#define TAG_READ     8192   /* how much of an ID3v2 tag is read for the title, the artist and the album */
#define MP3_BUF      (32 * 1024)
#define PCM_BUF      (1152 * 2 * 2 * 2) /* the decoder double buffers in this one itself */
#define MAX_SAMPLES  4096   /* the most that one frame of any codec has per channel (the SRC channel takes 17 to 4111) */
#define MP3_END      0x80671402 /* sceMp3Decode: the stream is over */
#define ALREADY_LOADED  0x80020139
#define ALREADY_LOADED2 0x80111102 /* the same, from sceUtilityLoadModule */

/* the tags of a song while they are read (the track number is of no use here, but the reader of ID3 keeps it) */
typedef struct {
    Track t;
    int trackno;
} Item;

/* --- what the screen reads (the thread writes it) --- */

static volatile int s_state = MUSIC_STOPPED;
static volatile float s_elapsed, s_duration;
static volatile int s_gen;          /* another song has started */
static volatile int s_now_seq;      /* the tags below are written between an odd and an even number, so that a reader can tell a half written copy */
static Track s_now;
static volatile int s_now_valid;
static volatile int s_cjk;
static volatile int s_shuffle, s_repeat;
static Equalizer s_eq;              /* the equalizer of the player: what the player thread filters the sound with */
static volatile int s_eq_mode;      /* the preset that the screens chose (0 = off, 1 to 4; the player thread takes it up with the next frame of sound) */
static volatile int s_sleep_left;   /* the sleep timer: seconds left (rounded up), 0 = no timer (the thread counts it; music_set_sleep() sets it at once, so that the screen does not see a gap; the screen reads it) */
static long long s_sleep_end;       /* ... and the time on the system clock (µs, 64 bits: a timer of two hours is longer than the 32 bits of sceKernelGetSystemTimeLow) at which the music stops; 0 = none (the thread only) */
static char s_dir_pub[256];         /* the folder whose songs are playing */

/* --- how well the player keeps up (it says so in Music.log when it did not) ---
 * The work for a block of sound (reading, decoding, the equalizer: from the end of the last block going out to the start of the next one going out) must be shorter than the block lasts, or the audio
 * runs dry and the sound crackles. The player counts the blocks where it was not, and the blocks that the AAC decoder could not decode (the player plays a moment of silence for those and goes on,
 * which is a click). One entry for a song, when the song ends. */
static long long s_pace_prev;       /* when the last block of sound went out (0 = the next block is not counted: a start, a jump, a pause) */
static int s_pace_frames, s_pace_late, s_pace_slow; /* the blocks counted; those where the work took longer than the block lasts; those where it took more than three quarters of that */
static int s_pace_worst, s_pace_worst_budget, s_pace_worst_read, s_pace_worst_dec; /* the longest work (µs), how long that block lasts, and the part of it that the AAC code measured as reading and decoding */
static int s_pace_read, s_pace_dec; /* the last block's reading and decoding (µs), measured by the AAC code (0 for the other kinds) */
static int s_bad_frames, s_bad_at;  /* the blocks of a song that the AAC decoder could not decode, and the second of the song of the first one */
/* TEMPORARY, to find out why an .m4a crackles on a PSP-1000 (see DEVELOPER-NOTES, "Crackling in .m4a songs"): after the first s_diag_blocks blocks of an AAC song one line goes in Music.log (also when all went well),
 * with the CPU clock, how the work for the blocks was spread, what reading and decoding took, and what the audio output did. To be taken out when the cause is found. */
static int s_diag_blocks = 600;     /* about 14 seconds of a song of 44.1 kHz; 0 = never */
static int s_diag_done, s_diag_songs; /* the line has been written for this song; the songs that have had it in this run (at most four) */
static int s_pace_hist[6];          /* the work: under 5 ms, under 10, under 15, under 20, up to the length of the block, longer */
static long long s_pace_sum_work, s_pace_sum_read, s_pace_sum_dec, s_out_sum; /* µs */
static int s_pace_max_read, s_pace_max_dec; /* the longest reading and decoding of one block (µs) */
static int s_out_min = 0x7FFFFFFF, s_out_dry, s_out_err, s_out_err_code; /* what the audio output call did: the shortest wait (µs), the blocks where it did not wait (under 1 ms), the calls that failed, the last answer of a failed one */

/* --- commands from the screen (one writer, one reader) --- */

enum { CMD_LOAD, CMD_PAUSE, CMD_STOP, CMD_NEXT, CMD_PREV, CMD_SEEK, CMD_SHUFFLE, CMD_SLEEP };
#define QUEUE 16
static volatile int s_q_cmd[QUEUE], s_q_arg[QUEUE];
static volatile int s_q_head, s_q_tail; /* head is written by the screen only, tail by the thread only */
static int s_in_cmd;                    /* 1 while the thread does a command (it stays in the queue until it is done) */

/* 1 if the screen has sent a command that the thread has not begun (not the one it is doing now) */
static int command_waiting(void)
{
    return (s_q_head - s_q_tail + QUEUE) % QUEUE > s_in_cmd;
}

/* --- thread and decoder --- */

static SceUID s_thread = -1;
static volatile int s_quit;
static int s_ready;                      /* modules and resource loaded */
static int s_loaded_avcodec, s_loaded_mp3, s_loaded_atrac;

static unsigned char __attribute__((aligned(64))) s_mp3buf[MP3_BUF];
static unsigned char __attribute__((aligned(64))) s_pcmbuf[PCM_BUF];
static short __attribute__((aligned(64))) s_out[2][MAX_SAMPLES * 2];
static int s_out_idx;

/* a codec: one kind of song file. The player has the file open (s_fd, from s_start to s_size) and the codec sets the rate, the channels and the length (and s_pos as it decodes) */
typedef struct {
    int (*open)(void);                                                  /* 0 = ready to decode, -1 = this file cannot be played */
    int (*frame)(const short **pcm, int *samples, int *channels);       /* 1 = a frame of `samples` per channel (0 samples = nothing this time), 0 = over, -1 = error */
    int (*seek)(float sec);                                             /* 0 = done, -1 = past the end */
    void (*close)(void);
} Codec;

static const Codec *s_codec;
static SceUID s_fd = -1;
static char s_path[256];                 /* the song that is open (the file is opened again when the PSP has slept) */
static int s_rate, s_channels;
static int s_src_rate, s_src_samples;    /* the SRC channel that is reserved, 0 = none */
static u32 s_start, s_size;              /* where the stream starts (after the ID3 tag) and ends */
static float s_decoded;                  /* where the codec has decoded to, seconds (what the song has played is s_elapsed, set when the sound is out) */

/* ---------------------------------------------------------------------- */
/* ID3 */

static u32 syncsafe(const unsigned char *p)
{
    return ((u32)(p[0] & 0x7F) << 21) | ((u32)(p[1] & 0x7F) << 14) | ((u32)(p[2] & 0x7F) << 7) | (p[3] & 0x7F);
}

static u32 be32(const unsigned char *p)
{
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
}

/* Skriver ett tecken som UTF-8; returnerar 0 om det inte fick plats */
static int put_utf8(char *out, int *n, int size, u32 c)
{
    char tmp[4];
    int len;
    if (c < 0x80) { tmp[0] = c; len = 1; }
    else if (c < 0x800) { tmp[0] = 0xC0 | (c >> 6); tmp[1] = 0x80 | (c & 0x3F); len = 2; }
    else if (c < 0x10000) { tmp[0] = 0xE0 | (c >> 12); tmp[1] = 0x80 | ((c >> 6) & 0x3F); tmp[2] = 0x80 | (c & 0x3F); len = 3; }
    else { tmp[0] = 0xF0 | (c >> 18); tmp[1] = 0x80 | ((c >> 12) & 0x3F); tmp[2] = 0x80 | ((c >> 6) & 0x3F); tmp[3] = 0x80 | (c & 0x3F); len = 4; }
    if (*n + len >= size)
        return 0;
    memcpy(out + *n, tmp, len);
    *n += len;
    return 1;
}

static void trim(char *s)
{
    int n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '\n'))
        s[--n] = 0;
    int lead = 0;
    while (s[lead] == ' ')
        lead++;
    if (lead)
        memmove(s, s + lead, n - lead + 1);
}

/* Textram (kodningsbyte + text) → UTF-8 */
static void id3_text(const unsigned char *p, int len, char *out, int size)
{
    int n = 0;
    out[0] = 0;
    if (len < 1)
        return;
    int enc = p[0];
    p++;
    len--;
    if (enc == 1 || enc == 2) { /* UTF-16 med BOM / UTF-16BE */
        int big = 1;
        if (enc == 1 && len >= 2) {
            if (p[0] == 0xFF && p[1] == 0xFE) { big = 0; p += 2; len -= 2; }
            else if (p[0] == 0xFE && p[1] == 0xFF) { p += 2; len -= 2; }
        }
        for (int i = 0; i + 1 < len; i += 2) {
            u32 c = big ? (p[i] << 8 | p[i + 1]) : (p[i + 1] << 8 | p[i]);
            if (!c)
                break;
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < len) { /* surrogatpar */
                u32 lo = big ? (p[i + 2] << 8 | p[i + 3]) : (p[i + 3] << 8 | p[i + 2]);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                    i += 2;
                }
            }
            if (!put_utf8(out, &n, size, c))
                break;
        }
    } else if (enc == 3) { /* UTF-8 */
        int i = 0;
        while (i < len && p[i] && n + 1 < size)
            out[n++] = p[i++];
        /* fick inte allt plats: skär inte mitt i ett tecken */
        if (i < len && p[i])
            while (n > 0 && (p[n] & 0xC0) == 0x80)
                n--;
    } else { /* Latin-1 */
        for (int i = 0; i < len && p[i]; i++)
            if (!put_utf8(out, &n, size, p[i]))
                break;
    }
    out[n] = 0;
    trim(out);
}

/* Storleken på ID3v2-taggen i början av filen (0 om ingen) */
static u32 id3v2_size(SceUID fd)
{
    unsigned char h[10];
    sceIoLseek32(fd, 0, PSP_SEEK_SET);
    if (sceIoRead(fd, h, 10) != 10 || memcmp(h, "ID3", 3) || h[3] == 0xFF)
        return 0;
    return 10 + syncsafe(h + 6) + ((h[5] & 0x10) ? 10 : 0);
}

/* Läser titel, artist, album och spårnummer ur ID3v2 (v2.2–v2.4) och ID3v1. */
static void read_tags(SceUID fd, u32 file_size, Item *it, unsigned char *buf)
{
    unsigned char h[10];
    sceIoLseek32(fd, 0, PSP_SEEK_SET);
    if (sceIoRead(fd, h, 10) == 10 && !memcmp(h, "ID3", 3) && h[3] >= 2 && h[3] <= 4) {
        int ver = h[3], flags = h[5];
        u32 size = syncsafe(h + 6);
        int len = size < TAG_READ ? (int)size : TAG_READ;
        len = sceIoRead(fd, buf, len);
        if (len > 0) {
            /* v2.2/v2.3: hela taggen kan vara "unsynchronised" (FF 00 → FF) */
            if ((flags & 0x80) && ver < 4) {
                int w = 0;
                for (int r = 0; r < len; r++) {
                    buf[w++] = buf[r];
                    if (buf[r] == 0xFF && r + 1 < len && buf[r + 1] == 0)
                        r++;
                }
                len = w;
            }
            int pos = 0;
            if ((flags & 0x40) && ver >= 3 && len >= 4) { /* utökad header */
                u32 ext = ver == 3 ? be32(buf) : syncsafe(buf);
                /* trasig storlek: hoppa över ramarna i stället för att läsa utanför */
                pos = ext < (u32)len - 4 ? (int)ext + (ver == 3 ? 4 : 0) : len;
            }
            int idlen = ver == 2 ? 3 : 4, hdr = ver == 2 ? 6 : 10;
            while (pos + hdr <= len && buf[pos]) {
                const unsigned char *f = buf + pos;
                u32 fsize = ver == 2 ? ((u32)f[3] << 16 | f[4] << 8 | f[5]) : ver == 4 ? syncsafe(f + 4) : be32(f + 4);
                if (fsize == 0 || fsize > (u32)(len - pos - hdr)) /* även "negativa" storlekar */
                    break;
                const unsigned char *d = f + hdr;
                if (!memcmp(f, ver == 2 ? "TT2" : "TIT2", idlen))
                    id3_text(d, fsize, it->t.title, sizeof(it->t.title));
                else if (!memcmp(f, ver == 2 ? "TP1" : "TPE1", idlen))
                    id3_text(d, fsize, it->t.artist, sizeof(it->t.artist));
                else if (!memcmp(f, ver == 2 ? "TAL" : "TALB", idlen))
                    id3_text(d, fsize, it->t.album, sizeof(it->t.album));
                else if (!memcmp(f, ver == 2 ? "TRK" : "TRCK", idlen)) {
                    char num[16];
                    id3_text(d, fsize, num, sizeof(num));
                    it->trackno = atoi(num);
                }
                pos += hdr + fsize;
            }
        }
    }
    /* ID3v1 sist i filen, om något fortfarande saknas */
    if ((!it->t.title[0] || !it->t.artist[0] || !it->t.album[0]) && file_size > 128 + 10) {
        unsigned char v1[128];
        sceIoLseek32(fd, file_size - 128, PSP_SEEK_SET);
        if (sceIoRead(fd, v1, 128) == 128 && !memcmp(v1, "TAG", 3)) {
            char *fields[3] = { it->t.title, it->t.artist, it->t.album };
            int sizes[3] = { sizeof(it->t.title), sizeof(it->t.artist), sizeof(it->t.album) };
            for (int k = 0; k < 3; k++) {
                if (fields[k][0])
                    continue;
                unsigned char tmp[32];
                tmp[0] = 0; /* Latin-1 */
                memcpy(tmp + 1, v1 + 3 + k * 30, 30);
                id3_text(tmp, 31, fields[k], sizes[k]);
            }
            if (!it->trackno && v1[125] == 0 && v1[126])
                it->trackno = v1[126];
        }
    }
}

/* Tar bort ID3:s "unsynchronisation" (FF 00 → FF). Returnerar ny längd. */
static int unsync(unsigned char *b, int len)
{
    int w = 0;
    for (int r = 0; r < len; r++) {
        b[w++] = b[r];
        if (b[r] == 0xFF && r + 1 < len && b[r + 1] == 0)
            r++;
    }
    return w;
}

#define MAX_COVER_TAG (2 * 1024 * 1024) /* större taggar läses inte (minnet på PSP-1000) */

/* .m4a / .m4b: the tags are those of an MP4 file (title, artist, album, the cover) */
static int mp4_audio_ext(const char *path)
{
    const char *dot = strrchr(path, '.');
    return dot && (!strcasecmp(dot + 1, "m4a") || !strcasecmp(dot + 1, "m4b"));
}

void *music_cover_data(const char *path, u32 *size_out)
{
    if (mp4_audio_ext(path)) {
        Mp4 *m = mp4_open_audio(path);
        void *copy = NULL;
        int len = 0, png = 0;
        const unsigned char *cv = m ? mp4_cover(m, &len, &png) : NULL;
        if (cv && len > 0 && len <= MAX_COVER_TAG && (copy = malloc((size_t)len))) {
            memcpy(copy, cv, (size_t)len);
            *size_out = (u32)len;
        }
        mp4_close(m);
        return copy;
    }
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
    if (fd < 0)
        return NULL;
    unsigned char h[10];
    unsigned char *buf = NULL;
    int len = 0;
    if (sceIoRead(fd, h, 10) == 10 && !memcmp(h, "ID3", 3) && h[3] >= 2 && h[3] <= 4) {
        u32 size = syncsafe(h + 6);
        if (size > 0 && size <= MAX_COVER_TAG && (buf = malloc(size))) {
            len = sceIoRead(fd, buf, size);
            if (len != (int)size)
                len = 0;
        }
    }
    sceIoClose(fd);
    if (len <= 0) {
        free(buf);
        return NULL;
    }
    int ver = h[3], flags = h[5];
    if ((flags & 0x80) && ver < 4)
        len = unsync(buf, len);
    int pos = 0;
    if ((flags & 0x40) && ver >= 3 && len >= 4) { /* utökad header */
        u32 ext = ver == 3 ? be32(buf) : syncsafe(buf);
        pos = ext < (u32)len - 4 ? (int)ext + (ver == 3 ? 4 : 0) : len;
    }
    int idlen = ver == 2 ? 3 : 4, hdr = ver == 2 ? 6 : 10;
    int best = -1, best_len = 0, best_front = 0;
    while (pos + hdr <= len && buf[pos]) {
        unsigned char *fr = buf + pos;
        u32 fsize = ver == 2 ? ((u32)fr[3] << 16 | fr[4] << 8 | fr[5]) : ver == 4 ? syncsafe(fr + 4) : be32(fr + 4);
        if (fsize == 0 || fsize > (u32)(len - pos - hdr))
            break;
        if (!memcmp(fr, ver == 2 ? "PIC" : "APIC", idlen)) {
            unsigned char *d = fr + hdr;
            int dl = fsize;
            if (ver == 4 && (fr[9] & 0x01) && dl > 4) { /* längdfält före datat */
                d += 4;
                dl -= 4;
            }
            if (ver == 4 && (fr[9] & 0x02))
                dl = unsync(d, dl);
            /* kodning, MIME (v2.2: tre tecken), bildtyp, beskrivning – sedan bilden */
            int enc = d[0], p = 1;
            if (ver == 2) {
                p += 3;
            } else {
                while (p < dl && d[p])
                    p++;
                p++;
            }
            int type = p < dl ? d[p] : 0;
            p++;
            if (enc == 1 || enc == 2) { /* UTF-16: två nollbyte */
                while (p + 1 < dl && (d[p] || d[p + 1]))
                    p += 2;
                p += 2;
            } else {
                while (p < dl && d[p])
                    p++;
                p++;
            }
            if (p < dl && (best < 0 || (type == 3 && !best_front))) { /* typ 3 = framsida */
                best = (d - buf) + p;
                best_len = dl - p;
                best_front = type == 3;
            }
        }
        pos += hdr + fsize;
    }
    if (best < 0) {
        free(buf);
        return NULL;
    }
    memmove(buf, buf + best, best_len);
    *size_out = best_len;
    return buf;
}


/* ---------------------------------------------------------------------- */
/* the files that can be played, the folders of the Music screen */

static const Codec *codec_for(const char *name);

int music_supported(const char *name)
{
    return name && codec_for(name) != NULL;
}

static int name_is_hidden(const char *n)
{
    return n[0] == '.';
}

/* a case insensitive order for names */
static int cmp_text(const char *a, const char *b)
{
    for (;; a++, b++) {
        int ca = (unsigned char)*a, cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb || !ca)
            return ca - cb;
    }
}

/* the folders first, then the playlists, then the songs */
static int entry_rank(const MusicEntry *e)
{
    return e->dir == 1 ? 0 : e->dir == 2 ? 1 : 2;
}

static int cmp_entries(const void *a, const void *b)
{
    const MusicEntry *x = a, *y = b;
    if (entry_rank(x) != entry_rank(y))
        return entry_rank(x) - entry_rank(y);
    int c = cmp_text(x->name, y->name);
    return c ? c : strcmp(x->name, y->name);
}

static int song_or_playlist(const char *name)
{
    return music_supported(name) || playlist_is_name(name);
}

int music_list_dir(const char *dir, MusicEntry **out)
{
    return music_list_dir_filter(dir, song_or_playlist, out);
}

int music_list_dir_filter(const char *dir, int (*ok)(const char *name), MusicEntry **out)
{
    *out = NULL;
    SceUID d = sceIoDopen(dir);
    if (d < 0)
        return -1;
    int cap = 64, n = 0;
    MusicEntry *e = malloc(cap * sizeof(MusicEntry));
    SceIoDirent ent;
    memset(&ent, 0, sizeof(ent));
    while (e && n < MAX_ENTRIES && sceIoDread(d, &ent) > 0) {
        int isdir = FIO_S_ISDIR(ent.d_stat.st_mode) != 0;
        if (!name_is_hidden(ent.d_name) && strlen(ent.d_name) < sizeof(e[0].name) && (isdir || ok(ent.d_name))) {
            if (n >= cap) {
                MusicEntry *bigger = realloc(e, cap * 2 * sizeof(MusicEntry));
                if (!bigger)
                    break;
                e = bigger;
                cap *= 2;
            }
            snprintf(e[n].name, sizeof(e[n].name), "%s", ent.d_name);
            e[n].dir = isdir ? 1 : playlist_is_name(ent.d_name) ? 2 : 0;
            n++;
        }
        memset(&ent, 0, sizeof(ent));
    }
    sceIoDclose(d);
    if (!e)
        return -1;
    if (n > 1)
        qsort(e, n, sizeof(MusicEntry), cmp_entries);
    *out = e;
    return n;
}

int music_roots(char roots[2][16])
{
    static const char *const R[2] = { "ms0:/MUSIC", "ef0:/MUSIC" };
    int n = 0;
    for (int i = 0; i < 2; i++) {
        if (i == 1 && sys_ms_is_ef())
            continue; /* ARK has put the internal storage at ms0: it is the same folder */
        SceUID d = sceIoDopen(R[i]);
        if (d < 0)
            continue;
        sceIoDclose(d);
        snprintf(roots[n++], 16, "%s", R[i]);
    }
    return n;
}

/* letters that the Latin font does not have (Cyrillic, Greek, kana, kanji ... : a UTF-8 lead byte of 0xCE or more) */
static int needs_cjk(const char *t)
{
    for (; *t; t++)
        if ((unsigned char)*t >= 0xCE)
            return 1;
    return 0;
}


/* ---------------------------------------------------------------------- */
/* the sound out (all of this runs in the player thread) */

static void src_release(void)
{
    if (!s_src_rate)
        return;
    /* the channel cannot be let go while the last buffer is playing: wait a little */
    for (int i = 0; i < 100 && sceAudioSRCChRelease() < 0; i++)
        sceKernelDelayThread(2000);
    s_src_rate = s_src_samples = 0;
}

static int src_reserve(int samples, int rate)
{
    if (s_src_rate == rate && s_src_samples == samples)
        return 1;
    src_release();
    if (sceAudioSRCChReserve(samples, rate, 2) < 0)
        return 0;
    s_src_rate = rate;
    s_src_samples = samples;
    return 1;
}


/* ---------------------------------------------------------------------- */
/* MP3 (sceMp3) */

static int s_handle = -1;
static int s_eof;
static int s_spf;                      /* samples per frame (1152 / 576), 0 = not known */
/* for jumping: where the stream starts and ends, the header of the first frame and the Xing table */
static u32 s_first_hdr;
static unsigned char s_toc[100];
static int s_has_toc;
static float s_seek_base;              /* seconds into the song where the decoder started */
static int s_seek_grace;               /* frames after a jump that may fail */

static void mp3_close(void)
{
    if (s_handle >= 0) {
        sceMp3ReleaseMp3Handle(s_handle);
        s_handle = -1;
    }
}

/* Fills the decoder's buffer from the file. <0 = a read error. */
static int feed(void)
{
    unsigned char *dst;
    SceInt32 towrite, srcpos;
    if (s_eof)
        return 0;
    if (sceMp3GetInfoToAddStreamData(s_handle, &dst, &towrite, &srcpos) < 0)
        return -1;
    if (towrite <= 0)
        return 0;
    int got = -1;
    if (sceIoLseek32(s_fd, srcpos, PSP_SEEK_SET) >= 0)
        got = sceIoRead(s_fd, dst, towrite);
    if (got < 0 && s_path[0]) {
        /* the file is closed by sleep mode: open it again and try once more */
        sceIoClose(s_fd);
        s_fd = sceIoOpen(s_path, PSP_O_RDONLY, 0777);
        if (s_fd >= 0 && sceIoLseek32(s_fd, srcpos, PSP_SEEK_SET) >= 0)
            got = sceIoRead(s_fd, dst, towrite);
    }
    if (got < 0)
        return -1;
    if (got == 0) {
        s_eof = 1;
        return 0;
    }
    return sceMp3NotifyAddStreamData(s_handle, got) < 0 ? -1 : 0;
}

static const int MP3_RATES[4][3] = { { 11025, 12000, 8000 }, { 0, 0, 0 }, { 22050, 24000, 16000 }, { 44100, 48000, 32000 } };

/* Bildrutans längd i byte ur huvudet (lager III), 0 = ogiltigt huvud */
static int frame_len(u32 h)
{
    static const short kbps1[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
    static const short kbps2[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
    int ver = (h >> 19) & 3, layer = (h >> 17) & 3, bi = (h >> 12) & 15, ri = (h >> 10) & 3;
    if ((h & 0xFFE00000) != 0xFFE00000 || ver == 1 || layer != 1 || ri == 3)
        return 0;
    int kbps = ver == 3 ? kbps1[bi] : kbps2[bi], rate = MP3_RATES[ver][ri];
    if (!kbps)
        return 0;
    return (ver == 3 ? 144 : 72) * kbps * 1000 / rate + ((h >> 9) & 1);
}

/* Läser första bildrutans huvud: prover per bildruta till s_spf, huvudet och Xing-tabellen
 * (för spolning), och längden från Xing/Info- eller VBRI-huvudet (VBR-filer).
 * Returnerar 0 om längden inte står där. */
static float parse_first_frame(u32 start)
{
    unsigned char b[192];
    s_first_hdr = 0;
    s_has_toc = 0;
    sceIoLseek32(s_fd, start, PSP_SEEK_SET);
    if (sceIoRead(s_fd, b, sizeof(b)) != sizeof(b))
        return 0;
    u32 h = be32(b);
    if (!frame_len(h))
        return 0;
    s_first_hdr = h;
    int ver = (h >> 19) & 3, ri = (h >> 10) & 3, mono = ((h >> 6) & 3) == 3;
    int rate = MP3_RATES[ver][ri], spf = ver == 3 ? 1152 : 576;
    s_spf = spf;
    int off = ver == 3 ? (mono ? 21 : 36) : (mono ? 13 : 21);
    u32 frames = 0;
    if (!memcmp(b + off, "Xing", 4) || !memcmp(b + off, "Info", 4)) {
        u32 flags = be32(b + off + 4);
        int p = off + 8;
        if (flags & 1) {
            frames = be32(b + p);
            p += 4;
        }
        if (flags & 2)
            p += 4; /* antal byte */
        if ((flags & 4) && p + 100 <= (int)sizeof(b)) {
            memcpy(s_toc, b + p, 100);
            s_has_toc = 1;
        }
    } else if (!memcmp(b + 36, "VBRI", 4)) {
        frames = be32(b + 36 + 14);
    }
    return frames && rate ? (float)frames * spf / rate : 0;
}

/* Startar avkodaren med strömmen från byte `offset` (början av en bildruta). */
static int start_decoder(u32 offset)
{
    if (s_handle >= 0) {
        sceMp3ReleaseMp3Handle(s_handle);
        s_handle = -1;
    }
    SceMp3InitArg args;
    memset(&args, 0, sizeof(args));
    args.mp3StreamStart = offset;
    args.mp3StreamEnd = s_size;
    args.mp3Buf = s_mp3buf;
    args.mp3BufSize = sizeof(s_mp3buf);
    args.pcmBuf = s_pcmbuf;
    args.pcmBufSize = sizeof(s_pcmbuf);
    s_handle = sceMp3ReserveMp3Handle(&args);
    if (s_handle < 0)
        return -1;
    s_eof = 0;
    if (feed() < 0 || sceMp3Init(s_handle) < 0) {
        sceMp3ReleaseMp3Handle(s_handle);
        s_handle = -1;
        return -1;
    }
    sceMp3SetLoopNum(s_handle, 0);
    return 0;
}

/* Opens the stream of the song that the player has open (s_fd, s_size, s_start): the decoder, the rate, the channels and the length */
static int mp3_open(void)
{
    if (start_decoder(s_start) < 0)
        return -1;
    s_rate = sceMp3GetSamplingRate(s_handle);
    s_channels = sceMp3GetMp3ChannelNum(s_handle);
    if (s_rate <= 0 || s_channels < 1 || s_channels > 2) {
        mp3_close();
        return -1;
    }
    s_spf = 0;
    float dur = parse_first_frame(s_start);
    if (dur <= 0) {
        int kbps = sceMp3GetBitRate(s_handle);
        dur = kbps > 0 ? (float)(s_size - s_start) * 8.0f / (kbps * 1000.0f) : 0;
    }
    s_duration = dur;
    s_decoded = s_seek_base = 0;
    s_seek_grace = 0;
    return 0;
}

/* Första giltiga bildrutan från byte `pos`: samma MPEG-version, lager och samplingsfrekvens
 * som låtens första bildruta, och en likadan bildruta direkt efter. Annars `pos`. */
static u32 find_frame(u32 pos)
{
    static unsigned char b[4096];
    sceIoLseek32(s_fd, pos, PSP_SEEK_SET);
    int n = sceIoRead(s_fd, b, sizeof(b));
    const u32 same = 0x001E0C00; /* version, lager, samplingsfrekvens */
    for (int i = 0; i + 4 <= n; i++) {
        u32 h = be32(b + i);
        int len = frame_len(h);
        if (!len || (s_first_hdr && ((h ^ s_first_hdr) & same)))
            continue;
        if (i + len + 4 <= n) {
            u32 next = be32(b + i + len);
            if (!frame_len(next) || ((next ^ h) & same))
                continue;
        }
        return pos + i;
    }
    return pos;
}

/* Hoppar till `sec` sekunder in i låten. 0 = klart, -1 = gick inte (låten är slut). */
static int mp3_seek(float sec)
{
    if (s_handle < 0 || s_fd < 0 || s_duration <= 0)
        return 0;
    if (sec >= s_duration - 0.5f)
        return -1;
    if (sec < 0)
        sec = 0;
    u32 span = s_size - s_start, pos;
    float f = sec / s_duration;
    if (s_has_toc) { /* VBR: Xing-tabellen säger var varje procent av låten börjar */
        float pct = f * 100;
        int i = pct < 99 ? (int)pct : 99;
        float a = s_toc[i], b = i < 99 ? s_toc[i + 1] : 256;
        pos = s_start + (u32)((a + (b - a) * (pct - i)) / 256.0f * span);
    } else {
        pos = s_start + (u32)(f * span);
    }
    u32 frame = sec > 0 ? find_frame(pos) : s_start;
    if (start_decoder(frame) < 0) { /* försök från början i stället */
        if (start_decoder(s_start) < 0)
            return -1;
        frame = s_start;
    }
    s_seek_base = frame == s_start ? 0 : sec;
    s_decoded = s_seek_base;
    /* bildrutorna efter ett hopp kan sakna data från bildrutan före (bitreservoaren) */
    s_seek_grace = 8;
    return 0;
}

/* Decodes one frame. 1 = a frame (or 0 samples: nothing to play this time), 0 = the song is over, -1 = an error */
static int mp3_frame(const short **pcm_out, int *samples_out, int *ch_out)
{
    if (sceMp3CheckStreamDataNeeded(s_handle) > 0 && feed() < 0)
        return -1;
    SceShort16 *pcm;
    int bytes = sceMp3Decode(s_handle, &pcm);
    /* just after a jump: skip the frame. The PSP answers MP3_END (not an error) to a frame that has no data from the frames before it (the bit reservoir),
     * so that must not count as the end of the song. */
    if (bytes <= 0 && s_seek_grace > 0) {
        s_seek_grace--;
        *samples_out = 0;
        return 1;
    }
    if (bytes == 0 || (u32)bytes == MP3_END)
        return 0;
    if (bytes < 0)
        return -1;
    /* the decoder may leave a mono file as stereo: decide from the size of the frame */
    int out_ch = s_channels;
    if (s_spf && bytes == s_spf * 4)
        out_ch = 2;
    else if (s_spf && bytes == s_spf * 2)
        out_ch = 1;
    else if (bytes / (2 * out_ch) > 4096)
        out_ch = 2;
    int samples = bytes / (2 * out_ch);
    if (samples <= 0 || samples > 4096)
        return -1;
    int sum = sceMp3GetSumDecodedSample(s_handle);
    if (sum >= 0 && s_rate > 0)
        s_decoded = s_seek_base + (float)sum / s_rate;
    if (s_seek_grace > 0)
        s_seek_grace--;
    *pcm_out = pcm;
    *samples_out = samples;
    *ch_out = out_ch;
    return 1;
}

static const Codec mp3_codec = { mp3_open, mp3_frame, mp3_seek, mp3_close };



/* ---------------------------------------------------------------------- */
/* WAV: plain PCM (8, 16, 24 or 32 bits, one to eight channels: more than two are mixed down to two, downmix.c), decoded here; the file is read a block at a time */

#define WAV_BLOCK 1024 /* samples per channel in a block */
static u32 s_wav_data, s_wav_len, s_wav_at; /* where the sound starts in the file, how long it is, how far it has been read (bytes of the sound) */
static int s_wav_bits, s_wav_ch, s_wav_align;
static float s_wav_wl[DM_MAX], s_wav_wr[DM_MAX]; /* of a file with more than two channels: how much of each goes to the left and to the right output */
static unsigned char s_wav_raw[WAV_BLOCK * DM_MAX * 4];
static short s_wav_out[WAV_BLOCK * DM_MAX];

static u32 le32(const unsigned char *p) { return p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }
static u32 le16(const unsigned char *p) { return p[0] | ((u32)p[1] << 8); }

static int wav_open(void)
{
    unsigned char h[12], c[8], fmt[40];
    sceIoLseek32(s_fd, 0, PSP_SEEK_SET);
    if (sceIoRead(s_fd, h, 12) != 12 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4))
        return -1;
    int have_fmt = 0;
    u32 pos = 12;
    s_wav_data = s_wav_len = 0;
    while (pos + 8 <= s_size && sceIoLseek32(s_fd, pos, PSP_SEEK_SET) == (int)pos && sceIoRead(s_fd, c, 8) == 8) {
        u32 len = le32(c + 4);
        if (!memcmp(c, "fmt ", 4) && len >= 16) {
            int n = len < sizeof(fmt) ? (int)len : (int)sizeof(fmt);
            if (sceIoRead(s_fd, fmt, n) != n)
                return -1;
            u32 tag = le16(fmt);
            if (tag == 0xFFFE && n >= 26)
                tag = le16(fmt + 24); /* "extensible": the first two bytes of the sub-format are the real tag */
            if (tag != 1)
                return -1; /* not plain PCM (ADPCM, A-law, float, ATRAC3 in a wave file ...) */
            s_wav_ch = (int)le16(fmt + 2);
            s_rate = (int)le32(fmt + 4);
            s_wav_align = (int)le16(fmt + 12);
            s_wav_bits = (int)le16(fmt + 14);
            if (s_wav_ch < 1 || s_wav_ch > DM_MAX || (s_wav_bits != 8 && s_wav_bits != 16 && s_wav_bits != 24 && s_wav_bits != 32) || s_wav_align != s_wav_ch * (s_wav_bits / 8))
                return -1;
            if (s_wav_ch > 2) { /* where the channels are: the channel mask of an "extensible" file, else the usual layout of that many */
                unsigned char role[DM_MAX];
                unsigned mask = n >= 24 && le16(fmt) == 0xFFFE ? le32(fmt + 20) : 0;
                if (!(mask && dm_roles_mask(mask, s_wav_ch, role)) && !dm_roles_default(s_wav_ch, role))
                    return -1;
                dm_weights(role, s_wav_ch, s_wav_wl, s_wav_wr);
            }
            have_fmt = 1;
        } else if (!memcmp(c, "data", 4)) {
            if (!have_fmt)
                return -1; /* the data must come after the format */
            s_wav_data = pos + 8;
            s_wav_len = len;
            if (s_wav_data + s_wav_len > s_size || s_wav_len == 0xFFFFFFFFu)
                s_wav_len = s_size - s_wav_data; /* a stream or a cut file: what there is */
            s_wav_len -= s_wav_len % s_wav_align;
            break;
        }
        pos += 8 + len + (len & 1); /* chunks are padded to an even length */
    }
    if (!s_wav_data || s_wav_len < (u32)s_wav_align || s_rate <= 0)
        return -1;
    s_channels = s_wav_ch;
    s_wav_at = 0;
    s_duration = (float)s_wav_len / ((float)s_rate * s_wav_align);
    s_decoded = 0;
    return 0;
}

static int wav_frame(const short **pcm_out, int *samples_out, int *ch_out)
{
    if (s_wav_at >= s_wav_len)
        return 0;
    u32 want = (u32)WAV_BLOCK * s_wav_align;
    if (want > s_wav_len - s_wav_at)
        want = s_wav_len - s_wav_at;
    if (sceIoLseek32(s_fd, s_wav_data + s_wav_at, PSP_SEEK_SET) < 0)
        return -1;
    int got = sceIoRead(s_fd, s_wav_raw, want);
    if (got < 0 && s_path[0]) { /* the file is closed by sleep mode: open it again and try once more */
        sceIoClose(s_fd);
        s_fd = sceIoOpen(s_path, PSP_O_RDONLY, 0777);
        if (s_fd >= 0 && sceIoLseek32(s_fd, s_wav_data + s_wav_at, PSP_SEEK_SET) >= 0)
            got = sceIoRead(s_fd, s_wav_raw, want);
    }
    if (got <= 0)
        return got < 0 ? -1 : 0;
    got -= got % s_wav_align;
    int n = got / s_wav_align, values = n * s_wav_ch, step = s_wav_bits / 8;
    for (int i = 0; i < values; i++) {
        const unsigned char *p = s_wav_raw + i * step;
        s_wav_out[i] = s_wav_bits == 8 ? (short)(((int)p[0] - 128) * 256) : (short)((p[step - 1] << 8) | p[step - 2]); /* the top two bytes of 16, 24 and 32 bit samples */
    }
    int out_ch = s_wav_ch;
    if (s_wav_ch > 2) { /* mixed down to two channels, in place (a frame is written where it was read from, or before it) */
        for (int i = 0; i < n; i++) {
            const short *in = s_wav_out + i * s_wav_ch;
            float l = 0, r = 0;
            for (int c = 0; c < s_wav_ch; c++) {
                l += in[c] * s_wav_wl[c];
                r += in[c] * s_wav_wr[c];
            }
            l = l < 0 ? l - 0.5f : l + 0.5f;
            r = r < 0 ? r - 0.5f : r + 0.5f;
            s_wav_out[2 * i] = l > 32767.0f ? 32767 : l < -32768.0f ? -32768 : (short)l;
            s_wav_out[2 * i + 1] = r > 32767.0f ? 32767 : r < -32768.0f ? -32768 : (short)r;
        }
        out_ch = 2;
    }
    s_wav_at += (u32)got;
    s_decoded = (float)s_wav_at / ((float)s_rate * s_wav_align);
    *pcm_out = s_wav_out;
    *samples_out = n;
    *ch_out = out_ch;
    return 1;
}

static int wav_seek(float sec)
{
    if (sec >= s_duration - 0.5f)
        return -1;
    if (sec < 0)
        sec = 0;
    u32 at = (u32)((double)sec * s_rate) * (u32)s_wav_align;
    s_wav_at = at > s_wav_len ? s_wav_len : at;
    s_decoded = (float)s_wav_at / ((float)s_rate * s_wav_align);
    return 0;
}

static void wav_close(void) {}

static const Codec wav_codec = { wav_open, wav_frame, wav_seek, wav_close };

/* ---------------------------------------------------------------------- */
/* AAC (.m4a, .m4b, and .aac in ADTS form): the same software decoder as the sound of the videos (aac.c: AAC-LC; a sound of more than two channels is mixed down to two), with the file read by mp4.c (the audio track of an MP4 file, as the
 * video player reads its sound) or adts.c (the frames of a raw stream). The PSP's own AAC decoder is not used (it crashed a PSP). One frame is 1024 samples; a frame that is damaged is silence. A jump
 * starts one frame early and drops what that frame gives, because a frame is made from the overlap with the frame before it. */

static Mp4 *s_aac_m4;
static Adts *s_aac_ts;
static AacDec *s_aac_dec;
static int s_aac_i;                 /* the next frame (an MP4) */
static int s_aac_skip;              /* the next frame is only decoded (the one before a jump's place), not played */
static unsigned char s_aac_buf[8192];
static short __attribute__((aligned(64))) s_aac_pcm[AAC_FRAME * 2];

static void aac_close_src(void)
{
    if (s_aac_dec)
        aac_free(s_aac_dec);
    if (s_aac_m4)
        mp4_close(s_aac_m4);
    if (s_aac_ts)
        adts_close(s_aac_ts);
    s_aac_dec = NULL;
    s_aac_m4 = NULL;
    s_aac_ts = NULL;
}

static int aac_open(void)
{
    unsigned char h[12];
    memset(h, 0, sizeof(h));
    aac_close_src();
    sceIoLseek32(s_fd, 0, PSP_SEEK_SET);
    if (sceIoRead(s_fd, h, 12) < 8)
        return -1;
    const unsigned char *cfg;
    int cfg_len = 0, rate = 0, ch = 0;
    if (!memcmp(h + 4, "ftyp", 4)) { /* an MP4 audio file */
        s_aac_m4 = mp4_open_audio(s_path);
        if (!s_aac_m4)
            return -1;
        cfg = mp4_audio_config(s_aac_m4, &cfg_len);
        s_duration = mp4_audio_duration(s_aac_m4);
    } else { /* a raw stream */
        s_aac_ts = adts_open(s_path);
        if (!s_aac_ts)
            return -1;
        cfg = adts_config(s_aac_ts);
        cfg_len = 2;
        s_duration = adts_duration(s_aac_ts);
    }
    s_aac_dec = aac_new(cfg, cfg_len, &rate, &ch); /* (NULL: HE-AAC, a channel layout that is in the stream ... not ours) */
    if (!s_aac_dec) {
        aac_close_src();
        return -1;
    }
    s_rate = rate;
    s_channels = 2; /* (the decoder gives two channels: a mono stream is two equal ones) */
    s_aac_i = 0;
    s_aac_skip = 0;
    s_decoded = 0;
    return 0;
}

/* the file is closed by sleep mode: it is opened again (an MP4 is read from its movie box again; the place in the stream is the same) */
static int aac_reopen(void)
{
    if (s_aac_m4) {
        mp4_close(s_aac_m4);
        s_aac_m4 = mp4_open_audio(s_path);
        return s_aac_m4 != NULL;
    }
    return s_aac_ts && adts_reopen(s_aac_ts);
}

static int aac_frame(const short **pcm_out, int *samples_out, int *ch_out)
{
    int len;
    long long t0 = sceKernelGetSystemTimeWide();
    if (s_aac_m4) {
        if (s_aac_i >= mp4_audio_count(s_aac_m4))
            return 0;
        len = mp4_audio_read(s_aac_m4, s_aac_i, s_aac_buf, sizeof(s_aac_buf));
        if (len < 0 && s_path[0] && aac_reopen())
            len = mp4_audio_read(s_aac_m4, s_aac_i, s_aac_buf, sizeof(s_aac_buf));
        if (len < 0)
            return -1;
        s_aac_i++;
        s_decoded = mp4_audio_time(s_aac_m4, s_aac_i < mp4_audio_count(s_aac_m4) ? s_aac_i : s_aac_i - 1);
    } else {
        len = adts_next(s_aac_ts, s_aac_buf, sizeof(s_aac_buf));
        if (len < 0 && s_path[0] && aac_reopen())
            len = adts_next(s_aac_ts, s_aac_buf, sizeof(s_aac_buf));
        if (len == 0)
            return 0;
        if (len < 0)
            return -1;
        s_decoded = adts_time(s_aac_ts);
    }
    long long t1 = sceKernelGetSystemTimeWide();
    if (len == 0 || !aac_decode(s_aac_dec, s_aac_buf, len, s_aac_pcm)) {
        memset(s_aac_pcm, 0, sizeof(s_aac_pcm)); /* (an empty or a damaged frame: a moment of silence, the song goes on) */
        if (!s_bad_frames++)
            s_bad_at = (int)s_decoded;
    }
    s_pace_read = (int)(t1 - t0);
    s_pace_dec = (int)(sceKernelGetSystemTimeWide() - t1);
    *pcm_out = s_aac_pcm;
    *ch_out = 2;
    *samples_out = s_aac_skip ? 0 : AAC_FRAME;
    s_aac_skip = 0;
    return 1;
}

static int aac_seek(float sec)
{
    if (sec < 0)
        sec = 0;
    if (s_aac_m4) {
        if (sec >= s_duration - 0.5f)
            return -1;
        int i = mp4_audio_at(s_aac_m4, sec);
        s_aac_i = i > 0 ? i - 1 : 0; /* one frame early: it is decoded for the overlap and not played */
        s_aac_skip = i > 0;
        s_decoded = mp4_audio_time(s_aac_m4, i);
    } else {
        if (adts_seek(s_aac_ts, sec) != 0)
            return -1;
        s_aac_skip = 1; /* (the first frame at the place is decoded and dropped: a frame lost is better than half a frame) */
        s_decoded = adts_time(s_aac_ts);
    }
    aac_flush(s_aac_dec);
    return 0;
}

static void aac_close(void)
{
    aac_close_src();
}

static const Codec aac_codec = { aac_open, aac_frame, aac_seek, aac_close };

/* ---------------------------------------------------------------------- */
/* ATRAC3 and ATRAC3plus (the PSP's own music: .at3, .oma, .aa3), by the PSP's sceAtrac library. The file is read through a buffer of 64 KB: the library says where in
 * the file it wants more and where in the buffer it goes (sceAtracGetStreamDataInfo), and a jump asks it which part of the file it needs for the new place. */

#define ATRAC_BUF (64 * 1024)
static unsigned char __attribute__((aligned(64))) s_atrac_buf[ATRAC_BUF];
static short __attribute__((aligned(64))) s_atrac_out[2048 * 2];
static int s_atrac_id = -1, s_atrac_total, s_atrac_last, s_atrac_whole; /* whole = the file is all in the buffer: there is nothing to give it */
static int s_atrac_ready; /* the module is loaded */

static int atrac_read_at(unsigned char *dst, u32 offset, u32 bytes)
{
    int got = -1;
    if (sceIoLseek32(s_fd, offset, PSP_SEEK_SET) >= 0)
        got = sceIoRead(s_fd, dst, bytes);
    if (got < 0 && s_path[0]) { /* the file is closed by sleep mode: open it again and try once more */
        sceIoClose(s_fd);
        s_fd = sceIoOpen(s_path, PSP_O_RDONLY, 0777);
        if (s_fd >= 0 && sceIoLseek32(s_fd, offset, PSP_SEEK_SET) >= 0)
            got = sceIoRead(s_fd, dst, bytes);
    }
    return got;
}

/* gives the decoder the part of the file that it asks for. <0 = an error. */
static int atrac_feed(void)
{
    u8 *to;
    u32 room, from;
    if (s_atrac_whole)
        return 0;
    if (sceAtracGetStreamDataInfo(s_atrac_id, &to, &room, &from) < 0)
        return -1;
    if (room == 0)
        return 0;
    int got = atrac_read_at(to, from, room);
    if (got < 0)
        return -1;
    if (got > 0 && sceAtracAddStreamData(s_atrac_id, (unsigned)got) < 0)
        return -1;
    return 0;
}

static void atrac_close(void)
{
    if (s_atrac_id >= 0) {
        sceAtracReleaseAtracID(s_atrac_id);
        s_atrac_id = -1;
    }
}

static int atrac_open(void)
{
    int got = atrac_read_at(s_atrac_buf, 0, ATRAC_BUF); /* (from the start of the file, with the header: not after the tag) */
    if (got < 16)
        return -1;
    s_atrac_whole = s_size <= (u32)got;
    s_atrac_id = s_atrac_whole ? sceAtracSetDataAndGetID(s_atrac_buf, got) : sceAtracSetHalfwayBufferAndGetID(s_atrac_buf, got, ATRAC_BUF);
    if (s_atrac_id < 0)
        return -1;
    u32 ch = 2;
    int end = 0, loop_a = 0, loop_b = 0;
    if (sceAtracGetChannel(s_atrac_id, &ch) < 0 || sceAtracGetSoundSample(s_atrac_id, &end, &loop_a, &loop_b) < 0 || ch < 1 || ch > 2 || end <= 0) {
        atrac_close();
        return -1;
    }
    sceAtracSetLoopNum(s_atrac_id, 0); /* plays once: the player decides what comes next */
    s_rate = 44100;
    s_channels = (int)ch;
    s_atrac_total = end;
    s_atrac_last = 0;
    s_duration = (float)end / s_rate;
    s_decoded = 0;
    return 0;
}

static int atrac_frame(const short **pcm_out, int *samples_out, int *ch_out)
{
    if (s_atrac_last)
        return 0;
    if (atrac_feed() < 0)
        return -1;
    int n = 0, end = 0, remain = 0;
    int r = sceAtracDecodeData(s_atrac_id, (u16 *)s_atrac_out, &n, &end, &remain);
    if (r < 0) {
        if ((u32)r == PSP_ATRAC_ERROR_ALLDATA_WAS_DECODED)
            return 0;
        if ((u32)r == PSP_ATRAC_ERROR_NODATA_IN_BUFFER) { /* it wants more of the file before it can go on */
            *samples_out = 0;
            return atrac_feed() < 0 ? -1 : 1;
        }
        return -1;
    }
    u32 at = 0;
    if (sceAtracGetNextDecodePosition(s_atrac_id, &at) >= 0)
        s_decoded = (float)at / s_rate;
    else
        s_decoded += (float)n / s_rate;
    if (end)
        s_atrac_last = 1; /* the last frame is played, the next call says the song is over */
    if (n <= 0)
        return end ? 0 : 1;
    *pcm_out = s_atrac_out;
    *samples_out = n;
    *ch_out = 2; /* the library gives two channels (a mono file twice) unless it is told otherwise */
    return 1;
}

static int atrac_seek(float sec)
{
    int sample = (int)((double)sec * s_rate);
    if (sample >= s_atrac_total - s_rate / 2)
        return -1;
    if (sample < 0)
        sample = 0;
    PspBufferInfo bi;
    memset(&bi, 0, sizeof(bi));
    if (sceAtracGetBufferInfoForReseting(s_atrac_id, (u32)sample, &bi) < 0)
        return 0; /* it will not jump: the song goes on where it was */
    int got = atrac_read_at(bi.pucWritePositionFirstBuf, bi.uiReadPositionFirstBuf, bi.uiWritableByteFirstBuf);
    if (got < 0 || sceAtracResetPlayPosition(s_atrac_id, (u32)sample, (u32)got, 0) < 0)
        return 0;
    s_atrac_last = 0;
    s_decoded = (float)sample / s_rate;
    return 0;
}

static const Codec atrac_codec = { atrac_open, atrac_frame, atrac_seek, atrac_close };

/* ---------------------------------------------------------------------- */
/* the kinds of song file: by their ending */

static const struct { const char *ext; const Codec *codec; } FORMATS[] = {
    { "mp3", &mp3_codec },
    { "wav", &wav_codec },
    { "at3", &atrac_codec },
    { "oma", &atrac_codec },
    { "aa3", &atrac_codec },
    { "m4a", &aac_codec },
    { "m4b", &aac_codec },
    { "aac", &aac_codec },
};

static const Codec *codec_for(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (!dot || !dot[1])
        return NULL;
    for (unsigned i = 0; i < sizeof(FORMATS) / sizeof(FORMATS[0]); i++)
        if (!strcasecmp(dot + 1, FORMATS[i].ext))
            return FORMATS[i].codec == &atrac_codec && !s_atrac_ready ? NULL : FORMATS[i].codec; /* (ATRAC only when its module is loaded) */
    return NULL;
}

/* the start of the stream: after an ID3v2 tag, if the file has one */
static u32 stream_start(void)
{
    u32 s = id3v2_size(s_fd);
    return s >= s_size ? 0 : s;
}

/* the title of a file with no tag: its name without the ending */
static void title_from_name(const char *path, char *out, int size)
{
    const char *name = strrchr(path, '/');
    name = name ? name + 1 : path;
    const char *dot = strrchr(name, '.');
    int n = dot && dot != name ? (int)(dot - name) : (int)strlen(name);
    snprintf(out, size, "%.*s", n, name);
}

/* the tags of the song at `path`, into *t (the title is the file's name when there is none) */
static void read_song_tags(const char *path, Track *t)
{
    Item it;
    memset(&it, 0, sizeof(it));
    snprintf(it.t.path, sizeof(it.t.path), "%s", path);
    if (mp4_audio_ext(path)) { /* (the file is open already when it is the song that plays: its movie box is read once) */
        Mp4 *m = s_aac_m4 && !strcmp(s_path, path) ? s_aac_m4 : mp4_open_audio(path);
        if (m) {
            mp4_tag(m, MP4_TAG_TITLE, it.t.title, sizeof(it.t.title));
            if (!mp4_tag(m, MP4_TAG_ARTIST, it.t.artist, sizeof(it.t.artist)))
                mp4_tag(m, MP4_TAG_ALBUM_ARTIST, it.t.artist, sizeof(it.t.artist));
            mp4_tag(m, MP4_TAG_ALBUM, it.t.album, sizeof(it.t.album));
            if (m != s_aac_m4)
                mp4_close(m);
        }
        if (!it.t.title[0])
            title_from_name(path, it.t.title, sizeof(it.t.title));
        *t = it.t;
        return;
    }
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
    unsigned char *buf = fd >= 0 ? malloc(TAG_READ) : NULL;
    if (buf) {
        u32 size = sceIoLseek32(fd, 0, PSP_SEEK_END);
        read_tags(fd, size, &it, buf);
    }
    free(buf);
    if (fd >= 0)
        sceIoClose(fd);
    if (!it.t.title[0])
        title_from_name(path, it.t.title, sizeof(it.t.title));
    *t = it.t;
}

static void publish_track(const Track *t)
{
    s_now_seq++; /* odd: being written */
    s_now = *t;
    s_now_valid = 1;
    s_cjk = needs_cjk(t->title) || needs_cjk(t->artist) || needs_cjk(t->album);
    s_gen++;
    s_now_seq++;
}

static const char *kind_of(const char *path);

/* a block of sound is about to go out: the work since the last one went out, against how long the last one lasts (the audio runs dry when the work is longer) */
static void pace_count(long long work, int samples)
{
    if (work > 60000000)
        work = 60000000;
    long long budget = (long long)samples * 1000000 / (s_rate > 0 ? s_rate : 44100);
    s_pace_frames++;
    s_pace_hist[work < 5000 ? 0 : work < 10000 ? 1 : work < 15000 ? 2 : work < 20000 ? 3 : work <= budget ? 4 : 5]++;
    s_pace_sum_work += work;
    s_pace_sum_read += s_pace_read;
    s_pace_sum_dec += s_pace_dec;
    if (s_pace_read > s_pace_max_read)
        s_pace_max_read = s_pace_read;
    if (s_pace_dec > s_pace_max_dec)
        s_pace_max_dec = s_pace_dec;
    if (work > budget)
        s_pace_late++;
    if (work * 4 > budget * 3)
        s_pace_slow++;
    if (work > s_pace_worst) {
        s_pace_worst = (int)work;
        s_pace_worst_budget = (int)budget;
        s_pace_worst_read = s_pace_read;
        s_pace_worst_dec = s_pace_dec;
    }
}

/* what the audio output call did with the block that went out: how long it waited (it waits for the block before to be played, so a call that does not wait means that the audio ran dry), whether it failed;
 * after the first s_diag_blocks blocks of an AAC song (the ones that the AAC code measured) the diagnostic line goes in the log */
static void pace_output(int rc, int waited, int counted)
{
    if (rc < 0) {
        s_out_err++;
        s_out_err_code = rc;
    }
    if (!counted)
        return;
    s_out_sum += waited;
    if (waited < s_out_min)
        s_out_min = waited;
    if (waited < 1000)
        s_out_dry++;
    if (s_diag_blocks > 0 && !s_diag_done && s_pace_frames >= s_diag_blocks && (s_pace_read || s_pace_dec) && s_diag_songs < 4) {
        int n = s_pace_frames;
        s_diag_done = 1;
        s_diag_songs++;
        logs_fail(LOG_MUSIC, "Diagnostic of a '.%s' song (%d Hz, %d KB), its first %d blocks, CPU %d MHz, bus %d MHz: the work for a block took under 5 ms in %d blocks, 5 to 10 ms in %d, 10 to 15 ms in %d, 15 to 20 ms in %d, "
                  "20 ms up to the length of the block (%d.%d ms) in %d, and longer than the block in %d; the longest took %d.%d ms; on average %d us, of which reading %d us (the longest %d us) and decoding %d us (the longest %d us); "
                  "the audio output call waited %d us on average and %d us at the least, under 1 ms in %d blocks, and failed %d times (the last answer 0x%08x).",
                  kind_of(s_path), s_rate, (int)(s_size / 1024), n, scePowerGetCpuClockFrequencyInt(), scePowerGetBusClockFrequencyInt(),
                  s_pace_hist[0], s_pace_hist[1], s_pace_hist[2], s_pace_hist[3], s_pace_worst_budget / 1000, s_pace_worst_budget % 1000 / 100, s_pace_hist[4], s_pace_hist[5],
                  s_pace_worst / 1000, s_pace_worst % 1000 / 100, (int)(s_pace_sum_work / n), (int)(s_pace_sum_read / n), s_pace_max_read, (int)(s_pace_sum_dec / n), s_pace_max_dec,
                  (int)(s_out_sum / n), s_out_min, s_out_dry, s_out_err, (unsigned)s_out_err_code);
    }
}

/* the song is over (or left): what the counters found goes in the log, once, and they start again */
static void pace_report(void)
{
    if (s_codec && s_pace_late > 0) {
        char aac[96] = "";
        if (s_pace_worst_read || s_pace_worst_dec) /* (only the AAC code measures the two) */
            snprintf(aac, sizeof(aac), "; reading took %d.%d ms and decoding %d.%d ms of it", s_pace_worst_read / 1000, s_pace_worst_read % 1000 / 100, s_pace_worst_dec / 1000, s_pace_worst_dec % 1000 / 100);
        logs_fail(LOG_MUSIC, "A '.%s' song (%d Hz, %d KB) did not play smoothly: in %d of %d blocks of sound the work (reading, decoding, the equalizer) took longer than the block lasts, and in %d more it took over three quarters of that. The longest took %d.%d ms where the block lasts %d.%d ms%s.",
                  kind_of(s_path), s_rate, (int)(s_size / 1024), s_pace_late, s_pace_frames, s_pace_slow - s_pace_late, s_pace_worst / 1000, s_pace_worst % 1000 / 100,
                  s_pace_worst_budget / 1000, s_pace_worst_budget % 1000 / 100, aac);
    }
    if (s_codec && s_bad_frames > 0)
        logs_fail(LOG_MUSIC, "%d blocks of a '.%s' song (%d Hz) could not be decoded and were played as silence, the first at second %d.", s_bad_frames, kind_of(s_path), s_rate, s_bad_at);
    s_pace_prev = 0;
    s_pace_frames = s_pace_late = s_pace_slow = 0;
    s_pace_worst = s_pace_worst_budget = s_pace_worst_read = s_pace_worst_dec = s_pace_read = s_pace_dec = 0;
    s_bad_frames = s_bad_at = 0;
    s_diag_done = 0;
    memset(s_pace_hist, 0, sizeof(s_pace_hist));
    s_pace_sum_work = s_pace_sum_read = s_pace_sum_dec = s_out_sum = 0;
    s_pace_max_read = s_pace_max_dec = 0;
    s_out_min = 0x7FFFFFFF;
    s_out_dry = s_out_err = s_out_err_code = 0;
}

static void close_track(void)
{
    pace_report();
    if (s_codec)
        s_codec->close();
    s_codec = NULL;
    if (s_fd >= 0) {
        sceIoClose(s_fd);
        s_fd = -1;
    }
    s_path[0] = 0;
}

/* the rates that the SRC channel takes (pspaudio.h) */
static int rate_ok(int rate)
{
    static const int R[] = { 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 11050, 8000 };
    for (unsigned i = 0; i < sizeof(R) / sizeof(R[0]); i++)
        if (rate == R[i])
            return 1;
    return 0;
}

/* Opens the song at `path` (the file, the codec, its tags): 0 = ready to play */
/* the kind of a file, from its name's ending (".mp3"): the log says the kind, never the name */
static const char *kind_of(const char *path)
{
    static char k[8];
    const char *dot = strrchr(path, '.');
    int n = 0;
    if (dot)
        for (dot++; *dot && n < 5; dot++)
            k[n++] = (char)((*dot >= 'A' && *dot <= 'Z') ? *dot + 32 : (*dot >= 'a' && *dot <= 'z') || (*dot >= '0' && *dot <= '9') ? *dot : '_');
    k[n] = 0;
    return k;
}

static int open_track_inner(const char *path)
{
    close_track();
    const Codec *c = codec_for(path);
    if (!c) {
        logs_fail(LOG_MUSIC, "A song could not be played: there is no decoder for a '.%s' file.", kind_of(path));
        return -1;
    }
    s_fd = sceIoOpen(path, PSP_O_RDONLY, 0777);
    if (s_fd < 0) {
        logs_fail(LOG_MUSIC, "A song could not be played: the file could not be opened (the PSP said 0x%08x).", (unsigned)s_fd);
        return -1;
    }
    snprintf(s_path, sizeof(s_path), "%s", path);
    s_size = sceIoLseek32(s_fd, 0, PSP_SEEK_END);
    s_start = stream_start();
    s_codec = c;
    s_decoded = 0;
    if (c->open() < 0 || !rate_ok(s_rate)) {
        logs_fail(LOG_MUSIC, "A song could not be played: the decoder could not start a '.%s' file of %d KB (%d Hz, %d channels).", kind_of(path), (int)(s_size / 1024), s_rate, s_channels);
        close_track();
        return -1;
    }
    s_elapsed = 0;
    Track t;
    read_song_tags(path, &t);
    publish_track(&t);
    return 0;
}

/* The start of a song is marked on the card (logs.h) while it goes on: the decoders of the PSP are what can stop a PSP. Playing the song is not marked: a PSP that is turned off while the music plays is not a stop. */
static int open_track(const char *path)
{
    eq_reset(&s_eq); /* (a new song: what the filters remember of the one before is not part of it) */
    logs_step_later(LOG_MUSIC, "starting a song");
    int r = open_track_inner(path);
    logs_done(LOG_MUSIC);
    return r;
}

/* Decodes a frame and plays it. 1 = go on, 0 = the song is over, -1 = an error */
static int play_frame(void)
{
    const short *pcm = NULL;
    int samples = 0, ch = 2;
    int r = s_codec->frame(&pcm, &samples, &ch);
    if (r <= 0)
        return r;
    if (samples == 0)
        return 1; /* nothing this time (a frame skipped after a jump) */
    if (samples < 17)
        return 0; /* the channel does not take fewer: a last scrap of a song is the end of it */
    if (samples > MAX_SAMPLES || !src_reserve(samples, s_rate))
        return -1; /* the channel takes 17 to 4111 samples a call; it is reserved for the size of the frames, which is the same for every frame of a song */
    /* Every block goes out from one of two buffers of the player's own, in turn: the audio output reads a block after the call has returned (the video player knows it: "two blocks in turn: the one just given
     * to the output is not written over"), and a decoder writes its next block into the buffer of its own as soon as the call is over. A block handed over from that buffer is written over while it plays, and
     * that is crackling, worst in a loud song (AAC, WAV and ATRAC decode into one buffer; the MP3 library has two of its own, but a copy of its block costs nothing). A mono song is made stereo into the
     * buffer, the equalizer filters into it, and any other block is copied into it. */
    short *o = s_out[s_out_idx];
    s_out_idx ^= 1;
    int mode = s_eq_mode; /* the equalizer, on the stereo sound just before it goes out (the PSP's own does nothing to this sound); with it off the sound is not touched */
    if (mode != s_eq.preset || s_rate != s_eq.rate)
        eq_set(&s_eq, mode, s_rate);
    if (ch == 1) { /* mono becomes stereo (the output wants two channels) */
        for (int i = 0; i < samples; i++)
            o[i * 2] = o[i * 2 + 1] = pcm[i];
        if (eq_active(&s_eq))
            eq_process(&s_eq, o, o, samples);
    } else if (eq_active(&s_eq))
        eq_process(&s_eq, pcm, o, samples);
    else
        memcpy(o, pcm, (size_t)samples * 2 * sizeof(short));
    const void *out = o;
    long long t_before = sceKernelGetSystemTimeWide();
    int counted = s_pace_prev != 0;
    if (counted)
        pace_count(t_before - s_pace_prev, samples);
    int rc = sceAudioSRCOutputBlocking(PSP_AUDIO_VOLUME_MAX, (void *)out);
    s_pace_prev = sceKernelGetSystemTimeWide();
    pace_output(rc, (int)(s_pace_prev - t_before), counted);
    s_elapsed = s_decoded;
    return 1;
}

/* ---------------------------------------------------------------------- */
/* the queue: the songs of the folder, in order or shuffled */

typedef struct {
    char dir[256];       /* the folder the names are in; for a playlist the playlist file (what music_folder() tells) */
    int n;
    char (*name)[QNAME]; /* a folder: the names of the songs in `dir` */
    char **path;         /* a playlist: the whole path of each song (then `name` is NULL) */
} Queue;

static Queue s_queue;                    /* the songs that play (the player thread's) */
static Queue s_stage;                    /* a new folder that the screen has made ready, not taken by the thread yet */
static volatile int s_stage_ready;
static SceUID s_lock = -1;
static volatile int s_once; /* a song that the File Manager started: it plays to its end and stops, the folder does not go on until the player popup has been opened (music_release_once) */
static unsigned short s_order[MAX_ENTRIES]; /* the order the songs play in: s_order[s_pos] is the one that plays now */
static int s_pos;
static unsigned s_rng = 0x1d872b41u;

static void lock(void)
{
    if (s_lock >= 0)
        sceKernelWaitSema(s_lock, 1, NULL);
}

static void unlock(void)
{
    if (s_lock >= 0)
        sceKernelSignalSema(s_lock, 1);
}

static unsigned rnd(void)
{
    s_rng = s_rng * 1664525u + 1013904223u;
    return s_rng >> 8;
}

static void queue_free(Queue *q)
{
    free(q->name);
    q->name = NULL;
    for (int i = 0; q->path && i < q->n; i++)
        free(q->path[i]);
    free(q->path);
    q->path = NULL;
    q->n = 0;
}

/* The order of the songs: in order, or shuffled with `first` at the front. s_pos is where `first` is (a song that is not given: the first of the order). */
static void build_order(int first)
{
    int n = s_queue.n;
    for (int i = 0; i < n; i++)
        s_order[i] = i;
    s_pos = 0;
    if (s_shuffle && n > 1) {
        for (int i = n - 1; i > 0; i--) {
            int j = rnd() % (i + 1);
            unsigned short t = s_order[i];
            s_order[i] = s_order[j];
            s_order[j] = t;
        }
        if (first >= 0 && first < n) {
            for (int i = 0; i < n; i++)
                if (s_order[i] == first) {
                    s_order[i] = s_order[0];
                    s_order[0] = first;
                    break;
                }
        }
    } else if (first >= 0 && first < n) {
        s_pos = first;
    }
}

static void song_path(int queue_index, char *out, int size)
{
    if (s_queue.path) /* a playlist: the songs are whole paths */
        snprintf(out, size, "%s", s_queue.path[queue_index]);
    else
        snprintf(out, size, "%s/%s", s_queue.dir, s_queue.name[queue_index]);
}

/* the place after `pos` going `step` (1 or -1), -1 = there is none: at the end of the folder it goes round when it repeats all (a shuffled folder is shuffled again for the next round) */
static int step_pos(int pos, int step)
{
    int n = s_queue.n, p = pos + step;
    if (n <= 0)
        return -1;
    if (p >= n) {
        if (s_repeat != MUSIC_REPEAT_ALL)
            return -1;
        build_order(-1);
        return 0;
    }
    if (p < 0)
        return s_repeat == MUSIC_REPEAT_ALL ? n - 1 : -1;
    return p;
}

/* Starts the song at place `pos` of the order; a file that cannot be played is skipped, going on in the direction `step` (1 = on, -1 = back, for the button that goes to the song before). */
static void start_at(int pos, int step)
{
    int n = s_queue.n;
    for (int tries = 0; tries < n && pos >= 0 && pos < n; tries++) {
        if (s_quit || (tries > 0 && command_waiting()))
            break; /* psp5 is closing, or the user chose something else */
        char path[256];
        song_path(s_order[pos], path, sizeof(path));
        if (open_track(path) == 0) {
            s_pos = pos;
            s_state = MUSIC_PLAYING;
            return;
        }
        if (s_once)
            break; /* (a song of the File Manager that cannot be played: no other song starts in its place) */
        pos = step_pos(pos, step);
    }
    close_track();
    src_release();
    s_now_valid = 0;
    s_state = MUSIC_STOPPED;
    s_elapsed = s_duration = 0;
}

static void stop_playback(void)
{
    close_track();
    src_release();
    s_now_valid = 0;
    s_state = MUSIC_STOPPED;
    s_elapsed = s_duration = 0;
}

/* the song after (dir = 1) or before (dir = -1) this one, -1 = there is none (the end of the folder when it does not repeat) */
static int neighbour(int dir)
{
    return step_pos(s_pos, dir);
}

static void go_next(void)
{
    int p = neighbour(1);
    if (p >= 0)
        start_at(p, 1);
    else
        stop_playback();
}

/* the song is over by itself: the same again when it repeats, else the next */
static void song_over(void)
{
    if (s_repeat == MUSIC_REPEAT_ONE)
        start_at(s_pos, 1);
    else if (s_once)
        stop_playback(); /* (started from the File Manager: no next song of its own accord) */
    else
        go_next();
}

static void handle_command(int cmd, int arg)
{
    switch (cmd) {
    case CMD_LOAD: { /* the folder the screen has made ready; arg = the song to start with */
        lock();
        if (s_stage_ready) {
            queue_free(&s_queue);
            s_queue = s_stage;
            s_stage.name = NULL;
            s_stage.path = NULL;
            s_stage.n = 0;
            s_stage_ready = 0;
        }
        unlock();
        snprintf(s_dir_pub, sizeof(s_dir_pub), "%s", s_queue.dir);
        build_order(arg);
        start_at(s_pos, 1);
        break;
    }
    case CMD_PAUSE:
        if (s_state == MUSIC_PLAYING)
            s_state = MUSIC_PAUSED;
        else if (s_state == MUSIC_PAUSED)
            s_state = MUSIC_PLAYING;
        break;
    case CMD_STOP:
        stop_playback();
        break;
    case CMD_SLEEP: /* the sleep timer is set (arg minutes from now) or taken away (0) */
        s_sleep_end = arg > 0 ? sceKernelGetSystemTimeWide() + (long long)arg * 60 * 1000000LL : 0;
        s_sleep_left = arg > 0 ? arg * 60 : 0;
        break;
    case CMD_NEXT:
        if (s_state != MUSIC_STOPPED)
            go_next();
        break;
    case CMD_PREV:
        if (s_state == MUSIC_STOPPED)
            break;
    {
        int p = s_elapsed > 3.0f ? -1 : neighbour(-1);
        if (p < 0)
            start_at(s_pos, 1);
        else
            start_at(p, -1);
        break;
    }
    case CMD_SEEK: /* arg = milliseconds; past the end = the next song */
        if (s_state != MUSIC_STOPPED && s_codec && s_codec->seek(arg / 1000.0f) < 0)
            song_over();
        else if (s_state != MUSIC_STOPPED && s_codec)
            s_elapsed = s_decoded;
        break;
    case CMD_SHUFFLE: { /* the song that plays goes on, the order changes round it */
        int cur = s_queue.n > 0 && s_pos < s_queue.n ? s_order[s_pos] : -1;
        s_shuffle = arg != 0;
        build_order(cur);
        break;
    }
    }
}

/* the sleep timer: the time is up -> the music stops (also a paused song) and the timer is off; else the seconds left are kept for the screen */
static void sleep_check(void)
{
    if (!s_sleep_end)
        return;
    long long now = sceKernelGetSystemTimeWide();
    if (now >= s_sleep_end) {
        s_sleep_end = 0;
        s_sleep_left = 0;
        if (s_state != MUSIC_STOPPED)
            stop_playback();
        return;
    }
    s_sleep_left = (int)((s_sleep_end - now + 999999) / 1000000);
}

static int player_thread(SceSize args, void *argp)
{
    sceKernelChangeThreadPriority(0, 0x14);
    int failures = 0;
    while (!s_quit) {
        while (s_q_tail != s_q_head) {
            int t = s_q_tail;
            s_in_cmd = 1;
            handle_command(s_q_cmd[t], s_q_arg[t]);
            s_in_cmd = 0;
            s_pace_prev = 0; /* (a start, a jump or a pause took its time: the next block is not counted) */
            s_q_tail = (t + 1) % QUEUE;
            failures = 0;
        }
        sleep_check();
        if (s_state != MUSIC_PLAYING || !s_codec) {
            s_pace_prev = 0;
            sceKernelDelayThread(10000);
            continue;
        }
        int r = play_frame();
        if (r > 0) {
            failures = 0;
            continue;
        }
        /* over, or an error: the next song (after the last: stop) */
        if (r < 0)
            logs_fail(LOG_MUSIC, "A song stopped on a decoder error after %d seconds (a '.%s' file, %d Hz): the next song is started.", (int)s_decoded, kind_of(s_path), s_rate);
        if (r < 0 && ++failures >= (s_queue.n < 8 ? s_queue.n : 8)) {
            logs_fail(LOG_MUSIC, "The music stopped: %d songs in a row could not be played.", failures);
            stop_playback();
            continue;
        }
        song_over();
    }
    close_track();
    src_release();
    return 0;
}

static int push(int cmd, int arg) /* 1 = the command is in the queue */
{
    if (s_thread < 0)
        return 0;
    int h = s_q_head, n = (h + 1) % QUEUE;
    if (n == s_q_tail)
        return 0; /* the queue is full: the command is dropped */
    s_q_cmd[h] = cmd;
    s_q_arg[h] = arg;
    s_q_head = n;
    return 1;
}

/* ---------------------------------------------------------------------- */
/* life cycle and control */

void music_init(void)
{
    if (s_thread >= 0)
        return;
    /* without a given SDK version sceMp3 only accepts 44.1 kHz (48 kHz and the others are refused) */
    if (sceKernelGetCompiledSdkVersion() == 0)
        sceKernelSetCompiledSdkVersion(0x06060010);
    int r = sceUtilityLoadModule(PSP_MODULE_AV_AVCODEC);
    s_loaded_avcodec = r >= 0;
    if (r < 0 && (u32)r != ALREADY_LOADED && (u32)r != ALREADY_LOADED2)
        return;
    r = sceUtilityLoadModule(PSP_MODULE_AV_MP3);
    s_loaded_mp3 = r >= 0;
    if (r < 0 && (u32)r != ALREADY_LOADED && (u32)r != ALREADY_LOADED2) {
        if (s_loaded_avcodec)
            sceUtilityUnloadModule(PSP_MODULE_AV_AVCODEC);
        s_loaded_avcodec = 0;
        return;
    }
    if (sceMp3InitResource() < 0) {
        if (s_loaded_mp3)
            sceUtilityUnloadModule(PSP_MODULE_AV_MP3);
        if (s_loaded_avcodec)
            sceUtilityUnloadModule(PSP_MODULE_AV_AVCODEC);
        s_loaded_mp3 = s_loaded_avcodec = 0;
        return;
    }
    s_ready = 1;
    r = sceUtilityLoadModule(PSP_MODULE_AV_ATRAC3PLUS); /* ATRAC3 and ATRAC3plus: if it cannot be loaded those files are not offered, the rest is */
    s_loaded_atrac = r >= 0;
    s_atrac_ready = r >= 0 || (u32)r == ALREADY_LOADED || (u32)r == ALREADY_LOADED2;
    s_quit = 0;
    s_q_head = s_q_tail = 0;
    s_sleep_end = 0; /* (no sleep timer after the player was ended and started again) */
    s_sleep_left = 0;
    s_state = MUSIC_STOPPED;
    s_now_valid = 0;
    s_elapsed = s_duration = 0;
    s_lock = sceKernelCreateSema("psp5_music", 0, 1, 1, NULL);
    s_thread = sceKernelCreateThread("psp5_music", player_thread, 0x14, 0x8000, PSP_THREAD_ATTR_USER, NULL);
    if (s_thread >= 0 && sceKernelStartThread(s_thread, 0, NULL) < 0) {
        sceKernelDeleteThread(s_thread);
        s_thread = -1;
    }
}

void music_term(void)
{
    if (s_thread >= 0) {
        s_quit = 1;
        sceKernelWaitThreadEnd(s_thread, NULL);
        sceKernelDeleteThread(s_thread);
        s_thread = -1;
    }
    close_track();
    src_release();
    if (s_ready) {
        sceMp3TermResource();
        s_ready = 0;
    }
    if (s_loaded_atrac)
        sceUtilityUnloadModule(PSP_MODULE_AV_ATRAC3PLUS);
    if (s_loaded_mp3)
        sceUtilityUnloadModule(PSP_MODULE_AV_MP3);
    if (s_loaded_avcodec)
        sceUtilityUnloadModule(PSP_MODULE_AV_AVCODEC);
    s_loaded_atrac = s_loaded_mp3 = s_loaded_avcodec = 0;
    s_atrac_ready = 0;
    queue_free(&s_queue);
    queue_free(&s_stage);
    s_stage_ready = 0;
    if (s_lock >= 0) {
        sceKernelDeleteSema(s_lock);
        s_lock = -1;
    }
    s_dir_pub[0] = 0;
    s_now_valid = 0;
    s_cjk = 0;
    s_gen++;
    s_state = MUSIC_STOPPED;
    s_elapsed = s_duration = 0;
}

static void play_folder(const char *dir, const MusicEntry *entries, int n, int index, int once)
{
    if (s_thread < 0 || !dir || !entries || index < 0 || index >= n || entries[index].dir)
        return;
    int songs = 0, start = 0;
    for (int i = 0; i < n; i++)
        if (!entries[i].dir) {
            if (i == index)
                start = songs;
            songs++;
        }
    if (songs <= 0 || songs > MAX_ENTRIES)
        return;
    char (*names)[QNAME] = malloc((size_t)songs * QNAME);
    if (!names)
        return;
    int k = 0;
    for (int i = 0; i < n; i++)
        if (!entries[i].dir)
            snprintf(names[k++], QNAME, "%s", entries[i].name);
    lock();
    queue_free(&s_stage); /* one that the thread has not taken yet is replaced */
    snprintf(s_stage.dir, sizeof(s_stage.dir), "%s", dir);
    s_stage.name = names;
    s_stage.n = songs;
    s_stage_ready = 1;
    s_once = once;
    unlock();
    push(CMD_LOAD, start);
}

void music_play_folder(const char *dir, const MusicEntry *entries, int n, int index)
{
    play_folder(dir, entries, n, index, 0);
}

void music_play_folder_once(const char *dir, const MusicEntry *entries, int n, int index)
{
    play_folder(dir, entries, n, index, 1);
}

void music_release_once(void)
{
    s_once = 0;
}

/* A playlist: its songs are whole paths, the queue is made like the folder's (the screen makes it ready, the thread takes it). `file` is the playlist file: it stands where the folder
 * stands (music_folder()). */
static void play_list(const char *file, char **paths, int n, int index, int once)
{
    if (s_thread < 0 || !file || !paths || n <= 0 || n > MAX_ENTRIES || index < 0 || index >= n)
        return;
    char **copy = calloc((size_t)n, sizeof(*copy));
    if (!copy)
        return;
    for (int i = 0; i < n; i++) {
        copy[i] = paths[i] ? strdup(paths[i]) : NULL;
        if (!copy[i]) {
            for (int k = 0; k < i; k++)
                free(copy[k]);
            free(copy);
            return;
        }
    }
    lock();
    queue_free(&s_stage); /* one that the thread has not taken yet is replaced */
    snprintf(s_stage.dir, sizeof(s_stage.dir), "%s", file);
    s_stage.path = copy;
    s_stage.n = n;
    s_stage_ready = 1;
    s_once = once;
    unlock();
    push(CMD_LOAD, index);
}

void music_play_list(const char *file, char **paths, int n, int index)
{
    play_list(file, paths, n, index, 0);
}

void music_play_list_once(const char *file, char **paths, int n, int index)
{
    play_list(file, paths, n, index, 1);
}

void music_toggle_pause(void) { push(CMD_PAUSE, 0); }
void music_stop(void)         { push(CMD_STOP, 0); }
void music_next(void)         { push(CMD_NEXT, 0); }
void music_prev(void)         { push(CMD_PREV, 0); }
void music_seek(float sec)    { push(CMD_SEEK, (int)(sec * 1000)); }

void music_set_shuffle(int on)
{
    s_shuffle = on != 0; /* (the thread builds the order again at once: a song that starts before that comes in the old order) */
    push(CMD_SHUFFLE, on != 0);
}

int music_shuffle(void) { return s_shuffle; }

void music_set_repeat(int mode)
{
    s_repeat = mode >= MUSIC_REPEAT_OFF && mode <= MUSIC_REPEAT_ALL ? mode : MUSIC_REPEAT_OFF;
}

int music_repeat(void) { return s_repeat; }

void music_set_sleep(int minutes)
{
    minutes = minutes > 1440 ? 1440 : minutes > 0 ? minutes : 0;
    /* The thread takes the command a moment later (after the block of audio it is busy with), and it counts from then on. The time left is set here at once, so that the screen that asks for it
     * (the row of the "..." popup) shows the time that was chosen at once and not "Off" for a few frames. Only for a command that is in the queue: without a thread, or with a full queue, there is no timer. */
    if (push(CMD_SLEEP, minutes))
        s_sleep_left = minutes * 60;
}

int music_sleep_left(void) { return s_sleep_left; }

/* The equalizer of the player: 0 = off, 1 = Heavy, 2 = Pops, 3 = Jazz, 4 = Unique (equalizer.h). It changes the sound from the next block on, also in the middle of a song. */
void music_set_equalizer(int mode)
{
    s_eq_mode = mode >= 0 && mode < EQ_PRESETS ? mode : 0;
}

int music_equalizer(void) { return s_eq_mode; }

int music_generation(void) { return s_gen; }
int music_needs_cjk(void)  { return s_cjk; }
int music_state(void)      { return s_state; }
float music_elapsed(void)  { return s_elapsed; }
float music_duration(void) { return s_duration; }
const char *music_folder(void) { return s_dir_pub; }

int music_track(Track *out)
{
    for (int tries = 0; tries < 4; tries++) {
        int seq = s_now_seq;
        if (seq & 1)
            continue;
        if (!s_now_valid)
            return 0;
        *out = s_now;
        if (seq == s_now_seq)
            return 1; /* nothing was written while it was copied */
    }
    return 0;
}

int music_is_playing_path(const char *path)
{
    if (s_state == MUSIC_STOPPED || !s_now_valid || !path)
        return 0;
    Track t;
    if (!music_track(&t))
        return 0;
    return !strcmp(path, t.path);
}

int music_is_playing_file(const char *dir, const char *name)
{
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return music_is_playing_path(path);
}
