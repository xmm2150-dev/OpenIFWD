#include "dffs.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* FAT16 volume parameters matching Samsung KFAT0 layout */
#define FAT_BPS          512U
#define FAT_SPC          4U
#define FAT_CLUSTER_SIZE (FAT_BPS * FAT_SPC) /* 2048 bytes */
#define FAT_RESERVED     1U
#define FAT_NUM_FATS     2U
#define FAT_ROOT_ENTS    512U
#define FAT_FATSZ16      146U
#define FAT_ROOT_SECTORS ((FAT_ROOT_ENTS * 32U) / FAT_BPS) /* 32 */
#define FAT_DATA_START   (FAT_RESERVED + FAT_NUM_FATS * FAT_FATSZ16 + FAT_ROOT_SECTORS) /* 325 */
#define FAT_NUM_CLUSTERS ((IFS_FAT16_TOTAL_SECTORS - FAT_DATA_START) / FAT_SPC) /* 37298 */
#define FAT_MAX_CLUSTER  (FAT_NUM_CLUSTERS + 1U) /* 37299 */

#define FAT1_OFFSET      ((size_t)FAT_RESERVED * FAT_BPS)
#define FAT2_OFFSET      ((size_t)(FAT_RESERVED + FAT_FATSZ16) * FAT_BPS)
#define ROOT_OFFSET      ((size_t)(FAT_RESERVED + FAT_NUM_FATS * FAT_FATSZ16) * FAT_BPS)
#define DATA_OFFSET      ((size_t)FAT_DATA_START * FAT_BPS)

#define ELIF_HEADER_SIZE 268U
#define ELIF_PATH_MAX    260U

static inline uint16_t get_le16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static inline void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

bool dffs_is_valid_fat16_bpb(const uint8_t *img, size_t img_size) {
    if (!img || img_size < IFS_FAT16_IMAGE_SIZE) return false;
    if (!((img[0] == 0xEB && img[2] == 0x90) || img[0] == 0xE9)) return false;
    if (memcmp(img + 3, "MSWIN4.1", 8) != 0) return false;
    if (get_le16(img + 11) != FAT_BPS) return false;
    if (img[13] != FAT_SPC) return false;
    if (get_le16(img + 14) != FAT_RESERVED) return false;
    if (img[16] != FAT_NUM_FATS) return false;
    if (get_le16(img + 17) != FAT_ROOT_ENTS) return false;
    if (get_le16(img + 22) != FAT_FATSZ16) return false;
    if (get_le32(img + 32) != IFS_FAT16_TOTAL_SECTORS) return false;
    if (img[510] != 0x55 || img[511] != 0xAA) return false;
    return true;
}

int dffs_init_empty_fat16(uint8_t *img, size_t img_size) {
    if (!img || img_size < IFS_FAT16_IMAGE_SIZE) return -1;
    memset(img, 0, IFS_FAT16_IMAGE_SIZE);

    /* Boot sector (BPB) matching stock KFAT0 */
    img[0] = 0xE9; img[1] = 0x09; img[2] = 0x90;
    memcpy(img + 3, "MSWIN4.1", 8);
    put_le16(img + 11, FAT_BPS);
    img[13] = FAT_SPC;
    put_le16(img + 14, FAT_RESERVED);
    img[16] = FAT_NUM_FATS;
    put_le16(img + 17, FAT_ROOT_ENTS);
    put_le16(img + 19, 0); /* totsec16 = 0 -> use totsec32 */
    img[21] = 0xF8;        /* media descriptor */
    put_le16(img + 22, FAT_FATSZ16);
    put_le16(img + 24, 3);  /* sectors/track */
    put_le16(img + 26, 49); /* heads */
    put_le32(img + 32, IFS_FAT16_TOTAL_SECTORS);
    img[38] = 0x29;
    put_le32(img + 39, 0x0000CCCCU);
    memcpy(img + 43, "KFAT0\0\0\0\0\0\0", 11);
    memcpy(img + 54, "FAT16   ", 8);
    static const uint8_t bpb_stub[] = {
        0x0e,0x2c,0x20,0x1f,0x2c,0x20,0xbe,0x2c,0x20,0x5b,0x2c,0x20,0x7c,0x2c,0x20,0xac,
        0x2c,0x20,0x22,0x2c,0x20,0xc0,0x2c,0x20,0x74,0x2c,0x20,0x0b,0x56,0x2c,0x20,0xb4,
        0x2c,0x20,0x0e,0x2c,0x20,0xbb,0x2c,0x20,0x07,0x2c,0x20,0x00,0x2c,0x20,0xcd,0x2c,
        0x20,0x10,0x2c,0x20,0x5e,0x2c,0x20,0xeb,0xf0,0x2c,0x20,0x32,0x2c,0x20,0xe4,0x2c,
        0x20,0xcd,0x2c,0x20,0x16,0x2c,0x20,0xcd,0x2c,0x20,0x19,0x2c,0x20,0xeb,0x2c,0x20,
        0xfe,0x54,0x68,0x69,0x73,0x20,0x69,0x73,0x20,0x6e,0x6f,0x74,0x20,0x61,0x20,0x62,
        0x6f,0x6f,0x74,0x61,0x62,0x6c,0x65,0x20,0x64,0x69,0x73,0x6b,0x2e,0x20,0x50,0x6c,
        0x65,0x61,0x73,0x65,0x20,0x69,0x6e,0x73,0x65,0x72,0x74,0x20,0x61,0x20,0x62,0x6f,
        0x6f,0x74,0x61,0x62,0x6c,0x65,0x20,0x66,0x6c,0x6f,0x6f,0x70,0x79,0x20,0x61,0x6e,
        0x64,0x0d,0x0a,0x70,0x72,0x65,0x73,0x73,0x20,0x61,0x6e,0x79,0x20,0x6b,0x65,0x79,
        0x20,0x74,0x6f,0x20,0x74,0x72,0x79,0x20,0x61,0x67,0x61,0x69,0x6e,0x2e,0x2e,0x2e,
        0x0d,0x0a
    };
    memcpy(img + 62, bpb_stub, sizeof(bpb_stub));
    img[510] = 0x55;
    img[511] = 0xAA;

    /* FAT1 & FAT2 reserved entries */
    uint8_t fat_init[4] = {0xF8, 0xFF, 0xFF, 0xFF};
    memcpy(img + FAT1_OFFSET, fat_init, 4);
    memcpy(img + FAT2_OFFSET, fat_init, 4);

    /* Root directory entry 0: Volume label KFAT0 */
    uint8_t *lbl = img + ROOT_OFFSET;
    memcpy(lbl, "KFAT0\0\0\0\0\0\0", 11);
    lbl[11] = 0x08;
    return 0;
}

static uint16_t fat_get(const uint8_t *img, uint16_t cl) {
    if (cl < 2 || cl > FAT_MAX_CLUSTER) return 0xFFFFU;
    return get_le16(img + FAT1_OFFSET + (size_t)cl * 2U);
}

static void fat_set(uint8_t *img, uint16_t cl, uint16_t val) {
    if (cl < 2 || cl > FAT_MAX_CLUSTER) return;
    put_le16(img + FAT1_OFFSET + (size_t)cl * 2U, val);
    put_le16(img + FAT2_OFFSET + (size_t)cl * 2U, val);
}

static uint16_t fat_alloc_cluster(uint8_t *img, uint16_t prev_cl) {
    for (uint16_t cl = 2; cl <= FAT_MAX_CLUSTER; cl++) {
        if (fat_get(img, cl) == 0x0000U) {
            fat_set(img, cl, 0xFFFFU);
            if (prev_cl >= 2 && prev_cl <= FAT_MAX_CLUSTER) {
                fat_set(img, prev_cl, cl);
            }
            return cl;
        }
    }
    return 0;
}

static void fat_free_chain(uint8_t *img, uint16_t start_cl) {
    uint16_t cl = start_cl;
    size_t guard = 0;
    while (cl >= 2 && cl <= FAT_MAX_CLUSTER && guard++ < FAT_NUM_CLUSTERS) {
        uint16_t next = fat_get(img, cl);
        fat_set(img, cl, 0x0000U);
        if (next >= 0xFFF8U) break;
        cl = next;
    }
}

static uint8_t *cluster_ptr(uint8_t *img, uint16_t cl) {
    return img + DATA_OFFSET + (size_t)(cl - 2U) * FAT_CLUSTER_SIZE;
}

/* Directory cursor: either root directory (dir_cl == 0) or a cluster chain. */
typedef struct {
    uint16_t dir_cl; /* 0 = root dir */
} fat_dir_t;

static uint8_t *dir_entry_at(uint8_t *img, fat_dir_t dir, size_t idx, bool extend) {
    if (dir.dir_cl == 0) {
        if (idx >= FAT_ROOT_ENTS) return NULL;
        return img + ROOT_OFFSET + idx * 32U;
    }
    size_t ents_per_cl = FAT_CLUSTER_SIZE / 32U;
    size_t cl_idx = idx / ents_per_cl;
    size_t in_cl = idx % ents_per_cl;

    uint16_t cl = dir.dir_cl;
    for (size_t i = 0; i < cl_idx; i++) {
        uint16_t next = fat_get(img, cl);
        if (next >= 0xFFF8U || next < 2) {
            if (!extend) return NULL;
            next = fat_alloc_cluster(img, cl);
            if (next == 0) return NULL;
            memset(cluster_ptr(img, next), 0, FAT_CLUSTER_SIZE);
        }
        cl = next;
    }
    return cluster_ptr(img, cl) + in_cl * 32U;
}

static uint8_t lfn_checksum(const uint8_t name11[11]) {
    uint8_t sum = 0;
    for (int i = 0; i < 11; i++) {
        sum = (uint8_t)(((sum & 1U) ? 0x80U : 0U) + (sum >> 1U) + name11[i]);
    }
    return sum;
}

static void decode_83(const uint8_t *ent, char *out, size_t out_sz) {
    size_t pos = 0;
    int base_end = 7;
    while (base_end >= 0 && ent[base_end] == ' ') base_end--;
    for (int i = 0; i <= base_end && pos + 1 < out_sz; i++) {
        out[pos++] = (char)ent[i];
    }
    int ext_end = 10;
    while (ext_end >= 8 && ent[ext_end] == ' ') ext_end--;
    if (ext_end >= 8 && pos + 1 < out_sz) {
        out[pos++] = '.';
        for (int i = 8; i <= ext_end && pos + 1 < out_sz; i++) {
            out[pos++] = (char)ent[i];
        }
    }
    out[pos] = '\0';
}

static int strcasecmp_ascii(const char *a, const char *b) {
    while (*a && *b) {
        int ca = tolower((unsigned char)*a);
        int cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++;
        b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static void extract_lfn_chunk(const uint8_t *lfn, char *buf, size_t max_chars) {
    static const uint8_t offsets[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    for (int i = 0; i < 13 && (size_t)i < max_chars; i++) {
        uint16_t ch = get_le16(lfn + offsets[i]);
        if (ch == 0x0000U || ch == 0xFFFFU) {
            buf[i] = '\0';
            return;
        }
        buf[i] = (ch < 0x80U) ? (char)ch : '_';
    }
}

typedef struct {
    bool found;
    size_t lfn_start_idx; /* first LFN slot or SFN slot if no LFN */
    size_t sfn_idx;
    uint8_t attr;
    uint16_t cluster;
    uint32_t size;
} dir_lookup_t;

static dir_lookup_t dir_find(uint8_t *img, fat_dir_t dir, const char *name) {
    dir_lookup_t res = {0};
    char lfn_buf[260];
    memset(lfn_buf, 0, sizeof(lfn_buf));
    bool has_lfn = false;
    size_t lfn_start = 0;

    for (size_t idx = 0;; idx++) {
        uint8_t *e = dir_entry_at(img, dir, idx, false);
        if (!e || e[0] == 0x00U) break;
        if (e[0] == 0xE5U) {
            has_lfn = false;
            continue;
        }
        if (e[11] == 0x0FU) {
            uint8_t seq = e[0] & 0x1FU;
            if (e[0] & 0x40U) {
                memset(lfn_buf, 0, sizeof(lfn_buf));
                lfn_start = idx;
                has_lfn = true;
            }
            if (has_lfn && seq >= 1 && seq <= 20) {
                size_t pos = (size_t)(seq - 1U) * 13U;
                if (pos + 14U < sizeof(lfn_buf)) {
                    extract_lfn_chunk(e, lfn_buf + pos, 14U);
                }
            }
            continue;
        }
        if (e[11] & 0x08U) {
            has_lfn = false;
            continue;
        }

        char sfn[16];
        decode_83(e, sfn, sizeof(sfn));
        if ((has_lfn && strcasecmp_ascii(lfn_buf, name) == 0) ||
            strcasecmp_ascii(sfn, name) == 0) {
            res.found = true;
            res.lfn_start_idx = has_lfn ? lfn_start : idx;
            res.sfn_idx = idx;
            res.attr = e[11];
            res.cluster = get_le16(e + 26);
            res.size = get_le32(e + 28);
            return res;
        }
        has_lfn = false;
    }
    return res;
}

static bool sfn_exists(uint8_t *img, fat_dir_t dir, const uint8_t name11[11]) {
    for (size_t idx = 0;; idx++) {
        uint8_t *e = dir_entry_at(img, dir, idx, false);
        if (!e || e[0] == 0x00U) break;
        if (e[0] == 0xE5U || e[11] == 0x0FU || (e[11] & 0x08U)) continue;
        if (memcmp(e, name11, 11) == 0) return true;
    }
    return false;
}

static bool is_valid_sfn_char(unsigned char c) {
    if (isalnum(c)) return true;
    return strchr("$%'-_@~`!(){}^#&", c) != NULL;
}

/* Generate 8.3 name; returns true if LFN entries are also required. */
static bool make_sfn(uint8_t *img, fat_dir_t dir, const char *name, uint8_t out11[11]) {
    memset(out11, ' ', 11);
    const char *dot = strrchr(name, '.');
    size_t base_len = dot ? (size_t)(dot - name) : strlen(name);
    const char *ext = dot ? (dot + 1) : "";
    size_t ext_len = strlen(ext);

    bool needs_lfn = (base_len > 8 || ext_len > 3 || base_len == 0);
    bool has_bad_sfn_char = false;
    for (const char *p = name; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (c != '.' && !is_valid_sfn_char(c)) {
            has_bad_sfn_char = true;
            needs_lfn = true;
        } else if (c != '.' && islower(c)) {
            needs_lfn = true;
        }
    }
    if (dot && strchr(name, '.') != dot) {
        has_bad_sfn_char = true;
        needs_lfn = true;
    }

    char base_up[9];
    size_t bi = 0;
    for (size_t i = 0; i < base_len && bi < 8; i++) {
        unsigned char c = (unsigned char)name[i];
        if (is_valid_sfn_char(c)) {
            base_up[bi++] = (char)toupper(c);
        }
    }
    if (bi == 0) base_up[bi++] = '_';
    base_up[bi] = '\0';

    char ext_up[4];
    size_t ei = 0;
    for (size_t i = 0; i < ext_len && ei < 3; i++) {
        unsigned char c = (unsigned char)ext[i];
        if (is_valid_sfn_char(c)) {
            ext_up[ei++] = (char)toupper(c);
        }
    }
    ext_up[ei] = '\0';

    if (!has_bad_sfn_char && bi > 0 && base_len <= 8 && ext_len <= 3) {
        memcpy(out11, base_up, bi);
        memcpy(out11 + 8, ext_up, ei);
        if (!sfn_exists(img, dir, out11)) return needs_lfn;
    }

    for (unsigned int num = 1; num < 999999U; num++) {
        char suf[10];
        snprintf(suf, sizeof(suf), "~%u", num);
        size_t slen = strlen(suf);
        size_t keep = (8 > slen) ? (8 - slen) : 0;
        if (keep > bi) keep = bi;
        memset(out11, ' ', 11);
        memcpy(out11, base_up, keep);
        memcpy(out11 + keep, suf, slen);
        memcpy(out11 + 8, ext_up, ei);
        if (!sfn_exists(img, dir, out11)) return true;
    }
    return true;
}

static int dir_alloc_slots(uint8_t *img, fat_dir_t dir, size_t needed, size_t *out_idx) {
    size_t run = 0;
    size_t start = 0;
    for (size_t idx = 0;; idx++) {
        uint8_t *e = dir_entry_at(img, dir, idx, true);
        if (!e) return -1;
        if (e[0] == 0x00U || e[0] == 0xE5U) {
            if (run == 0) start = idx;
            run++;
            if (run == needed) {
                *out_idx = start;
                return 0;
            }
        } else {
            run = 0;
        }
    }
}

static void write_lfn_slot(uint8_t *e, uint8_t seq_byte, const char *name,
                           size_t name_len, size_t offset, uint8_t csum) {
    static const uint8_t offsets[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    memset(e, 0, 32);
    e[0] = seq_byte;
    e[11] = 0x0FU;
    e[13] = csum;
    for (size_t i = 0; i < 13; i++) {
        size_t pos = offset + i;
        uint16_t ch = 0xFFFFU;
        if (pos < name_len) {
            ch = (uint8_t)name[pos];
        } else if (pos == name_len) {
            ch = 0x0000U;
        }
        put_le16(e + offsets[i], ch);
    }
}

static int dir_create_entry(uint8_t *img, fat_dir_t dir, const char *name,
                            uint8_t attr, uint16_t cl, uint32_t size) {
    uint8_t sfn11[11];
    bool need_lfn = make_sfn(img, dir, name, sfn11);
    size_t nlen = strlen(name);
    size_t lfn_slots = need_lfn ? ((nlen + 12U) / 13U) : 0U;
    size_t total_slots = lfn_slots + 1U;

    size_t base_idx = 0;
    if (dir_alloc_slots(img, dir, total_slots, &base_idx) != 0) return -1;

    uint8_t csum = lfn_checksum(sfn11);
    for (size_t i = 0; i < lfn_slots; i++) {
        size_t ord = lfn_slots - i;
        uint8_t seq = (uint8_t)ord | ((i == 0) ? 0x40U : 0U);
        uint8_t *e = dir_entry_at(img, dir, base_idx + i, true);
        if (!e) return -1;
        write_lfn_slot(e, seq, name, nlen, (ord - 1U) * 13U, csum);
    }

    uint8_t *sfn = dir_entry_at(img, dir, base_idx + lfn_slots, true);
    if (!sfn) return -1;
    memset(sfn, 0, 32);
    memcpy(sfn, sfn11, 11);
    sfn[11] = attr;
    /* Default DOS timestamp: 2013-01-01 00:00:00 */
    put_le16(sfn + 14, 0x0000U);
    put_le16(sfn + 16, 0x4221U);
    put_le16(sfn + 18, 0x4221U);
    put_le16(sfn + 22, 0x0000U);
    put_le16(sfn + 24, 0x4221U);
    put_le16(sfn + 26, cl);
    put_le32(sfn + 28, size);
    return 0;
}

static int dir_ensure_subdir(uint8_t *img, fat_dir_t parent, const char *name,
                             fat_dir_t *out_sub) {
    dir_lookup_t lk = dir_find(img, parent, name);
    if (lk.found) {
        if (!(lk.attr & 0x10U) || lk.cluster < 2) return -1;
        out_sub->dir_cl = lk.cluster;
        return 0;
    }

    uint16_t cl = fat_alloc_cluster(img, 0);
    if (cl == 0) return -1;
    uint8_t *cbuf = cluster_ptr(img, cl);
    memset(cbuf, 0, FAT_CLUSTER_SIZE);

    /* "." and ".." entries */
    memset(cbuf, ' ', 11);
    cbuf[0] = '.';
    cbuf[11] = 0x10U;
    put_le16(cbuf + 26, cl);

    memset(cbuf + 32, ' ', 11);
    cbuf[32] = '.'; cbuf[33] = '.';
    cbuf[32 + 11] = 0x10U;
    put_le16(cbuf + 32 + 26, parent.dir_cl);

    if (dir_create_entry(img, parent, name, 0x10U, cl, 0) != 0) {
        fat_free_chain(img, cl);
        return -1;
    }
    out_sub->dir_cl = cl;
    return 0;
}

static int fat16_write_file(uint8_t *img, const char *path,
                            const uint8_t *data, uint32_t size) {
    while (*path == '/' || *path == '\\') path++;
    if (*path == '\0') return -1;

    fat_dir_t cur = {0};
    char seg[260];
    const char *p = path;

    for (;;) {
        const char *slash = strchr(p, '/');
        if (!slash) break;
        size_t len = (size_t)(slash - p);
        if (len == 0) {
            p = slash + 1;
            continue;
        }
        if (len >= sizeof(seg)) return -1;
        memcpy(seg, p, len);
        seg[len] = '\0';
        if (dir_ensure_subdir(img, cur, seg, &cur) != 0) return -1;
        p = slash + 1;
    }
    if (*p == '\0') return -1;

    /* Remove existing file if present so its old cluster chain is freed cleanly */
    dir_lookup_t old = dir_find(img, cur, p);
    if (old.found) {
        if (old.attr & 0x10U) return -1;
        if (old.cluster >= 2) fat_free_chain(img, old.cluster);
        for (size_t i = old.lfn_start_idx; i <= old.sfn_idx; i++) {
            uint8_t *e = dir_entry_at(img, cur, i, false);
            if (e) e[0] = 0xE5U;
        }
    }

    uint16_t first_cl = 0;
    uint16_t prev_cl = 0;
    uint32_t rem = size;
    size_t off = 0;

    while (rem > 0) {
        uint16_t cl = fat_alloc_cluster(img, prev_cl);
        if (cl == 0) {
            if (first_cl >= 2) fat_free_chain(img, first_cl);
            return -1;
        }
        if (first_cl == 0) first_cl = cl;
        uint32_t chunk = (rem > FAT_CLUSTER_SIZE) ? FAT_CLUSTER_SIZE : rem;
        uint8_t *dst = cluster_ptr(img, cl);
        memset(dst, 0, FAT_CLUSTER_SIZE);
        if (chunk > 0 && data) memcpy(dst, data + off, chunk);
        off += chunk;
        rem -= chunk;
        prev_cl = cl;
    }

    if (dir_create_entry(img, cur, p, 0x20U, first_cl, size) != 0) {
        if (first_cl >= 2) fat_free_chain(img, first_cl);
        return -1;
    }
    return 0;
}

int dffs_apply_idf(uint8_t *img, size_t img_size,
                   const uint8_t *idf, size_t idf_len) {
    if (!dffs_is_valid_fat16_bpb(img, img_size)) {
        fprintf(stderr, "[-] Invalid FAT16 BPB in target IFS buffer\n");
        return -1;
    }
    if (!idf || idf_len < 32U || memcmp(idf + 12, "IDF@", 4) != 0) {
        fprintf(stderr, "[-] Invalid IDF@ container header\n");
        return -1;
    }

    uint32_t file_count = get_le32(idf + 0x14);
    size_t cur = 0x20U;

    printf("[*] Applying IDF@ container: %u file(s)...\n", file_count);
    for (uint32_t i = 0; i < file_count; i++) {
        if (cur + ELIF_HEADER_SIZE > idf_len) {
            fprintf(stderr, "[-] Truncated ELIF header at entry %u\n", i);
            return -1;
        }
        uint32_t fsize = get_le32(idf + cur);
        if (memcmp(idf + cur + 4, "ELIF", 4) != 0) {
            fprintf(stderr, "[-] Missing ELIF magic at entry %u (off=0x%zx)\n", i, cur);
            return -1;
        }
        char path[ELIF_PATH_MAX + 1];
        memcpy(path, idf + cur + 8, ELIF_PATH_MAX);
        path[ELIF_PATH_MAX] = '\0';

        cur += ELIF_HEADER_SIZE;
        if (cur + fsize > idf_len) {
            fprintf(stderr, "[-] Truncated ELIF payload at entry %u (%s)\n", i, path);
            return -1;
        }
        if (fat16_write_file(img, path, idf + cur, fsize) != 0) {
            fprintf(stderr, "[-] Failed writing FAT16 file: %s (%u bytes)\n", path, fsize);
            return -1;
        }
        cur += fsize;
    }
    memcpy(img + FAT2_OFFSET, img + FAT1_OFFSET, (size_t)FAT_FATSZ16 * FAT_BPS);
    printf("[+] Applied %u IDF@ file(s) to FAT16 image.\n", file_count);
    return 0;
}

void dffs_build_xsr2_p00(uint8_t *main_2048, uint8_t *spare_64,
                         uint32_t lbn, uint32_t gen,
                         uint32_t erase_cnt, uint32_t active) {
    /* LBN 0 is the BML superblock/service copy, not a normal data block:
     * stock dumps (e.g. phys 340) show a zeroed header word set (no A5A5
     * marker, gen/active/erase all zero, +0x24 = ~0) with the rest of the
     * page zero-filled, and spare[2]=spare[6]=0. Writing a normal header
     * here makes BML in CODE reject the volume and format it. */
    if (lbn == 0U) {
        memset(main_2048, 0x00, 2048);
        put_le32(main_2048 + 0x00, 0x00010060U);
        put_le32(main_2048 + 0x04, 0x0000000FU);
        put_le32(main_2048 + 0x08, 0x00000001U);
        memcpy(main_2048 + 0x0C, "XSR2", 4);
        put_le32(main_2048 + 0x24, 0xFFFFFFFFU); /* ~lbn with lbn=0 */
        put_le32(main_2048 + 0x40, 0x00000023U); /* IFS partition ID = 0x23 */
        put_le32(main_2048 + 0x44, ~0x00000023U);
        memset(spare_64, 0xFF, 64);
        spare_64[2] = 0x00;
        spare_64[3] = 0x00;
        spare_64[4] = 0x00;
        spare_64[5] = 0xFF;
        spare_64[6] = 0x00;
        spare_64[14] = 0x00; /* STL valid header commit mark */
        return;
    }

    /* Free-pool blocks (lbn = 0xFFFFFFFF) carry 0xFFFFFFFF in the lbn,
     * gen, erase-count and +0x24/+0x28 inverse fields (stock phys 408),
     * not a real erase count or ~lbn. */
    int is_free = (lbn == 0xFFFFFFFFU);
    if (is_free) {
        gen = 0xFFFFFFFFU;
        erase_cnt = 0xFFFFFFFFU;
    }

    memset(main_2048, 0xFF, 2048);
    put_le32(main_2048 + 0x00, 0x00010060U);
    put_le32(main_2048 + 0x04, 0x0000000FU);
    put_le32(main_2048 + 0x08, 0x00000001U);
    memcpy(main_2048 + 0x0C, "XSR2", 4);
    put_le32(main_2048 + 0x10, lbn);
    put_le32(main_2048 + 0x14, gen);
    put_le32(main_2048 + 0x18, 0xA5A5A5A5U);
    put_le32(main_2048 + 0x1C, erase_cnt);
    put_le32(main_2048 + 0x20, active);
    put_le32(main_2048 + 0x24, is_free ? 0xFFFFFFFFU : ~lbn);
    put_le32(main_2048 + 0x28, is_free ? 0xFFFFFFFFU : ~gen);
    put_le32(main_2048 + 0x2C, ~active);
    if (!is_free) {
        put_le32(main_2048 + 0x30, ~0x32525358U); /* ~'XSR2' = 0xCDADACA7 */
        put_le32(main_2048 + 0x34, ~erase_cnt);
    }
    put_le32(main_2048 + 0x38, 0x5A5A5A5AU);
    put_le32(main_2048 + 0x3C, 0xFFFFFFFFU);
    put_le32(main_2048 + 0x40, 0x00000023U); /* IFS partition ID = 0x23 */
    put_le32(main_2048 + 0x44, ~0x00000023U);

    memset(spare_64, 0xFF, 64);
    spare_64[2] = 0x01;
    spare_64[3] = 0x00;
    spare_64[4] = 0x00;
    spare_64[5] = 0xFF;
    spare_64[14] = 0x00; /* STL valid header commit mark */
}

void dffs_build_xsr2_data_spare(uint8_t *spare_64, uint8_t sec_base) {
    memset(spare_64, 0xFF, 64);
    for (uint8_t s = 0; s < 4; s++) {
        uint8_t *sp = spare_64 + (size_t)s * 16U;
        uint8_t idx = (uint8_t)(sec_base + s);
        sp[2] = idx;
        sp[3] = (uint8_t)(~idx);
        sp[4] = 0x08;
        sp[5] = 0xF0;
    }
}
