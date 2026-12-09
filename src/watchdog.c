#include "watchdog.h"

#include "log.h"

#include <stdbool.h>

#include <libopencm3/stm32/iwdg.h>
#include <libopencm3/stm32/rcc.h>

#define DBGMCU_APB1_FZ (*(volatile uint32_t *)0xE0042008u) /* rm0383.txt:46197 */
#define DBG_IWDG_STOP  (1u << 12)

/* IWDG_PR holds a code, not the divider: code n divides by 4 << n
 * (rm0383.txt:23271-23281). watchdog_start() writes IWDG_PR_DIV64; the timeout
 * in watchdog.h and the boot log use WDG_PRESCALER_DIV. */
_Static_assert((4u << IWDG_PR_DIV64) == WDG_PRESCALER_DIV,
               "IWDG_PR_DIV64 does not divide by WDG_PRESCALER_DIV");

_Static_assert(WDG_CSR_IWDGRSTF == RCC_CSR_IWDGRSTF && WDG_CSR_SFTRSTF == RCC_CSR_SFTRSTF,
               "RCC_CSR reset flags");

static volatile uint32_t alive;
static uint32_t          reset_csr; /* written once before the scheduler starts */

uint32_t watchdog_reset_csr(void) {
    return reset_csr;
}

void watchdog_log_reset_cause(void) {
    uint32_t csr = RCC_CSR;
    reset_csr    = csr;
    LOG("reset: RCC_CSR %08lx:%s%s%s%s%s%s%s",
        (unsigned long)csr,
        (csr & RCC_CSR_IWDGRSTF) ? " IWDG" : "",
        (csr & RCC_CSR_WWDGRSTF) ? " WWDG" : "",
        (csr & RCC_CSR_SFTRSTF) ? " SOFTWARE" : "",
        (csr & RCC_CSR_PORRSTF) ? " POR/PDR" : "",
        (csr & RCC_CSR_PINRSTF) ? " PIN" : "",
        (csr & RCC_CSR_BORRSTF) ? " BOR" : "",
        (csr & RCC_CSR_LPWRRSTF) ? " LOWPOWER" : "");
    RCC_CSR |= RCC_CSR_RMVF;
}

/* Bounded wait for IWDG_SR bits to clear (the LSI domain needs a few LSI
 * cycles per update). ~50 ms worst case at 96 MHz; scheduler not running yet. */
#define IWDG_SR_WAIT_LOOPS 1500000u

static bool iwdg_sr_wait(uint32_t mask) {
    for (uint32_t n = IWDG_SR_WAIT_LOOPS; n; n--) {
        if (!(IWDG_SR & mask)) {
            return true;
        }
    }
    return false;
}

void watchdog_start(void) {
    DBGMCU_APB1_FZ |= DBG_IWDG_STOP;
    IWDG_KR = IWDG_KR_START;
    IWDG_KR = IWDG_KR_UNLOCK;
    bool ok = iwdg_sr_wait(IWDG_SR_PVU);
    IWDG_PR = IWDG_PR_DIV64;
    ok &= iwdg_sr_wait(IWDG_SR_PVU);
    IWDG_RLR = WDG_RELOAD;
    /* RVU must clear before the reload key, or the first window runs with the
     * reset value 0xFFF instead of WDG_RELOAD. */
    ok &= iwdg_sr_wait(IWDG_SR_RVU);
    IWDG_KR = IWDG_KR_RESET;
    if (!ok) {
        LOG("watchdog: WARNING IWDG_SR PVU/RVU did not clear in time, SR %08lx",
            (unsigned long)IWDG_SR);
    }
}

void watchdog_checkin(enum wdg_task who) {
    __atomic_fetch_or(&alive, (uint32_t)who, __ATOMIC_RELAXED);
}

void watchdog_kick(void) {
    IWDG_KR = IWDG_KR_RESET;
}

uint32_t watchdog_kick_if_alive(void) {
    uint32_t seen    = __atomic_exchange_n(&alive, 0, __ATOMIC_RELAXED);
    uint32_t missing = WDG_ALL & ~seen;
    if (missing == 0) {
        watchdog_kick();
    }
    return missing;
}
