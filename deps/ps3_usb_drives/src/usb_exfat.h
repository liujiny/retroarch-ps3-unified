/* The exFAT side of ps3_usb_drives (FatFs), apart because FatFs's DIR is not
 * newlib's. Paths are within the volume and start with "/". The caller holds
 * the library's lock. */
#ifndef USB_EXFAT_H
#define USB_EXFAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

struct usb_exfat_info
{
   bool dir;
   uint64_t size;
   time_t mtime;
};

/* Mounts port's drive if it holds an exFAT volume; label may be empty. */
bool usb_exfat_mount(int port, char *label, size_t label_len);
void usb_exfat_unmount(int port);

void *usb_exfat_open(int port, const char *path);
/* Bytes read, or -1 */
long usb_exfat_read(void *file, void *buf, size_t len);
/* The new position, or -1 */
int64_t usb_exfat_seek(void *file, int64_t offset, int whence);
uint64_t usb_exfat_size(void *file);
void usb_exfat_close(void *file);

bool usb_exfat_stat(int port, const char *path, struct usb_exfat_info *info);

void *usb_exfat_opendir(int port, const char *path);
/* 1 for an entry, 0 at the end, -1 on an error */
int usb_exfat_readdir(void *dir, char *name, size_t name_len,
      struct usb_exfat_info *info);
void usb_exfat_closedir(void *dir);

/* diskio.c: forgets a port's drive, so its next mount asks the system again */
void usb_exfat_disk_forget(int port);

#endif
