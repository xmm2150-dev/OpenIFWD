#define _POSIX_C_SOURCE 200809L
#include "flasher.h"
#include "oimg.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>

#define PKG_MAX_DECOMP_SIZE (64U * 1024U * 1024U)
#define PKG_MAX_ENTRIES     16

typedef enum {
    PKG_TYPE_RAW = 0,
    PKG_TYPE_BSR = 1,
    PKG_TYPE_OIMG = 2
} pkg_entry_type_t;

typedef struct {
    char section[32];
    char file[128];
    char name[16];
    pkg_entry_type_t type;
    uint32_t block;
    bool has_block;
    uint32_t load_addr;
    uint32_t entry_addr;
} pkg_manifest_entry_t;

static int read_entire_file(const char *path, uint8_t **out_buf, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "[-] Cannot open '%s': %s\n", path, strerror(errno));
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    long sz = ftell(f);
    rewind(f);
    if (sz <= 0 || (size_t)sz > PKG_MAX_DECOMP_SIZE) {
        fprintf(stderr, "[-] Invalid file size for '%s': %ld\n", path, sz);
        fclose(f);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) {
        fclose(f);
        return -1;
    }
    if (fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    *out_buf = buf;
    *out_len = (size_t)sz;
    return 0;
}

static bool is_zstd_magic(const uint8_t *buf, size_t len) {
    if (!buf || len < 4) return false;
    return buf[0] == 0x28U && buf[1] == 0xB5U && buf[2] == 0x2FU && buf[3] == 0xFDU;
}

static int zstd_decompress_mem(const uint8_t *src, size_t src_len, uint8_t **out_buf, size_t *out_len) {
    ZSTD_DStream *ds = ZSTD_createDStream();
    if (!ds) return -1;
    size_t init_res = ZSTD_initDStream(ds);
    if (ZSTD_isError(init_res)) {
        ZSTD_freeDStream(ds);
        return -1;
    }

    size_t cap = src_len * 4U;
    if (cap < 65536U) cap = 65536U;
    if (cap > PKG_MAX_DECOMP_SIZE) cap = PKG_MAX_DECOMP_SIZE;

    uint8_t *dst = (uint8_t *)malloc(cap);
    if (!dst) {
        ZSTD_freeDStream(ds);
        return -1;
    }

    ZSTD_inBuffer zin = { src, src_len, 0 };
    size_t total = 0;

    while (zin.pos < zin.size) {
        if (total == cap) {
            if (cap >= PKG_MAX_DECOMP_SIZE) {
                fprintf(stderr, "[-] Decompressed archive exceeds %u MB limit\n",
                        PKG_MAX_DECOMP_SIZE / (1024U * 1024U));
                free(dst);
                ZSTD_freeDStream(ds);
                return -1;
            }
            size_t new_cap = cap * 2U;
            if (new_cap > PKG_MAX_DECOMP_SIZE) new_cap = PKG_MAX_DECOMP_SIZE;
            uint8_t *grown = (uint8_t *)realloc(dst, new_cap);
            if (!grown) {
                free(dst);
                ZSTD_freeDStream(ds);
                return -1;
            }
            dst = grown;
            cap = new_cap;
        }

        ZSTD_outBuffer zout = { dst + total, cap - total, 0 };
        size_t res = ZSTD_decompressStream(ds, &zout, &zin);
        if (ZSTD_isError(res)) {
            fprintf(stderr, "[-] ZSTD decompression error: %s\n", ZSTD_getErrorName(res));
            free(dst);
            ZSTD_freeDStream(ds);
            return -1;
        }
        total += zout.pos;
        if (res == 0 && zin.pos == zin.size) break;
    }

    ZSTD_freeDStream(ds);
    *out_buf = dst;
    *out_len = total;
    return 0;
}

static bool is_tar_archive(const uint8_t *buf, size_t len) {
    if (!buf || len < 512) return false;
    return memcmp(buf + 257, "ustar", 5) == 0;
}

static const char *strip_dot_slash(const char *p) {
    if (p[0] == '.' && p[1] == '/') return p + 2;
    return p;
}

static int tar_find_file(const uint8_t *tar, size_t tar_len, const char *target_name,
                         const uint8_t **out_data, size_t *out_size) {
    const char *want = strip_dot_slash(target_name);
    size_t off = 0;

    while (off + 512 <= tar_len) {
        const uint8_t *hdr = tar + off;
        bool zero_block = true;
        for (int i = 0; i < 512; i++) {
            if (hdr[i] != 0) {
                zero_block = false;
                break;
            }
        }
        if (zero_block) break;

        char name[260];
        memset(name, 0, sizeof(name));
        if (hdr[345] != 0) {
            snprintf(name, sizeof(name), "%.155s/%.100s", (const char *)(hdr + 345), (const char *)hdr);
        } else {
            snprintf(name, sizeof(name), "%.100s", (const char *)hdr);
        }

        size_t fsize = 0;
        for (int i = 0; i < 12; i++) {
            char c = (char)hdr[124 + i];
            if (c >= '0' && c <= '7') {
                fsize = (fsize << 3) | (size_t)(c - '0');
            }
        }

        size_t data_off = off + 512;
        size_t padded = (fsize + 511U) & ~511U;
        if (data_off + fsize > tar_len) break;

        char typeflag = (char)hdr[156];
        if ((typeflag == '0' || typeflag == '\0') &&
            strcmp(strip_dot_slash(name), want) == 0) {
            *out_data = tar + data_off;
            *out_size = fsize;
            return 0;
        }
        off = data_off + padded;
    }
    return -1;
}

static char *trim_ws(char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) {
        s[--n] = '\0';
    }
    return s;
}

static int parse_manifest_ini(const uint8_t *data, size_t len,
                              pkg_manifest_entry_t *entries, int max_entries) {
    char *copy = (char *)malloc(len + 1);
    if (!copy) return -1;
    memcpy(copy, data, len);
    copy[len] = '\0';

    int count = 0;
    pkg_manifest_entry_t *cur = NULL;
    char *saveptr = NULL;

    for (char *line = strtok_r(copy, "\r\n", &saveptr);
         line != NULL;
         line = strtok_r(NULL, "\r\n", &saveptr)) {
        char *s = trim_ws(line);
        if (!s[0] || s[0] == '#' || s[0] == ';') continue;

        if (s[0] == '[') {
            char *end = strchr(s, ']');
            if (!end) {
                free(copy);
                return -1;
            }
            *end = '\0';
            if (count >= max_entries) break;
            cur = &entries[count++];
            memset(cur, 0, sizeof(*cur));
            snprintf(cur->section, sizeof(cur->section), "%s", trim_ws(s + 1));
            snprintf(cur->name, sizeof(cur->name), "%.15s", cur->section);
            cur->load_addr = 0x60000000U;
            cur->entry_addr = 0x60000000U;
            continue;
        }

        if (!cur) continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = trim_ws(s);
        char *val = trim_ws(eq + 1);

        if (strcmp(key, "file") == 0) {
            snprintf(cur->file, sizeof(cur->file), "%s", val);
        } else if (strcmp(key, "name") == 0) {
            snprintf(cur->name, sizeof(cur->name), "%s", val);
        } else if (strcmp(key, "block") == 0) {
            cur->block = (uint32_t)strtoul(val, NULL, 0);
            cur->has_block = true;
        } else if (strcmp(key, "load_addr") == 0 || strcmp(key, "addr") == 0) {
            cur->load_addr = (uint32_t)strtoul(val, NULL, 0);
        } else if (strcmp(key, "entry_addr") == 0 || strcmp(key, "entry") == 0) {
            cur->entry_addr = (uint32_t)strtoul(val, NULL, 0);
        } else if (strcmp(key, "type") == 0) {
            if (strcmp(val, "bsr") == 0) cur->type = PKG_TYPE_BSR;
            else if (strcmp(val, "oimg") == 0) cur->type = PKG_TYPE_OIMG;
            else cur->type = PKG_TYPE_RAW;
        }
    }

    free(copy);
    return count;
}

static void build_oimg_header(oimg_header_t *hdr, uint32_t load_addr, uint32_t entry_addr,
                              const uint8_t *payload, size_t payload_len, const char *name) {
    memset(hdr, 0, sizeof(*hdr));
    hdr->magic = OIMG_MAGIC;
    hdr->version = OIMG_VERSION;
    hdr->flags = 0U;
    hdr->load_addr = load_addr;
    hdr->entry_addr = entry_addr;
    hdr->payload_size = (uint32_t)payload_len;
    hdr->crc32 = flasher_crc32(payload, payload_len);
    if (name && name[0]) {
        snprintf(hdr->name, sizeof(hdr->name), "%s", name);
    }
}

static int flash_buffer_to_blocks(flasher_session_t *s, uint32_t start_block,
                                  const uint8_t *data, size_t len, const char *label) {
    uint32_t num_pages = (uint32_t)((len + ONENAND_PAGE_SIZE - 1U) / ONENAND_PAGE_SIZE);
    uint32_t num_blocks = (num_pages + ONENAND_PAGES_PER_BLOCK - 1U) / ONENAND_PAGES_PER_BLOCK;

    if (start_block + num_blocks > ONENAND_PROTECTED_BLOCK_START) {
        fprintf(stderr, "[-] ERROR: [%s] blocks %u..%u overlap protected NVRAM (%u..1023)!\n",
                label, start_block, start_block + num_blocks - 1U, ONENAND_PROTECTED_BLOCK_START);
        return -1;
    }

    printf("[*] Flashing [%s]: %zu bytes (%u pages, blocks %u..%u)...\n",
           label, len, num_pages, start_block, start_block + num_blocks - 1U);

    for (uint32_t b = 0; b < num_blocks; b++) {
        if (flasher_ofls_erase(s, start_block + b, 1) != 0) {
            fprintf(stderr, "[-] Failed to erase block %u for [%s]\n", start_block + b, label);
            return -1;
        }
    }

    size_t offset = 0;
    for (uint32_t b = 0; b < num_blocks && offset < len; b++) {
        size_t rem_bytes = len - offset;
        uint32_t pages_in_blk = (uint32_t)((rem_bytes + ONENAND_PAGE_SIZE - 1U) / ONENAND_PAGE_SIZE);
        if (pages_in_blk > ONENAND_PAGES_PER_BLOCK) pages_in_blk = ONENAND_PAGES_PER_BLOCK;

        uint8_t blk_buf[ONENAND_BLOCK_SIZE];
        memset(blk_buf, 0xFF, sizeof(blk_buf));
        size_t copy_len = rem_bytes;
        if (copy_len > (size_t)pages_in_blk * ONENAND_PAGE_SIZE) {
            copy_len = (size_t)pages_in_blk * ONENAND_PAGE_SIZE;
        }
        memcpy(blk_buf, data + offset, copy_len);

        if (flasher_ofls_write_pages(s, start_block + b, 0, pages_in_blk, blk_buf) != 0) {
            fprintf(stderr, "[-] Failed to write block %u for [%s]\n", start_block + b, label);
            return -1;
        }
        offset += copy_len;
    }

    printf("[+] [%s] flashed (%u pages).\n", label, num_pages);
    return 0;
}

int flasher_pack_oimg(const char *in_path, const char *out_path,
                      uint32_t load_addr, uint32_t entry_addr, const char *name) {
    if (!in_path || !out_path) return -1;
    uint8_t *payload = NULL;
    size_t payload_len = 0;
    if (read_entire_file(in_path, &payload, &payload_len) != 0) return -1;

    oimg_header_t hdr;
    build_oimg_header(&hdr, load_addr, entry_addr, payload, payload_len, name);

    FILE *fout = fopen(out_path, "wb");
    if (!fout) {
        fprintf(stderr, "[-] Cannot open '%s' for writing: %s\n", out_path, strerror(errno));
        free(payload);
        return -1;
    }
    bool ok = (fwrite(&hdr, 1, sizeof(hdr), fout) == sizeof(hdr)) &&
              (fwrite(payload, 1, payload_len, fout) == payload_len);
    fclose(fout);
    free(payload);

    if (!ok) {
        fprintf(stderr, "[-] Failed writing OIMG '%s'\n", out_path);
        return -1;
    }
    printf("[+] Packed OIMG '%s': load=0x%08X entry=0x%08X size=%zu crc32=0x%08X\n",
           out_path, (unsigned int)load_addr, (unsigned int)entry_addr, payload_len, hdr.crc32);
    return 0;
}

int flasher_boot_image(flasher_session_t *s, const char *path,
                       uint32_t load_addr, uint32_t entry_addr) {
    if (!s || !path) return -1;

    uint8_t *file_buf = NULL;
    size_t file_len = 0;
    if (read_entire_file(path, &file_buf, &file_len) != 0) return -1;

    uint8_t *decomp_buf = NULL;
    size_t decomp_len = 0;
    const uint8_t *img = file_buf;
    size_t img_len = file_len;

    if (is_zstd_magic(file_buf, file_len)) {
        printf("[*] Decompressing ZSTD payload '%s' (%zu bytes)...\n", path, file_len);
        if (zstd_decompress_mem(file_buf, file_len, &decomp_buf, &decomp_len) != 0) {
            free(file_buf);
            return -1;
        }
        img = decomp_buf;
        img_len = decomp_len;
        printf("[+] Decompressed to %zu bytes.\n", img_len);
    }

    if (is_tar_archive(img, img_len)) {
        const uint8_t *m_data = NULL;
        size_t m_len = 0;
        if (tar_find_file(img, img_len, "manifest.ini", &m_data, &m_len) != 0) {
            fprintf(stderr, "[-] Archive '%s' does not contain manifest.ini\n", path);
            free(decomp_buf);
            free(file_buf);
            return -1;
        }
        pkg_manifest_entry_t entries[PKG_MAX_ENTRIES];
        int n = parse_manifest_ini(m_data, m_len, entries, PKG_MAX_ENTRIES);
        const pkg_manifest_entry_t *pick = NULL;
        for (int i = 0; i < n; i++) {
            if (strcmp(entries[i].section, "ram_boot") == 0 ||
                strcmp(entries[i].section, "kernel") == 0 ||
                entries[i].type == PKG_TYPE_OIMG) {
                pick = &entries[i];
                break;
            }
        }
        if (!pick || tar_find_file(img, img_len, pick->file, &img, &img_len) != 0) {
            fprintf(stderr, "[-] No bootable kernel/ram_boot entry found in '%s'\n", path);
            free(decomp_buf);
            free(file_buf);
            return -1;
        }
        load_addr = pick->load_addr;
        entry_addr = pick->entry_addr;
        printf("[*] Selected [%s] '%s' from archive (load=0x%08X, entry=0x%08X)\n",
               pick->section, pick->file, (unsigned int)load_addr, (unsigned int)entry_addr);
    }

    if (img_len >= sizeof(oimg_header_t)) {
        oimg_header_t hdr;
        memcpy(&hdr, img, sizeof(hdr));
        if (hdr.magic == OIMG_MAGIC && hdr.version == OIMG_VERSION) {
            if (sizeof(oimg_header_t) + hdr.payload_size > img_len) {
                fprintf(stderr, "[-] Truncated OIMG payload\n");
                free(decomp_buf);
                free(file_buf);
                return -1;
            }
            const uint8_t *payload = img + sizeof(oimg_header_t);
            if (flasher_crc32(payload, hdr.payload_size) != hdr.crc32) {
                fprintf(stderr, "[-] OIMG CRC32 mismatch!\n");
                free(decomp_buf);
                free(file_buf);
                return -1;
            }
            load_addr = hdr.load_addr;
            entry_addr = hdr.entry_addr;
            img = payload;
            img_len = hdr.payload_size;
            printf("[+] OIMG header verified ('%.16s', load=0x%08X, entry=0x%08X, %zu bytes)\n",
                   hdr.name, (unsigned int)load_addr, (unsigned int)entry_addr, img_len);
        }
    }

    if (entry_addr == 0U) entry_addr = load_addr;

    int rc = -1;
    if (flasher_ensure_open_psi(s) == 0 &&
        flasher_ofls_ram_write(s, load_addr, img, img_len) == 0) {
        printf("[+] Verified %zu bytes in SDRAM @ 0x%08X, jumping to 0x%08X...\n",
               img_len, (unsigned int)load_addr, (unsigned int)entry_addr);
        rc = flasher_ofls_ram_exec(s, entry_addr);
    }

    free(decomp_buf);
    free(file_buf);
    return rc;
}

int flasher_flash_pkg(flasher_session_t *s, const char *pkg_path) {
    if (!s || !pkg_path) return -1;

    uint8_t *raw = NULL;
    size_t raw_len = 0;
    if (read_entire_file(pkg_path, &raw, &raw_len) != 0) return -1;

    uint8_t *tar = NULL;
    size_t tar_len = 0;
    if (is_zstd_magic(raw, raw_len)) {
        if (zstd_decompress_mem(raw, raw_len, &tar, &tar_len) != 0) {
            free(raw);
            return -1;
        }
    } else {
        tar = raw;
        tar_len = raw_len;
        raw = NULL;
    }
    free(raw);

    if (!is_tar_archive(tar, tar_len)) {
        fprintf(stderr, "[-] '%s' is not a valid tar/tar.zst package\n", pkg_path);
        free(tar);
        return -1;
    }

    const uint8_t *m_data = NULL;
    size_t m_len = 0;
    if (tar_find_file(tar, tar_len, "manifest.ini", &m_data, &m_len) != 0) {
        fprintf(stderr, "[-] Package '%s' is missing manifest.ini\n", pkg_path);
        free(tar);
        return -1;
    }

    pkg_manifest_entry_t entries[PKG_MAX_ENTRIES];
    int count = parse_manifest_ini(m_data, m_len, entries, PKG_MAX_ENTRIES);
    if (count <= 0) {
        fprintf(stderr, "[-] Empty or invalid manifest.ini in '%s'\n", pkg_path);
        free(tar);
        return -1;
    }

    for (int i = 0; i < count; i++) {
        if (!entries[i].has_block || !entries[i].file[0]) {
            fprintf(stderr, "[-] manifest.ini section [%s] missing 'file' or 'block'\n",
                    entries[i].section);
            free(tar);
            return -1;
        }
        if (entries[i].block >= ONENAND_PROTECTED_BLOCK_START) {
            fprintf(stderr, "[-] ERROR: [%s] targets protected NVRAM block %u!\n",
                    entries[i].section, entries[i].block);
            free(tar);
            return -1;
        }
    }

    if (flasher_ensure_open_psi(s) != 0) {
        free(tar);
        return -1;
    }

    int rc = 0;
    for (int i = 0; i < count && rc == 0; i++) {
        const uint8_t *fdata = NULL;
        size_t fsize = 0;
        if (tar_find_file(tar, tar_len, entries[i].file, &fdata, &fsize) != 0) {
            fprintf(stderr, "[-] File '%s' (section [%s]) not found in archive\n",
                    entries[i].file, entries[i].section);
            rc = -1;
            break;
        }

        if (entries[i].type == PKG_TYPE_BSR) {
            if (entries[i].block != 0U) {
                fprintf(stderr, "[-] BSR section [%s] must target block 0\n", entries[i].section);
                rc = -1;
                break;
            }
            rc = flasher_flash_psi_buf(s, fdata, fsize, entries[i].file);
        } else if (entries[i].type == PKG_TYPE_OIMG) {
            bool already_oimg = (fsize >= sizeof(oimg_header_t)) &&
                                (memcmp(fdata, "OIMG", 4) == 0);
            if (already_oimg) {
                rc = flash_buffer_to_blocks(s, entries[i].block, fdata, fsize, entries[i].section);
            } else {
                size_t total = sizeof(oimg_header_t) + fsize;
                uint8_t *wrapped = (uint8_t *)malloc(total);
                if (!wrapped) {
                    rc = -1;
                    break;
                }
                oimg_header_t hdr;
                build_oimg_header(&hdr, entries[i].load_addr, entries[i].entry_addr,
                                  fdata, fsize, entries[i].name);
                memcpy(wrapped, &hdr, sizeof(hdr));
                memcpy(wrapped + sizeof(hdr), fdata, fsize);
                rc = flash_buffer_to_blocks(s, entries[i].block, wrapped, total, entries[i].section);
                free(wrapped);
            }
        } else {
            rc = flash_buffer_to_blocks(s, entries[i].block, fdata, fsize, entries[i].section);
        }
    }

    free(tar);
    return rc;
}
