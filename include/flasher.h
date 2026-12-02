#ifndef FLASHER_H
#define FLASHER_H

#include "fls.h"
#include "transport.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *slb_path;     /* Second Level Bootloader (_slb.fls / Block 2..9) */
    const char *bsy_path;     /* Baseband system code (_BSY.fls) */
    const char *cds_path;     /* Customer Data System (_CDS.fls) */
    const char *dffs_path;    /* Data Flash File System (.dffs / CSC) */
    const char *fls_path;     /* Unified firmware container (.fls) */
    const char *code_path;    /* Raw CODE partition binary (.bin) */
    const char *csc_path;     /* Raw CSC partition binary (.bin) */
    bool erase_all;           /* Erase whole non-protected flash before writing */
    bool force_dangerous_erase; /* Allow erasing/writing protected calibration & metadata blocks (978..1023) */
    bool skip_csc;            /* Skip CSC / DFFS flashing */
    bool format_ifs;          /* Format IFS (XSR2+FAT16) from scratch before applying DFFS */
    bool experimental_dffs;   /* Enable WIP IDF@ / DFFS flashing into IFS */
    bool no_auto;             /* Disable automatic detection of companion firmware files */
    bool force_auto;          /* Force automatic detection even when explicit targets are specified */
    bool is_usb;              /* Direct USB connection (EP 0x02 OUT / EP 0x83 IN) */
    bool verbose;             /* Verbose logging (hex dumps, packet traces) */
    bool no_flash_psi;        /* Force skip flashing PSI into Block 0 */
    const char *flash_psi_path; /* Optional PSI image to flash to Block 0 (default: built-in open_psi_packed.bin) */
    const char *ram_exec_bin; /* Binary to load into RAM */
    uint32_t ram_exec_addr;   /* RAM execution target address (e.g. 0x60000000) */
} flasher_config_t;

typedef struct {
    transport_t *transport;
    flasher_config_t config;
    uint8_t chip_id;
    uint32_t target_platform;
    uint32_t ofls_proto_version;
} flasher_session_t;

/* Samsung GT-S5222 OneNAND Partition Map (XSR Layout) */
#define ONENAND_PAGE_SIZE            2048U
#define ONENAND_SPARE_SIZE           64U
#define ONENAND_RAW_PAGE_SIZE        (ONENAND_PAGE_SIZE + ONENAND_SPARE_SIZE) /* 2112 */
#define ONENAND_PAGES_PER_BLOCK      64U
#define ONENAND_BLOCK_SIZE           (ONENAND_PAGE_SIZE * ONENAND_PAGES_PER_BLOCK) /* 128 KB */

/* NVRAM / EEPROM Protected Range: Blocks 978..985 (DYN_EEP: RF calibrations, 1 MB) */
#define NVRAM_BLOCK_START            978U
#define NVRAM_BLOCK_END              985U
#define NVRAM_BLOCK_COUNT            8U
#define NVRAM_PROTECTED_START        (NVRAM_BLOCK_START * ONENAND_BLOCK_SIZE) /* 0x07A40000 */
#define NVRAM_PROTECTED_END          ((NVRAM_BLOCK_END + 1U) * ONENAND_BLOCK_SIZE) /* 0x07B40000 */
#define NVRAM_PROTECTED_SIZE         (NVRAM_BLOCK_COUNT * ONENAND_BLOCK_SIZE) /* 0x00100000 (1 MB) */
#define NVRAM_PROTECT_START          NVRAM_PROTECTED_START
#define NVRAM_PROTECT_END            NVRAM_PROTECTED_END
#define NVRAM_PROTECT_SIZE           NVRAM_PROTECTED_SIZE
#define IFWD_ERR_NVRAM_PROTECTED     0xEE01

#define ONENAND_PART_BSR_START       0U
#define ONENAND_PART_BSR_BLOCKS      1U

#define ONENAND_PART_BOOTCFG_START   1U
#define ONENAND_PART_BOOTCFG_BLOCKS  1U

#define ONENAND_PART_EBL_START       2U
#define ONENAND_PART_EBL_BLOCKS      8U

#define ONENAND_PART_CODE_START      10U
#define ONENAND_PART_CODE_BLOCKS     322U

#define ONENAND_PART_CSC_START       332U
#define ONENAND_PART_CSC_BLOCKS      8U

#define ONENAND_PART_IFS_START       340U
#define ONENAND_PART_IFS_BLOCKS      638U

#define ONENAND_PART_DYNEEP_START    978U
#define ONENAND_PART_DYNEEP_BLOCKS   8U

#define ONENAND_PART_STATEEP_START   986U
#define ONENAND_PART_STATEEP_BLOCKS  12U

/* OneNAND Hardware Calibration & Metadata Protected Range: Blocks 978..1023 */
#define ONENAND_PROTECTED_BLOCK_START 978U
#define ONENAND_BOOT_FLAG_BLOCK      995U
#define ONENAND_BOOT_FLAG_PAGE       63U
#define ONENAND_BOOT_FLAG_OFFSET     0x7FCU
#define ONENAND_IS_PROTECTED_BLOCK(b) (((uint32_t)(b)) >= ONENAND_PROTECTED_BLOCK_START && ((uint32_t)(b)) != ONENAND_BOOT_FLAG_BLOCK)
#define ONENAND_TOTAL_BLOCKS         1024U
#define ONENAND_OTP_PAGES            64U

/* Magic Tokens for the RDMP dump server (on the wire little-endian bytes) */
#define MAGIC_CMD_DUMP_BOOTROM       0x42524F4D /* wire bytes "MORB" = reversed "BROM" */
#define MAGIC_CMD_OTP_READ           0x5250544F /* "OTPR" */

static inline bool is_flash_range_safe(uint32_t addr, uint32_t length) {
    uint32_t end = addr + length;
    if ((addr >= NVRAM_PROTECTED_START && addr < NVRAM_PROTECTED_END) ||
        (end > NVRAM_PROTECTED_START && end <= NVRAM_PROTECTED_END) ||
        (addr < NVRAM_PROTECTED_START && end > NVRAM_PROTECTED_END)) {
        return false;
    }
    return true;
}

flasher_session_t *flasher_create(transport_t *transport, const flasher_config_t *cfg);
void flasher_destroy(flasher_session_t *session);

/* Boot ROM UART Frame Constants (FUN_00400ddc) */
#define BOOTROM_UART_FRAME_LEN       12U
#define BOOTROM_UART_START_TAG       0xF0U
#define BOOTROM_UART_PAYLOAD_LEN     0x0AU
#define BOOTROM_UART_STOP_TAG        0xFFU

typedef struct {
    uint8_t scu_cfg;
    uint8_t chip_id;
    uint8_t chip_step;
    uint8_t chip_rev;
    uint8_t boot_mode;
    uint8_t pll_stat;
    uint8_t clk_div;
    uint8_t scu_reset;
    uint8_t pwr_stat;
    uint8_t sys_stat;
    uint8_t sec_stat;
} bootrom_uart_telemetry_t;

int bootrom_uart_parse_telemetry(const uint8_t *frame, size_t len, bootrom_uart_telemetry_t *out_telem);

/* Boot ROM Synchronization & Open PSI upload */
int flasher_sync(flasher_session_t *s, int timeout_sec);


/* One entry of a multi-address scan: read len bytes from addr. */
typedef struct {
    uint32_t addr;
    uint32_t len;
} flasher_scan_entry_t;

/* High-Level User Operations */
int flasher_dump_memory(flasher_session_t *s, uint32_t addr, uint32_t len, const char *out_path, uint32_t chunk_size);
int flasher_scan_memory(flasher_session_t *s, const flasher_scan_entry_t *entries, size_t count, const char *out_dir);
int flasher_scan_pages(flasher_session_t *s, uint32_t start, uint32_t end, uint32_t page_size, const char *csv_path);
int flasher_dump_nand(flasher_session_t *s, uint32_t start_block, uint32_t block_count, const char *out_path);
int flasher_dump_otp(flasher_session_t *s, uint32_t page_start, uint32_t page_count, const char *out_path);
int flasher_dump_bootrom(flasher_session_t *s, const char *out_path);
int flasher_dump_nvram(flasher_session_t *s, const char *out_path);
int flasher_boot_ram(flasher_session_t *s, uint32_t ram_addr, const uint8_t *data, size_t size);
int flasher_flash(flasher_session_t *s);
int flasher_flash_binary_to_partition(flasher_session_t *s, const char *bin_path, uint32_t start_block, uint32_t max_blocks, const char *label);
int flasher_flash_psi(flasher_session_t *s, const char *psi_path);
int flasher_flash_psi_buf(flasher_session_t *s, const uint8_t *payload, size_t payload_len, const char *label);
int flasher_flash_slb(flasher_session_t *s, const char *slb_path);
int flasher_flash_fls_container(flasher_session_t *s, const char *fls_path);
int flasher_boot_image(flasher_session_t *s, const char *path, uint32_t load_addr, uint32_t entry_addr);
int flasher_flash_pkg(flasher_session_t *s, const char *pkg_path);
int flasher_pack_oimg(const char *in_path, const char *out_path, uint32_t load_addr, uint32_t entry_addr, const char *name);
uint32_t flasher_crc32(const void *data, size_t len);
int flasher_ofls_ram_write(flasher_session_t *s, uint32_t sdram_addr, const uint8_t *data, size_t len);
int flasher_ofls_ram_exec(flasher_session_t *s, uint32_t entry_addr);

/* Open Flasher (OFLS / RESP) Protocol API */
#define MAGIC_OFLS_CMD               0x534C464FU /* 'OFLS' */
#define MAGIC_OFLS_RESP              0x50534552U /* 'RESP' */
#define MAGIC_OFLS_PONG              0x474E4F50U /* 'PONG' */

#define OFLS_CMD_PING                0x01U
#define OFLS_CMD_FLASH_ID            0x02U
#define OFLS_CMD_BLOCK_ERASE         0x03U
#define OFLS_CMD_PAGE_WRITE          0x04U
#define OFLS_CMD_PAGE_READ           0x05U
#define OFLS_CMD_RESET               0x06U
#define OFLS_CMD_TEST_ECC            0x07U
#define OFLS_CMD_PAGE_READ_RAW       0x08U
#define OFLS_CMD_PAGE_WRITE_RAW      0x09U
#define OFLS_CMD_PAGES_WRITE         0x0AU
#define OFLS_CMD_PAGES_WRITE_RAW     0x0BU
#define OFLS_CMD_PAGES_READ          0x0CU
#define OFLS_CMD_PAGES_READ_RAW      0x0DU
#define OFLS_CMD_RAM_WRITE           0x0EU
#define OFLS_CMD_RAM_EXEC            0x0FU

typedef struct __attribute__((packed)) {
    uint32_t magic;    /* 'OFLS' (0x534C464F) */
    uint32_t cmd;      /* CMD ID */
    uint32_t addr;     /* Block index or target address */
    uint32_t length;   /* Page index, block count, or payload len */
} ofls_cmd_t;

typedef struct __attribute__((packed)) {
    uint32_t magic;    /* 'RESP' (0x50534552) */
    uint32_t status;   /* 0 = OK, !0 = Error code (0xEE01 = NVRAM protected) */
    uint32_t bytes_done;
    uint32_t crc32;
} ofls_resp_t;

int flasher_ensure_open_psi(flasher_session_t *s);
int flasher_ofls_ping(flasher_session_t *s);
int flasher_ofls_id(flasher_session_t *s, uint16_t *out_mfr, uint16_t *out_dev);
int flasher_ofls_erase(flasher_session_t *s, uint32_t block, uint32_t count);
int flasher_ofls_write_page(flasher_session_t *s, uint32_t block, uint32_t page, const uint8_t *data, size_t len);
int flasher_ofls_read_page(flasher_session_t *s, uint32_t block, uint32_t page, uint8_t *out_data, size_t len);
int flasher_ofls_read_page_raw(flasher_session_t *s, uint32_t block, uint32_t page, uint8_t *out_data, uint8_t *out_spare);
int flasher_ofls_read_page_raw_ex(flasher_session_t *s, uint32_t block, uint32_t page, uint8_t *out_data, uint8_t *out_spare, uint32_t *out_status, bool *out_spare_unverified);
int flasher_ofls_write_pages(flasher_session_t *s, uint32_t block, uint32_t start_page, uint32_t page_count, const uint8_t *data);
int flasher_ofls_write_pages_raw(flasher_session_t *s, uint32_t block, uint32_t start_page, uint32_t page_count, const uint8_t *raw_data);
int flasher_ofls_read_pages(flasher_session_t *s, uint32_t block, uint32_t start_page, uint32_t page_count, uint8_t *out_data, uint8_t *out_page_status);
int flasher_ofls_read_pages_raw(flasher_session_t *s, uint32_t block, uint32_t start_page, uint32_t page_count, uint8_t *out_raw_data, uint8_t *out_page_status);
int flasher_dump_nand_raw(flasher_session_t *s, uint32_t start_block, uint32_t block_count, const char *out_path, const char *errlog_path);
int flasher_ofls_test_ecc(flasher_session_t *s, uint32_t test_block, uint8_t *out_spare);
int flasher_ofls_reset(flasher_session_t *s);
int flasher_get_boot_flag(flasher_session_t *s, uint32_t *flag_out);
int flasher_set_boot_flag(flasher_session_t *s, uint32_t flag_val);
void flasher_hexdump(const uint8_t *data, size_t len, size_t max_lines);

#ifdef __cplusplus
}
#endif

#endif /* FLASHER_H */
