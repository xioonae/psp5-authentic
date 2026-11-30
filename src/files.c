/* psp5 – made by Mille Weber */
/* Filhanteraren, i samma stil som inställningarna: temats bakgrund, en lista med mapparna
 * först och en tunn ljus ram runt det valda, och en liten alternativmeny (△, eller ✕ på en fil).
 * Kopiering, flytt och radering körs i en egen tråd med förloppsstapel och går att avbryta.
 * Namn skrivs med PSP:ns eget tangentbord. Bara ms0: och ef0: (PSP Go) – aldrig flash0. */
#include <pspkernel.h>
#include <pspctrl.h>
#include <psputility.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "files.h"
#include "kbd.h"
#include "media.h"
#include "music.h"
#include "playlist.h"
#include "imageview.h"
#include "videoplay.h"
#include "logs.h"
#include "textedit.h"
#include "textbuf.h"
#include "controls.h"
#include "gfx.h"
#include "lang.h"
#include "sound.h"
#include "system.h"
#include "theme.h"
#include "osd.h"
#include "power.h"
#include "popup.h"
#include "look.h"
#include "unpack.h"

#define LIST_X   24.0f
#define LIST_W   432.0f
#define LIST_TOP 62.0f
#define ROW_H    24.0f
#define ROWS     7
#define MENU_W      200.0f
#define MENU_ITEM_H POPUP_ITEM
#define MENU_EDGE   POPUP_EDGE
#define MAX_PATH 512
#define MAX_CLIP 64          /* shortcut: högst 64 markerade objekt åt gången – höj om det inte räcker */
#define COPY_BUF (128 * 1024)
#define NAME_MAX_BYTES 255   /* a FAT name has at most 255 characters (UTF-16): 255 bytes is the safe side of it, UTF-8 never has fewer bytes than UTF-16 has units */

#ifndef FIO_CST_CT /* what sceIoChstat is told to change: the times (pspiofilemgr_stat.h) */
#define FIO_CST_CT 0x0008
#define FIO_CST_AT 0x0010
#define FIO_CST_MT 0x0020
#endif

#define TEXT_MAIN RGBA(238, 238, 242, 255)
#define TEXT_DIM  RGBA(160, 162, 172, 255)
#define LIGHT     RGBA(236, 236, 240, 255)
#define DARK      RGBA(20, 20, 26, 255)

enum { KIND_FILE, KIND_DIR, KIND_DEVICE };

typedef struct {
    char name[256];  /* filnamnet (enhet: "ms0:/") */
    char shown[96];  /* namnet kortat för listan */
    char size[24];   /* storlek (enhet: ledigt utrymme) */
    u64 bytes;
    u8 kind, marked;
} FileEntry;

/* --- listan --- */
static char s_path[MAX_PATH]; /* "" = enhetslistan, annars t.ex. "ms0:/PSP/GAME" */
static FileEntry *s_items;
static int s_count, s_sel, s_top;
static int s_pl;              /* 1 = a playlist is open like a folder: s_path is the playlist file, the lines are its songs, s_pl_path their whole paths (s_count of them): only ✕ (play) and ○ (back) work */
static char **s_pl_path;
static float s_scroll, s_time, s_open;
static int s_repeat_dir;
static float s_repeat_timer;
static char s_toast[96];
static float s_toast_time;
static int s_pick;            /* 1 = a place to choose a plugin (files_open_pick): see files.h */
static char s_picked[512];    /* the file that was chosen, or "" */
static char s_name_cur[256];  /* the name of the highlighted row, and how long it has been that (a name that does not fit scrolls) */
static float s_name_t;
static u64 s_free, s_total;   /* enheten som visas */
static const char *s_devs[2];
static int s_ndev;

/* --- what ✕ opened: a video or a picture in its viewer, or a text file in the text editor (✕ on a song starts it) --- */
static ImageView *s_iv;
static VideoPlayer *s_vp;
static MusicEntry *s_mfiles;     /* the videos or pictures of the folder, the lines the viewer steps through (they stay while it is open) */
static const char **s_vpaths;    /* the videos of an open playlist: their whole paths (the strings are s_pl_path's: the playlist stays as it is while the player is open) */
static TextEdit *s_te;
static int s_asleep;             /* the PSP sleeps (files_sleep): a video that plays is paused */

/* --- urklipp --- */
static char *s_clip[MAX_CLIP];
static int s_clip_n, s_clip_move;

/* --- meny --- */
enum { M_NONE, M_OPTIONS, M_DELETE, M_PLAYLIST, M_ARCHIVE, M_CREATE };
enum { A_PASTE, A_COPY, A_MOVE, A_RENAME, A_DELETE, A_NEWDIR, A_DELETE_YES, A_CANCEL, A_PL_OPEN, A_PL_EDIT, A_NEWTXT, A_CREATE_YES, A_X_HERE, A_X_ROOT };
static int s_menu, s_menu_sel, s_menu_n, s_menu_act[8];
static float s_menu_anim;
static int s_menu_ask;       /* the open (or fading) popup is a question (the delete question, or the one about a new text file) */
static char s_arch[MAX_PATH];   /* the archive that the popup of M_ARCHIVE is about */
static char s_new_name[256];    /* the name of the text file that the question of M_CREATE is about, with its ".txt" */
static char s_ask_lines[4][96]; /* the question, wrapped */
static int s_ask_n;
static char s_ask_sub[24];   /* size of the one file that goes, else empty */

/* --- arbetstråden --- */
enum { OP_COPY, OP_MOVE, OP_DELETE, OP_EXTRACT };
enum { R_OK, R_FAILED, R_NO_SPACE, R_CANCELLED, R_NOT_DELETED, R_INTO_ITSELF, R_BAD_ARCHIVE, R_X_PARTIAL }; /* R_NOT_DELETED: moved to another card, but the original could not all be removed */
/* What can be done when a name is taken in the place where a file or a folder is to go (the question of the screen; the worker waits for it). CF_REPLACE is
 * the choice that the screen calls Overwrite. */
enum { CF_REPLACE, CF_SKIP, CF_MERGE, CF_RENAME, CF_CANCEL, CF_NONE = -1 };
static struct {
    SceUID thread;
    volatile int running, cancel, result;
    int op, n;
    char *src[MAX_CLIP];
    char dest[MAX_PATH];
    volatile u64 done, total; /* byte (kopiera/flytta) eller objekt (radera) */
    char current[128];
    unsigned char *buf;
    int idx;                      /* the item of the list that is being handled */
    int partial;                  /* something was copied to another card and its original could not be removed */
    /* a name that is taken: the worker writes what it needs the screen to ask and sets ask = 1, then waits; the screen answers and sets ask = 2 */
    volatile int ask, answer, answer_all;
    char ask_name[256], ask_dir[MAX_PATH], answer_name[256];
    int ask_src_dir, ask_dst_dir, ask_same, ask_more;
    int all_dd, all_other;        /* an answer given "for all": one for a folder onto a folder, one for the rest (CF_NONE = ask) */
    char made[256];               /* an extraction: the name of the folder that it made (it is the highlighted row afterwards) */
    int x_kind, x_skipped, x_damaged, x_files; /* an extraction: the kind of archive, and what the unpacking left out, took away again and made (for the log) */
} W = { .thread = -1 };

/* --- the question about a name that is taken (the worker waits for it) --- */
static int s_cf;                          /* 1 = the question is open */
static int s_cf_sel, s_cf_n, s_cf_act[5];
static int s_cf_all, s_cf_show_all;       /* "for all" is on; it is offered at all (more names may be taken) */
static float s_cf_anim;
static char s_cf_name[96], s_cf_lines[2][96];
static int s_cf_nl;

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }
static float smooth(float t) { t = clampf(t, 0, 1); return t * t * (3 - 2 * t); }
static u32 fade(u32 c, float a) { return COLOR_ALPHA(c, (int)(((c >> 24) & 0xFF) * clampf(a, 0, 1))); }

static void toast(const char *msg)
{
    snprintf(s_toast, sizeof(s_toast), "%s", msg);
    s_toast_time = 2.4f;
}

/* ---------------------------------------------------------------------- */
/* sökvägar och enheter */

static void join(char *out, int size, const char *dir, const char *name)
{
    int n = strlen(dir);
    snprintf(out, size, n && dir[n - 1] == '/' ? "%s%s" : "%s/%s", dir, name);
}

static const char *base_name(const char *path)
{
    const char *s = strrchr(path, '/');
    return s && s[1] ? s + 1 : path;
}

/* "ms0:/PSP/GAME" → "ms0:/PSP", "ms0:/PSP" → "ms0:/" */
static void parent_of(char *out, int size, const char *path)
{
    snprintf(out, size, "%s", path);
    char *s = strrchr(out, '/');
    if (s && s > out && s[-1] == ':')
        s[1] = 0;
    else if (s)
        *s = 0;
}

static int same_device(const char *a, const char *b) { return !strncmp(a, b, 4); }

/* path är dir eller ligger i den */
static int is_inside(const char *path, const char *dir)
{
    int n = strlen(dir);
    return !strncmp(path, dir, n) && (path[n] == 0 || path[n] == '/');
}

static int dev_present(const char *root)
{
    SceUID d = sceIoDopen(root);
    if (d < 0)
        return 0;
    sceIoDclose(d);
    return 1;
}

/* Ledigt och totalt utrymme på enheten som path ligger på */
static int dev_space(const char *path, u64 *free_b, u64 *total_b)
{
    char dev[8];
    snprintf(dev, sizeof(dev), "%.4s", path);
    struct { u32 max_clusters, free_clusters, max_sectors, sector_size, sectors_per_cluster; } info;
    void *p = &info;
    if (sceIoDevctl(dev, 0x02425818, &p, sizeof(p), NULL, 0) < 0)
        return 0;
    u64 cluster = (u64)info.sector_size * info.sectors_per_cluster;
    *free_b = (u64)info.free_clusters * cluster;
    *total_b = (u64)info.max_clusters * cluster;
    return 1;
}

/* The free space of a storage is asked of the PSP in a thread of its own: the first time after a start the Memory Stick counts the free clusters of its whole table, and on the maintainer's PSP-1000 that
 * took 1.8 seconds (the PSP-1000 timings: the File Manager opened in 1868 ms the first time, 70 ms the second), during which the screen showed nothing. Now the list is there at once and the bar at the top
 * (and the "free" of a storage in the list of storages) comes when the numbers do; the numbers of the last time are shown meanwhile. The thread only writes the numbers below (a sequence number, odd while
 * it writes, makes the reader take a whole set), so it can go on after the File Manager is closed.
 *
 * No atomic read-modify-write is used (GCC turns __sync_fetch_and_add and the compare-and-swap into `ll` / `sc`; nothing in psp5 had used one before, and the version that did gave a PSP-1000 no start
 * screen at all: whether the Allegrex lacks them is not certain, so psp5 does not use them). Every variable has ONE writer: `asked` the main thread (one more for each question), `served` the thread
 * (the `asked` it read before it counted), `done` the thread (as it ends). There is work while asked != served. A question that comes as the thread is ending is seen by the main thread, which looks every frame (space_poll). */
#define SP_DEVS 3 /* ms0:, ef0: and room for one more name */
static struct {
    char dev[8];
    volatile unsigned asked;  /* the main thread: counts the questions */
    volatile unsigned served; /* the thread: the number of questions that were asked when it began to count */
    volatile unsigned seq;    /* odd: the numbers are being written */
    volatile int known;       /* the numbers are from the PSP */
    u64 free_b, total_b;
} s_sp[SP_DEVS];
static SceUID s_sp_thread = -1;      /* the last thread (the main thread reaps it: a thread that has ended is only freed by the system when it is deleted) */
static volatile int s_sp_done;       /* the thread has nothing more to do and is ending */
static unsigned s_sp_seen[SP_DEVS];  /* the last numbers the screen took */

static int space_slot(const char *path, int make)
{
    char dev[8];
    snprintf(dev, sizeof(dev), "%.4s", path);
    int free_slot = -1;
    for (int i = 0; i < SP_DEVS; i++) {
        if (!strcmp(s_sp[i].dev, dev))
            return i;
        if (!s_sp[i].dev[0] && free_slot < 0)
            free_slot = i;
    }
    if (!make || free_slot < 0)
        return -1;
    snprintf(s_sp[free_slot].dev, sizeof(s_sp[free_slot].dev), "%s", dev);
    return free_slot;
}

static int space_wanted(void)
{
    for (int i = 0; i < SP_DEVS; i++)
        if (s_sp[i].asked != s_sp[i].served)
            return 1;
    return 0;
}

/* asks the PSP for what is wanted (one storage at a time), until nothing is */
static void space_work(void)
{
    for (int i = 0; i < SP_DEVS; i++) {
        unsigned a = s_sp[i].asked;
        if (a == s_sp[i].served)
            continue;
        u64 f = 0, t = 0;
        int ok = dev_space(s_sp[i].dev, &f, &t);
        if (ok) { /* (when the PSP does not answer, the numbers of the last time stay) */
            s_sp[i].seq++; /* odd */
            __sync_synchronize();
            s_sp[i].free_b = f;
            s_sp[i].total_b = t;
            s_sp[i].known = 1;
            __sync_synchronize();
            s_sp[i].seq++;
        }
        s_sp[i].served = a;
        i = -1; /* (and again from the first: a question may have come meanwhile) */
    }
}

static int space_thread(SceSize args, void *argp)
{
    space_work();
    __sync_synchronize();
    s_sp_done = 1;
    return 0;
}

/* starts the thread when there is something to ask and none is at it (the main thread only: every frame, and when a question is asked) */
static void space_kick(void)
{
    if (!space_wanted())
        return;
    if (s_sp_thread >= 0) {
        if (!s_sp_done)
            return; /* it is at it, and looks again before it ends */
        sceKernelWaitThreadEnd(s_sp_thread, NULL);
        sceKernelDeleteThread(s_sp_thread);
        s_sp_thread = -1;
    }
    s_sp_done = 0;
    SceUID th = sceKernelCreateThread("psp5_files_space", space_thread, 0x30, 0x4000, PSP_THREAD_ATTR_USER, NULL);
    if (th >= 0 && sceKernelStartThread(th, 0, NULL) >= 0) {
        s_sp_thread = th;
        return;
    }
    if (th >= 0)
        sceKernelDeleteThread(th);
    space_work(); /* no thread: the PSP is asked here, as it used to be */
}

/* asks for the numbers of the storage `path` (again, when they are known already) */
static void space_ask(const char *path)
{
    int i = space_slot(path, 1);
    if (i < 0)
        return;
    s_sp[i].asked++;
    __sync_synchronize();
    space_kick();
}

/* At the start of psp5: both storages are asked in the background, so that the first count after a start (1.8 to 2.6 s on a PSP-1000, per the PSP-1000 timings) is over before a screen asks for it on the screen's
 * thread: Settings > Storage > Console Storage asked for it itself and stood still for two frames of 1.85 s and 1.76 s (one for each storage), the game information does the same. The PSP keeps the
 * number once it has counted (0.2 ms the next time). A storage that is not there answers with an error at once. */
void files_warm_space(void)
{
    space_ask("ms0:/");
    space_ask("ef0:/");
}

/* the numbers of the storage `path` is on, when there are some; *changed is set when they are new since the last call for this storage */
static int space_get(const char *path, u64 *free_b, u64 *total_b, int *changed)
{
    int i = space_slot(path, 0);
    if (i < 0)
        return 0;
    unsigned a;
    u64 f, t;
    int known;
    do {
        a = s_sp[i].seq;
        __sync_synchronize();
        f = s_sp[i].free_b;
        t = s_sp[i].total_b;
        known = s_sp[i].known;
        __sync_synchronize();
    } while ((a & 1) || a != s_sp[i].seq);
    if (!known)
        return 0;
    *free_b = f;
    *total_b = t;
    if (changed)
        *changed = a != s_sp_seen[i];
    s_sp_seen[i] = a;
    return 1;
}

static void fmt_size(char *out, int size, u64 b)
{
    if (b >= 1024ull * 1024 * 1024)
        snprintf(out, size, "%.1f GB", (float)(b / (1024.0f * 1024.0f)) / 1024.0f);
    else if (b >= 1024 * 1024)
        snprintf(out, size, "%.1f MB", (float)b / (1024.0f * 1024.0f));
    else if (b >= 1024)
        snprintf(out, size, "%u KB", (unsigned)(b / 1024));
    else
        snprintf(out, size, "%u B", (unsigned)b);
}

static int valid_name(const char *s)
{
    size_t n = strlen(s);
    if (!n || n > NAME_MAX_BYTES || !strcmp(s, ".") || !strcmp(s, "..") || strpbrk(s, "\\/:*?\"<>|") || s[n - 1] == '.' || s[n - 1] == ' ')
        return 0; /* (FAT drops a dot or a space at the end of a name: it would not be the name that was typed) */
    for (const char *p = s; *p; p++)
        if ((u8)*p < 0x20 || *p == 0x7F)
            return 0;
    return 1;
}

static int path_exists(const char *path)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    return sceIoGetstat(path, &st) >= 0;
}

/* Läser en mapp (utan . och ..). Antal, <0 = gick inte att öppna. *out frigörs av anroparen. */
static int read_dir(const char *path, FileEntry **out)
{
    *out = NULL;
    SceUID d = sceIoDopen(path);
    if (d < 0)
        return -1;
    FileEntry *list = NULL;
    int n = 0, cap = 0;
    SceIoDirent ent;
    memset(&ent, 0, sizeof(ent));
    while (sceIoDread(d, &ent) > 0) {
        if (strcmp(ent.d_name, ".") && strcmp(ent.d_name, "..")) {
            if (n == cap) {
                cap = cap ? cap * 2 : 32;
                FileEntry *grown = realloc(list, cap * sizeof(*list));
                if (!grown)
                    break;
                list = grown;
            }
            FileEntry *e = &list[n++];
            memset(e, 0, sizeof(*e));
            snprintf(e->name, sizeof(e->name), "%s", ent.d_name);
            e->kind = FIO_S_ISDIR(ent.d_stat.st_mode) ? KIND_DIR : KIND_FILE;
            e->bytes = ent.d_stat.st_size;
        }
        memset(&ent, 0, sizeof(ent));
    }
    sceIoDclose(d);
    *out = list;
    return n;
}

/* ---------------------------------------------------------------------- */
/* arbetstråden: kopiera, flytta, radera */

/* Where the extension of a name begins: the last dot, or the dot of ".tar" in "a.tar.gz"; NULL for a folder, a name with no dot, and ".hidden" */
static const char *name_ext(const char *name, int is_dir)
{
    const char *dot = is_dir ? NULL : strrchr(name, '.');
    if (!dot || dot == name)
        return NULL;
    if (dot - name >= 5 && !strncasecmp(dot - 4, ".tar", 4) && (!strcasecmp(dot, ".gz") || !strcasecmp(dot, ".bz2") || !strcasecmp(dot, ".xz") || !strcasecmp(dot, ".zst")))
        dot -= 4;
    return dot;
}

/* "name (k).ext", with the name cut short (not in the middle of a character) when the whole would be longer than a FAT name can be */
static void numbered_name(char *out, int size, const char *name, int is_dir, int k)
{
    const char *ext = name_ext(name, is_dir);
    int stem = ext ? (int)(ext - name) : (int)strlen(name);
    if (!ext)
        ext = "";
    char tag[16];
    snprintf(tag, sizeof(tag), " (%d)", k);
    int room = NAME_MAX_BYTES - (int)strlen(tag) - (int)strlen(ext);
    if (room < 1)
        room = 1;
    if (stem > room) {
        stem = room;
        while (stem > 0 && ((u8)name[stem] & 0xC0) == 0x80)
            stem--;
    }
    snprintf(out, size, "%.*s%s%s", stem, name, tag, ext);
}

/* A name for `name` in `dir` that is not taken: the name itself, else "name (2)", "name (3)" ... 1 = `out` is
 * free to write to, 0 = every name up to (999) is taken (then nothing may be written: it would overwrite). */
static int unique_dest(char *out, int size, const char *dir, const char *name, int is_dir)
{
    join(out, size, dir, name);
    for (int k = 2; path_exists(out); k++) {
        if (k >= 1000)
            return 0;
        char alt[300];
        numbered_name(alt, sizeof(alt), name, is_dir, k);
        join(out, size, dir, alt);
    }
    return 1;
}

/* A name next to `path` for something that is moved aside for a while: "path.psp5old", "path.psp5old2" ... (0 = none is free) */
static int side_name(char *out, int size, const char *path, const char *suffix)
{
    snprintf(out, size, "%s%s", path, suffix);
    for (int k = 2; path_exists(out); k++) {
        if (k >= 100)
            return 0;
        snprintf(out, size, "%s%s%d", path, suffix, k);
    }
    return 1;
}

/* A rename inside one folder. What the PSP answers is not trusted: the thing must be there under the new name afterwards. */
static int rename_checked(const char *from, const char *to)
{
    if (sceIoRename(from, to) < 0)
        return 0;
    return path_exists(to);
}

/* Moves `src` to `dst` on the same card by renaming it, or says no (the caller copies instead). The PSP's rename may take only the NAME of its
 * second argument and rename the thing where it is (PPSSPP, which copies the PSP, does): then it has been renamed in its own folder under
 * the wrong name and must be put back. A rename that left the thing in two places or in none is no rename. */
static int move_verified(const char *src, const char *dst)
{
    if (sceIoRename(src, dst) < 0)
        return 0;
    if (path_exists(dst) && (!path_exists(src) || !strcasecmp(src, dst)))
        return 1;
    char parent[MAX_PATH], inplace[MAX_PATH];
    parent_of(parent, sizeof(parent), src);
    join(inplace, sizeof(inplace), parent, base_name(dst));
    if (!path_exists(src) && path_exists(inplace))
        sceIoRename(inplace, src); /* (back to its own name, in its own folder: a rename that cannot go wrong that way) */
    return 0;
}

/* The times of a copy are those of the original (the PSP gives a new file the time of now): ✕ after it is closed */
static void keep_times(const char *src, const char *dst)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    if (sceIoGetstat(src, &st) >= 0)
        sceIoChstat(dst, &st, FIO_CST_CT | FIO_CST_AT | FIO_CST_MT);
}

static void tree_size(const char *path, int is_dir, u64 bytes, u64 *total_bytes, u64 *items)
{
    ++*items;
    if (!is_dir) {
        *total_bytes += bytes;
        return;
    }
    FileEntry *list;
    int n = read_dir(path, &list);
    for (int i = 0; i < n; i++) {
        char child[MAX_PATH];
        join(child, sizeof(child), path, list[i].name);
        tree_size(child, list[i].kind == KIND_DIR, list[i].bytes, total_bytes, items);
    }
    free(list);
}

/* The first step that failed in this operation and what the PSP answered (the worker sets them once, the screen's thread reads them when the operation is over, for the log). */
static const char *s_fail_what;
static int s_fail_code;
static int fail_at(int r, const char *what, int code)
{
    if (!s_fail_what) {
        s_fail_what = what;
        s_fail_code = code;
    }
    return r;
}

/* R_NO_SPACE instead of R_FAILED when the card is (nearly) full */
static int write_failed(const char *dst)
{
    u64 free_b, total_b;
    return dev_space(dst, &free_b, &total_b) && free_b < 2 * COPY_BUF ? R_NO_SPACE : R_FAILED;
}

static int copy_file(const char *src, const char *dst)
{
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    u64 free_b, total_b;
    if (sceIoGetstat(src, &st) >= 0 && st.st_size >= 1024 * 1024 && dev_space(dst, &free_b, &total_b) && (u64)st.st_size + 1024 * 1024 > free_b)
        return R_NO_SPACE; /* (a big file that cannot fit is known before a byte is written: what is there already may be replaced or skipped, so the size of everything is not asked at the start) */
    SceUID in = sceIoOpen(src, PSP_O_RDONLY, 0);
    if (in < 0)
        return fail_at(R_FAILED, "opening the file to copy", in);
    SceUID out = sceIoOpen(dst, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (out < 0) {
        sceIoClose(in);
        return fail_at(R_FAILED, "making the new file", out);
    }
    int r = R_OK;
    for (;;) {
        if (W.cancel) {
            r = R_CANCELLED;
            break;
        }
        int got = sceIoRead(in, W.buf, COPY_BUF);
        if (got < 0) {
            r = fail_at(R_FAILED, "reading a file", got);
            break;
        }
        if (got == 0)
            break;
        int put = sceIoWrite(out, W.buf, got);
        if (put != got) {
            r = fail_at(write_failed(dst), "writing a file", put);
            break;
        }
        W.done += got;
    }
    sceIoClose(in);
    sceIoClose(out);
    if (r != R_OK)
        sceIoRemove(dst); /* ingen halv fil kvar */
    else
        keep_times(src, dst);
    return r;
}

static int copy_tree(const char *src, const char *dst, int is_dir)
{
    if (!is_dir)
        return copy_file(src, dst);
    int mk = sceIoMkdir(dst, 0777);
    if (mk < 0)
        return fail_at(R_FAILED, "making a folder", mk);
    FileEntry *list;
    int n = read_dir(src, &list), r = n < 0 ? fail_at(R_FAILED, "reading a folder", n) : R_OK;
    for (int i = 0; i < n && r == R_OK; i++) {
        char s[MAX_PATH], d[MAX_PATH];
        join(s, sizeof(s), src, list[i].name);
        join(d, sizeof(d), dst, list[i].name);
        r = copy_tree(s, d, list[i].kind == KIND_DIR);
    }
    free(list);
    if (r == R_OK)
        keep_times(src, dst); /* (after the files: making them changed the time of the folder) */
    return r;
}

/* flags: DT_COUNT = counted in the progress bar (a delete), otherwise part of a move.
 * DT_FORCE = go on even if the user has cancelled: the clean-up of a half-made copy has to be finished. */
enum { DT_COUNT = 1, DT_FORCE = 2 };

static int delete_tree(const char *path, int is_dir, int flags)
{
    if (W.cancel && !(flags & DT_FORCE))
        return R_CANCELLED;
    int r = R_OK;
    if (is_dir) {
        FileEntry *list;
        int n = read_dir(path, &list);
        for (int i = 0; i < n && r == R_OK; i++) {
            char child[MAX_PATH];
            join(child, sizeof(child), path, list[i].name);
            r = delete_tree(child, list[i].kind == KIND_DIR, flags);
        }
        free(list);
        if (r == R_OK && sceIoRmdir(path) < 0)
            r = R_FAILED;
    } else if (sceIoRemove(path) < 0) {
        r = R_FAILED;
    }
    if (flags & DT_COUNT)
        W.done++;
    return r;
}

/* --- a name that is taken ---
 * What the player may choose, for a file or a folder that is to go where something of that name is already:
 *   Replace  the old one goes (after the new one is there: it is moved aside first and removed when the new one has arrived, put back if it does not)
 *   Skip     the new one is left out
 *   Merge    folder onto folder only: the files go into the folder that is there, and a name taken inside it is asked again
 *   Rename   both stay: the new one gets another name (typed, starting at "name (2)"; with "for all" the next free "name (k)")
 *   Cancel   the whole copy or move stops (what is done stays done)
 * A copy into its own folder has no old one to replace or merge with: it is the thing itself. Only Rename and Cancel. */
static int cf_choices(int src_dir, int dst_dir, int same, int *out, int *sel)
{
    int n = 0;
    if (same) {
        out[n++] = CF_RENAME;
        out[n++] = CF_CANCEL;
        *sel = 0;
        return n;
    }
    out[n++] = CF_REPLACE;
    *sel = n; /* Skip is the one chosen: nothing is lost by a press of ✕ */
    out[n++] = CF_SKIP;
    if (src_dir && dst_dir)
        out[n++] = CF_MERGE;
    out[n++] = CF_RENAME;
    out[n++] = CF_CANCEL;
    return n;
}

/* The worker is at a name that is taken: what to do (CF_*), and in `new_name` the name that was typed ("" = the next free "name (k)"). An answer given for all is used
 * without asking; else the worker waits here until the screen has asked the player (or the player cancelled). */
static int cf_resolve(const char *dir, const char *name, int src_dir, int dst_dir, int same, char *new_name, int size)
{
    new_name[0] = 0;
    int *memo = src_dir && dst_dir ? &W.all_dd : &W.all_other;
    if (*memo != CF_NONE && (!same || *memo == CF_RENAME))
        return *memo;
    snprintf(W.ask_name, sizeof(W.ask_name), "%s", name);
    snprintf(W.ask_dir, sizeof(W.ask_dir), "%s", dir);
    W.ask_src_dir = src_dir;
    W.ask_dst_dir = dst_dir;
    W.ask_same = same;
    W.ask_more = W.n - W.idx > 1 || src_dir; /* (more names may be taken: the question can offer "for all") */
    W.answer = CF_CANCEL;
    W.answer_all = 0;
    W.answer_name[0] = 0;
    W.ask = 1;
    while (W.ask == 1 && !W.cancel)
        sceKernelDelayThread(10000);
    if (W.ask == 1) { /* ○ on the progress panel, or the screen is closing */
        W.ask = 0;
        return CF_CANCEL;
    }
    int c = W.answer;
    W.ask = 0;
    if (W.answer_all && c != CF_CANCEL && (!same || c == CF_RENAME))
        *memo = c;
    snprintf(new_name, size, "%s", W.answer_name);
    return c;
}

static int transfer_item(const char *src, int is_dir, const char *destdir);

/* One thing from `src` to `dst` (nothing of that name is there): a rename on the same card if it works, else a copy and, for a move, a delete of the original. */
static int plain_transfer(const char *src, const char *dst, int is_dir)
{
    if (W.op == OP_MOVE && same_device(src, dst) && move_verified(src, dst))
        return R_OK;
    int r = copy_tree(src, dst, is_dir);
    if (r != R_OK) {
        delete_tree(dst, is_dir, DT_FORCE); /* städa bort det som hann kopieras – också efter ○ */
        return r;
    }
    if (W.op == OP_MOVE) {
        r = delete_tree(src, is_dir, 0);
        if (r == R_FAILED) { /* it is on the other card whole; the original is not all gone: said at the end, the rest goes on */
            W.partial = 1;
            r = R_OK;
        }
    }
    return r;
}

/* Replace: the old one is renamed (next to itself) first, the new one is made, and only then the old one is removed; if the new one does not
 * arrive (full card, a failed read, ○) the old one gets its name back. */
static int replace_item(const char *src, const char *dst, int is_dir, int dst_dir)
{
    char aside[MAX_PATH];
    if (!side_name(aside, sizeof(aside), dst, ".psp5old") || !rename_checked(dst, aside))
        return R_FAILED;
    int r = plain_transfer(src, dst, is_dir);
    if (r == R_OK)
        delete_tree(aside, dst_dir, DT_FORCE);
    else if (!rename_checked(aside, dst))
        r = R_FAILED; /* (it stays where it is, under the other name) */
    return r;
}

/* Merge: what is in the folder `src` goes into the folder `dst`; a name taken inside it is asked again (or answered as for all). A moved folder is
 * removed when it is empty (what was skipped stays in it). Cancelled halfway: what has arrived has arrived, and nothing that was there is touched. */
static int merge_dir(const char *src, const char *dst)
{
    FileEntry *list;
    int n = read_dir(src, &list), r = n < 0 ? R_FAILED : R_OK;
    for (int i = 0; i < n && r == R_OK; i++) {
        char s[MAX_PATH];
        join(s, sizeof(s), src, list[i].name);
        r = transfer_item(s, list[i].kind == KIND_DIR, dst);
    }
    free(list);
    if (r == R_OK && W.op == OP_MOVE)
        sceIoRmdir(src); /* (fails when something was skipped: it stays) */
    return r;
}

/* `src` into the folder `destdir`: as it is when nothing of that name is there, else as the player says */
static int transfer_item(const char *src, int is_dir, const char *destdir)
{
    char dst[MAX_PATH], parent[MAX_PATH], typed[256];
    const char *name = base_name(src);
    join(dst, sizeof(dst), destdir, name);
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    if (sceIoGetstat(dst, &st) < 0)
        return plain_transfer(src, dst, is_dir);
    int dst_dir = FIO_S_ISDIR(st.st_mode) != 0;
    parent_of(parent, sizeof(parent), src);
    int same = !strcasecmp(parent, destdir); /* a copy into the folder it is in: the thing that is "already there" is the thing itself */
    int c = cf_resolve(destdir, name, is_dir, dst_dir, same, typed, sizeof(typed));
    if ((c == CF_REPLACE || c == CF_MERGE) && (same || is_inside(src, dst)))
        return same ? R_CANCELLED : R_INTO_ITSELF; /* never remove or merge the thing into itself or the folder it lies in */
    switch (c) {
    case CF_SKIP: { /* left out: the bar does not wait for it */
        u64 bytes = 0, items = 0;
        SceIoStat ss;
        memset(&ss, 0, sizeof(ss));
        sceIoGetstat(src, &ss);
        tree_size(src, is_dir, ss.st_size, &bytes, &items);
        if (W.op != OP_MOVE || !same_device(src, destdir))
            W.total = W.total > bytes ? W.total - bytes : 0;
        return R_OK;
    }
    case CF_REPLACE:
        return replace_item(src, dst, is_dir, dst_dir);
    case CF_MERGE:
        return merge_dir(src, dst);
    case CF_RENAME: {
        char alt[MAX_PATH];
        if (typed[0])
            join(alt, sizeof(alt), destdir, typed);
        else if (!unique_dest(alt, sizeof(alt), destdir, name, is_dir))
            return R_FAILED;
        return plain_transfer(src, alt, is_dir);
    }
    }
    return R_CANCELLED;
}

/* An extraction (✕ on an archive, then Extract here / Extract to ms0:/): the unpacking tells how far it is, the popup shows it */
static void extract_progress(void *ctx, const char *name, u64 done, u64 total)
{
    (void)ctx;
    W.done = done;
    W.total = total;
    if (name[0])
        snprintf(W.current, sizeof(W.current), "%s", name);
}

/* The archive is W.src[0] and W.dest is the folder that gets a new folder named like the archive (a name that is taken makes "name (2)": nothing that is there is ever replaced). The room is
 * asked first (R_NO_SPACE before anything is made), an archive that cannot be read leaves nothing behind, and one that is stopped leaves what was unpacked (whole files only). */
static int extract_archive(void)
{
    const char *archive = W.src[0];
    int kind = unpack_kind(base_name(archive));
    char folder[256], target[MAX_PATH];
    W.x_kind = kind;
    unpack_folder_name(folder, sizeof(folder), base_name(archive));
    snprintf(W.current, sizeof(W.current), "%s", base_name(archive));
    u64 need = 0, free_b, total_b;
    int nr = unpack_need(archive, kind, &need);
    if (nr == UPR_BAD)
        return R_BAD_ARCHIVE;
    if (nr != UPR_OK)
        return fail_at(R_FAILED, "opening the archive", nr);
    if (need && dev_space(W.dest, &free_b, &total_b) && need + 1024 * 1024 > free_b)
        return R_NO_SPACE;
    if (!unique_dest(target, sizeof(target), W.dest, folder, 1))
        return fail_at(R_FAILED, "no free name for the folder", 0);
    int mk = sceIoMkdir(target, 0777);
    if (mk < 0 || !path_exists(target))
        return fail_at(R_FAILED, "making the folder", mk);
    snprintf(W.made, sizeof(W.made), "%s", base_name(target));
    UnpackJob job;
    memset(&job, 0, sizeof(job));
    job.cancel = &W.cancel;
    job.progress = extract_progress;
    int up = unpack_extract(archive, kind, target, &job);
    W.x_skipped = job.skipped;
    W.x_damaged = job.damaged;
    W.x_files = job.files;
    int r = up == UPR_OK ? R_OK : up == UPR_PARTIAL ? R_X_PARTIAL : up == UPR_CANCELLED ? R_CANCELLED : up == UPR_BAD ? R_BAD_ARCHIVE : fail_at(write_failed(target), "unpacking", job.io_code);
    if (r != R_OK && r != R_X_PARTIAL && !job.files && !job.dirs) {
        sceIoRmdir(target); /* (nothing was made: the empty folder is not left) */
        W.made[0] = 0;
    }
    return r;
}

static int worker(SceSize args, void *argp)
{
    if (W.op == OP_EXTRACT) {
        W.result = extract_archive();
        W.running = 0;
        return 0;
    }
    int is_dir[MAX_CLIP], r = R_OK;
    u64 bytes = 0, items = 0, need = 0;
    for (int i = 0; i < W.n; i++) {
        SceIoStat st;
        memset(&st, 0, sizeof(st));
        if (sceIoGetstat(W.src[i], &st) < 0) {
            is_dir[i] = -1; /* finns inte längre */
            continue;
        }
        is_dir[i] = FIO_S_ISDIR(st.st_mode) != 0;
        /* en flytt på samma enhet är bara ett namnbyte – inget att kopiera */
        if (W.op != OP_MOVE || !same_device(W.src[i], W.dest)) {
            u64 b = 0, it = 0;
            tree_size(W.src[i], is_dir[i], st.st_size, &b, &it);
            bytes += b;
            items += it;
            char taken[MAX_PATH];
            join(taken, sizeof(taken), W.dest, base_name(W.src[i]));
            if (W.op == OP_DELETE || !path_exists(taken))
                need += b; /* (what has a name that is taken may be skipped, merged or replaced: the room it needs is seen file by file) */
        }
    }
    W.total = W.op == OP_DELETE ? items : bytes;
    u64 free_b, total_b;
    if (W.op != OP_DELETE && need && dev_space(W.dest, &free_b, &total_b) && need + 1024 * 1024 > free_b)
        r = R_NO_SPACE;

    for (int i = 0; i < W.n && r == R_OK; i++) {
        W.idx = i;
        if (is_dir[i] < 0)
            continue;
        snprintf(W.current, sizeof(W.current), "%s", base_name(W.src[i]));
        if (W.op == OP_DELETE) {
            r = delete_tree(W.src[i], is_dir[i], DT_COUNT);
            continue;
        }
        char parent[MAX_PATH];
        parent_of(parent, sizeof(parent), W.src[i]);
        if (W.op == OP_MOVE && !strcmp(parent, W.dest))
            continue; /* redan här */
        if (is_dir[i] && is_inside(W.dest, W.src[i])) {
            r = R_INTO_ITSELF; /* en mapp in i sig själv */
            break;
        }
        r = transfer_item(W.src[i], is_dir[i], W.dest);
    }
    W.result = r == R_OK && W.partial ? R_NOT_DELETED : r;
    W.running = 0;
    return 0;
}

static void start_op(int op, char **paths, int n, const char *dest)
{
    W.op = op;
    W.n = 0;
    for (int i = 0; i < n; i++)
        if ((W.src[W.n] = strdup(paths[i])))
            W.n++;
    snprintf(W.dest, sizeof(W.dest), "%s", dest ? dest : "");
    W.done = W.total = 0;
    W.current[0] = 0;
    W.cancel = 0;
    W.result = R_OK;
    s_fail_what = NULL;
    W.idx = W.partial = 0;
    W.made[0] = 0;
    W.x_kind = W.x_skipped = W.x_damaged = W.x_files = 0;
    W.ask = 0;
    W.all_dd = W.all_other = CF_NONE;
    W.buf = op == OP_DELETE || op == OP_EXTRACT ? NULL : malloc(COPY_BUF);
    W.running = 1;
    W.thread = (op == OP_DELETE || op == OP_EXTRACT || W.buf)
                   ? sceKernelCreateThread("psp5_files", worker, 0x28, 0x10000, PSP_THREAD_ATTR_USER, NULL)
                   : -1;
    if (W.thread >= 0)
        logs_step_later(LOG_FILES, op == OP_COPY ? "a copy" : op == OP_MOVE ? "a move" : op == OP_EXTRACT ? "an extraction" : "a delete"); /* (taken away by finish_op) */
    if (W.thread >= 0 && sceKernelStartThread(W.thread, 0, NULL) < 0) {
        sceKernelDeleteThread(W.thread);
        W.thread = -1;
    }
    if (W.thread < 0) { /* ingen tråd: ingenting har ändrats */
        W.running = 0;
        for (int i = 0; i < W.n; i++)
            free(W.src[i]);
        free(W.buf);
        W.buf = NULL;
        logs_fail(LOG_FILES, "A copy, move, delete or extraction could not start: no thread or no memory for the copy buffer.");
        toast(L(S_F_FAILED));
        sound_play(SND_ERROR);
    }
}

static void stop_op(void)
{
    if (W.thread < 0)
        return;
    W.cancel = 1;
    sceKernelWaitThreadEnd(W.thread, NULL);
    sceKernelDeleteThread(W.thread);
    W.thread = -1;
    for (int i = 0; i < W.n; i++)
        free(W.src[i]);
    W.n = 0;
    free(W.buf);
    W.buf = NULL;
}

/* ---------------------------------------------------------------------- */
/* listan */

static int cmp_entry(const void *a, const void *b)
{
    const FileEntry *x = a, *y = b;
    if (x->kind != y->kind)
        return x->kind == KIND_DIR ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

static int marked_count(void)
{
    int n = 0;
    for (int i = 0; i < s_count; i++)
        n += s_items[i].marked;
    return n;
}

/* once a frame: the numbers of the storage that is shown (the bar at the top), or of the storages in the list of them, when the PSP has given them */
static void space_poll(void)
{
    u64 f, t;
    int changed = 0;
    space_kick(); /* (a question that came as the thread was ending) */
    if (s_path[0]) {
        if (space_get(s_path, &f, &t, &changed) && changed) {
            s_free = f;
            s_total = t;
        }
        return;
    }
    for (int i = 0; i < s_count; i++) {
        FileEntry *e = &s_items[i];
        if (e->kind == KIND_DEVICE && space_get(e->name, &f, &t, &changed) && changed) {
            char num[24];
            fmt_size(num, sizeof(num), f);
            snprintf(e->size, sizeof(e->size), L(S_F_FREE), num);
        }
    }
}

/* Läser in s_path och markerar `select` (namn), eller annars raden `fallback` */
static void load(const char *select, int fallback)
{
    free(s_items);
    s_items = NULL;
    s_count = 0;
    s_free = s_total = 0;
    if (!s_path[0]) {
        s_items = calloc(s_ndev, sizeof(*s_items));
        for (int i = 0; s_items && i < s_ndev; i++) {
            FileEntry *e = &s_items[i];
            snprintf(e->name, sizeof(e->name), "%s", s_devs[i]);
            snprintf(e->shown, sizeof(e->shown), "%s", L(s_devs[i][0] == 'e' ? S_F_INTERNAL : S_F_MS));
            space_ask(e->name); /* (the "free" of it comes when the PSP has counted: space_poll) */
            e->kind = KIND_DEVICE;
            s_count++;
        }
    } else {
        int n = read_dir(s_path, &s_items);
        s_count = n < 0 ? 0 : n;
        if (s_pick) { /* folders, and the plugins (.prx) in them */
            int w = 0;
            for (int i = 0; i < s_count; i++) {
                const char *dot = strrchr(s_items[i].name, '.');
                if (s_items[i].kind == KIND_FILE && (!dot || strcasecmp(dot, ".prx")))
                    continue;
                if (w != i)
                    s_items[w] = s_items[i];
                w++;
            }
            s_count = w;
        }
        if (s_count > 1) /* (an empty folder has no list: qsort must not get a null pointer) */
            qsort(s_items, s_count, sizeof(*s_items), cmp_entry);
        for (int i = 0; i < s_count; i++) {
            FileEntry *e = &s_items[i];
            text_ellipsis(e->shown, sizeof(e->shown), e->name, 0.58f, LIST_W - 130);
            if (e->kind == KIND_FILE)
                fmt_size(e->size, sizeof(e->size), e->bytes);
        }
        space_ask(s_path);
    }
    for (int i = 0; i < SP_DEVS; i++)
        s_sp_seen[i] = ~0u; /* (what is known is taken at once, below, and again when new numbers come) */
    space_poll();
    s_sel = fallback < s_count ? fallback : s_count - 1;
    if (s_sel < 0)
        s_sel = 0;
    for (int i = 0; select && i < s_count; i++)
        if (!strcasecmp(s_items[i].name, select))
            s_sel = i;
    s_top = s_sel - ROWS / 2;
    if (s_top > s_count - ROWS)
        s_top = s_count - ROWS;
    if (s_top < 0)
        s_top = 0;
    s_scroll = s_top;
}

/* the open playlist (if any) is let go; call it before s_count changes */
static void pl_forget(void)
{
    playlist_free(s_pl_path, s_pl ? s_count : 0);
    s_pl_path = NULL;
    s_pl = 0;
}

static void enter(const char *path, const char *select)
{
    pl_forget();
    snprintf(s_path, sizeof(s_path), "%s", path);
    load(select, 0);
}

/* 1 when there is a folder or a list of drives above the one that is shown (go_up does something) */
static int can_go_up(void)
{
    if (!s_path[0])
        return 0;
    return !(s_path[strlen(s_path) - 1] == '/' && s_ndev < 2);
}

/* ○: en nivå upp. 0 = redan överst (stäng). */
static int go_up(void)
{
    if (!can_go_up())
        return 0;
    int at_root = s_path[strlen(s_path) - 1] == '/';
    if (at_root) {
        char dev[8];
        snprintf(dev, sizeof(dev), "%s", s_path);
        enter("", dev);
        return 1;
    }
    char parent[MAX_PATH], child[256];
    snprintf(child, sizeof(child), "%s", base_name(s_path));
    parent_of(parent, sizeof(parent), s_path);
    enter(parent, child);
    return 1;
}

/* Markerade objekt, eller det valda om inget är markerat. Sökvägarna frigörs av anroparen. */
static int targets(char **out)
{
    int n = 0, any = marked_count();
    for (int i = 0; i < s_count && n < MAX_CLIP; i++) {
        if (any ? !s_items[i].marked : i != s_sel)
            continue;
        char p[MAX_PATH];
        join(p, sizeof(p), s_path, s_items[i].name);
        if ((out[n] = strdup(p)))
            n++;
    }
    return n;
}

static void clear_clip(void)
{
    for (int i = 0; i < s_clip_n; i++)
        free(s_clip[i]);
    s_clip_n = 0;
}

/* ---------------------------------------------------------------------- */
/* PSP:ns tangentbord (kbd.c) */

static void draw_scene(void);

/* Visar tangentbordet med `init` ifyllt. 1 = användaren bekräftade (texten i out). */
static int osk_input(const char *desc, const char *init, char *out, int out_size)
{
    return kbd_input(desc, init, out, out_size, 200, 0, draw_scene);
}

/* ---------------------------------------------------------------------- */
/* menyn */

static void add_act(int act) { s_menu_act[s_menu_n++] = act; }

static void ask_build(void);

static void open_menu(int kind)
{
    s_menu = kind;
    s_menu_ask = kind == M_DELETE || kind == M_CREATE;
    s_menu_n = 0;
    s_menu_sel = 0;
    if (kind == M_OPTIONS) {
        if (s_clip_n)
            add_act(A_PASTE);
        if (s_count) {
            add_act(A_COPY);
            add_act(A_MOVE);
            if (marked_count() <= 1)
                add_act(A_RENAME);
            add_act(A_DELETE);
        }
        add_act(A_NEWDIR);
        add_act(A_NEWTXT);
    } else if (kind == M_PLAYLIST) { /* ✕ on a playlist: open it like a folder, or edit it as text */
        add_act(A_PL_OPEN);
        add_act(A_PL_EDIT);
    } else if (kind == M_ARCHIVE) { /* ✕ on an archive: the new folder goes in this folder, or in the root of the card (as the launcher of ARK asks it) */
        add_act(A_X_HERE);
        if (strlen(s_path) > 5) /* ("ms0:/": the root is here already) */
            add_act(A_X_ROOT);
    } else if (kind == M_CREATE) { /* the question about a new text file: its name, with the ".txt", is in the text */
        add_act(A_CREATE_YES);
        add_act(A_CANCEL);
        ask_build();
    } else {
        add_act(A_DELETE_YES);
        add_act(A_CANCEL);
        s_menu_sel = 1; /* Avbryt är förvalt – inget raderas av misstag */
        ask_build();
    }
    sound_play(SND_SELECT);
}

static const char *act_label(int act, char *buf, int size)
{
    switch (act) {
    case A_PASTE:      snprintf(buf, size, "%s (%d)", L(S_F_PASTE), s_clip_n); return buf;
    case A_COPY:       return L(S_F_COPY);
    case A_MOVE:       return L(S_F_MOVE);
    case A_RENAME:     return L(S_F_RENAME);
    case A_DELETE:
    case A_DELETE_YES: return L(S_F_DELETE);
    case A_NEWDIR:     return L(S_F_NEWDIR);
    case A_NEWTXT:     return L(S_F_NEWTXT);
    case A_CREATE_YES: return L(S_F_CREATE);
    case A_X_HERE:     return L(S_F_EXTRACT_HERE);
    case A_X_ROOT: {
        char root[8];
        snprintf(root, sizeof(root), "%.5s", s_path);
        snprintf(buf, size, L(S_F_EXTRACT_TO), root);
        return buf;
    }
    case A_PL_OPEN:    return L(S_F_OPEN);
    case A_PL_EDIT:    return L(S_F_EDIT);
    }
    return L(S_F_CANCEL);
}

/* The delete question, worded like the one on the game and app cards: what goes (the name, or "Delete: 3 items"),
 * that it cannot be undone and, for one file, how big it is. */
static void ask_build(void)
{
    if (s_menu == M_CREATE) { /* Create the text file "notes.txt"? */
        char text[320], shown[96];
        text_ellipsis(shown, sizeof(shown), s_new_name, 0.5f, 150);
        snprintf(text, sizeof(text), L(S_F_NEWTXT_Q), shown);
        s_ask_sub[0] = 0;
        s_ask_n = text_wrap(text, 0.5f, POPUP_ASK_W - 24, s_ask_lines, 4);
        return;
    }
    int n = marked_count();
    const FileEntry *one = n == 0 && s_count ? &s_items[s_sel] : NULL;
    for (int i = 0; n == 1 && i < s_count; i++)
        if (s_items[i].marked)
            one = &s_items[i];
    char text[256], shown[64];
    s_ask_sub[0] = 0;
    if (one) {
        text_ellipsis(shown, sizeof(shown), one->shown, 0.5f, 120);
        snprintf(text, sizeof(text), L(one->kind == KIND_DIR ? S_DEL_DIR : S_DEL_FILE), shown);
        if (one->kind == KIND_FILE)
            snprintf(s_ask_sub, sizeof(s_ask_sub), "%s", one->size);
    } else {
        snprintf(shown, sizeof(shown), L(S_F_ITEMS), n);
        snprintf(text, sizeof(text), "%s: %s.", L(S_F_DELETE), shown);
    }
    snprintf(text + strlen(text), sizeof(text) - strlen(text), " %s", L(S_DEL_FOREVER));
    s_ask_n = text_wrap(text, 0.5f, POPUP_ASK_W - 24, s_ask_lines, 4);
}

/* Rename `old` to `name` in the folder `dir`. RN_EXISTS when something of that name is there (not asked of the PSP: it may replace it without a word), and a change
 * of capitals only (a.txt to A.txt) goes by another name, because FAT sees one name in both. */
enum { RN_OK, RN_BAD, RN_EXISTS, RN_FAILED };
static int rename_item(const char *dir, const char *old, const char *name)
{
    if (!valid_name(name))
        return RN_BAD;
    if (!strcmp(old, name))
        return RN_OK;
    char from[MAX_PATH], to[MAX_PATH];
    join(from, sizeof(from), dir, old);
    join(to, sizeof(to), dir, name);
    if (!strcasecmp(old, name)) {
        char aside[MAX_PATH];
        if (!side_name(aside, sizeof(aside), from, ".psp5tmp") || !rename_checked(from, aside))
            return RN_FAILED;
        if (!rename_checked(aside, to)) {
            rename_checked(aside, from);
            return RN_FAILED;
        }
        return RN_OK;
    }
    if (path_exists(to))
        return RN_EXISTS;
    return rename_checked(from, to) ? RN_OK : RN_FAILED;
}

/* A new folder `name` in `dir` */
static int make_folder(const char *dir, const char *name)
{
    if (!valid_name(name))
        return RN_BAD;
    char path[MAX_PATH];
    join(path, sizeof(path), dir, name);
    if (path_exists(path))
        return RN_EXISTS;
    return sceIoMkdir(path, 0777) >= 0 && path_exists(path) ? RN_OK : RN_FAILED;
}

static void name_problem(int rn)
{
    if (rn == RN_FAILED)
        logs_fail(LOG_FILES, "A rename, a new folder or a new text file was refused by the card (the name was fine and free).");
    toast(L(rn == RN_BAD ? S_F_BAD_NAME : rn == RN_EXISTS ? S_F_EXISTS : S_F_FAILED));
    sound_play(SND_ERROR);
}

static void rename_selected(void)
{
    int idx = s_sel;
    for (int i = 0; i < s_count; i++)
        if (s_items[i].marked)
            idx = i;
    char name[256];
    if (!osk_input(L(S_F_RENAME), s_items[idx].name, name, sizeof(name)) || !strcmp(name, s_items[idx].name))
        return;
    int rn = rename_item(s_path, s_items[idx].name, name);
    if (rn != RN_OK) {
        name_problem(rn);
        return;
    }
    load(name, s_sel);
}

static void new_folder(void)
{
    char name[256];
    if (!osk_input(L(S_F_NEWDIR), L(S_F_NEWDIR), name, sizeof(name)))
        return;
    int rn = make_folder(s_path, name);
    if (rn != RN_OK) {
        name_problem(rn);
        return;
    }
    load(name, s_sel);
}

/* A new empty text file `name` (it has its ".txt") in `dir` */
static int make_text(const char *dir, const char *name)
{
    if (!valid_name(name))
        return RN_BAD;
    char path[MAX_PATH];
    join(path, sizeof(path), dir, name);
    if (path_exists(path))
        return RN_EXISTS;
    SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd < 0)
        return RN_FAILED;
    sceIoClose(fd);
    return path_exists(path) ? RN_OK : RN_FAILED;
}

/* New text file: the keyboard asks for the name, then a question shows the name with its ".txt" at the end and waits for Create or Cancel (a name that is bad or taken is told at once, before it) */
static void new_text(void)
{
    char typed[256], name[300], path[MAX_PATH];
    if (!osk_input(L(S_F_NEWTXT), L(S_F_NEWTXT), typed, sizeof(typed)))
        return;
    char *a = typed;
    while (*a == ' ')
        a++;
    size_t n = strlen(a);
    while (n && a[n - 1] == ' ')
        a[--n] = 0;
    if (!n) {
        name_problem(RN_BAD);
        return;
    }
    snprintf(name, sizeof(name), "%s%s", a, n >= 4 && !strcasecmp(a + n - 4, ".txt") ? "" : ".txt"); /* (a name that has ".txt" already does not get it twice) */
    join(path, sizeof(path), s_path, name);
    if (!valid_name(name)) {
        name_problem(RN_BAD);
        return;
    }
    if (path_exists(path)) {
        name_problem(RN_EXISTS);
        return;
    }
    snprintf(s_new_name, sizeof(s_new_name), "%s", name);
    open_menu(M_CREATE);
}

static void create_text(void)
{
    int rn = make_text(s_path, s_new_name);
    if (rn != RN_OK) {
        name_problem(rn);
        return;
    }
    toast(L(S_F_DONE));
    sound_play(SND_SELECT);
    load(s_new_name, s_sel); /* (the new file is the highlighted row) */
}

/* ---------------------------------------------------------------------- */
/* ✕ on a file: it is opened by what it is */

static void close_viewer(void)
{
    if (s_iv)
        imageview_close(s_iv);
    if (s_vp)
        videoplay_close(s_vp);
    s_iv = NULL;
    s_vp = NULL;
    free(s_mfiles);
    s_mfiles = NULL;
    free(s_vpaths);
    s_vpaths = NULL;
}

/* the videos (or the pictures) of this folder are the lines the viewer steps through with L and R; the chosen file is the first one shown */
static void open_viewer(const FileEntry *e, int video)
{
    int n = 0, idx = -1;
    free(s_mfiles);
    s_mfiles = s_count > 0 ? malloc((size_t)s_count * sizeof(MusicEntry)) : NULL;
    for (int i = 0; s_mfiles && i < s_count; i++) {
        const FileEntry *f = &s_items[i];
        if (f->kind != KIND_FILE || !(video ? media_is_video(f->name) : media_is_image(f->name)) || strlen(f->name) >= sizeof(s_mfiles[0].name))
            continue;
        snprintf(s_mfiles[n].name, sizeof(s_mfiles[n].name), "%s", f->name);
        s_mfiles[n].dir = 0;
        if (f == e)
            idx = n;
        n++;
    }
    if (idx >= 0) {
        if (video)
            s_vp = videoplay_open(s_path, s_mfiles, n, idx);
        else
            s_iv = imageview_open(s_path, s_mfiles, n, idx);
    }
    if (!s_iv && !s_vp) {
        free(s_mfiles);
        s_mfiles = NULL;
        logs_fail(video ? LOG_VIDEO : LOG_PICTURE, "%s could not be opened from the File Manager: no memory for the %s.", video ? "A video" : "A picture", video ? "player" : "viewer");
        toast(L(video ? S_VID_CANT : S_IMG_CANT));
        sound_play(SND_ERROR);
        return;
    }
    sound_play(SND_SELECT);
}

/* a song starts, and the songs of this folder after it (the player of the sound button has the controls) */
static void play_song(const FileEntry *e)
{
    MusicEntry *list = s_count > 0 ? malloc((size_t)s_count * sizeof(MusicEntry)) : NULL;
    int n = 0, idx = -1;
    for (int i = 0; list && i < s_count; i++) {
        const FileEntry *f = &s_items[i];
        if (f->kind != KIND_FILE || !music_supported(f->name) || media_is_video(f->name) || strlen(f->name) >= sizeof(list[0].name))
            continue;
        snprintf(list[n].name, sizeof(list[n].name), "%s", f->name);
        list[n].dir = 0;
        if (f == e)
            idx = n;
        n++;
    }
    if (idx < 0) {
        free(list);
        toast(L(S_TE_CANT));
        sound_play(SND_ERROR);
        return;
    }
    music_play_folder_once(s_path, list, n, idx); /* (it keeps its own copy of the names; the song plays to its end and the music stops, unless the player popup of the sound button is opened) */
    free(list);
    char msg[160], shown[96];
    text_ellipsis(shown, sizeof(shown), e->shown, 0.5f, 220);
    snprintf(msg, sizeof(msg), L(S_F_PLAYING), shown);
    toast(msg);
    sound_play(SND_SELECT);
}

/* what an open playlist lists here: its songs and its videos (the Music screen keeps the songs, the Videos screen the videos) */
static int track_ok(const char *name)
{
    return media_is_song(name) || media_is_video(name);
}

/* The playlist `file` is opened like a folder: its songs and videos are the lines (their names), and their whole paths are kept for the player. 0 when the file cannot be read (nothing changes then). */
static int enter_playlist(const char *file)
{
    char **paths = NULL;
    int n = playlist_load(file, track_ok, path_exists, &paths);
    if (n < 0)
        return 0;
    FileEntry *items = n > 0 ? calloc((size_t)n, sizeof(*items)) : NULL;
    if (n > 0 && !items) {
        playlist_free(paths, n);
        return 0;
    }
    for (int i = 0; i < n; i++) {
        FileEntry *e = &items[i];
        snprintf(e->name, sizeof(e->name), "%s", base_name(paths[i]));
        text_ellipsis(e->shown, sizeof(e->shown), e->name, 0.58f, LIST_W - 130);
        e->kind = KIND_FILE;
    }
    pl_forget();
    free(s_items);
    s_items = items;
    s_count = n;
    s_pl = 1;
    s_pl_path = paths;
    snprintf(s_path, sizeof(s_path), "%s", file);
    s_sel = s_top = 0;
    s_scroll = 0;
    return 1;
}

/* ✕ on a video of the open playlist: the video player, with the videos of the playlist (L and R go to the one before and after among them) */
static void open_list_video(void)
{
    int n = 0, idx = -1;
    free(s_mfiles);
    free(s_vpaths);
    s_mfiles = malloc((size_t)s_count * sizeof(MusicEntry));
    s_vpaths = malloc((size_t)s_count * sizeof(*s_vpaths));
    for (int i = 0; s_mfiles && s_vpaths && i < s_count; i++) {
        if (!media_is_video(s_items[i].name) || strlen(s_items[i].name) >= sizeof(s_mfiles[0].name))
            continue;
        snprintf(s_mfiles[n].name, sizeof(s_mfiles[n].name), "%s", s_items[i].name);
        s_mfiles[n].dir = 0;
        s_vpaths[n] = s_pl_path[i];
        if (i == s_sel)
            idx = n;
        n++;
    }
    if (idx >= 0)
        s_vp = videoplay_open_list(s_mfiles, s_vpaths, n, idx);
    if (!s_vp) {
        free(s_mfiles);
        s_mfiles = NULL;
        free(s_vpaths);
        s_vpaths = NULL;
        logs_fail(LOG_VIDEO, "A video of a playlist could not be opened from the File Manager: no memory for the player.");
        toast(L(S_VID_CANT));
        sound_play(SND_ERROR);
        return;
    }
    sound_play(SND_SELECT);
}

/* ✕ on a song or a video of the open playlist. A song plays and the player has the controls, as for a song of a folder (it plays to its end and the music stops, unless the player popup of the sound button
 * is opened); the songs of the playlist are what follows it. A video opens the video player. A playlist with both: each kind goes by its own. */
static void play_list_item(void)
{
    if (!s_pl || !s_pl_path || s_sel < 0 || s_sel >= s_count)
        return;
    if (media_is_video(s_items[s_sel].name)) {
        open_list_video();
        return;
    }
    char **songs = malloc((size_t)s_count * sizeof(*songs));
    int ns = 0, idx = -1;
    for (int i = 0; songs && i < s_count; i++) {
        if (!media_is_song(s_items[i].name))
            continue;
        if (i == s_sel)
            idx = ns;
        songs[ns++] = s_pl_path[i];
    }
    if (idx < 0) {
        free(songs);
        toast(L(S_TE_CANT));
        sound_play(SND_ERROR);
        return;
    }
    music_play_list_once(s_path, songs, ns, idx);
    free(songs); /* (the player has its own copies) */
    char msg[160], shown[96];
    text_ellipsis(shown, sizeof(shown), s_items[s_sel].shown, 0.5f, 220);
    snprintf(msg, sizeof(msg), L(S_F_PLAYING), shown);
    toast(msg);
    sound_play(SND_SELECT);
}

static void start_text(const char *path)
{
    StrId why = S_TE_CANT;
    s_te = textedit_open(path, &why);
    if (!s_te) {
        toast(L(why));
        sound_play(SND_ERROR);
        return;
    }
    sound_play(SND_SELECT);
}

/* A file that has no formatting is opened in the text editor: it can be changed when it is UTF-8 text with lines of at most 1000 bytes, and is only read when not (it says so). A file that is
 * not text is not opened. */
static void open_text(const FileEntry *e)
{
    char path[MAX_PATH];
    join(path, sizeof(path), s_path, e->name);
    SceIoStat st;
    memset(&st, 0, sizeof(st));
    if (sceIoGetstat(path, &st) >= 0 && st.st_size > TB_MAX_FILE) {
        toast(L(S_TE_TOO_BIG));
        sound_play(SND_ERROR);
        return;
    }
    int k = textedit_sniff_file(path);
    if (k < 0 || k == TB_BINARY) {
        toast(L(S_TE_CANT));
        sound_play(SND_ERROR);
        return;
    }
    start_text(path);
}

static void open_file(const FileEntry *e)
{
    if (media_is_video(e->name))
        open_viewer(e, 1);
    else if (media_is_image(e->name))
        open_viewer(e, 0);
    else if (playlist_is_name(e->name))
        open_menu(M_PLAYLIST); /* Open (like a folder) or Edit (as text) */
    else if (unpack_kind(e->name) == UP_ARK) { /* .rar and .7z: only ARK's own launcher can unpack them */
        toast(L(S_F_X_NOT_SUPPORTED));
        sound_play(SND_ERROR);
    } else if (unpack_kind(e->name) != UP_NONE) { /* .zip, .tar, .tar.gz, .tgz, .gz: where is it to be unpacked? */
        join(s_arch, sizeof(s_arch), s_path, e->name);
        open_menu(M_ARCHIVE);
    } else if (music_supported(e->name))
        play_song(e);
    else
        open_text(e);
}

static void close_text(void)
{
    int saved = textedit_saved(s_te);
    textedit_close(s_te);
    s_te = NULL;
    if (saved) { /* its size is another now */
        char keep[256] = "";
        if (s_count)
            snprintf(keep, sizeof(keep), "%s", s_items[s_sel].name);
        load(keep, s_sel);
    }
}

static void run_act(int act)
{
    char *paths[MAX_CLIP];
    int n;
    s_menu = M_NONE;
    switch (act) {
    case A_PL_OPEN:
        if (s_count && playlist_is_name(s_items[s_sel].name)) {
            char file[MAX_PATH];
            join(file, sizeof(file), s_path, s_items[s_sel].name);
            if (enter_playlist(file)) {
                sound_play(SND_SELECT);
            } else {
                toast(L(S_TE_CANT));
                sound_play(SND_ERROR);
            }
        }
        break;
    case A_PL_EDIT:
        if (s_count && playlist_is_name(s_items[s_sel].name))
            open_text(&s_items[s_sel]);
        break;
    case A_COPY:
    case A_MOVE:
        clear_clip();
        s_clip_n = targets(s_clip);
        s_clip_move = act == A_MOVE;
        for (int i = 0; i < s_count; i++)
            s_items[i].marked = 0;
        sound_play(SND_SELECT);
        break;
    case A_PASTE:
        start_op(s_clip_move ? OP_MOVE : OP_COPY, s_clip, s_clip_n, s_path);
        break;
    case A_RENAME:
        rename_selected();
        break;
    case A_NEWDIR:
        new_folder();
        break;
    case A_NEWTXT:
        new_text();
        break;
    case A_CREATE_YES:
        create_text();
        break;
    case A_X_HERE:
    case A_X_ROOT: {
        char *one[1] = { s_arch }, dest[MAX_PATH];
        snprintf(dest, sizeof(dest), act == A_X_ROOT ? "%.5s" : "%s", s_path); /* (the root of the card, "ms0:/", or this folder) */
        start_op(OP_EXTRACT, one, 1, dest);
        break;
    }
    case A_DELETE:
        open_menu(M_DELETE);
        break;
    case A_DELETE_YES:
        n = targets(paths);
        start_op(OP_DELETE, paths, n, NULL);
        for (int i = 0; i < n; i++)
            free(paths[i]);
        break;
    default:
        sound_play(SND_BACK);
        break;
    }
}

/* ---------------------------------------------------------------------- */
/* styrning */

static int vertical(const UiInput *in, float dt)
{
    int dir = ((in->held & PSP_CTRL_UP) || in->ly < 40) ? -1 : ((in->held & PSP_CTRL_DOWN) || in->ly > 215) ? 1 : 0;
    if (!dir) {
        s_repeat_dir = 0;
        return 0;
    }
    if (dir != s_repeat_dir) {
        s_repeat_dir = dir;
        s_repeat_timer = 0.32f;
        return dir;
    }
    s_repeat_timer -= dt;
    if (s_repeat_timer > 0)
        return 0;
    s_repeat_timer += 0.07f;
    return dir;
}

static StrId cf_label_id(int act)
{
    return act == CF_REPLACE ? S_F_CF_REPLACE : act == CF_SKIP ? S_F_CF_SKIP : act == CF_MERGE ? S_F_CF_MERGE : act == CF_RENAME ? S_F_RENAME : S_F_CANCEL;
}

/* The question is opened for the name the worker is waiting at */
static void cf_build(void)
{
    s_cf_n = cf_choices(W.ask_src_dir, W.ask_dst_dir, W.ask_same, s_cf_act, &s_cf_sel);
    s_cf_show_all = W.ask_more;
    s_cf_all = 0;
    text_ellipsis(s_cf_name, sizeof(s_cf_name), W.ask_name, 0.58f, POPUP_ASK_W - 24);
    s_cf_nl = text_wrap(L(W.ask_dst_dir ? S_F_CF_DIR : S_F_CF_FILE), 0.5f, POPUP_ASK_W - 24, s_cf_lines, 2);
}

static void cf_answer(int choice, const char *name)
{
    W.answer = choice;
    W.answer_all = s_cf_show_all && s_cf_all;
    snprintf(W.answer_name, sizeof(W.answer_name), "%s", name);
    s_cf = 0;
    W.ask = 2; /* (last: the worker reads the answer when it sees this) */
}

/* The question: ↑ ↓ choose, ✕ answers, △ turns "for all" on and off, ○ cancels the whole copy or move. Rename asks for the name first (it starts at "name (2)")
 * unless "for all" is on: then the worker takes the next free name each time. */
static void cf_update(const UiInput *in, int move)
{
    if (!s_cf) {
        cf_build();
        s_cf = 1;
    }
    if (move) {
        int next = (int)clampf(s_cf_sel + move, 0, s_cf_n - 1);
        if (next != s_cf_sel)
            sound_play(SND_MOVE);
        s_cf_sel = next;
    }
    if ((in->pressed & PSP_CTRL_TRIANGLE) && s_cf_show_all) {
        s_cf_all ^= 1;
        sound_play(SND_SELECT);
    }
    if (in->pressed & PSP_CTRL_CROSS) {
        int act = s_cf_act[s_cf_sel];
        if (act == CF_RENAME && !(s_cf_show_all && s_cf_all)) {
            char alt[MAX_PATH], full[MAX_PATH], typed[256];
            if (!unique_dest(alt, sizeof(alt), W.ask_dir, W.ask_name, W.ask_src_dir))
                snprintf(alt, sizeof(alt), "%s", W.ask_name);
            if (!osk_input(L(S_F_RENAME), base_name(alt), typed, sizeof(typed)))
                return; /* the keyboard was closed: back to the question */
            join(full, sizeof(full), W.ask_dir, typed);
            if (!valid_name(typed)) {
                name_problem(RN_BAD);
                return;
            }
            if (path_exists(full)) {
                name_problem(RN_EXISTS);
                return;
            }
            sound_play(SND_SELECT);
            cf_answer(CF_RENAME, typed);
            return;
        }
        sound_play(act == CF_CANCEL ? SND_BACK : SND_SELECT);
        cf_answer(act, "");
    } else if (in->pressed & PSP_CTRL_CIRCLE) {
        sound_play(SND_BACK);
        cf_answer(CF_CANCEL, "");
    }
}

static void open_list(int pick)
{
    s_pick = pick;
    s_picked[0] = 0;
    s_ndev = 0;
    int ef = dev_present("ef0:/"); /* the internal storage: shown when it can be opened, on no other condition */
    /* ARK can point ms0: at the internal storage: that is one storage, listed once and by its real name, ef0: (the game scan and the plugins do the same) */
    if (dev_present("ms0:/") && !(ef && sys_ms_is_ef()))
        s_devs[s_ndev++] = "ms0:/";
    if (ef)
        s_devs[s_ndev++] = "ef0:/";
    s_open = s_menu_anim = s_toast_time = s_cf_anim = 0;
    s_cf = 0;
    s_menu = M_NONE;
    s_repeat_dir = 0;
    enter(s_ndev == 1 ? s_devs[0] : "", NULL);
}

void files_open(void)
{
    open_list(0);
}

void files_open_pick(void)
{
    open_list(1);
}

int files_picked(char *out, int size)
{
    snprintf(out, size, "%s", s_picked);
    return s_picked[0] != 0;
}

static void finish_op(void)
{
    int op = W.op, r = W.result;
    stop_op();
    logs_done(LOG_FILES);
    s_cf = 0;
    if (op == OP_MOVE && r == R_OK)
        clear_clip();
    static const StrId msg[] = { S_F_DONE, S_F_FAILED, S_F_NO_SPACE, S_F_CANCELLED, S_F_NOT_DELETED, S_F_INTO_ITSELF, S_F_BAD_ARCHIVE, S_F_X_PARTIAL };
    if (op == OP_EXTRACT && r != R_OK && r != R_CANCELLED) {
        static const char *const kinds[] = { "", "zip", "tar", "tar.gz", "gz" };
        char how[140] = "";
        if (s_fail_what)
            snprintf(how, sizeof(how), " The first thing that failed: %s, the PSP said 0x%08x.", s_fail_what, (unsigned)s_fail_code);
        logs_fail(LOG_FILES, "An extraction of a .%s archive %s (%d files made, %d left out, %d taken away because they were damaged).%s", kinds[W.x_kind >= 0 && W.x_kind <= 4 ? W.x_kind : 0],
                  r == R_NO_SPACE ? "stopped: the card is full" : r == R_BAD_ARCHIVE ? "failed: the archive is damaged or cannot be read" : r == R_X_PARTIAL ? "was done, but entries were left out" : "did not finish",
                  W.x_files, W.x_skipped, W.x_damaged, how);
    } else if (r == R_FAILED || r == R_NO_SPACE || r == R_NOT_DELETED) {
        char how[140] = "";
        if (s_fail_what)
            snprintf(how, sizeof(how), " The first thing that failed: %s, the PSP said 0x%08x.", s_fail_what, (unsigned)s_fail_code);
        logs_fail(LOG_FILES, "A %s %s.%s", op == OP_COPY ? "copy" : op == OP_MOVE ? "move" : "delete",
                  r == R_NO_SPACE ? "stopped: the card is full" : r == R_NOT_DELETED ? "was done, but the originals could not all be removed" : "did not finish", how);
    }
    toast(L(msg[r]));
    sound_play(r == R_OK ? SND_SELECT : SND_ERROR);
    char keep[256] = "";
    if (s_count)
        snprintf(keep, sizeof(keep), "%s", s_items[s_sel].name);
    if (op == OP_EXTRACT && W.made[0])
        snprintf(keep, sizeof(keep), "%s", W.made); /* (the new folder is the highlighted row) */
    load(keep, s_sel); /* raderat: samma rad */
}

int files_modal(void)
{
    return W.thread >= 0 || s_menu != M_NONE;
}

int files_update(const UiInput *in, float dt)
{
    s_time += dt;
    s_open = clampf(s_open + dt * 4, 0, 1);
    s_menu_anim = clampf(s_menu_anim + (s_menu ? 7 : -7) * dt, 0, 1);
    s_cf_anim = clampf(s_cf_anim + (s_cf ? 7 : -7) * dt, 0, 1);
    if (s_toast_time > 0)
        s_toast_time -= dt;
    space_poll();

    if (W.thread >= 0) { /* åtgärd pågår: bara ○ (avbryt) – eller frågan om ett namn som är upptaget, som tar alla knappar */
        if (!W.running)
            finish_op();
        else if (W.ask == 1)
            cf_update(in, vertical(in, dt));
        else if (in->pressed & PSP_CTRL_CIRCLE)
            W.cancel = 1;
        return 0;
    }

    if (s_te) { /* the text editor has the whole screen and all the buttons (SELECT, the power popup, is main.c's) */
        if (textedit_update(s_te, in, dt))
            close_text();
        return 0;
    }
    if (s_iv || s_vp) { /* a picture or a video: the same */
        if (s_vp)
            videoplay_hold(s_vp, power_is_open());
        int done = s_iv ? imageview_update(s_iv, in->pressed, in->held, in->lx, in->ly, dt) : videoplay_update(s_vp, in->pressed, in->held, in->lx, in->ly, dt);
        if (done) {
            close_viewer();
            sound_play(SND_BACK);
        }
        return 0;
    }
    { const char *cur = s_count ? s_items[s_sel].name : ""; /* the highlighted name scrolls from the moment the highlight came to it */
      if (strcmp(cur, s_name_cur)) {
          snprintf(s_name_cur, sizeof(s_name_cur), "%s", cur);
          s_name_t = 0;
      }
      s_name_t += dt; }
    int move = vertical(in, dt);
    if (s_menu) {
        if (move) {
            int next = (int)clampf(s_menu_sel + move, 0, s_menu_n - 1);
            if (next != s_menu_sel)
                sound_play(SND_MOVE);
            s_menu_sel = next;
        }
        if (in->pressed & PSP_CTRL_CROSS)
            run_act(s_menu_act[s_menu_sel]);
        else if (in->pressed & (PSP_CTRL_CIRCLE | PSP_CTRL_START)) { /* back, or the options button that opened it */
            s_menu = M_NONE;
            sound_play(SND_BACK);
        }
        return 0;
    }

    if (in->pressed & PSP_CTRL_LTRIGGER)
        move = -ROWS;
    if (in->pressed & PSP_CTRL_RTRIGGER)
        move = ROWS;
    if (move && s_count) {
        int next = (int)clampf(s_sel + move, 0, s_count - 1);
        if (next != s_sel) {
            s_sel = next;
            sound_play(SND_MOVE);
        }
    }
    if (s_sel < s_top)
        s_top = s_sel;
    if (s_sel > s_top + ROWS - 1)
        s_top = s_sel - (ROWS - 1);
    s_scroll += (s_top - s_scroll) * clampf(dt * 16, 0, 1);

    FileEntry *e = s_count ? &s_items[s_sel] : NULL;
    if (in->pressed & PSP_CTRL_CROSS) {
        if (e && e->kind != KIND_FILE) {
            char path[MAX_PATH];
            join(path, sizeof(path), s_path, e->name);
            enter(e->kind == KIND_DEVICE ? e->name : path, NULL);
            sound_play(SND_SELECT);
        } else if (s_pick) { /* a plugin: it is the choice, and the File Manager is over */
            if (e) {
                char path[MAX_PATH];
                join(path, sizeof(path), s_path, e->name);
                snprintf(s_picked, sizeof(s_picked), "%s", path);
                sound_play(SND_SELECT);
                return 1;
            }
        } else if (s_path[0] && e) {
            if (s_pl)
                play_list_item(); /* a song of the open playlist */
            else
                open_file(e); /* ✕ on a file: it is opened (a video, a picture, a song, a playlist, a text file); the options are on START */
        } else if (s_path[0] && !s_pl) {
            open_menu(M_OPTIONS); /* (an empty folder: a new folder, paste; an empty playlist has nothing) */
        }
    } else if ((in->pressed & PSP_CTRL_SQUARE) && e && e->kind != KIND_DEVICE && !s_pick && !s_pl) {
        e->marked ^= 1; /* (the highlight stays on the row) */
        sound_play(SND_SELECT);
    } else if ((in->pressed & PSP_CTRL_START) && s_path[0] && !s_pick && !s_pl) { /* the options button, as everywhere (an open playlist has none: its songs are not in this folder) */
        open_menu(M_OPTIONS);
    } else if (in->pressed & PSP_CTRL_CIRCLE) {
        /* ○ cancels before it leaves: the marks first, then (when this is the last step out of the screen) what was copied or cut and is
         * waiting to be pasted, and only then the way up and out */
        if (marked_count() > 0) {
            for (int i = 0; i < s_count; i++)
                s_items[i].marked = 0;
            sound_play(SND_BACK);
        } else if (!can_go_up() && s_clip_n) {
            clear_clip();
            sound_play(SND_BACK);
        } else {
            if (!go_up())
                return 1;
            sound_play(SND_BACK);
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------- */
/* ritning */

static u32 type_color(const char *ext)
{
    static const struct { const char *ext; u32 color; } T[] = {
        { "iso", RGBA(74, 112, 204, 255) }, { "cso", RGBA(74, 112, 204, 255) }, { "zso", RGBA(74, 112, 204, 255) }, { "dax", RGBA(74, 112, 204, 255) }, { "jso", RGBA(74, 112, 204, 255) },
        { "pbp", RGBA(128, 92, 196, 255) }, { "prx", RGBA(128, 92, 196, 255) },
        { "mp3", RGBA(52, 156, 110, 255) }, { "at3", RGBA(52, 156, 110, 255) }, { "wav", RGBA(52, 156, 110, 255) }, { "oma", RGBA(52, 156, 110, 255) }, { "aa3", RGBA(52, 156, 110, 255) },
        { "png", RGBA(206, 128, 62, 255) }, { "jpg", RGBA(206, 128, 62, 255) }, { "bmp", RGBA(206, 128, 62, 255) },
        { "txt", RGBA(96, 126, 150, 255) }, { "ini", RGBA(96, 126, 150, 255) }, { "cfg", RGBA(96, 126, 150, 255) },
        { "m3u", RGBA(76, 150, 176, 255) }, { "m3u8", RGBA(76, 150, 176, 255) }, /* playlists: the same blue-green as in the Music screen */
    };
    for (unsigned i = 0; ext && i < sizeof(T) / sizeof(T[0]); i++)
        if (!strcasecmp(ext, T[i].ext))
            return T[i].color;
    return RGBA(104, 106, 116, 255);
}

static void draw_icon(float x, float y, const FileEntry *e, float a)
{
    if (e->kind == KIND_DEVICE) {
        gfx_round_rect(x, y + 3, 18, 13, 2.5f, fade(RGBA(214, 214, 220, 255), a));
        gfx_rect(x + 3, y + 6, 8, 2, fade(RGBA(90, 92, 100, 255), a));
        return;
    }
    if (e->kind == KIND_DIR) { /* the folder of the Library's folder cards, 14 px high (19 wide) on whole pixels, 5 px below the top of the 24 px row (y is 2 below it) */
        gfx_folder_picture((int)ceilf(x - 0.5f), (int)ceilf(y + 2.5f), 14, fade(RGBA(222, 222, 228, 255), a));
        return;
    }
    const char *dot = strrchr(e->name, '.');
    const char *ext = dot && dot != e->name && strlen(dot + 1) <= 4 ? dot + 1 : NULL;
    gfx_round_rect(x + 1, y + 1, 16, 18, 2.5f, fade(type_color(ext), a)); /* (the page is centred in the 18 px box on whole pixels) */
    if (ext) {
        char up[5];
        int n = 0;
        for (; ext[n] && n < 3; n++)
            up[n] = ext[n] >= 'a' && ext[n] <= 'z' ? ext[n] - 32 : ext[n];
        up[n] = 0;
        text_draw(x + 9, y + 13.5f, 0.3f, 1, fade(RGBA(255, 255, 255, 235), a), ALIGN_CENTER, up);
    }
}

/* Knapptips nere till höger, som i inställningarna */
static void draw_hints(float a)
{
    struct { int btn; StrId text; } h[4];
    int n = 0;
    h[n++] = (typeof(h[0])){ controls_glyph(PSP_CTRL_CROSS), s_pick && s_count && s_items[s_sel].kind == KIND_FILE ? S_PM_SELECT : S_F_OPEN };
    if (s_path[0] && !s_pick && !s_pl) {
        h[n++] = (typeof(h[0])){ controls_glyph(PSP_CTRL_SQUARE), S_F_MARK };
        h[n++] = (typeof(h[0])){ controls_glyph(PSP_CTRL_START), S_OPTIONS };
    }
    h[n++] = (typeof(h[0])){ controls_glyph(PSP_CTRL_CIRCLE), S_BACK };
    float w = -14;
    for (int i = 0; i < n; i++)
        w += gfx_button_width(h[i].btn) + 5 + ceilf(text_width(0.56f, 0, L(h[i].text))) + 14; /* (whole pixels) */
    float x = SCREEN_W - 22 - w, y = 252;
    for (int i = 0; i < n; i++) {
        float bw = gfx_button_width(h[i].btn);
        gfx_button(x + bw / 2, y, 6.5f, h[i].btn, look_fade(LOOK_HINT_PLATE, a), look_fade(LOOK_HINT_MARK, a));
        x += bw + 5;
        text_draw(x, y + 4.5f, 0.56f, 0, fade(TEXT_MAIN, a), ALIGN_LEFT, L(h[i].text));
        x += ceilf(text_width(0.56f, 0, L(h[i].text))) + 14;
    }
}

static void draw_header(float a, float slide)
{
    text_draw(LIST_X + 4 + slide, 34, 0.95f, 0, fade(TEXT_MAIN, a), ALIGN_LEFT, L(s_pick ? S_PM_CHOOSE : S_FILES));
    if (s_total) { /* ledigt utrymme och en tunn stapel, som PS5:s lagringsvy */
        char num[24], line[64];
        fmt_size(num, sizeof(num), s_free);
        snprintf(line, sizeof(line), L(S_F_FREE), num);
        float right = LIST_X + LIST_W;
        text_draw(right, 28, 0.5f, 0, fade(TEXT_DIM, a), ALIGN_RIGHT, line);
        float bw = 120, used = 1 - (float)s_free / (float)s_total;
        look_bar(right - bw, 34, bw, 4, bw * clampf(used, 0.02f, 1), a); /* (a straight end) */
    }
    if (s_path[0]) { /* sökvägen, kortad från vänster */
        const char *p = s_path;
        float max = LIST_W - 8;
        while (text_width(0.5f, 0, p) > max && strchr(p + 1, '/'))
            p = strchr(p + 1, '/');
        char line[MAX_PATH + 4];
        snprintf(line, sizeof(line), p == s_path ? "%s" : "...%s", p);
        text_draw(LIST_X + 4 + slide, 52, 0.5f, 0, fade(TEXT_DIM, a), ALIGN_LEFT, line);
    }
}

static void draw_list(float a, float slide)
{
    if (!s_count) {
        text_draw(SCREEN_W / 2, 140, 0.66f, 0, fade(TEXT_DIM, a), ALIGN_CENTER, L(S_F_EMPTY));
        return;
    }
    int ticks = !s_pl && !s_pick; /* a tick in front of every file and folder, as in Manage Games and Manage Saved Data (an open playlist and the choice of a place have nothing to mark) */
    float bottom = LIST_TOP + ROWS * ROW_H;
    gfx_clip(0, LIST_TOP - 2, SCREEN_W, ROWS * ROW_H + 4);
    for (int i = (int)s_scroll; i < s_count && i <= (int)s_scroll + ROWS; i++) {
        const FileEntry *e = &s_items[i];
        float y = LIST_TOP + (i - s_scroll) * ROW_H;
        if (y > bottom)
            break;
        int sel = i == s_sel && !s_menu && !s_cf;
        if (sel) {
            gfx_rect(LIST_X, y, LIST_W, ROW_H, RGBA(255, 255, 255, (int)(16 * a)));
            gfx_frame(LIST_X, y, LIST_W, ROW_H, 1, fade(RGBA(232, 232, 236, 230), a));
        } else if (i < s_count - 1 && i + 1 != s_sel) {
            gfx_rect(LIST_X + 4, y + ROW_H - 1, LIST_W - 8, 1, RGBA(255, 255, 255, (int)(22 * a)));
        }
        float x = LIST_X + 8 + slide;
        if (ticks && e->kind != KIND_DEVICE) {
            look_tick(x + LOOK_TICK_SIZE / 2, y + ROW_H / 2, e->marked, a);
            x += LOOK_TICK_SIZE + 6;
        }
        draw_icon(x, y + 2, e, a);
        if (sel && text_width(0.58f, 0, e->name) > LIST_W - 130) /* the highlighted name is not cut off with dots: it scrolls after a moment */
            text_draw_marquee(x + 26, y + 16.5f, 0.58f, 0, fade(TEXT_MAIN, a), LIST_W - 130, e->name, s_name_t);
        else
            text_draw(x + 26, y + 16.5f, 0.58f, 0, fade(TEXT_MAIN, a), ALIGN_LEFT, e->shown);
        if (e->size[0])
            text_draw(LIST_X + LIST_W - 10, y + 16, 0.5f, 0, fade(TEXT_DIM, a), ALIGN_RIGHT, e->size);
    }
    gfx_clip_reset();
    if (s_count > ROWS) { /* rullningslist */
        float h = ROWS * ROW_H, th = clampf(h * ROWS / s_count, 12, h);
        float ty = LIST_TOP + (h - th) * s_scroll / (s_count - ROWS);
        gfx_round_rect(LIST_X + LIST_W + 6, ty, 3, th, 1.5f, fade(RGBA(255, 255, 255, 70), a));
    }
}

/* The popup (△, or ✕ on a file) is drawn exactly like the one on the game and app cards (ui.c, draw_menu): a dark
 * square panel, the chosen entry with a faint light fill and a thin frame, no title. The delete question is the
 * centred question panel of popup.c, the same as on the cards and in Manage Saved Data. */
static void draw_menu(void)
{
    float a = smooth(s_menu_anim);
    if (a <= 0 || s_menu_n <= 0)
        return;
    popup_dim(a);
    if (s_menu_ask) {
        const char *labels[8];
        u32 colors[8];
        char lb[8][64];
        for (int k = 0; k < s_menu_n && k < 8; k++) {
            labels[k] = act_label(s_menu_act[k], lb[k], sizeof(lb[k]));
            colors[k] = s_menu_act[k] == A_DELETE_YES ? POPUP_DANGER : POPUP_TEXT;
        }
        popup_ask(s_ask_lines, s_ask_n, lang_needs_cjk() ? 15.0f : 13.0f, s_ask_sub, labels, colors, s_menu_n, s_menu_sel, a);
        return;
    }
    /* the choices sit MENU_EDGE from every side of the panel */
    float w = MENU_W, h = MENU_EDGE + s_menu_n * MENU_ITEM_H + MENU_EDGE;
    float x = SCREEN_W - 24 - w - (1 - a) * 10, y = 238 - h;
    popup_panel(x, y, w, h, POPUP_DARK, a);
    for (int k = 0; k < s_menu_n; k++) {
        int act = s_menu_act[k];
        float ry = y + MENU_EDGE + k * MENU_ITEM_H;
        u32 col = act == A_DELETE ? POPUP_DANGER : POPUP_TEXT;
        if (k == s_menu_sel) { /* faint light fill and a thin frame */
            popup_choice(x + MENU_EDGE, ry, w - 2 * MENU_EDGE, MENU_ITEM_H, a);
        } else {
            col = fade(col, 0.8f);
        }
        char lb[64];
        const char *label = act_label(act, lb, sizeof(lb));
        text_draw(x + 16, ry + 18, text_fit(0.62f, 0.45f, 0, w - 32, label), 0, fade(col, a), ALIGN_LEFT, label);
    }
}

static void draw_progress(void)
{
    if (W.thread < 0)
        return;
    StrId title = W.op == OP_COPY ? S_F_COPYING : W.op == OP_MOVE ? S_F_MOVING : W.op == OP_EXTRACT ? S_F_EXTRACTING : S_F_DELETING;
    float f = W.total ? clampf((float)W.done / (float)W.total, 0, 1) : 0;
    popup_progress(L(title), W.current, f, controls_glyph(PSP_CTRL_CIRCLE), L(S_F_CANCEL));
}

/* The question about a name that is taken, in the middle of the screen in the panel of the other questions: the name, what is there, the choices (Replace in red,
 * Skip chosen at first), and - when more names may be taken - "for all" with the △ button that turns it on and off */
static void draw_conflict(void)
{
    float a = smooth(s_cf_anim);
    if (a <= 0)
        return;
    popup_dim(a);
    float w = POPUP_ASK_W, top = 36 + s_cf_nl * 13, hint = s_cf_show_all ? 30 : 0;
    float h = top + s_cf_n * POPUP_ITEM + hint + POPUP_EDGE;
    float x = (SCREEN_W - w) / 2, y = floorf((SCREEN_H - h) / 2) + (1 - a) * 10;
    popup_panel(x, y, w, h, POPUP_DARK, a);
    text_draw(x + 12, y + 22, 0.58f, 0, fade(TEXT_MAIN, a), ALIGN_LEFT, s_cf_name);
    for (int l = 0; l < s_cf_nl; l++)
        text_draw(x + 12, y + 38 + l * 13, 0.5f, 0, fade(TEXT_DIM, a), ALIGN_LEFT, s_cf_lines[l]);
    for (int k = 0; k < s_cf_n; k++) {
        float ry = y + top + k * POPUP_ITEM;
        u32 col = s_cf_act[k] == CF_REPLACE ? POPUP_DANGER : POPUP_TEXT;
        if (k == s_cf_sel)
            popup_choice(x + POPUP_EDGE, ry, w - 2 * POPUP_EDGE, POPUP_ITEM, a);
        else
            col = fade(col, 0.8f);
        const char *label = L(cf_label_id(s_cf_act[k]));
        text_draw(x + 16, ry + 18, text_fit(0.62f, 0.45f, 0, w - 32, label), 0, fade(col, a), ALIGN_LEFT, label);
    }
    if (s_cf_show_all) {
        float cy = y + top + s_cf_n * POPUP_ITEM + 15;
        int g = controls_glyph(PSP_CTRL_TRIANGLE);
        float bx = x + 16;
        if (g >= 0) {
            float bw = ceilf(gfx_button_width(g));
            gfx_button(bx + bw / 2, cy, 6.5f, g, look_fade(LOOK_HINT_PLATE, a), look_fade(LOOK_HINT_MARK, a));
            bx += bw + 8;
        }
        look_tick(bx + LOOK_TICK_SIZE / 2, cy, s_cf_all, a);
        float tx = bx + LOOK_TICK_SIZE + 6;
        text_draw(tx, cy + 4.5f, text_fit(0.54f, 0.42f, 0, x + w - 12 - tx, L(S_F_CF_ALL)), 0, fade(TEXT_MAIN, a), ALIGN_LEFT, L(S_F_CF_ALL));
    }
}

static void draw_scene(void)
{
    float a = s_open, slide = (1 - a) * 10;
    theme_backdrop(theme_cur(), s_time, 1);
    draw_header(a, slide);
    draw_list(a, slide);
    if (s_clip_n) { /* urklippet nere till vänster */
        char line[64];
        snprintf(line, sizeof(line), "%s: %d", L(s_clip_move ? S_F_MOVE : S_F_COPY), s_clip_n);
        gfx_round_rect(LIST_X, 243, 12, 15, 2, fade(RGBA(214, 214, 220, 255), a));
        gfx_rect(LIST_X + 3, 241, 6, 4, fade(RGBA(150, 152, 160, 255), a));
        text_draw(LIST_X + 18, 255, 0.54f, 0, fade(TEXT_MAIN, a), ALIGN_LEFT, line);
    }
    draw_hints(a * (1 - smooth(s_menu_anim)) * (1 - smooth(s_cf_anim)));
    draw_menu();
    if (s_cf_anim > 0.01f) /* (the question is over the progress panel: it hides it) */
        draw_conflict();
    else
        draw_progress();
    if (s_toast_time > 0) {
        float ta = clampf(s_toast_time / 0.4f, 0, 1);
        popup_toast(s_toast, ta);
    }
    power_draw(); /* the power popup of SELECT (main.c asks power.c) */
    osd_draw();
    if (a < 1)
        gfx_rect(0, 0, SCREEN_W, SCREEN_H, RGBA(0, 0, 0, (int)(255 * (1 - a))));
}

void files_draw(void)
{
    if (s_iv || s_vp) { /* a picture or a video: nothing else on the screen but the popup of SELECT and the volume bar */
        gfx_begin(RGBA(0, 0, 0, 255));
        if (s_iv)
            imageview_draw(s_iv);
        else
            videoplay_draw(s_vp);
        power_draw();
        osd_draw();
        gfx_end();
        return;
    }
    if (s_te) {
        gfx_begin(RGBA(20, 20, 24, 255));
        textedit_draw(s_te);
        power_draw();
        osd_draw();
        gfx_end();
        return;
    }
    gfx_begin(RGBA(20, 20, 24, 255));
    draw_scene();
    gfx_end();
}

void files_sleep(int asleep)
{
    if (asleep == s_asleep)
        return;
    s_asleep = asleep;
    if (s_vp)
        videoplay_sleep(s_vp, asleep);
}

void files_woke(void)
{
    if (s_vp)
        videoplay_woke(s_vp);
}

void files_close(void)
{
    close_viewer();
    videoplay_flush(); /* (a video that was left while it was opening is closed by a thread: done before the File Manager ends) */
    if (s_te) {
        textedit_close(s_te);
        s_te = NULL;
    }
    s_asleep = 0;
    stop_op();
    s_cf = 0;
    s_cf_anim = 0;
    clear_clip();
    pl_forget();
    free(s_items);
    s_items = NULL;
    s_count = 0;
}
