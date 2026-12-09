#ifndef ETAG_H
#define ETAG_H

/* The config ETag kept over reboots (#59, owner decision 2026-12-09): the
 * ETag of the last config the server sent in answer to GET d/<IB>/config,
 * which the bridge sends back with its next GET so the server can answer
 * 2.03 Valid, as the stock bridge does with its attribute 0x015a
 * (docs/design.md "Implementation: config ETag record (#59)"). The record
 * format and the power-cut rules are the store's (src/store.h "Config ETag
 * record"); this module hands the value between the net task, which runs
 * the GET, and the radio task, which owns SPI1 and so the flash.
 *
 *   radio task: etag_boot() once after flash_boot(), then etag_due() and
 *               etag_run() at a quiet moment of its loop (flash work, #22);
 *   net task:   etag_ready(), etag_get(), etag_set(), etag_clear(). The net
 *               task is the only caller of etag_set() and etag_clear()
 *               (one writer), and never waits for the flash: the value
 *               holds in RAM at once, and the radio task writes it later.
 *
 * Wear [I]: a write erases one 4 KB sector (100,000 cycles each,
 * mx25r1635f.txt:142; the two slots take turns). Nothing is written when
 * the value the flash holds is asked for again (an unchanged ETag after
 * every hourly GET, a clear of an ETag already cleared), and at most one
 * write starts per ETAG_WRITE_GAP_MS (the first one after a boot at once),
 * the latest value winning: even a server or a bug that changes the ETag
 * on every request cannot erase the sectors more than 144 times a day in
 * all, more than 3 years of it before 200,000 erases.
 *
 * Hardware independent (tests/host/test_etag.c): the flash through
 * src/store.h, the ETag area through etag_port_area(), no logging (the
 * radio task logs the results, src/radio_flash.c). */

#include "store.h"

#include <stdbool.h>
#include <stdint.h>

/* At most one write per this long (see "Wear" above). Losing a value not
 * yet written costs one full config transfer at most, never a wrong
 * config (src/store.h). */
#define ETAG_WRITE_GAP_MS 600000u

/* --- Port ------------------------------------------------------------------- */
/* Select the flash driver's ETag area (true) or its default, the records
 * (false). src/store_port.c on the bridge, a model in the tests. */
void etag_port_area(bool etag);

/* --- Radio task --------------------------------------------------------------- */
struct etag_boot_info {
    bool     flash; /* the flash was read: writes will follow changes */
    bool     found; /* a valid record was found (its ETag may be none) */
    uint8_t  len;   /* the ETag's length, 0: none */
    uint32_t seq;   /* the record's seq, if found */
};
/* Once, after flash_boot() (flash_ok: it succeeded): loads the record if
 * flash_ok, then publishes the value to the net task. Without the flash
 * the ETag lives in RAM only, from none. */
void etag_boot(bool flash_ok, struct etag_boot_info *info);

/* A write is wanted and may start now (the value the net task holds is not
 * yet in the flash, and ETAG_WRITE_GAP_MS has passed since the last write
 * started). No flash access. While true, the radio task holds the
 * coordinator for the write, as for its other flash work. */
bool etag_due(uint32_t now_ms);

enum etag_run_rc {
    ETAG_RUN_IDLE,    /* nothing due, or the net task was changing the value: try again */
    ETAG_RUN_SAME,    /* the flash already holds the value: nothing written */
    ETAG_RUN_WRITTEN, /* written and read back as a boot would read it */
    ETAG_RUN_FAILED,  /* the write failed; tried again after ETAG_WRITE_GAP_MS */
};
/* At a quiet moment, if etag_due(): writes the net task's current value,
 * in the ETag area (selected for the write only, the records again
 * after). *len: the value's length, *seq: the record's seq (WRITTEN). */
enum etag_run_rc etag_run(uint32_t now_ms, uint8_t *len, uint32_t *seq);

/* --- Net task --------------------------------------------------------------------- */
/* etag_boot() has run: etag_get() and etag_set() work. Never false again
 * once true. */
bool etag_ready(void);
/* The ETag to send: *e is the last value set (or loaded at boot); len 0:
 * none, send no ETag option. False (and *e none) before etag_ready(). */
bool etag_get(struct store_etag *e);
/* The server sent a config with this ETag (1..STORE_ETAG_MAX bytes). False,
 * and nothing changes, before etag_ready() or for any other length. */
bool etag_set(const uint8_t *tag, uint8_t len);
/* The server refused the GET with a 4.xx other than 4.01 (as stock): no
 * ETag from now on. False before etag_ready(). */
bool etag_clear(void);

#endif
