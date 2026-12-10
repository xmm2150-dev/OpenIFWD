#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "flasher.h"
#include "dffs.h"
#include "open_psi_embedded.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <errno.h>
#include <strings.h>
#include <dirent.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/types.h>

#define CHUNK_WRITE_SIZE 2048

/* Forward declarations for the unified Stage-1 bootstrap helper. */
static int ofls_read_exact(transport_t *t, void *buf, size_t len, int timeout_ms);
static int flasher_start_stage1(flasher_session_t *s);
static int ofls4_hello_attempt(flasher_session_t *s, int timeout_ms, ofls4_hello_info_t *out_info);

flasher_session_t *flasher_create(transport_t *transport, const flasher_config_t *cfg) {
    if (!transport || !cfg) return NULL;

    flasher_session_t *s = (flasher_session_t *)calloc(1, sizeof(flasher_session_t));
    if (!s) return NULL;

    s->transport = transport;
    s->config = *cfg;
    return s;
}

static flasher_session_t *g_active_ofls_session = NULL;

void flasher_destroy(flasher_session_t *session) {
    if (g_active_ofls_session == session) {
        g_active_ofls_session = NULL;
    }
    free(session);
}

int bootrom_uart_parse_telemetry(const uint8_t *frame, size_t len, bootrom_uart_telemetry_t *out_telem) {
    if (!frame || len < BOOTROM_UART_FRAME_LEN) return -1;
    if (frame[0] != BOOTROM_UART_START_TAG) return -2;
    if (frame[1] != BOOTROM_UART_PAYLOAD_LEN) return -3;
    if (frame[11] != BOOTROM_UART_STOP_TAG) return -4;

    if (out_telem) {
        memset(out_telem, 0, sizeof(*out_telem));
        out_telem->scu_cfg   = frame[2];
        out_telem->chip_id   = frame[3];
        out_telem->chip_step = (frame[3] >> 4) & 0x0F;
        out_telem->chip_rev  = frame[3] & 0x0F;
        out_telem->boot_mode = frame[4];
        out_telem->pll_stat  = frame[5];
        out_telem->clk_div   = frame[6];
        out_telem->scu_reset = frame[7];
        out_telem->pwr_stat  = frame[8];
        out_telem->sys_stat  = frame[9];
        out_telem->sec_stat  = frame[10];
    }
    return 0;
}

static int usb_drain_bulk_in(flasher_session_t *s, int timeout_ms) {
    if (!s || !s->transport) return 0;
    uint8_t dummy[1024];
    int total_drained = 0;
    while (1) {
        int r = transport_read(s->transport, dummy, sizeof(dummy), timeout_ms);
        if (r <= 0) break;
        total_drained += r;
    }
    return total_drained;
}

int flasher_sync(flasher_session_t *s, int timeout_sec) {
    if (!s) return -1;

    printf("[*] Probing Boot ROM synchronization (USB Bulk Ping-Pong ATAT sync)...\n");
    printf("[*] Please connect phone (hold Volume Down or plug cable without battery, then insert battery).\n");

    time_t start = time(NULL);
    const uint8_t sync_seq[] = "ATAT";
    uint8_t ident_stream[128];
    int ident_len = 0;
    bool synced = false;

    while (time(NULL) - start < timeout_sec) {
        /* Send strictly ONE ATAT probe (4 bytes) per attempt */
        transport_write(s->transport, sync_seq, 4);

        /* Give Boot ROM time to respond and check Bulk IN */
        uint8_t rx_buf[64];
        int n = transport_read(s->transport, rx_buf, sizeof(rx_buf), 50);
        if (n > 0) {
            printf("[*] Target response: %d byte(s): ", n);
            for (int i = 0; i < n; i++) {
                printf("0x%02X ", rx_buf[i]);
            }
            printf("\n");

            /* Store received data */
            if (ident_len + n < (int)sizeof(ident_stream)) {
                memcpy(ident_stream + ident_len, rx_buf, (size_t)n);
                ident_len += n;
            }

            /* Look for synchronization tokens */
            for (int i = 0; i < n; i++) {
                uint8_t b = rx_buf[i];
                if (b == BOOTROM_UART_START_TAG) {
                    /* Received Boot ROM start token 0xF0! Assemble full 12-byte telemetry frame */
                    printf("[+] Received Boot ROM sync token 0xF0! Halting sync probe.\n");
                    uint8_t frame[BOOTROM_UART_FRAME_LEN];
                    memset(frame, 0, sizeof(frame));
                    frame[0] = BOOTROM_UART_START_TAG;
                    size_t recvd = 1;

                    /* Copy any subsequent bytes already received in rx_buf */
                    int remaining = n - (i + 1);
                    if (remaining > 0) {
                        size_t to_copy = (remaining > (int)(BOOTROM_UART_FRAME_LEN - recvd))
                                         ? (BOOTROM_UART_FRAME_LEN - recvd) : (size_t)remaining;
                        memcpy(frame + recvd, rx_buf + i + 1, to_copy);
                        recvd += to_copy;
                    }

                    /* 1. Read length byte if not yet present (expected: 0x0A) */
                    if (recvd < 2) {
                        int r = transport_read(s->transport, frame + recvd, 1, 100);
                        if (r > 0) recvd += (size_t)r;
                    }

                    /* 2. Read remaining payload (frame[1] bytes, total 2 + frame[1]) */
                    size_t target_len = BOOTROM_UART_FRAME_LEN;
                    if (recvd >= 2) {
                        target_len = 2 + frame[1];
                        if (target_len > sizeof(frame)) target_len = sizeof(frame);
                    }

                    time_t f_start = time(NULL);
                    while (recvd < target_len && (time(NULL) - f_start) < 2) {
                        int r = transport_read(s->transport, frame + recvd, target_len - recvd, 50);
                        if (r > 0) {
                            recvd += (size_t)r;
                        }
                    }

                    /* 3. Parse and display chip telemetry */
                    bootrom_uart_telemetry_t telem;
                    if (bootrom_uart_parse_telemetry(frame, recvd, &telem) == 0) {
                        printf("\n[+] Boot ROM Synchronization successful! Handshake confirmed.\n");
                        printf("[*] Target Chip Telemetry (12-byte identification frame):\n");
                        printf("    Raw Frame:    ");
                        for (size_t k = 0; k < recvd; k++) {
                            printf("0x%02X ", frame[k]);
                        }
                        printf("\n");
                        printf("    Chip ID/Rev:  0x%02X (Step: %u, Rev: %u)\n", telem.chip_id, telem.chip_step, telem.chip_rev);
                        printf("    SCU Config:   0x%02X\n", telem.scu_cfg);
                        printf("    Boot Mode:    0x%02X\n", telem.boot_mode);
                        printf("    PLL / Clock:  0x%02X / 0x%02X\n", telem.pll_stat, telem.clk_div);
                        printf("    Reset Reason: 0x%02X\n", telem.scu_reset);
                        printf("    Power/Status: 0x%02X 0x%02X 0x%02X\n", telem.pwr_stat, telem.sys_stat, telem.sec_stat);
                        s->chip_id = telem.chip_id;
                    } else {
                        printf("[!] Notice: Malformed sync frame candidate (got %zu/%u bytes, hdr=0x%02X, len=0x%02X, tail=0x%02X)\n",
                               recvd, (unsigned int)target_len, frame[0],
                               (recvd > 1 ? frame[1] : 0), (recvd > 0 ? frame[recvd - 1] : 0));
                    }

                    synced = true;
                    break;
                } else if (b == 0x01 || b == 0x02 || b == 0x0A || b == 0x17) {
                    printf("[+] Received Boot ROM sync token 0x%02X! Halting sync probe.\n", b);
                    synced = true;
                    break;
                }
            }
            if (synced) break;
        }

        /* Brief delay between Ping-Pong probes */
        usleep(30000);
    }

    if (!synced) {
        fprintf(stderr, "[-] Synchronization timed out (%d seconds). Check connections.\n", timeout_sec);
        return -1;
    }

    /* Thoroughly drain EP 0x83 (Bulk IN) of any residual bytes */
    int drained = usb_drain_bulk_in(s, 50);
    if (drained > 0) {
        printf("[*] Drained %d residual byte(s) from Bulk IN endpoint\n", drained);
    }

    /* Clean leftover FIFO before PSI upload */
    usleep(20000);
    transport_flush(s->transport);
    printf("[+] Device synchronized successfully!\n");
    return 0;
}

/* Re-open the USB device after the agent fell back to a cold re-init (the
 * device re-enumerates and the old libusb handle becomes invalid). The same
 * transport object is reused so the caller's pointer stays valid. */
static int flasher_reopen_usb(flasher_session_t *s) {
    if (!s || !s->transport) return -1;
    transport_close(s->transport);
    if (transport_open(s->transport, NULL, 0) != 0) {
        fprintf(stderr, "[-] Failed to re-open USB after re-enumeration\n");
        return -1;
    }
    return 0;
}

/* The readiness beacon is a bare 16-byte RESP/status/version/PONG frame
 * (bootstrap only, before any OFLS v4 session exists). */
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t status;
    uint32_t version;
    uint32_t pong;
} psi_beacon_t;

static int flasher_wait_beacon(flasher_session_t *s, uint32_t *version_out, int timeout_ms) {
    psi_beacon_t beacon;
    int bn = ofls_read_exact(s->transport, &beacon, sizeof(beacon), timeout_ms);
    if (bn == (int)sizeof(beacon) && beacon.magic == MAGIC_OFLS_RESP_BEACON &&
        beacon.pong == MAGIC_OFLS_PONG && beacon.status == 0U) {
        if (version_out) *version_out = beacon.version;
        return 0;
    }
    return -1;
}

/* Last-resort probe: the one-shot beacon may have been lost (e.g. drained by
 * the USB re-open), but the agent itself is already serving OFLS v4. */
static int flasher_probe_agent(flasher_session_t *s) {
    for (int attempt = 0; attempt < 20; attempt++) {
        if (ofls4_hello_attempt(s, 500, NULL) == 0) {
            return 0;
        }
        usleep(100000);
    }
    return -1;
}

/* ---------------------------------------------------------------------------
 * Unified Stage-1 bootstrap (open-source Open PSI only)
 *
 * open_psi_ram.bin is uploaded to SYSRAM 0x00080000 through the Boot ROM
 * command 0x30 (USB bulk) and immediately runs as a single-stage agent that
 * speaks OFLS v2 (erase / program / read) and the RDMP dump commands, so no
 * separate SDRAM Stage-2 agent is loaded any more.
 *
 * open_psi_packed.bin (Block 0 BSR image) is used for autonomous OneNAND boot
 * and for (re)flashing Block 0 from the host.
 *
 * The legacy vendor-PSI path (*_psi.fls / psi_ram.bin + the open_flasher /
 * ram_dumper SDRAM agents) has been removed intentionally.
 * ------------------------------------------------------------------------- */
static int flasher_start_stage1(flasher_session_t *s) {
    if (!s || !s->transport) return -1;
    if (g_active_ofls_session == s && s->ofls_hello_done) return 0;

    /* A fresh bootstrap always negotiates a new OFLS v4 session. */
    s->ofls_session = 0U;
    s->ofls_hello_done = false;

    /* 1. Quick probe: is the built-in Open PSI already running? */
    if (ofls4_hello_attempt(s, 200, NULL) == 0) {
        printf("[+] Open PSI is already active and responding on EP 0x83 (OFLS v%u)\n",
               s->ofls_proto_version);
        g_active_ofls_session = s;
        return 0;
    }

    /* 2. Synchronize with the Boot ROM (AT/AT over USB bulk) */
    if (flasher_sync(s, 40) != 0) return -1;
    usleep(20000);
    transport_flush(s->transport);
    printf("[+] Device synchronized with Boot ROM!\n");

    /* 3. Upload the built-in open-source Stage-1 (Boot ROM command 0x30) */
    size_t psi_size = open_psi_ram_size;
    uint8_t psi_chk = open_psi_ram_checksum;
    printf("[*] Uploading built-in Open PSI RAM (%zu bytes, XOR-8 0x%02X)...\n", psi_size, psi_chk);

    uint8_t boot_hdr[3];
    boot_hdr[0] = 0x30;
    boot_hdr[1] = (uint8_t)(psi_size & 0xFF);
    boot_hdr[2] = (uint8_t)((psi_size >> 8) & 0xFF);
    if (transport_write(s->transport, boot_hdr, sizeof(boot_hdr)) != (int)sizeof(boot_hdr)) {
        fprintf(stderr, "[-] Failed to write Boot ROM 0x30 header\n");
        return -1;
    }
    if (transport_write(s->transport, open_psi_ram_binary, psi_size) != (int)psi_size) {
        fprintf(stderr, "[-] Failed to stream Open PSI RAM\n");
        return -1;
    }
    if (transport_write(s->transport, &psi_chk, 1) != 1) {
        fprintf(stderr, "[-] Failed to send PSI checksum\n");
        return -1;
    }

    uint8_t ack_buf[4] = {0};
    int r = transport_read(s->transport, ack_buf, 1, 2000);
    if (r <= 0) r = transport_read(s->transport, ack_buf, 1, 2000);
    if (!(r > 0 && ack_buf[0] == 0x01)) {
        fprintf(stderr, "[-] Unexpected Boot ROM ACK (%d bytes, 0x%02X)\n", r, ack_buf[0]);
        return -1;
    }
    printf("[+] Open PSI RAM acknowledged by Boot ROM (0x01)\n");

    /* Best-effort second ACK (execution handover), matches the Boot ROM trace. */
    uint8_t ack2[4] = {0};
    int r2 = transport_read(s->transport, ack2, 1, 1000);
    if (r2 > 0 && ack2[0] == 0x01) {
        printf("[+] PSI execution handover confirmed by Boot ROM (0x01)\n");
    }
    usleep(50000);

    /* 4. Wait for the open_psi_ram readiness beacon, then negotiate the
     * OFLS v4 session with HELLO (features, limits, session id). */
    printf("[*] Waiting for Open PSI readiness beacon on EP 0x83...\n");
    uint32_t beacon_version = 0U;
    int beacon_ok = (flasher_wait_beacon(s, &beacon_version, 5000) == 0);
    if (!beacon_ok) {
        fprintf(stderr, "[!] No beacon on the current USB session; the agent may have done a cold re-init.\n");
        if (flasher_reopen_usb(s) != 0) {
            return -1;
        }
        printf("[*] USB re-opened; waiting for the beacon again...\n");
        beacon_ok = (flasher_wait_beacon(s, &beacon_version, 8000) == 0);
    }
    if (beacon_ok && beacon_version == OFLS4_VERSION &&
        flasher_ofls_hello(s, NULL) == 0) {
        printf("[+] Open PSI is ready! (OFLS v%u, features 0x%08X)\n",
               s->ofls_proto_version, s->ofls_features);
        g_active_ofls_session = s;
        return 0;
    }
    printf("[*] Beacon/HELLO handshake incomplete; probing the agent directly...\n");
    if (flasher_probe_agent(s) != 0) {
        fprintf(stderr, "[-] Open PSI agent did not respond (beacon version %u)\n", beacon_version);
        return -1;
    }
    printf("[+] Open PSI agent responding after probe (OFLS v%u)\n", s->ofls_proto_version);
    g_active_ofls_session = s;
    return 0;
}

int flasher_dump_memory(flasher_session_t *s, uint32_t addr, uint32_t len, const char *out_path, uint32_t chunk_size) {
    if (!s || !out_path || len == 0) return -1;

    if (chunk_size == 0 || chunk_size > 2048) {
        chunk_size = 2048;
    }

    FILE *fout = fopen(out_path, "wb");
    if (!fout) {
        fprintf(stderr, "[-] Failed to open output file: %s (%s)\n", out_path, strerror(errno));
        return -1;
    }

    printf("\n================================================================================\n");
    printf("[*] Starting Hardware Memory Extraction via Standalone RAM Dumper\n");
    printf("[*] Target Range: 0x%08X - 0x%08X (%u KB / %u bytes)\n",
           addr, addr + len, (len + 1023) / 1024, len);
    printf("[*] Chunk Size:   %u bytes\n", chunk_size);
    printf("[*] Output File:  %s\n", out_path);
    printf("================================================================================\n");

    /* Start RAM Dumper if not already running */
    if (flasher_ensure_open_psi(s) != 0) {
        fclose(fout);
        return -1;
    }

    uint32_t offset = 0;
    uint8_t rx_buf[2048];

    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    while (offset < len) {
        uint32_t req_len = len - offset;
        if (req_len > chunk_size) req_len = chunk_size;

        if (flasher_ofls_mem_read(s, addr + offset, rx_buf, req_len) != 0) {
            fprintf(stderr, "\n[-] OFLS v4 MEM_READ failed at 0x%08X\n", addr + offset);
            fclose(fout);
            return -1;
        }

        if (fwrite(rx_buf, 1, req_len, fout) != req_len) {
            fprintf(stderr, "\n[-] Failed to write chunk to output file\n");
            fclose(fout);
            return -1;
        }

        offset += req_len;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
        double speed_kb = (elapsed > 0.05) ? ((offset / 1024.0) / elapsed) : 0.0;
        int pct = (int)((offset * 100ULL) / len);
        printf("\r[*] Memory Dump Progress: %3d%% (0x%08X / 0x%08X, %u KB, %.1f KB/s)   ",
               pct, addr + offset, addr + len, offset / 1024, speed_kb);
        fflush(stdout);
    }

    fclose(fout);

    struct timespec end_time;
    clock_gettime(CLOCK_MONOTONIC, &end_time);
    double total_time = (end_time.tv_sec - start_time.tv_sec) + (end_time.tv_nsec - start_time.tv_nsec) / 1e9;
    double avg_speed = (total_time > 0.05) ? ((len / 1024.0) / total_time) : 0.0;
    printf("\n[+] Successfully dumped %u bytes from 0x%08X to %s (%.2f s, %.1f KB/s)!\n\n",
           len, addr, out_path, total_time, avg_speed);

    /* If dumping Boot ROM or High Vectors (0x00000000 or 0xFFFF0000), validate Reset Vector */
    if ((addr == 0x00000000 || addr == 0xFFFF0000) && len >= 4) {
        FILE *vf = fopen(out_path, "rb");
        if (vf) {
            uint32_t reset_vec = 0;
            if (fread(&reset_vec, 1, 4, vf) == 4) {
                printf("[*] Reset Vector at 0x%08X: 0x%08X\n", addr, reset_vec);
                if ((reset_vec & 0xFF000000) == 0xEA000000) {
                    uint32_t target_branch = (reset_vec & 0x00FFFFFF);
                    uint32_t abs_target = (target_branch << 2) + 8 + addr;
                    printf("[+] Valid ARM Branch instruction detected (branches to 0x%08X)!\n", abs_target);
                } else if ((reset_vec & 0xFFFF0000) == 0xE59F0000) {
                    printf("[+] Valid ARM LDR PC instruction detected at 0x%08X!\n", addr);
                }
            }
            fclose(vf);
        }
    }

    return 0;
}

int flasher_scan_memory(flasher_session_t *s, const flasher_scan_entry_t *entries,
                        size_t count, const char *out_dir) {
    if (!s || !entries || count == 0 || !out_dir) return -1;

    if (mkdir(out_dir, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "[-] Failed to create output directory %s (%s)\n",
                out_dir, strerror(errno));
        return -1;
    }

    printf("\n================================================================================\n");
    printf("[*] Multi-address MMIO/memory scan (one RAM Dumper session)\n");
    printf("[*] Entries:     %zu\n", count);
    printf("[*] Output dir:  %s\n", out_dir);
    printf("================================================================================\n");

    /* Start the agent once; all READ commands below share this session. */
    if (flasher_ensure_open_psi(s) != 0) {
        return -1;
    }

    uint8_t rx_buf[2048];

    for (size_t e = 0; e < count; e++) {
        uint32_t addr = entries[e].addr;
        uint32_t len  = entries[e].len;
        if (len == 0) continue;

        char path[1024];
        snprintf(path, sizeof(path), "%s/scan_%03zu_0x%08X_0x%X.bin",
                 out_dir, e, addr, len);

        FILE *f = fopen(path, "wb");
        if (!f) {
            fprintf(stderr, "[-] Failed to open %s (%s)\n", path, strerror(errno));
            return -1;
        }

        printf("[*] [%zu/%zu] 0x%08X..0x%08X (%u bytes) -> %s\n",
               e + 1, count, addr, addr + len, len, path);

        uint32_t offset = 0;
        uint32_t ff_words = 0;

        while (offset < len) {
            uint32_t req = len - offset;
            if (req > 2048) req = 2048;

            if (flasher_ofls_mem_read(s, addr + offset, rx_buf, req) != 0) {
                fprintf(stderr, "\n[-] OFLS v4 MEM_READ failed at 0x%08X\n", addr + offset);
                fclose(f);
                return -1;
            }

            for (uint32_t i = 0; i + 4 <= req; i += 4) {
                uint32_t v;
                memcpy(&v, rx_buf + i, 4);
                if (v == 0xFFFFFFFFu) ff_words++;
            }

            if (fwrite(rx_buf, 1, req, f) != req) {
                fprintf(stderr, "\n[-] Failed to write %s\n", path);
                fclose(f);
                return -1;
            }

            offset += req;
        }

        fclose(f);
        printf("    [+] %u bytes, %u word(s) = 0xFFFFFFFF\n", len, ff_words);
    }

    printf("\n[+] Scan complete: %zu entries written to %s\n\n", count, out_dir);
    return 0;
}

int flasher_scan_pages(flasher_session_t *s, uint32_t start, uint32_t end,
                       uint32_t page_size, const char *csv_path) {
    if (!s || !csv_path || start >= end) return -1;
    if (page_size < 4) page_size = 4;
    if (page_size > 2048) page_size = 2048;

    FILE *f = fopen(csv_path, "w");
    if (!f) {
        fprintf(stderr, "[-] Failed to open %s (%s)\n", csv_path, strerror(errno));
        return -1;
    }
    fprintf(f, "page,word0,word1,word2,word3\n");

    printf("\n================================================================================\n");
    printf("[*] Page-presence scan via one RAM Dumper session\n");
    printf("[*] Range:      0x%08X..0x%08X\n", start, end);
    printf("[*] Page size: 0x%X\n", page_size);
    printf("[*] CSV:        %s\n", csv_path);
    printf("================================================================================\n");

    if (flasher_ensure_open_psi(s) != 0) {
        fclose(f);
        return -1;
    }

    uint8_t rx[16];
    uint32_t mapped = 0;
    uint32_t pages = 0;
    uint64_t total = ((uint64_t)end - start + page_size - 1) / page_size;

    for (uint64_t a = start; a < end; a += page_size) {
        uint32_t addr = (uint32_t)a;
        uint32_t req = (page_size < 16) ? page_size : 16;
        req &= ~3u;
        if (req == 0) req = 4;

        if (flasher_ofls_mem_read(s, addr, rx, req) != 0) {
            fprintf(stderr, "\n[-] OFLS v4 MEM_READ failed at 0x%08X\n", addr);
            fclose(f);
            return -1;
        }

        uint32_t w[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
        for (uint32_t i = 0; i + 4 <= req && i < 16; i += 4) {
            memcpy(&w[i / 4], rx + i, 4);
        }
        bool all_ff = true;
        for (int i = 0; i < 4; i++) {
            if (w[i] != 0xFFFFFFFFu) all_ff = false;
        }

        if (!all_ff) {
            fprintf(f, "0x%08X,0x%08X,0x%08X,0x%08X,0x%08X\n",
                    addr, w[0], w[1], w[2], w[3]);
            mapped++;
        }

        pages++;
        if ((pages & 0x1FF) == 0) {
            printf("\r[*] pages %llu/%llu, mapped %u   ",
                   (unsigned long long)pages, (unsigned long long)total, mapped);
            fflush(stdout);
        }
    }

    fclose(f);
    printf("\n[+] Page scan complete: %llu pages, %u look mapped; CSV: %s\n\n",
           (unsigned long long)pages, mapped, csv_path);
    return 0;
}

int flasher_dump_nand(flasher_session_t *s, uint32_t start_block, uint32_t block_count, const char *out_path) {
    if (!s || !out_path || block_count == 0) return -1;
    if (start_block + block_count > 1024) {
        fprintf(stderr, "[-] Error: block range %u..%u exceeds 1024 total blocks\n",
                start_block, start_block + block_count - 1);
        return -1;
    }

    FILE *fout = fopen(out_path, "wb");
    if (!fout) {
        fprintf(stderr, "[-] Failed to open output file: %s (%s)\n", out_path, strerror(errno));
        return -1;
    }

    uint32_t total_pages = block_count * 64;
    uint32_t total_bytes = total_pages * 2048;

    printf("\n================================================================================\n");
    printf("[*] Starting OneNAND Physical Flash Extraction via Standalone RAM Dumper\n");
    printf("[*] Block Range:  %u - %u (%u blocks, %u pages, %u KB / %u MB)\n",
           start_block, start_block + block_count - 1, block_count, total_pages,
           total_bytes / 1024, total_bytes / (1024 * 1024));
    printf("[*] Output File:  %s\n", out_path);
    printf("================================================================================\n");

    /* Start RAM Dumper if not already running */
    if (flasher_ensure_open_psi(s) != 0) {
        fclose(fout);
        return -1;
    }

    uint8_t *block_buf = (uint8_t *)malloc(ONENAND_BLOCK_SIZE);
    if (!block_buf) {
        fprintf(stderr, "[-] Out of memory allocating dump block buffer\n");
        fclose(fout);
        return -1;
    }
    uint32_t pages_done = 0;

    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    for (uint32_t b = 0; b < block_count; b++) {
        uint32_t block = start_block + b;
        uint32_t offset = block * ONENAND_BLOCK_SIZE;

        if (flasher_ofls_read_at(s, offset, block_buf, ONENAND_BLOCK_SIZE, false) != 0) {
            fprintf(stderr, "\n[-] OFLS v4 NAND_READ_AT failed (block %u)\n", block);
            free(block_buf);
            fclose(fout);
            return -1;
        }
        if (fwrite(block_buf, 1, ONENAND_BLOCK_SIZE, fout) != ONENAND_BLOCK_SIZE) {
            fprintf(stderr, "\n[-] Failed to write block %u\n", block);
            free(block_buf);
            fclose(fout);
            return -1;
        }
        pages_done += 64;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
        double speed_kb = (elapsed > 0.05) ? (((pages_done * 2048.0) / 1024.0) / elapsed) : 0.0;
        int pct = (int)((pages_done * 100ULL) / total_pages);
        printf("\r[*] NAND Dump Progress: %3d%% (Block %4u/%4u, %u KB, %.1f KB/s)   ",
               pct, block, start_block + block_count - 1, (pages_done * 2048) / 1024, speed_kb);
        fflush(stdout);
    }
    free(block_buf);
    fclose(fout);

    struct timespec end_time;
    clock_gettime(CLOCK_MONOTONIC, &end_time);
    double total_time = (end_time.tv_sec - start_time.tv_sec) + (end_time.tv_nsec - start_time.tv_nsec) / 1e9;
    double avg_speed = (total_time > 0.05) ? ((total_bytes / 1024.0) / total_time) : 0.0;
    printf("\n[+] Successfully dumped %u bytes (%u blocks) to %s (%.2f s, %.1f KB/s)!\n\n",
           total_bytes, block_count, out_path, total_time, avg_speed);

    return 0;
}

int flasher_dump_otp(flasher_session_t *s, uint32_t page_start, uint32_t page_count, const char *out_path) {
    if (!s || !out_path || page_count == 0) return -1;
    if (page_start + page_count > ONENAND_OTP_PAGES) {
        fprintf(stderr, "[-] Error: OTP page range %u..%u exceeds %u pages\n",
                page_start, page_start + page_count - 1, ONENAND_OTP_PAGES);
        return -1;
    }

    FILE *fout = fopen(out_path, "wb");
    if (!fout) {
        fprintf(stderr, "[-] Failed to open output file: %s (%s)\n", out_path, strerror(errno));
        return -1;
    }

    printf("\n================================================================================\n");
    printf("[*] Reading OneNAND OTP area via Standalone RAM Dumper\n");
    printf("[*] The OTP area is one block-sized region outside the 1024 user blocks;\n");
    printf("[*] it is read-only here and never appears in a normal block dump.\n");
    printf("[*] Pages:  %u - %u (%u pages, %u bytes)\n",
           page_start, page_start + page_count - 1, page_count, page_count * 2048);
    printf("[*] Output: %s\n", out_path);
    printf("================================================================================\n");

    if (flasher_ensure_open_psi(s) != 0) {
        fclose(fout);
        return -1;
    }

    uint8_t page_buf[2048];
    uint32_t all_ff_pages = 0;

    for (uint32_t p = 0; p < page_count; p++) {
        uint32_t page = page_start + p;

        if (flasher_ofls_otp_read(s, page, page_buf) != 0) {
            fprintf(stderr, "\n[-] OFLS v4 OTP_READ failed (page %u)\n", page);
            fclose(fout);
            return -1;
        }

        bool blank = true;
        for (size_t i = 0; i < sizeof(page_buf); i++) {
            if (page_buf[i] != 0xFF) { blank = false; break; }
        }
        if (blank) all_ff_pages++;

        if (fwrite(page_buf, 1, 2048, fout) != 2048) {
            fprintf(stderr, "\n[-] Failed to write page to output file\n");
            fclose(fout);
            return -1;
        }

        printf("\r[*] OTP Progress: %3u%% (Page %2u/%2u, %u/%u blank)   ",
               (unsigned)(((p + 1) * 100U) / page_count), page,
               page_start + page_count - 1, all_ff_pages, page_count);
        fflush(stdout);
    }

    fclose(fout);
    printf("\n[+] OTP read complete: %u pages -> %s\n", page_count, out_path);
    if (all_ff_pages == page_count) {
        printf("[!] Every page came back 0xFF. Either the OTP area is blank or the\n");
        printf("[!] OTP Access sequence did not take effect on this device.\n");
    }
    printf("\n");
    return 0;
}

int flasher_dump_nand_raw(flasher_session_t *s, uint32_t start_block, uint32_t block_count,
                          const char *out_path, const char *errlog_path) {
    if (!s || !out_path || block_count == 0) return -1;
    if (start_block + block_count > ONENAND_TOTAL_BLOCKS) {
        fprintf(stderr, "[-] Error: block range %u..%u exceeds %u total blocks\n",
                start_block, start_block + block_count - 1, ONENAND_TOTAL_BLOCKS);
        return -1;
    }

    FILE *fout = fopen(out_path, "wb");
    if (!fout) {
        fprintf(stderr, "[-] Failed to open output file: %s (%s)\n", out_path, strerror(errno));
        return -1;
    }

    char default_errlog[1024];
    if (!errlog_path || errlog_path[0] == '\0') {
        snprintf(default_errlog, sizeof(default_errlog), "%s.errlog", out_path);
        errlog_path = default_errlog;
    }
    FILE *ferr = fopen(errlog_path, "w");
    if (ferr) {
        fprintf(ferr, "# PMB8815 raw OneNAND dump error log\n");
        fprintf(ferr, "# format: block page status rc\n");
    } else {
        fprintf(stderr, "[!] Warning: cannot open error log %s (%s)\n", errlog_path, strerror(errno));
    }

    uint32_t total_pages = block_count * ONENAND_PAGES_PER_BLOCK;
    uint64_t total_bytes = (uint64_t)total_pages * ONENAND_RAW_PAGE_SIZE;

    printf("\n================================================================================\n");
    printf("[*] Starting RAW OneNAND Extraction (main + spare) via Open Flasher\n");
    printf("[*] Block Range:  %u - %u (%u blocks, %u pages)\n",
           start_block, start_block + block_count - 1, block_count, total_pages);
    printf("[*] Raw Page:     %u main + %u spare = %u bytes\n",
           ONENAND_PAGE_SIZE, ONENAND_SPARE_SIZE, ONENAND_RAW_PAGE_SIZE);
    printf("[*] Output File:  %s\n", out_path);
    printf("[*] Error Log:    %s\n", errlog_path);
    printf("================================================================================\n");

    if (flasher_ensure_open_psi(s) != 0) {
        fclose(fout);
        if (ferr) fclose(ferr);
        return -1;
    }

    uint8_t *block_raw = (uint8_t *)malloc((size_t)ONENAND_PAGES_PER_BLOCK * ONENAND_RAW_PAGE_SIZE);
    if (!block_raw) {
        fprintf(stderr, "[-] Out of memory allocating raw dump block buffer\n");
        fclose(fout);
        if (ferr) fclose(ferr);
        return -1;
    }
    uint8_t page_status[ONENAND_PAGES_PER_BLOCK];
    uint32_t pages_done = 0;
    uint32_t ecc_warn = 0;
    uint32_t crc_err = 0;
    uint32_t read_err = 0;

    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    for (uint32_t b = 0; b < block_count; b++) {
        uint32_t block = start_block + b;
        memset(page_status, 0, sizeof(page_status));

        {
            int rc = flasher_ofls_read_pages_raw(s, block, 0, ONENAND_PAGES_PER_BLOCK,
                                                 block_raw, page_status);
            if (rc != 0 && rc != -6) {
                fprintf(stderr, "\n[-] Fatal raw-block read error (rc=%d) at block %u; aborting.\n",
                        rc, block);
                if (ferr) fprintf(ferr, "# aborted at block %u rc=%d\n", block, rc);
                free(block_raw);
                fclose(fout);
                if (ferr) fclose(ferr);
                return -1;
            }
            if (fwrite(block_raw, ONENAND_RAW_PAGE_SIZE, ONENAND_PAGES_PER_BLOCK, fout) != ONENAND_PAGES_PER_BLOCK) {
                fprintf(stderr, "\n[-] Failed to write raw block %u\n", block);
                free(block_raw);
                fclose(fout);
                if (ferr) fclose(ferr);
                return -1;
            }
            if (rc == -6) {
                crc_err++;
                if (ferr) fprintf(ferr, "%u 0 0x00000000 -6\n", block);
            }
            for (uint32_t page = 0; page < ONENAND_PAGES_PER_BLOCK; page++) {
                if (page_status[page] == 5U) {
                    ecc_warn++;
                    if (ferr) fprintf(ferr, "%u %u 0x00000005 0\n", block, page);
                } else if (page_status[page] != 0U) {
                    read_err++;
                    if (ferr) fprintf(ferr, "%u %u 0x%08X -3\n", block, page, (uint32_t)page_status[page]);
                }
            }
            pages_done += ONENAND_PAGES_PER_BLOCK;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
        double speed_kb = (elapsed > 0.05)
                ? (((pages_done * (double)ONENAND_RAW_PAGE_SIZE) / 1024.0) / elapsed)
                : 0.0;
        int pct = (int)((pages_done * 100ULL) / total_pages);
        printf("\r[*] RAW NAND Dump: %3d%% (Block %4u/%4u, %u/%u pages, "
               "ECC %u, CRC %u, read %u, %.1f KB/s)   ",
               pct, block, start_block + block_count - 1, pages_done, total_pages,
               ecc_warn, crc_err, read_err, speed_kb);
        fflush(stdout);
    }

    free(block_raw);
    fclose(fout);
    if (ferr) {
        fprintf(ferr, "# summary: pages=%u ecc=%u crc=%u read_errors=%u\n",
                pages_done, ecc_warn, crc_err, read_err);
        fclose(ferr);
    }

    struct timespec end_time;
    clock_gettime(CLOCK_MONOTONIC, &end_time);
    double total_time = (end_time.tv_sec - start_time.tv_sec)
                      + (end_time.tv_nsec - start_time.tv_nsec) / 1e9;
    double avg_speed = (total_time > 0.05)
            ? (((total_bytes / 1024.0) / total_time))
            : 0.0;

    printf("\n[+] Raw dump complete: %u pages, %llu bytes -> %s\n",
           pages_done, (unsigned long long)total_bytes, out_path);
    printf("[+] ECC warnings: %u, CRC errors: %u, read failures: %u\n",
           ecc_warn, crc_err, read_err);
    printf("[+] Error log: %s\n", errlog_path);
    printf("[+] Done in %.2f s (%.1f KB/s)\n\n", total_time, avg_speed);

    return (ecc_warn || crc_err || read_err) ? 2 : 0;
}

int flasher_dump_bootrom(flasher_session_t *s, const char *out_path) {
    if (!s || !out_path) return -1;

    FILE *fout = fopen(out_path, "wb");
    if (!fout) {
        fprintf(stderr, "[-] Failed to open output file: %s (%s)\n", out_path, strerror(errno));
        return -1;
    }

    const uint32_t bootrom_base = 0x00400000;
    const uint32_t bootrom_size = 32 * 1024; /* 32 KB (0x8000 bytes) */
    const uint32_t chunk_size = 2048;
    const uint32_t num_chunks = bootrom_size / chunk_size; /* 16 chunks */

    printf("\n================================================================================\n");
    printf("[*] Starting Silicon Boot ROM Extraction via Standalone RAM Dumper\n");
    printf("[*] Target:          Physical Mask ROM 0x00400000 - 0x00407FFF (32 KB)\n");
    printf("[*] Output File:     %s\n", out_path);
    printf("================================================================================\n");

    /* Start RAM Dumper if not already running */
    if (flasher_ensure_open_psi(s) != 0) {
        fclose(fout);
        return -1;
    }

    uint8_t rx_buf[2048];
    uint32_t total_done = 0;

    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    for (uint32_t i = 0; i < num_chunks; i++) {
        uint32_t addr = bootrom_base + i * chunk_size;

        if (flasher_ofls_mem_read(s, addr, rx_buf, chunk_size) != 0) {
            fprintf(stderr, "\n[-] OFLS v4 MEM_READ (Boot ROM) failed at 0x%08X\n", addr);
            fclose(fout);
            return -1;
        }

        if (fwrite(rx_buf, 1, chunk_size, fout) != chunk_size) {
            fprintf(stderr, "\n[-] Failed to write Boot ROM chunk to output file\n");
            fclose(fout);
            return -1;
        }

        total_done += chunk_size;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
        double speed_kb = (elapsed > 0.05) ? ((total_done / 1024.0) / elapsed) : 0.0;
        int pct = (int)((total_done * 100ULL) / bootrom_size);
        printf("\r[*] Boot ROM Dump Progress: %3d%% (0x%08X / 0x%08X, %u KB, %.1f KB/s)   ",
               pct, addr + chunk_size, bootrom_base + bootrom_size, total_done / 1024, speed_kb);
        fflush(stdout);
    }

    fclose(fout);

    struct timespec end_time;
    clock_gettime(CLOCK_MONOTONIC, &end_time);
    double total_time = (end_time.tv_sec - start_time.tv_sec) + (end_time.tv_nsec - start_time.tv_nsec) / 1e9;
    double avg_speed = (total_time > 0.05) ? ((bootrom_size / 1024.0) / total_time) : 0.0;
    printf("\n[+] Successfully dumped %u bytes Silicon Boot ROM to %s (%.2f s, %.1f KB/s)!\n",
           bootrom_size, out_path, total_time, avg_speed);

    /* Validate Reset Vector */
    FILE *vf = fopen(out_path, "rb");
    if (vf) {
        uint32_t reset_vec = 0;
        if (fread(&reset_vec, 1, 4, vf) == 4) {
            printf("[*] Silicon Boot ROM Reset Vector (at 0x00400000): 0x%08X\n", reset_vec);
            if ((reset_vec & 0xFF000000) == 0xEA000000) {
                uint32_t target_branch = (reset_vec & 0x00FFFFFF);
                uint32_t abs_target = (target_branch << 2) + 8;
                printf("[+] Valid ARM Branch instruction detected (entry point 0x%08X)!\n", abs_target);
            } else if ((reset_vec & 0xFFFF0000) == 0xE59F0000) {
                uint32_t lit_offset = (reset_vec & 0x0FFF);
                fseek(vf, lit_offset + 8, SEEK_SET);
                uint32_t handler_addr = 0;
                if (fread(&handler_addr, 1, 4, vf) == 4) {
                    printf("[+] Valid ARM LDR PC instruction detected (Reset Entry Handler: 0x%08X)!\n", handler_addr);
                } else {
                    printf("[+] Valid ARM LDR PC instruction detected at 0x00400000!\n");
                }
            }
        }
        fclose(vf);
    }
    printf("\n");

    return 0;
}

int flasher_dump_nvram(flasher_session_t *s, const char *out_path) {
    return flasher_dump_nand(s, NVRAM_BLOCK_START, NVRAM_BLOCK_COUNT, out_path);
}

int flasher_boot_ram(flasher_session_t *s, uint32_t ram_addr, const uint8_t *data, size_t size) {
    if (!s || !data || size == 0) return -1;

    if (flasher_ensure_open_psi(s) != 0) return -1;

    printf("[*] OpenIFWD RAM Boot: uploading %zu bytes to 0x%08X...\n", size, (unsigned int)ram_addr);
    if (flasher_ofls_ram_write(s, ram_addr, data, size) != 0) {
        fprintf(stderr, "[-] RAM upload failed\n");
        return -1;
    }
    printf("[+] Payload verified in SDRAM (CRC32 OK)!\n");
    printf("[*] Jumping to 0x%08X in Supervisor mode...\n", (unsigned int)ram_addr);
    return flasher_ofls_ram_exec(s, ram_addr);
}



/* ============================================================================
 * Open Flasher (OFLS / RESP) Native Protocol Implementation
 * ============================================================================ */

static uint32_t ofls_crc32(const void *data, size_t len) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256U; i++) {
            uint32_t c = i;
            for (int j = 0; j < 8; j++) {
                c = (c & 1U) ? ((c >> 1) ^ 0xEDB88320U) : (c >> 1);
            }
            table[i] = c;
        }
        ready = true;
    }

    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; i++) {
        crc = table[(crc ^ p[i]) & 0xFFU] ^ (crc >> 8);
    }
    return ~crc;
}

uint32_t flasher_crc32(const void *data, size_t len) {
    return ofls_crc32(data, len);
}

static int ofls_read_exact(transport_t *t, void *buf, size_t len, int timeout_ms) {
    if (!t || !buf) return -1;
    uint8_t *dst = (uint8_t *)buf;
    size_t got = 0;
    while (got < len) {
        int n = transport_read(t, dst + got, len - got, timeout_ms);
        if (n <= 0) {
            return (got > 0) ? (int)got : n;
        }
        got += (size_t)n;
    }
    return (int)got;
}

/* ============================================================================
 * Open Flasher (OFLS v4) Native Protocol Implementation
 *
 * 32-byte CRC32-covered frames, HELLO session negotiation, sequence numbers
 * with same-seq retries (the agent caches destructive replies, so a lost
 * response can be safely re-asked), sliced jobs for erase, streaming *_AT
 * transfers, VERIFY_PAGES, sparse batches and GET_STATS. The legacy v2 and
 * RDMP wire formats are intentionally unsupported (see agent.h / ofls4.c).
 * ============================================================================ */

static uint32_t ofls4_next_seq(flasher_session_t *s) {
    s->ofls_seq++;
    if (s->ofls_seq == 0U) {
        s->ofls_seq = 1U;
    }
    return s->ofls_seq;
}

static void ofls4_fill_cmd(ofls4_cmd_t *cmd, uint16_t cmd_id, uint16_t flags,
                           uint32_t seq, uint32_t session, uint32_t addr,
                           uint32_t arg0, uint32_t arg1) {
    memset(cmd, 0, sizeof(*cmd));
    cmd->magic = OFLS4_MAGIC_CMD;
    cmd->cmd = cmd_id;
    cmd->flags = flags;
    cmd->seq = seq;
    cmd->session = session;
    cmd->addr = addr;
    cmd->arg0 = arg0;
    cmd->arg1 = arg1;
    cmd->hdr_crc = ofls_crc32(cmd, OFLS4_HDR_SIZE - 4U);
}

/* Read and validate one 32-byte response. expect_session == 0 accepts any
 * session (HELLO before assignment). Returns 0 or a negative transport code. */
static int ofls4_read_resp(flasher_session_t *s, uint32_t expect_seq,
                           uint32_t expect_session, int timeout_ms, ofls4_resp_t *out) {
    ofls4_resp_t resp;
    int r = ofls_read_exact(s->transport, &resp, sizeof(resp), timeout_ms);
    if (r != (int)sizeof(resp)) {
        return -2;
    }
    if (resp.magic != OFLS4_MAGIC_RESP) {
        return -3;
    }
    if (ofls_crc32(&resp, OFLS4_HDR_SIZE - 4U) != resp.hdr_crc) {
        return -3;
    }
    if (resp.seq != expect_seq) {
        return -3;
    }
    if (expect_session != 0U && resp.session != expect_session) {
        return -3;
    }
    if (out) {
        *out = resp;
    }
    return 0;
}

/* One HELLO attempt. On success the session fields are populated. */
static int ofls4_hello_attempt(flasher_session_t *s, int timeout_ms, ofls4_hello_info_t *out_info) {
    if (!s || !s->transport) return -1;
    if (!s->ofls_hello_done) {
        s->ofls_session = 0U;
    }
    uint32_t seq = ofls4_next_seq(s);
    ofls4_cmd_t cmd;
    ofls4_fill_cmd(&cmd, OFLS4_CMD_HELLO, 0U, seq, s->ofls_session, 0U, 0U, 0U);
    if (transport_write(s->transport, &cmd, sizeof(cmd)) != (int)sizeof(cmd)) {
        return -1;
    }
    ofls4_resp_t resp;
    int rc = ofls4_read_resp(s, seq, 0U, timeout_ms, &resp);
    if (rc != 0) {
        return rc;
    }
    if (resp.status != OFLS4_OK || resp.session == 0U || resp.bytes_done != sizeof(ofls4_hello_info_t)) {
        return -4;
    }
    ofls4_hello_info_t info;
    if (ofls_read_exact(s->transport, &info, sizeof(info), timeout_ms) != (int)sizeof(info)) {
        return -5;
    }
    if (info.version != OFLS4_VERSION || info.session_id != resp.session ||
        info.features != resp.payload_crc) {
        return -6;
    }
    s->ofls_proto_version = info.version;
    s->ofls_features = info.features;
    s->ofls_max_batch_pages = info.max_batch_pages ? info.max_batch_pages : 64U;
    s->ofls_max_payload = info.max_payload ? info.max_payload : 131072U;
    s->ofls_session = resp.session;
    s->ofls_hello_done = true;
    if (out_info) {
        *out_info = info;
    }
    return 0;
}

int flasher_ofls_hello(flasher_session_t *s, ofls4_hello_info_t *out_info) {
    if (!s || !s->transport) return -1;
    int rc = -1;
    for (int attempt = 0; attempt < 3; attempt++) {
        rc = ofls4_hello_attempt(s, 2000, out_info);
        if (rc == 0) {
            return 0;
        }
    }
    s->ofls_hello_done = false;
    return -1;
}

/* Header-only transaction (commands without an outgoing payload). Retries
 * with the same seq on transport/protocol failure: every mutating command
 * is idempotent on the agent, so re-asking is safe. A SESSION error triggers
 * one re-HELLO and a retry under the new session. */
static int ofls4_transact(flasher_session_t *s, uint16_t cmd_id, uint16_t flags,
                          uint32_t addr, uint32_t arg0, uint32_t arg1,
                          int timeout_ms, bool allow_retry, ofls4_resp_t *out_resp) {
    if (!s || !s->transport) return -1;
    if (!s->ofls_hello_done && flasher_ofls_hello(s, NULL) != 0) {
        return -1;
    }
    uint32_t seq = ofls4_next_seq(s);
    ofls4_cmd_t cmd;
    ofls4_fill_cmd(&cmd, cmd_id, flags, seq, s->ofls_session, addr, arg0, arg1);

    int attempts = allow_retry ? 3 : 1;
    int rehelloed = 0;
    int last = -2;
    for (int attempt = 0; attempt < attempts; attempt++) {
        if (transport_write(s->transport, &cmd, sizeof(cmd)) != (int)sizeof(cmd)) {
            return -1;
        }
        ofls4_resp_t resp;
        int rc = ofls4_read_resp(s, seq, cmd.session, timeout_ms, &resp);
        if (rc == 0 && resp.status == OFLS4_ERR_SESSION && !rehelloed &&
            cmd_id != OFLS4_CMD_HELLO) {
            rehelloed = 1;
            (void)transport_flush(s->transport);
            if (flasher_ofls_hello(s, NULL) == 0) {
                cmd.session = s->ofls_session;
                cmd.hdr_crc = ofls_crc32(&cmd, OFLS4_HDR_SIZE - 4U);
                continue;
            }
            return -7;
        }
        if (rc == 0) {
            if (out_resp) {
                *out_resp = resp;
            }
            return 0;
        }
        last = rc;
    }
    return last;
}

/* Transaction with an outgoing payload (single transport_write). Same-seq
 * retries are safe: the agent answers destructive duplicates from cache. */
static int ofls4_transact_out(flasher_session_t *s, uint16_t cmd_id, uint16_t flags,
                              uint32_t addr, uint32_t arg0, uint32_t arg1,
                              const uint8_t *payload, size_t payload_len,
                              int timeout_ms, ofls4_resp_t *out_resp) {
    if (!s || !s->transport || !payload) return -1;
    if (!s->ofls_hello_done && flasher_ofls_hello(s, NULL) != 0) {
        return -1;
    }
    uint32_t seq = ofls4_next_seq(s);
    ofls4_cmd_t cmd;
    ofls4_fill_cmd(&cmd, cmd_id, flags, seq, s->ofls_session, addr, arg0, arg1);

    int rehelloed = 0;
    int last = -2;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (transport_write(s->transport, &cmd, sizeof(cmd)) != (int)sizeof(cmd)) {
            return -1;
        }
        if (payload_len > 0 &&
            transport_write(s->transport, payload, payload_len) != (int)payload_len) {
            return -1;
        }
        ofls4_resp_t resp;
        int rc = ofls4_read_resp(s, seq, cmd.session, timeout_ms, &resp);
        if (rc == 0 && resp.status == OFLS4_ERR_SESSION && !rehelloed) {
            rehelloed = 1;
            (void)transport_flush(s->transport);
            if (flasher_ofls_hello(s, NULL) == 0) {
                cmd.session = s->ofls_session;
                cmd.hdr_crc = ofls_crc32(&cmd, OFLS4_HDR_SIZE - 4U);
                continue;
            }
            return -7;
        }
        if (rc == 0) {
            if (out_resp) {
                *out_resp = resp;
            }
            return 0;
        }
        last = rc;
    }
    return last;
}

/* Transaction whose response is followed by a payload of expect_bytes
 * (+ extra_bytes trailer, e.g. the 64-byte batch status array). The whole
 * payload extent is CRC-checked against resp.payload_crc and re-asked with
 * the same seq on mismatch. Returns 0 on success, -3 when the agent sent
 * no payload (bytes_done mismatch), -4 on a device error status (resp_out
 * is set so callers can inspect it), -6 on persistent CRC mismatch. */
static int ofls4_transact_in(flasher_session_t *s, uint16_t cmd_id, uint16_t flags,
                             uint32_t addr, uint32_t arg0, uint32_t arg1,
                             uint8_t *buf, uint32_t expect_bytes, uint32_t extra_bytes,
                             bool accept_io, int timeout_ms, ofls4_resp_t *resp_out) {
    uint32_t total = expect_bytes + extra_bytes;
    int last = -2;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (attempt > 0) {
            /* Drop any leftover payload bytes from the failed attempt so
             * the retry's response frame starts aligned. */
            (void)transport_flush(s->transport);
        }
        ofls4_resp_t resp;
        int rc = ofls4_transact(s, cmd_id, flags, addr, arg0, arg1, timeout_ms, true, &resp);
        if (resp_out) {
            *resp_out = resp;
        }
        if (rc != 0) {
            last = rc;
            continue;
        }
        if (resp.status != OFLS4_OK && resp.status != OFLS4_ERR_ECC &&
            !(accept_io && resp.status == OFLS4_ERR_IO)) {
            return -4;
        }
        if (resp.bytes_done != expect_bytes) {
            return -3;
        }
        if (total > 0U) {
            int pr = ofls_read_exact(s->transport, buf, total, timeout_ms);
            if (pr != (int)total) {
                last = -5;
                continue;
            }
            if (ofls_crc32(buf, total) != resp.payload_crc) {
                last = -6;
                continue;
            }
        }
        return 0;
    }
    return last;
}

int flasher_ensure_open_psi(flasher_session_t *s) {
    return flasher_start_stage1(s);
}

int flasher_ofls_ping(flasher_session_t *s) {
    if (!s || !s->transport) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    ofls4_hello_info_t info;
    if (flasher_ofls_hello(s, &info) != 0) {
        fprintf(stderr, "[-] OFLS v4 HELLO/PING failed\n");
        return -1;
    }
    printf("[+] PONG received! Protocol version: %u, features: 0x%08X, session: 0x%08X\n",
           info.version, info.features, info.session_id);
    return 0;
}

int flasher_ofls_id(flasher_session_t *s, uint16_t *out_mfr, uint16_t *out_dev) {
    if (!s || !s->transport) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    printf("[*] Querying OneNAND Flash ID...\n");
    ofls4_resp_t resp;
    int r = ofls4_transact(s, OFLS4_CMD_FLASH_ID, 0U, 0U, 0U, 0U, 2000, true, &resp);
    if (r == 0 && resp.status == OFLS4_OK) {
        uint16_t mfr = (uint16_t)((resp.bytes_done >> 16) & 0xFFFF);
        uint16_t dev = (uint16_t)(resp.bytes_done & 0xFFFF);
        if (out_mfr) *out_mfr = mfr;
        if (out_dev) *out_dev = dev;

        printf("[+] Samsung OneNAND Flash Detected!\n");
        printf("    Manufacturer ID: 0x%04X (Samsung: %s)\n", mfr, (mfr == 0x00EC) ? "YES" : "NO");
        printf("    Device ID:       0x%04X\n", dev);
        if (dev == 0x0030 || dev == 0x0055) {
            printf("    Chip Model:      Samsung KFM1G16Q2C (1Gb / 128MB OneNAND)\n");
        }
        return 0;
    }

    fprintf(stderr, "[-] OFLS Flash ID query failed (err: %d, status: 0x%08X)\n", r, resp.status);
    return -1;
}

/* --- Jobs: sliced erase ------------------------------------------------ */

static int ofls4_read_job_info(flasher_session_t *s, uint32_t *words8) {
    return (ofls_read_exact(s->transport, words8, 32, 5000) == 32) ? 0 : -2;
}

static void ofls4_print_erase_diag(const uint32_t diag[2], uint32_t status) {
    uint16_t ctrl_stat = (uint16_t)((diag[0] >> 16) & 0xFFFF);
    uint16_t wp_stat = (uint16_t)(diag[0] & 0xFFFF);
    uint16_t int_stat = (uint16_t)(diag[1] & 0xFFFF);

    fprintf(stderr, "\n[-] ====================================================================\n");
    fprintf(stderr, "[-] OFLS v4 Erase FAILED (status code 0x%08X)\n", status);
    fprintf(stderr, "[-] OneNAND Hardware Diagnostics:\n");
    fprintf(stderr, "[-]   CTRL_STATUS (0x1E480): 0x%04X\n", ctrl_stat);
    if (ctrl_stat & 0x0400) fprintf(stderr, "[-]     -> Bit 10: Erase/Program Hardware Error\n");
    if (ctrl_stat & 0x0100) fprintf(stderr, "[-]     -> Bit  8: Locked Block Access Violation\n");
    if (ctrl_stat & 0x8000) fprintf(stderr, "[-]     -> Bit 15: Operation still Ongoing\n");
    fprintf(stderr, "[-]   WP_STATUS   (0x1E49C): 0x%04X\n", wp_stat);
    fprintf(stderr, "[-]     -> Bit 2 (US)  = %u (%s)\n", (wp_stat >> 2) & 1, (wp_stat & 4) ? "Unlocked" : "NOT Unlocked");
    fprintf(stderr, "[-]     -> Bit 1 (LS)  = %u (%s)\n", (wp_stat >> 1) & 1, (wp_stat & 2) ? "LOCKED" : "Not Locked");
    fprintf(stderr, "[-]     -> Bit 0 (LTS) = %u (%s)\n", wp_stat & 1, (wp_stat & 1) ? "LOCKED-TIGHT (Hardware WP/Reset Required)" : "Not Locked-Tight");
    fprintf(stderr, "[-]   INT_STATUS  (0x1E482): 0x%04X\n", int_stat);
    fprintf(stderr, "[-]     -> Bit 15 (INT_MASTER) = %u\n", (int_stat >> 15) & 1);
    fprintf(stderr, "[-]     -> Bit  5 (INT_ERASE)  = %u\n", (int_stat >> 5) & 1);
    fprintf(stderr, "[-] ====================================================================\n\n");
}

int flasher_ofls_erase(flasher_session_t *s, uint32_t block, uint32_t count) {
    if (count == 0) count = 1;

    bool range_protected = false;
    if (block == ONENAND_BOOT_FLAG_BLOCK && count == 1) {
        range_protected = false;
    } else if (block >= ONENAND_PROTECTED_BLOCK_START || (block + count) > ONENAND_PROTECTED_BLOCK_START) {
        range_protected = true;
    }

    if (range_protected) {
        if (!s || !s->config.force_dangerous_erase) {
            fprintf(stderr, "[-] ERROR: Block range %u..%u targets protected calibration/metadata area (978..1023)!\n",
                    block, block + count - 1);
            fprintf(stderr, "[-] Operation aborted to prevent permanent loss of RF calibration/NVRAM data.\n");
            return -EPERM;
        }
    }

    if (!s || !s->transport) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    printf("[*] Erasing %u OneNAND block(s) starting from block %u (job-sliced)...\n", count, block);

    uint32_t done_total = 0U;
    int restarts = 0;
    while (done_total < count) {
        uint32_t job_id = 0U;
        ofls4_resp_t resp;
        int r = ofls4_transact(s, OFLS4_CMD_JOB_START, 0U, block + done_total,
                               OFLS4_JOB_ERASE, count - done_total, 10000, true, &resp);
        if (r != 0) {
            fprintf(stderr, "[-] OFLS JOB_START transport failed (err %d)\n", r);
            return -1;
        }
        if (resp.status == OFLS4_ERR_BUSY) {
            /* A stale job from an interrupted earlier operation: cancel it
             * and retry the start once. */
            ofls4_resp_t cancel_resp;
            int cr = ofls4_transact(s, OFLS4_CMD_JOB_CANCEL, 0U, 0U, resp.payload_crc, 0U,
                                    5000, true, &cancel_resp);
            uint32_t discard[8];
            if (cr == 0 && cancel_resp.status == OFLS4_OK) {
                (void)ofls4_read_job_info(s, discard);
                continue;
            }
            fprintf(stderr, "[-] Agent reports a busy job that cannot be cancelled\n");
            return -1;
        }
        if (resp.status == OFLS4_ERR_NVRAM) {
            fprintf(stderr, "[-] Agent rejected erase: protected NVRAM calibration area!\n");
            return -EPERM;
        }
        if (resp.status != OFLS4_OK) {
            fprintf(stderr, "[-] OFLS JOB_START failed (status 0x%08X)\n", resp.status);
            return -1;
        }
        job_id = resp.payload_crc;
        uint32_t job_info[8];
        if (ofls4_read_job_info(s, job_info) != 0) {
            fprintf(stderr, "[-] Failed reading JOB_START info payload\n");
            return -1;
        }

        int lost_job = 0;
        uint32_t seg_base = done_total;
        while (!(resp.flags & OFLS4_RESP_DONE)) {
            r = ofls4_transact(s, OFLS4_CMD_JOB_CONTINUE, 0U, 0U, job_id, 0U,
                               20000, true, &resp);
            if (r != 0) {
                fprintf(stderr, "[-] OFLS JOB_CONTINUE transport failed (err %d)\n", r);
                return -1;
            }
            uint32_t diag[2] = {0U, 0U};
            /* Agent sends the 8-byte diag after every JOB_CONTINUE(erase)
             * response except NOT_FOUND (no job). */
            if (resp.status != OFLS4_ERR_NOT_FOUND) {
                if (ofls_read_exact(s->transport, diag, sizeof(diag), 5000) != (int)sizeof(diag)) {
                    fprintf(stderr, "[-] Failed reading erase diagnostic payload\n");
                    return -1;
                }
            }
            /* resp.bytes_done is this job segment's done count (0 on
             * NOT_FOUND); translate through the segment base so a lost
             * job cannot underflow done_total. */
            done_total = seg_base + resp.bytes_done;
            if (resp.status == OFLS4_ERR_NOT_FOUND) {
                /* Session was renegotiated and the job is gone: the slice
                 * did not execute, restart for the remaining range. */
                lost_job = 1;
                break;
            }
            if (resp.status == OFLS4_ERR_NVRAM) {
                fprintf(stderr, "[-] Agent rejected erase slice: protected NVRAM calibration area!\n");
                return -EPERM;
            }
            if (resp.status == OFLS4_ERR_ERASE) {
                ofls4_print_erase_diag(diag, resp.status);
                return -1;
            }
            if (resp.status != OFLS4_OK) {
                fprintf(stderr, "[-] OFLS erase job failed (status 0x%08X)\n", resp.status);
                return -1;
            }
        }
        if (lost_job) {
            if (++restarts > 2) {
                fprintf(stderr, "[-] Erase job lost repeatedly; aborting\n");
                return -1;
            }
            continue;
        }
    }

    printf("[+] Successfully erased %u block(s)!\n", count);
    return 0;
}

/* --- RAM load/exec ------------------------------------------------------ */

int flasher_ofls_ram_write(flasher_session_t *s, uint32_t sdram_addr, const uint8_t *data, size_t len) {
    if (!s || !s->transport || !data || len == 0 || len > (64U * 1024U * 1024U)) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    size_t cap = 131072U;
    if (s->ofls_max_payload && (size_t)s->ofls_max_payload < cap) {
        cap = s->ofls_max_payload;
    }
    if (cap > 65536U) {
        cap = 65536U;
    }
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > cap) chunk = cap;
        uint8_t *tx = (uint8_t *)malloc(chunk + 4U);
        if (!tx) return -1;
        memcpy(tx, data + off, chunk);
        uint32_t crc = ofls_crc32(tx, chunk);
        tx[chunk + 0] = (uint8_t)(crc & 0xFFU);
        tx[chunk + 1] = (uint8_t)((crc >> 8) & 0xFFU);
        tx[chunk + 2] = (uint8_t)((crc >> 16) & 0xFFU);
        tx[chunk + 3] = (uint8_t)((crc >> 24) & 0xFFU);

        ofls4_resp_t resp;
        int r = ofls4_transact_out(s, OFLS4_CMD_RAM_WRITE, 0U, sdram_addr + (uint32_t)off,
                                   0U, (uint32_t)chunk, tx, chunk + 4U, 10000, &resp);
        free(tx);
        if (r != 0 || resp.status != OFLS4_OK || resp.bytes_done != (uint32_t)chunk ||
            resp.payload_crc != crc) {
            fprintf(stderr, "[-] OFLS v4 RAM_WRITE failed at +0x%08X (err %d, status %u)\n",
                    (unsigned)off, r, resp.status);
            return -1;
        }
        off += chunk;
    }
    return 0;
}

int flasher_ofls_ram_exec(flasher_session_t *s, uint32_t entry_addr) {
    if (!s || !s->transport) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    ofls4_resp_t resp;
    int r = ofls4_transact(s, OFLS4_CMD_RAM_EXEC, 0U, entry_addr, 0U, 0U, 3000, false, &resp);
    /* The agent disconnects USB and jumps away; the session is over either way. */
    g_active_ofls_session = NULL;
    s->ofls_hello_done = false;
    s->ofls_session = 0U;
    if (r != 0 || resp.status != OFLS4_OK) {
        fprintf(stderr, "[-] OFLS v4 RAM_EXEC rejected or timed out (err %d status %u)\n", r, resp.status);
        return -1;
    }
    return 0;
}

/* --- Single pages ------------------------------------------------------- */

int flasher_ofls_write_page(flasher_session_t *s, uint32_t block, uint32_t page, const uint8_t *data, size_t len) {
    if (!data || len == 0) return -1;

    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        if (!s || !s->config.force_dangerous_erase) {
            fprintf(stderr, "[-] ERROR: Block %u is in protected calibration/metadata area (978..1023)!\n", block);
            fprintf(stderr, "[-] Operation aborted to prevent permanent loss of RF calibration/NVRAM data.\n");
            return -EPERM;
        }
    }

    if (!s || !s->transport) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    uint8_t tx[2048 + 4];
    if (len >= 2048) {
        memcpy(tx, data, 2048);
    } else {
        memcpy(tx, data, len);
        memset(tx + len, 0xFF, 2048 - len);
    }
    uint32_t crc = ofls_crc32(tx, 2048);
    tx[2048 + 0] = (uint8_t)(crc & 0xFFU);
    tx[2048 + 1] = (uint8_t)((crc >> 8) & 0xFFU);
    tx[2048 + 2] = (uint8_t)((crc >> 16) & 0xFFU);
    tx[2048 + 3] = (uint8_t)((crc >> 24) & 0xFFU);

    ofls4_resp_t resp;
    int r = ofls4_transact_out(s, OFLS4_CMD_PAGE_WRITE, 0U, block, page, 2048U,
                               tx, sizeof(tx), 5000, &resp);
    if (r != 0) {
        fprintf(stderr, "[-] OFLS Page Write transport failed (err %d)\n", r);
        return -1;
    }
    if (resp.status == OFLS4_ERR_NVRAM) {
        fprintf(stderr, "[-] Agent rejected write: Block %u is in protected NVRAM calibration area!\n", block);
        return -EPERM;
    }
    if (resp.status == OFLS4_OK && resp.bytes_done == 2048U && resp.payload_crc == crc) {
        return 0;
    }
    fprintf(stderr, "[-] OFLS Page Write failed: status=0x%08X, CRC: 0x%08X (expected: 0x%08X)\n",
            resp.status, resp.payload_crc, crc);
    return -3;
}

static int flasher_ofls_write_page_raw(flasher_session_t *s, uint32_t block, uint32_t page,
                                       const uint8_t *main_2048, const uint8_t *spare_64) {
    if (!main_2048 || !spare_64) return -1;

    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        fprintf(stderr, "[-] Safety Guard: Block %u is in protected NVRAM calibration area!\n", block);
        return -EPERM;
    }

    if (!s || !s->transport) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    uint8_t tx[ONENAND_RAW_PAGE_SIZE + 4];
    memcpy(tx, main_2048, ONENAND_PAGE_SIZE);
    memcpy(tx + ONENAND_PAGE_SIZE, spare_64, ONENAND_SPARE_SIZE);
    uint32_t crc = ofls_crc32(tx, ONENAND_RAW_PAGE_SIZE);
    tx[ONENAND_RAW_PAGE_SIZE + 0] = (uint8_t)(crc & 0xFFU);
    tx[ONENAND_RAW_PAGE_SIZE + 1] = (uint8_t)((crc >> 8) & 0xFFU);
    tx[ONENAND_RAW_PAGE_SIZE + 2] = (uint8_t)((crc >> 16) & 0xFFU);
    tx[ONENAND_RAW_PAGE_SIZE + 3] = (uint8_t)((crc >> 24) & 0xFFU);

    ofls4_resp_t resp;
    int r = ofls4_transact_out(s, OFLS4_CMD_PAGE_WRITE_RAW, 0U, block, page,
                               ONENAND_RAW_PAGE_SIZE, tx, sizeof(tx), 5000, &resp);
    if (r != 0) {
        fprintf(stderr, "[-] OFLS Page Write Raw transport failed (err %d)\n", r);
        return -1;
    }
    if (resp.status == OFLS4_ERR_NVRAM) {
        fprintf(stderr, "[-] Agent rejected raw write: Block %u is protected!\n", block);
        return -EPERM;
    }
    if (resp.status == OFLS4_OK && resp.bytes_done == ONENAND_RAW_PAGE_SIZE &&
        resp.payload_crc == crc) {
        return 0;
    }
    fprintf(stderr, "[-] OFLS Page Write Raw failed (blk=%u pg=%u): status=0x%08X, CRC=0x%08X (exp 0x%08X)\n",
            block, page, resp.status, resp.payload_crc, crc);
    return -3;
}

int flasher_ofls_read_page(flasher_session_t *s, uint32_t block, uint32_t page, uint8_t *out_data, size_t len) {
    if (!out_data || len == 0) return -1;
    if (!s || !s->transport) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    uint8_t page_buf[2048];
    ofls4_resp_t resp;
    int rc = ofls4_transact_in(s, OFLS4_CMD_PAGE_READ, 0U, block, page, 0U,
                               page_buf, 2048U, 0U, false, 5000, &resp);
    if (rc != 0) {
        if (rc == -4) {
            fprintf(stderr, "[-] OFLS Page Read reported error: status=0x%08X\n", resp.status);
            return -3;
        }
        fprintf(stderr, "[-] OFLS Page Read failed (rc=%d)\n", rc);
        return -1;
    }
    size_t copy_sz = (len < 2048) ? len : 2048;
    memcpy(out_data, page_buf, copy_sz);
    if (resp.status == OFLS4_ERR_ECC) {
        printf("[!] Notice: ECC warning flagged by OneNAND controller for Block %u, Page %u\n", block, page);
    }
    return 0;
}

int flasher_ofls_read_page_raw_ex(flasher_session_t *s, uint32_t block, uint32_t page,
                                  uint8_t *out_data, uint8_t *out_spare,
                                  uint32_t *out_status, bool *out_spare_unverified) {
    if (!s || !s->transport) return -1;
    if (out_status) *out_status = 0;
    if (out_spare_unverified) *out_spare_unverified = false;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    uint8_t raw[ONENAND_RAW_PAGE_SIZE];
    ofls4_resp_t resp;
    int rc = ofls4_transact_in(s, OFLS4_CMD_PAGE_READ_RAW, 0U, block, page, 0U,
                               raw, ONENAND_RAW_PAGE_SIZE, 0U, false, 5000, &resp);
    if (out_status) *out_status = resp.status;
    if (rc != 0) {
        if (rc == -4) {
            fprintf(stderr, "[-] OFLS Page Read Raw reported error: status=0x%08X (block %u, page %u)\n",
                    resp.status, block, page);
            return -3;
        }
        fprintf(stderr, "[-] OFLS Page Read Raw failed (rc=%d, block %u, page %u)\n", rc, block, page);
        return -1;
    }
    if (out_data) {
        memcpy(out_data, raw, ONENAND_PAGE_SIZE);
    }
    if (out_spare) {
        memcpy(out_spare, raw + ONENAND_PAGE_SIZE, ONENAND_SPARE_SIZE);
    }
    return 0;
}

int flasher_ofls_read_page_raw(flasher_session_t *s, uint32_t block, uint32_t page,
                               uint8_t *out_data, uint8_t *out_spare) {
    return flasher_ofls_read_page_raw_ex(s, block, page, out_data, out_spare, NULL, NULL);
}

/* --- Batched pages ------------------------------------------------------ */

static void ofls4_write_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static int ofls_write_pages_impl(flasher_session_t *s, uint32_t block, uint32_t start_page,
                                 uint32_t page_count, const uint8_t *data, bool raw, bool sparse) {
    if (!s || !s->transport || !data || page_count == 0 ||
        page_count > ONENAND_PAGES_PER_BLOCK ||
        start_page > (ONENAND_PAGES_PER_BLOCK - page_count)) {
        return -1;
    }

    if (ONENAND_IS_PROTECTED_BLOCK(block)) {
        if (!s->config.force_dangerous_erase) {
            fprintf(stderr, "[-] ERROR: Block %u is in protected calibration/metadata area (978..1023)!\n", block);
            fprintf(stderr, "[-] Operation aborted to prevent permanent loss of RF calibration/NVRAM data.\n");
            return -EPERM;
        }
    }

    if (flasher_ensure_open_psi(s) != 0) return -1;

    size_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    if (sparse) {
        /* Bitmap of pages that actually get programmed; an all-0xFF page is
         * skipped. Only legitimate on a freshly erased target (the caller
         * guarantees that), which is how the flash paths use it. */
        uint64_t bitmap = 0U;
        uint32_t present = 0U;
        for (uint32_t i = 0U; i < page_count; i++) {
            const uint8_t *pg = data + (size_t)i * stride;
            bool all_ff = true;
            for (size_t k = 0; k < stride; k++) {
                if (pg[k] != 0xFFU) { all_ff = false; break; }
            }
            if (!all_ff) {
                bitmap |= (1ULL << i);
                present++;
            }
        }
        size_t data_bytes = (size_t)present * stride;
        size_t tx_len = 8U + data_bytes + 4U;
        uint8_t *tx = (uint8_t *)malloc(tx_len);
        if (!tx) return -1;
        ofls4_write_le32(tx, (uint32_t)(bitmap & 0xFFFFFFFFU));
        ofls4_write_le32(tx + 4, (uint32_t)(bitmap >> 32));
        size_t off = 8U;
        for (uint32_t i = 0U; i < page_count; i++) {
            if ((bitmap & (1ULL << i)) == 0U) continue;
            memcpy(tx + off, data + (size_t)i * stride, stride);
            off += stride;
        }
        uint32_t expected_crc = ofls_crc32(tx, 8U + data_bytes);
        ofls4_write_le32(tx + 8U + data_bytes, expected_crc);

        ofls4_resp_t resp;
        int r = ofls4_transact_out(s, OFLS4_CMD_PAGES_WRITE_SPARSE,
                                   raw ? OFLS4_FLAG_RAW : 0U, block, start_page,
                                   page_count | (present << 16),
                                   tx, tx_len, 15000, &resp);
        free(tx);
        if (r != 0) {
            fprintf(stderr, "[-] OFLS Sparse Batch Write transport failed (err %d)\n", r);
            return -1;
        }
        if (resp.status == OFLS4_ERR_NVRAM) {
            fprintf(stderr, "[-] Agent rejected sparse write: Block %u is protected!\n", block);
            return -EPERM;
        }
        if (resp.status == OFLS4_OK && resp.bytes_done == (uint32_t)data_bytes &&
            resp.payload_crc == expected_crc) {
            return 0;
        }
        fprintf(stderr, "[-] OFLS Sparse Batch Write failed (blk=%u pg=%u+%u): status=0x%08X\n",
                block, start_page, page_count, resp.status);
        return -3;
    }

    size_t payload_bytes = (size_t)page_count * stride;
    uint8_t *tx_buf = (uint8_t *)malloc(payload_bytes + 4U);
    if (!tx_buf) return -1;
    memcpy(tx_buf, data, payload_bytes);
    uint32_t expected_crc = ofls_crc32(tx_buf, payload_bytes);
    ofls4_write_le32(tx_buf + payload_bytes, expected_crc);

    ofls4_resp_t resp;
    int r = ofls4_transact_out(s, raw ? OFLS4_CMD_PAGES_WRITE_RAW : OFLS4_CMD_PAGES_WRITE,
                               0U, block, start_page, page_count,
                               tx_buf, payload_bytes + 4U, 15000, &resp);
    free(tx_buf);
    if (r != 0) {
        fprintf(stderr, "[-] OFLS Batch Write transport failed (err %d)\n", r);
        return -1;
    }
    if (resp.status == OFLS4_ERR_NVRAM) {
        fprintf(stderr, "[-] Agent rejected batch write: Block %u is protected!\n", block);
        return -EPERM;
    }
    if (resp.status == OFLS4_ERR_CRC) {
        fprintf(stderr, "[-] OFLS Batch Write aborted before flash program: payload CRC mismatch "
                        "(blk=%u, agent CRC=0x%08X, exp=0x%08X)\n",
                block, resp.payload_crc, expected_crc);
        return -3;
    }
    if (resp.status == OFLS4_OK && resp.bytes_done == payload_bytes &&
        resp.payload_crc == expected_crc) {
        return 0;
    }
    fprintf(stderr, "[-] OFLS Batch Write failed (blk=%u pg=%u+%u): status=0x%08X, bytes=%u, CRC=0x%08X (exp 0x%08X)\n",
            block, start_page, page_count, resp.status, resp.bytes_done, resp.payload_crc, expected_crc);
    return -3;
}

static int ofls_read_pages_impl(flasher_session_t *s, uint32_t block, uint32_t start_page,
                                uint32_t page_count, uint8_t *out_data, uint8_t *out_page_status,
                                bool raw) {
    if (!s || !s->transport || !out_data || page_count == 0 ||
        page_count > ONENAND_PAGES_PER_BLOCK ||
        start_page > (ONENAND_PAGES_PER_BLOCK - page_count)) {
        return -1;
    }

    if (flasher_ensure_open_psi(s) != 0) return -1;

    size_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    size_t payload_bytes = (size_t)page_count * stride;
    uint8_t *rx_buf = (uint8_t *)malloc(payload_bytes + ONENAND_PAGES_PER_BLOCK);
    if (!rx_buf) return -1;

    ofls4_resp_t resp;
    int rc = ofls4_transact_in(s, raw ? OFLS4_CMD_PAGES_READ_RAW : OFLS4_CMD_PAGES_READ,
                               0U, block, start_page, page_count,
                               rx_buf, (uint32_t)payload_bytes, ONENAND_PAGES_PER_BLOCK,
                               true, 15000, &resp);
    if (rc != 0) {
        /* A -6 (CRC) keeps the last-received buffer for the raw dump path;
         * anything else is fatal for this block. */
        if (rc != -6) {
            if (rc == -3 || rc == -4) {
                fprintf(stderr, "[-] OFLS Batch Read error (blk=%u pg=%u+%u): status=0x%08X, bytes=%u (exp %zu)\n",
                        block, start_page, page_count, resp.status, resp.bytes_done, payload_bytes);
            } else {
                fprintf(stderr, "[-] OFLS Batch Read transport failed (rc=%d, blk=%u)\n", rc, block);
            }
            free(rx_buf);
            return rc;
        }
    }
    memcpy(out_data, rx_buf, payload_bytes);
    if (out_page_status) {
        memcpy(out_page_status, rx_buf + payload_bytes, page_count);
    }
    free(rx_buf);

    if (rc != -6 && !out_page_status && resp.status == OFLS4_ERR_IO) {
        return -3;
    }
    return rc;
}

int flasher_ofls_write_pages(flasher_session_t *s, uint32_t block, uint32_t start_page,
                             uint32_t page_count, const uint8_t *data) {
    return ofls_write_pages_impl(s, block, start_page, page_count, data, false, false);
}

int flasher_ofls_write_pages_raw(flasher_session_t *s, uint32_t block, uint32_t start_page,
                                 uint32_t page_count, const uint8_t *raw_data) {
    return ofls_write_pages_impl(s, block, start_page, page_count, raw_data, true, false);
}

int flasher_ofls_write_pages_sparse(flasher_session_t *s, uint32_t block, uint32_t start_page,
                                    uint32_t page_count, const uint8_t *data, bool raw) {
    return ofls_write_pages_impl(s, block, start_page, page_count, data, raw, true);
}

int flasher_ofls_read_pages(flasher_session_t *s, uint32_t block, uint32_t start_page,
                            uint32_t page_count, uint8_t *out_data, uint8_t *out_page_status) {
    return ofls_read_pages_impl(s, block, start_page, page_count, out_data, out_page_status, false);
}

int flasher_ofls_read_pages_raw(flasher_session_t *s, uint32_t block, uint32_t start_page,
                                uint32_t page_count, uint8_t *out_raw_data, uint8_t *out_page_status) {
    return ofls_read_pages_impl(s, block, start_page, page_count, out_raw_data, out_page_status, true);
}

/* --- Streaming *_AT, memory, verify, stats ------------------------------ */

int flasher_ofls_read_at(flasher_session_t *s, uint32_t offset, uint8_t *buf,
                         uint32_t len, bool raw) {
    if (!s || !s->transport || !buf || len == 0U) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    uint32_t cap = raw ? (64U * ONENAND_RAW_PAGE_SIZE) : (64U * ONENAND_PAGE_SIZE);
    if (s->ofls_max_payload && s->ofls_max_payload < cap) {
        cap = s->ofls_max_payload;
    }
    uint32_t done = 0U;
    int warned_io = 0;
    while (done < len) {
        uint32_t chunk = len - done;
        if (chunk > cap) chunk = cap;
        ofls4_resp_t resp;
        int rc = ofls4_transact_in(s, OFLS4_CMD_NAND_READ_AT, raw ? OFLS4_FLAG_RAW : 0U,
                                   offset + done, 0U, chunk, buf + done, chunk, 0U,
                                   true, 15000, &resp);
        if (rc != 0) {
            fprintf(stderr, "[-] OFLS NAND_READ_AT failed at +0x%08X (rc=%d status=0x%08X)\n",
                    offset + done, rc, resp.status);
            return -1;
        }
        if (resp.status == OFLS4_ERR_IO && !warned_io) {
            warned_io = 1;
            fprintf(stderr, "[!] NAND_READ_AT: unreadable pages returned as 0xFF (offset 0x%08X)\n",
                    offset + done);
        }
        done += chunk;
    }
    return 0;
}

int flasher_ofls_write_at(flasher_session_t *s, uint32_t offset, const uint8_t *buf,
                          uint32_t len, bool raw) {
    if (!s || !s->transport || !buf || len == 0U) return -1;
    uint32_t stride = raw ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
    if ((len % stride) != 0U || (offset % stride) != 0U) {
        fprintf(stderr, "[-] OFLS NAND_WRITE_AT requires page-aligned offset/length\n");
        return -1;
    }
    if (flasher_ensure_open_psi(s) != 0) return -1;

    uint32_t cap = raw ? (64U * ONENAND_RAW_PAGE_SIZE) : (64U * ONENAND_PAGE_SIZE);
    if (s->ofls_max_payload && s->ofls_max_payload < cap) {
        cap = s->ofls_max_payload;
    }
    uint32_t done = 0U;
    while (done < len) {
        uint32_t chunk = len - done;
        if (chunk > cap) chunk = cap;
        uint32_t npages = chunk / stride;
        size_t tx_len = (size_t)chunk + (size_t)npages * 4U;
        uint8_t *tx = (uint8_t *)malloc(tx_len);
        if (!tx) return -1;
        for (uint32_t i = 0U; i < npages; i++) {
            memcpy(tx + (size_t)i * (stride + 4U), buf + done + (size_t)i * stride, stride);
            uint32_t crc = ofls_crc32(tx + (size_t)i * (stride + 4U), stride);
            ofls4_write_le32(tx + (size_t)i * (stride + 4U) + stride, crc);
        }
        ofls4_resp_t resp;
        int r = ofls4_transact_out(s, OFLS4_CMD_NAND_WRITE_AT, raw ? OFLS4_FLAG_RAW : 0U,
                                   offset + done, 0U, chunk, tx, tx_len, 20000, &resp);
        free(tx);
        if (r != 0) {
            fprintf(stderr, "[-] OFLS NAND_WRITE_AT transport failed at +0x%08X (err %d)\n",
                    offset + done, r);
            return -1;
        }
        if (resp.status == OFLS4_ERR_NVRAM) {
            fprintf(stderr, "[-] Agent rejected NAND_WRITE_AT: protected block range!\n");
            return -EPERM;
        }
        if (resp.status != OFLS4_OK || resp.bytes_done != chunk) {
            fprintf(stderr, "[-] OFLS NAND_WRITE_AT failed at +0x%08X (status 0x%08X, bytes %u/%u)\n",
                    offset + done, resp.status, resp.bytes_done, chunk);
            return -1;
        }
        done += chunk;
    }
    return 0;
}

int flasher_ofls_mem_read(flasher_session_t *s, uint32_t addr, uint8_t *buf, uint32_t len) {
    if (!s || !s->transport || !buf || len == 0U || len > 65536U) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    ofls4_resp_t resp;
    int rc = ofls4_transact_in(s, OFLS4_CMD_MEM_READ, 0U, addr, 0U, len,
                               buf, len, 0U, true, 10000, &resp);
    if (rc != 0) {
        fprintf(stderr, "[-] OFLS MEM_READ failed at 0x%08X (rc=%d status=0x%08X)\n",
                addr, rc, resp.status);
        return -1;
    }
    return 0;
}

int flasher_ofls_mem_write(flasher_session_t *s, uint32_t addr, const uint8_t *buf, uint32_t len) {
    if (!s || !s->transport || !buf || len == 0U || len > 131072U) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    uint8_t *tx = (uint8_t *)malloc((size_t)len + 4U);
    if (!tx) return -1;
    memcpy(tx, buf, len);
    uint32_t crc = ofls_crc32(tx, len);
    ofls4_write_le32(tx + len, crc);

    ofls4_resp_t resp;
    int r = ofls4_transact_out(s, OFLS4_CMD_MEM_WRITE, 0U, addr, 0U, len,
                               tx, (size_t)len + 4U, 10000, &resp);
    free(tx);
    if (r != 0 || resp.status != OFLS4_OK || resp.bytes_done != len || resp.payload_crc != crc) {
        fprintf(stderr, "[-] OFLS MEM_WRITE failed at 0x%08X (err %d status 0x%08X)\n",
                addr, r, resp.status);
        return -1;
    }
    return 0;
}

int flasher_ofls_otp_read(flasher_session_t *s, uint32_t page, uint8_t *buf) {
    if (!s || !s->transport || !buf || page >= ONENAND_OTP_PAGES) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    ofls4_resp_t resp;
    int rc = ofls4_transact_in(s, OFLS4_CMD_OTP_READ, 0U, page, 0U, 1U,
                               buf, ONENAND_PAGE_SIZE, 0U, true, 10000, &resp);
    if (rc != 0) {
        fprintf(stderr, "[-] OFLS OTP_READ failed (page %u, rc=%d status=0x%08X)\n",
                page, rc, resp.status);
        return -1;
    }
    return 0;
}

int flasher_ofls_verify_pages(flasher_session_t *s, uint32_t block, uint32_t start_page,
                              uint32_t page_count, const uint32_t *expected_crcs, bool raw,
                              ofls4_verify_result_t *out_result) {
    if (!s || !s->transport || !expected_crcs || page_count == 0U ||
        page_count > ONENAND_PAGES_PER_BLOCK ||
        start_page > (ONENAND_PAGES_PER_BLOCK - page_count)) {
        return -1;
    }
    if (flasher_ensure_open_psi(s) != 0) return -1;

    size_t list_bytes = (size_t)page_count * 4U;
    uint8_t *tx = (uint8_t *)malloc(list_bytes + 4U);
    if (!tx) return -1;
    for (uint32_t i = 0U; i < page_count; i++) {
        ofls4_write_le32(tx + (size_t)i * 4U, expected_crcs[i]);
    }
    uint32_t list_crc = ofls_crc32(tx, list_bytes);
    ofls4_write_le32(tx + list_bytes, list_crc);

    ofls4_resp_t resp;
    int r = ofls4_transact_out(s, OFLS4_CMD_VERIFY_PAGES, raw ? OFLS4_FLAG_RAW : 0U,
                               block, start_page, page_count, tx, list_bytes + 4U,
                               15000, &resp);
    free(tx);
    if (r != 0) {
        fprintf(stderr, "[-] OFLS VERIFY_PAGES transport failed (err %d)\n", r);
        return -1;
    }
    if (resp.status != OFLS4_OK && resp.status != OFLS4_ERR_ECC && resp.status != OFLS4_ERR_IO &&
        resp.status != OFLS4_ERR_MISMATCH) {
        fprintf(stderr, "[-] OFLS VERIFY_PAGES rejected (status 0x%08X)\n", resp.status);
        return -1;
    }
    uint8_t res[24];
    if (ofls_read_exact(s->transport, res, sizeof(res), 10000) != (int)sizeof(res)) {
        fprintf(stderr, "[-] OFLS VERIFY_PAGES: short bitmap payload\n");
        return -2;
    }
    if (ofls_crc32(res, sizeof(res)) != resp.payload_crc) {
        fprintf(stderr, "[-] OFLS VERIFY_PAGES: bitmap CRC mismatch\n");
        return -6;
    }
    if (out_result) {
        out_result->mismatch_bitmap =
            (uint64_t)(res[0] | (res[1] << 8) | (res[2] << 16) | ((uint32_t)res[3] << 24)) |
            ((uint64_t)(res[4] | (res[5] << 8) | (res[6] << 16) | ((uint32_t)res[7] << 24)) << 32);
        out_result->ecc_bitmap = (uint64_t)(res[8] | (res[9] << 8) | (res[10] << 16) | ((uint32_t)res[11] << 24)) |
            ((uint64_t)(res[12] | (res[13] << 8) | (res[14] << 16) | ((uint32_t)res[15] << 24)) << 32);
        out_result->io_bitmap = (uint64_t)(res[16] | (res[17] << 8) | (res[18] << 16) | ((uint32_t)res[19] << 24)) |
            ((uint64_t)(res[20] | (res[21] << 8) | (res[22] << 16) | ((uint32_t)res[23] << 24)) << 32);
        out_result->mismatch_count = resp.bytes_done;
    }
    return 0;
}

int flasher_ofls_get_stats(flasher_session_t *s, ofls4_stats_t *out_stats) {
    if (!s || !s->transport || !out_stats) return -1;
    if (flasher_ensure_open_psi(s) != 0) return -1;

    ofls4_resp_t resp;
    int rc = ofls4_transact_in(s, OFLS4_CMD_GET_STATS, 0U, 0U, 0U, 0U,
                               (uint8_t *)out_stats, (uint32_t)sizeof(*out_stats), 0U,
                               false, 5000, &resp);
    if (rc != 0) {
        fprintf(stderr, "[-] OFLS GET_STATS failed (rc=%d)\n", rc);
        return -1;
    }
    return 0;
}

/* --- ECC self-test and reset -------------------------------------------- */

int flasher_ofls_test_ecc(flasher_session_t *s, uint32_t test_block, uint8_t *out_spare) {
    if (!s || !s->transport) return -1;

    if (test_block < 3 || test_block >= ONENAND_PROTECTED_BLOCK_START) {
        fprintf(stderr, "[-] Error: Block %u is invalid for ECC test (must be 3..%u to protect boot & NVRAM)\n",
                test_block, ONENAND_PROTECTED_BLOCK_START - 1);
        return -1;
    }
    if (flasher_ensure_open_psi(s) != 0) return -1;

    printf("\n================================================================================\n");
    printf("[*] Running Hardware ECC Generation Test on OneNAND Block %u\n", test_block);
    printf("================================================================================\n");

    uint8_t spare_buf[64];
    ofls4_resp_t resp;
    /* Single attempt: TEST_ECC is destructive and not idempotency-cached,
     * so the auto-retrying transact_in must not re-run it on a payload
     * hiccup. */
    int rc = ofls4_transact(s, OFLS4_CMD_TEST_ECC, OFLS4_FLAG_CONFIRM, test_block, 0U, 0U,
                            15000, false, &resp);
    if (rc == 0 && resp.status == OFLS4_OK) {
        if (ofls_read_exact(s->transport, spare_buf, sizeof(spare_buf), 5000) != (int)sizeof(spare_buf) ||
            ofls_crc32(spare_buf, sizeof(spare_buf)) != resp.payload_crc) {
            rc = -5;
        }
    }
    if (rc != 0 || resp.status != OFLS4_OK) {
        fprintf(stderr, "[-] HARDWARE ECC VERIFICATION FAILED (rc=%d, status=%d)!\n", rc, resp.status);
        return -4;
    }

    if (out_spare) {
        memcpy(out_spare, spare_buf, 64);
    }

    printf("\n--- OneNAND Spare Area (OOB) 64-Byte Physical Dump (Block %u, Page 0) ---\n", test_block);
    int ecc_ok_sectors = 0;
    for (int sec = 0; sec < 4; sec++) {
        int base = sec * 16;
        printf("Sector %d (Byte 0x%02X..0x%02X):\n", sec, base, base + 15);
        printf("  Raw bytes: ");
        for (int i = 0; i < 16; i++) {
            if (i == 8 || i == 11) printf("[ ");
            printf("%02X ", spare_buf[base + i]);
            if (i == 10 || i == 12) printf("] ");
        }
        printf("\n");

        printf("  Field Breakdown (Samsung KFM1G16Q2C Layout):\n");
        printf("    Bytes 0..7   [BBM / LSN Metadata]:  %02X %02X %02X %02X %02X %02X %02X %02X\n",
               spare_buf[base+0], spare_buf[base+1], spare_buf[base+2], spare_buf[base+3],
               spare_buf[base+4], spare_buf[base+5], spare_buf[base+6], spare_buf[base+7]);
        printf("    Bytes 8..10  [Main ECC (24-bit)]:   %02X %02X %02X ",
               spare_buf[base+8], spare_buf[base+9], spare_buf[base+10]);
        if (spare_buf[base+8] == 0xFF && spare_buf[base+9] == 0xFF && spare_buf[base+10] == 0xFF) {
            printf("<-- WARNING: ALL 0xFF (ECC NOT GENERATED!)\n");
        } else {
            printf("<-- OK (Hardware Parity Generated!)\n");
        }

        printf("    Bytes 11..12 [Spare ECC (16-bit)]:  %02X %02X ", spare_buf[base+11], spare_buf[base+12]);
        if (spare_buf[base+11] == 0xFF && spare_buf[base+12] == 0xFF) {
            printf("<-- WARNING: ALL 0xFF (ECC NOT GENERATED!)\n");
        } else {
            printf("<-- OK (Hardware Parity Generated!)\n");
        }

        printf("    Bytes 13..15 [Status/Reserved]:     %02X %02X %02X\n",
               spare_buf[base+13], spare_buf[base+14], spare_buf[base+15]);

        if (spare_buf[base+8] != 0xFF || spare_buf[base+9] != 0xFF || spare_buf[base+10] != 0xFF) {
            ecc_ok_sectors++;
        }
        printf("\n");
    }

    if (ecc_ok_sectors != 4) {
        fprintf(stderr, "[-] HARDWARE ECC VERIFICATION FAILED (valid sectors=%d/4)!\n", ecc_ok_sectors);
        return -4;
    }

    printf("[+] ============================================================================\n");
    printf("[+] SUCCESS: OneNAND Hardware ECC Engine is OPERATIONAL on physical chip!\n");
    printf("[+] Parity bytes across all 4 sectors were automatically written by controller.\n");
    printf("[+] Block 0 written with this driver will satisfy Silicon Boot ROM ECC checks.\n");
    printf("[+] ============================================================================\n");

    return 0;
}

int flasher_ofls_reset(flasher_session_t *s) {
    /* OFLS_CMD_RESET only makes the RAM agent detach USB and stop; it does NOT
     * reboot the phone. Do not claim otherwise. */
    int acked = 0;
    if (s && s->transport && s->ofls_hello_done) {
        ofls4_resp_t resp;
        if (ofls4_transact(s, OFLS4_CMD_RESET, 0U, 0U, 0U, 0U, 1000, false, &resp) == 0 &&
            resp.status == OFLS4_OK) {
            acked = 1;
        }
    }
    g_active_ofls_session = NULL;
    if (s) {
        s->ofls_hello_done = false;
        s->ofls_session = 0U;
    }
    if (acked) {
        printf("[*] RAM agent stopped. Power-cycle the phone to boot it.\n");
    } else {
        printf("[!] No reset ACK from RAM agent. Power-cycle the phone to boot it.\n");
    }
    return 0;
}

int flasher_get_boot_flag(flasher_session_t *s, uint32_t *flag_out) {
    if (!s || !flag_out) return -1;
    uint8_t page_buf[ONENAND_PAGE_SIZE];
    int rc = flasher_ofls_read_page(s, ONENAND_BOOT_FLAG_BLOCK, ONENAND_BOOT_FLAG_PAGE, page_buf, sizeof(page_buf));
    if (rc != 0 && rc != 5) {
        fprintf(stderr, "[-] Failed to read Boot Flag page (Block %u, Page %u, rc=%d)\n",
                ONENAND_BOOT_FLAG_BLOCK, ONENAND_BOOT_FLAG_PAGE, rc);
        return -1;
    }
    uint32_t val = (uint32_t)page_buf[ONENAND_BOOT_FLAG_OFFSET] |
                   ((uint32_t)page_buf[ONENAND_BOOT_FLAG_OFFSET + 1] << 8) |
                   ((uint32_t)page_buf[ONENAND_BOOT_FLAG_OFFSET + 2] << 16) |
                   ((uint32_t)page_buf[ONENAND_BOOT_FLAG_OFFSET + 3] << 24);
    *flag_out = val;
    return 0;
}

int flasher_set_boot_flag(flasher_session_t *s, uint32_t flag_val) {
    if (!s) return -1;
    printf("[*] Updating Boot Status Flag in Block %u to 0x%08X...\n", ONENAND_BOOT_FLAG_BLOCK, flag_val);
    uint8_t *block_buf = malloc(ONENAND_BLOCK_SIZE);
    if (!block_buf) return -ENOMEM;

    /* 1. Read all 64 pages of Block 995 */
    printf("[*] Reading existing %u pages of Block %u...\n", ONENAND_PAGES_PER_BLOCK, ONENAND_BOOT_FLAG_BLOCK);
    for (uint32_t p = 0; p < ONENAND_PAGES_PER_BLOCK; p++) {
        int rc = flasher_ofls_read_page(s, ONENAND_BOOT_FLAG_BLOCK, p, block_buf + p * ONENAND_PAGE_SIZE, ONENAND_PAGE_SIZE);
        if (rc != 0 && rc != 5) {
            fprintf(stderr, "[-] Failed reading Block %u Page %u (rc=%d)\n", ONENAND_BOOT_FLAG_BLOCK, p, rc);
            free(block_buf);
            return -1;
        }
    }

    /* 2. Update flag_val at offset 0x7FC of Page 63 */
    uint32_t flag_off = ONENAND_BOOT_FLAG_PAGE * ONENAND_PAGE_SIZE + ONENAND_BOOT_FLAG_OFFSET;
    block_buf[flag_off + 0] = (uint8_t)(flag_val & 0xFF);
    block_buf[flag_off + 1] = (uint8_t)((flag_val >> 8) & 0xFF);
    block_buf[flag_off + 2] = (uint8_t)((flag_val >> 16) & 0xFF);
    block_buf[flag_off + 3] = (uint8_t)((flag_val >> 24) & 0xFF);

    /* 3. Erase Block 995 */
    printf("[*] Erasing Block %u...\n", ONENAND_BOOT_FLAG_BLOCK);
    int rc = flasher_ofls_erase(s, ONENAND_BOOT_FLAG_BLOCK, 1);
    if (rc != 0) {
        fprintf(stderr, "[-] Failed to erase Block %u (rc=%d)\n", ONENAND_BOOT_FLAG_BLOCK, rc);
        free(block_buf);
        return -1;
    }

    /* 4. Write back pages: skip all-0xFF pages 0..62, always write Page 63 */
    printf("[*] Writing back Block %u pages...\n", ONENAND_BOOT_FLAG_BLOCK);
    for (uint32_t p = 0; p < ONENAND_PAGES_PER_BLOCK; p++) {
        const uint8_t *pdata = block_buf + p * ONENAND_PAGE_SIZE;
        bool has_data = (p == ONENAND_BOOT_FLAG_PAGE);
        if (!has_data) {
            for (size_t i = 0; i < ONENAND_PAGE_SIZE; i++) {
                if (pdata[i] != 0xFF) { has_data = true; break; }
            }
        }
        if (has_data) {
            rc = flasher_ofls_write_page(s, ONENAND_BOOT_FLAG_BLOCK, p, pdata, ONENAND_PAGE_SIZE);
            if (rc != 0) {
                fprintf(stderr, "[-] Failed to write back Block %u Page %u (rc=%d)\n", ONENAND_BOOT_FLAG_BLOCK, p, rc);
                free(block_buf);
                return -1;
            }
        }
    }
    free(block_buf);

    /* 5. Verify read-back */
    uint32_t verified = 0xFFFFFFFF;
    if (flasher_get_boot_flag(s, &verified) != 0 || verified != flag_val) {
        fprintf(stderr, "[-] Boot flag verification failed: expected 0x%08X, got 0x%08X\n", flag_val, verified);
        return -1;
    }
    printf("[+] Boot Status Flag in Block %u successfully set to 0x%08X!\n", ONENAND_BOOT_FLAG_BLOCK, flag_val);
    return 0;
}

/* A BSR/PSI payload carries the silicon Boot ROM magic "liHU" at offset +4.
 * Such an image belongs ONLY in Block 0. Writing it into CODE/CSC/IFS destroys
 * the first block of that partition (observed: PSI written to CODE Block 10). */
static bool payload_has_bsr_magic(const uint8_t *data, size_t len) {
    return data != NULL && len >= 8 && memcmp(data + 4, "liHU", 4) == 0;
}

/* Detect a PSI/BSR .fls container before treating it as a partition image.
 * Vendor PSI containers are named "*_psi.fls" and their IMAGE_DATA body starts
 * with a BSR header. This must never be routed to the CODE partition. */
static bool fls_is_psi_container(fls_file_t *fls, const char *path) {
    if (path && (strstr(path, "psi") || strstr(path, "PSI"))) {
        return true;
    }
    if (!fls) return false;

    const fls_chunk_info_t *c = fls_find_chunk(fls, FLS_TAG_IMAGE_DATA);
    if (c) {
        size_t n = 0;
        const uint8_t *data = fls_get_image_data(fls, c, &n);
        /* A Block-0-sized image carrying the BSR magic.
         * BSY.fls also starts with a BSR chunk, but it is multi-megabyte, so the
         * size check keeps it out of this path. Do NOT probe Tag 18 here: the
         * NVM/RPSI chunk in every container also begins with a BSR-like header. */
        if (n > 0 && n <= ONENAND_BLOCK_SIZE && payload_has_bsr_magic(data, n)) {
            return true;
        }
    }
    return false;
}

int flasher_flash_binary_to_partition(flasher_session_t *s, const char *bin_path, uint32_t start_block, uint32_t max_blocks, const char *label) {
    if (!s || !bin_path || access(bin_path, R_OK) != 0) {
        fprintf(stderr, "[-] Cannot access %s file: %s (%s)\n", label, bin_path ? bin_path : "<null>", strerror(errno));
        return -1;
    }

    FILE *f = fopen(bin_path, "rb");
    if (!f) {
        fprintf(stderr, "[-] Failed to open %s: %s\n", bin_path, strerror(errno));
        return -1;
    }

    fseek(f, 0, SEEK_END);
    long file_sz = ftell(f);
    rewind(f);

    if (file_sz <= 0) {
        fprintf(stderr, "[-] %s file %s is empty\n", label, bin_path);
        fclose(f);
        return -1;
    }

    uint8_t probe[8];
    size_t probe_n = fread(probe, 1, sizeof(probe), f);
    rewind(f);

    /* A .fls/.dffs container is not a raw partition image. Writing one here
     * would copy its header/28-byte subheader as if it were partition data. */
    if (probe_n >= 8) {
        uint32_t tag0 = (uint32_t)probe[0] | ((uint32_t)probe[1] << 8) |
                        ((uint32_t)probe[2] << 16) | ((uint32_t)probe[3] << 24);
        uint32_t len0 = (uint32_t)probe[4] | ((uint32_t)probe[5] << 8) |
                        ((uint32_t)probe[6] << 16) | ((uint32_t)probe[7] << 24);
        if (tag0 == FLS_TAG_FILE_HDR && len0 >= 12) {
            fprintf(stderr, "[-] ERROR: %s is an FLS/DFFS container, not a raw partition image.\n", bin_path);
            fprintf(stderr, "[-] Use --fls / --cds / --dffs for containers, or a raw partition dump here.\n");
            fclose(f);
            return -1;
        }
    }

    /* Refuse to program a Block-0-sized BSR/PSI image into a data partition. */
    if (start_block != ONENAND_PART_BSR_START && payload_has_bsr_magic(probe, probe_n) &&
        file_sz <= (long)ONENAND_BLOCK_SIZE) {
        fprintf(stderr, "[-] ERROR: %s starts with a BSR/PSI header ('liHU' at +4).\n", bin_path);
        fprintf(stderr, "[-] Refusing to write it into partition [%s] at Block %u (would corrupt it).\n",
                label, start_block);
        fprintf(stderr, "[-] Use flash-psi (-i/--psi <file>) to program this image into Block 0.\n");
        fclose(f);
        return -1;
    }

    uint32_t blocks_needed = (uint32_t)((file_sz + ONENAND_BLOCK_SIZE - 1) / ONENAND_BLOCK_SIZE);
    if (blocks_needed > max_blocks) {
        fprintf(stderr, "[-] ERROR: File %s (%ld bytes, %u blocks) exceeds partition capacity (%u blocks)!\n",
                bin_path, file_sz, blocks_needed, max_blocks);
        fclose(f);
        return -1;
    }

    /* Check NVRAM safety */
    if (start_block >= ONENAND_PROTECTED_BLOCK_START || (start_block + blocks_needed) > ONENAND_PROTECTED_BLOCK_START) {
        if (!s->config.force_dangerous_erase) {
            fprintf(stderr, "[-] ERROR: Partition write targets protected NVRAM calibration area (978..1023)!\n");
            fclose(f);
            return -EPERM;
        }
    }

    printf("\n[*] Flashing Partition [%s] from: %s\n", label, bin_path);
    printf("    Target Range: Blocks %u .. %u (%u blocks, %ld bytes)\n",
           start_block, start_block + blocks_needed - 1, blocks_needed, file_sz);

    /* 1. Erase target partition blocks */
    printf("[*] Erasing %u block(s) for partition [%s]...\n", blocks_needed, label);
    if (flasher_ofls_erase(s, start_block, blocks_needed) != 0) {
        fprintf(stderr, "[-] Failed to erase blocks for [%s]\n", label);
        fclose(f);
        return -1;
    }

    /* 2. Program pages */
    uint8_t block_buf[ONENAND_BLOCK_SIZE];
    uint32_t total_pages = (uint32_t)((file_sz + ONENAND_PAGE_SIZE - 1) / ONENAND_PAGE_SIZE);
    uint32_t pages_done = 0;

    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    for (uint32_t b = 0; b < blocks_needed; b++) {
        uint32_t blk = start_block + b;
        uint32_t remaining = total_pages - pages_done;
        uint32_t count = (remaining > ONENAND_PAGES_PER_BLOCK) ? ONENAND_PAGES_PER_BLOCK : remaining;
        if (count == 0) break;

        memset(block_buf, 0xFF, (size_t)count * ONENAND_PAGE_SIZE);
        for (uint32_t p = 0; p < count; p++) {
            size_t nread = fread(block_buf + (size_t)p * ONENAND_PAGE_SIZE, 1, ONENAND_PAGE_SIZE, f);
            if (nread == 0 && ferror(f)) {
                fprintf(stderr, "\n[-] Read error reading %s at block %u, page %u\n", bin_path, blk, p);
                fclose(f);
                return -1;
            }
        }

        if (flasher_ofls_write_pages_sparse(s, blk, 0, count, block_buf, false) != 0) { /* target blocks were just erased */
            fprintf(stderr, "\n[-] Write failed at Block %u (%u pages)\n", blk, count);
            fclose(f);
            return -1;
        }

        pages_done += count;
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
        double speed_kb = (elapsed > 0.05) ? (((size_t)pages_done * 2) / elapsed) : 0.0;
        int pct = (int)((pages_done * 100ULL) / total_pages);
        printf("\r[*] [%s] Progress: %3d%% (%u / %u pages, Block %u, %.1f KB/s)   ",
               label, pct, pages_done, total_pages, blk, speed_kb);
        fflush(stdout);
    }

    fclose(f);
    printf("\n[+] Partition [%s] flashed successfully! (%u pages written)\n", label, pages_done);
    return 0;
}

int flasher_flash_psi_buf(flasher_session_t *s, const uint8_t *payload, size_t payload_len, const char *label) {
    if (!s || !payload || payload_len == 0) return -1;

    if (payload_len < 512 || memcmp(&payload[4], "liHU", 4) != 0) {
        fprintf(stderr, "[-] Error: Invalid BSR header in %s (missing 'liHU' at +0x04)\n",
                label ? label : "PSI");
        return -1;
    }
    uint32_t hdr_xor = 0;
    for (int i = 0; i < 127; i++) {
        uint32_t w = 0;
        memcpy(&w, &payload[i * 4], 4);
        hdr_xor ^= w;
    }
    uint32_t hdr_csum = 0;
    memcpy(&hdr_csum, &payload[0x1FC], 4);
    if (hdr_xor != hdr_csum) {
        fprintf(stderr, "[-] Error: Invalid BSR XOR-32 checksum in %s (got 0x%08X, expected 0x%08X)\n",
                label ? label : "PSI", hdr_csum, hdr_xor);
        return -1;
    }

    if (payload_len > ONENAND_BLOCK_SIZE) {
        fprintf(stderr, "[-] Error: PSI payload size (%zu bytes) exceeds Block 0 capacity (%u bytes)\n",
                payload_len, ONENAND_BLOCK_SIZE);
        return -1;
    }

    printf("\n================================================================================\n");
    printf("[*] Flashing Primary Stage Initializer (PSI / BSR) -> Block 0: %s (%zu bytes)\n",
           label ? label : "buffer", payload_len);
    printf("================================================================================\n");

    fls_file_t *fls = NULL;
    uint8_t *raw_buf = NULL;

    /* Check if payload is already in physical flash format (0x200..0x7FF are all 0xFF) */
    bool is_already_padded = false;
    if (payload_len >= ONENAND_PAGE_SIZE) {
        is_already_padded = true;
        for (size_t i = 0x200; i < 0x800; i++) {
            if (payload[i] != 0xFF) {
                is_already_padded = false;
                break;
            }
        }
    }

    uint32_t total_pages;
    if (is_already_padded) {
        total_pages = (uint32_t)((payload_len + ONENAND_PAGE_SIZE - 1) / ONENAND_PAGE_SIZE);
        printf("[*] PSI Payload: %zu bytes (Pre-padded physical Block 0 layout, %u pages)\n", payload_len, total_pages);
    } else {
        total_pages = 1;
        if (payload_len > 512) {
            total_pages += (uint32_t)((payload_len - 512 + ONENAND_PAGE_SIZE - 1) / ONENAND_PAGE_SIZE);
        }
        printf("[*] PSI Payload: %zu bytes (Unpadded -> applying EBL FUN_60018d9c 0x600 shift: Page 0 = 512 B header, Pages 1..%u = %zu B code)\n",
               payload_len, total_pages - 1, payload_len > 512 ? (payload_len - 512) : 0);
    }

    if (total_pages > ONENAND_PAGES_PER_BLOCK) {
        total_pages = ONENAND_PAGES_PER_BLOCK;
    }

    /* 1. Erase Block 0 (ONENAND_PART_BSR_START = 0, count = 1) */
    printf("[*] Erasing OneNAND Block 0 (BSR)...\n");
    if (flasher_ofls_erase(s, ONENAND_PART_BSR_START, 1) != 0) {
        fprintf(stderr, "[-] Failed to erase Block 0\n");
        if (fls) fls_close(fls);
        if (raw_buf) free(raw_buf);
        return -1;
    }

    /* 2. Program pages in Block 0 with 0xFF padding.
       The BSR header lives at offset 0x0000 (512 bytes), and the PSI code
       payload starts at offset 0x0200 within Block 0. Write the BSR at 0x0000
       and the PSI payload at 0x0200, exactly as the stock firmware does. */
    uint8_t page_buf[ONENAND_PAGE_SIZE];
    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    for (uint32_t p = 0; p < total_pages; p++) {
        memset(page_buf, 0xFF, sizeof(page_buf));

        if (is_already_padded) {
            size_t offset = (size_t)p * ONENAND_PAGE_SIZE;
            if (offset < payload_len) {
                size_t copy_sz = payload_len - offset;
                if (copy_sz > ONENAND_PAGE_SIZE) copy_sz = ONENAND_PAGE_SIZE;
                memcpy(page_buf, payload + offset, copy_sz);
            }
        } else {
            /* Page 0 = BSR header (first 512 bytes of payload).
               Pages 1..N = PSI code (payload + 512 onward). */
            if (p == 0) {
                size_t copy_sz = payload_len < 512 ? payload_len : 512;
                memcpy(page_buf, payload, copy_sz);
            } else {
                size_t offset = 512 + (size_t)(p - 1) * ONENAND_PAGE_SIZE;
                if (offset < payload_len) {
                    size_t copy_sz = payload_len - offset;
                    if (copy_sz > ONENAND_PAGE_SIZE) copy_sz = ONENAND_PAGE_SIZE;
                    memcpy(page_buf, payload + offset, copy_sz);
                }
            }
        }

        if (p == 0) {
            /* Verify and enforce valid XOR-32 checksum in word 127 (0x1FC) */
            if (memcmp(&page_buf[4], "liHU", 4) == 0) {
                uint32_t xor_sum = 0;
                const uint32_t *dw = (const uint32_t *)page_buf;
                for (int i = 0; i < 127; i++) {
                    xor_sum ^= dw[i];
                }
                uint32_t curr_csum = dw[127];
                if (curr_csum != xor_sum) {
                    printf("\n[*] Auto-correcting BSR header XOR-32: 0x%08X -> 0x%08X\n", curr_csum, xor_sum);
                    uint32_t *dw_mut = (uint32_t *)page_buf;
                    dw_mut[127] = xor_sum;
                }
            }
        }

        if (flasher_ofls_write_page(s, ONENAND_PART_BSR_START, p, page_buf, sizeof(page_buf)) != 0) {
            fprintf(stderr, "\n[-] PSI write failed at Block 0, Page %u (page %u / %u)\n",
                    p, p + 1, total_pages);
            if (fls) fls_close(fls);
            if (raw_buf) free(raw_buf);
            return -1;
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
        double speed_kb = (elapsed > 0.05) ? (((size_t)(p + 1) * 2) / elapsed) : 0.0;
        int pct = (int)(((p + 1) * 100ULL) / total_pages);
        printf("\r[*] [PSI] Progress: %3d%% (%u / %u pages, Block 0 Page %u, %.1f KB/s)   ",
               pct, p + 1, total_pages, p, speed_kb);
        fflush(stdout);
    }

    printf("\n[+] PSI (Block 0) flashed successfully! (%u pages written)\n", total_pages);

    /* 3. Readback and verify Block 0 Page 0 and Page 1 from OneNAND */
    printf("[*] Verifying Block 0 on-chip readback...\n");
    uint8_t read_page0[ONENAND_PAGE_SIZE];
    uint8_t read_page1[ONENAND_PAGE_SIZE];
    bool verify_ok = true;

    if (flasher_ofls_read_page(s, ONENAND_PART_BSR_START, 0, read_page0, sizeof(read_page0)) == 0) {
        uint32_t magic = *(uint32_t *)&read_page0[4];
        uint32_t csum = *(uint32_t *)&read_page0[0x1FC];
        uint32_t calc_xor = 0;
        const uint32_t *dw = (const uint32_t *)read_page0;
        for (int i = 0; i < 127; i++) calc_xor ^= dw[i];

        printf("[+] Readback Block 0 Page 0: Magic='%c%c%c%c' (0x%08X), Checksum=0x%08X (Calculated=0x%08X)\n",
               read_page0[4], read_page0[5], read_page0[6], read_page0[7], magic, csum, calc_xor);
        if (memcmp(&read_page0[4], "liHU", 4) != 0 || csum != calc_xor) {
            fprintf(stderr, "[-] VERIFICATION FAILED on Block 0 Page 0!\n");
            verify_ok = false;
        }
    } else {
        fprintf(stderr, "[-] Warning: Failed to read back Block 0 Page 0\n");
        verify_ok = false;
    }

    if (total_pages > 1) {
        if (flasher_ofls_read_page(s, ONENAND_PART_BSR_START, 1, read_page1, sizeof(read_page1)) == 0) {
            uint32_t op0 = *(uint32_t *)&read_page1[0];
            uint32_t op1 = *(uint32_t *)&read_page1[4];
            printf("[+] Readback Block 0 Page 1: Opcode0=0x%08X, Opcode1=0x%08X\n", op0, op1);
        } else {
            fprintf(stderr, "[-] Warning: Failed to read back Block 0 Page 1\n");
            verify_ok = false;
        }
    }

    if (verify_ok) {
        printf("[+] Block 0 verification PASSED! Hardware will boot into Page 1 at 0x00090200.\n");
    }

    if (fls) fls_close(fls);
    if (raw_buf) free(raw_buf);

    /* Reset Boot Status Flag in Block 995 to 0x00000000 per factory EBL algorithm */
    if (flasher_set_boot_flag(s, 0x00000000) != 0) {
        fprintf(stderr, "[!] Warning: Failed to reset Boot Status Flag in Block %u\n", ONENAND_BOOT_FLAG_BLOCK);
    }

    return 0;
}

int flasher_flash_psi(flasher_session_t *s, const char *psi_path) {
    if (!s) return -1;

    if (!psi_path || !psi_path[0] || strcmp(psi_path, "builtin") == 0) {
        return flasher_flash_psi_buf(s, open_psi_packed_binary, open_psi_packed_size,
                                     "builtin open_psi_packed.bin");
    }

    if (access(psi_path, R_OK) != 0) {
        fprintf(stderr, "[-] Cannot access PSI container: %s (%s)\n", psi_path, strerror(errno));
        return -1;
    }

    const uint8_t *payload = NULL;
    size_t payload_len = 0;
    uint8_t *raw_buf = NULL;
    fls_file_t *fls = fls_open(psi_path);

    if (fls) {
        const fls_chunk_info_t *c = fls_find_chunk(fls, FLS_TAG_IMAGE_DATA);
        if (c) {
            payload = fls_get_image_data(fls, c, &payload_len);
        }
    }

    if (!payload || payload_len == 0) {
        FILE *f = fopen(psi_path, "rb");
        if (f) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            rewind(f);
            if (sz > 0 && sz <= (long)ONENAND_BLOCK_SIZE) {
                raw_buf = (uint8_t *)malloc((size_t)sz);
                if (raw_buf && fread(raw_buf, 1, (size_t)sz, f) == (size_t)sz) {
                    payload = raw_buf;
                    payload_len = (size_t)sz;
                }
            }
            fclose(f);
        }
    }

    int rc = -1;
    if (!payload || payload_len == 0) {
        fprintf(stderr, "[-] Error: Failed to extract psi_flash payload from %s\n", psi_path);
    } else {
        rc = flasher_flash_psi_buf(s, payload, payload_len, psi_path);
    }

    if (fls) fls_close(fls);
    if (raw_buf) free(raw_buf);
    return rc;
}

int flasher_flash_slb(flasher_session_t *s, const char *slb_path) {
    if (!s || !slb_path || access(slb_path, R_OK) != 0) {
        fprintf(stderr, "[-] Cannot access SLB container: %s (%s)\n", slb_path ? slb_path : "<null>", strerror(errno));
        return -1;
    }

    printf("\n================================================================================\n");
    printf("[*] Flashing Second Level Bootloader (SLB): %s\n", slb_path);
    printf("================================================================================\n");

    fls_file_t *fls = fls_open(slb_path);
    if (!fls) {
        fprintf(stderr, "[-] Failed to open SLB container: %s\n", slb_path);
        return -1;
    }

    const fls_chunk_info_t *c = fls_find_chunk(fls, FLS_TAG_IMAGE_DATA);
    if (!c) {
        fprintf(stderr, "[-] No IMAGE_DATA chunk (Tag 12) found in SLB container %s\n", slb_path);
        fls_close(fls);
        return -1;
    }

    size_t payload_len = 0;
    const uint8_t *payload = fls_get_image_data(fls, c, &payload_len);
    if (!payload || payload_len == 0) {
        fprintf(stderr, "[-] Failed to extract SLB payload from %s\n", slb_path);
        fls_close(fls);
        return -1;
    }

    /* SLB partition layout (verified against the working dump):
     *   offset 0x0000..0x0FFF : partition header / metadata (must be preserved)
     *   offset 0x1000..       : SLB code body from Tag 12 */
    const size_t slb_hdr_size = 0x1000;
    uint8_t slb_hdr[0x1000];
    bool have_hdr = true;
    for (uint32_t hp = 0; hp < (uint32_t)(slb_hdr_size / ONENAND_PAGE_SIZE); hp++) {
        if (flasher_ofls_read_page(s, ONENAND_PART_EBL_START, hp,
                                   slb_hdr + hp * ONENAND_PAGE_SIZE,
                                   ONENAND_PAGE_SIZE) != 0) {
            have_hdr = false;
        }
    }
    if (!have_hdr) {
        fprintf(stderr, "[!] Warning: failed to read SLB header (Block 2, pages 0..1); writing blank header.\n");
        memset(slb_hdr, 0xFF, sizeof(slb_hdr));
    }

    /* 1. Calculate blocks needed: ceil((header + payload) / ONENAND_BLOCK_SIZE) */
    size_t total_bytes = slb_hdr_size + payload_len;
    uint32_t blocks_needed = (uint32_t)((total_bytes + ONENAND_BLOCK_SIZE - 1) / ONENAND_BLOCK_SIZE);
    uint32_t start_block = ONENAND_PART_EBL_START; /* Block 2 */

    if (blocks_needed > ONENAND_PART_EBL_BLOCKS) {
        fprintf(stderr, "[-] Error: SLB size (%zu bytes, %u blocks) exceeds partition capacity (%u blocks)\n",
                total_bytes, blocks_needed, ONENAND_PART_EBL_BLOCKS);
        fls_close(fls);
        return -1;
    }

    printf("[*] SLB Payload: %zu bytes, header: %zu bytes (%u blocks needed: Blocks %u .. %u)\n",
           payload_len, slb_hdr_size, blocks_needed, start_block, start_block + blocks_needed - 1);

    /* 2. Erase target blocks (for SLB: Blocks 2, 3, 4) */
    printf("[*] Erasing %u block(s) for SLB (Blocks %u .. %u)...\n",
           blocks_needed, start_block, start_block + blocks_needed - 1);
    if (flasher_ofls_erase(s, start_block, blocks_needed) != 0) {
        fprintf(stderr, "[-] Failed to erase SLB blocks (%u .. %u)\n",
                start_block, start_block + blocks_needed - 1);
        fls_close(fls);
        return -1;
    }

    /* 3. Program pages: preserved header, then the SLB body at 0x1000 */
    uint32_t total_pages = (uint32_t)((total_bytes + ONENAND_PAGE_SIZE - 1) / ONENAND_PAGE_SIZE);

    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    uint8_t block_buf[ONENAND_BLOCK_SIZE];
    for (uint32_t pages_done = 0; pages_done < total_pages; ) {
        uint32_t blk = start_block + (pages_done / ONENAND_PAGES_PER_BLOCK);
        uint32_t remaining = total_pages - pages_done;
        uint32_t count = (remaining > ONENAND_PAGES_PER_BLOCK) ? ONENAND_PAGES_PER_BLOCK : remaining;

        for (uint32_t i = 0; i < count; i++) {
            uint8_t *dst = block_buf + (size_t)i * ONENAND_PAGE_SIZE;
            size_t offset = (size_t)(pages_done + i) * ONENAND_PAGE_SIZE;
            memset(dst, 0xFF, ONENAND_PAGE_SIZE);

            if (offset < slb_hdr_size) {
                size_t copy_sz = slb_hdr_size - offset;
                if (copy_sz > ONENAND_PAGE_SIZE) copy_sz = ONENAND_PAGE_SIZE;
                memcpy(dst, slb_hdr + offset, copy_sz);
            } else {
                size_t poff = offset - slb_hdr_size;
                if (poff < payload_len) {
                    size_t copy_sz = payload_len - poff;
                    if (copy_sz > ONENAND_PAGE_SIZE) copy_sz = ONENAND_PAGE_SIZE;
                    memcpy(dst, payload + poff, copy_sz);
                }
            }
        }

        if (flasher_ofls_write_pages(s, blk, 0, count, block_buf) != 0) {
            fprintf(stderr, "\n[-] SLB write failed at Block %u (%u pages, page %u / %u)\n",
                    blk, count, pages_done + 1, total_pages);
            fls_close(fls);
            return -1;
        }
        pages_done += count;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
        double speed_kb = (elapsed > 0.05) ? (((size_t)pages_done * 2) / elapsed) : 0.0;
        int pct = (int)((pages_done * 100ULL) / total_pages);
        printf("\r[*] [SLB] Progress: %3d%% (%u / %u pages, Block %u, %.1f KB/s)   ",
               pct, pages_done, total_pages, blk, speed_kb);
        fflush(stdout);
    }

    printf("\n[+] Second Level Bootloader (SLB) successfully written! (%u pages across %u blocks)\n",
           total_pages, blocks_needed);

    fls_close(fls);
    return 0;
}

/* Partition writer for layouts with a header and aligned payloads:
 *
 *   CODE (Blocks 10..331): 0x1000-byte header, then Tag 12 payloads starting
 *     at 0x1000, each aligned to the next 0x1000 boundary. BSY.fls carries
 *     two chunks (boot ~6.5 MB + system ~30 MB).
 *   CSC  (Blocks 332..339): 0x800-byte header, then the CDS payload at 0x800.
 *
 * The header is read from the live partition. A valid header is preserved; an
 * empty or foreign one is written back as 0xFF. */
static int flasher_flash_layout_container(flasher_session_t *s, fls_file_t *fls,
                                                const fls_chunk_info_t **chunks, size_t n_chunks,
                                                uint32_t start_block, uint32_t max_blocks,
                                                size_t hdr_size, size_t align,
                                                const char *label) {
    uint8_t hdr[0x1000];
    bool header_read = true;

    if (hdr_size == 0 || hdr_size > sizeof(hdr) ||
        (hdr_size % ONENAND_PAGE_SIZE) != 0 || align == 0) {
        fprintf(stderr, "[-] Internal error: bad layout for [%s]\n", label);
        return -1;
    }

    for (uint32_t hp = 0; hp < (uint32_t)(hdr_size / ONENAND_PAGE_SIZE); hp++) {
        int rc = flasher_ofls_read_page(s, start_block, hp,
                                        hdr + hp * ONENAND_PAGE_SIZE,
                                        ONENAND_PAGE_SIZE);
        if (rc != 0 && rc != 5) header_read = false;
    }
    if (!header_read) {
        fprintf(stderr, "[-] Cannot read %s header (Block %u).\n", label, start_block);
        return -1;
    }

    const uint8_t *ptrs[32];
    size_t lens[32];
    size_t offs[32];
    size_t total = hdr_size;

    if (n_chunks > 32) n_chunks = 32;

    for (size_t i = 0; i < n_chunks; i++) {
        ptrs[i] = fls_get_image_data(fls, chunks[i], &lens[i]);
        if (!ptrs[i] || lens[i] == 0) {
            fprintf(stderr, "[-] Chunk %zu in %s container is empty\n", i + 1, label);
            return -1;
        }
        offs[i] = total;
        total = (total + lens[i] + align - 1) & ~(align - 1);
    }

    /* Preserve a valid header; an erased or foreign one is written back as 0xFF
     * and does not block a stock-firmware restore. */
    bool keep_hdr = true;
    bool header_erased = true;
    for (size_t i = 0; i < hdr_size; i++) {
        if (hdr[i] != 0xFF) { header_erased = false; break; }
    }
    if (header_erased) {
        keep_hdr = false;
    } else if (n_chunks > 0 && lens[0] >= hdr_size &&
               memcmp(hdr, ptrs[0], hdr_size) == 0) {
        keep_hdr = false;
    }
    if (!keep_hdr) {
        printf("[*] %s header at Block %u is empty or foreign; writing 0xFF in the header area.\n",
               label, start_block);
        memset(hdr, 0xFF, hdr_size);
    }

    uint32_t blocks_needed = (uint32_t)((total + ONENAND_BLOCK_SIZE - 1) / ONENAND_BLOCK_SIZE);
    if (blocks_needed > max_blocks) {
        fprintf(stderr, "[-] Error: %s image (%zu bytes, %u blocks) exceeds partition capacity (%u blocks)\n",
                label, total, blocks_needed, max_blocks);
        return -1;
    }

    printf("[*] %s layout: %zu-byte header, %zu chunk(s), %zu bytes total (%u blocks: Blocks %u .. %u)\n",
           label, hdr_size, n_chunks, total, blocks_needed,
           start_block, start_block + blocks_needed - 1);

    printf("[*] Erasing %u block(s) for %s (Blocks %u .. %u)...\n",
           blocks_needed, label, start_block, start_block + blocks_needed - 1);
    if (flasher_ofls_erase(s, start_block, blocks_needed) != 0) {
        fprintf(stderr, "[-] Failed to erase %s blocks\n", label);
        return -1;
    }

    uint32_t total_pages = (uint32_t)((total + ONENAND_PAGE_SIZE - 1) / ONENAND_PAGE_SIZE);
    uint8_t block_buf[ONENAND_BLOCK_SIZE];

    struct timespec start_time;
    clock_gettime(CLOCK_MONOTONIC, &start_time);

    for (uint32_t pages_done = 0; pages_done < total_pages; ) {
        uint32_t blk = start_block + (pages_done / ONENAND_PAGES_PER_BLOCK);
        uint32_t remaining = total_pages - pages_done;
        uint32_t count = (remaining > ONENAND_PAGES_PER_BLOCK) ? ONENAND_PAGES_PER_BLOCK : remaining;

        for (uint32_t pi = 0; pi < count; pi++) {
            uint8_t *dst = block_buf + (size_t)pi * ONENAND_PAGE_SIZE;
            size_t v = (size_t)(pages_done + pi) * ONENAND_PAGE_SIZE;
            memset(dst, 0xFF, ONENAND_PAGE_SIZE);

            if (v < hdr_size) {
                size_t n = hdr_size - v;
                if (n > ONENAND_PAGE_SIZE) n = ONENAND_PAGE_SIZE;
                memcpy(dst, hdr + v, n);
            } else {
                for (size_t i = 0; i < n_chunks; i++) {
                    if (v >= offs[i] && v < offs[i] + lens[i]) {
                        size_t rel = v - offs[i];
                        size_t n = lens[i] - rel;
                        if (n > ONENAND_PAGE_SIZE) n = ONENAND_PAGE_SIZE;
                        memcpy(dst, ptrs[i] + rel, n);
                        break;
                    }
                }
            }
        }

        if (flasher_ofls_write_pages(s, blk, 0, count, block_buf) != 0) {
            fprintf(stderr, "\n[-] %s write failed at Block %u (%u pages, page %u / %u)\n",
                    label, blk, count, pages_done + 1, total_pages);
            return -1;
        }
        pages_done += count;

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        double elapsed = (now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
        double speed_kb = (elapsed > 0.05) ? (((size_t)pages_done * 2) / elapsed) : 0.0;
        int pct = (int)((pages_done * 100ULL) / total_pages);
        printf("\r[*] [%s] Progress: %3d%% (%u / %u pages, Block %u, %.1f KB/s)   ",
               label, pct, pages_done, total_pages, blk, speed_kb);
        fflush(stdout);
    }

    printf("\n[+] %s partition flashed successfully! (%u pages across %u blocks)\n",
           label, total_pages, blocks_needed);
    return 0;
}

/* Map a file name to its partition. Shared by the container path and by the
 * raw-image fallback so a non-FLS .dffs/IFS image never lands in CODE. */
static void flasher_partition_for_path(const char *path, uint32_t *start_block,
                                       uint32_t *max_blocks, const char **label) {
    if (strstr(path, "dffs") || strstr(path, "DFFS") ||
        strstr(path, "ifs") || strstr(path, "IFS")) {
        *start_block = ONENAND_PART_IFS_START;
        *max_blocks  = ONENAND_PART_IFS_BLOCKS;
        *label       = "IFS/DFFS";
    } else if (strstr(path, "cds") || strstr(path, "CDS") ||
               strstr(path, "csc") || strstr(path, "CSC")) {
        *start_block = ONENAND_PART_CSC_START;
        *max_blocks  = ONENAND_PART_CSC_BLOCKS;
        *label       = "CSC/CDS";
    } else {
        *start_block = ONENAND_PART_CODE_START;
        *max_blocks  = ONENAND_PART_CODE_BLOCKS;
        *label       = "CODE/BSY";
    }
}

typedef struct {
    bool is_good;
    bool has_xsr2;
    bool valid_stl;
    uint32_t lbn;
    uint32_t gen;
    uint32_t erase_cnt;
    uint32_t active;
} ifs_blk_info_t;

typedef struct {
    uint32_t lbn;
    uint32_t gen;
    uint32_t phys_blk;
} ifs_active_rec_t;

static int cmp_ifs_active(const void *a, const void *b) {
    const ifs_active_rec_t *ra = (const ifs_active_rec_t *)a;
    const ifs_active_rec_t *rb = (const ifs_active_rec_t *)b;
    if (ra->lbn != rb->lbn) return (ra->lbn < rb->lbn) ? -1 : 1;
    if (ra->gen != rb->gen) return (ra->gen < rb->gen) ? -1 : 1;
    return (ra->phys_blk < rb->phys_blk) ? -1 : (ra->phys_blk > rb->phys_blk);
}

static inline uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int flasher_flash_dffs_idf(flasher_session_t *s, const char *fls_path,
                                  const uint8_t *idf, size_t idf_len) {
    if (flasher_ensure_open_psi(s) != 0) return -1;

    printf("\n================================================================================\n");
    printf("[*] Flashing DFFS (IDF@) to IFS (Blocks %u..%u): %s\n",
           IFS_PART_START_BLOCK, IFS_PART_START_BLOCK + IFS_PART_BLOCK_COUNT - 1, fls_path);
    printf("================================================================================\n");

    uint8_t *img = calloc(1, IFS_FAT16_IMAGE_SIZE);
    uint8_t *orig_img = calloc(1, IFS_FAT16_IMAGE_SIZE);
    if (!img || !orig_img) {
        fprintf(stderr, "[-] Out of memory allocating 73 MiB IFS FAT16 buffers\n");
        free(img);
        free(orig_img);
        return -1;
    }

    ifs_blk_info_t info[IFS_PART_BLOCK_COUNT];
    ifs_active_rec_t active[IFS_PART_BLOCK_COUNT];
    size_t n_active = 0;

    printf("[*] Scanning live IFS blocks (%u..%u) for XSR2/bad blocks...\n",
           IFS_PART_START_BLOCK, IFS_PART_START_BLOCK + IFS_PART_BLOCK_COUNT - 1);

    for (uint32_t i = 0; i < IFS_PART_BLOCK_COUNT; i++) {
        uint32_t phys = IFS_PART_START_BLOCK + i;
        uint8_t main0[ONENAND_PAGE_SIZE];
        uint8_t spare0[ONENAND_SPARE_SIZE];
        uint32_t st = 0;
        memset(&info[i], 0, sizeof(info[i]));

        if (flasher_ofls_read_page_raw_ex(s, phys, 0, main0, spare0, &st, NULL) != 0) {
            continue;
        }
        if (spare0[0] != 0xFF || spare0[1] != 0xFF) {
            printf("[!] Skipping factory/runtime bad block %u (spare[0..1]=%02X %02X)\n",
                   phys, spare0[0], spare0[1]);
            continue;
        }
        info[i].is_good = true;
        if (memcmp(main0 + 0x0C, "XSR2", 4) == 0) {
            info[i].has_xsr2 = true;
            info[i].lbn = rd_le32(main0 + 0x10);
            info[i].gen = rd_le32(main0 + 0x14);
            info[i].erase_cnt = rd_le32(main0 + 0x1C);
            info[i].active = rd_le32(main0 + 0x20);
            info[i].valid_stl = (rd_le32(main0 + 0x38) == 0x5A5A5A5AU &&
                                 rd_le32(main0 + 0x40) == 0x00000023U &&
                                 rd_le32(main0 + 0x44) == 0xFFFFFFDCU &&
                                 spare0[14] == 0x00U);
            if (info[i].active == 1 && info[i].lbn < IFS_XSR2_LOGICAL_BLOCKS) {
                active[n_active].lbn = info[i].lbn;
                active[n_active].gen = info[i].gen;
                active[n_active].phys_blk = phys;
                n_active++;
            }
        }
    }

    qsort(active, n_active, sizeof(active[0]), cmp_ifs_active);

    bool has_live_fat = false;
    if (!s->config.format_ifs && n_active > 0) {
        printf("[*] Reassembling live IFS (%zu active XSR2 blocks)...\n", n_active);
        for (size_t k = 0; k < n_active; k++) {
            uint32_t phys = active[k].phys_blk;
            uint32_t lbn = active[k].lbn;
            for (uint32_t p = 1; p < ONENAND_PAGES_PER_BLOCK; p++) {
                uint8_t main_p[ONENAND_PAGE_SIZE];
                uint8_t spare_p[ONENAND_SPARE_SIZE];
                uint32_t st = 0;
                if (flasher_ofls_read_page_raw_ex(s, phys, p, main_p, spare_p, &st, NULL) != 0) {
                    continue;
                }
                for (uint32_t sec = 0; sec < 4; sec++) {
                    const uint8_t *sp = spare_p + sec * 16;
                    if (sp[4] == 0x08 && (uint8_t)(sp[2] ^ sp[3]) == 0xFF &&
                        sp[2] < IFS_XSR2_SECTORS_PER_BLOCK) {
                        size_t lsn = (size_t)lbn * IFS_XSR2_SECTORS_PER_BLOCK + sp[2];
                        memcpy(img + lsn * 512U, main_p + sec * 512U, 512U);
                    }
                }
            }
            if ((k + 1) % 50 == 0 || k + 1 == n_active) {
                printf("    Read %zu/%zu XSR2 blocks\r", k + 1, n_active);
                fflush(stdout);
            }
        }
        printf("\n");
        has_live_fat = dffs_is_valid_fat16_bpb(img, IFS_FAT16_IMAGE_SIZE);
    }

    if (has_live_fat) {
        printf("[+] Live KFAT0 FAT16 volume detected; updating in-place.\n");
        memcpy(orig_img, img, IFS_FAT16_IMAGE_SIZE);
    } else {
        printf("[!] No live KFAT0 FAT16 found; formatting fresh IFS volume.\n");
        if (dffs_init_empty_fat16(img, IFS_FAT16_IMAGE_SIZE) != 0) {
            free(img);
            free(orig_img);
            return -1;
        }
    }

    if (dffs_apply_idf(img, IFS_FAT16_IMAGE_SIZE, idf, idf_len) != 0) {
        free(img);
        free(orig_img);
        return -1;
    }

    /* Track which physical blocks are in use and which belong to the final volume */
    bool used_phys[IFS_PART_BLOCK_COUNT];
    bool kept_phys[IFS_PART_BLOCK_COUNT];
    memset(used_phys, 0, sizeof(used_phys));
    memset(kept_phys, 0, sizeof(kept_phys));
    uint32_t lbn_copy_count[IFS_XSR2_LOGICAL_BLOCKS];
    uint32_t lbn_first_phys[IFS_XSR2_LOGICAL_BLOCKS];
    uint32_t lbn_max_gen[IFS_XSR2_LOGICAL_BLOCKS];
    memset(lbn_copy_count, 0, sizeof(lbn_copy_count));
    memset(lbn_first_phys, 0, sizeof(lbn_first_phys));
    memset(lbn_max_gen, 0, sizeof(lbn_max_gen));

    if (!s->config.format_ifs) {
        for (uint32_t i = 0; i < IFS_PART_BLOCK_COUNT; i++) {
            if (info[i].is_good && info[i].has_xsr2 && info[i].active == 1 &&
                info[i].lbn < IFS_XSR2_LOGICAL_BLOCKS) {
                uint32_t lbn = info[i].lbn;
                if (lbn_copy_count[lbn] == 0 || info[i].gen > lbn_max_gen[lbn]) {
                    lbn_max_gen[lbn] = info[i].gen;
                }
                if (lbn_copy_count[lbn] == 0) {
                    lbn_first_phys[lbn] = IFS_PART_START_BLOCK + i;
                }
                lbn_copy_count[lbn]++;
                used_phys[i] = true;
            }
        }
    }

    const size_t lbn_bytes = (size_t)IFS_XSR2_SECTORS_PER_BLOCK * 512U;
    uint32_t blocks_written = 0;
    uint32_t blocks_skipped = 0;

    for (uint32_t lbn = 0; lbn < IFS_XSR2_LOGICAL_BLOCKS; lbn++) {
        const uint8_t *lbn_data = img + (size_t)lbn * lbn_bytes;
        bool is_nonzero = (lbn < 2);
        if (!is_nonzero) {
            for (size_t b = 0; b < lbn_bytes; b++) {
                if (lbn_data[b] != 0) { is_nonzero = true; break; }
            }
        }

        if (has_live_fat && lbn_copy_count[lbn] == 1) {
            uint32_t rel = lbn_first_phys[lbn] - IFS_PART_START_BLOCK;
            if (info[rel].valid_stl &&
                memcmp(lbn_data, orig_img + (size_t)lbn * lbn_bytes, lbn_bytes) == 0) {
                kept_phys[rel] = true;
                blocks_skipped++;
                continue;
            }
        }

        if (!is_nonzero && lbn_copy_count[lbn] == 0) {
            continue;
        }

        /* Find a target good physical block (prefer existing or first free) */
        int target_rel = -1;
        if (lbn_copy_count[lbn] > 0) {
            uint32_t cand = lbn_first_phys[lbn] - IFS_PART_START_BLOCK;
            if (info[cand].is_good) target_rel = (int)cand;
        }
        if (target_rel < 0) {
            for (uint32_t i = 0; i < IFS_PART_BLOCK_COUNT; i++) {
                if (info[i].is_good && !used_phys[i]) {
                    target_rel = (int)i;
                    break;
                }
            }
        }

        bool wrote = false;
        while (target_rel >= 0 && !wrote) {
            uint32_t phys = IFS_PART_START_BLOCK + (uint32_t)target_rel;
            used_phys[target_rel] = true;

            if (flasher_ofls_erase(s, phys, 1) != 0) {
                printf("[!] Erase failed on IFS block %u; marking bad and reallocating.\n", phys);
                info[target_rel].is_good = false;
                target_rel = -1;
                for (uint32_t i = 0; i < IFS_PART_BLOCK_COUNT; i++) {
                    if (info[i].is_good && !used_phys[i]) {
                        target_rel = (int)i;
                        break;
                    }
                }
                continue;
            }

            uint8_t raw_lbn[61U * ONENAND_RAW_PAGE_SIZE];
            uint32_t new_gen = (lbn_copy_count[lbn] > 0) ? (lbn_max_gen[lbn] + 1U) : 0U;
            uint32_t ecnt = info[target_rel].erase_cnt + 1U;
            dffs_build_xsr2_p00(raw_lbn, raw_lbn + ONENAND_PAGE_SIZE, lbn, new_gen, ecnt, 1U);

            for (uint32_t p = 1; p <= 60; p++) {
                uint8_t *slot = raw_lbn + (size_t)p * ONENAND_RAW_PAGE_SIZE;
                const uint8_t *pdata = lbn_data + (size_t)(p - 1U) * ONENAND_PAGE_SIZE;
                memcpy(slot, pdata, ONENAND_PAGE_SIZE);
                dffs_build_xsr2_data_spare(slot + ONENAND_PAGE_SIZE, (uint8_t)((p - 1U) * 4U));
            }
            if (flasher_ofls_write_pages_raw(s, phys, 0, 61U, raw_lbn) != 0) {
                info[target_rel].is_good = false;
                target_rel = -1;
                continue;
            }

            kept_phys[target_rel] = true;
            wrote = true;
            blocks_written++;
            printf("    Written LBN %u -> phys %u (%u updated, %u unchanged)\r",
                   lbn, phys, blocks_written, blocks_skipped);
            fflush(stdout);
        }

        if (!wrote) {
            fprintf(stderr, "\n[-] Out of good IFS blocks while writing LBN %u!\n", lbn);
            free(img);
            free(orig_img);
            return -1;
        }
    }

    /* Clean up all remaining stale/unused good blocks so XSR2 never sees old logs */
    printf("\n[*] Cleaning stale/unused IFS blocks into XSR2 free pool...\n");
    uint32_t pool_cleaned = 0;
    for (uint32_t i = 0; i < IFS_PART_BLOCK_COUNT; i++) {
        if (!info[i].is_good || kept_phys[i]) continue;
        if (info[i].valid_stl && info[i].has_xsr2 && info[i].lbn == 0xFFFFFFFFU &&
            info[i].gen == 0xFFFFFFFFU && info[i].active == 1U) {
            continue; /* already a clean free-pool block */
        }
        uint32_t phys = IFS_PART_START_BLOCK + i;
        if (flasher_ofls_erase(s, phys, 1) == 0) {
            uint8_t fm[ONENAND_PAGE_SIZE], fs[ONENAND_SPARE_SIZE];
            dffs_build_xsr2_p00(fm, fs, 0xFFFFFFFFU, 0xFFFFFFFFU,
                                info[i].erase_cnt + 1U, 1U);
            if (flasher_ofls_write_page_raw(s, phys, 0, fm, fs) == 0) {
                pool_cleaned++;
            }
        }
    }

    printf("[+] DFFS/IFS update complete: %u block(s) written, %u unchanged, %u pool block(s) cleaned.\n",
           blocks_written, blocks_skipped, pool_cleaned);

    free(img);
    free(orig_img);
    return 0;
}

int flasher_flash_fls_container(flasher_session_t *s, const char *fls_path) {
    if (!s || !fls_path || access(fls_path, R_OK) != 0) {
        fprintf(stderr, "[-] Cannot access FLS container: %s (%s)\n", fls_path ? fls_path : "<null>", strerror(errno));
        return -1;
    }

    /* If this is an SLB container, delegate directly to dedicated multi-block SLB flasher */
    if (strstr(fls_path, "slb") || strstr(fls_path, "SLB")) {
        return flasher_flash_slb(s, fls_path);
    }

    printf("\n[*] Processing FLS container: %s\n", fls_path);
    fls_file_t *fls = fls_open(fls_path);
    if (!fls) {
        uint32_t sb, mb;
        const char *lbl;
        flasher_partition_for_path(fls_path, &sb, &mb, &lbl);
        fprintf(stderr, "[*] Note: %s is not an FLS container; attempting direct raw partition flash to [%s] at Block %u\n",
                fls_path, lbl, sb);
        return flasher_flash_binary_to_partition(s, fls_path, sb, mb, lbl);
    }

    /* Safety: a PSI/BSR container is NOT a CODE/CSC/IFS partition image.
     * Writing it to Block 10 (CODE) corrupts the partition filesystem header
     * and bricks boot. Route it to the dedicated Block 0 PSI writer instead. */
    if (fls_is_psi_container(fls, fls_path)) {
        fls_close(fls);
        printf("[!] %s is a PSI/BSR container, not a partition image.\n", fls_path);
        printf("[*] Routing it to Block 0 (BSR) instead of the CODE partition.\n");
        return flasher_flash_psi(s, fls_path);
    }

    /* Determine partition mapping based on file name or TOC */
    uint32_t start_block, max_blocks;
    const char *label;
    flasher_partition_for_path(fls_path, &start_block, &max_blocks, &label);

    const fls_chunk_info_t *chunks[32];
    size_t n_chunks = fls_find_all_chunks(fls, FLS_TAG_IMAGE_DATA, chunks, 32);

    if (n_chunks == 0) {
        const fls_chunk_info_t *c = fls_find_chunk(fls, FLS_TAG_PARTITION_TABLE);
        if (c) {
            chunks[0] = c;
            n_chunks = 1;
        }
    }

    if (n_chunks == 0) {
        fprintf(stderr, "[-] No flashable IMAGE_DATA or payload chunks found in %s\n", fls_path);
        fls_close(fls);
        return -1;
    }

    printf("[*] Found %zu flashable image chunk(s) in %s (Targeting [%s] starting at Block %u)\n",
           n_chunks, fls_path, label, start_block);

    /* A .dffs customization file is a file-level IDF@ container, NOT a raw
     * partition image for any target. Raw-writing it would overwrite the
     * XSR2/FAT layout (or CODE, if the filename did not identify the target).
     * It has to be applied by a filesystem/DFFS writer, which openIFWD does
     * not implement yet. */
    if (n_chunks > 0) {
        size_t n = 0;
        const uint8_t *p = fls_get_image_data(fls, chunks[0], &n);
        if (p && n >= 16) {
            if (memcmp(p + 12, "IDF@", 4) == 0) {
                if (!s->config.experimental_dffs) {
                    fprintf(stderr, "[-] %s is a DFFS file container (IDF@); DFFS/IFS flashing is WIP and disabled by default.\n", fls_path);
                    fprintf(stderr, "[-] Refusing to modify IFS without --experimental-dffs (returning -1).\n");
                    fls_close(fls);
                    return -1;
                }
                int rc = flasher_flash_dffs_idf(s, fls_path, p, n);
                fls_close(fls);
                return rc;
            }
            if (memcmp(p + 12, "CJKT", 4) == 0 && start_block != ONENAND_PART_CSC_START) {
                fprintf(stderr, "[-] %s is a CDS (CJKT) container; its target is the CSC partition.\n", fls_path);
                fprintf(stderr, "[-] Refusing to write it to [%s] at Block %u; use --cds.\n", label, start_block);
                fls_close(fls);
                return -1;
            }
        }
    }

    /* CODE and CSC images have a preserved partition header and aligned
     * payload offsets; the block-linear generic writer is wrong for both. */
    if (n_chunks > 0 && chunks[0]->tag == FLS_TAG_IMAGE_DATA) {
        int rc = -1;
        if (start_block == ONENAND_PART_CODE_START) {
            rc = flasher_flash_layout_container(s, fls, chunks, n_chunks,
                                                ONENAND_PART_CODE_START,
                                                ONENAND_PART_CODE_BLOCKS,
                                                0x1000, 0x1000, "CODE");
        } else if (start_block == ONENAND_PART_CSC_START) {
            rc = flasher_flash_layout_container(s, fls, chunks, n_chunks,
                                                ONENAND_PART_CSC_START,
                                                ONENAND_PART_CSC_BLOCKS,
                                                0x800, 0x800, "CSC");
        } else {
            rc = 1; /* not a header-first partition */
        }
        if (rc != 1) {
            fls_close(fls);
            return rc;
        }
    }

    uint32_t cur_block = start_block;
    uint32_t total_written_blocks = 0;

    for (size_t i = 0; i < n_chunks; i++) {
        size_t payload_len = 0;
        const uint8_t *payload = fls_get_image_data(fls, chunks[i], &payload_len);
        if (!payload || payload_len == 0) continue;

        uint32_t blocks_needed = (uint32_t)((payload_len + ONENAND_BLOCK_SIZE - 1) / ONENAND_BLOCK_SIZE);
        if (total_written_blocks + blocks_needed > max_blocks) {
            fprintf(stderr, "[-] Warning: Chunk %zu (%zu bytes, %u blocks) exceeds partition remaining space (%u blocks)\n",
                    i + 1, payload_len, blocks_needed, max_blocks - total_written_blocks);
            blocks_needed = max_blocks - total_written_blocks;
            if (blocks_needed == 0) break;
        }

        /* Check NVRAM safety */
        if (cur_block >= ONENAND_PROTECTED_BLOCK_START || (cur_block + blocks_needed) > ONENAND_PROTECTED_BLOCK_START) {
            if (!s->config.force_dangerous_erase) {
                fprintf(stderr, "[-] ERROR: Chunk %zu write targets protected NVRAM calibration area (978..1023)!\n", i + 1);
                fls_close(fls);
                return -EPERM;
            }
        }

        printf("[*] Erasing %u block(s) for Chunk %zu (Blocks %u .. %u)...\n",
               blocks_needed, i + 1, cur_block, cur_block + blocks_needed - 1);
        if (flasher_ofls_erase(s, cur_block, blocks_needed) != 0) {
            fprintf(stderr, "[-] Erase failed for Chunk %zu\n", i + 1);
            fls_close(fls);
            return -1;
        }

        uint32_t total_pages = (uint32_t)((payload_len + ONENAND_PAGE_SIZE - 1) / ONENAND_PAGE_SIZE);
        uint8_t block_buf[ONENAND_BLOCK_SIZE];

        struct timespec start_time;
        clock_gettime(CLOCK_MONOTONIC, &start_time);

        for (uint32_t pages_done = 0; pages_done < total_pages; ) {
            uint32_t blk = cur_block + (pages_done / ONENAND_PAGES_PER_BLOCK);
            uint32_t remaining = total_pages - pages_done;
            uint32_t count = (remaining > ONENAND_PAGES_PER_BLOCK) ? ONENAND_PAGES_PER_BLOCK : remaining;

            for (uint32_t pi = 0; pi < count; pi++) {
                uint8_t *dst = block_buf + (size_t)pi * ONENAND_PAGE_SIZE;
                size_t offset = (size_t)(pages_done + pi) * ONENAND_PAGE_SIZE;
                memset(dst, 0xFF, ONENAND_PAGE_SIZE);

                size_t copy_sz = payload_len - offset;
                if (copy_sz > ONENAND_PAGE_SIZE) copy_sz = ONENAND_PAGE_SIZE;
                memcpy(dst, payload + offset, copy_sz);
            }

            if (flasher_ofls_write_pages(s, blk, 0, count, block_buf) != 0) {
                fprintf(stderr, "\n[-] Write failed at Chunk %zu, Block %u (%u pages)\n", i + 1, blk, count);
                fls_close(fls);
                return -1;
            }
            pages_done += count;

            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            double elapsed = (now.tv_sec - start_time.tv_sec) + (now.tv_nsec - start_time.tv_nsec) / 1e9;
            double speed_kb = (elapsed > 0.05) ? (((size_t)pages_done * 2) / elapsed) : 0.0;
            int pct = (int)((pages_done * 100ULL) / total_pages);
            printf("\r[*] Chunk %zu/%zu Progress: %3d%% (%u / %u pages, Block %u, %.1f KB/s)   ",
                   i + 1, n_chunks, pct, pages_done, total_pages, blk, speed_kb);
            fflush(stdout);
        }
        printf("\n[+] Chunk %zu flashed successfully!\n", i + 1);

        cur_block += blocks_needed;
        total_written_blocks += blocks_needed;
    }

    fls_close(fls);
    printf("[+] %s flashed successfully (%u blocks total)!\n", label, total_written_blocks);
    return 0;
}

static bool same_flash_arg(const char *a, const char *b) {
    return a != NULL && b != NULL && strcmp(a, b) == 0;
}

int flasher_flash(flasher_session_t *s) {
    if (!s) return -1;

    printf("\n================================================================================\n");
    printf("[*] Starting OpenIFWD Firmware Flasher for Samsung GT-S5222 (PMB8815)\n");
    printf("================================================================================\n");

    /* 1. Synchronize with Boot ROM, upload PSI with SHA-256 validation, start open_flasher agent */
    if (flasher_ensure_open_psi(s) != 0) {
        fprintf(stderr, "[-] Failed to bootstrap Open Flasher agent on device\n");
        return -1;
    }

    /* 2. Query Flash ID to verify Samsung OneNAND connection and model */
    uint16_t mfr = 0, dev = 0;
    if (flasher_ofls_id(s, &mfr, &dev) != 0 || mfr != 0x00EC) {
        fprintf(stderr, "[-] Target flash is not a valid Samsung OneNAND (MFR: 0x%04X, DEV: 0x%04X)\n", mfr, dev);
        return -1;
    }

    /* 3. Execute requested flash operations */
    int flashed_count = 0;

    /* A. Primary Stage Initializer (PSI / BSR) -> Block 0 (flashed FIRST).
     * The built-in open_psi_packed.bin is always used, unless --flash-psi <file>
     * explicitly points at another PSI image. --no-flash-psi skips Block 0. */
    const char *psi_to_flash = s->config.flash_psi_path;

    if (!s->config.no_flash_psi) {
        if (flasher_flash_psi(s, psi_to_flash) != 0) {
            return -1;
        }
        flashed_count++;
    }

    /* B. Dedicated SLB section FLS (--slb) -> Blocks 2..4 (Second Level Bootloader) */
    if (s->config.slb_path) {
        if (flasher_flash_slb(s, s->config.slb_path) != 0) {
            return -1;
        }
        flashed_count++;
    }

    /* C. Dedicated CODE partition binary (--code) */
    if (s->config.code_path) {
        if (flasher_flash_binary_to_partition(s, s->config.code_path,
                                              ONENAND_PART_CODE_START,
                                              ONENAND_PART_CODE_BLOCKS, "CODE") != 0) {
            return -1;
        }
        flashed_count++;
    }

    /* D. Dedicated CSC partition binary (--csc) */
    if (s->config.csc_path) {
        if (flasher_flash_binary_to_partition(s, s->config.csc_path,
                                              ONENAND_PART_CSC_START,
                                              ONENAND_PART_CSC_BLOCKS, "CSC") != 0) {
            return -1;
        }
        flashed_count++;
    }

    /* E. Unified or Section FLS container (--fls) */
    if (s->config.fls_path && !same_flash_arg(s->config.fls_path, s->config.slb_path)) {
        if (flasher_flash_fls_container(s, s->config.fls_path) != 0) {
            return -1;
        }
        flashed_count++;
    }

    /* F. BSY section FLS (--bsy) */
    if (s->config.bsy_path && !same_flash_arg(s->config.bsy_path, s->config.fls_path)) {
        if (flasher_flash_fls_container(s, s->config.bsy_path) != 0) {
            return -1;
        }
        flashed_count++;
    }

    /* G. CDS section FLS (--cds) */
    if (s->config.cds_path && !same_flash_arg(s->config.cds_path, s->config.fls_path)) {
        if (flasher_flash_fls_container(s, s->config.cds_path) != 0) {
            return -1;
        }
        flashed_count++;
    }

    /* H. DFFS / CSC section (--dffs) */
    if (!s->config.skip_csc && s->config.dffs_path &&
        !same_flash_arg(s->config.dffs_path, s->config.fls_path)) {
        if (flasher_flash_fls_container(s, s->config.dffs_path) != 0) {
            return -1;
        }
        flashed_count++;
    }

    if (flashed_count == 0) {
        fprintf(stderr, "[-] No firmware files specified to flash!\n");
        fprintf(stderr, "    Usage: ./openifwd flash -p usb --fls <firmware.fls>\n");
        fprintf(stderr, "    Or:    ./openifwd flash -p usb --code <code.bin> --csc <csc.bin>\n");
        return -1;
    }

    printf("\n================================================================================\n");
    printf("[+] Flashing complete! (%d component(s) successfully written)\n", flashed_count);

    /* Reset Boot Status Flag in Block 995 to 0x00000000 per factory EBL algorithm */
    if (flasher_set_boot_flag(s, 0x00000000) != 0) {
        fprintf(stderr, "[!] Warning: Failed to reset Boot Status Flag in Block %u\n", ONENAND_BOOT_FLAG_BLOCK);
    }

    printf("[*] Stopping RAM agent (the phone will not reboot by itself; power-cycle it).\n");
    printf("================================================================================\n");
    flasher_ofls_reset(s);

    return 0;
}

void flasher_hexdump(const uint8_t *data, size_t len, size_t max_lines) {
    if (!data || len == 0) return;
    size_t lines = 0;
    for (size_t i = 0; i < len; i += 16) {
        if (max_lines > 0 && lines >= max_lines) {
            printf("... (%zu bytes omitted, use -a / --all / --full or --lines %zu to display full page)\n",
                   len - i, (len + 15) / 16);
            break;
        }
        printf("%08zx  ", i);
        for (size_t j = 0; j < 16; j++) {
            if (i + j < len) {
                printf("%02x ", data[i + j]);
            } else {
                printf("   ");
            }
            if (j == 7) {
                printf(" ");
            }
        }
        printf(" |");
        for (size_t j = 0; j < 16 && (i + j) < len; j++) {
            uint8_t c = data[i + j];
            printf("%c", (c >= 32 && c <= 126) ? c : '.');
        }
        printf("|\n");
        lines++;
    }
}
