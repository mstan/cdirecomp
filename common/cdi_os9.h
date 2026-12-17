/*
 * cdi_os9.h — OS-9/68000 module inventory for CD-i program code.
 *
 * CD-RTOS loads relocatable OS-9/68000 modules (sync word 0x4AFC) into RAM at
 * run time. This scanner validates module headers in any flat byte buffer: the
 * BIOS ROM, or one file read from a disc through disc_parser.h. It performs no
 * disc or file I/O itself.
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#define OS9_MODULE_SYNC      0x4AFCu  /* M$ID — also the 68K ILLEGAL opcode */
#define OS9_MODULE_HDR_SIZE   0x30u   /* standard OS-9/68000 module header */
#define OS9_MODULE_CRC_RESIDUE 0x800FE3u /* complemented three-byte CRC footer */

/* One discovered OS-9/68000 module candidate. */
typedef struct {
    uint64_t logical_offset;  /* byte offset within the concatenated Form-1 stream */
    uint32_t lba;             /* sector containing the sync word */
    uint32_t size;            /* M$Size (module length in bytes) */
    uint32_t file_offset;     /* offset inside owning disc file (0 for ROM scan) */
    char file_path[256];      /* owning directory entry; empty for ROM scan */
    uint8_t  type;            /* M$Type (e.g. Prog=0x1, Subr, Data, Device, ...) */
    uint8_t  lang;            /* M$Lang (e.g. 68000 objode = 0x1) */
    char     name[64];        /* M$Name string (high-bit terminator stripped) */
    bool     header_parity_ok;/* trusted validator: header check word == 0xFFFF */
    bool     crc_ok;          /* complete module, including complemented footer */
} Os9Module;

/* Core scan over a flat byte buffer, shared by the disc scan and the BIOS-ROM
 * scan: find 0x4AFC OS-9 modules validated by header parity. Fills
 * logical_offset = byte offset within `buf`. Returns count (fills up to max_out). */
int os9_scan_buffer(const uint8_t *buf, uint64_t len, Os9Module *out, int max_out);

/* OS-9/68000 CRC-24 (poly 0x800063, init 0xFFFFFF). Including the
 * complemented CRC footer produces OS9_MODULE_CRC_RESIDUE, not zero. */
uint32_t os9_module_crc24(const uint8_t *data, uint32_t len);
