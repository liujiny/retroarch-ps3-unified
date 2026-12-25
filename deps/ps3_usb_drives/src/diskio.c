/* FatFs's disk layer on the PS3, read-only: sectors come through libntfs_ext's
 * PS3_NTFS_ReadSectors, which opens the raw USB device. Volume N is USB port N.
 *
 * The system's storage calls take a 32-bit start sector, so nothing past
 * sector 2^32 (2 TiB at 512-byte sectors) can be read: a file stored there
 * reads as an error. */
#include <stdbool.h>
#include <stdint.h>

#include "ff.h"
#include "diskio.h"
#include "storage.h"
#include "usb_exfat.h"

typedef uint32_t sec_t;
extern bool PS3_NTFS_Startup(uint64_t id, int fd);
extern bool PS3_NTFS_ReadSectors(int fd, sec_t sector, sec_t count, void *buffer);

/* The system's device IDs of USB ports 0 to 7 (as libntfs_ext's ps3_io.c) */
static const uint64_t usb_device[8] = {
   0x010300000000000AULL, 0x010300000000000BULL, 0x010300000000000CULL,
   0x010300000000000DULL, 0x010300000000000EULL, 0x010300000000000FULL,
   0x010300000000001FULL, 0x0103000000000020ULL
};

static DSTATUS usb_status[8] = {
   STA_NOINIT, STA_NOINIT, STA_NOINIT, STA_NOINIT,
   STA_NOINIT, STA_NOINIT, STA_NOINIT, STA_NOINIT
};
static uint32_t usb_sector_size[8];
static uint64_t usb_sector_count[8];

DSTATUS disk_status(BYTE pdrv)
{
   return pdrv < 8 ? usb_status[pdrv] : STA_NOINIT;
}

DSTATUS disk_initialize(BYTE pdrv)
{
   device_info_t info;
   if (pdrv >= 8)
      return STA_NOINIT;
   memset(&info, 0, sizeof(info));
   info.unknown03     = 0x12345678;
   info.sector_size   = 0;
   info.total_sectors = 0;
   if (     sys_storage_get_device_info(usb_device[pdrv], &info) != 0
         || info.sector_size < FF_MIN_SS || info.sector_size > FF_MAX_SS
         || (info.sector_size & (info.sector_size - 1))
         || !PS3_NTFS_Startup(usb_device[pdrv], pdrv))
      return usb_status[pdrv] = STA_NOINIT | STA_NODISK;
   usb_sector_size[pdrv]  = info.sector_size;
   usb_sector_count[pdrv] = info.total_sectors;
   return usb_status[pdrv] = STA_PROTECT;
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
   if (     pdrv >= 8 || (usb_status[pdrv] & STA_NOINIT) || !count
         || (uint64_t)sector + count > 0xFFFFFFFFull
         || (usb_sector_count[pdrv]
            && (uint64_t)sector + count > usb_sector_count[pdrv]))
      return RES_PARERR;
   return PS3_NTFS_ReadSectors(pdrv, (sec_t)sector, (sec_t)count, buff)
      ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
   if (pdrv >= 8 || (usb_status[pdrv] & STA_NOINIT))
      return RES_NOTRDY;
   switch (cmd)
   {
      case CTRL_SYNC:
         return RES_OK;
      case GET_SECTOR_SIZE:
         *(WORD*)buff = (WORD)usb_sector_size[pdrv];
         return RES_OK;
      case GET_SECTOR_COUNT:
         *(LBA_t*)buff = (LBA_t)usb_sector_count[pdrv];
         return RES_OK;
      case GET_BLOCK_SIZE:
         *(DWORD*)buff = 1;
         return RES_OK;
      default:
         break;
   }
   return RES_PARERR;
}

void usb_exfat_disk_forget(int port)
{
   if (port >= 0 && port < 8)
      usb_status[port] = STA_NOINIT;
}
