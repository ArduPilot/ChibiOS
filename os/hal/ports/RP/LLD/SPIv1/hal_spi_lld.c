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
 * @file    SPIv1/hal_spi_lld.c
 * @brief   RP SPI subsystem low level driver source.
 *
 * @addtogroup SPI
 * @{
 */

#include "hal.h"

#if (HAL_USE_SPI == TRUE) || defined(__DOXYGEN__)

/*===========================================================================*/
/* Driver local definitions.                                                 */
/*===========================================================================*/

/**
 * @brief   Longest wait in @p spi_lld_abort() for the port to go idle.
 * @details The frames still to shift when the DMA stops are at most the
 *          eight the transmit FIFO holds plus the one in the shifter: nine
 *          8-bit frames take 180 us at the 400 kHz SD card initialisation
 *          clock, so 1 ms covers clocks down to about 72 kHz.
 */
#define SPI_ABORT_IDLE_TIMEOUT_US           1000U

/*===========================================================================*/
/* Driver exported variables.                                                */
/*===========================================================================*/

/**
 * @brief   SPI0 driver identifier.
 */
#if (RP_SPI_USE_SPI0 == TRUE) || defined(__DOXYGEN__)
SPIDriver SPID0;
#endif

/**
 * @brief   SPI1 driver identifier.
 */
#if (RP_SPI_USE_SPI1 == TRUE) || defined(__DOXYGEN__)
SPIDriver SPID1;
#endif

/*===========================================================================*/
/* Driver local variables and types.                                         */
/*===========================================================================*/

/* Deliberately not const: the TX DMA reads this word once per frame during
   ignore and receive operations, keeping it in RAM avoids DMA fetches
   through XIP, which is unavailable while the flash is erased or
   programmed.*/
static uint16_t dummytx = 0xFFFFU;
static uint16_t dummyrx;

/*===========================================================================*/
/* Driver local functions.                                                   */
/*===========================================================================*/

/**
 * @brief   Discards a pending TX DMA completion.
 * @details The TX sequence of a transfer ends before the RX one and its
 *          completion is only meaningful in case of error, which stops
 *          the transfer. When the RX channel has the lower index the
 *          shared DMA handler serves the RX completion first, a transfer
 *          started from the end callback, or by a thread woken on the
 *          other core, would then find the TX completion of the previous
 *          transfer still pending and the handler would serve it on the
 *          restarted, busy, channel. The RX completion handler discards
 *          the TX event before the transfer is ended, the event is also
 *          discarded before the channels are armed again.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 */
static void spi_lld_discard_tx_event(SPIDriver *spip) {

  spip->dmatx->dma->INTS0 = spip->dmatx->chnmask;
  spip->dmatx->dma->INTS1 = spip->dmatx->chnmask;
}

/**
 * @brief   Shared end-of-rx service routine.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 * @param[in] ct        content of the CTRL_TRIG register
 */
static void spi_lld_serve_rx_interrupt(SPIDriver *spip, uint32_t ct) {

  /* DMA errors handling.*/
  if ((ct & DMA_CTRL_TRIG_AHB_ERROR) != 0U) {

    /* Stopping DMAs.*/
    dmaChannelDisableX(spip->dmatx);
    dmaChannelDisableX(spip->dmarx);
#if defined(RP_SPI_DMA_ERROR_HOOK)
    RP_SPI_DMA_ERROR_HOOK(spip);
#endif
  }

  /* The TX sequence ends before the RX one, its completion is consumed
     here, before the transfer is ended, whatever the channels order.*/
  spi_lld_discard_tx_event(spip);

  /* Portable SPI ISR code defined in the high level driver, note, it is
     a macro.*/
  _spi_isr_code(spip);
}

/**
 * @brief   Shared end-of-tx service routine.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 * @param[in] ct        content of the CTRL_TRIG register
 */
static void spi_lld_serve_tx_interrupt(SPIDriver *spip, uint32_t ct) {

  /* DMA errors handling.*/
  if ((ct & DMA_CTRL_TRIG_AHB_ERROR) != 0U) {

    /* Stopping DMAs.*/
    dmaChannelDisableX(spip->dmatx);
    dmaChannelDisableX(spip->dmarx);

#if defined(RP_SPI_DMA_ERROR_HOOK)
    RP_SPI_DMA_ERROR_HOOK(spip);
#endif

    /* A completion is enforced here, since the RX interrupt will no
       more happen.*/
    _spi_isr_code(spip);
  }
}

/*===========================================================================*/
/* Driver interrupt handlers.                                                */
/*===========================================================================*/

/*===========================================================================*/
/* Driver exported functions.                                                */
/*===========================================================================*/

/**
 * @brief   Low level SPI driver initialization.
 *
 * @notapi
 */
void spi_lld_init(void) {

#if RP_SPI_USE_SPI0 == TRUE
  /* Driver initialization.*/
  spiObjectInit(&SPID0);
  SPID0.spi       = SPI0;
  SPID0.dmarx     = NULL;
  SPID0.dmatx     = NULL;
  SPID0.rxdmamode = DMA_CTRL_TRIG_TREQ_SPI0_RX |
                    DMA_CTRL_TRIG_PRIORITY(RP_SPI_SPI0_DMA_PRIORITY);
  SPID0.txdmamode = DMA_CTRL_TRIG_TREQ_SPI0_TX |
                    DMA_CTRL_TRIG_PRIORITY(RP_SPI_SPI0_DMA_PRIORITY);
#endif
#if RP_SPI_USE_SPI1 == TRUE
  /* Driver initialization.*/
  spiObjectInit(&SPID1);
  SPID1.spi       = SPI1;
  SPID1.dmarx     = NULL;
  SPID1.dmatx     = NULL;
  SPID1.rxdmamode = DMA_CTRL_TRIG_TREQ_SPI1_RX |
                    DMA_CTRL_TRIG_PRIORITY(RP_SPI_SPI1_DMA_PRIORITY);
  SPID1.txdmamode = DMA_CTRL_TRIG_TREQ_SPI1_TX |
                    DMA_CTRL_TRIG_PRIORITY(RP_SPI_SPI1_DMA_PRIORITY);
#endif
}

/**
 * @brief   Checks both DMA channels were allocated, releasing either if not.
 * @note    A channel allocated by another driver while this one was stopped
 *          fails the allocation at run time. The peripheral is then left in
 *          reset with both channels NULL, so the caller can see that it did
 *          not start and retry, rather than the system halting.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 * @return              true if both channels were allocated.
 *
 * @notapi
 */
static bool spi_lld_dma_allocated(SPIDriver *spip) {

  if ((spip->dmarx != NULL) && (spip->dmatx != NULL)) {
    return true;
  }
  if (spip->dmarx != NULL) {
    dmaChannelFreeI(spip->dmarx);
    spip->dmarx = NULL;
  }
  if (spip->dmatx != NULL) {
    dmaChannelFreeI(spip->dmatx);
    spip->dmatx = NULL;
  }
  return false;
}

/**
 * @brief   Configures and activates the SPI peripheral.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 * @return              The operation status.
 * @retval HAL_RET_SUCCESS      if the peripheral started.
 * @retval HAL_RET_NO_RESOURCE  if a DMA channel could not be allocated, the
 *                              peripheral is left in reset and the channels
 *                              @p NULL.
 *
 * @notapi
 */
msg_t spi_lld_start(SPIDriver *spip) {
  uint32_t dss;

  if (spip->state == SPI_STOP) {

    if (false) {
    }
#if RP_SPI_USE_SPI0 == TRUE
    else if (&SPID0 == spip) {
      spip->dmarx = dmaChannelAllocI(RP_SPI_SPI0_RX_DMA_CHANNEL,
                                     RP_IRQ_SPI0_PRIORITY,
                                     (rp_dmaisr_t)spi_lld_serve_rx_interrupt,
                                     (void *)spip);
      spip->dmatx = dmaChannelAllocI(RP_SPI_SPI0_TX_DMA_CHANNEL,
                                     RP_IRQ_SPI0_PRIORITY,
                                     (rp_dmaisr_t)spi_lld_serve_tx_interrupt,
                                     (void *)spip);
      if (!spi_lld_dma_allocated(spip)) {
        return HAL_RET_NO_RESOURCE;
      }
      dmaChannelEnableInterruptX(spip->dmarx);
      dmaChannelEnableInterruptX(spip->dmatx);
      rp_peripheral_unreset(RESETS_ALLREG_SPI0);
    }
#endif
#if RP_SPI_USE_SPI1 == TRUE
    else if (&SPID1 == spip) {
      spip->dmarx = dmaChannelAllocI(RP_SPI_SPI1_RX_DMA_CHANNEL,
                                     RP_IRQ_SPI1_PRIORITY,
                                     (rp_dmaisr_t)spi_lld_serve_rx_interrupt,
                                     (void *)spip);
      spip->dmatx = dmaChannelAllocI(RP_SPI_SPI1_TX_DMA_CHANNEL,
                                     RP_IRQ_SPI1_PRIORITY,
                                     (rp_dmaisr_t)spi_lld_serve_tx_interrupt,
                                     (void *)spip);
      if (!spi_lld_dma_allocated(spip)) {
        return HAL_RET_NO_RESOURCE;
      }
      dmaChannelEnableInterruptX(spip->dmarx);
      dmaChannelEnableInterruptX(spip->dmatx);
      rp_peripheral_unreset(RESETS_ALLREG_SPI1);
    }
#endif
    else {
      osalDbgAssert(false, "invalid SPI instance");
    }

    /* DMA setup for SPI DR.*/
    dmaChannelSetSourceX(spip->dmarx, (uint32_t)&spip->spi->SSPDR);
    dmaChannelSetDestinationX(spip->dmatx, (uint32_t)&spip->spi->SSPDR);
  }

  /* Configuration-dependent DMA settings.*/
  dss = (spip->config->SSPCR0 & SPI_SSPCR0_DSS_Msk);
  if (dss <= SPI_SSPCR0_DSS_8BIT) {
    /* Frame width is 8 bits or smaller.*/
    spip->rxdmamode = (spip->rxdmamode & ~DMA_CTRL_TRIG_DATA_SIZE_Msk) |
                      DMA_CTRL_TRIG_DATA_SIZE_BYTE;
    spip->txdmamode = (spip->txdmamode & ~DMA_CTRL_TRIG_DATA_SIZE_Msk) |
                      DMA_CTRL_TRIG_DATA_SIZE_BYTE;
  }
  else {
    /* Frame width is larger than 8 bits.*/
    spip->rxdmamode = (spip->rxdmamode & ~DMA_CTRL_TRIG_DATA_SIZE_Msk) |
                      DMA_CTRL_TRIG_DATA_SIZE_HWORD;
    spip->txdmamode = (spip->txdmamode & ~DMA_CTRL_TRIG_DATA_SIZE_Msk) |
                      DMA_CTRL_TRIG_DATA_SIZE_HWORD;
  }

  /* SPI setup and enable.*/
  spip->spi->SSPCR1   = 0U;
  spip->spi->SSPCR0   = spip->config->SSPCR0;
  spip->spi->SSPCPSR  = spip->config->SSPCPSR;
  spip->spi->SSPDMACR = SPI_SSPDMACR_RXDMAE | SPI_SSPDMACR_TXDMAE;
  spip->spi->SSPCR1   = SPI_SSPCR1_SSE;

  return HAL_RET_SUCCESS;
}

/**
 * @brief   Deactivates the SPI peripheral.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 *
 * @notapi
 */
void spi_lld_stop(SPIDriver *spip) {

  if (spip->state == SPI_READY) {

    /* DMA interrupts disabled on both cores first, the stop can be
       performed by the core that did not start the driver and a
       cross-core channel free requires the enables to be clear.*/
    dmaChannelDisableInterruptX(spip->dmarx);
    dmaChannelDisableInterruptX(spip->dmatx);

    /* SPI disables.*/
    spip->spi->SSPCR1  = 0U;
    dmaChannelFreeI(spip->dmarx);
    dmaChannelFreeI(spip->dmatx);
    spip->dmarx = NULL;
    spip->dmatx = NULL;

    if (false) {
    }
#if RP_SPI_USE_SPI0 == TRUE
    else if (&SPID0 == spip) {
      rp_peripheral_reset(RESETS_ALLREG_SPI0);
    }
#endif
#if RP_SPI_USE_SPI1 == TRUE
    else if (&SPID1 == spip) {
      rp_peripheral_reset(RESETS_ALLREG_SPI1);
    }
#endif
    else {
      osalDbgAssert(false, "invalid SPI instance");
    }
  }
}

/* SPI_SELECT_MODE_LLD is rejected at compile time in hal_spi_lld.h, so
   no spi_lld_select()/spi_lld_unselect() implementations exist here.*/

/**
 * @brief   Ignores data on the SPI bus.
 * @details This asynchronous function starts the transmission of a series of
 *          idle words on the SPI bus and ignores the received data.
 * @post    At the end of the operation the configured callback is invoked.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 * @param[in] n         number of words to be ignored
 *
 * @notapi
 */
void spi_lld_ignore(SPIDriver *spip, size_t n) {

  spi_lld_discard_tx_event(spip);

  dmaChannelSetDestinationX(spip->dmarx, (uint32_t)&dummyrx);
  dmaChannelSetCounterX(spip->dmarx, (uint32_t)n);
  dmaChannelSetModeX(spip->dmarx, spip->rxdmamode);

  dmaChannelSetSourceX(spip->dmatx, (uint32_t)&dummytx);
  dmaChannelSetCounterX(spip->dmatx, (uint32_t)n);
  dmaChannelSetModeX(spip->dmatx, spip->txdmamode);

  dmaChannelEnableX(spip->dmarx);
  dmaChannelEnableX(spip->dmatx);
}

/**
 * @brief   Exchanges data on the SPI bus.
 * @details This asynchronous function starts a simultaneous transmit/receive
 *          operation.
 * @post    At the end of the operation the configured callback is invoked.
 * @note    The buffers are organized as uint8_t arrays for data sizes below or
 *          equal to 8 bits else it is organized as uint16_t arrays.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 * @param[in] n         number of words to be exchanged
 * @param[in] txbuf     the pointer to the transmit buffer
 * @param[out] rxbuf    the pointer to the receive buffer
 *
 * @notapi
 */
void spi_lld_exchange(SPIDriver *spip, size_t n,
                      const void *txbuf, void *rxbuf) {

  spi_lld_discard_tx_event(spip);

  dmaChannelSetDestinationX(spip->dmarx, (uint32_t)rxbuf);
  dmaChannelSetCounterX(spip->dmarx, (uint32_t)n);
  dmaChannelSetModeX(spip->dmarx, spip->rxdmamode | DMA_CTRL_TRIG_INCR_WRITE);

  dmaChannelSetSourceX(spip->dmatx, (uint32_t)txbuf);
  dmaChannelSetCounterX(spip->dmatx, (uint32_t)n);
  dmaChannelSetModeX(spip->dmatx, spip->txdmamode | DMA_CTRL_TRIG_INCR_READ);

  dmaChannelEnableX(spip->dmarx);
  dmaChannelEnableX(spip->dmatx);
}

/**
 * @brief   Sends data over the SPI bus.
 * @details This asynchronous function starts a transmit operation.
 * @post    At the end of the operation the configured callback is invoked.
 * @note    The buffers are organized as uint8_t arrays for data sizes below or
 *          equal to 8 bits else it is organized as uint16_t arrays.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 * @param[in] n         number of words to send
 * @param[in] txbuf     the pointer to the transmit buffer
 *
 * @notapi
 */
void spi_lld_send(SPIDriver *spip, size_t n, const void *txbuf) {

  spi_lld_discard_tx_event(spip);

  dmaChannelSetDestinationX(spip->dmarx, (uint32_t)&dummyrx);
  dmaChannelSetCounterX(spip->dmarx, (uint32_t)n);
  dmaChannelSetModeX(spip->dmarx, spip->rxdmamode);

  dmaChannelSetSourceX(spip->dmatx, (uint32_t)txbuf);
  dmaChannelSetCounterX(spip->dmatx, (uint32_t)n);
  dmaChannelSetModeX(spip->dmatx, spip->txdmamode | DMA_CTRL_TRIG_INCR_READ);

  dmaChannelEnableX(spip->dmarx);
  dmaChannelEnableX(spip->dmatx);
}

/**
 * @brief   Receives data from the SPI bus.
 * @details This asynchronous function starts a receive operation.
 * @post    At the end of the operation the configured callback is invoked.
 * @note    The buffers are organized as uint8_t arrays for data sizes below or
 *          equal to 8 bits else it is organized as uint16_t arrays.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 * @param[in] n         number of words to receive
 * @param[out] rxbuf    the pointer to the receive buffer
 *
 * @notapi
 */
void spi_lld_receive(SPIDriver *spip, size_t n, void *rxbuf) {

  spi_lld_discard_tx_event(spip);

  dmaChannelSetDestinationX(spip->dmarx, (uint32_t)rxbuf);
  dmaChannelSetCounterX(spip->dmarx, (uint32_t)n);
  dmaChannelSetModeX(spip->dmarx, spip->rxdmamode | DMA_CTRL_TRIG_INCR_WRITE);

  dmaChannelSetSourceX(spip->dmatx, (uint32_t)&dummytx);
  dmaChannelSetCounterX(spip->dmatx, (uint32_t)n);
  dmaChannelSetModeX(spip->dmatx, spip->txdmamode);

  dmaChannelEnableX(spip->dmarx);
  dmaChannelEnableX(spip->dmatx);
}

/**
 * @brief   Aborts the ongoing SPI operation, if any.
 * @details Stops both DMA channels and leaves the SSP with empty FIFOs, so
 *          that the next transfer starts from a known state.
 * @note    Upstream leaves this empty and gates it on SPI_SUPPORTS_CIRCULAR,
 *          which this port declares FALSE. A transfer abandoned on timeout
 *          therefore had nothing tear it down: the DMA stayed armed and
 *          whatever the peripheral had already clocked in stayed in the
 *          receive FIFO, where the next transfer's DMA would consume it ahead
 *          of its own data and shift everything it read.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 *
 * @notapi
 */
void spi_lld_abort(SPIDriver *spip) {

  spip->aborts++;

  /* Receive overrun. The SSP keeps clocking for as long as the TX FIFO has
     data, so a receive FIFO that fills faster than the DMA drains it makes
     the SSP discard the arriving frame and set RORRIS. The receive DMA then
     never reaches its count, so the transfer ends here, through the
     caller's timeout, rather than in the rx service routine. Count it so
     that the timeout is attributable.*/
  if ((spip->spi->SSPRIS & SPI_SSPRIS_RORRIS) != 0U) {
    spip->rxoverruns++;
  }

  /* DMA first: nothing should be moving while the FIFOs are drained.*/
  if (spip->dmatx != NULL) {
    dmaChannelDisableX(spip->dmatx);
  }
  if (spip->dmarx != NULL) {
    dmaChannelDisableX(spip->dmarx);
  }

  /* Frames already queued in the transmit FIFO keep shifting after the DMA
     stops, and each lands in the receive FIFO, so read it until the port is
     idle and the FIFO empty. The wait is bounded so that a stuck BSY cannot
     hang the caller.*/
  {
    halcnt_t start = halSftGetCounterX();
    halcnt_t end = start + HAL_SFT_US2CNT(halSftGetCounterFrequencyX(),
                                          SPI_ABORT_IDLE_TIMEOUT_US);

    while (halSftIsCounterWithinX(start, end)) {
      uint32_t sr = spip->spi->SSPSR;

      if ((sr & SPI_SSPSR_RNE) != 0U) {
        (void) spip->spi->SSPDR;
      }
      else if ((sr & SPI_SSPSR_BSY) == 0U) {
        break;
      }
    }
  }

  /* Cycle SSE and drop the stale error flags. RORRIS in particular is
     sticky and would otherwise be attributed to the next transfer.*/
  spip->spi->SSPCR1 &= ~SPI_SSPCR1_SSE;
  spip->spi->SSPICR = SPI_SSPICR_RORIC | SPI_SSPICR_RTIC;
  spip->spi->SSPCR1 |= SPI_SSPCR1_SSE;
}

/**
 * @brief   Exchanges one frame using a polled wait.
 * @details This synchronous function exchanges one frame using a polled
 *          synchronization method. This function is useful when exchanging
 *          small amount of data on high speed channels, usually in this
 *          situation is much more efficient just wait for completion using
 *          polling than suspending the thread waiting for an interrupt.
 *
 * @param[in] spip      pointer to the @p SPIDriver object
 * @param[in] frame     the data frame to send over the SPI bus
 * @return              The received data frame from the SPI bus.
 *
 * @notapi
 */
uint16_t spi_lld_polled_exchange(SPIDriver *spip, uint16_t frame) {

  spip->spi->SSPDR = (uint32_t)frame;
  while ((spip->spi->SSPSR & SPI_SSPSR_RNE) == 0U)
    ;
  return (uint16_t)spip->spi->SSPDR;
}

#endif /* HAL_USE_SPI == TRUE */

/** @} */
