#ifndef DISKIO_H
#define DISKIO_H

#ifdef __cplusplus
extern "C" {
#endif

typedef BYTE DSTATUS;

typedef enum {
    RES_OK,     /* 0: Successful */
    RES_ERROR,  /* 1: R/W Error */
    RES_WRPRT,  /* 2: Write Protected */
    RES_NOTRDY, /* 3: Not Ready */
    RES_PARERR, /* 4: Invalid Parameter */
} DRESULT;

DSTATUS disk_initialize(BYTE pdrv);
DSTATUS disk_status(BYTE pdrv);
DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count);
DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count);
DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff);

#define STA_NOINIT  0x01 /* Drive not initialized */
#define STA_NODISK  0x02 /* No medium in the drive */
#define STA_PROTECT 0x04 /* Write protected */

#define CTRL_SYNC        0 /* Complete pending write process (needed at FF_FS_READONLY == 0) */
#define GET_SECTOR_COUNT 1 /* Get media size (needed at FF_USE_MKFS == 1) */
#define GET_SECTOR_SIZE  2 /* Get sector size (needed at FF_MAX_SS != FF_MIN_SS) */
#define GET_BLOCK_SIZE   3 /* Get erase block size (needed at FF_USE_MKFS == 1) */
#define CTRL_TRIM        4 /* Inform device that the data on the block of sectors is no longer used  */
#define MMC_GET_TYPE     50   /* Get card type */
#define MMC_GET_CSD      51   /* Read CSD */
#define MMC_GET_CID      52   /* Read CID */
#define MMC_GET_OCR      53   /* Read OCR */
#define MMC_GET_SDSTAT   54   /* Read SD status */
#define CT_MMC3          0x01 /* MMC ver 3 */
#define CT_MMC4          0x02 /* MMC ver 4+ */
#define CT_MMC           0x03 /* MMC */
#define CT_SDC1          0x02 /* SDC ver 1 */
#define CT_SDC2          0x04 /* SDC ver 2+ */
#define CT_SDC           0x0C /* SDC */
#define CT_BLOCK         0x10 /* Block addressing */

#ifdef __cplusplus
}
#endif

#endif
