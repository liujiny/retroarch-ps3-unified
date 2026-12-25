/* NTFS and exFAT USB drives for RetroRSX, read-only.
 *
 * The PS3 mounts only FAT32 USB drives, as /dev_usb000 to /dev_usb007. For a
 * port the system leaves empty, this library reads the drive itself: each
 * NTFS partition becomes /ntfs<port><a-z>:/ (libntfs_ext), and a drive with
 * no NTFS partition but an exFAT one becomes /exfat<port>:/ (FatFs).
 *
 * Once ps3_usb_drives_scan() has run, newlib's file calls (open, fopen,
 * stat, opendir and the rest) take those paths in RetroArch and in the core
 * alike; every other path goes to the system as before. The ps3_usb_fs_*
 * calls do the same for code that calls the system's sysFs functions
 * directly. Nothing is ever written to these drives.
 */
#ifndef PS3_USB_DRIVES_H
#define PS3_USB_DRIVES_H

#include <stdbool.h>
#include <stddef.h>
#include <ppu-types.h>
#include <lv2/sysfs.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PS3_USB_DRIVES_MAX 16

struct ps3_usb_drive
{
   char root[16];   /* "/ntfs0a:/" or "/exfat1:/" */
   char kind[8];    /* "NTFS" or "exFAT" */
   char label[64];  /* the volume's name; may be empty */
   int port;        /* USB port, 0 to 7 */
};

/* Installs newlib file hooks without scanning or mounting any drives
 * (zero XDR cache cost until a drive is scanned or an /ntfs /exfat path
 * is accessed on demand). */
void ps3_usb_drives_init(void);

/* Mounts the drives plugged in since the last call and drops the ones
 * pulled out. The first call also takes over newlib's file calls. Takes a
 * few milliseconds when nothing changed. */
void ps3_usb_drives_scan(void);

/* Clears failed-probe cache on unmounted ports and rescans all USB ports. */
void ps3_usb_drives_rescan(void);

/* Unmounts every drive. Files still open on them read as errors. */
void ps3_usb_drives_unmount(void);

/* The mounted drives, in port order; returns how many were written. */
size_t ps3_usb_drives_list(struct ps3_usb_drive *out, size_t max);

/* Whether a path is on one of the mounted drives. */
bool ps3_usb_drives_handles(const char *path);

/* Where the library's messages go (one line each, no newline); none by
 * default. */
extern void (*ps3_usb_drives_log)(const char *msg);

/* The system's sysFs calls of the same names, plus the drives above. */
s32 ps3_usb_fs_stat(const char *path, sysFSStat *st);
s32 ps3_usb_fs_opendir(const char *path, s32 *fd);
s32 ps3_usb_fs_readdir(s32 fd, sysFSDirent *entry, u64 *nread);
s32 ps3_usb_fs_closedir(s32 fd);

#ifdef __cplusplus
}
#endif

#endif
