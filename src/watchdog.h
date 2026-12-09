#ifndef WATCHDOG_H
#define WATCHDOG_H

#include <stdint.h>

/* Independent watchdog (LSI, 17-47 kHz, 32 kHz typical:
 * docs/datasheets/stm32f411ce.txt:5028). Prescaler /64, reload 1500: timeout
 * 2.0 s (47 kHz) .. 3.0 s (32 kHz) .. 5.6 s (17 kHz). */
#define WDG_PRESCALER_DIV 64
#define WDG_RELOAD        1500

/* Task check-in bits, set by each task at least once per kick window. */
enum wdg_task { WDG_RADIO = 1u << 0, WDG_NET = 1u << 1, WDG_HOUSEKEEPING = 1u << 2 };
#define WDG_ALL (WDG_RADIO | WDG_NET | WDG_HOUSEKEEPING)

/* Logs the reset cause from RCC_CSR, keeps the word for
 * watchdog_reset_csr() and clears the flags (RMVF). Call after log_init(),
 * before the scheduler. The bootloader (src/boot/) never reads or clears
 * RCC_CSR, so the flags are still those of the reset that started it. */
void watchdog_log_reset_cause(void);
/* RCC_CSR as watchdog_log_reset_cause() read it, before RMVF. */
uint32_t watchdog_reset_csr(void);

/* RCC_CSR reset flags (rm0383.txt, RCC_CSR; checked against libopencm3 in
 * watchdog.c). */
#define WDG_CSR_IWDGRSTF (1u << 29)
#define WDG_CSR_SFTRSTF  (1u << 28)

/* The reset cause as the stock firmware reports it in fw/state TLV 0x0180
 * (#59; its table at 0x59cd6, ~/ib01-backups/p82/parity-docs/uplink-tlvs.md
 * section 1): 2 for an IWDG reset, else 4 for a software reset
 * (SYSRESETREQ: d/reboot, the update's restart, an OpenOCD reset), else 0
 * (power-on, pin, brown-out). Hardware independent (host test). */
static inline uint8_t watchdog_stock_reset_code(uint32_t csr) {
    return (csr & WDG_CSR_IWDGRSTF) ? 2u : (csr & WDG_CSR_SFTRSTF) ? 4u : 0u;
}

/* Sets DBGMCU_APB1_FZ.DBG_IWDG_STOP (so a halt in the debugger does not
 * reset the board) and starts the IWDG. It cannot be stopped afterwards. */
void watchdog_start(void);

/* Atomic; any task. */
void watchdog_checkin(enum wdg_task who);

/* Reload the IWDG unconditionally. Only for housekeeping (through
 * watchdog_kick_if_alive) and the panic flasher in log.c. */
void watchdog_kick(void);

/* Housekeeping only: kick the IWDG if every task in WDG_ALL checked in since
 * the last call, then clear the flags. Returns the missing bits (0 = kicked). */
uint32_t watchdog_kick_if_alive(void);

#endif
