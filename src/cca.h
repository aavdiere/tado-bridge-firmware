/* Clear channel assessment from RSSI samples (stage S4, #78, #83;
 * docs/polite-access-plan.md G1, G6, G9). Plain C, no hardware: the caller
 * reads the CC110L's RSSI register and feeds each reading with its time.
 *
 * The RSSI register updates continuously in RX until a sync word freezes
 * it (cc110l.txt:2113-2115), every 2 x BW / (8 x 2^FILTER_LENGTH): with
 * the 135.4 kHz filter (MDMCFG4 0xAA) and FILTER_LENGTH 1 (AGCCTRL0 0x91)
 * about every 59 us, each value the average of the channel over those 59
 * us (cc110l.txt:2123-2127; TI DN505 SWRA114D Equation 8, T2 <= 59.7 us
 * with AGCCTRL2 0x43). A listen must sample the register at most
 * CCA_GAP_MAX_US apart from its start to its verdict (the plan's G1 rule).
 * The coordinator's listen samples about every 50 us and the Enhanced
 * ACK's about every 6 us, both below the 59.7 us between updates, so they
 * read every update the chip makes inside the listen [I].
 *
 * Verdict, strictest first:
 *   CCA_BUSY_READ: a reading failed (SPI);
 *   CCA_BUSY_RSSI: a sample at or above the threshold. EN 300 220-2 V3.3.1
 *     4.6.1.0 asks for the average over the CCA interval below the
 *     threshold; every sample below it is stricter (the mean of samples
 *     below a value is below it);
 *   CCA_BUSY_GAP: two samples further apart than CCA_GAP_MAX_US, or the
 *     listen's start, or its verdict, further than that from the nearest
 *     sample, or no sample at all: the listen did not see the whole
 *     interval, so it does not count as clear;
 *   CCA_BUSY_SHORT: the verdict less than CCA_MIN_US after the listen's
 *     start: too short to count as a CCA interval, however quiet (a
 *     coordinator listen begun late, at its train's start, or a beacon
 *     listen whose task arrived close to the beacon's moment);
 *   CCA_CLEAR. */
#ifndef CCA_H
#define CCA_H

#include <stdbool.h>
#include <stdint.h>

/* Largest gap between two samples of one listen (polite-access-plan G1:
 * the pulsed-carrier test of V3.3.1 5.6.2.4.1 switches the carrier off for
 * 120-160 us every 10 times that; a listen that reads at least every 100
 * us cannot pass a carrier that is on for the rest). */
#define CCA_GAP_MAX_US 100u

/* Shortest listen that counts: the minimum CCA interval of EN 300 220-2
 * V3.3.1 Table 18 and EN 300 220-1 V3.1.1 Table 48, 160 us
 * (docs/polite-access-plan.md:45). Every listen of ours is planned longer
 * (coordinator 3.968 ms, Enhanced ACK 240 us, Enhanced Beacon about
 * 3.2 ms); this catches one that started late. */
#define CCA_MIN_US 160u

enum cca_verdict { CCA_CLEAR, CCA_BUSY_RSSI, CCA_BUSY_GAP, CCA_BUSY_SHORT, CCA_BUSY_READ };

struct cca {
    uint32_t begin_us, last_us;
    uint32_t samples;
    uint32_t max_gap_us; /* the largest gap so far, start to the first sample included */
    int      max_x2;     /* highest sample, half dB */
    int      thr_x2;     /* busy at or above, half dB */
    bool     hit, read_failed;
};

/* A new listen from now_us, busy at or above thr_dbm. */
void cca_begin(struct cca *c, uint32_t now_us, int thr_dbm);

/* One RSSI reading taken at now_us: ok false if the read failed; x2 the
 * level in half dB (RSSI_dBm x 2). */
void cca_sample(struct cca *c, uint32_t now_us, bool ok, int x2);

/* The verdict at now_us (the end of the listen). */
enum cca_verdict cca_verdict(const struct cca *c, uint32_t now_us);

/* An RSSI register value (or the status byte appended to a packet) in half
 * dB: RSSI_dBm = signed / 2 - 74 at 868 MHz (cc110l.txt:2130-2144). */
static inline int cca_rssi_x2(uint8_t raw) {
    return (int)(int8_t)raw - 2 * 74;
}

#endif
