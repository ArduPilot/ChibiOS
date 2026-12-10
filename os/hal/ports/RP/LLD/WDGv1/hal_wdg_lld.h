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
 * @file    hal_wdg_lld.h
 * @brief   WDG driver subsystem low level driver header.
 *
 * @addtogroup WDG
 * @{
 */

#ifndef HAL_WDG_LLD_H
#define HAL_WDG_LLD_H

#if (HAL_USE_WDG == TRUE) || defined(__DOXYGEN__)

/*===========================================================================*/
/* Driver constants.                                                         */
/*===========================================================================*/

/**
 * @brief   Presence of a local persistent storage.
 */
#define WDG_HAS_STORAGE             (RP_WDG_STORAGE_SIZE > 0)

/*===========================================================================*/
/* Driver pre-compile time settings.                                         */
/*===========================================================================*/

/*===========================================================================*/
/* Derived constants and error checks.                                       */
/*===========================================================================*/

/*===========================================================================*/
/* Driver data structures and types.                                         */
/*===========================================================================*/

/**
 * @brief   Type of a structure representing an WDG driver.
 */
typedef struct WDGDriver WDGDriver;

/**
 * @brief   Driver configuration structure.
 * @note    It could be empty on some architectures.
 */
typedef struct {
  /**
   * @brief   Configuration of the WATCHDOG LOAD register.
   * @details See the RP2040 data sheet for details.
   */
  uint32_t                  rlr;
} WDGConfig;

/**
 * @brief   Structure representing an WDG driver.
 */
struct WDGDriver {
  /**
   * @brief   Driver state.
   */
  wdgstate_t                state;
  /**
   * @brief   Current configuration data.
   */
  const WDGConfig           *config;
  /* End of the mandatory fields.*/
  /**
   * @brief   Pointer to the WATCHDOG registers block.
   */
  WATCHDOG_TypeDef          *wdg;
  /**
   * @brief   Pointer to the WATCHDOG scratch storage.
   * @note    The storage is the eight 32 bits @p SCRATCH registers. It can
   *          be read through this pointer but it must not be written
   *          through it: the registers ignore the size of a write, a
   *          byte written this way is copied into all four bytes of
   *          the register.
   *          The registers have to be written as words, for example
   *          through @p wdg->SCRATCH[n].
   * @note    @p SCRATCH[4] to @p SCRATCH[7] are examined by the boot ROM
   *          after a watchdog reset. The boot ROM reboot services use two
   *          more: on RP2040 @p rpRomResetUsbBoot() stores its parameters
   *          in @p SCRATCH[0] and @p SCRATCH[1] and reads them back after
   *          the reset, on RP2350 @p rpRomReboot(), also used by
   *          @p rpRomResetUsbBoot(), passes its parameters in
   *          @p SCRATCH[2] and @p SCRATCH[3]. Data that must survive these
   *          services belongs in the other pair, @p SCRATCH[2] and
   *          @p SCRATCH[3] on RP2040, @p SCRATCH[0] and @p SCRATCH[1] on
   *          RP2350. Where the services are not used all four registers
   *          are available.
   */
#if WDG_HAS_STORAGE
  uint8_t                   *scratch;
#endif
};

/*===========================================================================*/
/* Driver macros.                                                            */
/*===========================================================================*/

/*===========================================================================*/
/* External declarations.                                                    */
/*===========================================================================*/

extern WDGDriver WDGD1;

#ifdef __cplusplus
extern "C" {
#endif
  void wdg_lld_init(void);
  void wdg_lld_start(WDGDriver *wdgp);
  void wdg_lld_stop(WDGDriver *wdgp);
  void wdg_lld_reset(WDGDriver *wdgp);
#ifdef __cplusplus
}
#endif

#endif /* HAL_USE_WDG == TRUE */

#endif /* HAL_WDG_LLD_H */

/** @} */
