/*
 * Direct host-side test of the *device* OFLS v4 agent
 * (dwdtoolsrc/open_psi/src/ofls4.c), compiled and linked into this test
 * runner with stub transports and an in-memory OneNAND model.
 *
 * Unlike test_ofls_batch_protocol() in test_fls.c (which exercises the
 * host flasher against a mock re-implementation of the agent), this links
 * the real agent code, so wire-protocol drift between host and device
 * cannot hide behind two implementations.
 *
 * Covered here: HELLO negotiation, FLASH_ID, PAGE_WRITE/PAGE_READ with
 * CRC trailers, seq-conflict and bad-CRC rejection, idempotent replay of
 * a destructive command (RESP_CACHED, no re-program), the NVRAM guard,
 * raw batch read/write, VERIFY_PAGES, sliced BLOCK_ERASE, MEM_READ,
 * OTP_READ and GET_STATS.
 *
 * Not covered, deliberately: RAM_WRITE/MEM_WRITE/RAM_EXEC/RESET copy to
 * or jump to absolute target addresses, which is meaningless (and unsafe)
 * in a host process.
 *
 * The agent touches two fixed MMIO/SDRAM addresses even for the commands
 * above (DWC2 SOF frame number in HELLO, the SDRAM staging buffer), so
 * the harness maps throw-away pages there with MAP_FIXED_NOREPLACE. If
 * the addresses are unavailable the test reports SKIP instead of failing.
 */

#define _GNU_SOURCE
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#include "agent.h"
#include "crc32.h"
#include "onenand.h"
#include "usb.h"

/* ------------------------------------------------------------------ */
/* In-memory OneNAND model + agent dependency stubs                    */
/* ------------------------------------------------------------------ */

static uint8_t *g_model_main;   /* 1024 blocks x 64 pages x 2048 */
static uint8_t *g_model_spare;  /* 1024 blocks x 64 pages x 64 */
static uint8_t *g_sdram_window; /* MEM_READ stub window at 0x60000000 */
static uint32_t g_model_writes;
static uint32_t g_model_erases;

uint16_t g_onenand_last_ctrl_stat;
uint16_t g_onenand_last_int_stat;
uint16_t g_onenand_last_wp_stat;

static int model_protected(uint32_t block) {
    return block >= 978U && block != 995U;
}

int agent_ensure_onenand(void) {
    return 0;
}

void agent_invalidate_onenand(void) {
}

void board_prepare_stage2_jump(void) {
}

int safe_read32(uint32_t addr, uint32_t *out) {
    if (addr >= 0x60000000U && addr < 0x60010000U) {
        memcpy(out, g_sdram_window + (addr - 0x60000000U), sizeof(*out));
        return 0;
    }
    *out = 0xFFFFFFFFU;
    return -1;
}

void install_abort_handler(uint32_t vector_base) {
    (void)vector_base;
}

void onenand_read_ids(uint16_t *mfr, uint16_t *dev) {
    *mfr = 0x00ECU;
    *dev = 0x0030U;
}

int onenand_erase_block(uint32_t block) {
    if (model_protected(block)) {
        return -(int)ERR_NVRAM_PROTECTED;
    }
    if (block >= ONENAND_TOTAL_BLOCKS) {
        return -1;
    }
    memset(g_model_main + (size_t)block * ONENAND_BLOCK_SIZE, 0xFF,
           ONENAND_BLOCK_SIZE);
    memset(g_model_spare + (size_t)block * ONENAND_PAGES_PER_BLOCK * ONENAND_SPARE_SIZE,
           0xFF, (size_t)ONENAND_PAGES_PER_BLOCK * ONENAND_SPARE_SIZE);
    g_model_erases++;
    return 0;
}

int onenand_read_page_raw(uint32_t block, uint32_t page, uint8_t *data, uint8_t *spare) {
    if (block >= ONENAND_TOTAL_BLOCKS || page >= ONENAND_PAGES_PER_BLOCK) {
        return -1;
    }
    size_t gp = (size_t)block * ONENAND_PAGES_PER_BLOCK + page;
    if (data) {
        memcpy(data, g_model_main + gp * ONENAND_PAGE_SIZE, ONENAND_PAGE_SIZE);
    }
    if (spare) {
        memcpy(spare, g_model_spare + gp * ONENAND_SPARE_SIZE, ONENAND_SPARE_SIZE);
    }
    return 0;
}

int onenand_write_page_raw(uint32_t block, uint32_t page, const uint8_t *data,
                           const uint8_t *spare) {
    if (model_protected(block)) {
        return -(int)ERR_NVRAM_PROTECTED;
    }
    if (block >= ONENAND_TOTAL_BLOCKS || page >= ONENAND_PAGES_PER_BLOCK) {
        return -1;
    }
    size_t gp = (size_t)block * ONENAND_PAGES_PER_BLOCK + page;
    if (data) {
        memcpy(g_model_main + gp * ONENAND_PAGE_SIZE, data, ONENAND_PAGE_SIZE);
    } else {
        memset(g_model_main + gp * ONENAND_PAGE_SIZE, 0xFF, ONENAND_PAGE_SIZE);
    }
    if (spare) {
        memcpy(g_model_spare + gp * ONENAND_SPARE_SIZE, spare, ONENAND_SPARE_SIZE);
    } else {
        memset(g_model_spare + gp * ONENAND_SPARE_SIZE, 0xFF, ONENAND_SPARE_SIZE);
    }
    g_model_writes++;
    return 0;
}

int onenand_read_page(uint32_t block, uint32_t page, uint8_t *data, uint32_t len) {
    if (!data || len == 0U || block >= ONENAND_TOTAL_BLOCKS ||
        page >= ONENAND_PAGES_PER_BLOCK) {
        return -1;
    }
    if (len > ONENAND_PAGE_SIZE) {
        len = ONENAND_PAGE_SIZE;
    }
    memcpy(data, g_model_main + ((size_t)block * ONENAND_PAGES_PER_BLOCK + page) *
                                     ONENAND_PAGE_SIZE,
           len);
    return 0;
}

int onenand_write_page(uint32_t block, uint32_t page, const uint8_t *data, uint32_t len) {
    if (model_protected(block)) {
        return -(int)ERR_NVRAM_PROTECTED;
    }
    if (!data || len == 0U || block >= ONENAND_TOTAL_BLOCKS ||
        page >= ONENAND_PAGES_PER_BLOCK) {
        return -1;
    }
    uint8_t buf[ONENAND_PAGE_SIZE];
    memset(buf, 0xFF, sizeof(buf));
    memcpy(buf, data, len > ONENAND_PAGE_SIZE ? ONENAND_PAGE_SIZE : len);
    return onenand_write_page_raw(block, page, buf, NULL);
}

int onenand_read_otp_page(uint32_t page, void *dst) {
    memset(dst, (int)(0xA5U ^ page), ONENAND_PAGE_SIZE);
    return 0;
}

int onenand_test_ecc(uint32_t test_block, uint8_t *spare_out) {
    (void)test_block;
    memset(spare_out, 0, ONENAND_SPARE_SIZE);
    return 0;
}

/* ------------------------------------------------------------------ */
/* USB stub: OUT queue (host -> agent), IN capture (agent -> host)     */
/* ------------------------------------------------------------------ */

static uint8_t *g_q_out;
static uint8_t *g_q_in;
static size_t g_q_out_len;
static size_t g_q_out_pos;
static size_t g_q_in_len;

int usb_recv(void *buf, uint32_t len) {
    if (g_q_out_pos + len > g_q_out_len) {
        return -1;
    }
    memcpy(buf, g_q_out + g_q_out_pos, len);
    g_q_out_pos += len;
    return 0;
}

int usb_send(const void *buf, uint32_t len) {
    memcpy(g_q_in + g_q_in_len, buf, len);
    g_q_in_len += len;
    return 0;
}

void usb_flush_rx(void) {
    g_q_out_pos = g_q_out_len;
}

/* ------------------------------------------------------------------ */
/* Test driver helpers                                                 */
/* ------------------------------------------------------------------ */

static uint32_t t_seq = 1;
static uint32_t t_session = 0;
static ofls4_resp_t t_resp;

static void queue_bytes(const uint8_t *p, uint32_t len) {
    memcpy(g_q_out + g_q_out_len, p, len);
    g_q_out_len += len;
}

static void queue_trailer(uint32_t crc) {
    uint8_t b[4] = {(uint8_t)crc, (uint8_t)(crc >> 8), (uint8_t)(crc >> 16),
                    (uint8_t)(crc >> 24)};
    queue_bytes(b, sizeof(b));
}

static void begin_req(ofls4_req_t *req, uint16_t cmd, uint32_t addr, uint32_t arg0,
                      uint32_t arg1) {
    memset(req, 0, sizeof(*req));
    req->magic = MAGIC_OFLS4_CMD;
    req->cmd = cmd;
    req->seq = t_seq++;
    req->session = t_session;
    req->addr = addr;
    req->arg0 = arg0;
    req->arg1 = arg1;
    g_q_out_len = OFLS4_HDR_SIZE; /* header slot, filled by finish_req() */
    g_q_out_pos = 0;
    g_q_in_len = 0;
}

/* The real agent receives the 32-byte header first (main_ram.c consumes it),
 * then the handler reads the payload: mirror that split here. */
static void finish_req(ofls4_req_t *req) {
    req->hdr_crc = crc32(req, OFLS4_HDR_SIZE - 4U);
    memcpy(g_q_out, req, OFLS4_HDR_SIZE);
    g_q_out_pos = OFLS4_HDR_SIZE;
    ofls4_handle(req);
    assert(g_q_in_len >= OFLS4_HDR_SIZE);
    memcpy(&t_resp, g_q_in, OFLS4_HDR_SIZE);
    assert(t_resp.magic == MAGIC_OFLS4_RESP);
    assert(t_resp.hdr_crc == crc32(&t_resp, OFLS4_HDR_SIZE - 4U));
    assert(t_resp.seq == req->seq);
}

/* Re-issue an already-built request verbatim (same seq/payload). */
static void replay_req(const ofls4_req_t *req, const uint8_t *payload, uint32_t payload_len) {
    g_q_out_len = 0;
    g_q_in_len = 0;
    memcpy(g_q_out, req, OFLS4_HDR_SIZE);
    g_q_out_len = OFLS4_HDR_SIZE;
    queue_bytes(payload, payload_len);
    g_q_out_pos = OFLS4_HDR_SIZE;
    ofls4_handle((ofls4_req_t *)req);
    memcpy(&t_resp, g_q_in, OFLS4_HDR_SIZE);
    assert(t_resp.magic == MAGIC_OFLS4_RESP);
    assert(t_resp.seq == req->seq);
}

static const uint8_t *resp_payload(void) {
    return g_q_in + OFLS4_HDR_SIZE;
}

static int map_window(uintptr_t addr, size_t len) {
    void *r = mmap((void *)addr, len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    return r != MAP_FAILED;
}

void test_ofls4_agent(void) {
    printf("[TEST] Testing real OFLS v4 agent (ofls4.c) on the host...\n");

    if (!map_window(0xE2200000U, 0x2000U) || !map_window(0x63F00000U, 0x44000U)) {
        printf("[SKIP] Fixed agent addresses unavailable for mmap in this process\n");
        return;
    }

    g_model_main = malloc((size_t)ONENAND_TOTAL_BLOCKS * ONENAND_BLOCK_SIZE);
    g_model_spare = malloc((size_t)ONENAND_TOTAL_BLOCKS * ONENAND_PAGES_PER_BLOCK *
                           ONENAND_SPARE_SIZE);
    g_sdram_window = malloc(0x10000U);
    g_q_out = malloc(4U * 1024U * 1024U);
    g_q_in = malloc(4U * 1024U * 1024U);
    assert(g_model_main && g_model_spare && g_sdram_window && g_q_out && g_q_in);
    memset(g_model_main, 0xFF, (size_t)ONENAND_TOTAL_BLOCKS * ONENAND_BLOCK_SIZE);
    memset(g_model_spare, 0xFF,
           (size_t)ONENAND_TOTAL_BLOCKS * ONENAND_PAGES_PER_BLOCK * ONENAND_SPARE_SIZE);
    for (uint32_t i = 0; i < 0x10000U; i++) {
        g_sdram_window[i] = (uint8_t)i;
    }

    ofls4_req_t req;

    /* HELLO: session negotiation + capability payload. */
    begin_req(&req, OFLS4_CMD_HELLO, 0, 0, 0);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK && t_resp.bytes_done == sizeof(ofls4_hello_info_t));
    ofls4_hello_info_t hello;
    memcpy(&hello, resp_payload(), sizeof(hello));
    assert(hello.version == AGENT_PROTOCOL_VERSION && hello.session_id != 0U &&
           hello.session_id == t_resp.session);
    assert((hello.features & OFLS4_CAP_BATCH) != 0U &&
           (hello.features & OFLS4_CAP_IDEMPOTENT) != 0U);
    t_session = hello.session_id;
    printf("[+] HELLO session 0x%08X features 0x%X\n", t_session, hello.features);

    /* FLASH_ID against the Samsung model. */
    begin_req(&req, OFLS4_CMD_FLASH_ID, 0, 0, 0);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK &&
           t_resp.bytes_done == ((0x00ECU << 16) | 0x0030U));

    /* PAGE_WRITE with a correct CRC trailer, then PAGE_READ it back. */
    static uint8_t page[ONENAND_PAGE_SIZE];
    for (uint32_t i = 0; i < sizeof(page); i++) {
        page[i] = (uint8_t)(i * 7U + 1U);
    }
    uint32_t page_crc = crc32(page, sizeof(page));
    begin_req(&req, OFLS4_CMD_PAGE_WRITE, 12, 3, 0);
    queue_bytes(page, sizeof(page));
    queue_trailer(page_crc);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK);
    assert(memcmp(g_model_main + ((size_t)12 * 64 + 3) * ONENAND_PAGE_SIZE, page,
                  sizeof(page)) == 0);
    uint32_t writes_after_write = g_model_writes;

    /* Idempotent replay: same seq + payload must come from the cache and
     * must NOT program the page a second time. */
    {
        uint8_t payload[ONENAND_PAGE_SIZE + 4];
        memcpy(payload, page, sizeof(page));
        uint32_t tr = page_crc;
        memcpy(payload + sizeof(page), &tr, 4);
        ofls4_req_t saved = req;
        replay_req(&saved, payload, sizeof(payload));
        assert(t_resp.status == OFLS4_OK && (t_resp.flags & OFLS4_RESP_CACHED) != 0U);
        assert(g_model_writes == writes_after_write);
    }
    printf("[+] PAGE_WRITE + idempotent replay (no re-program) ok\n");

    /* Same seq, different payload -> SEQ_CONFLICT, model untouched. */
    {
        static uint8_t other[ONENAND_PAGE_SIZE];
        memset(other, 0x5A, sizeof(other));
        uint8_t payload[ONENAND_PAGE_SIZE + 4];
        memcpy(payload, other, sizeof(other));
        uint32_t tr = crc32(other, sizeof(other));
        memcpy(payload + sizeof(other), &tr, 4);
        ofls4_req_t saved = req;
        replay_req(&saved, payload, sizeof(payload));
        assert(t_resp.status == OFLS4_ERR_SEQ_CONFLICT);
        assert(memcmp(g_model_main + ((size_t)12 * 64 + 3) * ONENAND_PAGE_SIZE, page,
                      sizeof(page)) == 0);
    }

    /* Bad trailer CRC -> ERR_CRC and nothing programmed. */
    begin_req(&req, OFLS4_CMD_PAGE_WRITE, 12, 4, 0);
    queue_bytes(page, sizeof(page));
    queue_trailer(page_crc ^ 0xFFFFFFFFU);
    finish_req(&req);
    assert(t_resp.status == OFLS4_ERR_CRC);
    assert(g_model_main[((size_t)12 * 64 + 4) * ONENAND_PAGE_SIZE] == 0xFF);

    /* NVRAM guard inside the agent: block 978 refused with 0xEE01. */
    begin_req(&req, OFLS4_CMD_PAGE_WRITE, 978, 0, 0);
    queue_bytes(page, sizeof(page));
    queue_trailer(page_crc);
    finish_req(&req);
    assert(t_resp.status == OFLS4_ERR_NVRAM);
    printf("[+] CRC rejection + seq conflict + NVRAM guard ok\n");

    /* PAGE_READ round-trip. */
    begin_req(&req, OFLS4_CMD_PAGE_READ, 12, 3, 0);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK && t_resp.bytes_done == ONENAND_PAGE_SIZE);
    assert(memcmp(resp_payload(), page, sizeof(page)) == 0);

    /* Raw batch write + read (2 pages, 2112 B stride + status trailer). */
    static uint8_t raw[2 * ONENAND_RAW_PAGE_SIZE];
    for (uint32_t i = 0; i < sizeof(raw); i++) {
        raw[i] = (uint8_t)(i >> 3);
    }
    begin_req(&req, OFLS4_CMD_PAGES_WRITE_RAW, 13, 5, 2);
    queue_bytes(raw, sizeof(raw));
    queue_trailer(crc32(raw, sizeof(raw)));
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK);

    begin_req(&req, OFLS4_CMD_PAGES_READ_RAW, 13, 5, 2);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK && t_resp.bytes_done == sizeof(raw));
    assert(memcmp(resp_payload(), raw, sizeof(raw)) == 0);
    assert(resp_payload()[sizeof(raw)] == 0U); /* per-page status trailer */
    printf("[+] PAGE_READ + raw batch ok\n");

    /* VERIFY_PAGES: clean list, then one wrong CRC. */
    uint32_t expected[1] = {page_crc};
    begin_req(&req, OFLS4_CMD_VERIFY_PAGES, 12, 3, 1);
    queue_bytes((const uint8_t *)expected, sizeof(expected));
    queue_trailer(crc32(expected, sizeof(expected)));
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK && t_resp.bytes_done == 0U);

    expected[0] ^= 0xDEADBEEFU;
    begin_req(&req, OFLS4_CMD_VERIFY_PAGES, 12, 3, 1);
    queue_bytes((const uint8_t *)expected, sizeof(expected));
    queue_trailer(crc32(expected, sizeof(expected)));
    finish_req(&req);
    assert(t_resp.status == OFLS4_ERR_MISMATCH && t_resp.bytes_done == 1U);
    printf("[+] VERIFY_PAGES ok\n");

    /* Sliced BLOCK_ERASE: 20 blocks = 16 (MORE) + 4 (DONE), diag follows. */
    begin_req(&req, OFLS4_CMD_BLOCK_ERASE, 20, 0, 20);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK && t_resp.bytes_done == 16U &&
           t_resp.progress == 36U && (t_resp.flags & OFLS4_RESP_MORE) != 0U);
    assert(g_q_in_len >= OFLS4_HDR_SIZE + 8U); /* erase diagnostic payload */
    begin_req(&req, OFLS4_CMD_BLOCK_ERASE, 36, 0, 4);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK && t_resp.bytes_done == 4U &&
           (t_resp.flags & OFLS4_RESP_DONE) != 0U);
    printf("[+] BLOCK_ERASE slices ok (%u model erases)\n", g_model_erases);

    /* MEM_READ through the stub SDRAM window. */
    begin_req(&req, OFLS4_CMD_MEM_READ, 0x60000000U, 0, 32);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK && t_resp.bytes_done == 32U);
    assert(memcmp(resp_payload(), g_sdram_window, 32) == 0);

    /* OTP_READ: model fills a recognisable pattern. */
    begin_req(&req, OFLS4_CMD_OTP_READ, 0, 0, 1);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK && t_resp.bytes_done == ONENAND_PAGE_SIZE);
    assert(resp_payload()[0] == 0xA5 && resp_payload()[ONENAND_PAGE_SIZE - 1] == 0xA5);

    /* GET_STATS reflects the work above and the same session. */
    begin_req(&req, OFLS4_CMD_GET_STATS, 0, 0, 0);
    finish_req(&req);
    assert(t_resp.status == OFLS4_OK && t_resp.bytes_done == sizeof(ofls4_stats_t));
    ofls4_stats_t stats;
    memcpy(&stats, resp_payload(), sizeof(stats));
    assert(stats.session_id == t_session && stats.pages_written >= 3U &&
           stats.erase_blocks >= 20U);
    printf("[+] MEM_READ + OTP_READ + GET_STATS ok\n");

    printf("[TEST] Real OFLS v4 agent (ofls4.c host test) PASSED!\n");
}
