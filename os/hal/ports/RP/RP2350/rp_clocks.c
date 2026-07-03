/*
    ChibiOS - Copyright (C) 2006-2026 Giovanni Di Sirio.

    Licensed under the Apache License, Version 2.0 (the "License");
    you may not use this file except in compliance with the License.
    You may obtain a copy of the License at

        http://www.apache.org/licenses/LICENSE-2.0

    Unless required by applicable law or agreed to in writing, software
    distributed under the License is distributed on an "AS IS" BASIS,
    WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
    See the License for the specific language governing permissions and
    limitations under the License.
*/

/**
 * @file    RP2350/rp_clocks.c
 * @brief   RP2350 clock driver source.
 * @note    See RP2350 Datasheet 8 Clocks
 *
 * @addtogroup RP_CLOCKS
 * @{
 */

#include "hal.h"
#include "rp_clocks.h"

/*===========================================================================*/
/* Driver local definitions.                                                 */
/*===========================================================================*/

/**
 * @brief   Estimated ROSC frequency for early timing.
 * @note    RP2350 ROSC varies 4.6-19.6 MHz, we assume ~6 MHz.
 *          This gives roughly +/-60% accuracy which is acceptable for
 *          safety timeouts during early clock initialization.
 */
#define RP_ROSC_ASSUMED_HZ      6000000U

/**
 * @brief   Highest ROSC frequency, see @p RP_ROSC_ASSUMED_HZ.
 */
#define RP_ROSC_MAX_HZ          19600000U

#if (RP_CLOCK_DYNAMIC == TRUE) || (RP_QMI_USE_CONTINUOUS_READ == TRUE) ||   \
    (RP_QMI_MIN_DESELECT_NS > 0U) || (RP_QMI_CLKDIV > 0U) ||                \
    (RP_QMI_SET_QUAD_ENABLE == TRUE)
#define RAMFUNC __attribute__((noinline, section(".ramtext")))
#endif

/**
 * @brief   Most early TIMER0 ticks in a microsecond.
 * @note    Until @p rp_clock_init() starts the 1 us ticks a tick is
 *          @p RP_ROSC_ASSUMED_HZ / 1 MHz ROSC cycles; a wait scaled by
 *          this is long enough at the fastest ROSC.
 */
#define RP_ROSC_TICKS_PER_US                                                \
  ((RP_ROSC_MAX_HZ + RP_ROSC_ASSUMED_HZ - 1U) / RP_ROSC_ASSUMED_HZ)

/**
 * @brief   Regulator update timeout in microseconds.
 */
#define RP_VREG_UPDATE_TIMEOUT_US       1000U

/**
 * @brief   Time given to the core voltage to settle after an update, in
 *          microseconds.
 * @note    UPDATE_IN_PROGRESS tracks the register update, not the output
 *          voltage; pico-sdk waits 1 ms after a change before raising
 *          clk_sys.
 */
#define RP_VREG_SETTLE_US               1000U

#if (RP_QMI_USE_CONTINUOUS_READ == TRUE) || (RP_QMI_CLKDIV > 0U) ||         \
    (RP_QMI_SET_QUAD_ENABLE == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   Uncached, non-allocating, untranslated alias of the XIP window.
 * @note    Every read through it reaches the flash at the physical offset
 *          given, whatever address translation is in place.
 */
#define RP_XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE 0x1C000000U

/**
 * @brief   Physical flash offsets read to check continuous read.
 * @note    The address bits these put on IO0 during the first eight clocks
 *          of an EBh or BBh read are zero, as are bits 4 and 0 of the
 *          default mode byte, so a flash that ignores continuous read
 *          decodes the command-less checking reads as instruction 00h.
 */
#define RP_QMI_CHECK_OFFSET_A           0x00U
#define RP_QMI_CHECK_OFFSET_B           0x40U

/**
 * @brief   Busy-wait iterations for chip select to drop after a read.
 * @note    The QMI keeps chip select asserted for up to 3 x 64 system
 *          clocks after a read (M0_TIMING.COOLDOWN), continuing the burst
 *          when the next read is sequential. Each iteration takes several
 *          clocks.
 */
#define RP_QMI_DESELECT_WAIT_LOOPS      256U
#endif

#if (RP_QMI_SET_QUAD_ENABLE == TRUE) || defined(__DOXYGEN__)
/**
 * @name    Boot flash commands and status bits that set Quad Enable
 * @{
 */
#define RP_FLASH_CMD_WRITE_ENABLE       0x06U
#define RP_FLASH_CMD_READ_STATUS        0x05U
#define RP_FLASH_CMD_READ_STATUS2       0x35U
#define RP_FLASH_CMD_WRITE_STATUS2      0x31U
#define RP_FLASH_STATUS_WIP             0x01U
#define RP_FLASH_STATUS2_QE             0x02U
/** @} */

/**
 * @brief   Quad data width in M0_RFMT.
 */
#define RP_QMI_RFMT_DATA_WIDTH_Q        (2U << QMI_RFMT_DATA_WIDTH_Pos)

/**
 * @brief   Fastest direct mode SCK, in Hz.
 * @note    What the EFL driver's divider of 6 gives at the stock 150 MHz,
 *          the clock its status and ID reads run at.
 */
#define RP_QMI_DIRECT_MAX_HZ            25000000U

/**
 * @brief   Longest wait for a direct mode byte, in microseconds.
 * @note    A byte takes about 0.3 us at the clocks @p rp_qmi_init() runs
 *          at; the EFL driver allows the same.
 */
#define RP_QMI_DIRECT_TIMEOUT_US        1000U
#endif

/*===========================================================================*/
/* Driver exported variables.                                                */
/*===========================================================================*/

#if (RP_CLOCK_DYNAMIC == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   The clock configuration the system boots with.
 */
const halclkcfg_t hal_clkcfg_default = {
  .pll_sys_refdiv   = RP_PLL_SYS_REFDIV,
  .pll_sys_vco_freq = RP_PLL_SYS_VCO_FREQ,
  .pll_sys_postdiv1 = RP_PLL_SYS_POSTDIV1,
  .pll_sys_postdiv2 = RP_PLL_SYS_POSTDIV2,
  .qmi_clkdiv       = 0U,
  .vreg_mv          = RP_VREG_MV
};

/**
 * @brief   A reduced-frequency configuration, 96 MHz.
 * @note    Assumes the default 12 MHz crystal; rejected by validation
 *          on configurations where the VCO settings do not divide.
 */
const halclkcfg_t hal_clkcfg_low = {
  .pll_sys_refdiv   = RP_PLL_SYS_REFDIV,
  .pll_sys_vco_freq = 768000000U,
  .pll_sys_postdiv1 = 4U,
  .pll_sys_postdiv2 = 2U,
  .qmi_clkdiv       = 0U,
  .vreg_mv          = 0U
};

#if (RP_ALLOW_OVERCLOCK == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   An overclocked configuration, 200 MHz at 1.15 V.
 * @note    Outside the device specification. Assumes the default
 *          12 MHz crystal. The explicit flash divider yields a 50 MHz
 *          SCK, conservative for common flash devices.
 */
const halclkcfg_t hal_clkcfg_overclock = {
  .pll_sys_refdiv   = RP_PLL_SYS_REFDIV,
  .pll_sys_vco_freq = 1200000000U,
  .pll_sys_postdiv1 = 3U,
  .pll_sys_postdiv2 = 2U,
  .qmi_clkdiv       = 4U,
  .vreg_mv          = 1150U
};
#endif
#endif /* RP_CLOCK_DYNAMIC == TRUE */

/*===========================================================================*/
/* Driver local variables and types.                                         */
/*===========================================================================*/

#if (RP_CLOCK_DYNAMIC == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   Current clock point frequencies.
 * @details All-zero until the first successful runtime switch populates
 *          every entry; @p rp_clock_get_hz() serves the compile-time
 *          constants while the activation entry (@p RP_CLK_SYS, written
 *          last) is zero. Volatile: written on one core, read lock-free
 *          on the other.
 */
static volatile uint32_t rp_clock_points[RP_CLK_COUNT];

/**
 * @brief   Clock point table sequence counter.
 * @details Incremented to odd before and to even after every table
 *          update; lock-free readers on the other core retry while an
 *          update is in progress or has intervened. The first-switch
 *          activation is still gated on a non-zero @p RP_CLK_SYS entry.
 */
static volatile uint32_t rp_clock_seq;

/**
 * @brief   Effective QMI flash divider the system booted with, 1..256.
 * @details Captured on the first switch, before anything has changed
 *          it; zero means not yet captured (BSS state). The boot value
 *          is safe at the boot frequency, which is the highest the
 *          validation admits, therefore safe at every admitted
 *          frequency.
 */
static uint32_t rp_clock_boot_qmi_div;
#endif

#if (RP_QMI_USE_CONTINUOUS_READ == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   M0_RCMD of the bootrom's read, with a mode byte that keeps the
 *          flash out of continuous read.
 * @details Zero until @p rp_qmi_init() has put the flash in continuous
 *          read, or tried to.
 */
static uint32_t rp_qmi_rcmd_normal;

/**
 * @brief   The boot flash is in continuous read.
 */
static bool rp_qmi_continuous;
#endif

/*===========================================================================*/
/* Driver local functions.                                                   */
/*===========================================================================*/

/**
 * @brief   Safely programs and starts a tick generator.
 * @note    The CYCLES register must not be rewritten while the generator
 *          is running, the counter is only reloaded when it reaches zero
 *          so a live rewrite can produce one wrong-length tick period.
 *          Disable the generator and wait until it reports not running
 *          before reprogramming it.
 *
 * @param[in] index     tick generator index (TICKS_xxx)
 * @param[in] cycles    clk_ref cycles per tick
 */
static void rp_tick_start(uint32_t index, uint32_t cycles) {

  osalDbgAssert(index <= TICKS_RISCV, "invalid tick generator index");

  TICKS->TICK[index].CTRL = 0U;
  while ((TICKS->TICK[index].CTRL & TICKS_CTRL_RUNNING) != 0U) {
    /* Waiting for the tick generator to stop */
  }
  TICKS->TICK[index].CYCLES = cycles;
  TICKS->TICK[index].CTRL = TICKS_CTRL_ENABLE;
}

#if ((RP_CLOCK_DYNAMIC == TRUE) && (RP_ALLOW_OVERCLOCK == TRUE)) ||         \
    (RP_VREG_MV > 0U) || defined(__DOXYGEN__)
/**
 * @brief   Programs the core voltage regulator.
 * @details Millivolts are mapped onto the VSEL encoding (1100 mV is
 *          VSEL 0x0B, 50 mV per step); voltages above 1300 mV would
 *          require the POWMAN voltage-limit unlock and are rejected by
 *          validation. Software control through VREG requires the
 *          regulator control interface to be unlocked first
 *          (VREG_CTRL.UNLOCK); software cannot relock it, so repeating
 *          the unlock on every call is harmless. Every POWMAN write
 *          carries the password.
 *          An update still in progress is waited out before the write,
 *          and after the update the output is given
 *          @p RP_VREG_SETTLE_US to settle.
 * @note    Also called by @p rp_clock_init() before DATA/BSS
 *          initialization, it uses no static state.
 *
 * @param[in] mv            target voltage, 1100..1300 in steps of 50
 * @param[in] ticks_per_us  most TIMER0 ticks in a microsecond, 1 once
 *                          @p rp_clock_init() has started the 1 us ticks
 * @return                  @p true on regulator update timeout.
 */
static bool rp_clock_set_vreg(uint32_t mv, uint32_t ticks_per_us) {
  uint32_t vsel = 0x0BU + ((mv - 1100U) / 50U);
  uint32_t vreg;

  /* Unlocking the regulator control interface before writing VREG, the
     SET alias leaves the other VREG_CTRL fields untouched. */
  POWMAN->SET.VREG_CTRL = POWMAN_PASSWORD | POWMAN_VREG_CTRL_UNLOCK;

  if (halRegWaitAllClear32X(&POWMAN->VREG, POWMAN_VREG_UPDATE_IN_PROGRESS,
                            RP_VREG_UPDATE_TIMEOUT_US * ticks_per_us,
                            NULL)) {
    return true;
  }
  vreg = (POWMAN->VREG & 0xFFFFU & ~POWMAN_VREG_VSEL_Msk) |
         POWMAN_VREG_VSEL(vsel);
  POWMAN->VREG = POWMAN_PASSWORD | vreg;
  if (halRegWaitAllClear32X(&POWMAN->VREG, POWMAN_VREG_UPDATE_IN_PROGRESS,
                            RP_VREG_UPDATE_TIMEOUT_US * ticks_per_us,
                            NULL)) {
    return true;
  }
  halSftDelayX(RP_VREG_SETTLE_US * ticks_per_us);

  return false;
}
#endif

#if (RP_QMI_CLKDIV > 0U) || defined(__DOXYGEN__)
/**
 * @brief   Widens the boot flash divider for every clock up to PLL_SYS.
 * @details CLKDIV is the only timing field that may change while the QMI
 *          is reading, so this runs from flash and leaves RXDELAY to
 *          @p rp_qmi_init(). The divider is only raised, to the smallest
 *          value with which the RXDELAY in effect samples no later than
 *          the next SCK falling edge, valid at any clock, and no earlier
 *          after the launching edge than the board's timing does, valid
 *          at the PLL_SYS frequency. An uncached read puts the divider in
 *          effect before clk_sys changes.
 */
static void rp_qmi_widen_clkdiv(void) {
  uint32_t timing, div, rxdelay, sample;

  timing  = QMI->M0_TIMING;
  div     = (timing & QMI_TIMING_CLKDIV_Msk) >> QMI_TIMING_CLKDIV_Pos;
  rxdelay = (timing & QMI_TIMING_RXDELAY_Msk) >> QMI_TIMING_RXDELAY_Pos;

  /* The board's sample point, in half system clocks after the SCK falling
     edge that launches a bit.*/
  sample  = (uint32_t)RP_QMI_CLKDIV + (uint32_t)RP_QMI_RXDELAY;

  /* Zero encodes the widest divider, 256.*/
  if (div == 0U) {
    return;
  }
  if (div < rxdelay) {
    div = rxdelay;
  }
  if (div < (uint32_t)RP_QMI_CLKDIV) {
    div = (uint32_t)RP_QMI_CLKDIV;
  }
  if ((div + rxdelay) < sample) {
    div = sample - rxdelay;
  }
  if (div > 255U) {
    div = 0U;
  }

  QMI->M0_TIMING = (timing & ~QMI_TIMING_CLKDIV_Msk) | QMI_TIMING_CLKDIV(div);
  (void)*(volatile const uint32_t *)RP_XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE;
  __DSB();
}
#endif /* RP_QMI_CLKDIV > 0U */

#if (RP_QMI_MIN_DESELECT_NS > 0U) || defined(__DOXYGEN__)
/**
 * @brief   System clocks covering @p RP_QMI_MIN_DESELECT_NS.
 *
 * @param[in] sys_freq  clk_sys frequency in Hz
 * @return              The QMI MIN_DESELECT value, which may exceed the
 *                      field.
 */
static uint32_t rp_qmi_deselect_cycles(uint32_t sys_freq) {

  /* Rounded up twice, the result is never short of the requested time;
     the compile-time check bounds the product.*/
  return ((RP_QMI_MIN_DESELECT_NS * ((sys_freq + 999U) / 1000U)) +
          999999U) / 1000000U;
}

/**
 * @brief   Programs the QMI chip select high time between flash reads.
 * @details Runs from RAM so no XIP fetch from this core is in flight
 *          while the timing register changes.
 * @note    This function MUST be in RAM.
 *
 * @param[in] cycles    MIN_DESELECT value in system clocks, 0..31
 */
RAMFUNC static void rp_qmi_set_deselect(uint32_t cycles) {

  QMI->M0_TIMING = (QMI->M0_TIMING & ~QMI_TIMING_MIN_DESELECT_Msk) |
                   QMI_TIMING_MIN_DESELECT(cycles);
  (void)QMI->M0_TIMING;
  __DSB();
  __ISB();
}
#endif /* RP_QMI_MIN_DESELECT_NS > 0U */

#if (RP_QMI_USE_CONTINUOUS_READ == TRUE) || (RP_QMI_CLKDIV > 0U) ||         \
    (RP_QMI_SET_QUAD_ENABLE == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   Waits long enough for the QMI to drop chip select.
 * @note    This function MUST be in RAM.
 */
RAMFUNC static void rp_qmi_wait_deselect(void) {
  volatile uint32_t i;

  for (i = 0U; i < RP_QMI_DESELECT_WAIT_LOOPS; i++) {
  }
}
#endif

#if (RP_QMI_CLKDIV > 0U) || defined(__DOXYGEN__)
/**
 * @brief   Programs the boot flash divider and read sample delay.
 * @details RXDELAY may only change while the QMI is idle: the write waits
 *          until the last XIP read from this core has ended and chip
 *          select has dropped.
 * @note    This function MUST be in RAM, interrupts must be masked and the
 *          other core must not be executing from flash.
 *
 * @param[in] clkdiv    CLKDIV value, 1..255
 * @param[in] rxdelay   RXDELAY value, 0..7
 */
RAMFUNC static void rp_qmi_set_timing(uint32_t clkdiv, uint32_t rxdelay) {

  rp_qmi_wait_deselect();
  QMI->M0_TIMING = (QMI->M0_TIMING &
                    ~(QMI_TIMING_CLKDIV_Msk | QMI_TIMING_RXDELAY_Msk)) |
                   QMI_TIMING_CLKDIV(clkdiv) | QMI_TIMING_RXDELAY(rxdelay);
  (void)QMI->M0_TIMING;
  __DSB();
  __ISB();
}
#endif /* RP_QMI_CLKDIV > 0U */

#if (RP_QMI_USE_CONTINUOUS_READ == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   Puts the boot flash in continuous read and checks that it took.
 * @details One read goes out with the command and the continuous read mode
 *          byte, after which a flash that supports continuous read expects
 *          every read to start at the address, and M0_RFMT drops the
 *          command. Only one such read, a second command byte would reach
 *          the flash as address bits. It must start a transaction of its
 *          own, or the QMI continues the open burst and the mode byte is
 *          never sent. Two words read before and after must match; if they
 *          do not the command is restored, and one more read takes the
 *          flash out of continuous read if it entered it.
 * @pre     M0_RFMT sends the command and an 8-bit mode byte, M0_RCMD is
 *          @p rp_qmi_rcmd_normal.
 * @note    This function MUST be in RAM, interrupts must be masked and the
 *          other core must not be executing from flash.
 *
 * @return              @p true if the flash is in continuous read.
 */
RAMFUNC static bool rp_qmi_enter_continuous(void) {
  volatile const uint32_t *xip =
      (volatile const uint32_t *)RP_XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE;
  uint32_t ref_a, ref_b;
  bool ok;

  ref_a = xip[RP_QMI_CHECK_OFFSET_A / 4U];
  ref_b = xip[RP_QMI_CHECK_OFFSET_B / 4U];

  /* Erased flash reads the same as a bus nothing drives, it cannot show
     whether continuous read took.*/
  if ((ref_a == 0xFFFFFFFFU) && (ref_b == 0xFFFFFFFFU)) {
    return false;
  }

  QMI->M0_RCMD = (rp_qmi_rcmd_normal & ~QMI_RCMD_SUFFIX_Msk) |
                 QMI_RCMD_SUFFIX(RP_QMI_CONTINUOUS_READ_MODE);
  __DSB();
  rp_qmi_wait_deselect();
  (void)xip[RP_QMI_CHECK_OFFSET_A / 4U];
  __DSB();
  QMI->M0_RFMT &= ~QMI_RFMT_PREFIX_LEN;
  __DSB();

  ok = (xip[RP_QMI_CHECK_OFFSET_B / 4U] == ref_b) &&
       (xip[RP_QMI_CHECK_OFFSET_A / 4U] == ref_a);
  if (!ok) {
    QMI->M0_RCMD = rp_qmi_rcmd_normal;
    QMI->M0_RFMT |= QMI_RFMT_PREFIX_LEN;
    __DSB();
    rp_qmi_wait_deselect();
    (void)xip[RP_QMI_CHECK_OFFSET_A / 4U];
    __DSB();
  }
  __ISB();

  return ok;
}
#endif /* RP_QMI_USE_CONTINUOUS_READ == TRUE */

#if (RP_QMI_SET_QUAD_ENABLE == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   Waits for the direct mode interface to go idle, draining the RX
 *          FIFO.
 * @details A full RX FIFO can hold BUSY high, so it is drained while
 *          waiting. No timeout, as in the EFL driver's resynchronization:
 *          nothing read later can be trusted until the engine is idle.
 * @note    This function MUST be in RAM.
 */
RAMFUNC static void rp_qmi_direct_drain(void) {

  while (((QMI->DIRECT_CSR & QMI_DIRECT_CSR_BUSY) != 0U) ||
         ((QMI->DIRECT_CSR & QMI_DIRECT_CSR_RXEMPTY) == 0U)) {
    if ((QMI->DIRECT_CSR & QMI_DIRECT_CSR_RXEMPTY) == 0U) {
      (void)QMI->DIRECT_RX;
    }
  }
}

/**
 * @brief   Sends a command to the boot flash in direct mode, single width,
 *          in one chip select assertion.
 * @note    This function MUST be in RAM and the QMI in direct mode.
 *
 * @param[in] cmd       command byte
 * @param[in] n         bytes clocked after the command, 0 or 1
 * @param[in] tx        byte sent after the command when @p n is 1
 * @param[out] rxp      byte received with @p tx, may be @p NULL
 * @return              @p false if a byte did not complete in time.
 */
RAMFUNC static bool rp_qmi_direct_cmd(uint8_t cmd, uint32_t n, uint8_t tx,
                                      uint8_t *rxp) {
  uint32_t start = TIMER0->TIMERAWL;
  uint32_t received = 0U;
  uint8_t rx = 0U;
  bool ok = true;

  QMI->DIRECT_CSR |= QMI_DIRECT_CSR_ASSERT_CS0N;
  QMI->DIRECT_TX = cmd;
  if (n > 0U) {
    QMI->DIRECT_TX = tx;
  }
  while (received <= n) {
    if ((QMI->DIRECT_CSR & QMI_DIRECT_CSR_RXEMPTY) == 0U) {
      rx = (uint8_t)QMI->DIRECT_RX;
      received++;
    }
    else if ((uint32_t)(TIMER0->TIMERAWL - start) > RP_QMI_DIRECT_TIMEOUT_US) {
      ok = false;
      break;
    }
  }
  /* A byte still shifting would otherwise reach the next command.*/
  if (!ok) {
    rp_qmi_direct_drain();
  }
  QMI->DIRECT_CSR &= ~QMI_DIRECT_CSR_ASSERT_CS0N;
  (void)QMI->DIRECT_CSR;

  if (rxp != NULL) {
    *rxp = rx;
  }
  return ok;
}

/**
 * @brief   Sets the boot flash's Quad Enable bit if it is clear.
 * @details The rest of status register 2 is written back as read, so it is
 *          read twice and written only if both reads agree. The flash
 *          rejects reads until the write ends, so the wait for it has no
 *          timeout, as in the EFL driver: XIP cannot come back sooner. The
 *          write is waited for even if its byte timed out on this side, the
 *          chip select edge may still have started it.
 * @pre     The QMI read format still sends the command, so the flash takes
 *          serial commands.
 * @note    This function MUST be in RAM, interrupts must be masked and the
 *          other core must not be executing from flash.
 *
 * @param[in] clkdiv    direct mode SCK divider, 1..255
 */
RAMFUNC static void rp_qmi_set_quad_enable(uint32_t clkdiv) {
  uint8_t status, check;
  bool ok;

  rp_qmi_wait_deselect();
  QMI->DIRECT_CSR = QMI_DIRECT_CSR_EN | QMI_DIRECT_CSR_CLKDIV(clkdiv);
  rp_qmi_direct_drain();

  if (rp_qmi_direct_cmd(RP_FLASH_CMD_READ_STATUS2, 1U, 0U, &status) &&
      rp_qmi_direct_cmd(RP_FLASH_CMD_READ_STATUS2, 1U, 0U, &check) &&
      (check == status) &&
      ((status & RP_FLASH_STATUS2_QE) == 0U) &&
      rp_qmi_direct_cmd(RP_FLASH_CMD_WRITE_ENABLE, 0U, 0U, NULL)) {
    (void)rp_qmi_direct_cmd(RP_FLASH_CMD_WRITE_STATUS2, 1U,
                            (uint8_t)(status | RP_FLASH_STATUS2_QE), NULL);
    do {
      ok = rp_qmi_direct_cmd(RP_FLASH_CMD_READ_STATUS, 1U, 0U, &status);
    } while (!ok || ((status & RP_FLASH_STATUS_WIP) != 0U));
  }

  QMI->DIRECT_CSR = 0U;
  (void)QMI->DIRECT_CSR;
  __DSB();
  __ISB();
}
#endif /* RP_QMI_SET_QUAD_ENABLE == TRUE */

/*===========================================================================*/
/* Driver exported functions.                                                */
/*===========================================================================*/

/**
 * @brief   Initializes all clocks.
 * @note    Most of this is derived from the RP2350 datasheet which directly
 *          references suggested code from the Pico SDK which is Copyright
 *          2020 Raspberry Pi (Trading) Ltd and licensed under the
 *          BSD-3-Clause license. We always start with ROSC and then switch
 *          to XOSC.
 * @note    See RP2350 Datasheet 8.1.3.1 Clock Instances (Table 541)
 */
void rp_clock_init(void) {
  uint32_t cycles;

#if RP_CLOCK_DYNAMIC == TRUE
  {
    /* Deactivating the dynamic table explicitly: this code can run
       before CRT0 clears BSS and retained SRAM after a warm reset
       could otherwise present a stale table or an odd sequence to
       early callers. */
    unsigned i;

    for (i = 0U; i < RP_CLK_COUNT; i++) {
      rp_clock_points[i] = 0U;
    }
    rp_clock_seq = 0U;
    rp_clock_boot_qmi_div = 0U;
  }
#endif

  /* Copy .ramtext (RAMFUNC) section to SRAM before touching the PLL.
   *
   * CRT0 copies the vector table (INIT_VECTORS) and .data+.ramtext
   * (INIT_DATA) AFTER calling __early_init(), which is where this
   * function runs.  So when rp_clock_init() executes, the RAM fault
   * handlers aren't in RAM yet - their VMA addresses are correct but
   * the SRAM hasn't been populated.  If a fault occurs during the PLL
   * switch (e.g. XIP timing glitch at the new higher frequency) the
   * CPU jumps to the handler VMA (SRAM) but finds uninitialised memory,
   * causing a double-fault lockup at PC=0xEFFFFFFE.
   *
   * Fix: copy just the .ramtext region now, before XOSC/PLL init, so
   * the RAM fault handlers are live before the clock risk window.
   * The linker exports __ramfunc_start__ (VMA) and __textramfunc_base__
   * (LMA in flash) and __ramfunc_end__ (VMA end).
   */
  {
    extern uint32_t __ramfunc_start__;  /* VMA: destination in SRAM      */
    extern uint32_t __ramfunc_end__;    /* VMA: end of ramtext in SRAM    */
    /* LMA of ramtext is immediately after the last item in .data in flash.
     * The linker puts .ramtext inside the .data output section so its LMA
     * follows __textdata_base__ + (size of .data before ramtext).
     * We can compute it as: LMA = flash_base_of_.data + offset_of_ramtext.
     * The most portable way is to use __textdata_base__ and walk past .data.
     * ChibiOS ld exports __textdata_base__ for exactly this purpose. */
    extern uint32_t __textdata_base__; /* LMA: start of .data+ramtext in flash */
    extern uint32_t __data_base__;     /* VMA: start of .data in SRAM          */

    /* Compute LMA of ramtext = textdata_base + (ramtext_vma - data_vma). */
    /* volatile is REQUIRED: without it GCC recognises this word loop as a
     * memcpy() idiom and emits a call to memcpy. Once memcpy itself is
     * relocated into .ramtext (to keep it out of the XIP cache) that call
     * would target uninitialised SRAM - the very region this loop exists to
     * populate - and double-fault at boot. volatile forces the explicit copy. */
    volatile uint32_t *src = &__textdata_base__ +
                    (&__ramfunc_start__ - &__data_base__);
    volatile uint32_t *dst = &__ramfunc_start__;
    volatile uint32_t *end = &__ramfunc_end__;
    while (dst < end) {
      *dst++ = *src++;
    }
  }

  /* Start early tick generator for safety module timeouts. */
  rp_peripheral_unreset(RESETS_ALLREG_TIMER0);

  /* Configure tick generator for ~1 us ticks. */
  rp_tick_start(TICKS_TIMER0, RP_ROSC_ASSUMED_HZ / 1000000U);

  /* Clear clock resus that may be in an unknown state */
  CLOCKS->RESUS.CTRL = 0U;

  rp_xosc_init();

#if RP_QMI_CLKDIV > 0U
  /* Flash divider safe at the clock clk_sys is about to be parked on, with
     the timing a previous image may have left, and at the PLL_SYS
     frequency. The board's timing is applied by rp_qmi_init(). */
  rp_qmi_widen_clkdiv();
#endif

  /* Switch clk_sys and clk_ref to safe sources */
  CLOCKS->CLR.CLK[RP_CLK_SYS].CTRL = CLOCKS_CLK_SYS_CTRL_SRC_Msk;
  while ((CLOCKS->CLK[RP_CLK_SYS].SELECTED & 1U) == 0U) {
    /* Wait for clk_sys to switch to clk_ref */
  }
  CLOCKS->CLR.CLK[RP_CLK_REF].CTRL = CLOCKS_CLK_REF_CTRL_SRC_Msk;
  while ((CLOCKS->CLK[RP_CLK_REF].SELECTED & 1U) == 0U) {
    /* Wait for clk_ref to switch to ROSC */
  }

#if RP_VREG_MV > 0U
  /* Core voltage for the PLL_SYS frequency, set and settled while clk_sys
     still runs from the ring oscillator. */
  if (rp_clock_set_vreg(RP_VREG_MV, RP_ROSC_TICKS_PER_US)) {
    halSftFail("VREG update timeout");
  }
#endif

  /* Initialize PLL_SYS: 12 MHz * 125 / 5 / 2 = 150 MHz. */
  rp_pll_init(PLL_SYS, RP_PLL_SYS_REFDIV, RP_PLL_SYS_VCO_FREQ,
              RP_PLL_SYS_POSTDIV1, RP_PLL_SYS_POSTDIV2);

  /* Initialize PLL_USB: 12 MHz * 100 / 5 / 5 = 48 MHz. */
  rp_pll_init(PLL_USB, RP_PLL_USB_REFDIV, RP_PLL_USB_VCO_FREQ,
              RP_PLL_USB_POSTDIV1, RP_PLL_USB_POSTDIV2);

  /* CLK_REF = XOSC = 12 MHz */
  {
    uint32_t src = CLOCKS_CLK_REF_CTRL_SRC_XOSC >> CLOCKS_CLK_REF_CTRL_SRC_Pos;
    CLOCKS->CLK[RP_CLK_REF].DIV = 1U << 16;
    CLOCKS->XOR.CLK[RP_CLK_REF].CTRL =
        (CLOCKS->CLK[RP_CLK_REF].CTRL ^ (src << CLOCKS_CLK_REF_CTRL_SRC_Pos)) &
        CLOCKS_CLK_REF_CTRL_SRC_Msk;
    while ((CLOCKS->CLK[RP_CLK_REF].SELECTED & (1U << src)) == 0U) {
      /* Wait for switch to XOSC */
    }
  }

  /* CLK_SYS = PLL_SYS = 150 MHz */
  CLOCKS->CLR.CLK[RP_CLK_SYS].CTRL = CLOCKS_CLK_SYS_CTRL_SRC_Msk;
  while ((CLOCKS->CLK[RP_CLK_SYS].SELECTED & 1U) == 0U) {
    /* Wait for switch to clk_ref */
  }
  CLOCKS->XOR.CLK[RP_CLK_SYS].CTRL =
      (CLOCKS->CLK[RP_CLK_SYS].CTRL ^ CLOCKS_CLK_SYS_CTRL_AUXSRC_PLL_SYS) &
      CLOCKS_CLK_SYS_CTRL_AUXSRC_Msk;
  CLOCKS->SET.CLK[RP_CLK_SYS].CTRL = CLOCKS_CLK_SYS_CTRL_SRC_AUX;
  while ((CLOCKS->CLK[RP_CLK_SYS].SELECTED & 2U) == 0U) {
    /* Wait for switch to aux */
  }

  /* CLK_USB = PLL_USB = 48 MHz */
  CLOCKS->XOR.CLK[RP_CLK_USB].CTRL =
      (CLOCKS->CLK[RP_CLK_USB].CTRL ^ CLOCKS_CLK_USB_CTRL_AUXSRC_PLL_USB) &
      CLOCKS_CLK_USB_CTRL_AUXSRC_Msk;
  CLOCKS->CLK[RP_CLK_USB].DIV = 1U << 16;
  CLOCKS->SET.CLK[RP_CLK_USB].CTRL = CLOCKS_CLK_PERI_CTRL_ENABLE;

  /* CLK_ADC = PLL_USB = 48 MHz */
  CLOCKS->XOR.CLK[RP_CLK_ADC].CTRL =
      (CLOCKS->CLK[RP_CLK_ADC].CTRL ^ CLOCKS_CLK_ADC_CTRL_AUXSRC_PLL_USB) &
      CLOCKS_CLK_ADC_CTRL_AUXSRC_Msk;
  CLOCKS->CLK[RP_CLK_ADC].DIV = 1U << 16;
  CLOCKS->SET.CLK[RP_CLK_ADC].CTRL = CLOCKS_CLK_PERI_CTRL_ENABLE;

  /* CLK_PERI = CLK_SYS = 150 MHz */
  CLOCKS->XOR.CLK[RP_CLK_PERI].CTRL =
      (CLOCKS->CLK[RP_CLK_PERI].CTRL ^ CLOCKS_CLK_PERI_CTRL_AUXSRC_SYS) &
      CLOCKS_CLK_PERI_CTRL_AUXSRC_Msk;
  CLOCKS->CLK[RP_CLK_PERI].DIV = 1U << 16;
  CLOCKS->SET.CLK[RP_CLK_PERI].CTRL = CLOCKS_CLK_PERI_CTRL_ENABLE;

  /* Calculate cycles for 1us tick based on clk_ref frequency, RP_XOSCCLK
     is checked at compile time to be an integer number of MHz. */
  cycles = RP_XOSCCLK / 1000000U;

  /* Start tick generators */
  for (uint32_t i = 0U; i < 6U; i++) {
    rp_tick_start(i, cycles);
  }

}

/**
 * @brief   Returns the frequency of a clock in Hz.
 * @note    Uses compile-time constants so this function is safe to call
 *          before BSS/DATA initialization.
 *
 * @param[in] clk_index     clock index (RP_CLK_xxx)
 * @return                  clock frequency in Hz
 */
uint32_t rp_clock_get_hz(uint32_t clk_index) {

  osalDbgAssert(clk_index < RP_CLK_COUNT, "invalid clock index");

#if RP_CLOCK_DYNAMIC == TRUE
  /* The table stays zero (explicitly cleared at rp_clock_init() entry,
     again by the CRT0 BSS clear) until the first successful runtime
     switch populates every entry; falling through to the compile-time
     constants preserves the documented pre-initialization callability
     and the constants are correct by definition until that first
     switch. Reads are guarded by a sequence counter, a reader racing
     an update on the other core retries until it holds a consistent
     snapshot; the writer's update window is a handful of stores. */
  {
    uint32_t seq, value, active;

    do {
      seq = rp_clock_seq;
      __DMB();
      active = rp_clock_points[RP_CLK_SYS];
      value  = rp_clock_points[clk_index];
      __DMB();
    } while (((seq & 1U) != 0U) || (seq != rp_clock_seq));
    if (active != 0U) {
      return value;
    }
  }
#endif

  switch (clk_index) {
  case RP_CLK_REF:
    return RP_CLK_REF_FREQ;
  case RP_CLK_SYS:
    return RP_CLK_SYS_FREQ;
  case RP_CLK_PERI:
    return RP_CLK_PERI_FREQ;
  case RP_CLK_USB:
    return RP_CLK_USB_FREQ;
  case RP_CLK_ADC:
    return RP_CLK_ADC_FREQ;
  default:
    return 0U;
  }
}

#if (RP_CLOCK_DYNAMIC == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   Checks a clock configuration for validity.
 * @details Applies at runtime the same constraints the port enforces at
 *          compile time on the static configuration, including the
 *          RP2350-E12 clk_sys/clk_usb ratio.
 *
 * @param[in] ccp       pointer to a @p halclkcfg_t structure
 * @return              @p true if the configuration is acceptable.
 */
static bool rp_clock_config_valid(const halclkcfg_t *ccp) {
  uint32_t ref_freq, fbdiv, pdiv, sys_freq;

  if ((ccp->pll_sys_refdiv < 1U) || (ccp->pll_sys_refdiv > 63U)) {
    return false;
  }
  if ((RP_XOSCCLK % ccp->pll_sys_refdiv) != 0U) {
    return false;
  }
  ref_freq = RP_XOSCCLK / ccp->pll_sys_refdiv;
  if (ref_freq < 5000000U) {
    return false;
  }
  if ((ccp->pll_sys_vco_freq < RP_PLL_VCO_MIN_FREQ) ||
      (ccp->pll_sys_vco_freq > RP_PLL_VCO_MAX_FREQ)) {
    return false;
  }
  if ((ccp->pll_sys_vco_freq % ref_freq) != 0U) {
    return false;
  }
  fbdiv = ccp->pll_sys_vco_freq / ref_freq;
  if ((fbdiv < 16U) || (fbdiv > 320U)) {
    return false;
  }
  if ((ccp->pll_sys_postdiv1 < 1U) || (ccp->pll_sys_postdiv1 > 7U) ||
      (ccp->pll_sys_postdiv2 < 1U) ||
      (ccp->pll_sys_postdiv2 > ccp->pll_sys_postdiv1)) {
    return false;
  }
  pdiv = ccp->pll_sys_postdiv1 * ccp->pll_sys_postdiv2;
  if ((ccp->pll_sys_vco_freq % pdiv) != 0U) {
    return false;
  }
  sys_freq = ccp->pll_sys_vco_freq / pdiv;

#if RP_ALLOW_OVERCLOCK == TRUE
  if (sys_freq > RP_CLK_SYS_OVERCLOCK_MAX) {
    return false;
  }
  /* Regulator range: 1100..1300 mV in 50 mV steps, or untouched. */
  if (ccp->vreg_mv != 0U) {
    if ((ccp->vreg_mv < 1100U) || (ccp->vreg_mv > 1300U) ||
        ((ccp->vreg_mv % 50U) != 0U)) {
      return false;
    }
  }
#else
  /* Without overclocking support the port admits configurations up to
     the rated maximum, which may exceed a lower compile-time boot
     frequency; the regulator is off limits. */
  if (sys_freq > RP_CLK_SYS_MAX) {
    return false;
  }
  if (ccp->vreg_mv != 0U) {
    return false;
  }
#endif

  /* The boot flash divider is only known-safe up to the boot
     frequency; any target above it requires an explicit divider,
     whether overclocked or merely above a low boot configuration. */
  if ((sys_freq > RP_PLL_SYS_CLK) && (ccp->qmi_clkdiv == 0U)) {
    return false;
  }

  /* RP2350-E12: reliable USB operation requires clk_sys >= 1.1 *
     clk_usb; clk_usb stays at its fixed frequency across switches. The
     comparison is done in 64 bits, this is runtime arithmetic. */
  if (((uint64_t)sys_freq * 10ULL) < ((uint64_t)RP_CLK_USB_FREQ * 11ULL)) {
    return false;
  }

  if (ccp->qmi_clkdiv > 255U) {
    return false;
  }

  /* RXDELAY is not changed by a switch. Below it the divider would sample
     past the next SCK falling edge while clk_sys is parked on clk_ref.
     The boot divider (zero) is not below it: the boot ROM programs
     CLKDIV 3 and RXDELAY 2, and RP_QMI_RXDELAY above RP_QMI_CLKDIV is
     rejected with RP_CLOCK_DYNAMIC.*/
  if ((ccp->qmi_clkdiv != 0U) &&
      (ccp->qmi_clkdiv < ((QMI->M0_TIMING & QMI_TIMING_RXDELAY_Msk) >>
                          QMI_TIMING_RXDELAY_Pos))) {
    return false;
  }

#if RP_QMI_MIN_DESELECT_NS > 0U
  /* The chip select high time must still fit the field at the target.*/
  if (rp_qmi_deselect_cycles(sys_freq) >
      (QMI_TIMING_MIN_DESELECT_Msk >> QMI_TIMING_MIN_DESELECT_Pos)) {
    return false;
  }
#endif

  return true;
}

#if RP_ALLOW_OVERCLOCK == TRUE
/**
 * @brief   Returns the currently programmed regulator voltage in mV.
 */
static uint32_t rp_clock_get_vreg_mv(void) {
  uint32_t vsel = (POWMAN->VREG & POWMAN_VREG_VSEL_Msk) >>
                  POWMAN_VREG_VSEL_Pos;

  /* Encodings below 1.10 V exist (down to 0.55 V); reporting them as
     zero makes any upward request actually raise the regulator instead
     of underflowing into a nonsensically high reading. */
  if (vsel < 0x0BU) {
    return 0U;
  }
  return 1100U + ((vsel - 0x0BU) * 50U);
}
#endif /* RP_ALLOW_OVERCLOCK == TRUE */

/**
 * @brief   Reprograms the QMI flash clock divider.
 * @details Runs from RAM so no XIP fetch from this core is in flight
 *          while the timing register changes.
 * @note    This function MUST be in RAM.
 *
 * @param[in] clkdiv    new CLKDIV encoding, 0..255 where zero encodes
 *                      the effective divider 256
 */
RAMFUNC static void rp_clock_set_qmi_clkdiv(uint32_t clkdiv) {

  QMI->M0_TIMING = (QMI->M0_TIMING & ~QMI_TIMING_CLKDIV_Msk) |
                   QMI_TIMING_CLKDIV(clkdiv);
  (void)QMI->M0_TIMING;
  __DSB();
  __ISB();
}

/**
 * @brief   Switches to a different clock configuration.
 * @details The switch keeps every clock consumer within specification
 *          at all times: the flash divider is first widened to a value
 *          safe at both the current and the target frequency, clk_sys
 *          (and clk_peri with it) is parked on clk_ref through the
 *          glitchless mux while PLL_SYS relocks, then the final flash
 *          divider is applied. clk_ref, clk_usb and clk_adc are not
 *          touched, so kernel time (TIMER0, fed from clk_ref) and the
 *          48 MHz peripherals are unaffected.
 * @note    Running peripheral drivers whose bit rates derive from
 *          clk_sys/clk_peri keep their old divider settings; the
 *          application must restart them after a switch, they then
 *          recompute from the updated clock points.
 * @note    On SMP configurations the other core keeps executing during
 *          the switch (timing stays in specification throughout); it
 *          slows to the parked frequency while PLL_SYS relocks. Only
 *          local interrupts are masked, no kernel lock is taken.
 * @note    While PLL_SYS relocks the system transits through the
 *          reference frequency, transiently violating the RP2350-E12
 *          clk_sys/clk_usb ratio; do not switch while USB traffic is
 *          active. This mirrors the transition-window caveat of the
 *          other ports implementing this API.
 *
 * @param[in] ccp       pointer to a @p halclkcfg_t structure
 * @return              The operation status.
 * @retval false        if the switch operation succeeded.
 * @retval true         if the switch operation failed.
 *
 * @special
 */
bool hal_lld_clock_switch_mode(const halclkcfg_t *ccp) {
  uint32_t sys_freq, div_old, div_new, div_safe, primask;
#if RP_QMI_MIN_DESELECT_NS > 0U
  uint32_t cur_freq, sel_new, sel_safe;
#endif

  osalDbgCheck(ccp != NULL);

  if (!rp_clock_config_valid(ccp)) {
    return true;
  }
  sys_freq = ccp->pll_sys_vco_freq /
             (ccp->pll_sys_postdiv1 * ccp->pll_sys_postdiv2);

  /* Effective divider values: the CLKDIV encoding zero means divide by
     256, comparisons must never be done on raw encodings. The boot
     divider is captured on the first switch, before anything has
     changed it. */
  div_old = (QMI->M0_TIMING & QMI_TIMING_CLKDIV_Msk) >>
            QMI_TIMING_CLKDIV_Pos;
  div_old = (div_old == 0U) ? 256U : div_old;
  if (rp_clock_boot_qmi_div == 0U) {
    rp_clock_boot_qmi_div = div_old;
  }
  div_new  = (ccp->qmi_clkdiv != 0U) ? ccp->qmi_clkdiv
                                     : rp_clock_boot_qmi_div;
  div_safe = (div_new > div_old) ? div_new : div_old;

#if RP_QMI_MIN_DESELECT_NS > 0U
  /* Chip select high time likewise, safe at both frequencies before the
     switch: the higher one needs more system clocks.*/
  cur_freq = rp_clock_get_hz(RP_CLK_SYS);
  sel_new  = rp_qmi_deselect_cycles(sys_freq);
  sel_safe = rp_qmi_deselect_cycles((cur_freq > sys_freq) ? cur_freq
                                                          : sys_freq);
#endif

#if RP_ALLOW_OVERCLOCK == TRUE
  /* A raised core voltage must be stable before the frequency goes up;
     a timeout aborts the switch with the clocks untouched. */
  if ((ccp->vreg_mv != 0U) && (ccp->vreg_mv > rp_clock_get_vreg_mv())) {
    if (rp_clock_set_vreg(ccp->vreg_mv, 1U)) {
      return true;
    }
  }
#endif

  /* Only local interrupts are masked: the sequence touches no kernel
     state and taking the kernel lock here would stall the other core
     on any kernel entry for the whole PLL relock. */
  primask = __get_PRIMASK();
  __disable_irq();

  /* Flash divider safe at both the current and the target frequency
     before anything changes. */
  rp_clock_set_qmi_clkdiv(div_safe & 0xFFU);
#if RP_QMI_MIN_DESELECT_NS > 0U
  rp_qmi_set_deselect(sel_safe);
#endif

  /* Parking clk_sys on clk_ref through the glitchless mux; execution
     continues from flash at the reference frequency. */
  CLOCKS->CLR.CLK[RP_CLK_SYS].CTRL = CLOCKS_CLK_SYS_CTRL_SRC_Msk;
  while ((CLOCKS->CLK[RP_CLK_SYS].SELECTED & 1U) == 0U) {
    /* Waiting for clk_sys to run from clk_ref. */
  }

  /* Reprogramming PLL_SYS while nothing runs from it. */
  rp_pll_init(PLL_SYS, ccp->pll_sys_refdiv, ccp->pll_sys_vco_freq,
              ccp->pll_sys_postdiv1, ccp->pll_sys_postdiv2);

  /* Back onto the PLL through the glitchless mux. */
  CLOCKS->XOR.CLK[RP_CLK_SYS].CTRL =
      (CLOCKS->CLK[RP_CLK_SYS].CTRL ^ CLOCKS_CLK_SYS_CTRL_AUXSRC_PLL_SYS) &
      CLOCKS_CLK_SYS_CTRL_AUXSRC_Msk;
  CLOCKS->SET.CLK[RP_CLK_SYS].CTRL = CLOCKS_CLK_SYS_CTRL_SRC_AUX;
  while ((CLOCKS->CLK[RP_CLK_SYS].SELECTED & 2U) == 0U) {
    /* Waiting for clk_sys to run from PLL_SYS. */
  }

  /* Final flash divider for the new frequency; the encoding for the
     effective divider 256 is zero. */
  rp_clock_set_qmi_clkdiv(div_new & 0xFFU);
#if RP_QMI_MIN_DESELECT_NS > 0U
  rp_qmi_set_deselect(sel_new);
#endif

  /* Publishing the new frequencies under the sequence counter: odd
     while the table is inconsistent, readers retry across the window.
     Every entry is written on every switch because the table may have
     been cleared after a partial early population; RP_CLK_SYS doubles
     as the first-switch activation entry. */
  rp_clock_seq = rp_clock_seq + 1U;
  __DMB();
  rp_clock_points[RP_CLK_REF]  = RP_CLK_REF_FREQ;
  rp_clock_points[RP_CLK_USB]  = RP_CLK_USB_FREQ;
  rp_clock_points[RP_CLK_ADC]  = RP_CLK_ADC_FREQ;
  rp_clock_points[RP_CLK_PERI] = sys_freq;
  rp_clock_points[RP_CLK_SYS]  = sys_freq;
  __DMB();
  rp_clock_seq = rp_clock_seq + 1U;
  SystemCoreClock = sys_freq;

  __set_PRIMASK(primask);

#if RP_ALLOW_OVERCLOCK == TRUE
  /* A lowered voltage is applied only after the frequency has come
     down. A late regulator timeout is deliberately not reported: the
     clocks are already at the target and the voltage stays at its
     previous, higher and therefore safe, level - a missed power
     optimization must not make callers believe the frequency change
     failed and skip their driver restarts. */
  if ((ccp->vreg_mv != 0U) && (ccp->vreg_mv < rp_clock_get_vreg_mv())) {
    (void)rp_clock_set_vreg(ccp->vreg_mv, 1U);
  }
#endif

  return false;
}
#endif /* RP_CLOCK_DYNAMIC == TRUE */

#if (RP_QMI_USE_CONTINUOUS_READ == TRUE) ||                                 \
    (RP_QMI_MIN_DESELECT_NS > 0U) || (RP_QMI_CLKDIV > 0U) ||                \
    (RP_QMI_SET_QUAD_ENABLE == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   Applies the boot flash timing and read options.
 * @details With @p RP_QMI_SET_QUAD_ENABLE, sets the flash's Quad Enable
 *          bit if the bootrom found no quad read. Sets the divider and
 *          read sample delay from @p RP_QMI_CLKDIV and @p RP_QMI_RXDELAY,
 *          the chip select high time from @p RP_QMI_MIN_DESELECT_NS and,
 *          with @p RP_QMI_USE_CONTINUOUS_READ, puts the flash in
 *          continuous read if the bootrom's read format allows it.
 * @note    Called by @p hal_lld_init() before core 1 starts, interrupts
 *          are still masked there.
 *
 * @notapi
 */
void rp_qmi_init(void) {

#if RP_QMI_SET_QUAD_ENABLE == TRUE
  /* Every bootrom read format sends the command, which leaves the flash
     taking serial commands; quad data means QE is set already.*/
  if (((QMI->M0_RFMT & QMI_RFMT_PREFIX_LEN) != 0U) &&
      ((QMI->M0_RFMT & QMI_RFMT_DATA_WIDTH_Msk) != RP_QMI_RFMT_DATA_WIDTH_Q)) {
    rp_qmi_set_quad_enable((rp_clock_get_hz(RP_CLK_SYS) +
                            RP_QMI_DIRECT_MAX_HZ - 1U) / RP_QMI_DIRECT_MAX_HZ);
  }
#endif

#if RP_QMI_CLKDIV > 0U
  rp_qmi_set_timing(RP_QMI_CLKDIV, RP_QMI_RXDELAY);
#endif

#if RP_QMI_MIN_DESELECT_NS > 0U
  rp_qmi_set_deselect(rp_qmi_deselect_cycles(rp_clock_get_hz(RP_CLK_SYS)));
#endif

#if RP_QMI_USE_CONTINUOUS_READ == TRUE
  if (((QMI->M0_RFMT & QMI_RFMT_PREFIX_LEN) != 0U) &&
      ((QMI->M0_RFMT & QMI_RFMT_SUFFIX_LEN_Msk) ==
       QMI_RFMT_SUFFIX_LEN(QMI_RFMT_SUFFIX_LEN_8))) {
    rp_qmi_rcmd_normal = QMI->M0_RCMD;
    rp_qmi_continuous = rp_qmi_enter_continuous();
  }
#endif
}
#endif

#if (RP_QMI_USE_CONTINUOUS_READ == TRUE) || defined(__DOXYGEN__)
/**
 * @brief   Restores a boot flash read format saved before direct access.
 * @details After an erase, program or ID read the flash is out of
 *          continuous read, so a saved format without the command can
 *          only be restored by entering continuous read again.
 * @note    This function MUST be in RAM, interrupts must be masked and the
 *          other core must not be executing from flash.
 *
 * @param[in] rfmt      saved M0_RFMT value
 * @param[in] rcmd      saved M0_RCMD value
 *
 * @notapi
 */
RAMFUNC void rp_qmi_restore_read(uint32_t rfmt, uint32_t rcmd) {

  /* A format with the command, or one this driver did not set up, goes
     back as it was.*/
  if (((rfmt & QMI_RFMT_PREFIX_LEN) != 0U) || (rp_qmi_rcmd_normal == 0U)) {
    QMI->M0_RFMT = rfmt;
    QMI->M0_RCMD = rcmd;
    return;
  }

  QMI->M0_RFMT = rfmt | QMI_RFMT_PREFIX_LEN;
  QMI->M0_RCMD = rp_qmi_rcmd_normal;
  rp_qmi_continuous = rp_qmi_enter_continuous();
}

/**
 * @brief   Reports whether the boot flash is in continuous read.
 *
 * @return              @p true if XIP reads go out without the command.
 *
 * @api
 */
bool rp_qmi_is_continuous(void) {

  return rp_qmi_continuous;
}
#endif

/** @} */
