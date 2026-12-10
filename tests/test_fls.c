#include "fls.h"
#include "dffs.h"
#include "flasher.h"
#include "open_psi_embedded.h"

#include <stdio.h>
#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

/* Real-agent host test (tests/test_ofls4_agent.c): links the device-side
 * ofls4.c with stubs instead of the mock re-implementation below. */
void test_ofls4_agent(void);

/* Test data is not vendored: point OPENIFWD_TEST_ROOT at the repository root
 * (default: "..", i.e. running via `make -C openIFWD test`). */
static const char *test_root(void) {
    const char *r = getenv("OPENIFWD_TEST_ROOT");
    return (r && r[0]) ? r : "..";
}

static char g_pbuf[16][1024];
static int g_pidx = 0;
static const char *tpath(const char *rel) {
    char *b = g_pbuf[g_pidx++ % 16];
    snprintf(b, sizeof(g_pbuf[0]), "%s/%s", test_root(), rel);
    return b;
}


static void test_fls_parsing(const char *fls_path) {
    printf("[TEST] Testing FLS parser on: %s\n", fls_path);

    fls_file_t *fls = fls_open(fls_path);
    if (!fls) {
        printf("[SKIP] Sample FLS %s not found (set OPENIFWD_TEST_ROOT)\n", fls_path);
        if (getenv("OPENIFWD_TEST_REQUIRE")) {
            fprintf(stderr, "[FAIL] OPENIFWD_TEST_REQUIRE is set but %s is missing\n", fls_path);
            assert(0 && "required test image missing");
        }
        return;
    }

    assert(fls->chunk_count > 0);
    printf("[+] Parsed %zu chunks\n", fls->chunk_count);

    const fls_chunk_info_t *c = fls_find_chunk(fls, FLS_TAG_FILE_HDR);
    assert(c != NULL);
    assert(c->tag == FLS_TAG_FILE_HDR);

    size_t sz = 0;
    const uint8_t *data = fls_get_chunk_payload(fls, c, &sz);
    assert(data != NULL);
    assert(sz == c->payload_size);

    if (fls->toc_count > 0) {
        assert(fls->toc_entries != NULL);
        assert(strlen(fls->toc_entries[0].filename) > 0);
        printf("[+] TOC entry [0] filename: %s, mem_class: 0x%08x\n",
               fls->toc_entries[0].filename, fls->toc_entries[0].mem_class);
    }

    fls_close(fls);
    printf("[TEST] FLS parser PASSED!\n");
}

static void test_firmware_structure(void) {
    printf("[TEST] Testing Samsung GT-S5222 firmware structure...\n");

    const char *psi_path = tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_psi.fls");
    fls_file_t *psi = fls_open(psi_path);
    if (psi) {
        /* PSI Partition Table: Tag 11 must be present and exactly 1628 bytes */
        const fls_chunk_info_t *c11 = fls_find_chunk(psi, FLS_TAG_PARTITION_TABLE);
        assert(c11 != NULL);
        assert(c11->payload_size == 1628);
        printf("[+] PSI Tag 11 validated: %zu bytes (partition table metadata)\n", c11->payload_size);

        /* Secondary Stage Initializer (RPSI): Tag 12 must be present */
        const fls_chunk_info_t *c12 = fls_find_chunk(psi, FLS_TAG_IMAGE_DATA);
        assert(c12 != NULL);
        assert(c12->payload_size == 129144);
        size_t rpsi_sz = 0;
        const uint8_t *rpsi_data = fls_get_chunk_payload(psi, c12, &rpsi_sz);
        assert(rpsi_data != NULL);
        uint32_t sub_len = *(const uint32_t *)(rpsi_data + 16);
        assert(sub_len == 129116);
        printf("[+] RPSI Tag 12 validated: total %zu bytes, code payload %u bytes\n", rpsi_sz, sub_len);

        /* Bootloader Executable Payload (Tag 18 / RPSI): Must be present */
        const fls_chunk_info_t *c18 = fls_find_chunk(psi, FLS_TAG_RPSI);
        assert(c18 != NULL);
        assert(c18->payload_size == 57664);
        size_t rpsi18_sz = 0;
        const uint8_t *rpsi18_data = fls_get_chunk_payload(psi, c18, &rpsi18_sz);
        assert(rpsi18_data != NULL);
        assert(rpsi18_sz == 57664);
        uint32_t sub_len18 = *(const uint32_t *)(rpsi18_data + 8);
        assert(sub_len18 == 57644);
        uint32_t entry_branch = *(const uint32_t *)(rpsi18_data + 20);
        assert(entry_branch == 0xea002ad7);
        printf("[+] RPSI Tag 18 validated: total %zu bytes, code payload %u bytes, entry branch 0x%08x\n",
               rpsi18_sz, sub_len18, entry_branch);

        fls_close(psi);
    }

    printf("[TEST] Samsung GT-S5222 firmware structure PASSED!\n");
}

static void test_flash_sections(void) {
    printf("[TEST] Testing stock firmware components (Tag 15 partitions & Tag 12 chunks)...\n");

    /* 1. Test BSY */
    fls_file_t *bsy = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_BSY.fls"));
    if (bsy) {
        fls_sec_cfg_entry_t entries[8];
        size_t count = 0;
        assert(fls_get_sec_cfg_entries(bsy, entries, 8, &count) == 0);
        assert(count == 2);
        assert(entries[0].load_address == 0x63200000);
        assert(entries[1].load_address == 0x66000000);

        const fls_chunk_info_t *t12[8];
        size_t t12_cnt = fls_find_all_chunks(bsy, FLS_TAG_IMAGE_DATA, t12, 8);
        assert(t12_cnt == 2);
        printf("[+] BSY validated: 2 partitions (0x%08X, 0x%08X), 2 image chunks\n",
               entries[0].load_address, entries[1].load_address);
        fls_close(bsy);
    }

    /* 2. Test CDS */
    fls_file_t *cds = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_CDS.fls"));
    if (cds) {
        fls_sec_cfg_entry_t entries[8];
        size_t count = 0;
        assert(fls_get_sec_cfg_entries(cds, entries, 8, &count) == 0);
        assert(count == 1);
        assert(entries[0].load_address == 0x63F60000);
        printf("[+] CDS validated: partition 0x%08X (size %u bytes)\n",
               entries[0].load_address, entries[0].image_size);
        fls_close(cds);
    }

    /* 3. Test CSC / DFFS */
    fls_file_t *csc = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222OXEMJ1_CSC.dffs"));
    if (csc) {
        fls_sec_cfg_entry_t entries[8];
        size_t count = 0;
        assert(fls_get_sec_cfg_entries(csc, entries, 8, &count) == 0);
        assert(count == 1);
        assert(entries[0].load_address == 0x44160000);
        printf("[+] CSC / DFFS validated: NAND partition 0x%08X (size %u bytes)\n",
               entries[0].load_address, entries[0].image_size);
        fls_close(csc);
    }

    printf("[TEST] Stock firmware components PASSED!\n");
}

static void test_fls_payload_extraction(void) {
    printf("[TEST] Testing pure payload extraction (stripping 28-byte FLS subheader)...\n");

    /* 1. Test Second Level Bootloader (SLB - Block 2) */
    fls_file_t *slb = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_slb.fls"));
    if (slb) {
        const fls_chunk_info_t *c = fls_find_chunk(slb, FLS_TAG_IMAGE_DATA);
        assert(c != NULL);
        assert(c->payload_size == 283728);

        size_t img_sz = 0;
        const uint8_t *img = fls_get_image_data(slb, c, &img_sz);
        assert(img != NULL);
        assert(img_sz == 283700); /* 283728 - 28 bytes header */

        /* Ensure 28-byte FLS subheader metadata was stripped */
        uint32_t first_word = *(const uint32_t *)img;
        assert(first_word == 0x00000000); /* Vector/BSS space */
        uint32_t sub_tag = *(const uint32_t *)(img + 12);
        assert(sub_tag != 0x00002D72); /* Must NOT be the FLS subheader CRC/tag */

        /* Verify executable ARM code at offset 0x400 (Target execution address 0x60000400) */
        uint32_t arm_entry_opcode = *(const uint32_t *)(img + 0x400);
        assert(arm_entry_opcode == 0xEB000261); /* bl reset/init */
        uint32_t arm_mrs = *(const uint32_t *)(img + 0x404);
        assert(arm_mrs == 0xE10F0000); /* mrs r0, CPSR */

        printf("[+] SLB (Block 2): 28-byte subheader stripped. Size %zu bytes, ARM entry at 0x400 validated: 0x%08X (bl)\n",
               img_sz, arm_entry_opcode);
        fls_close(slb);
    }

    /* 2. Test Baseband System (BSY - Block 10) */
    fls_file_t *bsy = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_BSY.fls"));
    if (bsy) {
        const fls_chunk_info_t *chunks[4];
        size_t n = fls_find_all_chunks(bsy, FLS_TAG_IMAGE_DATA, chunks, 4);
        assert(n == 2);

        /* Chunk 0: Boot core & vector header */
        size_t sz0 = 0;
        const uint8_t *d0 = fls_get_image_data(bsy, chunks[0], &sz0);
        assert(d0 != NULL);
        assert(sz0 == 6525748);
        uint32_t branch_op = *(const uint32_t *)d0;
        assert(branch_op == 0xEA00007E); /* b reset_handler */
        assert(memcmp(d0 + 4, "liHU", 4) == 0);

        /* Chunk 1: Main system code */
        size_t sz1 = 0;
        const uint8_t *d1 = fls_get_image_data(bsy, chunks[1], &sz1);
        assert(d1 != NULL);
        assert(sz1 == 30082376);
        uint16_t thumb_push = *(const uint16_t *)d1;
        assert(thumb_push == 0xB4FE); /* push {r1..r7, lr} */

        printf("[+] BSY (Block 10): 28-byte subheader stripped. Chunk 0 branch 0x%08X ('liHU'), Chunk 1 Thumb 0x%04X validated\n",
               branch_op, thumb_push);
        fls_close(bsy);
    }

    /* 3. Test CDS & CSC/DFFS */
    fls_file_t *cds = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_CDS.fls"));
    if (cds) {
        const fls_chunk_info_t *c = fls_find_chunk(cds, FLS_TAG_IMAGE_DATA);
        assert(c != NULL);
        size_t sz = 0;
        const uint8_t *d = fls_get_image_data(cds, c, &sz);
        assert(d != NULL && sz == 346452);
        assert(memcmp(d + 12, "CJKT", 4) == 0);
        printf("[+] CDS: 28-byte subheader stripped. Size %zu bytes, signature 'CJKT' validated\n", sz);
        fls_close(cds);
    }

    fls_file_t *csc = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222OXEMJ1_CSC.dffs"));
    if (csc) {
        const fls_chunk_info_t *c = fls_find_chunk(csc, FLS_TAG_IMAGE_DATA);
        assert(c != NULL);
        size_t sz = 0;
        const uint8_t *d = fls_get_image_data(csc, c, &sz);
        assert(d != NULL && sz == 49514884);
        assert(memcmp(d + 12, "IDF@", 4) == 0);
        printf("[+] CSC/DFFS: 28-byte subheader stripped. Size %zu bytes, signature 'IDF@' validated\n", sz);
        fls_close(csc);
    }

    printf("[TEST] Pure payload extraction test PASSED!\n");
}

static void test_cds_csc_layout(void) {
    printf("[TEST] Testing CDS/CSC partition layout against the working dump...\n");

    fls_file_t *cds = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_CDS.fls"));
    assert(cds != NULL);
    const fls_chunk_info_t *c = fls_find_chunk(cds, FLS_TAG_IMAGE_DATA);
    assert(c != NULL);
    size_t n = 0;
    const uint8_t *p = fls_get_image_data(cds, c, &n);
    assert(p != NULL && n == 346452);
    assert(memcmp(p + 12, "CJKT", 4) == 0);

    const char *part_path = tpath("reverse_samsungstar3/dumps/partitions/part_4_type0x15_332_8.bin");
    FILE *f = fopen(part_path, "rb");
    assert(f != NULL);
    size_t part_len = ONENAND_PART_CSC_BLOCKS * ONENAND_BLOCK_SIZE;
    uint8_t *part = malloc(part_len);
    assert(part != NULL);
    assert(fread(part, 1, part_len, f) == part_len);
    fclose(f);

    /* CDS payload starts at CSC +0x800; the first 0x800 bytes are the header. */
    assert(memcmp(part + 0x800, p, n) == 0);
    for (size_t i = 0x800 + n; i < part_len; i++) assert(part[i] == 0xFF);
    uint32_t blocks = (uint32_t)((0x800 + n + ONENAND_BLOCK_SIZE - 1) / ONENAND_BLOCK_SIZE);
    assert(blocks == 3);
    free(part);
    fls_close(cds);

    /* The .dffs customization file is a file-level IDF@ container, not a raw
     * IFS image; raw-writing it would corrupt the IFS filesystem. */
    fls_file_t *dffs = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222OXEMJ1_CSC.dffs"));
    assert(dffs != NULL);
    c = fls_find_chunk(dffs, FLS_TAG_IMAGE_DATA);
    assert(c != NULL);
    p = fls_get_image_data(dffs, c, &n);
    assert(p != NULL && n == 49514884);
    assert(memcmp(p + 12, "IDF@", 4) == 0);
    fls_close(dffs);

    printf("[+] CDS payload at CSC +0x800 (3 blocks); .dffs is IDF@, not raw IFS\n");
    printf("[TEST] CDS/CSC layout PASSED!\n");
}

static void test_bsy_code_layout(void) {
    printf("[TEST] Testing BSY/CODE partition layout against the working dump...\n");

    fls_file_t *bsy = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_BSY.fls"));
    assert(bsy != NULL);
    const fls_chunk_info_t *chunks[8];
    size_t nch = fls_find_all_chunks(bsy, FLS_TAG_IMAGE_DATA, chunks, 8);
    assert(nch == 2);

    size_t n0 = 0, n1 = 0;
    const uint8_t *p0 = fls_get_image_data(bsy, chunks[0], &n0);
    const uint8_t *p1 = fls_get_image_data(bsy, chunks[1], &n1);
    assert(p0 != NULL && p1 != NULL);
    assert(n0 == 6525748 && n1 == 30082376);

    const char *part_path = tpath("reverse_samsungstar3/dumps/partitions/part_3_type0x01_10_322.bin");
    FILE *f = fopen(part_path, "rb");
    assert(f != NULL);
    size_t part_len = ONENAND_PART_CODE_BLOCKS * ONENAND_BLOCK_SIZE;
    uint8_t *part = malloc(part_len);
    assert(part != NULL);
    assert(fread(part, 1, part_len, f) == part_len);
    fclose(f);

    /* Header is preserved; chunk 0 at +0x1000, chunk 1 at +0x63B000. */
    assert(memcmp(part + 0x1000, p0, n0) == 0);
    size_t off1 = (0x1000 + n0 + 0xFFF) & ~(size_t)0xFFF;
    assert(off1 == 0x63B000);
    assert(memcmp(part + off1, p1, n1) == 0);
    assert(memcmp(part, p0, 0x1000) != 0);
    for (size_t i = off1 + n1; i < part_len; i++) assert(part[i] == 0xFF);
    free(part);
    fls_close(bsy);

    printf("[+] BSY chunks at CODE +0x1000 and +0x63B000; tail is 0xFF\n");
    printf("[TEST] BSY/CODE layout PASSED!\n");
}

static void test_nvram_safety(void) {
    printf("[TEST] Testing NVRAM memory safety protection (is_flash_range_safe)...\n");

    /* 1. Regions completely outside NVRAM range */
    assert(is_flash_range_safe(0x00000000, 0x00020000) == true); /* Block 0: BSR (psi_flash) */
    assert(is_flash_range_safe(0x00040000, 0x00060000) == true); /* Blocks 2..4: SLB */
    assert(is_flash_range_safe(0x00140000, 0x02840000) == true); /* Blocks 10..331: CODE / BSY */
    assert(is_flash_range_safe(0x07B40000, 0x00100000) == true); /* Starts after DYN_EEP (Block 986) */

    /* 2. Exact NVRAM range */
    assert(is_flash_range_safe(NVRAM_PROTECTED_START, NVRAM_PROTECTED_SIZE) == false);

    /* 3. Sub-ranges inside NVRAM */
    assert(is_flash_range_safe(0x07A40000, 0x1000) == false);     /* Beginning of NVRAM */
    assert(is_flash_range_safe(0x07B3F000, 0x1000) == false);     /* End of NVRAM */
    assert(is_flash_range_safe(0x07A80000, 0x1000) == false);     /* Middle of NVRAM */

    /* 4. Overlapping boundaries */
    assert(is_flash_range_safe(0x07A30000, 0x00020000) == false); /* Crosses start boundary */
    assert(is_flash_range_safe(0x07B00000, 0x00100000) == false); /* Crosses end boundary */
    assert(is_flash_range_safe(0x07000000, 0x01000000) == false); /* Completely encloses NVRAM */

    /* 5. NVRAM Dump Geometry & Parameters */
    assert(NVRAM_BLOCK_START == 978U);
    assert(NVRAM_BLOCK_END == 985U);
    assert(NVRAM_BLOCK_COUNT == 8U);
    assert(NVRAM_PROTECTED_START == 0x07A40000U);
    assert(NVRAM_PROTECTED_END == 0x07B40000U);
    assert(NVRAM_PROTECTED_SIZE == 0x00100000U); /* Exactly 1 MB = 8 blocks * 128 KB */

    printf("[TEST] NVRAM memory safety and dump geometry PASSED!\n");
}

static void test_flasher_hexdump(void) {
    printf("[TEST] Testing flasher_hexdump output formatting and boundary handling...\n");
    /* Null and 0-length checks */
    flasher_hexdump(NULL, 0, 0);
    flasher_hexdump(NULL, 100, 5);

    /* Verify with dummy data */
    uint8_t dummy[64];
    for (size_t i = 0; i < sizeof(dummy); i++) {
        dummy[i] = (uint8_t)(i + 32); /* printable ascii characters */
    }
    flasher_hexdump(dummy, sizeof(dummy), 2);
    printf("[TEST] flasher_hexdump PASSED!\n");
}

static uint32_t le32_at(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void test_builtin_psi_blobs(void) {
    printf("[TEST] Testing built-in Open PSI blobs (sizes, XOR-8, BSR header)...\n");

    /* Both agents are generated from the dwdtoolsrc/open_psi build artifacts.
     * Exact sizes are intentionally not asserted (they change with the PSI
     * build); only sanity ranges that must hold for any valid image. */
    assert(open_psi_ram_size > 0 && open_psi_ram_size < 200000); /* fits SYSRAM */
    assert(open_psi_packed_size > 512 && open_psi_packed_size <= ONENAND_BLOCK_SIZE);
    assert(open_psi_ram_binary[0] == 0x7e && open_psi_ram_binary[1] == 0x00 &&
           open_psi_ram_binary[2] == 0x00 && open_psi_ram_binary[3] == 0xea);

    uint8_t x8 = 0;
    for (size_t i = 0; i < open_psi_ram_size; i++) x8 ^= open_psi_ram_binary[i];
    assert(x8 == open_psi_ram_checksum);

    x8 = 0;
    for (size_t i = 0; i < open_psi_packed_size; i++) x8 ^= open_psi_packed_binary[i];
    assert(x8 == open_psi_packed_checksum);

    /* The packed image must carry a valid 512-byte BSR header. */
    const uint8_t *h = open_psi_packed_binary;
    assert(h[0] == 0x7e && h[1] == 0x00 && h[2] == 0x00 && h[3] == 0xea); /* b <entry> */
    assert(memcmp(h + 4, "liHU", 4) == 0);

    uint32_t xor32 = 0;
    for (int i = 0; i < 127; i++) xor32 ^= le32_at(h + 4 * i);
    assert(xor32 == le32_at(h + 0x1FC));

    printf("[+] open_psi_ram %zu B (XOR-8 0x%02X), packed %zu B (XOR-8 0x%02X), BSR XOR-32 OK\n",
           open_psi_ram_size, open_psi_ram_checksum, open_psi_packed_size, open_psi_packed_checksum);
    printf("[TEST] Built-in Open PSI blobs PASSED!\n");
}

static void test_slb_multiblock_geometry(void) {
    printf("[TEST] Testing Second Level Bootloader (SLB) multi-block flash geometry...\n");

    fls_file_t *slb = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_slb.fls"));
    if (slb) {
        const fls_chunk_info_t *c = fls_find_chunk(slb, FLS_TAG_IMAGE_DATA);
        assert(c != NULL);

        size_t payload_len = 0;
        const uint8_t *payload = fls_get_image_data(slb, c, &payload_len);
        assert(payload != NULL);
        assert(payload_len == 283700);

        /* 1. Calculate OneNAND blocks needed: ceil(283700 / 131072) == 3 blocks */
        uint32_t blocks_needed = (uint32_t)((payload_len + ONENAND_BLOCK_SIZE - 1) / ONENAND_BLOCK_SIZE);
        assert(blocks_needed == 3);

        /* Target range: Blocks 2, 3, 4 */
        uint32_t start_block = ONENAND_PART_EBL_START;
        assert(start_block == 2U);
        uint32_t end_block = start_block + blocks_needed - 1;
        assert(end_block == 4U);

        /* 2. Total pages: ceil(283700 / 2048) == 139 pages */
        uint32_t total_pages = (uint32_t)((payload_len + ONENAND_PAGE_SIZE - 1) / ONENAND_PAGE_SIZE);
        assert(total_pages == 139);

        /* 3. Verify every page mapping and block increment */
        for (uint32_t pages_done = 0; pages_done < total_pages; pages_done++) {
            uint32_t blk = start_block + (pages_done / ONENAND_PAGES_PER_BLOCK);
            uint32_t p   = pages_done % ONENAND_PAGES_PER_BLOCK;

            if (pages_done < 64) {
                assert(blk == 2);
                assert(p == pages_done);
            } else if (pages_done < 128) {
                assert(blk == 3);
                assert(p == pages_done - 64);
            } else {
                assert(blk == 4);
                assert(p == pages_done - 128);
            }
        }

        printf("[+] SLB multi-block geometry validated: %zu bytes -> %u blocks (Blocks 2..4), %u pages\n",
               payload_len, blocks_needed, total_pages);
        fls_close(slb);
    }

    printf("[TEST] SLB multi-block geometry PASSED!\n");
}

static void test_psi_flash_block0_geometry(void) {
    printf("[TEST] Testing Primary Stage Initializer (psi_flash / Block 0) flash geometry...\n");

    fls_file_t *psi = fls_open(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_psi.fls"));
    if (psi) {
        const fls_chunk_info_t *c = fls_find_chunk(psi, FLS_TAG_IMAGE_DATA);
        assert(c != NULL);

        size_t payload_len = 0;
        const uint8_t *payload = fls_get_image_data(psi, c, &payload_len);
        assert(payload != NULL);
        assert(payload_len == 129116);

        /* 1. Target is strictly Block 0 (BSR) */
        uint32_t target_block = ONENAND_PART_BSR_START;
        assert(target_block == 0U);

        /* 2. Calculate OneNAND blocks needed: ceil(129116 / 131072) == 1 block */
        uint32_t blocks_needed = (uint32_t)((payload_len + ONENAND_BLOCK_SIZE - 1) / ONENAND_BLOCK_SIZE);
        assert(blocks_needed == 1U);
        assert(blocks_needed <= ONENAND_PART_BSR_BLOCKS);

        /* 3. Total pages under EBL FUN_60018d9c layout:
         * Page 0 holds strictly 512 bytes BSR header + 1536 bytes 0xFF.
         * Remaining (payload_len - 512) bytes = 128604 bytes across Pages 1..63.
         * 128604 / 2048 = 62 full pages + 1628 bytes on Page 63.
         * Total = 1 + 63 = 64 pages (exact capacity of 1 Block). */
        uint32_t shift_pages = 1 + (uint32_t)((payload_len - 512 + ONENAND_PAGE_SIZE - 1) / ONENAND_PAGE_SIZE);
        assert(shift_pages == 64U);
        size_t last_page_code_bytes = (payload_len - 512) - (62 * ONENAND_PAGE_SIZE);
        assert(last_page_code_bytes == 1628);

        /* 4. Verify all pages target Block 0 */
        for (uint32_t p = 0; p < shift_pages; p++) {
            uint32_t blk = target_block + (p / ONENAND_PAGES_PER_BLOCK);
            uint32_t page = p % ONENAND_PAGES_PER_BLOCK;
            assert(blk == 0);
            assert(page == p);
        }

        printf("[+] PSI (Block 0 / BSR) geometry validated: %zu bytes -> Block 0, %u pages (EBL 0x600 shift aligned)\n",
               payload_len, shift_pages);
        fls_close(psi);
    }

    printf("[TEST] PSI (Block 0 / BSR) flash geometry PASSED!\n");
}

static void test_bootrom_uart_telemetry(void) {
    printf("[TEST] Testing Boot ROM UART 12-byte telemetry frame parsing...\n");

    /* Mock 12-byte Boot ROM response frame */
    /* 0xF0 0x0A [SCU_CFG CHIP_ID BOOT_MODE PLL_STAT CLK_DIV SCU_RESET PWR_STAT SYS_STAT SEC_STAT] 0xFF */
    /* Example: Chip ID 0x21 (Step 2, Rev 1), SCU 0x03, Boot 0x01, PLL 0x05, CLK 0x02, RESET 0x00 */
    uint8_t valid_frame[12] = {
        0xF0, 0x0A, 0x03, 0x21, 0x01, 0x05, 0x02, 0x00, 0x80, 0x10, 0x00, 0xFF
    };

    bootrom_uart_telemetry_t telem;
    int res = bootrom_uart_parse_telemetry(valid_frame, sizeof(valid_frame), &telem);
    assert(res == 0);
    assert(telem.scu_cfg == 0x03);
    assert(telem.chip_id == 0x21);
    assert(telem.chip_step == 2);
    assert(telem.chip_rev == 1);
    assert(telem.boot_mode == 0x01);
    assert(telem.pll_stat == 0x05);
    assert(telem.clk_div == 0x02);
    assert(telem.scu_reset == 0x00);
    assert(telem.pwr_stat == 0x80);
    assert(telem.sys_stat == 0x10);
    assert(telem.sec_stat == 0x00);

    /* Malformed frame tests */
    /* 1. NULL frame or frame length < 12 */
    assert(bootrom_uart_parse_telemetry(NULL, 12, &telem) == -1);
    assert(bootrom_uart_parse_telemetry(valid_frame, 11, &telem) == -1);

    /* 2. Invalid start tag (not 0xF0) */
    uint8_t bad_start[12];
    memcpy(bad_start, valid_frame, 12);
    bad_start[0] = 0xAA;
    assert(bootrom_uart_parse_telemetry(bad_start, 12, &telem) == -2);

    /* 3. Invalid payload length (not 0x0A) */
    uint8_t bad_len[12];
    memcpy(bad_len, valid_frame, 12);
    bad_len[1] = 0x09;
    assert(bootrom_uart_parse_telemetry(bad_len, 12, &telem) == -3);

    /* 4. Invalid stop tag (not 0xFF) */
    uint8_t bad_stop[12];
    memcpy(bad_stop, valid_frame, 12);
    bad_stop[11] = 0xFE;
    assert(bootrom_uart_parse_telemetry(bad_stop, 12, &telem) == -4);

    printf("[+] Boot ROM UART 12-byte telemetry parsing and validation PASSED!\n");
}

static void test_boot_flag_protection_and_geometry(void) {
    printf("[TEST] Testing Boot Status Flag (Block 995) geometry and protection rules...\n");

    /* 1. Verify Constants */
    assert(ONENAND_BOOT_FLAG_BLOCK == 995U);
    assert(ONENAND_BOOT_FLAG_PAGE == 63U);
    assert(ONENAND_BOOT_FLAG_OFFSET == 0x7FCU);

    /* 2. Verify Protection Logic */
    assert(ONENAND_IS_PROTECTED_BLOCK(0) == 0);
    assert(ONENAND_IS_PROTECTED_BLOCK(2) == 0);
    assert(ONENAND_IS_PROTECTED_BLOCK(10) == 0);
    assert(ONENAND_IS_PROTECTED_BLOCK(977) == 0);

    /* Blocks 978..994 MUST be protected */
    assert(ONENAND_IS_PROTECTED_BLOCK(978) != 0);
    assert(ONENAND_IS_PROTECTED_BLOCK(985) != 0);
    assert(ONENAND_IS_PROTECTED_BLOCK(994) != 0);

    /* Block 995 MUST be permitted (for Boot Status Flag update) */
    assert(ONENAND_IS_PROTECTED_BLOCK(995) == 0);

    /* Blocks 996..1023 MUST remain protected */
    assert(ONENAND_IS_PROTECTED_BLOCK(996) != 0);
    assert(ONENAND_IS_PROTECTED_BLOCK(1022) != 0);
    assert(ONENAND_IS_PROTECTED_BLOCK(1023) != 0);

    /* 3. Verify Geometry & Addresses */
    uint32_t block_byte_offset = (ONENAND_BOOT_FLAG_PAGE * ONENAND_PAGE_SIZE) + ONENAND_BOOT_FLAG_OFFSET;
    assert(block_byte_offset == 0x1FFFCU);

    uint32_t chip_phys_addr = (ONENAND_BOOT_FLAG_BLOCK * ONENAND_BLOCK_SIZE) + block_byte_offset;
    assert(chip_phys_addr == 0x07C7FFFCU);

    printf("[+] Boot Status Flag geometry verified: Block 995, Page 63, Offset 0x7FC (Phys 0x%08X)\n", chip_phys_addr);
    printf("[+] NVRAM Protection verified: 978..994 & 996..1023 protected, 995 permitted\n");
    printf("[TEST] Boot Status Flag protection & geometry PASSED!\n");
}

static void test_dffs_idf_application(void) {
    printf("[TEST] Testing DFFS (IDF@) -> FAT16 -> XSR2 pipeline...\n");
    const char *dffs_path = tpath("S5222XXMJ1_OXEMJ1/S5222OXEMJ1_CSC.dffs");
    fls_file_t *fls = fls_open(dffs_path);
    assert(fls != NULL);

    const fls_chunk_info_t *c = fls_find_chunk(fls, FLS_TAG_IMAGE_DATA);
    assert(c != NULL);
    size_t idf_len = 0;
    const uint8_t *idf = fls_get_image_data(fls, c, &idf_len);
    assert(idf != NULL && idf_len > 32);
    assert(memcmp(idf + 12, "IDF@", 4) == 0);

    uint8_t *img = calloc(1, IFS_FAT16_IMAGE_SIZE);
    assert(img != NULL);
    assert(dffs_init_empty_fat16(img, IFS_FAT16_IMAGE_SIZE) == 0);
    assert(dffs_is_valid_fat16_bpb(img, IFS_FAT16_IMAGE_SIZE));
    assert(dffs_apply_idf(img, IFS_FAT16_IMAGE_SIZE, idf, idf_len) == 0);

    /* Apply a second time to verify in-place overwrite & cluster freeing */
    assert(dffs_apply_idf(img, IFS_FAT16_IMAGE_SIZE, idf, idf_len) == 0);

    uint8_t p00_m[2048], p00_s[64], d_s[64];
    /* Verify byte-for-byte match against stock nand_full_raw.bin block 340+47 */
    static const uint8_t stock_blk47_hdr[72] = {
        0x60,0x00,0x01,0x00, 0x0f,0x00,0x00,0x00, 0x01,0x00,0x00,0x00, 0x58,0x53,0x52,0x32,
        0x97,0x01,0x00,0x00, 0x08,0x00,0x00,0x00, 0xa5,0xa5,0xa5,0xa5, 0x63,0x05,0x00,0x00,
        0x01,0x00,0x00,0x00, 0x68,0xfe,0xff,0xff, 0xf7,0xff,0xff,0xff, 0xfe,0xff,0xff,0xff,
        0xa7,0xac,0xad,0xcd, 0x9c,0xfa,0xff,0xff, 0x5a,0x5a,0x5a,0x5a, 0xff,0xff,0xff,0xff,
        0x23,0x00,0x00,0x00, 0xdc,0xff,0xff,0xff
    };
    dffs_build_xsr2_p00(p00_m, p00_s, 0x197U, 8U, 0x563U, 1U);
    assert(memcmp(p00_m, stock_blk47_hdr, sizeof(stock_blk47_hdr)) == 0);
    assert(p00_s[2] == 0x01 && p00_s[3] == 0x00 && p00_s[14] == 0x00);

    dffs_build_xsr2_data_spare(d_s, 16U);
    assert(d_s[2] == 16U && d_s[3] == (uint8_t)~16U && d_s[4] == 0x08);

    /* LBN 0 superblock copy must match the stock format (phys 340):
     * zeroed word set, zero-filled tail, spare[2]=spare[6]=0. A normal
     * data-block header here makes CODE's BML reject the volume. */
    static const uint8_t stock_lbn0_hdr[72] = {
        0x60,0x00,0x01,0x00, 0x0f,0x00,0x00,0x00, 0x01,0x00,0x00,0x00, 0x58,0x53,0x52,0x32,
        0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00, 0xff,0xff,0xff,0xff, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
        0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,
        0x23,0x00,0x00,0x00, 0xdc,0xff,0xff,0xff
    };
    dffs_build_xsr2_p00(p00_m, p00_s, 0U, 0U, 0U, 1U);
    assert(memcmp(p00_m, stock_lbn0_hdr, sizeof(stock_lbn0_hdr)) == 0);
    assert(p00_s[2] == 0x00 && p00_s[3] == 0x00 && p00_s[4] == 0x00 && p00_s[6] == 0x00 &&
           p00_s[14] == 0x00);
    bool lbn0_tail_zero = true;
    for (size_t i = 72; i < 2048; i++) {
        if (p00_m[i] != 0x00) { lbn0_tail_zero = false; break; }
    }
    assert(lbn0_tail_zero);

    /* Free-pool header must match stock phys 408: 0xFFFFFFFF in the lbn,
     * gen, erase-count and +0x24/+0x28 fields. */
    dffs_build_xsr2_p00(p00_m, p00_s, 0xFFFFFFFFU, 0xFFFFFFFFU, 123U, 1U);
    assert(memcmp(p00_m + 0x10, (const uint8_t *)"\xff\xff\xff\xff\xff\xff\xff\xff\xa5\xa5\xa5\xa5", 12) == 0);
    assert(memcmp(p00_m + 0x1C, (const uint8_t *)"\xff\xff\xff\xff\x01\x00\x00\x00\xff\xff\xff\xff\xff\xff\xff\xff", 16) == 0);
    assert(p00_s[2] == 0x01 && p00_s[14] == 0x00);

    FILE *out = fopen("/tmp/test_dffs_out.img", "wb");
    if (out) {
        fwrite(img, 1, IFS_FAT16_IMAGE_SIZE, out);
        fclose(out);
    }

    free(img);
    fls_close(fls);
    printf("[TEST] DFFS (IDF@) -> FAT16 -> XSR2 pipeline PASSED!\n");
}

typedef struct {
    uint8_t  rx_queue[512 * 1024];
    size_t   rx_head;
    size_t   rx_tail;
    size_t   max_read_chunk;
    uint32_t last_cmd;
    uint32_t write_calls;
    uint32_t session_id;
    uint32_t session_counter;
    uint32_t stored_block_id;
    uint8_t  stored_block[64 * ONENAND_RAW_PAGE_SIZE];
    uint8_t  mem[8192];
    uint8_t  pending_cmd_valid;
    ofls4_cmd_t pending_cmd;
    uint32_t job_id;
    uint32_t job_type;
    uint32_t job_addr;
    uint32_t job_total;
    uint32_t job_done;
    uint32_t job_state;
} mock_ofls_state_t;

static uint32_t mock_crc32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int j = 0; j < 8; j++) {
            crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
        }
    }
    return ~crc;
}

static void mock_queue_bytes(mock_ofls_state_t *st, const void *data, size_t len) {
    assert(st->rx_tail + len <= sizeof(st->rx_queue));
    memcpy(st->rx_queue + st->rx_tail, data, len);
    st->rx_tail += len;
}

static int mock_read(transport_t *t, void *buf, size_t count, int timeout_ms) {
    (void)timeout_ms;
    mock_ofls_state_t *st = (mock_ofls_state_t *)t->priv;
    if (st->rx_head >= st->rx_tail) return 0;
    size_t avail = st->rx_tail - st->rx_head;
    size_t n = (count < avail) ? count : avail;
    if (st->max_read_chunk > 0 && n > st->max_read_chunk) n = st->max_read_chunk;
    memcpy(buf, st->rx_queue + st->rx_head, n);
    st->rx_head += n;
    if (st->rx_head == st->rx_tail) {
        st->rx_head = 0;
        st->rx_tail = 0;
    }
    return (int)n;
}

static void mock_queue_resp(mock_ofls_state_t *st, const ofls4_cmd_t *cmd,
                            uint16_t status, uint16_t flags, uint32_t bytes_done,
                            uint32_t progress, uint32_t payload_crc) {
    ofls4_resp_t r;
    memset(&r, 0, sizeof(r));
    r.magic = OFLS4_MAGIC_RESP;
    r.status = status;
    r.flags = flags;
    r.seq = cmd->seq;
    r.session = cmd->session;
    r.bytes_done = bytes_done;
    r.progress = progress;
    r.payload_crc = payload_crc;
    r.hdr_crc = mock_crc32(&r, OFLS4_HDR_SIZE - 4U);
    mock_queue_bytes(st, &r, sizeof(r));
}

static void mock_queue_job_info(mock_ofls_state_t *st) {
    uint32_t info[8] = {st->job_id, st->job_state, st->job_done, st->job_total,
                        st->job_addr, 0U, 0U, 0U};
    mock_queue_bytes(st, info, sizeof(info));
}

static int mock_write(transport_t *t, const void *buf, size_t count) {
    mock_ofls_state_t *st = (mock_ofls_state_t *)t->priv;
    const uint8_t *p = (const uint8_t *)buf;
    st->write_calls++;

    if (!st->pending_cmd_valid && count == sizeof(ofls4_cmd_t)) {
        ofls4_cmd_t cmd;
        memcpy(&cmd, p, sizeof(cmd));
        assert(cmd.magic == OFLS4_MAGIC_CMD);
        assert(mock_crc32(&cmd, OFLS4_HDR_SIZE - 4U) == cmd.hdr_crc);
        st->last_cmd = cmd.cmd;

        if (cmd.cmd == OFLS4_CMD_HELLO) {
            if (cmd.session == 0U || cmd.session != st->session_id) {
                st->session_counter++;
                st->session_id = 0xC0000000U + st->session_counter;
            }
            cmd.session = st->session_id;
            ofls4_hello_info_t info;
            memset(&info, 0, sizeof(info));
            info.version = OFLS4_VERSION;
            info.features = OFLS4_CAP_HDR_CRC32 | OFLS4_CAP_SEQ | OFLS4_CAP_IDEMPOTENT |
                            OFLS4_CAP_BATCH | OFLS4_CAP_STREAM_AT | OFLS4_CAP_VERIFY |
                            OFLS4_CAP_SPARSE | OFLS4_CAP_JOBS | OFLS4_CAP_STATS |
                            OFLS4_CAP_MEM | OFLS4_CAP_OTP;
            info.max_batch_pages = 64U;
            info.max_payload = 135168U;
            info.header_size = OFLS4_HDR_SIZE;
            info.response_size = OFLS4_HDR_SIZE;
            info.batch_buf_bytes = 135236U;
            info.session_id = st->session_id;
            mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, sizeof(info), info.max_payload, info.features);
            mock_queue_bytes(st, &info, sizeof(info));
            return (int)count;
        }

        if (cmd.session != st->session_id) {
            mock_queue_resp(st, &cmd, OFLS4_ERR_SESSION, 0U, 0U, 0U, 0U);
            return (int)count;
        }

        switch (cmd.cmd) {
            case OFLS4_CMD_PAGES_WRITE:
            case OFLS4_CMD_PAGES_WRITE_RAW:
            case OFLS4_CMD_PAGE_WRITE:
            case OFLS4_CMD_PAGES_WRITE_SPARSE:
            case OFLS4_CMD_VERIFY_PAGES:
            case OFLS4_CMD_RAM_WRITE:
            case OFLS4_CMD_NAND_WRITE_AT:
            case OFLS4_CMD_MEM_WRITE:
                st->pending_cmd = cmd;
                st->pending_cmd_valid = 1;
                break;
            case OFLS4_CMD_PAGES_READ:
            case OFLS4_CMD_PAGES_READ_RAW: {
                uint32_t start_pg = cmd.arg0;
                uint32_t pg_cnt = cmd.arg1;
                bool raw = (cmd.cmd == OFLS4_CMD_PAGES_READ_RAW);
                size_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
                size_t payload_bytes = (size_t)pg_cnt * stride;
                uint8_t *tmp = malloc(payload_bytes + ONENAND_PAGES_PER_BLOCK);
                assert(tmp != NULL);
                memset(tmp, 0, payload_bytes + ONENAND_PAGES_PER_BLOCK);
                for (uint32_t i = 0; i < pg_cnt; i++) {
                    memcpy(tmp + (size_t)i * stride,
                           st->stored_block + (size_t)(start_pg + i) * ONENAND_RAW_PAGE_SIZE,
                           stride);
                }
                if (raw && pg_cnt >= 3) {
                    tmp[payload_bytes + 1] = 5U;
                    tmp[payload_bytes + 2] = 6U;
                    memset(tmp + 2U * stride, 0xFF, stride);
                }
                mock_queue_resp(st, &cmd, (raw && pg_cnt >= 3) ? OFLS4_ERR_IO : OFLS4_OK,
                                OFLS4_RESP_DONE, (uint32_t)payload_bytes, start_pg + pg_cnt,
                                mock_crc32(tmp, payload_bytes + ONENAND_PAGES_PER_BLOCK));
                mock_queue_bytes(st, tmp, payload_bytes + ONENAND_PAGES_PER_BLOCK);
                free(tmp);
                break;
            }
            case OFLS4_CMD_PAGE_READ: {
                const uint8_t *pg = st->stored_block + (size_t)cmd.arg0 * ONENAND_RAW_PAGE_SIZE;
                mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, ONENAND_PAGE_SIZE, cmd.arg0,
                                mock_crc32(pg, ONENAND_PAGE_SIZE));
                mock_queue_bytes(st, pg, ONENAND_PAGE_SIZE);
                break;
            }
            case OFLS4_CMD_PAGE_READ_RAW: {
                const uint8_t *pg = st->stored_block + (size_t)cmd.arg0 * ONENAND_RAW_PAGE_SIZE;
                mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, ONENAND_RAW_PAGE_SIZE, cmd.arg0,
                                mock_crc32(pg, ONENAND_RAW_PAGE_SIZE));
                mock_queue_bytes(st, pg, ONENAND_RAW_PAGE_SIZE);
                break;
            }
            case OFLS4_CMD_FLASH_ID:
                mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE,
                                (0x00ECU << 16) | 0x0030U, 0U, 0U);
                break;
            case OFLS4_CMD_BLOCK_ERASE: {
                uint32_t cnt = cmd.arg1 ? cmd.arg1 : 1U;
                uint32_t slice = cnt > 16U ? 16U : cnt;
                mock_queue_resp(st, &cmd, OFLS4_OK,
                                slice < cnt ? OFLS4_RESP_MORE : OFLS4_RESP_DONE,
                                slice, cmd.addr + slice, 0U);
                uint32_t diag[2] = {0U, 0U};
                mock_queue_bytes(st, diag, sizeof(diag));
                break;
            }
            case OFLS4_CMD_JOB_START: {
                st->job_id++;
                if (st->job_id == 0U) st->job_id = 1U;
                st->job_type = cmd.arg0 & 0xFFFFU;
                st->job_addr = cmd.addr;
                st->job_total = cmd.arg1;
                st->job_done = 0U;
                st->job_state = 1U;
                mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_MORE, 0U, cmd.addr, st->job_id);
                mock_queue_job_info(st);
                break;
            }
            case OFLS4_CMD_JOB_CONTINUE: {
                assert(cmd.arg0 == st->job_id);
                uint32_t remaining = st->job_total - st->job_done;
                uint32_t slice = remaining > 16U ? 16U : remaining;
                st->job_done += slice;
                st->job_addr += slice;
                if (st->job_done >= st->job_total) st->job_state = 2U;
                mock_queue_resp(st, &cmd, OFLS4_OK,
                                st->job_state == 2U ? OFLS4_RESP_DONE : OFLS4_RESP_MORE,
                                st->job_done, st->job_addr, st->job_id);
                uint32_t diag[2] = {0U, 0U};
                mock_queue_bytes(st, diag, sizeof(diag));
                break;
            }
            case OFLS4_CMD_JOB_STATUS:
            case OFLS4_CMD_JOB_CANCEL: {
                if (cmd.cmd == OFLS4_CMD_JOB_CANCEL && st->job_state == 1U) st->job_state = 3U;
                mock_queue_resp(st, &cmd, OFLS4_OK,
                                st->job_state == 2U ? OFLS4_RESP_DONE : OFLS4_RESP_MORE,
                                st->job_done, st->job_addr, st->job_id);
                mock_queue_job_info(st);
                break;
            }
            case OFLS4_CMD_MEM_READ: {
                uint32_t len = cmd.arg1;
                /* Serve the mock SDRAM window as-is (MEM_WRITE lands here). */
                mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, len, cmd.addr + len,
                                mock_crc32(st->mem, len));
                mock_queue_bytes(st, st->mem, len);
                break;
            }
            case OFLS4_CMD_NAND_READ_AT: {
                uint32_t len = cmd.arg1;
                uint32_t block = cmd.addr / ONENAND_BLOCK_SIZE;
                uint32_t page = (cmd.addr % ONENAND_BLOCK_SIZE) / ONENAND_PAGE_SIZE;
                uint8_t *tmp = malloc(len ? len : 1);
                assert(tmp != NULL);
                memset(tmp, 0xFF, len);
                if (block == st->stored_block_id) {
                    size_t avail = (64U - page) * ONENAND_PAGE_SIZE;
                    size_t n = len < avail ? len : avail;
                    memcpy(tmp, st->stored_block + (size_t)page * ONENAND_RAW_PAGE_SIZE, n);
                }
                mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, len, cmd.addr + len,
                                mock_crc32(tmp, len));
                mock_queue_bytes(st, tmp, len);
                free(tmp);
                break;
            }
            case OFLS4_CMD_GET_STATS: {
                ofls4_stats_t stats;
                memset(&stats, 0, sizeof(stats));
                stats.cmd_count = st->write_calls;
                stats.session_id = st->session_id;
                mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, sizeof(stats), 0U,
                                mock_crc32(&stats, sizeof(stats)));
                mock_queue_bytes(st, &stats, sizeof(stats));
                break;
            }
            case OFLS4_CMD_OTP_READ: {
                memset(st->mem, 0xFF, ONENAND_PAGE_SIZE);
                st->mem[0] = (uint8_t)cmd.addr;
                mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, ONENAND_PAGE_SIZE, cmd.addr + 1,
                                mock_crc32(st->mem, ONENAND_PAGE_SIZE));
                mock_queue_bytes(st, st->mem, ONENAND_PAGE_SIZE);
                break;
            }
            default:
                mock_queue_resp(st, &cmd, OFLS4_ERR_UNSUPPORTED, 0U, 0U, 0U, 0U);
                break;
        }
        return (int)count;
    }

    assert(st->pending_cmd_valid);
    ofls4_cmd_t cmd = st->pending_cmd;
    st->pending_cmd_valid = 0;

    if (cmd.cmd == OFLS4_CMD_PAGE_WRITE) {
        assert(count == ONENAND_PAGE_SIZE + 4U);
        st->stored_block_id = cmd.addr;
        memcpy(st->stored_block + (size_t)cmd.arg0 * ONENAND_RAW_PAGE_SIZE, p, ONENAND_PAGE_SIZE);
        mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, ONENAND_PAGE_SIZE, cmd.arg0,
                        mock_crc32(p, ONENAND_PAGE_SIZE));
        return (int)count;
    }

    if (cmd.cmd == OFLS4_CMD_PAGES_WRITE_SPARSE) {
        bool raw = (cmd.flags & OFLS4_FLAG_RAW) != 0U;
        size_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
        uint64_t bitmap = (uint64_t)(p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)) |
                          ((uint64_t)(p[4] | (p[5] << 8) | (p[6] << 16) | ((uint32_t)p[7] << 24)) << 32);
        uint32_t present = 0U;
        for (uint32_t i = 0; i < 64U; i++) {
            if (bitmap & (1ULL << i)) present++;
        }
        /* arg1 packs count (low 16) and present (high 16). */
        assert((cmd.arg1 >> 16) == present);
        assert((cmd.arg1 & 0xFFFFU) >= 1U && (cmd.arg1 & 0xFFFFU) <= 64U);
        size_t data_bytes = (size_t)present * stride;
        assert(count == 8U + data_bytes + 4U);
        uint32_t trailer = (uint32_t)p[8 + data_bytes] | ((uint32_t)p[9 + data_bytes] << 8) |
                           ((uint32_t)p[10 + data_bytes] << 16) | ((uint32_t)p[11 + data_bytes] << 24);
        assert(mock_crc32(p, 8U + data_bytes) == trailer);
        /* Sparse writes run on a freshly erased target: model that here. */
        memset(st->stored_block, 0xFF, sizeof(st->stored_block));
        st->stored_block_id = cmd.addr;
        size_t off = 8U;
        for (uint32_t i = 0; i < (cmd.arg1 & 0xFFFFU); i++) {
            if ((bitmap & (1ULL << i)) == 0U) continue;
            memcpy(st->stored_block + (size_t)(cmd.arg0 + i) * ONENAND_RAW_PAGE_SIZE,
                   p + off, stride);
            off += stride;
        }
        mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, (uint32_t)data_bytes,
                        cmd.arg0 + (cmd.arg1 & 0xFFFFU), trailer);
        return (int)count;
    }

    if (cmd.cmd == OFLS4_CMD_VERIFY_PAGES) {
        uint32_t pg_cnt = cmd.arg1;
        size_t list_bytes = (size_t)pg_cnt * 4U;
        assert(count == list_bytes + 4U);
        uint64_t mis = 0U, ecc = 0U, io = 0U;
        uint32_t mis_count = 0U;
        for (uint32_t i = 0; i < pg_cnt; i++) {
            uint32_t expected = (uint32_t)p[(size_t)i * 4U] | ((uint32_t)p[(size_t)i * 4U + 1] << 8) |
                                ((uint32_t)p[(size_t)i * 4U + 2] << 16) | ((uint32_t)p[(size_t)i * 4U + 3] << 24);
            const uint8_t *pg = st->stored_block + (size_t)(cmd.arg0 + i) * ONENAND_RAW_PAGE_SIZE;
            if (mock_crc32(pg, ONENAND_PAGE_SIZE) != expected) {
                mis |= (1ULL << i);
                mis_count++;
            }
        }
        uint8_t res[24];
        memset(res, 0, sizeof(res));
        uint64_t vals[3] = {mis, ecc, io};
        for (int k = 0; k < 3; k++) {
            for (int b = 0; b < 8; b++) {
                res[k * 8 + b] = (uint8_t)((vals[k] >> (8 * b)) & 0xFFU);
            }
        }
        mock_queue_resp(st, &cmd, mis ? OFLS4_ERR_MISMATCH : OFLS4_OK, OFLS4_RESP_DONE,
                        mis_count, cmd.arg0 + pg_cnt, mock_crc32(res, sizeof(res)));
        mock_queue_bytes(st, res, sizeof(res));
        return (int)count;
    }

    if (cmd.cmd == OFLS4_CMD_NAND_WRITE_AT) {
        bool raw = (cmd.flags & OFLS4_FLAG_RAW) != 0U;
        size_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
        uint32_t npages = cmd.arg1 / (uint32_t)stride;
        assert(count == (size_t)cmd.arg1 + (size_t)npages * 4U);
        uint32_t block = cmd.addr / ONENAND_BLOCK_SIZE;
        uint32_t start_page = (cmd.addr % ONENAND_BLOCK_SIZE) / (uint32_t)stride;
        st->stored_block_id = block;
        uint8_t *all = malloc(cmd.arg1);
        assert(all != NULL);
        for (uint32_t i = 0; i < npages; i++) {
            const uint8_t *seg = p + (size_t)i * (stride + 4U);
            memcpy(all + (size_t)i * stride, seg, stride);
            memcpy(st->stored_block + (size_t)(start_page + i) * ONENAND_RAW_PAGE_SIZE, seg, stride);
        }
        mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, cmd.arg1, cmd.addr + cmd.arg1,
                        mock_crc32(all, cmd.arg1));
        free(all);
        return (int)count;
    }

    if (cmd.cmd == OFLS4_CMD_MEM_WRITE) {
        uint32_t len = cmd.arg1;
        assert(count == (size_t)len + 4U);
        if (cmd.addr >= 0x60000000U && cmd.addr - 0x60000000U < sizeof(st->mem)) {
            memcpy(st->mem + (cmd.addr - 0x60000000U), p, len < sizeof(st->mem) ? len : sizeof(st->mem));
        }
        mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, len, cmd.addr + len,
                        mock_crc32(p, len));
        return (int)count;
    }

    if (cmd.cmd == OFLS4_CMD_RAM_WRITE) {
        mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, cmd.arg1, cmd.addr,
                        mock_crc32(p, cmd.arg1));
        return (int)count;
    }

    bool raw = (cmd.cmd == OFLS4_CMD_PAGES_WRITE_RAW);
    uint32_t start_pg = cmd.arg0;
    uint32_t pg_cnt = cmd.arg1;
    size_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    size_t payload_bytes = (size_t)pg_cnt * stride;
    assert(count == payload_bytes + 4U);
    st->stored_block_id = cmd.addr;

    uint32_t host_crc = (uint32_t)p[payload_bytes]
                      | ((uint32_t)p[payload_bytes + 1] << 8)
                      | ((uint32_t)p[payload_bytes + 2] << 16)
                      | ((uint32_t)p[payload_bytes + 3] << 24);
    uint32_t calc = mock_crc32(p, payload_bytes);
    assert(host_crc == calc);
    for (uint32_t i = 0; i < pg_cnt; i++) {
        memcpy(st->stored_block + (size_t)(start_pg + i) * ONENAND_RAW_PAGE_SIZE,
               p + (size_t)i * stride, stride);
    }
    mock_queue_resp(st, &cmd, OFLS4_OK, OFLS4_RESP_DONE, (uint32_t)payload_bytes,
                    start_pg + pg_cnt, calc);
    return (int)count;
}

static void test_ofls_batch_protocol(void) {
    printf("[TEST] Testing OFLS v4 batched read/write, jobs, verify, sparse, mem/stats...\n");

    mock_ofls_state_t *st = calloc(1, sizeof(mock_ofls_state_t));
    assert(st != NULL);
    st->max_read_chunk = 4096; /* Force short reads across 135 KB payload */
    st->stored_block_id = 12U;

    transport_ops_t ops = {0};
    ops.read = mock_read;
    ops.write = mock_write;
    transport_t trans = {&ops, st};

    flasher_config_t cfg = {0};
    cfg.is_usb = true;
    flasher_session_t *s = flasher_create(&trans, &cfg);
    assert(s != NULL);

    uint8_t *w_raw = malloc(64U * ONENAND_RAW_PAGE_SIZE);
    uint8_t *r_raw = malloc(64U * ONENAND_RAW_PAGE_SIZE);
    assert(w_raw && r_raw);
    for (size_t i = 0; i < 64U * ONENAND_RAW_PAGE_SIZE; i++) {
        w_raw[i] = (uint8_t)((i * 37U + (i >> 8)) & 0xFFU);
    }

    assert(flasher_ofls_write_pages_raw(s, 12, 0, 64, w_raw) == 0);
    assert(s->ofls_proto_version == OFLS4_VERSION);
    assert(s->ofls_hello_done && s->ofls_session != 0U);
    assert((s->ofls_features & OFLS4_CAP_BATCH) != 0U);
    assert((s->ofls_features & OFLS4_CAP_JOBS) != 0U);
    assert(st->last_cmd == OFLS4_CMD_PAGES_WRITE_RAW);

    uint8_t page_status[64];
    memset(page_status, 0, sizeof(page_status));
    assert(flasher_ofls_read_pages_raw(s, 12, 0, 64, r_raw, page_status) == 0);
    assert(st->last_cmd == OFLS4_CMD_PAGES_READ_RAW);
    assert(page_status[0] == 0U && page_status[1] == 5U && page_status[2] == 6U);
    assert(memcmp(w_raw, r_raw, 2U * ONENAND_RAW_PAGE_SIZE) == 0);
    assert(memcmp(w_raw + 3U * ONENAND_RAW_PAGE_SIZE,
                  r_raw + 3U * ONENAND_RAW_PAGE_SIZE,
                  61U * ONENAND_RAW_PAGE_SIZE) == 0);

    /* Partial mid-block main write + read verify */
    uint8_t partial_in[5 * ONENAND_PAGE_SIZE], partial_out[5 * ONENAND_PAGE_SIZE];
    for (size_t i = 0; i < sizeof(partial_in); i++) partial_in[i] = (uint8_t)(i ^ 0x5AU);
    assert(flasher_ofls_write_pages(s, 12, 7, 5, partial_in) == 0);
    assert(flasher_ofls_read_pages(s, 12, 7, 5, partial_out, NULL) == 0);
    assert(memcmp(partial_in, partial_out, sizeof(partial_in)) == 0);

    /* VERIFY_PAGES: clean first, then one deliberately wrong CRC. */
    uint32_t expected[5];
    for (uint32_t i = 0; i < 5U; i++) {
        expected[i] = mock_crc32(partial_in + (size_t)i * ONENAND_PAGE_SIZE, ONENAND_PAGE_SIZE);
    }
    ofls4_verify_result_t vr;
    assert(flasher_ofls_verify_pages(s, 12, 7, 5, expected, false, &vr) == 0);
    assert(vr.mismatch_count == 0U && vr.mismatch_bitmap == 0U);
    expected[2] ^= 0xDEADBEEFU;
    assert(flasher_ofls_verify_pages(s, 12, 7, 5, expected, false, &vr) == 0);
    assert(vr.mismatch_count == 1U);
    assert((vr.mismatch_bitmap & (1ULL << 2)) != 0U);

    /* Sparse write on a freshly erased model block: FF pages skipped. */
    uint8_t sparse_in[4 * ONENAND_PAGE_SIZE];
    memset(sparse_in, 0xFF, sizeof(sparse_in));
    memset(sparse_in, 0x11, ONENAND_PAGE_SIZE);
    memset(sparse_in + 2U * ONENAND_PAGE_SIZE, 0x22, ONENAND_PAGE_SIZE);
    assert(flasher_ofls_write_pages_sparse(s, 12, 0, 4, sparse_in, false) == 0);
    assert(st->last_cmd == OFLS4_CMD_PAGES_WRITE_SPARSE);
    uint8_t sparse_out[4 * ONENAND_PAGE_SIZE];
    assert(flasher_ofls_read_pages(s, 12, 0, 4, sparse_out, NULL) == 0);
    assert(memcmp(sparse_in, sparse_out, sizeof(sparse_in)) == 0);

    /* NAND_READ_AT over the stored block. */
    uint8_t at_buf[2 * ONENAND_PAGE_SIZE];
    assert(flasher_ofls_read_at(s, 12U * ONENAND_BLOCK_SIZE, at_buf, sizeof(at_buf), false) == 0);
    assert(memcmp(at_buf, sparse_out, sizeof(at_buf)) == 0);

    /* NAND_WRITE_AT (per-page trailers) + read back over READ_AT. */
    assert(flasher_ofls_write_at(s, 12U * ONENAND_BLOCK_SIZE + 4U * ONENAND_PAGE_SIZE,
                                 sparse_in, 2U * ONENAND_PAGE_SIZE, false) == 0);
    assert(st->last_cmd == OFLS4_CMD_NAND_WRITE_AT);
    {
        uint8_t at2[2 * ONENAND_PAGE_SIZE];
        assert(flasher_ofls_read_at(s, 12U * ONENAND_BLOCK_SIZE + 4U * ONENAND_PAGE_SIZE,
                                    at2, sizeof(at2), false) == 0);
        assert(memcmp(at2, sparse_in, sizeof(at2)) == 0);
    }
    /* MEM_WRITE into mock SDRAM window, then MEM_READ it back. */
    assert(flasher_ofls_mem_write(s, 0x60000000U, sparse_in, 64) == 0);
    {
        uint8_t back[64];
        assert(flasher_ofls_mem_read(s, 0x60000000U, back, sizeof(back)) == 0);
        assert(memcmp(back, sparse_in, sizeof(back)) == 0);
    }

    /* MEM_READ (mock SDRAM pre-filled with (addr+i)^0x5A) and GET_STATS. */
    for (uint32_t i = 0; i < sizeof(st->mem); i++) {
        st->mem[i] = (uint8_t)(((0x60000000U + i) ^ 0x5AU) & 0xFFU);
    }
    uint8_t mem_buf[32];
    assert(flasher_ofls_mem_read(s, 0x60000000U, mem_buf, sizeof(mem_buf)) == 0);
    for (uint32_t i = 0; i < sizeof(mem_buf); i++) {
        assert(mem_buf[i] == (uint8_t)(((0x60000000U + i) ^ 0x5AU) & 0xFFU));
    }
    ofls4_stats_t stats;
    assert(flasher_ofls_get_stats(s, &stats) == 0);
    assert(stats.session_id == s->ofls_session);

    /* Job-sliced erase: 20 blocks = 16 + 4 slices through the mock. */
    assert(flasher_ofls_erase(s, 20, 20) == 0);
    assert(st->last_cmd == OFLS4_CMD_JOB_CONTINUE);
    assert(st->job_done == 20U);

    /* NVRAM guard must block protected block 978 before hitting USB */
    uint32_t calls_before = st->write_calls;
    assert(flasher_ofls_write_pages(s, 978, 0, 4, partial_in) == -EPERM);
    assert(st->write_calls == calls_before);

    flasher_destroy(s);
    free(w_raw);
    free(r_raw);
    free(st);
    printf("[TEST] OFLS v4 batched/jobs/verify/sparse/mem/stats PASSED!\n");
}

int main(int argc, char **argv) {
    printf("=== Running OpenIFWD Unit Tests ===\n");
    test_nvram_safety();
    test_flasher_hexdump();
    test_builtin_psi_blobs();
    test_slb_multiblock_geometry();
    test_psi_flash_block0_geometry();
    test_bootrom_uart_telemetry();
    test_boot_flag_protection_and_geometry();
    test_ofls_batch_protocol();
    test_ofls4_agent();

    const char *sample = (argc >= 2) ? argv[1] : "flashtools/FlashTool_E2_OD/catfish3g.fls";

    /* Samsung Star 3 (GT-S5222) firmware images are not vendored. */
    char probe[1024];
    snprintf(probe, sizeof(probe), "%s/S5222XXMJ1_OXEMJ1/S5222XXMJ1_psi.fls", test_root());
    if (access(probe, R_OK) != 0) {
        printf("[SKIP] Firmware test images not found under '%s' (set OPENIFWD_TEST_ROOT to the repo root)\n",
               test_root());
        if (getenv("OPENIFWD_TEST_REQUIRE")) {
            fprintf(stderr, "[FAIL] OPENIFWD_TEST_REQUIRE is set but firmware images are missing\n");
            return 1;
        }
        printf("=== All hardware-independent tests passed (image-dependent tests skipped) ===\n");
        return 0;
    }

    test_fls_parsing(sample);
    test_fls_parsing(tpath("S5222XXMJ1_OXEMJ1/S5222XXMJ1_psi.fls"));
    test_firmware_structure();
    test_flash_sections();
    test_fls_payload_extraction();
    test_cds_csc_layout();
    test_bsy_code_layout();
    test_dffs_idf_application();

    printf("=== All Tests Passed Successfully! ===\n");
    return 0;
}
