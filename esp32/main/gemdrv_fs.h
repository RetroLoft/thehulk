// GEMDRIVE storage: the GEMDOS calls for the cartridge drives, by drive slot. A slot is a
// folder on the microSD card, a TNFS share, or the flash drive (a FAT volume in the ESP32's
// flash, see flashfs.h). All three can be written, except the files built into the firmware
// (the configuration program, the STinG installer): they show in the root of the flash drive
// and are read-only.
// Paths are Atari paths ("C:\DIR\FILE.PRG", or relative to the current folder);
// results are GEMDOS error codes (negative) or values.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define FS_DTA_SIZE  44
#define FS_MAX_SLOTS 9

void fs_set_sd_slot(int slot, const char *sd_path);
void fs_set_tnfs_slot(int slot, const char *host, uint16_t port, const char *mount);
void fs_set_flash_slot(int slot);
void fs_reset(void);
// The card is gone: its open files and searches are forgotten
void fs_sd_removed(void);

// A folder on the card for an SD drive ("/HD", "\\GAMES\\ST"): FS_SD_FOLDER_* below.
// create: make it (and the folders above it) when it is not there.
#define FS_SD_FOLDER_THERE      0
#define FS_SD_FOLDER_MISSING    1
#define FS_SD_FOLDER_NO_CARD    2
#define FS_SD_FOLDER_CREATED    3
#define FS_SD_FOLDER_FAILED     4   // not created: a name that is not 8.3, the card is full, ...
#define FS_SD_FOLDER_IS_FILE    5
int fs_sd_folder(const char *sd_path, bool create);

// The DTA is filled in the Atari's byte order (dta[0] is the byte at the DTA address)
// The first bytes of a DTA (reserved for GEMDOS) say that the search is ours: when the ESP32
// has forgotten it, GEMDRIVE answers Fsnext with "no more files" instead of handing a DTA
// to TOS that TOS never filled (TOS then crashes). 'T', 'H', 'K', 0
#define FS_DTA_MAGIC 0x54484B00
static inline void fs_mark_dta(uint8_t *dta)
{
    dta[0] = (uint8_t)(FS_DTA_MAGIC >> 24);
    dta[1] = (uint8_t)(FS_DTA_MAGIC >> 16);
    dta[2] = (uint8_t)(FS_DTA_MAGIC >> 8);
    dta[3] = (uint8_t)FS_DTA_MAGIC;
}

int16_t fs_fsfirst(int slot, uint32_t dta, const char *path, uint16_t attribs, uint8_t *dta_out);
int16_t fs_fsnext(uint32_t dta, uint8_t *dta_out);
bool fs_dta_exists(uint32_t dta);
bool fs_dta_release(uint32_t dta);

int32_t fs_fopen(int slot, const char *path, uint16_t mode);
int32_t fs_fread(uint16_t handle, uint8_t *buf, uint32_t len);
// The process (its basepage) that opens the next files; fs_pterm closes the files of one
// that ends, as TOS does with its own. Returns how many.
void fs_set_owner(uint32_t basepage);
int fs_pterm(uint32_t basepage);
int32_t fs_fcreate(int slot, const char *path, uint16_t attr);
// Writes at the file position; fs_fwrite_commit moves it on, after the checksum is confirmed
int32_t fs_fwrite(uint16_t handle, const uint8_t *buf, uint32_t len);
int16_t fs_fwrite_commit(uint16_t handle, uint32_t len);
int16_t fs_fdelete(int slot, const char *path);
int16_t fs_dcreate(int slot, const char *path);
int16_t fs_ddelete(int slot, const char *path);
int32_t fs_frename(int slot, int slot_to, const char *from, const char *to);
uint32_t fs_free_clusters(int slot);
int16_t fs_fclose(uint16_t handle);
int32_t fs_fseek(uint16_t handle, int32_t offset, uint16_t mode);
int32_t fs_fdatime(uint16_t handle, uint16_t *time, uint16_t *date);
int32_t fs_fdatime_set(uint16_t handle, uint16_t time, uint16_t date);
int32_t fs_fattrib(int slot, const char *path, uint16_t flag, uint16_t attr);

int16_t fs_dsetpath(int slot, const char *path);
const char *fs_dgetpath(int slot);
