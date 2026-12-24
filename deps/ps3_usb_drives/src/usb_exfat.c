/* exFAT through FatFs, read-only (ffconf.h). FatFs volume N is USB port N. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ff.h"
#include "usb_exfat.h"

static FATFS *usb_exfat_fs[8];

static void usb_exfat_native(int port, const char *path, char *out,
      size_t len)
{
   /* "/ROMS/" -> "3:/ROMS": FatFs takes no trailing slash, and its root is "3:/" */
   size_t n;
   snprintf(out, len, "%d:%s", port, *path ? path : "/");
   n = strlen(out);
   while (n > 3 && out[n - 1] == '/')
      out[--n] = '\0';
}

static time_t usb_exfat_time(WORD date, WORD time_)
{
   struct tm t;
   memset(&t, 0, sizeof(t));
   t.tm_year  = (date >> 9) + 80;
   t.tm_mon   = ((date >> 5) & 15) - 1;
   t.tm_mday  = date & 31;
   t.tm_hour  = time_ >> 11;
   t.tm_min   = (time_ >> 5) & 63;
   t.tm_sec   = (time_ & 31) * 2;
   t.tm_isdst = -1;
   return mktime(&t);
}

static void usb_exfat_fill(const FILINFO *fi, struct usb_exfat_info *info)
{
   info->dir   = (fi->fattrib & AM_DIR) != 0;
   info->size  = info->dir ? 0 : (uint64_t)fi->fsize;
   info->mtime = usb_exfat_time(fi->fdate, fi->ftime);
}

bool usb_exfat_mount(int port, char *label, size_t label_len)
{
   char drive[4];
   FATFS *fs;
   if (port < 0 || port > 7 || usb_exfat_fs[port])
      return false;
   if (!(fs = (FATFS*)calloc(1, sizeof(*fs))))
      return false;
   snprintf(drive, sizeof(drive), "%d:", port);
   /* Only exFAT: the system mounts FAT32 drives itself */
   if (f_mount(fs, drive, 1) != FR_OK || fs->fs_type != FS_EXFAT)
   {
      f_mount(NULL, drive, 0);
      usb_exfat_disk_forget(port);
      free(fs);
      return false;
   }
   usb_exfat_fs[port] = fs;
   if (label && label_len)
   {
      char name[64];
      *label = '\0';
      if (f_getlabel(drive, name, NULL) == FR_OK)
         snprintf(label, label_len, "%s", name);
   }
   return true;
}

void usb_exfat_unmount(int port)
{
   char drive[4];
   if (port < 0 || port > 7 || !usb_exfat_fs[port])
      return;
   snprintf(drive, sizeof(drive), "%d:", port);
   f_mount(NULL, drive, 0);
   usb_exfat_disk_forget(port);
   free(usb_exfat_fs[port]);
   usb_exfat_fs[port] = NULL;
}

void *usb_exfat_open(int port, const char *path)
{
   char native[1100];
   FIL *fil = (FIL*)calloc(1, sizeof(*fil));
   if (!fil)
      return NULL;
   usb_exfat_native(port, path, native, sizeof(native));
   if (f_open(fil, native, FA_READ) != FR_OK)
   {
      free(fil);
      return NULL;
   }
   return fil;
}

long usb_exfat_read(void *file, void *buf, size_t len)
{
   UINT got = 0;
   /* UINT is 32 bits */
   if (len > 0x40000000)
      len = 0x40000000;
   if (f_read((FIL*)file, buf, (UINT)len, &got) != FR_OK)
      return -1;
   return (long)got;
}

int64_t usb_exfat_seek(void *file, int64_t offset, int whence)
{
   FIL *fil = (FIL*)file;
   int64_t to = offset;
   if (whence == SEEK_CUR)
      to += (int64_t)f_tell(fil);
   else if (whence == SEEK_END)
      to += (int64_t)f_size(fil);
   else if (whence != SEEK_SET)
      return -1;
   /* Read-only FatFs stops at the end of the file instead of growing it */
   if (to < 0 || (uint64_t)to > (uint64_t)f_size(fil)
         || f_lseek(fil, (FSIZE_t)to) != FR_OK)
      return -1;
   return (int64_t)f_tell(fil);
}

uint64_t usb_exfat_size(void *file)
{
   return (uint64_t)f_size((FIL*)file);
}

void usb_exfat_close(void *file)
{
   f_close((FIL*)file);
   free(file);
}

bool usb_exfat_stat(int port, const char *path, struct usb_exfat_info *info)
{
   char native[1100];
   FILINFO fi;
   usb_exfat_native(port, path, native, sizeof(native));
   /* f_stat refuses the root */
   if (!native[3])
   {
      DIR dir;
      if (f_opendir(&dir, native) != FR_OK)
         return false;
      f_closedir(&dir);
      info->dir   = true;
      info->size  = 0;
      info->mtime = 0;
      return true;
   }
   if (f_stat(native, &fi) != FR_OK)
      return false;
   usb_exfat_fill(&fi, info);
   return true;
}

void *usb_exfat_opendir(int port, const char *path)
{
   char native[1100];
   DIR *dir = (DIR*)calloc(1, sizeof(*dir));
   if (!dir)
      return NULL;
   usb_exfat_native(port, path, native, sizeof(native));
   if (f_opendir(dir, native) != FR_OK)
   {
      free(dir);
      return NULL;
   }
   return dir;
}

int usb_exfat_readdir(void *dir, char *name, size_t name_len,
      struct usb_exfat_info *info)
{
   FILINFO fi;
   if (f_readdir((DIR*)dir, &fi) != FR_OK)
      return -1;
   if (!fi.fname[0])
      return 0;
   snprintf(name, name_len, "%s", fi.fname);
   usb_exfat_fill(&fi, info);
   return 1;
}

void usb_exfat_closedir(void *dir)
{
   f_closedir((DIR*)dir);
   free(dir);
}
