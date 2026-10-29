#include "MR4A08BUYS45.hpp"
#include "definitions.h"
#include "FreeRTOS.h"
#include "task.h"
#include <cstring>

bool MRAM::isAddressRangeValid(uint32_t startAddress, size_t size) const {
    return isStartAddressValid(startAddress)
        && isSizeValid(size)
        && isEndAddressValid(startAddress, size)
        && isWithinChipSelectWindow(startAddress, size);
}

MRAMError MRAM::startCopyFromRAM(void *dest, const void *src, size_t count) {
    if (count == 0) {
        return MRAMError::INVALID_ARGUMENT;
    }

    const uint32_t destOffset = reinterpret_cast<uint32_t>(dest) - moduleBaseAddress;
    if (!isAddressRangeValid(destOffset, count)) {
        return MRAMError::ADDRESS_OUT_OF_BOUNDS;
    }

    // Check-and-claim must be atomic, otherwise two callers can both see
    // transferPending == false and start overlapping transfers.
    taskENTER_CRITICAL();
    const bool alreadyPending = transferPending;
    if (!alreadyPending) {
        transferPending = true;
    }
    taskEXIT_CRITICAL();

    if (alreadyPending) {
        return MRAMError::DMA_IN_PROGRESS;
    }

    const bool started = XDMAC_ChannelTransfer(DmaChannel, src, dest, count);
    if (!started) {
        transferPending = false;
        return MRAMError::DMA_IN_PROGRESS;
    }

    return MRAMError::NONE;
}

MRAMError MRAM::checkDMACompletion() {
    if (transferPending) {
        return MRAMError::DMA_IN_PROGRESS;
    }

    return (lastTransferStatus == XDMAC_TRANSFER_ERROR)
               ? MRAMError::DMA_TRANSFER_ERROR
               : MRAMError::NONE;
}

MRAMError MRAM::isMRAMAlive() {
    // Direct, non-DMA access
    etl::array<uint8_t, CustomIDSize> readId = {};
    for (size_t i = 0; i < CustomIDSize; i++) {
        uint32_t address = moduleBaseAddress | (CustomMRAMIDAddress + i);
        readId[i] = smcReadByte(address);
    }

    if (std::memcmp(readId.data(), CustomID.data(), CustomIDSize) == 0) {
        return MRAMError::READY;
    }

    // Try writing the ID since it might be the first boot.
    for (size_t i = 0; i < CustomIDSize; i++) {
        uint32_t address = moduleBaseAddress | (CustomMRAMIDAddress + i);
        smcWriteByte(address, CustomID[i]);
        readId[i] = smcReadByte(address);
    }

    return (std::memcmp(readId.data(), CustomID.data(), CustomIDSize) == 0)
               ? MRAMError::READY
               : MRAMError::NOT_READY;
}

namespace {
    constexpr uint64_t NanosecondsPerSecond = 1'000'000'000ULL;

    /**
     * Computes MCK, which clocks the SMC, from the processor clock and the
     * divider currently programmed in PMC_MCKR.MDIV.
     * @note Must be called after CLK_Initialize().
     */
    uint32_t masterClockHz() {
        switch ((PMC_REGS->PMC_MCKR & PMC_MCKR_MDIV_Msk) >> PMC_MCKR_MDIV_Pos) {
            case PMC_MCKR_MDIV_PCK_DIV2_Val:
                return CPU_CLOCK_FREQUENCY / 2;
            case PMC_MCKR_MDIV_PCK_DIV3_Val:
                return CPU_CLOCK_FREQUENCY / 3;
            case PMC_MCKR_MDIV_PCK_DIV4_Val:
                return CPU_CLOCK_FREQUENCY / 4;
            default: // PMC_MCKR_MDIV_EQ_PCK_Val
                return CPU_CLOCK_FREQUENCY;
        }
    }

    /**
     * Converts a duration to clock cycles, rounding up so that timings never
     * fall below the datasheet minimum.
     */
    constexpr uint32_t nsToCycles(uint32_t nanoseconds, uint32_t clockHz) {
        return static_cast<uint32_t>(
            (static_cast<uint64_t>(nanoseconds) * clockHz + NanosecondsPerSecond - 1)
            / NanosecondsPerSecond);
    }
}

void MRAM::configureSmcTiming() {
    const uint32_t smcClockHz = masterClockHz();

    // MR4A08BUYS45 datasheet: Table 11 (read), Table 12 (write, W-controlled).
    const uint32_t readCycle = nsToCycles(45, smcClockHz); // t_AVAV (read cycle time)
    const uint32_t writeCycle = nsToCycles(45, smcClockHz); // t_AVAV (write cycle time)
    const uint32_t writePulse = nsToCycles(15, smcClockHz); // t_WLWH (write pulse width)
    const uint32_t writeHold = nsToCycles(12, smcClockHz); // t_WHAX (write recovery time)
    const uint32_t writeSetup =
        (writeCycle > writePulse + writeHold) ? (writeCycle - writePulse - writeHold) : 1;

    const uint32_t setupReg =
          SMC_SETUP_NRD_SETUP(0)
        | SMC_SETUP_NCS_RD_SETUP(0)
        | SMC_SETUP_NWE_SETUP(writeSetup)
        | SMC_SETUP_NCS_WR_SETUP(0);

    const uint32_t pulseReg =
          SMC_PULSE_NRD_PULSE(readCycle)
        | SMC_PULSE_NCS_RD_PULSE(readCycle)
        | SMC_PULSE_NWE_PULSE(writePulse)
        | SMC_PULSE_NCS_WR_PULSE(writeCycle);

    const uint32_t cycleReg =
          SMC_CYCLE_NRD_CYCLE(readCycle)
        | SMC_CYCLE_NWE_CYCLE(writeCycle);

    const uint32_t modeReg =
          SMC_MODE_READ_MODE
        | SMC_MODE_WRITE_MODE
        | SMC_MODE_EXNW_MODE(SMC_MODE_EXNW_MODE_DISABLED_Val)
        | SMC_MODE_DBW(SMC_MODE_DBW_BIT_8_Val)
        | SMC_MODE_TDF_CYCLES(1)
        | SMC_MODE_TDF_MODE;

    SMC_REGS->SMC_CS_NUMBER[chipSelectNumber].SMC_SETUP = setupReg;
    SMC_REGS->SMC_CS_NUMBER[chipSelectNumber].SMC_PULSE = pulseReg;
    SMC_REGS->SMC_CS_NUMBER[chipSelectNumber].SMC_CYCLE = cycleReg;
    // SMC_MODE last: writing it triggers SMC's "reload configuration wait
    // state", which is how the new setup/pulse/cycle values take effect.
    SMC_REGS->SMC_CS_NUMBER[chipSelectNumber].SMC_MODE = modeReg;
}

void MRAM::configureDmaChannel() {
    XDMAC_ChannelCallbackRegister(DmaChannel,
        [](const XDMAC_TRANSFER_EVENT status, uintptr_t) -> void {
            lastTransferStatus = status;
            transferPending = false;
        },
        reinterpret_cast<uintptr_t>(nullptr));
}
