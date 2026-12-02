#ifndef PROTOCOL_H
#define PROTOCOL_H
/*
 * FLS container helpers shared with fls.c/fls.h.
 *
 * Historical note: this header used to carry the proprietary stock-EBL
 * (IFWD) message table and a never-used "OpenIFWD" framing layer. Both were
 * removed: openIFWD talks to the open-source Open PSI agent over OFLS v2 /
 * RDMP (see include/flasher.h and Documentation/protocol.txt), and the stock
 * EBL is only documented in Documentation/protocol.txt for reference.
 */

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Tag 15 (FLS_TAG_SEC_CFG) partition trailer descriptor (Frame 122 / 142 / 172) */
#define FLS_SEC_CFG_MAGIC            0x01FEDABE

typedef struct __attribute__((packed)) {
    uint32_t load_address;    /* Flash load address (e.g. 0x00090000, 0x60000000, 0x63200000) */
    uint32_t partition_size;  /* Partition size in flash */
    uint32_t image_size;      /* Actual valid image byte size */
    uint32_t flags;           /* Reserved / flags */
} fls_sec_cfg_entry_t;
_Static_assert(sizeof(fls_sec_cfg_entry_t) == 16, "fls_sec_cfg_entry_t must be 16 bytes");

#ifdef __cplusplus
}
#endif

#endif /* PROTOCOL_H */
