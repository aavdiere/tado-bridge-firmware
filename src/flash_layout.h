#ifndef FLASH_LAYOUT_H
#define FLASH_LAYOUT_H

/* External flash (MX25R1635F, 2 MB) layout, docs/design.md "Layout
 * (external flash)". The application erases and programs five areas, one
 * at a time (#24): the records (network record and counter log, #37), the
 * boot state, the update slots, the config ETag record (#59) and the
 * device list record (#61). src/mx25r.c panics on any erase or program
 * outside the area its caller selected (mx25r_area()); the store runs in
 * the records area (the ETag write alone in the ETag area, src/etag.c, the
 * device list's writes and erase alone in the device list area,
 * src/devlist.c), the update in the slots or the boot state, so none can
 * reach another's sectors. The identity sectors, the server record
 * sectors (0x10C000-0x10DFFF, #93) and 0x10E000-0x1FFFFF lie in no area
 * and are never written by the firmware (#21, #93).
 *
 * Erase unit 4 KB sector, program unit 256-byte page (mx25r1635f.txt:219,
 * 2136-2139, 2308-2316). */

#define FLASH_SIZE   0x200000u /* 16 Mbit */
#define FLASH_SECTOR 4096u
#define FLASH_PAGE   256u

/* Update slots (#20, #24; docs/design.md "Self-update and first flash"):
 * the candidate image and the previous image, 512 KB each. A slot's first
 * 4 KB sector holds the slot header (src/fwimg.h), the image starts at
 * FLASH_SLOT_IMAGE. The bench unit's stock image has data in both slots
 * (0x000000-0x03DFFF, 0x080000-0x0BEFFF, docs/design.md #37 notes); it is
 * never taken for an image of ours (header magic, CRC-32 and SHA-256). */
#define FLASH_SLOT_CAND  0x000000u
#define FLASH_SLOT_PREV  0x080000u
#define FLASH_SLOT_SIZE  0x080000u
#define FLASH_SLOT_IMAGE 0x1000u /* image offset inside a slot */

/* Identity record, slots A and B (#21, docs/design.md "Slotted records").
 * Written only by the host provisioning tool over SWD (tools/identity/),
 * never by this firmware: both sectors lie between the slots and the
 * records, in no writable area, so src/mx25r.c panics on any erase or
 * program there. The bench unit's
 * stock image has data in 0x100000-0x100FFF and nothing in 0x101000-
 * 0x101FFF (docs/design.md, #37 notes); the first identity write goes to
 * slot A and replaces that stock sector, which the layout accepts because
 * a backup exists. */
#define FLASH_ID_A 0x100000u
#define FLASH_ID_B 0x101000u

/* Network record, slots A and B (docs/design.md "Slotted records"). The
 * stock firmware keeps its active configuration partition at 0x102000 and
 * its backup at 0x103000 (tanoclo/patch_ib_firmware/extract_channel.js:6,
 * 66-67), so the first network record written here replaces the stock
 * configuration; docs/design.md "Layout (external flash)" accepts that
 * because a backup exists. */
#define FLASH_NET_A 0x102000u
#define FLASH_NET_B 0x103000u
/* Counter log, sectors A and B (docs/design.md "Counter log"). Blank in the
 * bench unit's stock image (docs/design.md, #37 notes). */
#define FLASH_CTR_A 0x104000u
#define FLASH_CTR_B 0x105000u

/* Boot state, slots A and B (#24): a slotted record (src/fwimg.h) that the
 * bootloader and the application hand the update over with. The bootloader
 * erases and programs only these two sectors (src/boot/bl_hw.c). */
#define FLASH_BOOT_A 0x106000u
#define FLASH_BOOT_B 0x107000u

/* Config ETag record, slots A and B (#59, docs/design.md "Implementation:
 * config ETag record (#59)"): the ETag of the last GET d/<IB>/config answer,
 * kept over reboots as stock keeps its attribute 0x015a. Its own writable
 * area, so its writes (rare, but driven by the server) can never reach the
 * network record or the counter log. Blank in the bench unit's stock
 * image (docs/design.md, #37 notes), and no image before #59 reads or
 * writes it; whatever another firmware left there is not taken for a
 * record (magic, version, length and CRC-32 must match). */
#define FLASH_ETAG_A 0x108000u
#define FLASH_ETAG_B 0x109000u

/* Device list record, slots A and B (#61, docs/design.md "Implementation:
 * device list record (#61)"): the devices of our network, kept over
 * reboots, bound to the network's key. Its own writable area, the two
 * sectors after the ETag record, so its writes (one per new device) and
 * its erase (factory reset) can never reach another record. Blank in the
 * bench unit's stock image (docs/design.md, #37 notes: nothing after
 * 0x102FFF holds data), and no image before #61 reads or writes it;
 * whatever another firmware left there is not taken for a record (magic,
 * version, length and CRC-32 must match). */
#define FLASH_DEVLIST_A 0x10A000u
#define FLASH_DEVLIST_B 0x10B000u

/* Server record, slots A and B (#93, docs/design.md "Server record
 * (#93)"): the tanoclo server's host, port and CA. Written only by the
 * host provisioning tool over SWD (tools/server/), never by this firmware:
 * like the identity sectors they lie in no writable area, so src/mx25r.c
 * panics on any erase or program there. Blank in the bench unit's stock
 * image (docs/design.md, #37 notes: nothing after 0x102FFF holds data, the
 * counter log aside), and no image before #93 reads or writes them;
 * whatever another firmware left there is not taken for a record (magic,
 * version, length and CRC-32 must match). */
#define FLASH_SRV_A 0x10C000u
#define FLASH_SRV_B 0x10D000u

/* The writable areas (exclusive ends), src/mx25r.h mx25r_area(). */
#define FLASH_SLOTS_BEGIN   FLASH_SLOT_CAND                     /* 0x000000 */
#define FLASH_SLOTS_END     (FLASH_SLOT_PREV + FLASH_SLOT_SIZE) /* 0x100000 */
#define FLASH_RECORDS_BEGIN FLASH_NET_A                         /* 0x102000 */
#define FLASH_RECORDS_END   (FLASH_CTR_B + FLASH_SECTOR)        /* 0x106000 */
#define FLASH_BOOT_BEGIN    FLASH_BOOT_A                        /* 0x106000 */
#define FLASH_BOOT_END      (FLASH_BOOT_B + FLASH_SECTOR)       /* 0x108000 */
#define FLASH_ETAG_BEGIN    FLASH_ETAG_A                        /* 0x108000 */
#define FLASH_ETAG_END      (FLASH_ETAG_B + FLASH_SECTOR)       /* 0x10A000 */
#define FLASH_DEVLIST_BEGIN FLASH_DEVLIST_A                     /* 0x10A000 */
#define FLASH_DEVLIST_END   (FLASH_DEVLIST_B + FLASH_SECTOR)    /* 0x10C000 */

_Static_assert(FLASH_SLOT_PREV == FLASH_SLOT_CAND + FLASH_SLOT_SIZE, "slots adjacent");
_Static_assert(FLASH_SLOT_PREV + FLASH_SLOT_SIZE == FLASH_ID_A, "identity after the slots");
_Static_assert(FLASH_SLOT_CAND % 0x10000u == 0 && FLASH_SLOT_PREV % 0x10000u == 0,
               "slots 64 KB-block aligned");
_Static_assert(FLASH_BOOT_A == FLASH_CTR_B + FLASH_SECTOR, "boot state after the counter log");
_Static_assert(FLASH_BOOT_B == FLASH_BOOT_A + FLASH_SECTOR, "boot state slots adjacent");

_Static_assert(FLASH_ID_B == FLASH_ID_A + FLASH_SECTOR, "identity slots adjacent");
_Static_assert(FLASH_NET_A == FLASH_ID_B + FLASH_SECTOR, "network after identity");
_Static_assert(FLASH_SLOTS_END <= FLASH_ID_A && FLASH_ID_B + FLASH_SECTOR <= FLASH_RECORDS_BEGIN,
               "the firmware cannot erase or program the identity sectors");
_Static_assert(FLASH_NET_B == FLASH_NET_A + FLASH_SECTOR, "network slots adjacent");
_Static_assert(FLASH_CTR_A == FLASH_NET_B + FLASH_SECTOR, "counter log after network");
_Static_assert(FLASH_SLOTS_BEGIN == 0x000000u && FLASH_SLOTS_END == 0x100000u, "slots: 1 MB");
_Static_assert(FLASH_RECORDS_BEGIN == 0x102000u && FLASH_RECORDS_END == 0x106000u,
               "records: network and counter log");
_Static_assert(FLASH_BOOT_BEGIN == 0x106000u && FLASH_BOOT_END == 0x108000u,
               "boot state (#20) at 0x106000-0x107FFF");
_Static_assert(FLASH_RECORDS_END <= FLASH_BOOT_BEGIN, "records and boot state apart");
_Static_assert(FLASH_ETAG_A == FLASH_BOOT_B + FLASH_SECTOR, "ETag record after the boot state");
_Static_assert(FLASH_ETAG_B == FLASH_ETAG_A + FLASH_SECTOR, "ETag slots adjacent");
_Static_assert(FLASH_ETAG_BEGIN == 0x108000u && FLASH_ETAG_END == 0x10A000u,
               "ETag record (#59) at 0x108000-0x109FFF");
_Static_assert(FLASH_BOOT_END <= FLASH_ETAG_BEGIN, "boot state and ETag record apart");
_Static_assert(FLASH_DEVLIST_A == FLASH_ETAG_B + FLASH_SECTOR, "device list after the ETag record");
_Static_assert(FLASH_DEVLIST_B == FLASH_DEVLIST_A + FLASH_SECTOR, "device list slots adjacent");
_Static_assert(FLASH_DEVLIST_BEGIN == 0x10A000u && FLASH_DEVLIST_END == 0x10C000u,
               "device list record (#61) at 0x10A000-0x10BFFF");
_Static_assert(FLASH_ETAG_END <= FLASH_DEVLIST_BEGIN, "ETag and device list records apart");
_Static_assert(FLASH_DEVLIST_END <= FLASH_SIZE, "writable areas inside the chip");
_Static_assert(FLASH_SRV_A == FLASH_DEVLIST_END && FLASH_SRV_B == FLASH_SRV_A + FLASH_SECTOR,
               "server record (#93) at 0x10C000-0x10DFFF, after the device list");
_Static_assert(FLASH_SRV_A % FLASH_SECTOR == 0 && FLASH_SRV_B + FLASH_SECTOR <= FLASH_SIZE,
               "server record sectors aligned, inside the chip");
/* No writable area reaches the server record: the firmware cannot erase or
 * program it (src/mx25r.c guard()). Every area ends at or before
 * FLASH_DEVLIST_END, the highest. */
_Static_assert(FLASH_SLOTS_END <= FLASH_SRV_A && FLASH_RECORDS_END <= FLASH_SRV_A
                   && FLASH_BOOT_END <= FLASH_SRV_A && FLASH_ETAG_END <= FLASH_SRV_A
                   && FLASH_DEVLIST_END <= FLASH_SRV_A,
               "the firmware cannot erase or program the server record sectors");
_Static_assert(FLASH_SLOTS_END % FLASH_SECTOR == 0 && FLASH_RECORDS_BEGIN % FLASH_SECTOR == 0
                   && FLASH_RECORDS_END % FLASH_SECTOR == 0 && FLASH_BOOT_END % FLASH_SECTOR == 0
                   && FLASH_ETAG_BEGIN % FLASH_SECTOR == 0 && FLASH_ETAG_END % FLASH_SECTOR == 0
                   && FLASH_DEVLIST_BEGIN % FLASH_SECTOR == 0
                   && FLASH_DEVLIST_END % FLASH_SECTOR == 0,
               "sector aligned");

#endif
