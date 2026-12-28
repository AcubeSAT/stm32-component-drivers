#pragma once

#include <Peripheral_Definitions.hpp>
#include <algorithm>
#include <cstdint>
#include <type_traits>
#include <plib_pio.h>
#include <plib_systick.h>
#include <etl/span.h>
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"
#include  "peripheral/spi/spi_master/plib_spi0_master.h"
#include  "peripheral/spi/spi_master/plib_spi1_master.h"

/**
 * Namespace to be used for communication with AcubeSAT's component that use SPI.
 */
namespace HAL_SPI {
    /**
     * Enum containing the errors that can appear during SPI transfers.
     */
    enum class Error : uint8_t {
        NONE             = 0,
        INVALID_ARGUMENT = 1,
        TIMEOUT          = 2,
        WRITE_READ_ERROR = 3,
        BUSY             = 4
    };

    /**
     * Enum containing the instances of SPI that ATSAM provides.
     */
    enum class PeripheralNumber : uint8_t {
        SPI0,
        SPI1,
    };

     /**
     * Helper function to map PeripheralNumber enum to the corresponding SPI function.
     *
     * @tparam peripheralNumber The SPI peripheral to check.
     */
    template <PeripheralNumber peripheralNumber>
    static void initialize() {
        if constexpr (peripheralNumber == PeripheralNumber::SPI0) {
#ifdef SPI0_ENABLED
            SPI0_Initialize();
#else
            return;
#endif
        }
        if constexpr (peripheralNumber == PeripheralNumber::SPI1) {
#ifdef SPI1_ENABLED
            SPI1_Initialize();
#else
            return;
#endif
        }
    }

    /**
     * Helper function to map PeripheralNumber enum to the corresponding SPI function.
     *
     * @tparam peripheralNumber The SPI peripheral to check
     * @return false only if the peripheral is ready
     */
    template <PeripheralNumber peripheralNumber>
    static bool isBusy() {
        if constexpr (peripheralNumber == PeripheralNumber::SPI0) {
#ifdef SPI0_ENABLED
            return SPI0_IsTransmitterBusy();
#else
            return true;
#endif
        }
        if constexpr (peripheralNumber == PeripheralNumber::SPI1) {
#ifdef SPI1_ENABLED
            return SPI1_IsTransmitterBusy();
#else
            return true;
#endif
        }
        return true;
    }

    /**
     * Function to poll SPI peripheral and reset it if it is unresponsive after a time period.
     *
     * @tparam peripheralNumber The chosen SPI peripheral.
     * @param timeoutMs Time period after which SPI peripheral is reseted if it is unresponsive.
     * @return NONE is the peripheral responded in time; TIMEOUT otherwise.
     */
    template<PeripheralNumber peripheralNumber>
    Error waitForResponse(const uint32_t timeoutMs) {
        auto start = xTaskGetTickCount();
        while (isBusy<peripheralNumber>()) {
            if (xTaskGetTickCount() - start > timeoutMs) {
                initialize<peripheralNumber>();
                return Error::TIMEOUT;
            }
            taskYIELD();
        }
        return Error::NONE;
    }

    namespace Internal {
        constexpr TickType_t TimeoutTicks = 100;

        /**
         * Share one static mutex per SPI controller across all tasks and transfer types.
         */
        template<PeripheralNumber peripheralNumber>
        inline SemaphoreHandle_t transferMutex() {
            static StaticSemaphore_t storage{};
            static SemaphoreHandle_t mutex = nullptr;
            taskENTER_CRITICAL();
            if (mutex == nullptr) {
                mutex = xSemaphoreCreateMutexStatic(&storage);
            }
            taskEXIT_CRITICAL();
            return mutex;
        }

        constexpr uint32_t CyclesPerMs = configCPU_CLOCK_HZ / 1000U;

        /**
         * Reserve enough clock cycles for the second frame before selecting the chip.
         */
        struct PairTimer {
            PIO_PIN cs;
            uint32_t start = 0;
            uint32_t frameCycles = 0;
            bool selected = false;

            bool select(uint32_t now) {
                if (frameCycles == 0U) {
                    start = now;
                } else {
                    const uint32_t elapsed = now - start;
                    if (elapsed >= CyclesPerMs || frameCycles >= CyclesPerMs - elapsed) {
                        return false;
                    }
                }
                PIO_PinClear(cs);
                selected = true;
                return true;
            }
        };

        /**
         * Allow 100 ticks per hardware wait. Use the free-running cycle counter for paired writes
         * because the kernel tick cannot advance while scheduling is suspended.
         */
        template<bool paired>
        struct ProgressTimer {
            using Count = std::conditional_t<paired, uint32_t, TickType_t>;
            static constexpr Count Limit = paired ? CyclesPerMs : TimeoutTicks;

            static Count current() {
                if constexpr (paired) {
                    return DWT->CYCCNT;
                } else {
                    return xTaskGetTickCount();
                }
            }

            Count start = current();

            /**
             * Check the time before accepting a flag. Finish an active paired frame if the hardware
             * made progress during an interrupt. Report a late pair at the frame boundary.
             */
            bool waitForFlag(const spi_registers_t& spi, uint32_t mask) {
                for (;;) {
                    const bool ready = (spi.SPI_SR & mask) != 0U;
                    const auto observed = current();
                    const bool expired = static_cast<Count>(observed - start) >= Limit;
                    if (expired && (!paired || (spi.SPI_SR & mask) == 0U)) {
                        return false;
                    }
                    if (ready) {
                        start = observed;
                        return true;
                    }
                }
            }

            /**
             * Select the chip for a timed frame only when ready to send its first word.
             */
            bool transmit(spi_registers_t& spi, uint16_t word, PairTimer* pair) {
                taskENTER_CRITICAL();
                const auto now = current();
                const bool ready = paired ? pair == nullptr || pair->select(now)
                                          : static_cast<Count>(now - start) < Limit;
                if (ready) {
                    spi.SPI_TDR = word;
                    start = current();
                }
                taskEXIT_CRITICAL();
                return ready;
            }
        };

        /**
         * Exchange bytes or two-byte words through chip select register 0.
         * Use a bounded wait for each hardware flag. The blocking PLIB calls have no timeout.
         * Send all ones for missing transmit data and drain the receiver on every word.
         */
        template<bool paired = false>
        Error exchange(spi_registers_t& spi, etl::span<uint8_t> tx, etl::span<uint8_t> rx,
                       PairTimer* pair = nullptr) {
            const size_t wordSize = (spi.SPI_CSR[0] & SPI_CSR_BITS_Msk) == SPI_CSR_BITS_8_BIT ? 1U : 2U;
            const size_t length = tx.size() > rx.size() ? tx.size() : rx.size();
            if (length == 0 || tx.size() % wordSize != 0 || rx.size() % wordSize != 0) {
                return Error::WRITE_READ_ERROR;
            }

            ProgressTimer<paired> timer;
            static_cast<void>(spi.SPI_RDR);
            for (size_t i = 0; i < length; i += wordSize) {
                if (!timer.waitForFlag(spi, SPI_SR_TDRE_Msk)) {
                    return Error::TIMEOUT;
                }
                uint16_t word = wordSize == 1U ? 0xFFU : 0xFFFFU;
                if (i < tx.size()) {
                    word = tx[i];
                    if (wordSize == 2U) {
                        word |= static_cast<uint16_t>(tx[i + 1]) << 8;
                    }
                }
                if (!timer.transmit(spi, word, i == 0 ? pair : nullptr) ||
                    !timer.waitForFlag(spi, SPI_SR_RDRF_Msk)) {
                    return Error::TIMEOUT;
                }
                const auto received = spi.SPI_RDR;
                if (i < rx.size()) {
                    rx[i] = static_cast<uint8_t>(received);
                    if (wordSize == 2U) {
                        rx[i + 1] = static_cast<uint8_t>(received >> 8);
                    }
                }
            }

            if (!timer.waitForFlag(spi, SPI_SR_TXEMPTY_Msk)) {
                return Error::TIMEOUT;
            }
            spi.SPI_CR = SPI_CR_LASTXFER_Msk;
            return Error::NONE;
        }

        /**
         * Enable the Cortex-M7 cycle counter without resetting a running counter.
         * Count cycles across task switches and delayed tick interrupts.
         */
        inline bool enableCycleCounter() {
            constexpr uint32_t UnlockKey = 0xC5ACCE55U;
            CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
            __DSB();
            if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) == 0U) {
                DWT->LAR = UnlockKey;
                DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
                __DSB();
                __ISB();
            }
            const auto before = DWT->CYCCNT;
            __DSB();
            __ISB();
            return DWT->CYCCNT != before;
        }

        /**
         * Finish any active word before deselection. Reset the controller if the shifter stalls.
         */
        template<bool paired>
        void stopOnTimeout(spi_registers_t& spi) {
            ProgressTimer<paired> timer;
            if (timer.waitForFlag(spi, SPI_SR_TXEMPTY_Msk)) {
                spi.SPI_CR = SPI_CR_LASTXFER_Msk;
            } else {
                spi.SPI_CR = SPI_CR_SWRST_Msk;
            }
        }

        /**
         * Reserve both frames without masking interrupts during the hardware waits.
         * Estimate the second frame from the first. Allow up to one extra frame of polling overhead
         * to avoid counting long interrupts twice. Finish a frame already on the wire.
         */
        inline Error writePair(spi_registers_t& spi, PIO_PIN cs, etl::span<uint8_t> data) {
            constexpr size_t FrameBytes = 4;
            constexpr uint32_t ChipSelectHighUs = 1;
            constexpr uint32_t MasterClockDivisors[] = {1, 2, 4, 3};
            const auto clock = (PMC_REGS->PMC_MCKR & PMC_MCKR_MDIV_Msk) >> PMC_MCKR_MDIV_Pos;
            const auto config = spi.SPI_CSR[0];
            const auto divider = (config & SPI_CSR_SCBR_Msk) >> SPI_CSR_SCBR_Pos;
            const auto delays = config & (SPI_CSR_DLYBS_Msk | SPI_CSR_DLYBCT_Msk);
            if (data.size() != FrameBytes || (config & SPI_CSR_BITS_Msk) != SPI_CSR_BITS_8_BIT ||
                divider == 0U || delays != 0U) {
                return Error::INVALID_ARGUMENT;
            }
            const uint32_t frameCycles = FrameBytes * 8U * divider * MasterClockDivisors[clock];
            if (2U * frameCycles + ChipSelectHighUs * (CyclesPerMs / 1000U) >= CyclesPerMs) {
                return Error::INVALID_ARGUMENT;
            }
            if (!enableCycleCounter()) {
                return Error::WRITE_READ_ERROR;
            }

            vTaskSuspendAll();
            PairTimer pair{cs};
            auto result = exchange<true>(spi, data, {}, &pair);
            if (result == Error::NONE) {
                taskENTER_CRITICAL();
                PIO_PinSet(cs);
                pair.selected = false;
                const uint32_t elapsed = DWT->CYCCNT - pair.start;
                pair.frameCycles = std::clamp(elapsed, frameCycles, 2U * frameCycles);
                SYSTICK_DelayUs(ChipSelectHighUs);
                taskEXIT_CRITICAL();
                result = exchange<true>(spi, data, {}, &pair);
            }

            if (pair.selected && result == Error::TIMEOUT) {
                stopOnTimeout<true>(spi);
            }
            taskENTER_CRITICAL();
            if (pair.selected) {
                PIO_PinSet(cs);
            }
            const bool late = DWT->CYCCNT - pair.start >= CyclesPerMs;
            taskEXIT_CRITICAL();
            xTaskResumeAll();
            return late ? Error::TIMEOUT : result;
        }

        /**
         * Reserve the controller from the idle check through chip deselection.
         * Call from a task with the scheduler running.
         */
        template<PeripheralNumber peripheralNumber, bool repeat = false>
        Error transfer(const PIO_PIN cs, etl::span<uint8_t> tx, etl::span<uint8_t> rx) {
            const auto mutex = transferMutex<peripheralNumber>();
            if (mutex == nullptr || xSemaphoreTake(mutex, TimeoutTicks) != pdTRUE) {
                return Error::TIMEOUT;
            }

            auto result = Error::BUSY;
            if (waitForResponse<peripheralNumber>(TimeoutTicks) == Error::NONE) {
                auto& spi = peripheralNumber == PeripheralNumber::SPI0 ? *SPI0_REGS : *SPI1_REGS;
                if constexpr (repeat) {
                    result = writePair(spi, cs, tx);
                } else {
                    PIO_PinClear(cs);
                    result = exchange(spi, tx, rx);
                    if (result == Error::TIMEOUT) {
                        stopOnTimeout<false>(spi);
                    }
                    PIO_PinSet(cs);
                }
                if (result == Error::TIMEOUT) {
                    initialize<peripheralNumber>();
                }
            }
            xSemaphoreGive(mutex);
            return result;
        }
    }

    /**
     * Function to only write data.
     *
     * @tparam peripheralNumber The chosen SPI peripheral.
     * @param cs The pin used for chip select.
     * @param data An array containing the bytes to be written.
     * @return A member of the SPIError enum; NONE it the transfer was successful.
     */
    template<PeripheralNumber peripheralNumber>
    Error writeRegister(const PIO_PIN cs, etl::span<uint8_t> data) {
        return Internal::transfer<peripheralNumber>(cs, data, {});
    }

    /**
     * Write the same four-byte command twice in less than 1 ms.
     * Use eight-bit SPI words with no programmed clock or interword delays.
     * Keep chip select high for at least 1 us between frames.
     * Protect the pulse and each timed register write. Allow interrupts during hardware waits.
     *
     * @return NONE if both transfers succeeded. Stop on the first error.
     */
    template<PeripheralNumber peripheralNumber>
    Error writeRegisterTwice(const PIO_PIN cs, etl::span<uint8_t> data) {
        return Internal::transfer<peripheralNumber, true>(cs, data, {});
    }

    /**
     * Function to only read data.
     *
     * @tparam peripheralNumber The chosen SPI peripheral.
     * @param cs The pin used for chip select.
     * @param data An array to which the read data is copied.
     * @return A member of the SPIError enum; NONE it the transfer was successful.
     */
    template<PeripheralNumber peripheralNumber>
    Error readRegister(const PIO_PIN cs, etl::span<uint8_t> data) {
        return Internal::transfer<peripheralNumber>(cs, {}, data);
    }

    /**
     * Function to both write and read data on the same SPI transfer.
     *
     * @tparam peripheralNumber The chosen SPI peripheral.
     * @param cs The pin used for chip select.
     * @param transmitData An array containing the bytes to be written.
     * @param receiveData An array to which the read data is copied.
     * @return A member of the SPIError enum; NONE it the transfer was successful.
     */
    template<PeripheralNumber peripheralNumber>
    Error writeReadRegister(const PIO_PIN cs, etl::span<uint8_t> transmitData, etl::span<uint8_t> receiveData) {
        return Internal::transfer<peripheralNumber>(cs, transmitData, receiveData);
    }
}