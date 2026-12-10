#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE

#include "fls.h"
#include "transport.h"
#include "flasher.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <dirent.h>
#include <errno.h>

static int append_scan_entry(flasher_scan_entry_t **arr, size_t *count, size_t *cap,
                             uint32_t addr, uint32_t len) {
    if (*count == *cap) {
        size_t ncap = (*cap == 0) ? 8 : (*cap * 2);
        flasher_scan_entry_t *n = realloc(*arr, ncap * sizeof(*n));
        if (!n) return -1;
        *arr = n;
        *cap = ncap;
    }
    (*arr)[*count].addr = addr;
    (*arr)[*count].len = len;
    (*count)++;
    return 0;
}

static void auto_detect_firmware_files(flasher_config_t *cfg, char *auto_slb, char *auto_bsy, char *auto_cds, char *auto_dffs, size_t buf_sz) {
    const char *anchor = cfg ? (cfg->fls_path ? cfg->fls_path :
                                cfg->slb_path ? cfg->slb_path :
                                cfg->bsy_path ? cfg->bsy_path :
                                cfg->cds_path ? cfg->cds_path :
                                cfg->dffs_path ? cfg->dffs_path :
                                cfg->flash_psi_path) : NULL;
    if (!anchor) return;

    char dir[512];
    snprintf(dir, sizeof(dir), "%s", anchor);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
    } else {
        snprintf(dir, sizeof(dir), ".");
    }

    DIR *d = opendir(dir);
    if (!d) return;

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        const char *name = entry->d_name;
        size_t len = strlen(name);
        if (len < 4) continue;

        /* Match SLB */
        if (!cfg->slb_path && (!cfg->fls_path || !strstr(cfg->fls_path, name)) && (strstr(name, "slb") || strstr(name, "SLB")) && strcmp(name + len - 4, ".fls") == 0) {
            if (snprintf(auto_slb, buf_sz, "%s/%s", dir, name) < (int)buf_sz && access(auto_slb, R_OK) == 0) {
                cfg->slb_path = auto_slb;
                printf("[*] Auto-detected Second Level Bootloader (SLB): %s\n", cfg->slb_path);
            }
        }

        /* Match BSY */
        if (!cfg->bsy_path && (!cfg->fls_path || !strstr(cfg->fls_path, name)) && (strstr(name, "bsy") || strstr(name, "BSY")) && strcmp(name + len - 4, ".fls") == 0) {
            if (snprintf(auto_bsy, buf_sz, "%s/%s", dir, name) < (int)buf_sz && access(auto_bsy, R_OK) == 0) {
                cfg->bsy_path = auto_bsy;
                printf("[*] Auto-detected Baseband System (BSY): %s\n", cfg->bsy_path);
            }
        }

        /* Match CDS */
        if (!cfg->cds_path && (!cfg->fls_path || !strstr(cfg->fls_path, name)) && (strstr(name, "cds") || strstr(name, "CDS")) && strcmp(name + len - 4, ".fls") == 0) {
            if (snprintf(auto_cds, buf_sz, "%s/%s", dir, name) < (int)buf_sz && access(auto_cds, R_OK) == 0) {
                cfg->cds_path = auto_cds;
                printf("[*] Auto-detected Customer Data (CDS): %s\n", cfg->cds_path);
            }
        }

        /* Match CSC / DFFS */
        if (!cfg->skip_csc && !cfg->dffs_path && (!cfg->fls_path || !strstr(cfg->fls_path, name)) && (strstr(name, "csc") || strstr(name, "CSC") || (len >= 5 && strcmp(name + len - 5, ".dffs") == 0))) {
            if (snprintf(auto_dffs, buf_sz, "%s/%s", dir, name) < (int)buf_sz && access(auto_dffs, R_OK) == 0) {
                cfg->dffs_path = auto_dffs;
                printf("[*] Auto-detected Customization / DFFS (CSC): %s\n", cfg->dffs_path);
            }
        }
    }
    closedir(d);
}

static void print_usage(const char *prog) {
    printf("====================================================================\n");
    printf(" OpenIFWD - Open Source Infineon Firmware Downloader & RAM Boot Tool\n");
    printf("====================================================================\n");
    printf("Usage: %s <command> [options]\n\n", prog);
    printf("Device commands use the open-source Stage-1/Stage-2 agent (open_psi_ram),\n");
    printf("uploaded over USB. Always pass '-p usb'; there is no UART agent path.\n\n");
    printf("Commands:\n");
    printf("  info     <file.fls>               Inspect FLS header, chunks and TOC\n");
    printf("  unpack   <file.fls> [out_dir]     Extract binary chunks from FLS container\n");
    printf("  scan                              Scan for connected phone TTY ports\n");
    printf("  dump-bootrom -p usb [-o <file>]   Extract 32KB Boot ROM (PMB8815 physical mask ROM 0x00400000)\n");
    printf("  dump-nvram -p usb [-o <file>] [--spare] Safely backup 1MB NVRAM/EEPROM (RF calibration data)\n");
    printf("  dump-otp   -p usb [-o <file>] [-P <page>] [-c <count>]\n");
    printf("                                    Read the OneNAND OTP area (read-only, outside the 1024 blocks)\n");
    printf("  dump-nand  -p usb -b <block> -c <count> -o <file> [--spare] [--errlog <file>]\n");
    printf("                                    Dump OneNAND blocks (default main area; --spare = 2048+64 raw)\n");
    printf("  dump-memory -p usb -a <hex> -l <len> -o <file> [-c <chunk>] Read arbitrary memory range\n");
    printf("  dump-mem   -p usb -a <hex> -l <len> [-o <file>] Alias for dump-memory\n");
    printf("  scan-memory -p usb -o <dir> -r <addr>:<len> [-r ...] [--list <file>]\n");
    printf("                                    Scan multiple addresses in one Open PSI session\n");
    printf("  scan-pages  -p usb -o <csv> [--start <hex>] [--end <hex>] [--page-size <hex>]\n");
    printf("                                    Map mapped 4K/page MMIO pages into CSV\n");
    printf("  cpuid      -p usb                 Read CP15 MIDR (CPU ID, expect 0x410FB767)\n");
    printf("  stats      -p usb                 OFLS v4 HELLO negotiation + agent counters (GET_STATS)\n");
    printf("  ram-boot   [-p usb] -i <file> [--addr 0x60000000] [--entry <hex>]\n");
    printf("                                    Load & execute .bin/.oimg/.zst/.tar.zst in SDRAM\n");
    printf("  flash-psi  [-p usb] [-i <file> | --psi <file>]\n");
    printf("                                    Flash Open PSI into OneNAND Block 0 (default: built-in open_psi_packed)\n");
    printf("  flash-pkg  [-p usb] -i <archive.tar.zst> Flash .tar.zst firmware package (manifest.ini)\n");
    printf("  pack-oimg  -i <in.bin> -o <out.oimg> --addr <hex> [--entry <hex>] [--name <str>]\n");
    printf("                                    Wrap raw binary with 64-byte OIMG header\n");
    printf("  flash    -p usb [options]         Flash Samsung Star 3 (GT-S5222) firmware\n");
    printf("  flasher-boot -p usb               Upload built-in Open PSI RAM and connect to its OFLS v4 server\n");
    printf("  flasher-ping -p usb               Ping the Open PSI agent\n");
    printf("  flasher-id   -p usb               Query OneNAND Manufacturer and Device ID\n");
    printf("  flasher-read -p usb -b <block> --page <page> [-o <file>] [-x] [--lines N] [--all] [--spare]\n");
    printf("                                    Read 2048-byte OneNAND page (hexdump, spare dump, or file)\n");
    printf("  flasher-erase -p usb -b <block> [-c <count>] Erase OneNAND block(s)\n");
    printf("  flasher-write -p usb -b <block> [--page <page>] -i <file> [--verify] [--raw] Write page(s); --raw = main+spare (2112 B/page)\n");
    printf("  flasher-test-ecc -p usb -b <block> --yes  DESTRUCTIVE: erase block, verify HW ECC generation\n");
    printf("  flasher-boot-flag -p usb [--get] [--set <val>] Query or update firmware Boot Status Flag (Block 995)\n");
    printf("  flasher-reset -p usb              Stop the Open PSI RAM agent (power-cycle the phone)\n\n");
    printf("Options:\n");
    printf("  -p, --port <device>     Device port: 'usb' (open_psi_ram is a USB agent)\n");
    printf("  --get                   Read current 32-bit Boot Status Flag from Block 995\n");
    printf("  --set <val>             Write 32-bit Boot Status Flag to Block 995 (e.g. 0x00000000, 2)\n");
    printf("  -o, --out, --output <file> Output file for dumps / page read\n");
    printf("  -x, --hex               Display hex dump of read page in console (hexdump -C format)\n");
    printf("  --spare, --raw          Include the 64-byte Spare Area (OOB): 2112 bytes/page for dumps,\n");
    printf("                          or display ECC/BBM fields for flasher-read\n");
    printf("  --errlog <file>         Error log for raw dumps (default: <out>.errlog)\n");
    printf("  -l, --lines <num>       Number of 16-byte hex dump lines to display (default: 8 = 128 bytes)\n");
    printf("  -a, --all, --full       Display full 2048-byte page hex dump (all 128 lines)\n");
    printf("  -i, --in, --input <file> Input file for page write / PSI image for flash-psi\n");
    printf("  --verify                Verify programmed pages by reading back from physical flash\n");
    printf("  -b, --block, --start-block <num> Starting block for NAND operations (0..1023)\n");
    printf("  -c, --count, --block-count <num> Number of blocks to dump / erase (default: 1)\n");
    printf("  -P, --page <num>        Page index within block (0..63)\n");
    printf("  -a, --addr, --address <hex> Base address for memory dump (e.g. 0xFFFF0000, 0x60080000)\n");
    printf("  -l, --len, --length <len>   Length in bytes for memory dump (hex e.g. 0x10000 or decimal)\n");
    printf("  -r, --range <addr>:<len>    Scan range for scan-memory (repeatable)\n");
    printf("  --list <file>               scan-memory list: lines 'addr len' or 'addr:len'\n");
    printf("  --start <hex>               scan-pages start address (default 0xE0000000)\n");
    printf("  --end <hex>                 scan-pages end address, exclusive (default 0xF0000000)\n");
    printf("  --page-size <hex>           scan-pages stride (default 0x1000)\n");
    printf("  -c, --chunk, --chunk-size <size> Chunk size in bytes (default: 2048, max: 2048)\n");
    printf("  --fls <file.fls>        Firmware container (.fls) to flash\n");
    printf("  --code <file.bin>       Raw binary for CODE partition (Part 3, Block 10..)\n");
    printf("  --csc <file.bin>        Raw binary for CSC partition (Part 4, Block 332..)\n");
    printf("  --bin <file.bin>        Raw binary payload for ram-boot\n");
    printf("  --addr <hex>            Target SDRAM execution address (default: 0x60000000)\n");
    printf("  --psi <file>            PSI image to write to Block 0 (flash-psi only; default: built-in)\n");
    printf("  --flash-psi [file]      Flash PSI primary bootloader into OneNAND Block 0 (BSR)\n");
    printf("  --bsr [file]            Alias for --flash-psi\n");
    printf("  --no-flash-psi          Skip writing PSI into Block 0 during full flash\n");
    printf("  --slb <file.fls>        Second Level Bootloader (_slb.fls, Block 2..9)\n");
    printf("  --bsy <file.fls>        Baseband system code (_BSY.fls)\n");
    printf("  --cds <file.fls>        Customer Data System (_CDS.fls)\n");
    printf("  --dffs <file.dffs>      Data Flash File System (.dffs; file container, not raw IFS)\n");
    printf("  --skip-csc              Skip CSC/DFFS flash (boot target OS directly)\n");
    printf("  --format-ifs            Format IFS clean before flashing DFFS (erases user data)\n");
    printf("  --experimental-dffs     Enable WIP IDF@ / DFFS flashing into IFS\n");
    printf("  --no-auto               Disable automatic detection of companion firmware files\n");
    printf("  --force-auto            Force auto-detection even when specific target files are provided\n");
    printf("  --erase-all             Erase whole non-protected flash before writing\n");
    printf("  --force-dangerous-erase Allow erasing/writing protected calibration & metadata blocks (978..1023)\n");
    printf("  -v, --verbose           Enable verbose logging (hex dumps and USB packet traces)\n");
    printf("  -h, --help              Show this help menu\n\n");
    printf("Examples:\n");
    printf("  %s flash -p usb --fls S5222XXMJ1_BSY.fls\n", prog);
    printf("  %s flash -p usb --code code.bin --csc csc.bin\n", prog);
    printf("  %s flash-psi -p usb                       # built-in open_psi_packed.bin -> Block 0\n", prog);
    printf("  %s flash-psi -p usb -i my_psi_flash.bin   # custom PSI image -> Block 0\n", prog);
    printf("  %s flash-pkg -p usb -i firmware.tar.zst\n", prog);
    printf("  %s flasher-boot -p usb\n", prog);
    printf("  %s flasher-id -p usb\n", prog);
    printf("  %s flasher-read -p usb -b 2 --page 0 --hex\n", prog);
    printf("  %s flasher-read -p usb -b 0 --page 0 -o block0_page0.bin\n", prog);
    printf("  %s flasher-erase -p usb -b 10 -c 1\n", prog);
    printf("  %s flasher-write -p usb -b 0 -i open_psi_block0.bin\n", prog);
    printf("  %s flasher-write -p usb -b 10 --page 0 -i custom_payload.bin\n", prog);
    printf("  %s flasher-boot-flag -p usb --get\n", prog);
    printf("  %s flasher-boot-flag -p usb --set 0x00000000\n", prog);
    printf("  %s dump-bootrom -p usb -o bootrom_pmb8815_32k.bin -v\n", prog);
    printf("  %s dump-nvram -p usb -o s5222_nvram_backup.bin -v\n", prog);
    printf("  %s dump-nand -p usb -b 0 -c 1 -o nand_block0_boot.bin -v\n", prog);
    printf("  %s dump-nand -p usb -b 978 -c 8 -o nand_nvram_backup.bin -v\n", prog);
    printf("  %s dump-nand -p usb -b 0 -c 1024 --spare -o nand_full_raw.bin\n", prog);
    printf("  %s dump-nvram -p usb --spare -o nvram_raw.bin\n", prog);
    printf("  %s dump-otp   -p usb -o s5222_otp.bin\n", prog);
    printf("  %s dump-memory -p usb -a 0xFFFF0000 -l 0x10000 -o bootrom_high.bin -v\n", prog);
    printf("  %s scan-memory -p usb -o scan_out -r 0xE4900000:0x2000 -r 0xE8000000:0x1000\n", prog);
    printf("  %s scan-pages -p usb -o mmio_pages.csv --start 0xE0000000 --end 0xF0000000\n", prog);
    printf("  %s cpuid -p usb\n", prog);
    printf("  %s ram-boot -p usb --bin my_os.bin --addr 0x60000000\n", prog);
    printf("====================================================================\n");
}

static flasher_session_t *init_session(const char *port, flasher_config_t *cfg, transport_t **out_trans) {
    if (!port) {
        fprintf(stderr, "[-] Error: Device port is required (-p usb)\n");
        return NULL;
    }
    if (strcmp(port, "usb") != 0) {
        fprintf(stderr, "[-] Error: only '-p usb' is supported.\n");
        fprintf(stderr, "    The only supported Stage-1 is the open-source open_psi_ram (a USB agent);\n");
        fprintf(stderr, "    the UART agent path was removed together with the legacy vendor PSI.\n");
        return NULL;
    }
    cfg->is_usb = true;
    transport_t *trans = transport_create_usb();
    if (!trans || transport_open(trans, NULL, 0) != 0) {
        fprintf(stderr, "[-] Failed to open direct USB interface\n");
        if (trans) transport_destroy(trans);
        return NULL;
    }
    if (cfg->verbose) {
        transport_set_verbose(trans, true);
    }
    *out_trans = trans;
    return flasher_create(trans, cfg);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    const char *cmd = argv[1];

    if (strcmp(cmd, "info") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: %s info <file.fls>\n", argv[0]);
            return 1;
        }
        fls_file_t *fls = fls_open(argv[2]);
        if (!fls) return 1;
        fls_print_info(fls);
        fls_close(fls);
        return 0;
    }

    if (strcmp(cmd, "unpack") == 0) {
        if (argc < 3) {
            fprintf(stderr, "Usage: %s unpack <file.fls> [out_dir]\n", argv[0]);
            return 1;
        }
        const char *out_dir = (argc >= 4) ? argv[3] : ".";
        fls_file_t *fls = fls_open(argv[2]);
        if (!fls) return 1;
        int res = fls_unpack(fls, out_dir);
        fls_close(fls);
        return (res == 0) ? 0 : 1;
    }

    if (strcmp(cmd, "scan") == 0) {
        printf("[*] Scanning for phone TTY ports...\n");
        transport_scan_ports();
        return 0;
    }

    if (strcmp(cmd, "ram-boot") == 0 || strcmp(cmd, "boot-ram") == 0) {
        const char *port = "usb";
        const char *bin_path = NULL;
        uint32_t ram_addr = 0x60000000U;
        uint32_t entry_addr = 0U;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",    required_argument, 0, 'p'},
            {"bin",     required_argument, 0, 'i'},
            {"in",      required_argument, 0, 'i'},
            {"input",   required_argument, 0, 'i'},
            {"addr",    required_argument, 0, 1002},
            {"entry",   required_argument, 0, 1004},
            {"verbose", no_argument,       0, 'v'},
            {"help",    no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:i:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'i': bin_path = optarg; break;
                case 1002: ram_addr = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 1004: entry_addr = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }
        if (!bin_path && optind < argc) bin_path = argv[optind];
        if (!bin_path) {
            fprintf(stderr, "[-] Error: -i/--bin <file> is required for ram-boot\n");
            return 1;
        }

        transport_t *trans = NULL;
        flasher_session_t *s = init_session(port, &cfg, &trans);
        if (!s) return 1;

        int res = flasher_boot_image(s, bin_path, ram_addr, entry_addr);
        flasher_destroy(s);
        transport_destroy(trans);
        return (res == 0) ? 0 : 1;
    }

    if (strcmp(cmd, "flash-psi") == 0) {
        const char *port = "usb";
        const char *in_path = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",    required_argument, 0, 'p'},
            {"in",      required_argument, 0, 'i'},
            {"input",   required_argument, 0, 'i'},
            {"psi",     required_argument, 0, 'i'},   /* PSI image to write to Block 0 */
            {"verbose", no_argument,       0, 'v'},
            {"help",    no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:i:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'i': in_path = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }
        if (!in_path && optind < argc) in_path = argv[optind];

        transport_t *trans = NULL;
        flasher_session_t *s = init_session(port, &cfg, &trans);
        if (!s) return 1;

        int res = flasher_flash_psi(s, in_path);
        flasher_destroy(s);
        transport_destroy(trans);
        return (res == 0) ? 0 : 1;
    }

    if (strcmp(cmd, "flash-pkg") == 0) {
        const char *port = "usb";
        const char *pkg_path = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",    required_argument, 0, 'p'},
            {"in",      required_argument, 0, 'i'},
            {"input",   required_argument, 0, 'i'},
            {"verbose", no_argument,       0, 'v'},
            {"help",    no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:i:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'i': pkg_path = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }
        if (!pkg_path && optind < argc) pkg_path = argv[optind];
        if (!pkg_path) {
            fprintf(stderr, "[-] Error: -i <archive.tar.zst> is required for flash-pkg\n");
            return 1;
        }

        transport_t *trans = NULL;
        flasher_session_t *s = init_session(port, &cfg, &trans);
        if (!s) return 1;

        int res = flasher_flash_pkg(s, pkg_path);
        flasher_destroy(s);
        transport_destroy(trans);
        return (res == 0) ? 0 : 1;
    }

    if (strcmp(cmd, "pack-oimg") == 0) {
        const char *in_path = NULL;
        const char *out_path = NULL;
        const char *name = "catfish-os";
        uint32_t load_addr = 0x60008000U;
        uint32_t entry_addr = 0U;

        static struct option long_options[] = {
            {"in",    required_argument, 0, 'i'},
            {"input", required_argument, 0, 'i'},
            {"out",   required_argument, 0, 'o'},
            {"output",required_argument, 0, 'o'},
            {"addr",  required_argument, 0, 1002},
            {"entry", required_argument, 0, 1004},
            {"name",  required_argument, 0, 'n'},
            {"help",  no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "i:o:n:h", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'i': in_path = optarg; break;
                case 'o': out_path = optarg; break;
                case 'n': name = optarg; break;
                case 1002: load_addr = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 1004: entry_addr = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }
        if (!in_path || !out_path) {
            fprintf(stderr, "[-] Error: -i <in.bin> and -o <out.oimg> are required\n");
            return 1;
        }
        if (entry_addr == 0U) entry_addr = load_addr;
        return (flasher_pack_oimg(in_path, out_path, load_addr, entry_addr, name) == 0) ? 0 : 1;
    }

    if (strcmp(cmd, "flash") == 0) {
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        const char *port = NULL;

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"slb",       required_argument, 0, 1002},
            {"fls",       required_argument, 0, 1010},
            {"code",      required_argument, 0, 1011},
            {"csc",       required_argument, 0, 1012},
            {"bsy",       required_argument, 0, 1003},
            {"cds",       required_argument, 0, 1004},
            {"dffs",      required_argument, 0, 1005},
            {"erase-all", no_argument,       0, 1006},
            {"force-dangerous-erase", no_argument, 0, 1008},
            {"skip-csc",   no_argument,       0, 1007},
            {"format-ifs",        no_argument,       0, 1015},
            {"experimental-dffs", no_argument,       0, 1016},
            {"no-auto",   no_argument,       0, 1013},
            {"no-autodetect", no_argument,   0, 1013},
            {"auto",      no_argument,       0, 1014},
            {"force-auto", no_argument,      0, 1014},
            {"flash-psi", optional_argument, 0, 1025},
            {"bsr",       optional_argument, 0, 1025},
            {"skip-flash-psi", no_argument,   0, 1026},
            {"no-flash-psi",   no_argument,   0, 1026},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 1002: cfg.slb_path = optarg; break;
                case 1010: cfg.fls_path = optarg; break;
                case 1011: cfg.code_path = optarg; break;
                case 1012: cfg.csc_path = optarg; break;
                case 1003: cfg.bsy_path = optarg; break;
                case 1004: cfg.cds_path = optarg; break;
                case 1005: cfg.dffs_path = optarg; break;
                case 1006: cfg.erase_all = true; break;
                case 1007: cfg.skip_csc = true; break;
                case 1015: cfg.format_ifs = true; break;
                case 1016: cfg.experimental_dffs = true; break;
                case 1008: cfg.force_dangerous_erase = true; break;
                case 1013: cfg.no_auto = true; break;
                case 1014: cfg.force_auto = true; break;
                case 1025:
                    if (optarg) {
                        cfg.flash_psi_path = optarg;
                    } else if (optind < argc && argv[optind] && argv[optind][0] != '-') {
                        cfg.flash_psi_path = argv[optind++];
                    }
                    break;
                case 1026:
                    cfg.no_flash_psi = true;
                    break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        if (!port) {
            fprintf(stderr, "[-] Error: Port is required (-p usb)\n");
            return 1;
        }

        char auto_slb[1024] = {0};
        char auto_bsy[1024] = {0};
        char auto_cds[1024] = {0};
        char auto_dffs[1024] = {0};

        /* Disable auto-detection if user explicitly passed target firmware files,
         * or if --no-auto was requested, unless explicitly overridden by --force-auto */
        bool has_explicit_targets = (cfg.fls_path != NULL || cfg.slb_path != NULL ||
                                     cfg.bsy_path != NULL || cfg.code_path != NULL ||
                                     cfg.csc_path != NULL || cfg.cds_path != NULL ||
                                     cfg.dffs_path != NULL || cfg.flash_psi_path != NULL);

        if (!cfg.no_auto && (!has_explicit_targets || cfg.force_auto)) {
            auto_detect_firmware_files(&cfg, auto_slb, auto_bsy, auto_cds, auto_dffs, sizeof(auto_bsy));
        } else if (has_explicit_targets && !cfg.force_auto) {
            printf("[*] Specific firmware target(s) specified; auto-detection of companion files disabled.\n");
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_flash(session);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "dump-bootrom") == 0) {
        const char *port = NULL;
        const char *out_path = "bootrom_pmb8815_32k.bin";
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"out",       required_argument, 0, 'o'},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:o:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'o': out_path = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_dump_bootrom(session, out_path);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "dump-nvram") == 0) {
        const char *port = NULL;
        const char *out_path = "s5222_nvram_backup.bin";
        const char *errlog_path = NULL;
        bool raw_mode = false;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"out",       required_argument, 0, 'o'},
            {"spare",     no_argument,       0, 1060},
            {"raw",       no_argument,       0, 1060},
            {"errlog",    required_argument, 0, 1061},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:o:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'o': out_path = optarg; break;
                case 1060: raw_mode = true; break;
                case 1061: errlog_path = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = raw_mode
                ? flasher_dump_nand_raw(session, NVRAM_BLOCK_START, NVRAM_BLOCK_COUNT,
                                        out_path, errlog_path)
                : flasher_dump_nvram(session, out_path);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "dump-otp") == 0) {
        const char *port = NULL;
        const char *out_path = "s5222_otp.bin";
        uint32_t page_start = 0;
        uint32_t page_count = ONENAND_OTP_PAGES;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"out",       required_argument, 0, 'o'},
            {"page",      required_argument, 0, 'P'},
            {"count",     required_argument, 0, 'c'},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:o:P:c:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'o': out_path = optarg; break;
                case 'P': page_start = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'c': page_count = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_dump_otp(session, page_start, page_count, out_path);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "stats") == 0) {
        const char *port = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));
        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"verbose",   no_argument, 0, 'v'},
            {"help",      no_argument, 0, 'h'}
        };
        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }
        if (!port) {
            fprintf(stderr, "[-] Error: Port is required (-p usb)\n");
            return 1;
        }
        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;
        if (flasher_ensure_open_psi(session) != 0) {
            flasher_destroy(session);
            transport_destroy(trans);
            return 1;
        }
        ofls4_hello_info_t info;
        int res = flasher_ofls_hello(session, &info);
        if (res == 0) {
            printf("[*] OFLS v%u negotiated: features=0x%08X max_batch=%u max_payload=%u session=0x%08X\n",
                   info.version, info.features, info.max_batch_pages, info.max_payload, info.session_id);
            ofls4_stats_t st;
            res = flasher_ofls_get_stats(session, &st);
            if (res == 0) {
                printf("[*] Agent counters: cmds=%u erased=%u pages_read=%u pages_written=%u ecc=%u io=%u jobs_done=%u\n",
                       st.cmd_count, st.erase_blocks, st.pages_read, st.pages_written,
                       st.ecc_warnings, st.io_errors, st.jobs_done);
            }
        }
        flasher_destroy(session);
        transport_destroy(trans);
        return res == 0 ? 0 : 1;
    }

    if (strcmp(cmd, "cpuid") == 0) {
        /* Read CP15 MIDR on target and print it. open_psi_ram stashes
           CP15 c0 (MIDR) at 0x60070000 before the beacon; we read it back
           over USB with OFLS v4 MEM_READ. Read-only. */
        const char *port = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"verbose",   no_argument, 0, 'v'},
            {"help",      no_argument, 0, 'h'}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        if (!port) {
            fprintf(stderr, "[-] Error: Port is required (-p usb)\n");
            return 1;
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        const char *tmp = "/tmp/openifwd_cpuid.bin";
        const uint32_t CPUID_STASH_ADDR = 0x60070000u;
        int res = flasher_dump_memory(session, CPUID_STASH_ADDR, 4, tmp, 4);
        flasher_destroy(session);
        transport_destroy(trans);

        uint32_t cpuid = 0;
        int got = 0;
        if (res == 0) {
            FILE *f = fopen(tmp, "rb");
            if (f) {
                unsigned char b[4] = {0,0,0,0};
                if (fread(b, 1, 4, f) == 4) {
                    cpuid = (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
                            ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
                    got = 1;
                }
                fclose(f);
            }
            remove(tmp);
        }

        if (!got) {
            fprintf(stderr, "[-] Failed to read CPUID from target (res=%d)\n", res);
            return 1;
        }

        unsigned impl = (cpuid >> 24) & 0xFF;
        unsigned vari = (cpuid >> 20) & 0xF;
        unsigned arch = (cpuid >> 16) & 0xF;
        unsigned part = (cpuid >> 4) & 0xFFF;
        unsigned rev  = cpuid & 0xF;

        printf("[*] CP15 MIDR CPUID = 0x%08X\n", cpuid);
        printf("    implementer=0x%02X variant=0x%X arch=0x%X part=0x%03X revision=0x%X\n",
               impl, vari, arch, part, rev);
        if (impl == 0x41 && arch == 0xF && part == 0xB76) {
            printf("    -> ARM1176JZF-S (ARMv6KZ), r0p%u, ARM Ltd\n", rev);
        } else if (impl == 0x41 && part == 0x926) {
            printf("    -> part 0x926; see ID registers (c0,c1,* / c0,c2,*), ARM Ltd\n");
        } else {
            printf("    -> see ID registers (c0,c1,* / c0,c2,*) for full ISA detail\n");
        }
        return 0;
    }

    if (strcmp(cmd, "dump-memory") == 0 || strcmp(cmd, "dump-mem") == 0) {
        const char *port = NULL;
        const char *out_path = "mem_dump.bin";
        uint32_t addr = 0x00000000;
        uint32_t len = 0x10000;
        uint32_t chunk_size = 2048;
        bool addr_set = false;
        bool len_set = false;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",       required_argument, 0, 'p'},
            {"addr",       required_argument, 0, 'a'},
            {"address",    required_argument, 0, 'a'},
            {"len",        required_argument, 0, 'l'},
            {"length",     required_argument, 0, 'l'},
            {"out",        required_argument, 0, 'o'},
            {"output",     required_argument, 0, 'o'},
            {"chunk",      required_argument, 0, 'c'},
            {"chunk-size", required_argument, 0, 'c'},
            {"verbose",    no_argument,       0, 'v'},
            {"help",       no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:a:l:o:c:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'a': addr = (uint32_t)strtoul(optarg, NULL, 0); addr_set = true; break;
                case 'l': len = (uint32_t)strtoul(optarg, NULL, 0); len_set = true; break;
                case 'o': out_path = optarg; break;
                case 'c': chunk_size = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        if (!port) {
            fprintf(stderr, "[-] Error: Port is required (-p usb)\n");
            return 1;
        }

        if (!addr_set) {
            fprintf(stderr, "[-] Error: Address is required (-a <HEX_ADDR>, e.g. -a 0xFFFF0000)\n");
            return 1;
        }

        if (!len_set || len == 0) {
            fprintf(stderr, "[-] Error: Length is required (-l <HEX_OR_DEC_LEN>, e.g. -l 0x10000 or -l 65536)\n");
            return 1;
        }

        if (chunk_size == 0) {
            chunk_size = 2048;
        }
        if (chunk_size > 2048) {
            printf("[*] Capping chunk size to 2048 bytes (maximum supported by USB DMA buffer)\n");
            chunk_size = 2048;
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_dump_memory(session, addr, len, out_path, chunk_size);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "scan-memory") == 0) {
        const char *port = NULL;
        const char *out_dir = "scan_out";
        const char *list_path = NULL;
        flasher_scan_entry_t *entries = NULL;
        size_t entry_count = 0, entry_cap = 0;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",       required_argument, 0, 'p'},
            {"out",        required_argument, 0, 'o'},
            {"output",     required_argument, 0, 'o'},
            {"range",      required_argument, 0, 'r'},
            {"list",       required_argument, 0, 1002},
            {"verbose",    no_argument,       0, 'v'},
            {"help",       no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:o:r:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'o': out_dir = optarg; break;
                case 'r': {
                    char *sep = strchr(optarg, ':');
                    if (!sep) sep = strchr(optarg, ',');
                    if (!sep) {
                        fprintf(stderr, "[-] --range must be ADDR:LEN (e.g. 0xE4900000:0x2000)\n");
                        free(entries);
                        return 1;
                    }
                    uint32_t a = (uint32_t)strtoul(optarg, NULL, 0);
                    uint32_t l = (uint32_t)strtoul(sep + 1, NULL, 0);
                    if (append_scan_entry(&entries, &entry_count, &entry_cap, a, l) != 0) {
                        fprintf(stderr, "[-] Out of memory\n");
                        free(entries);
                        return 1;
                    }
                    break;
                }
                case 1002: list_path = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); free(entries); return 0;
                default: free(entries); return 1;
            }
        }

        if (list_path) {
            FILE *lf = fopen(list_path, "r");
            if (!lf) {
                fprintf(stderr, "[-] Cannot open list %s (%s)\n", list_path, strerror(errno));
                free(entries);
                return 1;
            }
            char line[512];
            while (fgets(line, sizeof(line), lf)) {
                char *p = line;
                while (*p == ' ' || *p == '\t') p++;
                if (*p == '\0' || *p == '\n' || *p == '#') continue;
                for (char *q = p; *q; q++) {
                    if (*q == ':' || *q == ',') *q = ' ';
                }
                unsigned int a = 0, l = 0;
                if (sscanf(p, "%x %x", &a, &l) == 2 && l != 0) {
                    if (append_scan_entry(&entries, &entry_count, &entry_cap, a, l) != 0) {
                        fprintf(stderr, "[-] Out of memory\n");
                        fclose(lf);
                        free(entries);
                        return 1;
                    }
                }
            }
            fclose(lf);
        }

        if (!port) {
            fprintf(stderr, "[-] Error: Port is required (-p usb)\n");
            free(entries);
            return 1;
        }
        if (entry_count == 0) {
            fprintf(stderr, "[-] Error: no ranges. Use -r ADDR:LEN and/or --list <file>\n");
            free(entries);
            return 1;
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) {
            free(entries);
            return 1;
        }

        int res = flasher_scan_memory(session, entries, entry_count, out_dir);
        flasher_destroy(session);
        transport_destroy(trans);
        free(entries);
        return res;
    }

    if (strcmp(cmd, "scan-pages") == 0) {
        const char *port = NULL;
        const char *csv_path = "mmio_pages.csv";
        uint32_t start = 0xE0000000u;
        uint32_t end   = 0xF0000000u;
        uint32_t page_size = 0x1000u;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",       required_argument, 0, 'p'},
            {"out",        required_argument, 0, 'o'},
            {"output",     required_argument, 0, 'o'},
            {"start",      required_argument, 0, 1003},
            {"end",        required_argument, 0, 1004},
            {"page-size",  required_argument, 0, 1005},
            {"verbose",    no_argument,       0, 'v'},
            {"help",       no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:o:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'o': csv_path = optarg; break;
                case 1003: start = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 1004: end = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 1005: page_size = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        if (!port) {
            fprintf(stderr, "[-] Error: Port is required (-p usb)\n");
            return 1;
        }
        if (start >= end) {
            fprintf(stderr, "[-] Error: --start must be < --end\n");
            return 1;
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_scan_pages(session, start, end, page_size, csv_path);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "dump-nand") == 0) {
        const char *port = NULL;
        const char *out_path = "nand_dump.bin";
        uint32_t start_block = 0;
        uint32_t block_count = 1;
        bool block_set = false;
        bool raw_mode = false;
        const char *errlog_path = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",        required_argument, 0, 'p'},
            {"block",       required_argument, 0, 'b'},
            {"start-block", required_argument, 0, 'b'},
            {"count",       required_argument, 0, 'c'},
            {"block-count", required_argument, 0, 'c'},
            {"out",         required_argument, 0, 'o'},
            {"output",      required_argument, 0, 'o'},
            {"spare",       no_argument,       0, 1060},
            {"raw",         no_argument,       0, 1060},
            {"errlog",      required_argument, 0, 1061},
            {"verbose",     no_argument,       0, 'v'},
            {"help",        no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:b:c:o:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'b': start_block = (uint32_t)strtoul(optarg, NULL, 0); block_set = true; break;
                case 'c': block_count = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'o': out_path = optarg; break;
                case 1060: raw_mode = true; break;
                case 1061: errlog_path = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        if (!port) {
            fprintf(stderr, "[-] Error: Port is required (-p usb)\n");
            return 1;
        }

        if (!block_set) {
            fprintf(stderr, "[-] Error: Start block is required (-b <START_BLOCK>, e.g. -b 0)\n");
            return 1;
        }

        if (block_count == 0) {
            fprintf(stderr, "[-] Error: Block count must be greater than 0 (-c <COUNT>)\n");
            return 1;
        }

        if (start_block + block_count > 1024) {
            fprintf(stderr, "[-] Error: Start block (%u) + count (%u) exceeds 1024 total blocks (128MB OneNAND)\n",
                    start_block, block_count);
            return 1;
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = raw_mode
                ? flasher_dump_nand_raw(session, start_block, block_count, out_path, errlog_path)
                : flasher_dump_nand(session, start_block, block_count, out_path);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "flasher-boot") == 0) {
        const char *port = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_ensure_open_psi(session);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "flasher-ping") == 0) {
        const char *port = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_ofls_ping(session);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "flasher-id") == 0) {
        const char *port = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        uint16_t mfr = 0, dev = 0;
        int res = flasher_ofls_id(session, &mfr, &dev);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "flasher-read") == 0) {
        const char *port = NULL;
        uint32_t block = 0;
        uint32_t page = 0;
        const char *out_path = NULL;
        bool hex_mode = false;
        bool full_page = false;
        bool dump_spare = false;
        size_t max_lines = 8; /* Default: 8 lines = 128 bytes */
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'd'},
            {"block",     required_argument, 0, 'b'},
            {"page",      required_argument, 0, 'P'},
            {"out",       required_argument, 0, 'o'},
            {"hex",       no_argument,       0, 'x'},
            {"spare",     no_argument,       0, 1060},
            {"lines",     required_argument, 0, 'l'},
            {"all",       no_argument,       0, 'a'},
            {"full",      no_argument,       0, 'a'},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "d:b:P:p:o:l:n:xavh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'd': port = optarg; break;
                case 'b': block = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'P': page = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'p':
                    if (optarg[0] >= '0' && optarg[0] <= '9') {
                        page = (uint32_t)strtoul(optarg, NULL, 0);
                    } else {
                        port = optarg;
                    }
                    break;
                case 'o': out_path = optarg; break;
                case 'x': hex_mode = true; break;
                case 1060: dump_spare = true; hex_mode = true; break;
                case 'l':
                case 'n':
                    max_lines = (size_t)strtoul(optarg, NULL, 0);
                    hex_mode = true;
                    break;
                case 'a':
                    full_page = true;
                    hex_mode = true;
                    max_lines = 0;
                    break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        /* If no output file was specified, default to hex dump mode in console */
        if (!out_path) {
            hex_mode = true;
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        uint8_t page_buf[2048];
        uint8_t spare_buf[64];
        int res;
        if (dump_spare) {
            if (flasher_ensure_open_psi(session) != 0) {
                fprintf(stderr, "[-] Failed to start Open Flasher for spare-area read\n");
                flasher_destroy(session);
                transport_destroy(trans);
                return 1;
            }
            res = flasher_ofls_read_page_raw(session, block, page, page_buf, spare_buf);
        } else {
            res = flasher_ofls_read_page(session, block, page, page_buf, 2048);
        }

        if (res == 0) {
            if (out_path && !hex_mode) {
                FILE *f = fopen(out_path, "wb");
                if (f) {
                    fwrite(page_buf, 1, 2048, f);
                    if (dump_spare) {
                        fwrite(spare_buf, 1, 64, f);
                    }
                    fclose(f);
                    printf("[+] Saved %u bytes of Block %u, Page %u to %s\n",
                           dump_spare ? 2112 : 2048, block, page, out_path);
                } else {
                    fprintf(stderr, "[-] Failed to open output file: %s (%s)\n", out_path, strerror(errno));
                    res = 1;
                }
            } else {
                printf("[*] OneNAND Block %u, Page %u Data (2048 bytes):\n", block, page);
                flasher_hexdump(page_buf, 2048, full_page ? 0 : max_lines);

                if (dump_spare) {
                    printf("\n[*] OneNAND Block %u, Page %u Spare Area (64 bytes OOB):\n", block, page);
                    flasher_hexdump(spare_buf, 64, 4);

                    printf("\n  Spare Area Sector Breakdown:\n");
                    for (int sec = 0; sec < 4; sec++) {
                        int base = sec * 16;
                        printf("    Sector %d: BBM/LSN=%02X %02X %02X %02X %02X %02X %02X %02X | Main ECC=%02X %02X %02X | Spare ECC=%02X %02X | Reserved=%02X %02X %02X\n",
                               sec,
                               spare_buf[base+0], spare_buf[base+1], spare_buf[base+2], spare_buf[base+3],
                               spare_buf[base+4], spare_buf[base+5], spare_buf[base+6], spare_buf[base+7],
                               spare_buf[base+8], spare_buf[base+9], spare_buf[base+10],
                               spare_buf[base+11], spare_buf[base+12],
                               spare_buf[base+13], spare_buf[base+14], spare_buf[base+15]);
                    }
                }
            }
        }

        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "flasher-test-ecc") == 0) {
        const char *port = NULL;
        uint32_t block = 0;
        bool has_block = false;
        bool confirmed = false;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"block",     required_argument, 0, 'b'},
            {"yes",       no_argument,       0, 'y'},
            {"force",     no_argument,       0, 'y'},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:b:yvh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'b': block = (uint32_t)strtoul(optarg, NULL, 0); has_block = true; break;
                case 'y': confirmed = true; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        /* DESTRUCTIVE command: it erases the whole target block twice (pattern
         * write between the erases). There is no dedicated scratch partition on
         * this device, so the block must be chosen explicitly and confirmed. */
        if (!has_block) {
            fprintf(stderr, "[-] Error: flasher-test-ecc is DESTRUCTIVE and erases the target block.\n");
            fprintf(stderr, "    Pass the block explicitly: -b <block> --yes\n");
            fprintf(stderr, "    (blocks 10..331 = CODE, 332..339 = CSC, 340..977 = IFS/user data;\n");
            fprintf(stderr, "     blocks 0..9 and 978..1023 are protected and rejected.)\n");
            return 1;
        }
        if (block < 3 || block >= ONENAND_PROTECTED_BLOCK_START) {
            fprintf(stderr, "[-] Error: block %u is outside the writable test range 3..%u\n",
                    block, ONENAND_PROTECTED_BLOCK_START - 1);
            return 1;
        }
        if (!confirmed) {
            const char *area = (block <= 9) ? "SLB/EBL boot area"
                             : (block <= (ONENAND_PART_CODE_START + ONENAND_PART_CODE_BLOCKS - 1)) ? "CODE firmware"
                             : (block <= (ONENAND_PART_CSC_START + ONENAND_PART_CSC_BLOCKS - 1)) ? "CSC firmware"
                             : "IFS / user data";
            fprintf(stderr, "[!] WARNING: flasher-test-ecc ERASES block %u (%s) and leaves it ERASED.\n",
                    block, area);
            fprintf(stderr, "    This destroys the data in that block. Re-run with --yes to confirm.\n");
            return 1;
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_ofls_test_ecc(session, block, NULL);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "flasher-erase") == 0) {
        const char *port = NULL;
        uint32_t block = 0;
        uint32_t count = 1;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"block",     required_argument, 0, 'b'},
            {"count",     required_argument, 0, 'c'},
            {"force-dangerous-erase", no_argument, 0, 1002},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:b:c:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'b': block = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'c': count = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 1002: cfg.force_dangerous_erase = true; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_ofls_erase(session, block, count);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "flasher-write") == 0) {
        const char *port = NULL;
        uint32_t block = 0;
        uint32_t page = 0;
        bool has_page = false;
        bool verify = false;
        bool raw_write = false; /* --raw/--spare: 2112 B/page main+spare streaming write */
        const char *in_path = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'd'},
            {"block",     required_argument, 0, 'b'},
            {"page",      required_argument, 0, 'P'},
            {"input",     required_argument, 0, 'i'},
            {"in",        required_argument, 0, 'i'},
            {"verify",    no_argument,       0, 1050},
            {"spare",     no_argument,       0, 1060},
            {"raw",       no_argument,       0, 1060},
            {"force-dangerous-erase", no_argument, 0, 1002},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "d:b:P:p:i:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'd': port = optarg; break;
                case 'b': block = (uint32_t)strtoul(optarg, NULL, 0); break;
                case 'P':
                    page = (uint32_t)strtoul(optarg, NULL, 0);
                    has_page = true;
                    break;
                case 'p':
                    if (optarg[0] >= '0' && optarg[0] <= '9') {
                        page = (uint32_t)strtoul(optarg, NULL, 0);
                        has_page = true;
                    } else {
                        port = optarg;
                    }
                    break;
                case 'i': in_path = optarg; break;
                case 1050: verify = true; break;
                case 1060: raw_write = true; break;
                case 1002: cfg.force_dangerous_erase = true; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        if (!in_path) {
            fprintf(stderr, "[-] Error: Input file path is required (-i <file>)\n");
            return 1;
        }

        if (raw_write && has_page) {
            fprintf(stderr, "[-] Error: --raw streaming write does not support --page (omit --page for a multi-block raw image)\n");
            return 1;
        }

        FILE *f = fopen(in_path, "rb");
        if (!f) {
            fprintf(stderr, "[-] Failed to open input file: %s (%s)\n", in_path, strerror(errno));
            return 1;
        }

        fseek(f, 0, SEEK_END);
        long file_sz = ftell(f);
        rewind(f);

        if (file_sz <= 0) {
            fprintf(stderr, "[-] Error: Input file %s is empty\n", in_path);
            fclose(f);
            return 1;
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) {
            fclose(f);
            return 1;
        }

        int res = 0;
        if (block == 0 && (!has_page || page == 0) && file_sz > 512) {
            fclose(f);
            res = flasher_flash_psi(session, in_path);
            flasher_destroy(session);
            transport_destroy(trans);
            return res;
        }

        if (!has_page || file_sz > (long)ONENAND_PAGE_SIZE) {
            /* Streaming / multi-block mode. With --raw the input is a
             * main+spare image (2112 B/page, e.g. a slice of the raw NAND
             * dump): the XSR2 spare metadata is preserved byte-for-byte,
             * which a main-only restore loses (CODE then formats IFS). */
            const uint32_t stride = raw_write ? ONENAND_RAW_PAGE_SIZE : ONENAND_PAGE_SIZE;
            const uint32_t block_bytes = ONENAND_PAGES_PER_BLOCK * stride;
            uint32_t blocks = (uint32_t)(((uint64_t)file_sz + block_bytes - 1) / block_bytes);
            uint32_t total_pages = (uint32_t)(((uint64_t)file_sz + stride - 1) / stride);

            printf("[*] Multi-page write: %ld bytes -> %u block(s), %u page(s) starting from Block %u\n",
                   file_sz, blocks, total_pages, block);

            /* Erase target blocks first */
            printf("[*] Erasing %u block(s) starting from Block %u...\n", blocks, block);
            res = flasher_ofls_erase(session, block, blocks);
            if (res != 0) {
                fprintf(stderr, "[-] Failed to erase block range %u..%u\n", block, block + blocks - 1);
                fclose(f);
                flasher_destroy(session);
                transport_destroy(trans);
                return res;
            }

            uint8_t block_buf[ONENAND_PAGES_PER_BLOCK * ONENAND_RAW_PAGE_SIZE];
            for (uint32_t p = 0; p < total_pages; ) {
                uint32_t curr_blk = block + (p / ONENAND_PAGES_PER_BLOCK);
                uint32_t start_pg = p % ONENAND_PAGES_PER_BLOCK;
                uint32_t count = ONENAND_PAGES_PER_BLOCK - start_pg;
                if (count > total_pages - p) count = total_pages - p;

                memset(block_buf, 0xFF, (size_t)count * stride);
                for (uint32_t i = 0; i < count; i++) {
                    size_t n = fread(block_buf + (size_t)i * stride, 1, stride, f);
                    if (n == 0 && ferror(f)) {
                        fprintf(stderr, "\n[-] File read error at page %u\n", p + i);
                        res = -1;
                        break;
                    }
                }
                if (res != 0) break;

                res = raw_write
                    ? flasher_ofls_write_pages_raw(session, curr_blk, start_pg, count, block_buf)
                    : flasher_ofls_write_pages(session, curr_blk, start_pg, count, block_buf);
                if (res != 0) {
                    fprintf(stderr, "\n[-] Failed to write Block %u (%u pages, status %d)\n", curr_blk, count, res);
                    break;
                }

                p += count;
                int pct = (int)((p * 100ULL) / total_pages);
                printf("\r[*] Progress: %3d%% (%u / %u pages written, Block %u)   ",
                       pct, p, total_pages, curr_blk);
                fflush(stdout);
            }
            if (res == 0) {
                printf("\n[+] Successfully programmed %ld bytes (%u pages) across %u block(s) starting at Block %u!\n",
                       file_sz, total_pages, blocks, block);

                if (verify) {
                    printf("[*] Verifying written pages against input file...\n");
                    rewind(f);
                    uint8_t file_buf[ONENAND_PAGES_PER_BLOCK * ONENAND_RAW_PAGE_SIZE];
                    bool verify_ok = true;

                    for (uint32_t p = 0; p < total_pages; ) {
                        uint32_t curr_blk = block + (p / ONENAND_PAGES_PER_BLOCK);
                        uint32_t start_pg = p % ONENAND_PAGES_PER_BLOCK;
                        uint32_t count = ONENAND_PAGES_PER_BLOCK - start_pg;
                        if (count > total_pages - p) count = total_pages - p;

                        memset(file_buf, 0xFF, (size_t)count * stride);
                        size_t n = fread(file_buf, 1, (size_t)count * stride, f);
                        (void)n;

                        /* Device-side verify: send expected per-page CRC32s,
                         * agent compares against NAND and returns bitmaps
                         * (no full readback over USB). */
                        uint32_t expected_crcs[ONENAND_PAGES_PER_BLOCK];
                        for (uint32_t i = 0; i < count; i++) {
                            expected_crcs[i] = flasher_crc32(file_buf + (size_t)i * stride, stride);
                        }
                        ofls4_verify_result_t vres;
                        int vr = flasher_ofls_verify_pages(session, curr_blk, start_pg, count,
                                                           expected_crcs, raw_write, &vres);
                        if (vr != 0) {
                            fprintf(stderr, "\n[-] VERIFY_PAGES error at Block %u (rc %d)\n",
                                    curr_blk, vr);
                            verify_ok = false;
                            res = -1;
                            break;
                        }
                        if (vres.mismatch_count != 0U) {
                            uint32_t bad_page = start_pg;
                            for (uint32_t i = 0; i < count; i++) {
                                if (vres.mismatch_bitmap & (1ULL << i)) { bad_page = start_pg + i; break; }
                            }
                            fprintf(stderr, "\n[-] VERIFICATION MISMATCH at Block %u, Page %u (%u page(s))!\n",
                                    curr_blk, bad_page, vres.mismatch_count);
                            verify_ok = false;
                            res = -2;
                            break;
                        }

                        p += count;
                        int pct = (int)((p * 100ULL) / total_pages);
                        printf("\r[*] Verified: %3d%% (%u / %u pages matched)   ", pct, p, total_pages);
                        fflush(stdout);
                    }

                    if (verify_ok) {
                        printf("\n[+] VERIFICATION SUCCESS: All %u page(s) (%ld bytes) verified byte-for-byte in physical OneNAND!\n",
                               total_pages, file_sz);
                    }
                }
            }
        } else {
            /* Single page targeted write mode */
            uint8_t page_buf[ONENAND_PAGE_SIZE];
            memset(page_buf, 0xFF, sizeof(page_buf));
            size_t n = fread(page_buf, 1, sizeof(page_buf), f);
            (void)n;

            res = flasher_ofls_write_page(session, block, page, page_buf, sizeof(page_buf));
            if (res == 0) {
                printf("[+] Successfully programmed 2048 bytes to Block %u, Page %u!\n", block, page);

                if (verify) {
                    printf("[*] Verifying written page against input file...\n");
                    uint8_t read_buf[ONENAND_PAGE_SIZE];
                    int vr = flasher_ofls_read_page(session, block, page, read_buf, sizeof(read_buf));
                    if (vr != 0 && vr != 5) {
                        fprintf(stderr, "[-] Read error during verification (status %d)\n", vr);
                        res = -1;
                    } else if (memcmp(page_buf, read_buf, ONENAND_PAGE_SIZE) != 0) {
                        fprintf(stderr, "[-] VERIFICATION MISMATCH at Block %u, Page %u!\n", block, page);
                        res = -2;
                    } else {
                        printf("[+] VERIFICATION SUCCESS: Block %u, Page %u verified byte-for-byte in physical OneNAND!\n", block, page);
                    }
                }
            } else {
                fprintf(stderr, "[-] Failed to write Block %u, Page %u (status %d)\n", block, page, res);
            }
        }

        fclose(f);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "flasher-reset") == 0) {
        const char *port = NULL;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = flasher_ofls_reset(session);
        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "flasher-boot-flag") == 0) {
        const char *port = NULL;
        bool do_get = false;
        bool do_set = false;
        uint32_t set_val = 0;
        flasher_config_t cfg;
        memset(&cfg, 0, sizeof(cfg));

        static struct option long_options[] = {
            {"port",      required_argument, 0, 'p'},
            {"get",       no_argument,       0, 'g'},
            {"set",       required_argument, 0, 's'},
            {"verbose",   no_argument,       0, 'v'},
            {"help",      no_argument,       0, 'h'},
            {0, 0, 0, 0}
        };

        optind = 2;
        int opt, opt_idx = 0;
        while ((opt = getopt_long(argc, argv, "p:gs:vh", long_options, &opt_idx)) != -1) {
            switch (opt) {
                case 'p': port = optarg; break;
                case 'g': do_get = true; break;
                case 's':
                    do_set = true;
                    set_val = (uint32_t)strtoul(optarg, NULL, 0);
                    break;
                case 'v': cfg.verbose = true; break;
                case 'h': print_usage(argv[0]); return 0;
                default: return 1;
            }
        }

        if (!do_get && !do_set) {
            /* Default action is get */
            do_get = true;
        }

        transport_t *trans = NULL;
        flasher_session_t *session = init_session(port, &cfg, &trans);
        if (!session) return 1;

        int res = 0;
        if (do_get) {
            uint32_t curr_flag = 0;
            res = flasher_get_boot_flag(session, &curr_flag);
            if (res == 0) {
                printf("[+] Boot Status Flag (Block %u, Page %u, offset 0x%03X): 0x%08X (%u)\n",
                       ONENAND_BOOT_FLAG_BLOCK, ONENAND_BOOT_FLAG_PAGE, ONENAND_BOOT_FLAG_OFFSET, curr_flag, curr_flag);
                if (curr_flag == 0x00000000) {
                    printf("    Status: NORMAL_BOOT (0x00000000 - Flashing finalized, normal boot allowed)\n");
                } else if (curr_flag == 0x00000002) {
                    printf("    Status: FLASHING_IN_PROGRESS / INTERRUPTED (0x00000002 - Phone will bootloop until reset to 0x00000000)\n");
                } else if (curr_flag == 0xFFFFFFFF) {
                    printf("    Status: ERASED / UNINITIALIZED (0xFFFFFFFF)\n");
                } else {
                    printf("    Status: CUSTOM / UNKNOWN (0x%08X)\n", curr_flag);
                }
            } else {
                fprintf(stderr, "[-] Failed to read Boot Status Flag\n");
            }
        }

        if (do_set && res == 0) {
            res = flasher_set_boot_flag(session, set_val);
            if (res == 0) {
                printf("[+] Boot Status Flag successfully updated to 0x%08X\n", set_val);
            } else {
                fprintf(stderr, "[-] Failed to set Boot Status Flag to 0x%08X\n", set_val);
            }
        }

        flasher_destroy(session);
        transport_destroy(trans);
        return res;
    }

    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
        print_usage(argv[0]);
        return 0;
    }

    fprintf(stderr, "Unknown command: %s\n", cmd);
    print_usage(argv[0]);
    return 1;
}
