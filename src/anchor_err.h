#ifndef ANCHOR_ERR_H
#define ANCHOR_ERR_H

/* The minute summary of the CSL anchor error (S2-1, #68,
 * docs/polite-access-plan.md "Stage S2"). Every Enhanced ACK of a device
 * to our Data frame refreshes its anchor; the coordinator works out how far
 * the device's sample was from where the old anchor put it (src/csl.h
 * struct csl_anchor_err) and hands it over in the transaction's report.
 * The errors of one minute are kept here, and the minute report prints,
 * per device (by its anchor table slot: no address in the log), the count,
 * min, median and max error, the oldest anchor and the base guard the
 * device needed: max(|error| - 30 ppm x age), the part of the guard that
 * src/csl.h's CSL_SAMPLE_GUARD_US covers (C1 of the plan).
 *
 * No line per ACK: the RTT buffer holds 1 KB (src/minute_slots.h). At most
 * ANCHOR_ERR_SAMPLES errors are kept per minute; more are counted, not kept.
 * The median of an even count is the lower one.
 *
 * Hardware independent; radio task only (the reports come from the
 * coordinator, the minute report from the task loop). Tests:
 * tests/host/test_anchor_err.c. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ANCHOR_ERR_SAMPLES 48u
/* Clock error the guard already allows for, in us per second of age
 * (src/csl.h CSL_GUARD_PPM). */
#define ANCHOR_ERR_PPM 30u
/* Longest text of a line (without CRLF): one log line holds 189 characters
 * and CRLF (src/log.c, src/log_fmt.h). */
#define ANCHOR_ERR_LINE_MAX 188u

struct anchor_err_sample {
    int32_t  err_us;
    uint16_t age_s; /* capped at 65535 */
    uint8_t  slot;
    uint8_t  pad;
};

struct anchor_err_minute {
    uint16_t                 n;        /* errors kept */
    uint16_t                 lost;     /* errors not kept: the minute's buffer was full */
    uint16_t                 first;    /* ACKs with no anchor before them */
    uint16_t                 no_stamp; /* ACKs whose end stamp was not usable */
    struct anchor_err_sample s[ANCHOR_ERR_SAMPLES];
};

/* One error, age in milliseconds. */
void anchor_err_add(struct anchor_err_minute *m, uint8_t slot, int32_t err_us, uint32_t age_ms);

/* Sort by slot, then error, for the lines below. Once per minute. */
void anchor_err_sort(struct anchor_err_minute *m);

/* Devices (slots) in a sorted minute. */
unsigned anchor_err_devices(const struct anchor_err_minute *m);

/* The next line of a sorted minute into out (at least
 * ANCHOR_ERR_LINE_MAX + 1 bytes): the first line (*pos == 0) carries the
 * minute's counts, the rest continue with the next devices. *pos is the
 * place of the next sample to print; it moves past the devices printed.
 * last: no line follows this one; devices that do not fit are counted at
 * its end. Returns false, and writes nothing, when there is nothing to
 * print: no line at all for a minute without an ACK, and none once every
 * device has been printed. Start a minute with *pos = 0; the caller
 * changes it no other way. */
bool anchor_err_line(const struct anchor_err_minute *m, unsigned *pos, bool last, char *out);

/* The wake train phase's minute (#91, src/csl_steer.h): the minute's
 * trains on an anchor, how many of them were steered (started earlier for
 * the phase) and by how much on average, how many had no drift estimate
 * for their device, how many were wide retries (on the retry phase), how
 * many new anchors kept an estimate that was dropped before 2026-12-17
 * (src/csl.h struct csl_stats), and every device's drift estimate, by its
 * anchor table slot (no address in the log), in thousandths of a ppm.
 * Lines:
 *   "csl: 60 s phase: short trains A, steered S (mean M us), no drift
 *    estimate N, wide W, drift kept K; drift ppm: s<slot> <+ppm.d> ..."
 *    and, if more devices
 *    have one, "csl: drift ppm, more: ...", the last line ending with
 *    "+K slots not shown" if some do not fit. */
#define ANCHOR_DRIFT_SLOTS 64u

struct anchor_drift_minute {
    uint32_t anchored, steered, shift_us, no_drift, wide, drift_kept;
    uint8_t  n;
    uint8_t  slot[ANCHOR_DRIFT_SLOTS];
    int16_t  mppm[ANCHOR_DRIFT_SLOTS];
};

/* As anchor_err_line(): the next line into out (ANCHOR_ERR_LINE_MAX + 1
 * bytes); *pos 0 for the first; false, and nothing written, when there is
 * nothing (more) to print: no line at all for a minute without a train on
 * an anchor and without an estimate. */
bool anchor_drift_line(const struct anchor_drift_minute *m, unsigned *pos, bool last, char *out);

#endif
