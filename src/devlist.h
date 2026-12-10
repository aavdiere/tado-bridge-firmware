#ifndef DEVLIST_H
#define DEVLIST_H

/* The devices of our network kept over reboots (#61, owner decision
 * 2026-12-10, docs/any-device-plan.md stage 1; docs/design.md
 * "Implementation: device list record (#61)"). The record format and its
 * power-cut rules are the store's (src/store.h "Device list record"); this
 * module keeps the list in RAM, decides when it is written, and hands the
 * list loaded at boot to the net task.
 *
 * A device enters the list on the same evidence that makes it a member
 * (src/members.h): it paired with us, or it sent an uplink that opened
 * under our network key. Both are seen in the radio task (src/link.c),
 * which calls devlist_heard(). Since #62 (review L3) a joiner enters it
 * already when its d/pair is sent (devlist_take()). At the next boot, src/members.h's sets (the
 * net task's for downlinks, the radio task's for the zone plane) start
 * from the list, so a server command reaches a paired device at once
 * after a restart; the uplink rule stays as a second source.
 *
 * The list belongs to one network: it is bound to a value derived from the
 * network's key (devlist_net_id()), and a record for another key is never
 * used. It only grows: a device leaves it only with the factory reset,
 * which erases it with the network record (devlist_erase()). Whether the
 * server can remove one device is not known (docs/open-questions.md).
 *
 *   radio task: devlist_boot() after flash_boot(), devlist_bind() when a
 *               network is activated (src/network.c), devlist_publish()
 *               after network_boot(), devlist_heard() from src/link.c,
 *               devlist_due() / devlist_run() at a quiet moment of its
 *               loop, devlist_erase() in the factory reset;
 *   net task:   devlist_ready(), devlist_count(), devlist_entry().
 *
 * Writes and wear [I]: a write is one 4 KB sector erase (the two slots in
 * turn, 100,000 cycles each, mx25r1635f.txt:142) and happens only when the
 * list holds a device the flash does not yet hold. The list only grows and
 * holds at most STORE_DEVLIST_MAX devices, so a network costs at most 64
 * writes that succeed, plus failed ones at most one per DEVLIST_GAP_MS.
 * A device that paired is written at the next quiet moment; a device
 * first heard by an uplink waits until DEVLIST_GAP_MS after the boot or
 * the last write, so after an update from an image without the list the
 * devices heard in the first minutes go in one write.
 *
 * Hardware independent (tests/host/test_devlist.c): the flash through
 * src/store.h, the device list area through devlist_port_area(), no
 * logging (the radio task logs, src/radio_flash.c). */

#include "store.h"

#include <stdbool.h>
#include <stdint.h>

/* A device first heard by an uplink is written at most this long after
 * the boot or the last write (and a failed write is tried again after
 * this long). */
#define DEVLIST_GAP_MS 600000u

/* --- Port ------------------------------------------------------------------- */
/* Select the flash driver's device list area (true) or its default, the
 * records (false). src/store_port.c on the bridge, a model in the tests. */
void devlist_port_area(bool devlist);

/* The value a list is bound to: the first STORE_DEVLIST_ID bytes of
 * SHA-256("tado-bridge device list v1" | PAN u16 LE | channel u8 | key).
 * A new network has a new random key (src/network.c), so its value
 * differs from every earlier one's; the key cannot be got back from it. */
void devlist_net_id(uint16_t      pan,
                    uint8_t       channel,
                    const uint8_t key[16],
                    uint8_t       id[STORE_DEVLIST_ID]);

/* --- Radio task --------------------------------------------------------------- */
struct devlist_boot_info {
    bool     flash; /* the flash was read */
    bool     found; /* a valid record was found */
    unsigned n;     /* devices in it */
    uint32_t seq;   /* its seq */
};
/* Once, after flash_boot() (flash_ok: it succeeded), before
 * network_boot(): loads the record if flash_ok. The list is empty and
 * bound to no network until devlist_bind(). */
void devlist_boot(bool flash_ok, uint32_t now_ms, struct devlist_boot_info *info);

enum devlist_bind_rc {
    DEVLIST_BIND_LOADED, /* the record loaded at boot is this network's: its devices */
    DEVLIST_BIND_NONE,   /* no record (or no flash, or a damaged one): no devices */
    DEVLIST_BIND_OTHER,  /* the record loaded at boot is not used (another network's, or
                          * a later bind): no devices */
    DEVLIST_BIND_SAME,   /* already bound to this network: unchanged */
};
/* A network was activated with its key set (src/network.c activate(), at
 * boot and after network_create()): the list is this network's from now
 * on. The first bind after devlist_boot() takes the loaded record's
 * devices if net_id is the record's; any other bind to a new value
 * empties the list. */
enum devlist_bind_rc devlist_bind(const uint8_t net_id[STORE_DEVLIST_ID]);

/* After network_boot(): the list as it now is goes to the net task
 * (devlist_ready()). Never false again once published. */
void devlist_publish(void);

/* A frame from the device at ipv6 opened under our network key and was
 * queued for the server (paired false), or the device just paired with us
 * (paired true): added if it is not listed yet and the list is bound and
 * not full (a link-local tado address only, src/store.h
 * store_devlist_entry_ok()); a listed device that paired and is not yet
 * in the flash is written at the next quiet moment (devlist_take()). No flash access: called by
 * src/link.c, possibly from inside flash work (src/mx25r.h serves the radio between status polls).
 */
void devlist_heard(const uint8_t ipv6[16], bool paired);

/* Pairing (#62): a device at ipv6 may pair without overflowing the list:
 * it is listed already, or the list has room, or no list is bound (no
 * network: nothing is added anyway). False only for a device not listed
 * while the list holds STORE_DEVLIST_MAX devices: such a device gets no
 * beacon (src/link.c), so a 65th device never takes the network key and
 * the tables sized like the list (members, relay peers, CSL anchors,
 * neighbours, 64 each) never have to drop a paired device for it. No
 * flash access; radio task (it is the list's writer). */
bool devlist_room(const uint8_t ipv6[16]);

/* Pairing (#62 review L3): the joiner at ipv6 is about to be handed the
 * network key (its d/pair, src/link.c pair_downlink()). It is listed now,
 * not on its 2.04, so that every device we hand the key to holds a list
 * entry: a 2.04 that is lost, or that comes after the exchange ended, can
 * no longer leave it unlisted while another joiner takes the last slot
 * (the 64-device check runs at beacon time). Listed as heard by an
 * uplink (paired false: written within DEVLIST_GAP_MS, never during an
 * exchange); its 2.04 (devlist_heard(.., true)) makes the write due at
 * once. False, counted as refused, if devlist_room() is false (the list
 * filled since its beacon): then the d/pair is not sent. A device that
 * never took the key keeps its entry: the list only grows. No flash
 * access; radio task. */
bool devlist_take(const uint8_t ipv6[16]);

/* A write is wanted and may start now (see "Writes and wear" above). No
 * flash access. While true, the radio task holds the coordinator for the
 * write, as for its other flash work. pairing: an exchange with a joiner
 * goes on (link_pair_engaged()); then only a paired device's write is
 * due, and the one waiting for DEVLIST_GAP_MS (a device first heard by an
 * uplink) waits until the exchange is over, so that its sector erase
 * (up to 240 ms with the coordinator held) never delays the exchange's
 * advertisement pair or d/pair (fw-reviewer L1 of #61). */
bool devlist_due(uint32_t now_ms, bool pairing);

enum devlist_run_rc {
    DEVLIST_RUN_IDLE,    /* nothing due */
    DEVLIST_RUN_SAME,    /* the flash already holds the list: nothing written */
    DEVLIST_RUN_WRITTEN, /* written and read back as a boot would read it */
    DEVLIST_RUN_FAILED,  /* the write failed; tried again after DEVLIST_GAP_MS */
};
/* At a quiet moment, if devlist_due(now_ms, pairing): writes the list as it is (devices
 * added during the write go in a later one), in the device list area
 * (selected for the write only, the records again after). *n: the devices
 * written, *seq: the record's seq (WRITTEN). */
enum devlist_run_rc devlist_run(uint32_t now_ms, bool pairing, unsigned *n, uint32_t *seq);

/* Factory reset (src/network.c network_factory_reset()): nothing is added
 * or written from now on, and both slots are erased in the device list
 * area. False if an erase failed or a sector did not read back blank. */
bool devlist_erase(void);

struct devlist_state {
    bool     bound;   /* a network is active, the list is its own */
    unsigned n;       /* devices listed in RAM */
    unsigned saved;   /* ... of which the flash holds the first */
    uint32_t refused; /* devlist_heard() calls since the boot for a device not
                       * listed while the list was full */
};
void devlist_state(struct devlist_state *s);

/* --- Net task --------------------------------------------------------------------- */
/* devlist_publish() has run. */
bool devlist_ready(void);
/* Devices listed now (0 before devlist_ready()). */
unsigned devlist_count(void);
/* The interface identifier of device i (below devlist_count()): false if
 * there is none, or if the radio task changed the list while it was
 * copied (ask again). */
bool devlist_entry(unsigned i, uint8_t iid[8]);

#endif
