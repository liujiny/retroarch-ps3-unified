/* NTFS and exFAT USB drives for RetroRSX, read-only: mounting, and the file
 * calls that reach them (see ps3_usb_drives.h).
 *
 * PSL1GHT's newlib sends every file call through the table __syscalls. This
 * file swaps in its own entries: a path under a mounted drive's root, or a
 * file or directory opened there, is served here; everything else goes to
 * the entry it replaced, unchanged. (libntfs_ext's own NTFS_init_system_io
 * is not used: it takes over every path, /dev_hdd0 included, with a limit of
 * 32 open files in all.)
 *
 * Drives are mounted read-only: an emulator can crash or be quit at any time,
 * and a read-only volume is never left dirty. Writes, new files and renames
 * on them fail with EROFS. */
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <dirent.h>
/* sys/syscalls.h declares its own sys_lwmutex_t, which lv2/mutex.h's would
 * clash with: its copy is renamed (this file uses none of those entries) */
#define sys_lwmutex_t usb_syscalls_lwmutex_t
#define sys_lwmutex_attr_t usb_syscalls_lwmutex_attr_t
#include <sys/syscalls.h>
#undef sys_lwmutex_t
#undef sys_lwmutex_attr_t
#include <lv2/mutex.h>
#include <lv2/sysfs.h>

#include "ntfs.h"
#include "storage.h"
#include "ps3_usb_drives.h"
#include "usb_exfat.h"

extern bool PS3_NTFS_Startup(u64 id, int fd);

#define USB_PORTS     8
#define USB_FILES     64
#define USB_DIRS      16
/* Descriptors of files and directories open on the drives, far above the
 * system's own */
#define USB_FD_BASE   0x5A00
#define USB_DIR_BASE  0x5B00
/* NTFS cache: 16 pages of 8 sectors, 64 KiB a volume at 512-byte sectors
 * (halved from 32 pages to preserve XDR headroom for CV1000 on PS3) */
#define USB_NTFS_CACHE_PAGES 16
#define USB_NTFS_CACHE_PAGE  8
#define USB_NAME_MAX  1024
/* sysFs's "no such file" */
#define USB_FS_ENOENT ((s32)0x80010006)

struct usb_vol
{
   bool used;
   bool exfat;
   char name[8];      /* libntfs_ext's device: "ntfs0a" */
   size_t root_len;   /* the root without its last slash: "/ntfs0a:" */
   struct ps3_usb_drive info;
};

struct usb_file
{
   bool used;
   bool dead;         /* its drive was unmounted */
   struct usb_vol *vol;
   int ntfs;
   void *fat;
};

struct usb_dir
{
   bool used;
   bool dead;
   struct usb_vol *vol;
   DIR_ITER *ntfs;
   void *fat;
   char path[USB_NAME_MAX];  /* for rewinddir */
};

void (*ps3_usb_drives_log)(const char *msg) = NULL;

static struct usb_vol usb_vols[PS3_USB_DRIVES_MAX];
static struct usb_file usb_files[USB_FILES];
static struct usb_dir usb_dirs[USB_DIRS];
static bool usb_tried[USB_PORTS];
static sys_lwmutex_t usb_lock;
static bool usb_ready;
static bool usb_scanned;
static struct __syscalls_t usb_orig;

static const DISC_INTERFACE *const usb_disc[USB_PORTS] = {
   &__io_ntfs_usb000, &__io_ntfs_usb001, &__io_ntfs_usb002, &__io_ntfs_usb003,
   &__io_ntfs_usb004, &__io_ntfs_usb005, &__io_ntfs_usb006, &__io_ntfs_usb007
};

static void usb_say(const char *fmt, ...)
{
   char msg[256];
   va_list ap;
   if (!ps3_usb_drives_log)
      return;
   va_start(ap, fmt);
   vsnprintf(msg, sizeof(msg), fmt, ap);
   va_end(ap);
   ps3_usb_drives_log(msg);
}

static void usb_take(void) { sysLwMutexLock(&usb_lock, 0); }
static void usb_give(void) { sysLwMutexUnlock(&usb_lock); }

/* The system's ID of a USB port's device, as libntfs_ext's ps3_io.c */
static u64 usb_device_id(int port)
{
   return 0x010300000000000AULL + (u64)port + (port >= 6 ? 0xF : 0);
}

/* ---- paths ---- */

static bool usb_is_usb_prefix(const char *path)
{
   return path && path[0] == '/'
      && (!strncmp(path + 1, "ntfs", 4) || !strncmp(path + 1, "exfat", 5));
}

/* The mounted drive a path is under, and the rest of the path ("" or "/...") */
static struct usb_vol *usb_find(const char *path, const char **rest)
{
   size_t i;
   if (!usb_is_usb_prefix(path))
      return NULL;
   for (i = 0; i < PS3_USB_DRIVES_MAX; i++)
   {
      struct usb_vol *v = &usb_vols[i];
      if (     v->used
            && !strncmp(path, v->info.root, v->root_len)
            && (path[v->root_len] == '\0' || path[v->root_len] == '/'))
      {
         *rest = path + v->root_len;
         return v;
      }
   }
   return NULL;
}

/* Like usb_find, but if an /ntfs or /exfat path is accessed while drives were
 * skipped at boot or unmounted for an internal ROM, mount them on demand. */
static struct usb_vol *usb_find_or_mount(const char *path, const char **rest)
{
   struct usb_vol *v = usb_find(path, rest);
   if (!v && !usb_scanned && usb_is_usb_prefix(path))
   {
      ps3_usb_drives_scan();
      v = usb_find(path, rest);
   }
   return v;
}

/* libntfs_ext's path: "ntfs0a:/ROMS", without trailing slashes */
static void usb_ntfs_path(const struct usb_vol *v, const char *rest,
      char *out, size_t len)
{
   size_t n, root;
   snprintf(out, len, "%s:%s", v->name, *rest ? rest : "/");
   root = strlen(v->name) + 2;
   n    = strlen(out);
   while (n > root && out[n - 1] == '/')
      out[--n] = '\0';
}

/* ---- what both kinds of drive answer ---- */

struct usb_info
{
   bool dir;
   u64 size;
   time_t mtime;
};

/* libntfs_ext gives a file's date as it is on the disk: 100 ns units
 * since 1601, little-endian. As a time_t that is a year in the
 * billions, which localtime() took 16 seconds to count up to. */
static time_t usb_ntfs_time(time_t raw)
{
   s64 t = (s64)raw;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
   t = (s64)__builtin_bswap64((u64)t);
#endif
   t = t / 10000000 - 11644473600LL;
   return (t < 0 || t > 0x7FFFFFFF) ? 0 : (time_t)t;
}

static bool usb_stat_path(struct usb_vol *v, const char *rest,
      struct usb_info *info)
{
   if (v->exfat)
   {
      struct usb_exfat_info fi;
      if (!usb_exfat_stat(v->info.port, rest, &fi))
         return false;
      info->dir   = fi.dir;
      info->size  = fi.size;
      info->mtime = fi.mtime;
   }
   else
   {
      char native[USB_NAME_MAX];
      struct stat st;
      usb_ntfs_path(v, rest, native, sizeof(native));
      if (ps3ntfs_stat(native, &st) < 0)
         return false;
      info->dir   = S_ISDIR(st.st_mode);
      info->size  = info->dir ? 0 : (u64)st.st_size;
      info->mtime = usb_ntfs_time(st.st_mtime);
   }
   return true;
}

/* Opens a directory on a drive; returns its slot, or -1 */
static int usb_dir_open(struct usb_vol *v, const char *rest)
{
   int i;
   struct usb_dir *d;
   for (i = 0; i < USB_DIRS && usb_dirs[i].used; i++);
   if (i == USB_DIRS)
      return -1;
   d = &usb_dirs[i];
   memset(d, 0, sizeof(*d));
   if (v->exfat)
      d->fat = usb_exfat_opendir(v->info.port, rest);
   else
   {
      char native[USB_NAME_MAX];
      usb_ntfs_path(v, rest, native, sizeof(native));
      d->ntfs = ps3ntfs_diropen(native);
   }
   if (!d->fat && !d->ntfs)
      return -1;
   d->used = true;
   d->vol  = v;
   snprintf(d->path, sizeof(d->path), "%s", rest);
   return i;
}

static void usb_dir_close_native(struct usb_dir *d)
{
   if (d->fat)
      usb_exfat_closedir(d->fat);
   if (d->ntfs)
      ps3ntfs_dirclose(d->ntfs);
   d->fat  = NULL;
   d->ntfs = NULL;
}

/* The next entry, "." and ".." left out: 1, or 0 at the end or on an error */
static int usb_dir_next(int slot, char *name, size_t len, struct usb_info *info)
{
   struct usb_dir *d = &usb_dirs[slot];
   for (;;)
   {
      if (d->dead)
         return 0;
      if (d->fat)
      {
         struct usb_exfat_info fi;
         if (usb_exfat_readdir(d->fat, name, len, &fi) <= 0)
            return 0;
         info->dir   = fi.dir;
         info->size  = fi.size;
         info->mtime = fi.mtime;
      }
      else
      {
         /* ps3ntfs_dirnext writes the whole name: up to 255 UTF-16
          * characters, 765 bytes of UTF-8 */
         char buf[USB_NAME_MAX];
         struct stat st;
         if (ps3ntfs_dirnext(d->ntfs, buf, &st) < 0)
            return 0;
         snprintf(name, len, "%s", buf);
         info->dir   = S_ISDIR(st.st_mode);
         info->size  = info->dir ? 0 : (u64)st.st_size;
         info->mtime = usb_ntfs_time(st.st_mtime);
      }
      if (!(name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]))))
         return 1;
   }
}

static void usb_dir_free(int slot)
{
   usb_dir_close_native(&usb_dirs[slot]);
   usb_dirs[slot].used = false;
}

static void usb_dir_rewind(int slot)
{
   struct usb_dir *d = &usb_dirs[slot];
   if (d->dead)
      return;
   usb_dir_close_native(d);
   if (d->vol->exfat)
      d->fat = usb_exfat_opendir(d->vol->info.port, d->path);
   else
   {
      char native[USB_NAME_MAX];
      usb_ntfs_path(d->vol, d->path, native, sizeof(native));
      d->ntfs = ps3ntfs_diropen(native);
   }
   if (!d->fat && !d->ntfs)
      d->dead = true;
}

static int usb_dir_slot(int fd)
{
   int slot = fd - USB_DIR_BASE;
   return (slot >= 0 && slot < USB_DIRS && usb_dirs[slot].used) ? slot : -1;
}

static struct usb_file *usb_file_of(int fd)
{
   int slot = fd - USB_FD_BASE;
   return (slot >= 0 && slot < USB_FILES && usb_files[slot].used)
      ? &usb_files[slot] : NULL;
}

static void usb_file_close_native(struct usb_file *f)
{
   if (f->fat)
      usb_exfat_close(f->fat);
   else if (f->ntfs > 0)
      ps3ntfs_close(f->ntfs);
   f->fat  = NULL;
   f->ntfs = 0;
}

static void usb_fill_stat(struct stat *st, const struct usb_info *info)
{
   memset(st, 0, sizeof(*st));
   st->st_mode    = info->dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
   st->st_nlink   = 1;
   st->st_size    = (off_t)info->size;
   st->st_atime   = info->mtime;
   st->st_mtime   = info->mtime;
   st->st_ctime   = info->mtime;
   st->st_blksize = 64 * 1024;
   st->st_blocks  = (info->size + 511) / 512;
}

/* ---- newlib's calls ---- */

#define USB_PASS(call, ...) \
   (usb_orig.call ? usb_orig.call(__VA_ARGS__) : (r->_errno = ENOSYS, -1))

static int usb_open_r(struct _reent *r, const char *path, int flags, int mode)
{
   const char *rest;
   struct usb_vol *v;
   struct usb_file *f;
   int i, ret = -1;

   usb_take();
   if (!(v = usb_find_or_mount(path, &rest)))
   {
      usb_give();
      return USB_PASS(open_r, r, path, flags, mode);
   }
   if (     (flags & O_ACCMODE) != O_RDONLY
         || (flags & (O_CREAT | O_TRUNC | O_APPEND)))
   {
      r->_errno = EROFS;
      goto out;
   }
   for (i = 0; i < USB_FILES && usb_files[i].used; i++);
   if (i == USB_FILES)
   {
      r->_errno = EMFILE;
      goto out;
   }
   f = &usb_files[i];
   memset(f, 0, sizeof(*f));
   if (v->exfat)
   {
      struct usb_exfat_info fi;
      if (usb_exfat_stat(v->info.port, rest, &fi) && fi.dir)
      {
         r->_errno = EISDIR;
         goto out;
      }
      if (!(f->fat = usb_exfat_open(v->info.port, rest)))
      {
         r->_errno = ENOENT;
         goto out;
      }
   }
   else
   {
      char native[USB_NAME_MAX];
      usb_ntfs_path(v, rest, native, sizeof(native));
      if ((f->ntfs = ps3ntfs_open(native, O_RDONLY, 0)) <= 0)
      {
         int err   = ps3ntfs_errno();
         f->ntfs   = 0;
         r->_errno = err > 0 ? err : ENOENT;
         goto out;
      }
   }
   f->used = true;
   f->vol  = v;
   ret     = USB_FD_BASE + i;
out:
   usb_give();
   return ret;
}

static int usb_close_r(struct _reent *r, int fd)
{
   struct usb_file *f;
   usb_take();
   if (!(f = usb_file_of(fd)))
   {
      usb_give();
      return USB_PASS(close_r, r, fd);
   }
   usb_file_close_native(f);
   f->used = false;
   usb_give();
   return 0;
}

static _ssize_t usb_read_r(struct _reent *r, int fd, void *ptr, size_t len)
{
   struct usb_file *f;
   long got = -1;
   usb_take();
   if (!(f = usb_file_of(fd)))
   {
      usb_give();
      return USB_PASS(read_r, r, fd, ptr, len);
   }
   if (!f->dead)
   {
      if (f->fat)
         got = usb_exfat_read(f->fat, ptr, len);
      else
         got = ps3ntfs_read(f->ntfs, (char*)ptr,
               len > 0x40000000 ? 0x40000000 : len);
   }
   if (got < 0)
      r->_errno = EIO;
   usb_give();
   return (_ssize_t)got;
}

static _ssize_t usb_write_r(struct _reent *r, int fd, const void *ptr,
      size_t len)
{
   if (!usb_file_of(fd))
      return USB_PASS(write_r, r, fd, ptr, len);
   r->_errno = EBADF;
   return -1;
}

static s64 usb_seek(struct _reent *r, struct usb_file *f, s64 pos, int dir)
{
   s64 at = -1;
   if (!f->dead)
   {
      if (f->fat)
         at = usb_exfat_seek(f->fat, pos, dir);
      else
         at = ps3ntfs_seek64(f->ntfs, pos, dir);
   }
   if (at < 0)
      r->_errno = f->dead ? EIO : EINVAL;
   return at < 0 ? -1 : at;
}

static _off_t usb_lseek_r(struct _reent *r, int fd, _off_t pos, int dir)
{
   struct usb_file *f;
   s64 at;
   usb_take();
   if (!(f = usb_file_of(fd)))
   {
      usb_give();
      return USB_PASS(lseek_r, r, fd, pos, dir);
   }
   at = usb_seek(r, f, (s64)pos, dir);
   usb_give();
   return (_off_t)at;
}

static _off64_t usb_lseek64_r(struct _reent *r, int fd, _off64_t pos, int dir)
{
   struct usb_file *f;
   s64 at;
   usb_take();
   if (!(f = usb_file_of(fd)))
   {
      usb_give();
      return USB_PASS(lseek64_r, r, fd, pos, dir);
   }
   at = usb_seek(r, f, (s64)pos, dir);
   usb_give();
   return (_off64_t)at;
}

static int usb_fstat_any(struct _reent *r, struct usb_file *f, struct stat *st)
{
   struct usb_info info;
   memset(&info, 0, sizeof(info));
   if (f->dead)
   {
      r->_errno = EIO;
      return -1;
   }
   if (f->fat)
      info.size = usb_exfat_size(f->fat);
   else
   {
      struct stat nst;
      if (ps3ntfs_fstat(f->ntfs, &nst) < 0)
      {
         r->_errno = EIO;
         return -1;
      }
      info.size  = (u64)nst.st_size;
      info.mtime = usb_ntfs_time(nst.st_mtime);
   }
   usb_fill_stat(st, &info);
   return 0;
}

static int usb_fstat_r(struct _reent *r, int fd, struct stat *st)
{
   struct usb_file *f;
   int ret;
   usb_take();
   if (!(f = usb_file_of(fd)))
   {
      usb_give();
      return USB_PASS(fstat_r, r, fd, st);
   }
   ret = usb_fstat_any(r, f, st);
   usb_give();
   return ret;
}

static int usb_fstat64_r(struct _reent *r, int fd, struct stat *st)
{
   struct usb_file *f;
   int ret;
   usb_take();
   if (!(f = usb_file_of(fd)))
   {
      usb_give();
      return USB_PASS(fstat64_r, r, fd, st);
   }
   ret = usb_fstat_any(r, f, st);
   usb_give();
   return ret;
}

static int usb_stat_any(struct _reent *r, const char *path, struct stat *st,
      bool *ours)
{
   const char *rest;
   struct usb_vol *v;
   struct usb_info info;
   int ret = -1;
   usb_take();
   if (!(v = usb_find_or_mount(path, &rest)))
   {
      usb_give();
      *ours = false;
      return -1;
   }
   *ours = true;
   if (usb_stat_path(v, rest, &info))
   {
      usb_fill_stat(st, &info);
      ret = 0;
   }
   else
      r->_errno = ENOENT;
   usb_give();
   return ret;
}

static int usb_stat_r(struct _reent *r, const char *path, struct stat *st)
{
   bool ours;
   int ret = usb_stat_any(r, path, st, &ours);
   return ours ? ret : USB_PASS(stat_r, r, path, st);
}

static int usb_stat64_r(struct _reent *r, const char *path, struct stat *st)
{
   bool ours;
   int ret = usb_stat_any(r, path, st, &ours);
   return ours ? ret : USB_PASS(stat64_r, r, path, st);
}

static int usb_ftruncate_r(struct _reent *r, int fd, off_t len)
{
   if (!usb_file_of(fd))
      return USB_PASS(ftruncate_r, r, fd, len);
   r->_errno = EBADF;
   return -1;
}

static int usb_fsync_r(struct _reent *r, int fd)
{
   if (!usb_file_of(fd))
      return USB_PASS(fsync_r, r, fd);
   return 0;
}

static bool usb_is_ours(const char *path)
{
   const char *rest;
   bool ours;
   usb_take();
   ours = usb_find(path, &rest) != NULL;
   usb_give();
   return ours;
}

/* The calls that would change a drive */
#define USB_READ_ONLY(test) \
   if (test) { r->_errno = EROFS; return -1; }

static int usb_truncate_r(struct _reent *r, const char *path, off_t len)
{
   USB_READ_ONLY(usb_is_ours(path));
   return USB_PASS(truncate_r, r, path, len);
}

static int usb_link_r(struct _reent *r, const char *old, const char *new_)
{
   USB_READ_ONLY(usb_is_ours(old) || usb_is_ours(new_));
   return USB_PASS(link_r, r, old, new_);
}

static int usb_unlink_r(struct _reent *r, const char *name)
{
   USB_READ_ONLY(usb_is_ours(name));
   return USB_PASS(unlink_r, r, name);
}

static int usb_chmod_r(struct _reent *r, const char *path, mode_t mode)
{
   USB_READ_ONLY(usb_is_ours(path));
   return USB_PASS(chmod_r, r, path, mode);
}

static int usb_rename_r(struct _reent *r, const char *old, const char *new_)
{
   USB_READ_ONLY(usb_is_ours(old) || usb_is_ours(new_));
   return USB_PASS(rename_r, r, old, new_);
}

static int usb_utime_r(struct _reent *r, const char *path,
      const struct utimbuf *times)
{
   USB_READ_ONLY(usb_is_ours(path));
   return USB_PASS(utime_r, r, path, times);
}

static int usb_mkdir_r(struct _reent *r, const char *path, mode_t mode)
{
   USB_READ_ONLY(usb_is_ours(path));
   return USB_PASS(mkdir_r, r, path, mode);
}

static int usb_rmdir_r(struct _reent *r, const char *path)
{
   USB_READ_ONLY(usb_is_ours(path));
   return USB_PASS(rmdir_r, r, path);
}

static DIR *usb_opendir_r(struct _reent *r, const char *dirname)
{
   const char *rest;
   struct usb_vol *v;
   DIR *dirp;
   struct dirent *buf;
   int slot;

   usb_take();
   if (!(v = usb_find_or_mount(dirname, &rest)))
   {
      usb_give();
      if (usb_orig.opendir_r)
         return usb_orig.opendir_r(r, dirname);
      r->_errno = ENOSYS;
      return NULL;
   }
   dirp = (DIR*)calloc(1, sizeof(*dirp));
   buf  = (struct dirent*)calloc(1, sizeof(*buf));
   if (!dirp || !buf)
   {
      free(dirp);
      free(buf);
      r->_errno = ENOMEM;
      usb_give();
      return NULL;
   }
   if ((slot = usb_dir_open(v, rest)) < 0)
   {
      free(dirp);
      free(buf);
      r->_errno = ENOENT;
      usb_give();
      return NULL;
   }
   dirp->dd_fd  = USB_DIR_BASE + slot;
   dirp->dd_buf = buf;
   dirp->dd_len = sizeof(*buf);
   usb_give();
   return dirp;
}

/* The next entry into entry: 1, or 0 at the end */
static int usb_readdir_into(DIR *dirp, int slot, struct dirent *entry)
{
   struct usb_info info;
   if (usb_dir_next(slot, entry->d_name, sizeof(entry->d_name), &info) <= 0)
      return 0;
   entry->d_ino     = 0;
   entry->d_type    = info.dir ? DT_DIR : DT_REG;
   entry->d_namlen  = (uint16_t)strlen(entry->d_name);
   entry->d_reclen  = sizeof(*entry);
   entry->d_seekoff = (uint16_t)dirp->dd_seek++;
   return 1;
}

static struct dirent *usb_readdir_r(struct _reent *r, DIR *dirp)
{
   int slot, got;
   if (!dirp || (slot = usb_dir_slot(dirp->dd_fd)) < 0)
   {
      if (usb_orig.readdir_r)
         return usb_orig.readdir_r(r, dirp);
      r->_errno = ENOSYS;
      return NULL;
   }
   usb_take();
   got = usb_readdir_into(dirp, slot, (struct dirent*)dirp->dd_buf);
   usb_give();
   return got ? (struct dirent*)dirp->dd_buf : NULL;
}

static int usb_readdir_r_r(struct _reent *r, DIR *dirp, struct dirent *entry,
      struct dirent **result)
{
   int slot;
   if (!dirp || (slot = usb_dir_slot(dirp->dd_fd)) < 0)
      return USB_PASS(readdir_r_r, r, dirp, entry, result);
   usb_take();
   *result = usb_readdir_into(dirp, slot, entry) ? entry : NULL;
   usb_give();
   return 0;
}

static int usb_closedir_r(struct _reent *r, DIR *dirp)
{
   int slot;
   if (!dirp || (slot = usb_dir_slot(dirp->dd_fd)) < 0)
      return USB_PASS(closedir_r, r, dirp);
   usb_take();
   usb_dir_free(slot);
   usb_give();
   free(dirp->dd_buf);
   free(dirp);
   return 0;
}

static void usb_rewinddir_r(struct _reent *r, DIR *dirp)
{
   int slot;
   if (!dirp || (slot = usb_dir_slot(dirp->dd_fd)) < 0)
   {
      if (usb_orig.rewinddir_r)
         usb_orig.rewinddir_r(r, dirp);
      return;
   }
   usb_take();
   usb_dir_rewind(slot);
   dirp->dd_seek = 0;
   usb_give();
}

static void usb_seekdir_r(struct _reent *r, DIR *dirp, long int loc)
{
   if (!dirp || usb_dir_slot(dirp->dd_fd) < 0)
   {
      if (usb_orig.seekdir_r)
         usb_orig.seekdir_r(r, dirp, loc);
   }
   /* Not supported on the drives: the position stays */
}

static long int usb_telldir_r(struct _reent *r, DIR *dirp)
{
   if (!dirp || usb_dir_slot(dirp->dd_fd) < 0)
      return USB_PASS(telldir_r, r, dirp);
   return dirp->dd_seek;
}

static void usb_init(void)
{
   static const sys_lwmutex_attr_t attr = {
      SYS_LWMUTEX_ATTR_PROTOCOL, SYS_LWMUTEX_ATTR_RECURSIVE, "usbdrv"
   };
   if (usb_ready)
      return;
   sysLwMutexCreate(&usb_lock, &attr);
   usb_orig = __syscalls;
   __syscalls.open_r      = usb_open_r;
   __syscalls.close_r     = usb_close_r;
   __syscalls.read_r      = usb_read_r;
   __syscalls.write_r     = usb_write_r;
   __syscalls.lseek_r     = usb_lseek_r;
   __syscalls.lseek64_r   = usb_lseek64_r;
   __syscalls.fstat_r     = usb_fstat_r;
   __syscalls.fstat64_r   = usb_fstat64_r;
   __syscalls.stat_r      = usb_stat_r;
   __syscalls.stat64_r    = usb_stat64_r;
   __syscalls.ftruncate_r = usb_ftruncate_r;
   __syscalls.truncate_r  = usb_truncate_r;
   __syscalls.fsync_r     = usb_fsync_r;
   __syscalls.link_r      = usb_link_r;
   __syscalls.unlink_r    = usb_unlink_r;
   __syscalls.chmod_r     = usb_chmod_r;
   __syscalls.rename_r    = usb_rename_r;
   __syscalls.utime_r     = usb_utime_r;
   __syscalls.mkdir_r     = usb_mkdir_r;
   __syscalls.rmdir_r     = usb_rmdir_r;
   __syscalls.opendir_r   = usb_opendir_r;
   __syscalls.readdir_r   = usb_readdir_r;
   __syscalls.readdir_r_r = usb_readdir_r_r;
   __syscalls.closedir_r  = usb_closedir_r;
   __syscalls.rewinddir_r = usb_rewinddir_r;
   __syscalls.seekdir_r   = usb_seekdir_r;
   __syscalls.telldir_r   = usb_telldir_r;
   usb_ready = true;
}

/* ---- the system's sysFs calls ---- */

s32 ps3_usb_fs_stat(const char *path, sysFSStat *st)
{
   const char *rest;
   struct usb_vol *v;
   struct usb_info info;
   s32 ret = USB_FS_ENOENT;
   if (!usb_ready)
   {
      if (!usb_is_usb_prefix(path))
         return sysFsStat(path, st);
      usb_init();
   }
   usb_take();
   if (!(v = usb_find_or_mount(path, &rest)))
   {
      usb_give();
      return sysFsStat(path, st);
   }
   if (usb_stat_path(v, rest, &info))
   {
      memset(st, 0, sizeof(*st));
      st->st_mode    = info.dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
      st->st_atime   = info.mtime;
      st->st_mtime   = info.mtime;
      st->st_ctime   = info.mtime;
      st->st_size    = info.size;
      st->st_blksize = 64 * 1024;
      ret            = 0;
   }
   usb_give();
   return ret;
}

s32 ps3_usb_fs_opendir(const char *path, s32 *fd)
{
   const char *rest;
   struct usb_vol *v;
   int slot;
   if (!usb_ready)
   {
      if (!usb_is_usb_prefix(path))
         return sysFsOpendir(path, fd);
      usb_init();
   }
   usb_take();
   if (!(v = usb_find_or_mount(path, &rest)))
   {
      usb_give();
      return sysFsOpendir(path, fd);
   }
   slot = usb_dir_open(v, rest);
   usb_give();
   if (slot < 0)
      return USB_FS_ENOENT;
   *fd = USB_DIR_BASE + slot;
   return 0;
}

s32 ps3_usb_fs_readdir(s32 fd, sysFSDirent *entry, u64 *nread)
{
   struct usb_info info;
   int slot;
   if (!usb_ready || (slot = usb_dir_slot(fd)) < 0)
      return sysFsReaddir(fd, entry, nread);
   usb_take();
   if (usb_dir_next(slot, entry->d_name, sizeof(entry->d_name), &info) > 0)
   {
      size_t n        = strlen(entry->d_name);
      entry->d_type   = info.dir ? 1 : 2;   /* directory, regular file */
      entry->d_namlen = (u8)(n > 255 ? 255 : n);
      *nread          = sizeof(*entry);
   }
   else
      *nread = 0;
   usb_give();
   return 0;
}

s32 ps3_usb_fs_closedir(s32 fd)
{
   int slot;
   if (!usb_ready || (slot = usb_dir_slot(fd)) < 0)
      return sysFsClosedir(fd);
   usb_take();
   usb_dir_free(slot);
   usb_give();
   return 0;
}

/* ---- mounting ---- */

static uint32_t usb_sector_size(int port)
{
   device_info_t info;
   memset(&info, 0, sizeof(info));
   info.unknown03 = 0x12345678;
   if (sys_storage_get_device_info(usb_device_id(port), &info) != 0)
      return 0;
   return info.sector_size;
}

static uint32_t usb_le32(const uint8_t *p)
{
   return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16
      | (uint32_t)p[3] << 24;
}

static uint64_t usb_le64(const uint8_t *p)
{
   return (uint64_t)usb_le32(p) | (uint64_t)usb_le32(p + 4) << 32;
}

/* The NTFS partitions of a GPT drive, up to max; *gpt says whether the drive
 * has a GPT at all */
static int usb_gpt_ntfs(const DISC_INTERFACE *disc, uint32_t ss,
      sec_t *out, int max, bool *gpt)
{
   static const uint8_t unused[16] = {0};
   uint8_t *header = (uint8_t*)memalign(64, ss);
   uint8_t *table  = (uint8_t*)memalign(64, ss);
   uint8_t *boot   = (uint8_t*)memalign(64, ss);
   int found       = 0;
   *gpt            = false;
   if (     header && table && boot
         && disc->readSectors(1, 1, header)
         && !memcmp(header, "EFI PART", 8))
   {
      uint64_t first_entry = usb_le64(header + 72);
      uint32_t count       = usb_le32(header + 80);
      uint32_t size        = usb_le32(header + 84);
      *gpt = true;
      if (     size >= 128 && size <= ss && !(ss % size) && count <= 256
            && first_entry <= 0xFFFFFFFFull)
      {
         uint32_t per = ss / size, i;
         for (i = 0; i < count && found < max; i++)
         {
            const uint8_t *e;
            uint64_t start;
            if (     !(i % per)
                  && !disc->readSectors((sec_t)(first_entry + i / per), 1, table))
               break;
            e = table + (i % per) * size;
            if (!memcmp(e, unused, 16))
               continue;
            start = usb_le64(e + 32);
            if (!start || start > 0xFFFFFFFFull)
               continue;
            if (     disc->readSectors((sec_t)start, 1, boot)
                  && !memcmp(boot + 3, "NTFS    ", 8))
               out[found++] = (sec_t)start;
         }
      }
   }
   free(header);
   free(table);
   free(boot);
   return found;
}

/* Whether an NTFS partition ends before sector 2^32. libntfs_ext's sector
 * numbers are 32 bits: past that point its reads wrap around to the start of
 * the drive and return the wrong data instead of failing */
static bool usb_ntfs_fits(const DISC_INTERFACE *disc, uint32_t ss, sec_t start)
{
   uint8_t *boot = (uint8_t*)memalign(64, ss);
   bool fits     = false;
   if (boot && disc->readSectors(start, 1, boot)
         && !memcmp(boot + 3, "NTFS    ", 8))
   {
      uint32_t bps   = (uint32_t)boot[11] | (uint32_t)boot[12] << 8;
      uint64_t count = usb_le64(boot + 40);
      if (bps >= 256 && bps <= 4096)
         fits = (uint64_t)start + (count * bps + ss - 1) / ss <= 0xFFFFFFFFull;
   }
   free(boot);
   return fits;
}

static struct usb_vol *usb_new_vol(void)
{
   size_t i;
   for (i = 0; i < PS3_USB_DRIVES_MAX; i++)
      if (!usb_vols[i].used)
      {
         memset(&usb_vols[i], 0, sizeof(usb_vols[i]));
         return &usb_vols[i];
      }
   return NULL;
}

/* Returns true if the probe reached a definitive conclusion (mounted or
 * confirmed non-NTFS/exFAT); returns false on transient open/spin-up errors
 * so subsequent scans will retry without requiring a physical replug. */
static bool usb_probe(int port)
{
   const DISC_INTERFACE *disc = usb_disc[port];
   uint32_t ss                = 0;
   sec_t starts[26];
   int n = 0, i, tries, mounted = 0;
   bool gpt;
   struct usb_vol *v;
   char label[64];

   for (tries = 0; tries < 3; tries++)
   {
      ss = usb_sector_size(port);
      if (ss >= 512 && ss <= 4096 && !(ss & (ss - 1)))
         break;
      if (tries < 2)
         usleep(100000);
   }
   if (ss < 512 || ss > 4096 || (ss & (ss - 1)))
   {
      usb_say("USB %d reports %u-byte sectors: not read", port, (unsigned)ss);
      return ss != 0;
   }
   for (tries = 0; tries < 3; tries++)
   {
      if (disc->startup() && disc->isInserted())
         break;
      PS3_NTFS_Shutdown(port);
      if (tries < 2)
         usleep(100000);
   }
   if (tries == 3)
   {
      usb_say("USB %d: the drive could not be opened", port);
      return false;
   }
   n = usb_gpt_ntfs(disc, ss, starts, 26, &gpt);
   if (!gpt)
   {
      sec_t *parts = NULL;
      int count    = ntfsFindPartitions(disc, &parts);
      for (i = 0; i < count && parts && n < 26; i++)
         starts[n++] = parts[i];
      free(parts);
   }
   for (i = 0; i < n; i++)
   {
      char dev[8];
      if (!usb_ntfs_fits(disc, ss, starts[i]))
      {
         usb_say("USB %d: the NTFS partition at sector %u reaches past 2 TiB "
               "and is not mounted", port, (unsigned)starts[i]);
         continue;
      }
      if (!(v = usb_new_vol()))
         break;
      snprintf(dev, sizeof(dev), "ntfs%d%c", port, 'a' + mounted);
      snprintf(v->name, sizeof(v->name), "%s", dev);
      if (!ntfsMount(v->name, disc, starts[i], USB_NTFS_CACHE_PAGES,
               USB_NTFS_CACHE_PAGE, NTFS_READ_ONLY | NTFS_IGNORE_HIBERFILE))
      {
         usb_say("USB %d: the NTFS partition at sector %u could not be mounted",
               port, (unsigned)starts[i]);
         continue;
      }
      {
         const char *name = ntfsGetVolumeName(v->name);
         v->used = true;
         snprintf(v->info.root, sizeof(v->info.root), "/%s:/", dev);
         snprintf(v->info.kind, sizeof(v->info.kind), "NTFS");
         snprintf(v->info.label, sizeof(v->info.label), "%s", name ? name : "");
         v->info.port = port;
         v->root_len  = strlen(v->info.root) - 1;
         usb_say("%s mounted (USB %d, NTFS, \"%s\")", v->info.root, port,
               v->info.label);
         mounted++;
      }
   }
   if (mounted)
      return true;
   if ((v = usb_new_vol()) && usb_exfat_mount(port, label, sizeof(label)))
   {
      v->used  = true;
      v->exfat = true;
      snprintf(v->name, sizeof(v->name), "%d", port);
      snprintf(v->info.root, sizeof(v->info.root), "/exfat%d:/", port);
      snprintf(v->info.kind, sizeof(v->info.kind), "exFAT");
      snprintf(v->info.label, sizeof(v->info.label), "%s", label);
      v->info.port = port;
      v->root_len  = strlen(v->info.root) - 1;
      usb_say("%s mounted (USB %d, exFAT, \"%s\")", v->info.root, port, label);
      return true;
   }
   PS3_NTFS_Shutdown(port);
   usb_say("USB %d is not NTFS or exFAT", port);
   return true;
}

static void usb_unmount_port(int port, bool pulled)
{
   size_t i;
   bool any = false;
   for (i = 0; i < PS3_USB_DRIVES_MAX; i++)
   {
      struct usb_vol *v = &usb_vols[i];
      int j;
      if (!v->used || v->info.port != port)
         continue;
      /* What is still open on it reads as an error from now on */
      for (j = 0; j < USB_FILES; j++)
         if (usb_files[j].used && usb_files[j].vol == v && !usb_files[j].dead)
         {
            usb_file_close_native(&usb_files[j]);
            usb_files[j].dead = true;
         }
      for (j = 0; j < USB_DIRS; j++)
         if (usb_dirs[j].used && usb_dirs[j].vol == v && !usb_dirs[j].dead)
         {
            usb_dir_close_native(&usb_dirs[j]);
            usb_dirs[j].dead = true;
         }
      if (v->exfat)
         usb_exfat_unmount(port);
      else
         ntfsUnmount(v->name, pulled);
      usb_say("%s %s", v->info.root, pulled ? "was pulled out" : "unmounted");
      v->used = false;
      any     = true;
   }
   if (any)
      PS3_NTFS_Shutdown(port);
}

void ps3_usb_drives_init(void)
{
   usb_init();
}

void ps3_usb_drives_scan(void)
{
   int port;
   usb_init();
   usb_take();
   for (port = 0; port < USB_PORTS; port++)
   {
      char sys[16];
      sysFSStat st;
      size_t i;
      bool mine = false, system, inserted;
      for (i = 0; i < PS3_USB_DRIVES_MAX; i++)
         mine |= usb_vols[i].used && usb_vols[i].info.port == port;
      /* A port the system mounted holds a FAT32 drive: left to the system */
      snprintf(sys, sizeof(sys), "/dev_usb%03d", port);
      system   = sysFsStat(sys, &st) == 0;
      inserted = !system && PS3_NTFS_IsInserted(port);
      if (mine && !inserted)
         usb_unmount_port(port, true);
      else if (!mine && inserted && !usb_tried[port])
      {
         /* Only suppress re-probing when usb_probe reached a definitive result */
         if (usb_probe(port))
            usb_tried[port] = true;
      }
      if (!inserted)
         usb_tried[port] = false;
   }
   usb_scanned = true;
   usb_give();
}

void ps3_usb_drives_rescan(void)
{
   int port;
   usb_init();
   usb_take();
   for (port = 0; port < USB_PORTS; port++)
   {
      size_t i;
      bool mine = false;
      for (i = 0; i < PS3_USB_DRIVES_MAX; i++)
         mine |= usb_vols[i].used && usb_vols[i].info.port == port;
      if (!mine)
         usb_tried[port] = false;
   }
   ps3_usb_drives_scan();
   usb_give();
}

void ps3_usb_drives_unmount(void)
{
   int port;
   if (!usb_ready)
      return;
   usb_take();
   for (port = 0; port < USB_PORTS; port++)
   {
      usb_unmount_port(port, false);
      usb_tried[port] = false;
   }
   usb_scanned = false;
   usb_give();
}

size_t ps3_usb_drives_list(struct ps3_usb_drive *out, size_t max)
{
   size_t n = 0, i, j;
   if (!usb_ready)
      return 0;
   usb_take();
   for (i = 0; i < PS3_USB_DRIVES_MAX && n < max; i++)
   {
      if (!usb_vols[i].used)
         continue;
      /* In port and partition order */
      for (j = n; j > 0 && (out[j - 1].port > usb_vols[i].info.port
               || (out[j - 1].port == usb_vols[i].info.port
                  && strcmp(out[j - 1].root, usb_vols[i].info.root) > 0)); j--)
         out[j] = out[j - 1];
      out[j] = usb_vols[i].info;
      n++;
   }
   usb_give();
   return n;
}

bool ps3_usb_drives_handles(const char *path)
{
   return usb_ready && usb_is_ours(path);
}
