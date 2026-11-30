/* psp5 authentic – unpacking archives for the File Manager (✕ on a .zip, .tar, .tgz, .tar.gz or .gz file).
 *
 * ZIP (stored and deflated, also with 64-bit sizes), TAR (ustar, GNU long names and the "path" of pax headers), TAR.GZ / TGZ and a single GZ file are unpacked here with zlib, which the program links
 * already. ARK's own launcher does it with a module of ARK's (UNARCH.PRX, which also does .rar and .7z: files.c uses it for those two); this code is psp5 authentic's own, so that it works
 * the same on every ARK, can be stopped at any moment, shows a true progress and can be tested on a PC.
 *
 * The rules, for every kind: the files go into the folder that the caller made (nothing is ever written outside it: a name with "..", a name that starts with "/" or a drive, and a link are
 * left out or made safe), a character that a FAT name cannot have becomes "_", a name of more than 255 bytes is cut, a file that is already there is replaced (the caller makes a new folder,
 * so that only a name that is twice in the archive can meet itself), the sizes and the CRC of a ZIP file are checked and a damaged file is taken away again. An archive of more than 2 GB (the
 * file calls of the PSP that are used here have 32 bits) is not opened. */
#ifndef UNPACK_H
#define UNPACK_H

#include <pspkernel.h>

enum { UP_NONE, UP_ZIP, UP_TAR, UP_TGZ, UP_GZ, UP_ARK }; /* UP_ARK: .rar and .7z, which only ARK's unarchiver module can do */

/* The kind of archive that a file name is (by the end of the name, in any case): .zip, .tar, .tar.gz / .tgz, .gz, .rar / .7z; UP_NONE for anything else. */
int unpack_kind(const char *name);

/* The name of the folder that an archive is unpacked into: the file name without what makes it an archive ("a.tar.gz" and "a.tgz" are "a", "a.zip" is "a"); never empty. */
void unpack_folder_name(char *out, int size, const char *name);

enum { UPR_OK, UPR_CANCELLED, UPR_BAD, UPR_IO, UPR_PARTIAL };
/* UPR_OK: all of it. UPR_PARTIAL: it ran to its end but entries were left out (a kind that is not done, a name that cannot be made safe, a link) or were damaged and taken away again.
 * UPR_BAD: this is not an archive that can be read (or it is cut off). UPR_IO: a file or folder could not be made or written (job->io_code is the PSP's answer). */

typedef struct {
    volatile int *cancel;                                    /* another thread sets *cancel to stop the work: it ends with UPR_CANCELLED (a file that was half written is taken away) */
    void (*progress)(void *ctx, const char *name, u64 done, u64 total); /* now and then: the name of the file being unpacked, how far (bytes of what is written for a ZIP, bytes of the archive for the others) */
    void *ctx;
    int files, dirs, skipped, damaged;                       /* out: files and folders made; entries left out; files taken away because their size or CRC was wrong */
    int io_code;                                             /* out: the PSP's answer to the call that failed (UPR_IO) */
} UnpackJob;

/* How much room the unpacked files need on the card (the number that the sizes in the archive say; for a .tgz or .gz what the end of the file says, which is the size mod 4 GB), 0 when it is not
 * known. UPR_OK, or UPR_BAD when the archive cannot be read. */
int unpack_need(const char *archive, int kind, u64 *need);

/* Unpacks `archive` (of the kind `kind`, one of UP_ZIP, UP_TAR, UP_TGZ, UP_GZ) into the folder `dest`, which exists. */
int unpack_extract(const char *archive, int kind, const char *dest, UnpackJob *job);

#endif
