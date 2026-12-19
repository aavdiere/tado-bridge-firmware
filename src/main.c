/* Startup delay, clock, RTT, LEDs and buttons, SPI1 for radio and flash,
 * FreeRTOS tasks, independent watchdog (#6, #7, #8, #9, #10). SPI2, the
 * ENC28J60 and lwIP are set up by the net task (#12, #13). */
#include "airtime.h"
#include "app.h"
#include "board.h"
#include "build_id.h"
#include "cc110l.h"
#include "clock.h"
#include "faults.h"
#include "image_desc.h"
#include "log.h"
#include "psa.h"
#include "radio.h"
#include "server_mode.h"
#include "spi1.h"
#include "timebase.h"
#include "watchdog.h"

#include "FreeRTOS.h"
#include "task.h"

#include <libopencm3/cm3/scb.h>
#include <libopencm3/cm3/vector.h>
#include <libopencm3/stm32/flash.h>
#include <libopencm3/stm32/pwr.h>
#include <libopencm3/stm32/rcc.h>

int main(void) {
    /* Our own vector table at 0x08010000 (#24). The bootloader sets VTOR
     * before the jump; set it again so a start by other means (a debugger
     * setting PC) still takes this image's handlers. No interrupt is
     * enabled before this point. */
    SCB_VTOR = (uint32_t)&vector_table;
    __asm__ volatile("dsb\n isb" ::: "memory");

    /* Radio CSn and flash CS# high before the delay (#28): otherwise PA4 and
     * PB9 float as inputs for 2 s and either device may see itself selected.
     * Two pins only; see board_cs_early(). */
    board_cs_early();

    /* Debugger attach safety: nothing else runs before this. Polls SysTick,
     * which FreeRTOS takes over at vTaskStartScheduler(); delay_ms() must not
     * be used after that. */
    delay_ms(2000);

    clock_init();
    timebase_init();
    faults_init();
    log_init();
    /* One log line holds 191 characters (src/log_fmt.h). The variant comes from
     * the build's switches themselves (RADIO_TX_ALLOWED, the CMake option;
     * radio_pair_scope(): a device named by PAIR_TARGET_EUI64 in a channel-26
     * build only, #62),
     * not from this text; "fw" is the image descriptor's fw_version (the
     * FW_VERSION build option, src/image_desc.c). */
    LOG("tado-bridge fw %lu: %s image (RADIO_TX_ALLOWED %d): radio link on channel %u, "
        "transmitter %s; network from flash",
        (unsigned long)image_desc.fw_version,
        RADIO_TX_ALLOWED ? "TRANSMIT" : "RECEIVE-ONLY",
        RADIO_TX_ALLOWED,
        RADIO_CHANNEL,
        RADIO_TX_ALLOWED ? "on, test channel only" : "switched off");
#if TXGATE_NET_ON_PROTECTED
    LOG("tado-bridge: CHANNEL 26 IMAGE (RADIO_NET_CHANNEL 26, RADIO_ALLOW_CH26 1): the protected "
        "channel, next to the stock network (stage P7.1)");
#endif
    /* The radio access mode (RADIO_PSA, src/psa.h, #80). */
#if RADIO_PSA
    LOG("tado-bridge: radio access POLITE SPECTRUM ACCESS (RADIO_PSA 1): %lu s per hour, Toff "
        "%lu ms, Ton %lu ms, listen %d dBm, listen before the Enhanced ACK",
        (unsigned long)(AIRTIME_BUDGET_US / 1000000u),
        (unsigned long)(PSA_TOFF_US / 1000u),
        (unsigned long)(PSA_TON_US / 1000u),
        PSA_CCA_BUSY_DBM);
#else
    LOG("tado-bridge: radio access 1 %% duty cycle (RADIO_PSA 0): %lu s per hour, listen %d dBm",
        (unsigned long)(AIRTIME_BUDGET_US / 1000000u),
        PSA_CCA_BUSY_DBM);
#endif
    /* Frame Pending follow-ups (RADIO_FP_COALESCE, src/csl.h, #76; on by
     * default since the owner's decision of 2026-12-19). */
#if RADIO_FP_COALESCE
    LOG("tado-bridge: frame pending follow-ups: on (RADIO_FP_COALESCE 1): a device's next "
        "frame follows its Enhanced ACK without a train");
#else
    LOG("tado-bridge: frame pending follow-ups: off (RADIO_FP_COALESCE 0): every frame behind "
        "a train");
#endif
    LOG("tado-bridge: pairing %s%s",
        !RADIO_TX_ALLOWED ? "off (receive-only image): the pair button opens no window"
                          : "in a window the owner opens (button, server), for ",
        !RADIO_TX_ALLOWED ? "" : radio_pair_scope());
    LOG("tado-bridge: build %s%s (commit from %s)",
        build_id,
        build_id_dirty ? ", tree dirty" : "",
        build_id_from);
#if SERVER_MODE_TADO
    LOG("tado-bridge: Ethernet with lwIP (DHCP, DNS), PA3 entropy and CTR_DRBG, TLS and "
        "WebSocket to TADO'S CLOUD directly (SERVER_MODE=tado)");
#else
    LOG("tado-bridge: Ethernet with lwIP (DHCP, DNS), PA3 entropy and CTR_DRBG, TLS and "
        "WebSocket to tanoclo");
#endif
    LOG("image: %lu bytes at %08lx, VTOR %08lx",
        (unsigned long)image_size(),
        (unsigned long)FWIMG_APP_BASE,
        (unsigned long)SCB_VTOR);
    watchdog_log_reset_cause();
    LOG("clock: SYSCLK %lu Hz, APB1 %lu Hz, APB2 %lu Hz, from %s",
        (unsigned long)clock_hz,
        (unsigned long)clock_apb1_hz,
        (unsigned long)clock_apb2_hz,
        clock_source_name(clock_status.source));
    if (clock_status.source != CLOCK_SRC_PLL_HSE) {
        LOG("clock: WARNING HSE PLL not used: %s (HSE wait %lu ms); HSI PLL: %s",
            clock_fault_name(clock_status.hse_fault),
            (unsigned long)clock_status.hse_ready_ms,
            clock_fault_name(clock_status.hsi_fault));
    } else {
        LOG("clock: HSE ready after %lu ms", (unsigned long)clock_status.hse_ready_ms);
    }
    LOG("clock: RCC_CR %08lx PLLCFGR %08lx CFGR %08lx FLASH_ACR %08lx PWR_CR %08lx",
        (unsigned long)RCC_CR,
        (unsigned long)RCC_PLLCFGR,
        (unsigned long)RCC_CFGR,
        (unsigned long)FLASH_ACR,
        (unsigned long)PWR_CR);

    board_init(); /* starts with the radio and flash chip selects high (#28) */
    log_lock_init();
    spi1_init();
    app_create_tasks();

    /* Watchdog last, right before the scheduler: 2.0-5.6 s timeout
     * (src/watchdog.h), kicked only by the housekeeping task. */
    watchdog_start();
    LOG("watchdog: IWDG started, /%d reload %d (2.0-5.6 s), frozen while halted",
        WDG_PRESCALER_DIV,
        WDG_RELOAD);
    vTaskStartScheduler();

    fw_panic("vTaskStartScheduler returned", __FILE__, __LINE__);
}
