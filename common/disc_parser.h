/*
 * disc_parser.h — CD-i (Green Book) disc filesystem and OS-9 module parsing.
 *
 * CD-i program code does NOT live in a flat ROM the way a Genesis cartridge
 * does. A CD-i title is a Green Book Mode-2 CD whose data track contains a
 * CD-i/ISO-9660 file system; the executable payload is a set of OS-9/68000
 * relocatable *modules* (sync word 0x4AFC) that CD-RTOS loads and relocates
 * into RAM at run time.
 *
 * The image container is read by RetroPortingToolKit/recomp-image-core
 * (CUE/BIN with one or more BINARY files, CHD, bare raw BIN). This adapter
 * owns only CD-i interpretation: Mode-2 sector bodies and subheaders, the
 * CD-i/ISO-9660 directory tree and module discovery in its files. Sector
 * numbers are the core's logical disc LBAs.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <recomp_image/image.h>
#include "cdi_os9.h"

#define CDI_RAW_SECTOR_SIZE   2352u
#define CDI_MODE2_FORM1_DATA   2048u  /* Form-1 user data bytes */
#define CDI_MODE2_FORM2_DATA   2324u  /* Form-2 user data bytes */
#define CDI_MODE2_SECTOR_BODY  2340u  /* header(4) + subheader(8) + payload */
#define CDI_SECTOR_BODY_OFF      12u  /* bytes following the raw sync field */
#define CDI_SECTOR_DATA_OFF      24u  /* sync(12) + header(4) + subheader(8) */
#define CDI_VOLUME_DESC_LBA      16u  /* ISO-9660 / CD-i volume descriptor */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char      path[1024];     /* the .cue/.chd/.bin the caller opened */
    char      bin_path[1024]; /* file holding the data track: the CUE's BINARY, else path */
    recomp_image_handle *image;
    uint32_t  sector_count;   /* logical disc sectors reported by the core */
    int       track_mode;     /* raw header mode byte of the data track (2 = CD-i) */
} CdiDisc;

typedef struct {
    char path[256];
    uint32_t lba;
    uint32_t size;
} CdiFile;

/* Open any image recomp-image-core mounts; requires raw 2352-byte sectors. */
bool cdi_disc_open(const char *image_path, CdiDisc *out);
void cdi_disc_close(CdiDisc *d);

/* Resolve the file holding the data track with the core's CUE parser. */
bool cdi_image_data_file(const char *image_path, char *out, size_t capacity);

/* SHA-256 of the complete raw sector stream (sector_count * 2352 bytes) read
 * through the core. For a single-file raw BIN it equals the file's SHA-256;
 * a CHD of the same disc gives the same value. */
bool cdi_disc_sha256(CdiDisc *d, uint8_t digest[32]);

/* Complete raw sector: sync, header, subheader, payload and EDC/ECC. */
bool cdi_read_sector_raw(CdiDisc *d, uint32_t lba, uint8_t buf[CDI_RAW_SECTOR_SIZE]);

/* Copy Form-1 user bytes. Rejects Form-2 sectors and mismatched subheaders. */
bool cdi_read_sector_form1(CdiDisc *d, uint32_t lba, uint8_t buf[CDI_MODE2_FORM1_DATA]);

/* Enumerate bounded ISO-9660/CD-i file extents. Returns total file count,
 * filling up to max_out entries, or -1 on malformed/unsupported metadata. */
int cdi_list_files(CdiDisc *d, CdiFile *out, int max_out);

/* Preserve the file's sector-relative layout, replacing valid Form-2
 * audio/video sectors with zeros. Buffer capacity must cover file->size. */
bool cdi_read_file_form1(CdiDisc *d, const CdiFile *file, uint8_t *buf, uint32_t capacity);

/* Copy the 2340 bytes presented by the Mono-III/IV CIAP data buffers: the
 * Mode-2 header, duplicated subheader, payload, and trailing EDC/ECC bytes,
 * with only the 12-byte raw-sector sync field removed. */
bool cdi_read_sector_body(CdiDisc *d, uint32_t lba,
                          uint8_t buf[CDI_MODE2_SECTOR_BODY]);

/* Read + print the volume descriptor at LBA 16 (standard id "CD-I "/"CD001"). */
bool cdi_read_volume_descriptor(CdiDisc *d);

/* Scan each directory file independently, excluding Form-2 payloads and
 * preventing a module from crossing its owning file's end. Returns total
 * complete headers, or -1 on invalid filesystem/media metadata. */
int cdi_scan_os9_modules(CdiDisc *d, Os9Module *out, int max_out);

#ifdef __cplusplus
}
#endif
