# openIFWD

Open-source flashing and diagnostic utility for the **Samsung GT-S5222 (Star 3 Duos)** — Infineon **PMB8815 / XMM2150** (`ARM1176JZF-S / ARMv6KZ`, `MIDR 0x410FB767`) + Samsung `KFM1G16Q2C` `128 MB` OneNAND.

Device communication is **USB-only**: `libusb-1.0`, `-p usb`, Bulk OUT `EP 0x02` / Bulk IN `EP 0x83`. There is no UART Stage-1 path; `scan` still enumerates TTY ports for diagnostics.

> **USB Identity Note:** the DWC2 controller is at `0xE2200000` (`GSNPSID = 0x4F54270A`) — this is the USB controller used by the mask Boot ROM, the vendor PSI/EBL and our `open_psi`. `0xE4800000` is only the USB PHY/glue wrapper, **not** the controller base. The mask Boot ROM can enumerate as `0421:0106` (`SCU+0x70` bit 30 = `0`) or `058b:0041` (bit 30 = `1`), and `open_psi_ram` re-enumerates as `058b:0041` on the same DWC2 controller; `openifwd` auto-probes the known Infineon/Samsung USB IDs (on GT-S5222 the device is seen as `058b:0041`). The VID:PID therefore does not by itself distinguish the boot stage — distinguish by the readiness beacon / command responses.

---

## Architecture & Boot Flow

`openIFWD` implements **one stage**: it uploads the built-in open-source `open_psi_ram.bin` (`30 484 B`) and talks to it directly. No vendor PSI and no separate SDRAM Stage-2 agent are used.

1. **Boot ROM handshake (USB):** `openifwd` opens the phone's USB device, synchronizes with the Boot ROM (`ATAT` bulk probes until the 12-byte `0xF0 0x0A … 0xFF` identification frame arrives), then sends Boot ROM command `0x30` + `u16le` length + `open_psi_ram_binary` + XOR-8; the Boot ROM acknowledges (`0x01`) and jumps into SYSRAM `0x00080000`.
2. **Readiness beacon (one-stage open_psi):** `open_psi_ram` initializes clocks/SDRAM/EBU/DWC2 and emits a 16-byte `RESP`/`PONG` beacon on `EP 0x83` (`magic='RESP'`, `status=0`, `version = 4`, `crc32='PONG'`). The host then speaks to it directly.
3. **OFLS v4:** one unified protocol (32-byte CRC-covered frames, HELLO session negotiation, seq + idempotent retries for destructive ops):
   - **Flashing** (`0x01..0x0F`): HELLO, flash ID, sliced block erase (also exposed as `JOB_*`), page read/write (main and main+spare), batched page reads/writes (`0x0A..0x0D`, up to 64 pages — a full 128 KB block — per USB command; SDRAM staging at `0x60100000`, trailing CRC32 validated before programming, per-page ECC/read status), `RAM_WRITE` (`0x0E`, chunked) / `RAM_EXEC` (`0x0F`).
   - **Streaming & verify** (`0x10..0x17`): `NAND_READ_AT`/`NAND_WRITE_AT` byte-offset streams (write side ping-pongs DMA with NAND programming), `MEM_READ`/`MEM_WRITE` (the former RDMP dump path, CRC-checked), `VERIFY_PAGES` (device-side CRC-list comparison returning mismatch bitmaps), sparse batch writes, `GET_STATS`, `OTP_READ`.
   - **Jobs** (`0x18..0x1B`): `JOB_START/JOB_STATUS/JOB_CONTINUE/JOB_CANCEL` sliced erase/verify that the host can poll and cancel.

Wire format and image/package layouts: [`Documentation/protocol.txt`](Documentation/protocol.txt).

---

## OneNAND Partition Map (`128 MB`, 1024 Blocks x 128 KB)

| Blocks | Offset | Size | Partition / Contents |
|---|---|---|---|
| `0` | `0x00000000` | 128 KB | `BSR` (built-in `open_psi_packed.bin`) |
| `1` | `0x00020000` | 128 KB | Boot config / metadata |
| `2..9` | `0x00040000` | 1 MB | `EBL` / `SLB` (payload in blocks `2..4`; Block 2 Page 0 may hold an `OIMG` kernel) |
| `10..331` | `0x00140000` | 40.25 MB | `CODE` / `BSY` |
| `332..339` | `0x02980000` | 1 MB | `CSC` / `CDS` (`CJKT` container) |
| `340..977` | `0x02A80000` | 79.75 MB | `IFS` / `DFFS` (XSR2 + FAT16 filesystem) |
| `978..985` | `0x07A40000` | 1 MB | `DYN_EEP` (runtime RF/network NVRAM) |
| `986..997` | `0x07B40000` | 1.5 MB | `STATIC_EEP` (factory calibrations, Product Code, **IMEI** in Block 992 Page 0) |
| `998..1023` | `0x07CC0000` | 3.25 MB | XSR BBM pool, Block 995 boot flag, `XSRPART` (1022), factory tags (1023) |

> **NVRAM Guard:** software protection on the host and inside `open_psi` rejects erase/write on blocks `978..1023` (`ERR_NVRAM_PROTECTED = 0xEE01`), except Block `995` for FUS boot-flag updates. Erasing `986..997` destroys factory calibrations and IMEI (`Block 992`). Bypass only via `--force-dangerous-erase`.

---

## Capabilities

- **Stage-1 management:**
  - `flash-psi [-i <file> | --psi <file>]` — (re)flash OneNAND Block 0 with the built-in `open_psi_packed.bin` (or an explicit image; `-i` and `--psi` are aliases here), validating the `liHU` signature and the XOR-32 header checksum first.
  - `flash-pkg -i <archive.tar.zst>` — flash all sections of a `.tar.zst` firmware package described by its `manifest.ini` (`type = bsr|oimg|raw`, `block`, `load_addr`, `entry_addr`); NVRAM bounds are validated.
  - `pack-oimg -i <in.bin> -o <out.oimg> --addr <hex> [--entry <hex>] [--name <str>]` — prepend a 64-byte `OIMG` header with CRC32.
  - `ram-boot -i <file> [--addr 0x60000000] [--entry <hex>]` — upload and execute a raw `.bin`, `.oimg`, `.zst` or `.tar.zst` payload in SDRAM through `CMD_RAM_WRITE` / `CMD_RAM_EXEC`.
- **Firmware Flashing (`flash`):** Block 0 uses the built-in `open_psi_packed.bin` by default (`--flash-psi [file]` overrides, `--no-flash-psi` skips); unpacks Tag 12 payloads (stripping 28-byte subheaders), multi-block SLB (`--slb`), `CODE`/`BSY` (`--bsy` / `--fls`), `CSC`/`CDS` (`--cds`), and experimental `IDF@` -> FAT16 -> XSR2 flashing (`--dffs --experimental-dffs`, optional `--format-ifs`). Auto-detects companion `.fls`/`.dffs` files unless `--no-auto` is passed.
- **Direct OneNAND Tools (`flasher-*`):** `flasher-boot`, `flasher-ping`, `flasher-id` (`MANUF_ID 0x00EC`, `DEV_ID 0x0030` / `0x0055`), `flasher-erase` (decodes `CTRL_STATUS`/`WP_STATUS`/`INT_STATUS` on failure), `flasher-write` (batch streaming or `--page X` single-page), `flasher-read` (`-x`/`--all`/`--spare`), `flasher-test-ecc`, `flasher-boot-flag` (`--get`/`--set`), `flasher-reset`.
- **Dumping (`dump-*` / `scan-*`):**
  - `dump-nand`: main area only (`NAND_READ_AT`, 128 KB chunks) or `--spare` (OFLS v4 batched 2112 B/page + CRC32 + `.errlog`).
  - `dump-nvram`: backs up blocks `978..985` (`DYN_EEP`, main or `--spare`).
  - `dump-bootrom`: reads 32 KB mask Boot ROM at `0x00400000` (`MEM_READ`).
  - `dump-otp`: read-only OneNAND OTP area (64 pages, `OTP_READ`).
  - `dump-memory` / `scan-memory` / `scan-pages`: abort-tolerant arbitrary memory/MMIO reads (`MEM_READ`).
  - `stats`: HELLO negotiation info + agent `GET_STATS` counters.
- **CPU identification:** `cpuid` — reads the target `CP15 c0` Main ID Register and reports `MIDR = 0x410FB767` = ARM1176JZF-S (`ARMv6KZ`), r0p7.
- **FLS Inspection:** `info <file.fls>`, `unpack <file.fls> [out_dir]`.
- **GTK+ 3 GUI (`openifwd-gui`):** File pickers, USB polling, progress bars, and Polkit (`pkexec`) privilege escalation.

---

## Build & Test

The repository has **no root Makefile**: build the host tool from its own directory.

### Dependencies
- **Arch Linux:** `sudo pacman -S base-devel pkgconf libusb gtk3 zstd`
- **Debian / Ubuntu:** `sudo apt install build-essential pkg-config libusb-1.0-0-dev libgtk-3-dev libzstd-dev`

### Compile & Run Unit Tests
```bash
# from the repository root
make -C openIFWD            # or: cd openIFWD && make
make -C openIFWD test       # builds and runs test_runner
make -C openIFWD clean
```

Produces `openifwd`, `openifwd-gui`, and `test_runner`.

---

## Usage Examples

```bash
# Scan serial/USB ports (TTY inventory only; device operations are USB)
./openifwd scan

# (Re)flash Block 0 with the built-in open-source open_psi_packed.bin
sudo ./openifwd flash-psi -p usb

# Full firmware flash over USB (auto-detects SLB/CDS/DFFS companions).
# Block 0 is written with the built-in open_psi_packed.bin.
sudo ./openifwd flash -p usb --fls S5222XXMJ1_BSY.fls

# Selected partitions only (with experimental DFFS -> IFS/XSR2)
sudo ./openifwd flash -p usb \
    --slb S5222XXMJ1_slb.fls --bsy S5222XXMJ1_BSY.fls \
    --cds S5222XXMJ1_CDS.fls --dffs S5222OXEMJ1_CSC.dffs \
    --experimental-dffs --no-auto

# Flash a .tar.zst firmware package described by its manifest.ini
sudo ./openifwd flash-pkg -p usb -i firmware.tar.zst

# Upload an OIMG kernel to SDRAM and execute it (without touching OneNAND)
sudo ./openifwd ram-boot -p usb -i kernel.oimg --addr 0x60008000
sudo ./openifwd pack-oimg -i kernel.bin -o kernel.oimg --addr 0x60008000 --name catfish-os

# Raw NAND dump (OFLS v4 batched 2112 B/page + CRC32 + errlog)
sudo ./openifwd dump-nand -p usb -b 0 -c 1024 --spare -o nand_full_raw.bin

# Safe NVRAM backup (DYN_EEP 978..985) and STATIC_EEP (986..997, contains IMEI)
sudo ./openifwd dump-nvram -p usb --spare -o nvram_raw.bin
sudo ./openifwd dump-nand -p usb -b 986 -c 12 --spare -o static_eep_raw.bin

# Boot ROM, OTP and CPUID
sudo ./openifwd dump-bootrom -p usb -o bootrom_32k.bin
sudo ./openifwd dump-otp -p usb -o s5222_otp.bin
sudo ./openifwd cpuid -p usb

# Direct page inspection / writing
sudo ./openifwd flasher-read -p usb -b 2 --page 0 --hex --spare
sudo ./openifwd flasher-write -p usb -b 10 -i partition_payload.bin --verify
```

---

## License

GPL-3.0-or-later. See [LICENSE](LICENSE).