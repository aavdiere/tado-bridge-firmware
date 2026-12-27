#ifndef STORE_H
#define STORE_H

/* Identity record (#21, #39), network record and counter log in external flash
 * (#37), config ETag record (#59), device list record (#61), server record
 * (#93), docs/design.md "Slotted records" and "Counter log". Hardware
 * independent: the flash is reached through the three store_port_*
 * functions below (src/store_port.c on the bridge, flash models with power
 * cuts in tests/host/test_store.c and test_identity.c, the sector image in
 * tools/identity/identity.c).
 * Radio task only on the bridge (it owns SPI1).
 *
 * Power-cut rules [I]:
 *   - A slotted record is written to the older or invalid slot: erase,
 *     check blank, program everything but the magic, read back, then
 *     program the magic (the commit mark) and read back the whole record.
 *     A record without its magic, or with a wrong CRC-32, does not exist,
 *     so a cut at any step leaves the other slot as the newest valid one.
 *   - A counter-log entry is a value and its bitwise inverse. Programming
 *     only clears bits, so a torn entry never has a matching pair; the
 *     highest valid entry is the reservation. A full sector moves on to the
 *     other one, which is erased first; the full one keeps the highest
 *     value until the first entry of the new one is written. The sector
 *     holding the highest valid entry is never erased: if every slot of
 *     the new sector fails, appends fail until the next boot.
 *
 * Nothing here logs, and no key byte leaves the structs the caller passes. */

#include "ccm.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* --- Port (provided by the platform) ---------------------------------------- */
/* Read any range. */
bool store_port_read(uint32_t addr, uint8_t *dst, size_t n);
/* Program 1..STORE_XFER_MAX bytes within one 256-byte page. */
bool store_port_program(uint32_t addr, const uint8_t *src, size_t n);
/* Erase the 4 KB sector at addr. */
bool store_port_erase(uint32_t addr);

#define STORE_XFER_MAX 64u   /* = MX25R_XFER_MAX */
#define STORE_SECTOR   4096u /* = FLASH_SECTOR, the erase unit */

/* --- Slotted records ------------------------------------------------------- */
/* magic u32 | version u16 | length u16 | seq u32 | payload | CRC-32, all
 * little endian; CRC-32 (IEEE 802.3, reflected) over everything before it. */
#define STORE_REC_HDR     12u
#define STORE_REC_PAYLOAD 64u /* largest payload */

/* The valid slot with the highest seq at slot_a or slot_a + 4 KB: true and
 * *seq set if there is one. Reads only the magic of a slot that is not ours
 * (the stock configuration may sit there). */
bool store_slot_load(uint32_t  slot_a,
                     uint32_t  magic,
                     uint16_t  version,
                     uint8_t  *payload,
                     uint16_t  len,
                     uint32_t *seq);
/* Writes a new generation into the older or invalid slot; *written (if
 * not NULL) is its seq. */
bool store_slot_write(uint32_t       slot_a,
                      uint32_t       magic,
                      uint16_t       version,
                      const uint8_t *payload,
                      uint16_t       len,
                      uint32_t      *written);

uint32_t store_crc32(const uint8_t *p, size_t n);

/* --- Identity record (#21, #39, #59) ---------------------------------------- */
/* The bridge's serial, EUI-64, (version 2 and 3) Ethernet MAC and (version
 * 3) auth/token credential, at FLASH_ID_A / FLASH_ID_B. Written once at
 * provisioning by the host tool (tools/identity/), which links this file
 * and calls store_id_write() against an image of the two sectors; the
 * firmware only loads it (its flash driver refuses writes there).
 *
 * Three versions under one magic, one slot rule: a slot holds a version 1,
 * 2 or 3 record, the newest slot of any version is the identity, and a
 * write goes to the slot that is not the newest of any version (with the
 * next seq above both). A firmware from before #39 knows version 1 only, one
 * from before #59 versions 1 and 2: for them a record of a later version
 * does not exist, and they use a record they know in the other slot if
 * there is one.
 *
 * The credential (#59) is the 16-byte value the stock bridge sends as TLV
 * 0x0007 in POST auth/token, a per-device constant kept in the stock
 * factory configuration page (docs/design.md "Identity record v3 (#59)").
 * Secret like the network key: never logged, wiped from copies here. */
#define STORE_ID_MAGIC      0x314E4449u /* "IDN1" */
#define STORE_ID_V1         1u          /* serial, EUI-64 */
#define STORE_ID_V2         2u          /* serial, EUI-64, Ethernet MAC (#39) */
#define STORE_ID_V3         3u          /* serial, EUI-64, MAC or zero, credential (#59) */
#define STORE_ID_SERIAL_MAX 16u
#define STORE_ID_CRED_LEN   16u
#define STORE_ID_LEN_V1     24u /* serial[16] ASCII, zero padded | EUI-64[8] */
#define STORE_ID_LEN_V2     30u /* the version 1 payload | MAC[6] */
#define STORE_ID_LEN_V3     46u /* the version 2 payload (MAC all zero: none) | credential[16] */
#define STORE_ID_LEN_MAX    STORE_ID_LEN_V3

struct store_id {
    char    serial[STORE_ID_SERIAL_MAX + 1u]; /* NUL terminated */
    uint8_t eui64[8];                         /* stored order, 00 1b c5 first (docs/build.md P4) */
    bool    has_mac;                          /* version 2 or 3: mac is the bridge's Ethernet MAC */
    uint8_t mac[6];                           /* transmission order; zero without has_mac */
    bool    has_cred;                         /* version 3: cred is the auth/token credential */
    uint8_t cred[STORE_ID_CRED_LEN];          /* TLV 0x0007's value; zero without has_cred */
};

/* Is this an identity the bridge may use? Serial: 3 to 16 characters, two
 * capital letters then capital letters or digits, as tanoclo keys its
 * `devices` table ("IB" and 10 digits for a bridge), NUL after it. EUI-64:
 * tado's OUI 00 1b c5 first (the wire suffix the radio checks,
 * src/mac.c mac_eui_suffix). MAC, if has_mac: unicast (bit 0 of the first
 * octet clear) and not all zero; without has_mac it must be all zero.
 * Credential, if has_cred: neither all 0x00 nor all 0xFF (blank or erased);
 * without has_cred it must be all zero. */
bool store_id_valid(const struct store_id *id);
/* Payload layout: version 3 if id->has_cred, else version 2 if id->has_mac,
 * else version 1. False (and p, *version, *len zeroed) if
 * !store_id_valid(id). */
bool store_id_pack(const struct store_id *id,
                   uint8_t                p[STORE_ID_LEN_MAX],
                   uint16_t              *version,
                   uint16_t              *len);
/* p holds STORE_ID_LEN_V1, _V2 or _V3 bytes as the version says. Version 3:
 * has_mac if the MAC field is not all zero, has_cred always. False (and
 * *out zeroed) if the payload does not make a valid identity: unknown
 * version, padding not zero, serial, EUI-64, MAC or credential refused by
 * store_id_valid(). */
bool store_id_unpack(uint16_t version, const uint8_t *p, struct store_id *out);

/* The newest valid identity record of any version (highest seq; slot A on
 * equal seq), if store_id_unpack() accepts it. An older slot is not used
 * in its place: a newest record that is refused leaves the bridge without
 * identity. *version (if not NULL): the record's version. */
bool store_id_load(struct store_id *out, uint32_t *seq, uint16_t *version);
/* Host provisioning tool only: on the bridge, src/mx25r.c panics on a
 * write to the identity sectors. Refuses an invalid identity. */
bool store_id_write(const struct store_id *id, uint32_t *seq);

/* --- Network record -------------------------------------------------------- */
#define STORE_NET_MAGIC   0x3154454Eu /* "NET1" */
#define STORE_NET_VERSION 1u
#define STORE_NET_LEN     24u /* pan u16 | channel u8 | 0 u8 | key[16] | counter floor u32 */

struct store_net {
    uint16_t pan_id;
    uint8_t  channel;
    uint8_t  key[CCM_KEY_LEN];
    uint32_t counter_floor; /* counters below this were possibly used */
};

/* Is this a network the bridge may run? For now only the test channel (the
 * build's RADIO_NET_CHANNEL, src/txgate.h; docs/test-bench.md; never the
 * protected channel 26, except in a channel-26 build with the opt-in
 * RADIO_ALLOW_CH26, stage P7.1), and a PAN a network may have
 * (mac_pan_usable(): not 0xffff or 0xfffe). The PAN need not be tado's
 * 0xABCD (#43): the bridge uses the record's PAN in its wake-up frames and
 * beacon (src/network.c, src/txgate.h rule 7). */
bool store_net_allowed(const struct store_net *n);

/* The newest valid network record that store_net_allowed() accepts. */
bool store_net_load(struct store_net *out, uint32_t *seq);
/* The newest valid network record is one for a usable PAN
 * (mac_pan_usable()) on a channel of the plan other than this image's
 * (written by an image built for another RADIO_NET_CHANNEL, stage P7.1):
 * true, with its channel and seq. False for no record, a damaged or
 * unreadable one, one store_net_allowed() accepts, or one for an unusable
 * PAN or off the plan. Its key is never returned. */
bool store_net_other_channel(uint8_t *channel, uint32_t *seq);
/* Is there any network record at all, valid or not? Reads the first four
 * bytes of both slots: *any is true if either holds the record's magic,
 * which is programmed last (the commit mark), so a write that was cut
 * before it left no magic. False if a read failed. A network may be
 * created only where there has never been one (#19): with *any true and no
 * valid record, the record is damaged or refused (another channel), and
 * devices may still be paired to the network it held. */
bool store_net_probe(bool *any);
/* Refuses a network store_net_allowed() rejects. *seq (if not NULL): the
 * seq written. */
bool store_net_write(const struct store_net *n, uint32_t *seq);
/* Writes n, then loads the network as a boot would: true only if the
 * newest valid record is the one just written (its seq) and equal to n.
 * *out is the record read back (wiped on false), *seq its seq. */
bool store_net_commit(const struct store_net *n, struct store_net *out, uint32_t *seq);

/* --- Counter log ----------------------------------------------------------- */
#define STORE_CTR_ENTRY   8u
#define STORE_CTR_ENTRIES (STORE_SECTOR / STORE_CTR_ENTRY) /* 512 per sector */
#define STORE_CTR_AHEAD   4096u /* reserve this far ahead (freedo docs/PROTOCOL.md:1296-1298) */
#define STORE_CTR_LOW     2048u /* extend once less than this remains */

/* Forget what is known about the log (the next call scans it again). */
void store_ctr_forget(void);
/* Highest reservation in the log: false if the log cannot be read; *found
 * false if it holds no valid entry. */
bool store_ctr_highest(uint32_t *max, bool *found);

/* Boot, before the first frame: start from the highest reservation (or
 * floor if higher), then persist start + STORE_CTR_AHEAD. False, and
 * nothing may be sent, if that write fails or the counter space is used up.
 * *first: the first counter to use; *limit: the first one not reserved. */
bool store_counter_boot(uint32_t floor, uint32_t *first, uint32_t *limit);

/* Running: next is the next counter the coordinator would use (<= *limit).
 * Once less than STORE_CTR_LOW remains, persists next + STORE_CTR_AHEAD and
 * moves *limit there. False if that write failed (*limit unchanged; try
 * again later; once failed writes have used up the slots of the sector
 * after the highest entry's, it stays false until the next boot). */
bool store_counter_extend(uint32_t next, uint32_t *limit);
/* Would store_counter_extend(next, &limit) try a write (or report the
 * impossible next > limit)? No flash access: the radio task asks this on
 * every loop pass, to hold the coordinator for the write (#22). */
bool store_counter_due(uint32_t next, uint32_t limit);

/* --- Config ETag record (#59) --------------------------------------------- */
/* The ETag of the last config the server sent in answer to
 * GET d/<IB>/config, sent back with the next GET as stock does (owner
 * decision 2026-12-09, #59; docs/design.md "Implementation: config ETag
 * record (#59)"), at FLASH_ETAG_A / FLASH_ETAG_B in its own writable area
 * (src/flash_layout.h). The stock bridge keeps it as attribute 0x015a,
 * 8 bytes, in its external-flash configuration page, and clears it to
 * FF x 8 on a 4.xx answer other than 4.01 (P8.2 research, #59) [D].
 *
 * A CoAP ETag is 1 to 8 opaque bytes (RFC 7252 5.10.6, Table 4). len 0
 * means no ETag: never stored, or cleared. No record, or a damaged one,
 * also means no ETag: the cost of a lost ETag is one full config transfer
 * (2.05 instead of 2.03), never a wrong config. Not secret.
 *
 * A firmware from before #59 never reads, erases or programs these
 * sectors (its flash driver has no area there). */
#define STORE_ETAG_MAGIC   0x31475445u /* "ETG1" */
#define STORE_ETAG_VERSION 1u
#define STORE_ETAG_MAX     8u  /* RFC 7252 5.10.6: an ETag is at most 8 bytes */
#define STORE_ETAG_LEN     12u /* len u8 | 0 u8 | 0 u16 | etag[8], zero after len */

struct store_etag {
    uint8_t len; /* 0: none */
    uint8_t tag[STORE_ETAG_MAX];
};

/* len at most STORE_ETAG_MAX and every byte of tag from len on zero (one
 * way to write each value, so equal ETags compare equal as structs). */
bool store_etag_valid(const struct store_etag *e);
/* Same length and bytes. Both must be valid. */
bool store_etag_same(const struct store_etag *a, const struct store_etag *b);

/* The newest valid record's ETag (highest seq, slot A on equal seq), true
 * and *seq set if there is one; otherwise *out is none (len 0) and false.
 * A record whose payload store_etag_valid() refuses (or with a reserved
 * byte not zero) gives false, and an older slot is not used in its place,
 * as for the identity. */
bool store_etag_load(struct store_etag *out, uint32_t *seq);

/* Make the record hold e, with as few writes as possible (#59, wear: the
 * sectors are erased only when the ETag really changes):
 *   - e already what a boot would load (the newest valid record holds e,
 *     or e is none and there is no valid record): nothing is written,
 *     *wrote false, true;
 *   - otherwise one slotted-record write (src/store.h "Power-cut rules"),
 *     *wrote true, then a load as a boot would do it: true only if the
 *     newest valid record is the one just written (its seq, *seq) and
 *     holds e.
 * False without any flash access for an e store_etag_valid() refuses
 * (*wrote false). On a write that failed or was cut, a boot loads the old
 * ETag or the new one, never anything else, or none if the record was
 * damaged; any of them is safe (see above). Must run with the ETag area
 * selected on the bridge (src/etag.c). */
bool store_etag_save(const struct store_etag *e, bool *wrote, uint32_t *seq);

/* --- Device list record (#61) ---------------------------------------------- */
/* The devices of our network, kept over reboots (owner decision
 * 2026-12-10, docs/any-device-plan.md stage 1; docs/design.md
 * "Implementation: device list record (#61)"), at FLASH_DEVLIST_A /
 * FLASH_DEVLIST_B in its own writable area (src/flash_layout.h). A device
 * is its interface identifier of fe80::/64 (the address src/members.h
 * keys on), which for a tado device starts 02 1b c5 (its EUI-64, OUI
 * 00 1b c5 first, with the universal/local bit flipped, RFC 4944 6,
 * src/lowpan.c lowpan_iid_from_wire()).
 *
 * The record names the network it belongs to: net_id, a value derived
 * from the network's key (src/devlist.c), so that a list written for one
 * network is never taken for another (after a factory reset and a new
 * network, or a cut between the two erases of a factory reset). The store
 * only keeps it; it does not check it.
 *
 * Payload, version 1, 524 bytes: net_id[8] | n u8 | 0 u8 x 3 | iid[64][8],
 * the n devices first, zero after them. The struct below is the payload
 * byte for byte (all fields bytes). Not secret: net_id is a cut SHA-256
 * of the key, and the addresses go over the air in every frame.
 *
 * Larger than STORE_REC_PAYLOAD: the record is read and written in
 * STORE_XFER_MAX chunks with the CRC-32 computed on the way, never whole
 * in a buffer; the slot rule and the commit steps are the slotted
 * record's (src/store.h "Power-cut rules": the magic is programmed last).
 *
 * A firmware from before #61 never reads, erases or programs these
 * sectors (its flash driver has no area there). */
#define STORE_DEVLIST_MAGIC   0x314C5644u /* "DVL1" */
#define STORE_DEVLIST_VERSION 1u
#define STORE_DEVLIST_MAX     64u /* owner decision 2026-12-10: 64 devices */
#define STORE_DEVLIST_ID      8u
#define STORE_DEVLIST_LEN     (STORE_DEVLIST_ID + 4u + 8u * STORE_DEVLIST_MAX) /* 524 */

struct store_devlist {
    uint8_t net_id[STORE_DEVLIST_ID];
    uint8_t n;      /* devices listed, at most STORE_DEVLIST_MAX */
    uint8_t rsv[3]; /* zero */
    uint8_t iid[STORE_DEVLIST_MAX][8];
};

/* An interface identifier the list may hold: a tado device's (02 1b c5
 * first). */
bool store_devlist_entry_ok(const uint8_t iid[8]);
/* n at most STORE_DEVLIST_MAX, rsv zero, the first n entries
 * store_devlist_entry_ok() and all different, the others all zero (one
 * way to write each list). */
bool store_devlist_valid(const struct store_devlist *l);

/* The newest valid record (highest seq, slot A on equal seq): true, *out
 * and *seq set, if there is one and store_devlist_valid() accepts its
 * payload; otherwise false and *out all zero (no devices). A newest record
 * that is refused gives false, and an older slot is not used in its
 * place, as for the identity and the ETag. A slot that can't be read is
 * tried twice, then the older one is used. Whether out->net_id is the
 * running network's is the caller's to check. */
bool store_devlist_load(struct store_devlist *out, uint32_t *seq);

/* Make the record hold l->net_id and the first n entries of l->iid (the
 * rest of the payload written as zero; l->n and l->rsv are not read), with
 * as few writes as possible:
 *   - nothing is written (*wrote false, true) if the newest valid record
 *     already holds exactly that, or if n is 0 and there is no valid
 *     record, or the newest valid one is for another net_id or lists no
 *     device: a boot then loads no device for this network either way;
 *   - otherwise one slotted-record write, *wrote true, and the record read
 *     back as a boot would read it: true only if it is the newest valid
 *     record (*seq, its seq) and holds exactly that.
 * Only l->net_id and l->iid[0..n) are read, and they must not change
 * during the call (the flash driver serves the radio between its status
 * polls, src/mx25r.h, and a frame handled meanwhile may append to the
 * list after entry n; src/devlist.c). False without any flash access if n
 * is above STORE_DEVLIST_MAX or an entry is refused or repeated (*wrote
 * false). On a write that failed or was cut, a boot loads the old list or
 * the new one, or none if it was the first. Must run with the device list
 * area selected on the bridge (src/devlist.c). */
bool store_devlist_save(const struct store_devlist *l, unsigned n, bool *wrote, uint32_t *seq);

/* Erase both slots, A then B, each checked blank; B is erased even if A
 * failed. False if either failed. With the device list area selected
 * (src/devlist.c, factory reset). */
bool store_devlist_erase(void);

/* --- Server record (#93) ---------------------------------------------------- */
/* The tanoclo server the bridge connects to: host, port and the trust
 * anchor of its certificate (owner decision 2026-12-19, #93: one generic
 * release binary; docs/design.md "Server record (#93)"), at FLASH_SRV_A /
 * FLASH_SRV_B. Written by the host provisioning tool only
 * (tools/server/), which links this file and calls store_srv_write()
 * against an image of the two sectors; the firmware only loads it (both
 * sectors lie in no writable area of src/flash_layout.h, so src/mx25r.c
 * panics on a write there). Not secret: the host goes into the log, the
 * CA is a public certificate.
 *
 * Payload, version 1, 1608 bytes, every multi-byte field little endian:
 *   port u16 | host_len u8 | 0 u8 | ca_len u16 | 0 u16 |
 *   host[64] (host_len ASCII bytes, zero after) |
 *   ca[1536] (ca_len bytes, one X.509 certificate in DER, zero after)
 * Larger than STORE_REC_PAYLOAD: read and written in STORE_XFER_MAX
 * chunks with the CRC-32 computed on the way, as the device list record;
 * the slot rule and the commit steps are the slotted record's
 * (src/store.h "Power-cut rules": the magic is programmed last).
 *
 * Limits [I]: the host is at most 63 characters, as lwIP looks up a name
 * shorter than DNS_MAX_NAME_LENGTH (64) only (src/lwipopts.h;
 * vendor/lwip/src/core/dns.c dns_gethostbyname_addrtype()); the CA is at
 * most 1536 bytes, about 2.4 times tado's root (639 B DER) and 3.7 times
 * the bench CA (410 B) (docs/design.md "Heap in tado mode"). This build's
 * mbedTLS verifies ECDSA on P-256 only (src/tado_mbedtls_config.h), so
 * the CA must carry a P-256 key; the store does not parse it (src/tls.c
 * does, and fails closed). */
#define STORE_SRV_MAGIC      0x31565253u /* "SRV1" */
#define STORE_SRV_VERSION    1u
#define STORE_SRV_HOST_MAX   63u   /* characters */
#define STORE_SRV_HOST_FIELD 64u   /* bytes in the payload, zero after the host */
#define STORE_SRV_CA_MIN     128u  /* smaller than any certificate with a P-256 key and signature */
#define STORE_SRV_CA_MAX     1536u /* bytes */
#define STORE_SRV_LEN        (8u + STORE_SRV_HOST_FIELD + STORE_SRV_CA_MAX) /* 1608 */

struct store_srv {
    uint16_t port;                       /* 1..65535 */
    uint16_t ca_len;                     /* STORE_SRV_CA_MIN..STORE_SRV_CA_MAX */
    char     host[STORE_SRV_HOST_FIELD]; /* NUL terminated, zero after the NUL */
    uint8_t  ca[STORE_SRV_CA_MAX];       /* DER, ca_len bytes, zero after */
};

/* A host name the bridge may connect to: 1 to STORE_SRV_HOST_MAX
 * characters (so no label is longer than RFC 1123's 63), labels of
 * letters, digits and hyphens, separated by
 * single dots, a label never starting or ending with a hyphen, no dot at
 * either end (RFC 1123 2.1). An IPv4 address in dotted form passes; the
 * firmware's TCP is IPv4 only (src/tls.c), so ':' never does. Not
 * NUL-terminated within STORE_SRV_HOST_FIELD bytes: refused. */
bool store_srv_host_ok(const char *host);
/* Shape of one DER certificate: ca_len in STORE_SRV_CA_MIN..MAX, an outer
 * SEQUENCE (0x30) whose definite length (short form, 0x81 or 0x82) covers
 * exactly ca_len bytes. Does not parse the certificate. */
bool store_srv_ca_shape_ok(const uint8_t *ca, size_t ca_len);
/* port not 0, store_srv_host_ok(host), every byte of host after its NUL
 * zero, store_srv_ca_shape_ok(), every byte of ca from ca_len on zero (one
 * way to write each record, so equal records compare equal as structs). */
bool store_srv_valid(const struct store_srv *s);

enum store_srv_result {
    STORE_SRV_NONE, /* no record: the first STORE_REC_HDR bytes of both slots are
                       blank (0xFF): never provisioned, or erased */
    STORE_SRV_OK,   /* *out is the newest valid record */
    STORE_SRV_BAD,  /* anything else: the newest valid record is refused by
                       store_srv_valid(); or no slot holds a valid record (magic,
                       version, length, CRC-32) but one is not blank (a damaged
                       record, another version, other data); or a read failed */
};

/* The newest valid record (magic, version, length, CRC-32; highest seq,
 * slot A on equal seq, as store_slot_load()). STORE_SRV_OK only if
 * store_srv_valid() accepts it; a newest record that is refused gives
 * STORE_SRV_BAD, and an older slot is not used in its place, as for the
 * identity. A record of another version is not ours (not valid), as for
 * the identity: the other slot's is used if valid. *out is all zero
 * unless STORE_SRV_OK; *seq set on STORE_SRV_OK. Reads only the first
 * STORE_REC_HDR bytes of a slot that is not ours. */
enum store_srv_result store_srv_load(struct store_srv *out, uint32_t *seq);
/* Host provisioning tool only: on the bridge, src/mx25r.c panics on a
 * write to the server record sectors. Writes a new generation into the
 * older or invalid slot (erase, check blank, everything but the magic,
 * then the magic, each chunk read back) and reads it back as a boot would:
 * true only if it is then the newest valid record, equal to *s. Refuses a
 * record store_srv_valid() refuses, without any flash access. */
bool store_srv_write(const struct store_srv *s, uint32_t *seq);

/* --- Factory reset (P6, docs/design.md "Lifecycle") ------------------------- */
/* Erases both network slots, then, only once both read back blank, both
 * counter-log sectors. The identity sectors are not touched (and lie
 * outside the flash driver's write range, src/flash_layout.h). The order
 * keeps the counter log as long as any network record can still be loaded,
 * so a power cut at any step never leaves a network whose counters restart
 * below ones already used on the air: a cut leaves the old network (with
 * its whole counter log), a damaged record (no key, no new network over
 * it), or no network. False if an erase failed or a sector did not read
 * back blank; the counter log is then untouched unless both network slots
 * were already blank. Call again to finish. */
bool store_factory_reset(void);

#endif
