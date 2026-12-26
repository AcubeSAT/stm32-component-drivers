#include "MR4A08BUYS45.hpp"
#include "definitions.h"

bool MRAM::isAddressRangeValid(uint32_t startAddress, size_t size) const {
    return isStartAddressValid(startAddress)
        && isSizeValid(size)
        && isEndAddressValid(startAddress, size)
        && isWithinChipSelectWindow(startAddress, size);
}

MRAMError MRAM::startCopyFromRAM(void *dest, const void *src, size_t count) {
    if (count == 0) {
        return MRAMError::NONE;
    }

    const uint32_t destAddress = reinterpret_cast<uint32_t>(dest);
    if (destAddress < moduleBaseAddress) {
        return MRAMError::ADDRESS_OUT_OF_BOUNDS;
    }

    const uint32_t destOffset = destAddress - moduleBaseAddress;
    if (!isAddressRangeValid(destOffset, count)) {
        return MRAMError::ADDRESS_OUT_OF_BOUNDS;
    }

    if (transferPending) {
        return MRAMError::DMA_IN_PROGRESS;
    }

    transferPending = true;
    if (!XDMAC_ChannelTransfer(DmaChannel, src, dest, count)) {
        transferPending = false;
        return MRAMError::DMA_IN_PROGRESS;
    }

    return MRAMError::NONE;
}

MRAMError MRAM::checkDMACompletion() {
    if (transferPending) {
        return MRAMError::DMA_IN_PROGRESS;
    }

    if (lastTransferStatus == XDMAC_TRANSFER_ERROR) {
        return MRAMError::DMA_TRANSFER_ERROR;
    }

    return MRAMError::NONE;
}

bool MRAM::checkMRAMId() {
    etl::array<uint8_t, CustomIDSize> readId = {};
    for (size_t i = 0; i < CustomIDSize; i++) {
        readId[i] = smcReadByte(moduleBaseAddress | (CustomMRAMIDAddress + i));
    }

    return readId == CustomID;
}

MRAMError MRAM::isMRAMAlive() {
    if (checkMRAMId()) {
        return MRAMError::NONE;
    }

    for (size_t i = 0; i < CustomIDSize; i++) {
        smcWriteByte(moduleBaseAddress | (CustomMRAMIDAddress + i), CustomID[i]);
    }

    if (!checkMRAMId()) {
        return MRAMError::NOT_READY;
    }

    return MRAMError::NONE;
}

uint32_t MRAM::getMasterClockHz() {
    switch ((PMC_REGS->PMC_MCKR & PMC_MCKR_MDIV_Msk) >> PMC_MCKR_MDIV_Pos) {
        case PMC_MCKR_MDIV_PCK_DIV2_Val:
            return CPU_CLOCK_FREQUENCY / 2;
        case PMC_MCKR_MDIV_PCK_DIV3_Val:
            return CPU_CLOCK_FREQUENCY / 3;
        case PMC_MCKR_MDIV_PCK_DIV4_Val:
            return CPU_CLOCK_FREQUENCY / 4;
        default:
            return CPU_CLOCK_FREQUENCY;
    }
}

void MRAM::configureSmcTiming() {
    const uint32_t smcClockHz = getMasterClockHz();

    const uint32_t readCycle = convertNsToCycles(ReadCycleTimeNs, smcClockHz);
    const uint32_t writeCycle = convertNsToCycles(WriteCycleTimeNs, smcClockHz);
    const uint32_t writePulse = convertNsToCycles(WritePulseWidthNs, smcClockHz);
    const uint32_t writeHold = convertNsToCycles(WriteRecoveryTimeNs, smcClockHz);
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
          SMC_MODE_READ_MODE(1)
        | SMC_MODE_WRITE_MODE(1)
        | SMC_MODE_EXNW_MODE(SMC_MODE_EXNW_MODE_DISABLED_Val)
        | SMC_MODE_DBW(SMC_MODE_DBW_8_BIT_Val)
        | SMC_MODE_TDF_CYCLES(1)
        | SMC_MODE_TDF_MODE(1);

    SMC_REGS->SMC_CS_NUMBER[chipSelectNumber].SMC_SETUP = setupReg;
    SMC_REGS->SMC_CS_NUMBER[chipSelectNumber].SMC_PULSE = pulseReg;
    SMC_REGS->SMC_CS_NUMBER[chipSelectNumber].SMC_CYCLE = cycleReg;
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
