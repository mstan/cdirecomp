/*
 * disc_parser.c — CD-i Green Book filesystem adapter.
 *
 * Image containers (CUE/BIN, CHD, bare raw BIN) are read by the pinned
 * recomp-image-core; this file only interprets CD-i sector bodies, the CD-i /
 * ISO-9660 directory tree and the OS-9 modules inside its files.
 */
#define _CRT_SECURE_NO_WARNINGS
#include "disc_parser.h"
#include "cdi_sha256.h"
#include <stdlib.h>
#include <string.h>

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}
static uint16_t be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

bool cdi_disc_open(const char *path, CdiDisc *out) {
    uint8_t raw[CDI_RAW_SECTOR_SIZE];
    memset(out, 0, sizeof(*out));
    if (!path || !*path) return false;
    snprintf(out->path, sizeof(out->path), "%s", path);
    if (!cdi_image_data_file(path, out->bin_path, sizeof out->bin_path)) {
        fprintf(stderr, "[disc] cannot resolve the data file of %s\n", path);
        return false;
    }
    out->image = recomp_image_open(path);
    if (!out->image) {
        fprintf(stderr, "[disc] recomp-image-core cannot open %s\n", path);
        return false;
    }
    out->sector_count = recomp_image_sector_count(out->image);
    /* CD-i needs the Mode-2 header and subheader of every sector; a cooked
     * 2048-byte image does not carry them. The data track's own header
     * supplies the mode (2 for Green Book discs). */
    uint32_t probe = out->sector_count > CDI_VOLUME_DESC_LBA ? CDI_VOLUME_DESC_LBA : 0u;
    if (!out->sector_count ||
        !recomp_image_read(out->image, probe, RECOMP_IMAGE_RAW_2352, raw, sizeof raw)) {
        fprintf(stderr, "[disc] %s has no raw 2352-byte sectors; CD-i needs a raw Mode-2 image\n", path);
        cdi_disc_close(out);
        return false;
    }
    out->track_mode = raw[15];
    return true;
}

void cdi_disc_close(CdiDisc *d) {
    if (d && d->image) { recomp_image_close(d->image); d->image = NULL; }
}

bool cdi_read_sector_raw(CdiDisc *d, uint32_t lba, uint8_t buf[CDI_RAW_SECTOR_SIZE]) {
    return d && d->image && lba < d->sector_count &&
           recomp_image_read(d->image, lba, RECOMP_IMAGE_RAW_2352, buf,
                             CDI_RAW_SECTOR_SIZE);
}

bool cdi_disc_sha256(CdiDisc *d, uint8_t digest[32]) {
    uint8_t raw[CDI_RAW_SECTOR_SIZE];
    CdiSha256 ctx;
    if (!d || !d->image || !digest) return false;
    cdi_sha256_init(&ctx);
    for (uint32_t lba = 0; lba < d->sector_count; lba++) {
        if (!cdi_read_sector_raw(d, lba, raw)) return false;
        cdi_sha256_update(&ctx, raw, sizeof raw);
    }
    cdi_sha256_final(&ctx, digest);
    return true;
}

bool cdi_read_sector_body(CdiDisc *d, uint32_t lba,
                          uint8_t buf[CDI_MODE2_SECTOR_BODY]) {
    uint8_t raw[CDI_RAW_SECTOR_SIZE];
    if (!cdi_read_sector_raw(d, lba, raw)) return false;
    memcpy(buf, raw + CDI_SECTOR_BODY_OFF, CDI_MODE2_SECTOR_BODY);
    return true;
}

bool cdi_read_sector_form1(CdiDisc *d, uint32_t lba, uint8_t buf[CDI_MODE2_FORM1_DATA]) {
    uint8_t body[CDI_MODE2_SECTOR_BODY];
    if (!cdi_read_sector_body(d, lba, body)) return false;
    if (body[3] == 1u) {
        memcpy(buf, body + 4, CDI_MODE2_FORM1_DATA);
        return true;
    }
    if (body[3] != 2u || memcmp(body + 4, body + 8, 4) || (body[6] & 0x20u))
        return false;
    memcpy(buf, body + 12, CDI_MODE2_FORM1_DATA);
    return true;
}

static bool valid_extent(CdiDisc *d, uint32_t lba, uint32_t size) {
    uint64_t sectors = ((uint64_t)size + CDI_MODE2_FORM1_DATA - 1u) /
                       CDI_MODE2_FORM1_DATA;
    return d && d->image && lba < d->sector_count &&
           sectors <= (uint64_t)d->sector_count - lba;
}

bool cdi_read_file_form1(CdiDisc *d, const CdiFile *file, uint8_t *buf, uint32_t capacity) {
    if (!file || !buf || capacity < file->size ||
        !valid_extent(d, file->lba, file->size)) return false;
    for (uint32_t offset = 0; offset < file->size;) {
        uint8_t body[CDI_MODE2_SECTOR_BODY];
        uint32_t count = file->size - offset;
        if (count > CDI_MODE2_FORM1_DATA) count = CDI_MODE2_FORM1_DATA;
        if (!cdi_read_sector_body(d, file->lba + offset / CDI_MODE2_FORM1_DATA, body))
            return false;
        if (body[3] == 1u) memcpy(buf + offset, body + 4, count);
        else if (body[3] == 2u && !memcmp(body + 4, body + 8, 4)) {
            if (body[6] & 0x20u) memset(buf + offset, 0, count);
            else memcpy(buf + offset, body + 12, count);
        } else return false;
        offset += count;
    }
    return true;
}

typedef struct {
    CdiDisc *disc;
    CdiFile *out;
    int capacity, count;
    bool cdi;
    uint32_t directories[256];
    unsigned directory_count;
} DirectoryWalk;

static bool walk_directory(DirectoryWalk *walk, uint32_t lba, uint32_t size,
                           const char *prefix, unsigned depth) {
    if (!size || size > 16u * 1024u * 1024u || depth > 16u ||
        !valid_extent(walk->disc, lba, size) || walk->directory_count >= 256u)
        return false;
    for (unsigned i = 0; i < walk->directory_count; i++)
        if (walk->directories[i] == lba) return false;
    walk->directories[walk->directory_count++] = lba;
    uint8_t *bytes = malloc(size);
    if (!bytes) return false;
    bool ok = true;
    for (uint32_t offset = 0; ok && offset < size;) {
        uint8_t sector[CDI_MODE2_FORM1_DATA];
        ok = cdi_read_sector_form1(walk->disc, lba + offset / CDI_MODE2_FORM1_DATA, sector);
        uint32_t count = size - offset;
        if (count > CDI_MODE2_FORM1_DATA) count = CDI_MODE2_FORM1_DATA;
        if (ok) memcpy(bytes + offset, sector, count);
        offset += count;
    }
    uint32_t offset = 0;
    while (ok && offset < size) {
        uint32_t record_size = bytes[offset];
        if (!record_size) {
            uint32_t next = offset + CDI_MODE2_FORM1_DATA -
                            offset % CDI_MODE2_FORM1_DATA;
            offset = next < size ? next : size;
            continue;
        }
        if (record_size < 34u || record_size > size - offset ||
            record_size > CDI_MODE2_FORM1_DATA - offset % CDI_MODE2_FORM1_DATA) {
            ok = false;
            break;
        }
        const uint8_t *record = bytes + offset;
        uint32_t name_size = record[32];
        uint32_t extension = 33u + name_size + ((name_size & 1u) ? 0u : 1u);
        if (!name_size || extension > record_size ||
            (walk->cdi && record_size - extension < 8u) || record[1]) {
            ok = false; /* extended-attribute blocks need an explicit reader */
            break;
        }
        if (name_size == 1u && record[33] <= 1u) {
            offset += record_size;
            continue;
        }
        CdiFile file = {0};
        file.lba = be32(record + 6);
        file.size = be32(record + 14);
        bool is_directory = walk->cdi
            ? (be16(record + extension + 2) & 0x8000u) != 0
            : (record[25] & 2u) != 0;
        if (!valid_extent(walk->disc, file.lba, file.size) ||
            (!walk->cdi && (record[25] & 0x80u)) || record[26] || record[27]) {
            ok = false; /* multi-extent/interleaved ISO allocation unsupported */
            break;
        }
        size_t prefix_size = strlen(prefix);
        if (prefix_size + name_size >= sizeof file.path) {
            ok = false;
            break;
        }
        memcpy(file.path, prefix, prefix_size);
        for (uint32_t i = 0; i < name_size; i++) {
            uint8_t ch = record[33u + i];
            if (!ch || ch == '/' || ch == '\\') { ok = false; break; }
            file.path[prefix_size + i] = (char)ch;
        }
        if (!ok) break;
        if (is_directory) {
            size_t length = strlen(file.path);
            if (length + 1 >= sizeof file.path) { ok = false; break; }
            file.path[length] = '/';
            ok = walk_directory(walk, file.lba, file.size, file.path, depth + 1u);
        } else {
            if (walk->count < walk->capacity) walk->out[walk->count] = file;
            walk->count++;
        }
        offset += record_size;
    }
    free(bytes);
    return ok;
}

int cdi_list_files(CdiDisc *d, CdiFile *out, int max_out) {
    uint8_t descriptor[CDI_MODE2_FORM1_DATA], root[CDI_MODE2_FORM1_DATA];
    if (max_out < 0 || (max_out && !out) ||
        !cdi_read_sector_form1(d, CDI_VOLUME_DESC_LBA, descriptor) ||
        descriptor[0] != 1u || descriptor[6] != 1u) return -1;
    bool cdi = !memcmp(descriptor + 1, "CD-I ", 5);
    if (!cdi && memcmp(descriptor + 1, "CD001", 5)) return -1;
    uint32_t root_lba, root_size;
    if (cdi) {
        /* CD-i leaves the ISO root record empty. The big-endian path table
         * supplies its root extent; the dot record supplies directory size. */
        uint32_t table_size = be32(descriptor + 136);
        uint32_t table_lba = be32(descriptor + 148);
        if (table_size < 10u || !valid_extent(d, table_lba, table_size) ||
            !cdi_read_sector_form1(d, table_lba, root) || root[0] != 1u ||
            root[1] || be16(root + 6) != 1u || root[8]) return -1;
        root_lba = be32(root + 2);
        if (!cdi_read_sector_form1(d, root_lba, root) || root[0] < 34u ||
            root[32] != 1u || root[33] || be32(root + 6) != root_lba) return -1;
        root_size = be32(root + 14);
    } else {
        if (descriptor[156] < 34u || descriptor[157]) return -1;
        root_lba = be32(descriptor + 162);
        root_size = be32(descriptor + 170);
    }
    DirectoryWalk walk = {0};
    walk.disc = d;
    walk.out = out;
    walk.capacity = max_out;
    walk.cdi = cdi;
    return walk_directory(&walk, root_lba, root_size, "", 0) ? walk.count : -1;
}

bool cdi_read_volume_descriptor(CdiDisc *d) {
    uint8_t s[CDI_MODE2_FORM1_DATA];
    if (!cdi_read_sector_form1(d, CDI_VOLUME_DESC_LBA, s)) {
        fprintf(stderr, "[disc] could not read volume descriptor (LBA %u)\n", CDI_VOLUME_DESC_LBA);
        return false;
    }
    char id[6] = {0};
    memcpy(id, &s[1], 5);
    printf("[disc] Volume descriptor @LBA16: type=0x%02X std_id=\"%s\"\n", s[0], id);
    return true;
}

int cdi_scan_os9_modules(CdiDisc *d, Os9Module *out, int max_out) {
    int files = cdi_list_files(d, NULL, 0);
    if (files < 0 || max_out < 0 || (max_out && !out)) return -1;
    CdiFile *entries = calloc(files ? (size_t)files : 1u, sizeof *entries);
    if (!entries || cdi_list_files(d, entries, files) != files) { free(entries); return -1; }
    int found = 0;
    for (int i = 0; i < files; i++) {
        CdiFile *file = &entries[i];
        if (!file->size) continue;
        uint8_t *bytes = malloc(file->size);
        if (!bytes || !cdi_read_file_form1(d, file, bytes, file->size)) {
            free(bytes); free(entries); return -1;
        }
        int remaining = found < max_out ? max_out - found : 0;
        int count = os9_scan_buffer(bytes, file->size, remaining ? out + found : NULL, remaining);
        int fill = count < remaining ? count : remaining;
        for (int j = 0; j < fill; j++) {
            Os9Module *module = &out[found + j];
            module->file_offset = (uint32_t)module->logical_offset;
            module->lba = file->lba + module->file_offset / CDI_MODE2_FORM1_DATA;
            module->logical_offset += (uint64_t)file->lba * CDI_MODE2_FORM1_DATA;
            snprintf(module->file_path, sizeof module->file_path, "%s", file->path);
        }
        free(bytes);
        found += count;
    }
    free(entries);
    return found;
}
