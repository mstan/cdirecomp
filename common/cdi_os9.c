/*
 * cdi_os9.c — OS-9/68000 module header/CRC validation over flat buffers.
 * See cdi_os9.h.
 */
#include "cdi_os9.h"
#include <string.h>

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
static uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

uint32_t os9_module_crc24(const uint8_t *data, uint32_t len) {
    /* Standard OS-9 CRC: poly 0x800063, seeded 0xFFFFFF, MSB-first. */
    uint32_t crc = 0x00FFFFFFu;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i] << 16;
        for (int b = 0; b < 8; b++) {
            crc <<= 1;
            if (crc & 0x01000000u) crc ^= 0x800063u;
        }
        crc &= 0x00FFFFFFu;
    }
    return crc;
}

/* OS-9/68000 module header check word (M$Parity, offset 0x2E): the XOR of all
 * header words [0x00..0x2E] must equal 0xFFFF on a valid header. */
static bool os9_header_parity_ok(const uint8_t *m, uint32_t avail) {
    if (avail < OS9_MODULE_HDR_SIZE) return false;
    uint16_t x = 0;
    for (uint32_t o = 0; o <= 0x2E; o += 2) x ^= be16(m + o);
    return x == 0xFFFFu;
}

int os9_scan_buffer(const uint8_t *buf, uint64_t len, Os9Module *out, int max_out) {
    int found = 0;
    for (uint64_t o = 0; o + OS9_MODULE_HDR_SIZE <= len; o += 2) {
        if (!(buf[o] == 0x4A && buf[o + 1] == 0xFC)) continue;
        uint32_t avail = (uint32_t)((len - o > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (len - o));
        if (!os9_header_parity_ok(buf + o, avail)) continue;  /* reject 0x4AFC false hits */
        uint32_t module_size = be32(buf + o + 0x04);
        if (module_size < OS9_MODULE_HDR_SIZE + 3u || module_size > avail)
            continue;

        if (found < max_out) {
            Os9Module *mod = &out[found];
            memset(mod, 0, sizeof(*mod));
            mod->logical_offset    = o;
            mod->lba               = 0;     /* caller maps offset -> LBA / ROM addr */
            mod->size              = module_size;
            mod->type              = buf[o + 0x12];
            mod->lang              = buf[o + 0x13];
            mod->header_parity_ok  = true;
            uint32_t nameoff       = be32(buf + o + 0x0C);
            if (nameoff >= OS9_MODULE_HDR_SIZE && nameoff < module_size - 3u) {
                const uint8_t *ns = buf + o + nameoff;
                uint64_t room = module_size - 3u - nameoff;
                uint64_t k = 0;
                for (; k < 63 && k < room; k++) {
                    uint8_t c = ns[k];
                    if (!c) break;
                    mod->name[k] = (char)(c & 0x7F);     /* strip high-bit terminator flag */
                    if (c & 0x80) { k++; break; }        /* high bit set = last char */
                }
                mod->name[k < 63 ? k : 63] = '\0';
            }
            if (mod->size >= OS9_MODULE_HDR_SIZE && (o + mod->size) <= len)
                mod->crc_ok = (os9_module_crc24(buf + o, mod->size) ==
                               OS9_MODULE_CRC_RESIDUE);
        }
        found++;
    }
    return found;
}
