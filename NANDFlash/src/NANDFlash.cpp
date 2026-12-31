#include "NANDFlash.hpp"
#include <etl/algorithm.h>
#include <Logger.hpp>

/* ============= Bad Block Management ============= */

etl::expected<uint8_t, NANDErrorCode> MT29F::readBlockMarker(uint16_t block, uint8_t lun) {
    const NANDAddress Address { lun, block, 0, BlockMarkerOffset };

    if (auto commandResult = executeReadCommandSequence(Address); not commandResult.has_value()) {
        return etl::unexpected(commandResult.error());
    }

    uint8_t marker = readData();
    
    busyWaitNanoseconds(TrhwNs);

    return marker;
}

etl::expected<void, NANDErrorCode> MT29F::scanFactoryBadBlocks(uint8_t lun) {
    if (lun >= LunsPerCe) {
        return etl::unexpected(NANDErrorCode::ADDRESS_OUT_OF_BOUNDS);
    }

    badBlockBitset[lun].reset();

    for (uint16_t block = 0U; block < BlocksPerLun; block++) {
        if ((block % BlockScanYieldInterval) == 0U) {
            yieldMilliseconds.call_if(1U);
        }

        etl::expected<uint8_t, NANDErrorCode> readResult;
        bool readSucceeded = false;

        for (uint8_t attempt = 0U; attempt < BlockMarkerReadRetries; attempt++) {
            readResult = readBlockMarker(block, lun);

            if (readResult.has_value()) {
                readSucceeded = true;
                break;
            }

            if (isDeviceFailure(readResult.error())) {
                return etl::unexpected(readResult.error());
            }
        }

        if (not readSucceeded) {
            LOG_ERROR << "NAND: Block marker read failed on LUN " << static_cast<uint32_t>(lun) << " block "
                      << static_cast<uint32_t>(block) << " after " << static_cast<uint32_t>(BlockMarkerReadRetries)
                      << " attempts";
            return etl::unexpected(NANDErrorCode::BLOCK_MARKER_READ_FAILED);
        }

        if (readResult.value() != GoodBlockMarker) {
            if (auto markResult = markBadBlock(block, lun); not markResult.has_value()) {
                return markResult;
            }
        }
    }

    return {};
}

etl::expected<void, NANDErrorCode> MT29F::markBadBlock(uint16_t block, uint8_t lun) {
    if ((block >= BlocksPerLun) or (lun >= LunsPerCe)) {
        return etl::unexpected(NANDErrorCode::ADDRESS_OUT_OF_BOUNDS);
    }

    badBlockBitset[lun].set(block);

    return {};
}


/* ============= Write Protection ============= */

void MT29F::enableWrites() {
    if (nandWriteProtectPin != PIO_PIN_NONE) {
        PIO_PinWrite(nandWriteProtectPin, static_cast<bool>(ActiveLowPin::DEASSERTED));

        busyWaitNanoseconds(GpioSettleTimeNs);
    }
}

void MT29F::disableWrites() {
    if (nandWriteProtectPin != PIO_PIN_NONE) {
        PIO_PinWrite(nandWriteProtectPin, static_cast<bool>(ActiveLowPin::ASSERTED));

        busyWaitNanoseconds(GpioSettleTimeNs);
    }
}


/* ============= Hardware Configuration ============= */

void MT29F::enableNandFlashMode(ChipSelect chipSelect) {
    switch (chipSelect) {
        case NCS0:
            MATRIX_REGS->CCFG_SMCNFCS |= CCFG_SMCNFCS_SMC_NFCS0(1U);
            break;
        case NCS1:
            MATRIX_REGS->CCFG_SMCNFCS |= CCFG_SMCNFCS_SMC_NFCS1(1U);
            break;
        case NCS2:
            MATRIX_REGS->CCFG_SMCNFCS |= CCFG_SMCNFCS_SMC_NFCS2(1U);
            break;
        case NCS3:
            MATRIX_REGS->CCFG_SMCNFCS |= CCFG_SMCNFCS_SMC_NFCS3(1U);
            break;
        default:
            break;
    }
}


/* ============= Command Sequences ============= */

etl::expected<void, NANDErrorCode> MT29F::executeReadCommandSequence(const NANDAddress& address) {
    AddressCycles cycles;
    buildAddressCycles(address, cycles);

    sendCommand(Commands::READ_MODE);

    for (const auto& cycle : cycles) {
        sendAddress(cycle);
    }

    sendCommand(Commands::READ_CONFIRM);
    
    busyWaitNanoseconds(TwbNs);

    if (auto waitResult = waitForReadyOrReset(TimeoutReadUs); not waitResult.has_value()) {
        return waitResult;
    }
    
    busyWaitNanoseconds(TrrNs);

    sendCommand(Commands::READ_MODE);

    busyWaitNanoseconds(TwhrNs);

    return {};
}


/* ============= Device Identification and Validation ============= */

void MT29F::readDeviceID(etl::span<uint8_t, 5> id) {
    sendCommand(Commands::READID);
    
    sendAddress(static_cast<uint8_t>(ReadIDAddress::MANUFACTURER_ID));
    
    busyWaitNanoseconds(TwhrNs);

    for (auto& byte : id) { 
        byte = readData();
    }
    
    busyWaitNanoseconds(TrhwNs);
}

void MT29F::readONFISignature(etl::span<uint8_t, 4> signature) {
    sendCommand(Commands::READID);
    
    sendAddress(static_cast<uint8_t>(ReadIDAddress::ONFI_SIGNATURE));
    
    busyWaitNanoseconds(TwhrNs);

    for (auto& byte : signature) { 
        byte = readData();
    }

    busyWaitNanoseconds(TrhwNs);
}

bool MT29F::validateParameterPageCRC(etl::span<const uint8_t, 256> parameterPage) {
    constexpr uint16_t CrcPolynomial = 0x8005U;
    constexpr uint16_t CrcInitialValue = 0x4F4EU;
    constexpr size_t CrcDataLength = 254U;
    constexpr size_t StoredCrcLowByteOffset = 254U;
    constexpr size_t StoredCrcHighByteOffset = 255U;
    constexpr uint8_t BitsPerByte = 8U;
    constexpr uint16_t MsbMask = 0x8000U;

    uint16_t crc = CrcInitialValue;

    for (const auto byte : parameterPage.first<CrcDataLength>()) {
        crc ^= static_cast<uint16_t>(byte) << BitsPerByte;

        for (uint8_t bit = 0U; bit < BitsPerByte; bit++) {
            if ((crc & MsbMask) != 0U) {
                crc = (crc << 1U) ^ CrcPolynomial;
            } else {
                crc <<= 1U;
            }
        }
    }

    const uint16_t StoredCrc = static_cast<uint16_t>(parameterPage[StoredCrcLowByteOffset]) |
                               (static_cast<uint16_t>(parameterPage[StoredCrcHighByteOffset]) << BitsPerByte);

    return crc == StoredCrc;
}

etl::expected<void, NANDErrorCode> MT29F::validateDeviceParameters() {
    constexpr size_t OnfiDataBytesPerPageOffset = 80U;
    constexpr size_t OnfiSpareBytesPerPageOffset = 84U;
    constexpr size_t OnfiPagesPerBlockOffset = 92U;
    constexpr size_t OnfiBlocksPerLunOffset = 96U;
    constexpr uint8_t OnfiParameterPageCopies = 3U;
    constexpr uint8_t ParameterPageAddress = 0x00U;

    sendCommand(Commands::READ_PARAM_PAGE);

    sendAddress(ParameterPageAddress);
    
    busyWaitNanoseconds(TwhrNs);

    if (auto waitResult = waitForReadyOrReset(TimeoutReadUs); not waitResult.has_value()) {
        return waitResult;
    }

    busyWaitNanoseconds(TrrNs);

    sendCommand(Commands::READ_MODE);
    
    busyWaitNanoseconds(TwhrNs);

    for (uint8_t copy = 0U; copy < OnfiParameterPageCopies; copy++) {
        etl::array<uint8_t, 256> parametersPageData;

        for (auto& byte : parametersPageData) {
            byte = readData();
        }

        if (not validateParameterPageCRC(parametersPageData)) {
            continue;
        }

        auto asUint16 = [](uint8_t byte0, uint8_t byte1) -> uint16_t {
            return byte0 | (static_cast<uint16_t>(byte1) << 8U);
        };

        auto asUint32 = [](uint8_t byte0, uint8_t byte1, uint8_t byte2, uint8_t byte3) -> uint32_t {
            return byte0 | (static_cast<uint32_t>(byte1) << 8U) |
                   (static_cast<uint32_t>(byte2) << 16U) | (static_cast<uint32_t>(byte3) << 24U);
        };

        const uint32_t ReadDataBytesPerPage = asUint32(parametersPageData[OnfiDataBytesPerPageOffset],
                                                       parametersPageData[OnfiDataBytesPerPageOffset + 1U],
                                                       parametersPageData[OnfiDataBytesPerPageOffset + 2U],
                                                       parametersPageData[OnfiDataBytesPerPageOffset + 3U]);

        const uint16_t ReadSpareBytesPerPage = asUint16(parametersPageData[OnfiSpareBytesPerPageOffset],
                                                        parametersPageData[OnfiSpareBytesPerPageOffset + 1U]);

        const uint32_t ReadPagesPerBlock = asUint32(parametersPageData[OnfiPagesPerBlockOffset],
                                                    parametersPageData[OnfiPagesPerBlockOffset + 1U],
                                                    parametersPageData[OnfiPagesPerBlockOffset + 2U],
                                                    parametersPageData[OnfiPagesPerBlockOffset + 3U]);

        const uint32_t ReadBlocksPerLun = asUint32(parametersPageData[OnfiBlocksPerLunOffset],
                                                   parametersPageData[OnfiBlocksPerLunOffset + 1U],
                                                   parametersPageData[OnfiBlocksPerLunOffset + 2U],
                                                   parametersPageData[OnfiBlocksPerLunOffset + 3U]);

        const bool IsGeometryValid = (ReadDataBytesPerPage == DataBytesPerPage)
                                     and (ReadSpareBytesPerPage == SpareBytesPerPage)
                                     and (ReadPagesPerBlock == PagesPerBlock)
                                     and (ReadBlocksPerLun == BlocksPerLun);

        if (not IsGeometryValid) {
            continue;
        }

        return {};
    }

    LOG_ERROR << "NAND: All parameter page copies were invalid (possible bit flip). Will use the hardcoded geometry values";
    return {};
}


/* ============= Address and Status Utilities ============= */

void MT29F::buildAddressCycles(const NANDAddress& address, AddressCycles& cycles) {
    constexpr uint8_t ByteMask = 0xFFU;
    constexpr uint8_t ColumnHighByteMask = 0x3FU;
    constexpr uint8_t PageMask = 0x7FU;
    constexpr uint8_t SingleBitMask = 0x01U;
    constexpr uint8_t BlockHighBitsMask = 0x07U;

    constexpr uint8_t BitsPerByte = 8U;
    constexpr uint8_t PageBitsWidth = 7U;
    constexpr uint8_t BlockShiftForRowAddress2 = 1U;
    constexpr uint8_t BlockShiftForRowAddress3 = 9U;
    constexpr uint8_t LunShiftInRowAddress3 = 3U;

    cycles[static_cast<size_t>(AddressCycle::COLUMN_ADDRESS_1)] = address.column & ByteMask;
    cycles[static_cast<size_t>(AddressCycle::COLUMN_ADDRESS_2)] = (address.column >> BitsPerByte) & ColumnHighByteMask;
    cycles[static_cast<size_t>(AddressCycle::ROW_ADDRESS_1)] = (address.page & PageMask) | 
                                                               ((address.block & SingleBitMask) << PageBitsWidth);
    cycles[static_cast<size_t>(AddressCycle::ROW_ADDRESS_2)] = (address.block >> BlockShiftForRowAddress2) & ByteMask;
    cycles[static_cast<size_t>(AddressCycle::ROW_ADDRESS_3)] = ((address.block >> BlockShiftForRowAddress3) & BlockHighBitsMask) |
                                                               ((address.lun & SingleBitMask) << LunShiftInRowAddress3);
}

etl::expected<void, NANDErrorCode> MT29F::validateAddress(const NANDAddress& address) {
    if ((address.lun >= LunsPerCe)
     or (address.block >= BlocksPerLun)
     or (address.page >= PagesPerBlock)
     or (address.column >= TotalBytesPerPage)) {
        return etl::unexpected(NANDErrorCode::ADDRESS_OUT_OF_BOUNDS);
    }
    return {};
}

uint8_t MT29F::readStatusRegister() {
    sendCommand(Commands::READ_STATUS);

    busyWaitNanoseconds(TwhrNs);

    uint8_t status = readData();

    busyWaitNanoseconds(TrhwNs);

    return status;
}

etl::expected<void, NANDErrorCode> MT29F::ensureDeviceReady() {
    if (isReady(readStatusRegister())) {
        return {};
    }

    return resetAfterFault();
}

etl::expected<void, NANDErrorCode> MT29F::verifyWriteEnabled() {
    if (nandWriteProtectPin != PIO_PIN_NONE) {
        if (isWriteProtected(readStatusRegister())) {
            return etl::unexpected(NANDErrorCode::WRITE_PROTECTED);
        }
    }

    return {};
}

/* ============= Wait Policy ============= */

etl::expected<void, NANDErrorCode> MT29F::waitForReady(uint32_t timeoutUs) {
    const bool UsePureBusyWait = (timeoutUs <= BusyWaitThresholdUs);
    uint32_t elapsedUs = 0U;
    constexpr bool PinLevelBusy = static_cast<bool>(ActiveLowPin::ASSERTED);

    if (nandReadyBusyPin != PIO_PIN_NONE) {
        while (PIO_PinRead(nandReadyBusyPin) == PinLevelBusy) {
            if (elapsedUs > timeoutUs) {
                return etl::unexpected(NANDErrorCode::TIMEOUT);
            }

            if (UsePureBusyWait or (elapsedUs < BusyWaitThresholdUs)) {
                busyWaitMicroseconds(BusyWaitPollIntervalUs);
                elapsedUs += BusyWaitPollIntervalUs;
            } else {
                if (not yieldMilliseconds.call_if(YieldIntervalMs)) {
                    busyWaitMicroseconds(YieldIntervalMs * 1000U);
                }
                elapsedUs += YieldIntervalMs * 1000U;
            }
        }
    }

    while (true) {
        if (isReady(readStatusRegister())) {
            return {};
        }

        if (elapsedUs > timeoutUs) {
            return etl::unexpected(NANDErrorCode::TIMEOUT);
        }

        if (UsePureBusyWait or (elapsedUs < BusyWaitThresholdUs)) {
            busyWaitMicroseconds(BusyWaitPollIntervalUs);
            elapsedUs += BusyWaitPollIntervalUs;
        } else {
            if (not yieldMilliseconds.call_if(YieldIntervalMs)) {
                busyWaitMicroseconds(YieldIntervalMs * 1000U);
            }
            elapsedUs += YieldIntervalMs * 1000U;
        }
    }
}

etl::expected<void, NANDErrorCode> MT29F::waitForReadyOrReset(uint32_t timeoutUs) {
    const auto waitResult = waitForReady(timeoutUs);

    if (waitResult.has_value()) {
        return {};
    }

    if (const auto resetResult = resetAfterFault(); not resetResult.has_value()) {
        return resetResult;
    }

    return waitResult;
}

etl::expected<void, NANDErrorCode> MT29F::resetAfterFault() {
    faultResetCount++;

    return reset();
}


/* ============= Timing Utilities ============= */

__attribute__((noinline, section(".ramfunc")))
void MT29F::busyWaitCycles(uint32_t cycles) {
    constexpr uint32_t CyclesPerLoop = 2U;

    uint32_t iterations = cycles / CyclesPerLoop;

    if (iterations == 0U) {
        return;
    }

    __asm__ volatile (
        ".align 4              \n"
        "1:  subs %0, %0, #1   \n"
        "    bne  1b           \n"
        : "+r" (iterations)
        :
        : "cc"
    );
}


/* ============= Public Interface - Initialization ============= */

etl::expected<void, NANDErrorCode> MT29F::initialize() {
    if (isInitialized) {
        return etl::unexpected(NANDErrorCode::ALREADY_INITIALIZED);
    }

    enableNandFlashMode(nandChipSelect);

    if (nandWriteProtectPin == PIO_PIN_NONE) {
        LOG_INFO << "NAND: Write protection pin not provided. Hardware write protection disabled";
    } else {
        disableWrites();
    }

    if (nandReadyBusyPin == PIO_PIN_NONE) {
        LOG_INFO << "NAND: Ready/busy pin not provided. Using status register polling";
    }

    if (auto resetResult = reset(); not resetResult.has_value()) {
        LOG_ERROR << ((resetResult.error() == NANDErrorCode::DEVICE_ID_MISMATCH) ? "NAND: Device ID mismatch" : "NAND: Reset failed");
        return resetResult;
    }

    constexpr etl::array<uint8_t, 4> ExpectedOnfi { 'O', 'N', 'F', 'I' };
    
    etl::array<uint8_t, 4> onfiSignature;

    readONFISignature(onfiSignature);

    if (not etl::equal(onfiSignature.begin(), onfiSignature.end(), ExpectedOnfi.begin())) {
        LOG_ERROR << "NAND: ONFI signature verification failed";
    }

    if (auto parameterResult = validateDeviceParameters(); not parameterResult.has_value()) {
        return parameterResult;
    }

    if (auto scanResult = scanFactoryBadBlocks(); not scanResult.has_value()) {
        return scanResult;
    }

    isInitialized = true;

    return {};
}

etl::expected<void, NANDErrorCode> MT29F::reset() {
    sendCommand(Commands::RESET);

    busyWaitNanoseconds(TwbNs);

    if (auto waitResult = waitForReady(TimeoutResetUs); not waitResult.has_value()) {
        return etl::unexpected(NANDErrorCode::DEVICE_UNRESPONSIVE);
    }

    etl::array<uint8_t, 5> deviceId {};

    readDeviceID(deviceId);

    if (not etl::equal(ExpectedDeviceId.begin(), ExpectedDeviceId.end(), deviceId.begin())) {
        return etl::unexpected(NANDErrorCode::DEVICE_ID_MISMATCH);
    }

    return {};
}


/* ============= Public Interface - Data Operations ============= */

etl::expected<void, NANDErrorCode> MT29F::readPage(const NANDAddress& address, etl::span<uint8_t> data) {
    if (not isInitialized) {
        return etl::unexpected(NANDErrorCode::NOT_INITIALIZED);
    }

    if (data.size() > (TotalBytesPerPage - address.column)) {
        return etl::unexpected(NANDErrorCode::INVALID_PARAMETER);
    }

    if (auto validateResult = validateAddress(address); not validateResult.has_value()) {
        return validateResult;
    }

    if (auto readyResult = ensureDeviceReady(); not readyResult.has_value()) {
        return readyResult;
    }

    if (auto commandResult = executeReadCommandSequence(address); not commandResult.has_value()) {
        return commandResult;
    }

    for (auto& byte : data) {
        byte = readData();
    }

    busyWaitNanoseconds(TrhwNs);

    return {};
}

etl::expected<void, NANDErrorCode> MT29F::programPage(const NANDAddress& address, etl::span<const uint8_t> data) {
    if (not isInitialized) {
        return etl::unexpected(NANDErrorCode::NOT_INITIALIZED);
    }

    if (data.size() > (TotalBytesPerPage - address.column)) {
        return etl::unexpected(NANDErrorCode::INVALID_PARAMETER);
    }

    if ((address.column <= BlockMarkerOffset) and ((address.column + data.size()) > BlockMarkerOffset)) {
        const size_t MarkerIndex = BlockMarkerOffset - address.column;
        const uint8_t MarkerValue = data[MarkerIndex];

        if (MarkerValue != GoodBlockMarker) {
            return etl::unexpected(NANDErrorCode::INVALID_PARAMETER);
        }
    }

    if (auto validateResult = validateAddress(address); not validateResult.has_value()) {
        return validateResult;
    }

    if (auto readyResult = ensureDeviceReady(); not readyResult.has_value()) {
        return readyResult;
    }

    AddressCycles cycles;
    buildAddressCycles(address, cycles);

    {
        WriteEnableGuard guard(*this);

        if (auto writeEnabledResult = verifyWriteEnabled(); not writeEnabledResult.has_value()) {
            return writeEnabledResult;
        }

        sendCommand(Commands::PAGE_PROGRAM);

        for (const auto& cycle : cycles) {
            sendAddress(cycle);
        }

        busyWaitNanoseconds(TadlNs);

        for (const auto& byte : data) {
            sendData(byte);
        }

        sendCommand(Commands::PAGE_PROGRAM_CONFIRM);

        busyWaitNanoseconds(TwbNs);

        if (auto waitResult = waitForReadyOrReset(TimeoutProgramUs); not waitResult.has_value()) {
            return waitResult;
        }
    }

    if (hasOperationFailed(readStatusRegister())) {
        return etl::unexpected(NANDErrorCode::PROGRAM_FAILED);
    }

    return {};
}

etl::expected<void, NANDErrorCode> MT29F::readPageWithSpare(const NANDAddress& address, etl::span<uint8_t> data, etl::span<uint8_t> spare) {
    if (not isInitialized) {
        return etl::unexpected(NANDErrorCode::NOT_INITIALIZED);
    }

    if ((address.column != 0U) or (data.size() != DataBytesPerPage)
        or spare.empty() or (spare.size() > SpareBytesPerPage)) {
        return etl::unexpected(NANDErrorCode::INVALID_PARAMETER);
    }

    if (auto validateResult = validateAddress(address); not validateResult.has_value()) {
        return validateResult;
    }

    if (auto readyResult = ensureDeviceReady(); not readyResult.has_value()) {
        return readyResult;
    }

    if (auto commandResult = executeReadCommandSequence(address); not commandResult.has_value()) {
        return commandResult;
    }

    for (auto& byte : data) {
        byte = readData();
    }

    for (auto& byte : spare) {
        byte = readData();
    }

    busyWaitNanoseconds(TrhwNs);

    return {};
}

etl::expected<void, NANDErrorCode> MT29F::programPageWithSpare(const NANDAddress& address, etl::span<const uint8_t> data, etl::span<const uint8_t> spare) {
    if (not isInitialized) {
        return etl::unexpected(NANDErrorCode::NOT_INITIALIZED);
    }

    if ((address.column != 0U) or (data.size() != DataBytesPerPage)
        or spare.empty() or (spare.size() > SpareBytesPerPage)) {
        return etl::unexpected(NANDErrorCode::INVALID_PARAMETER);
    }

    if (spare[0] != GoodBlockMarker) {
        return etl::unexpected(NANDErrorCode::INVALID_PARAMETER);
    }

    if (auto validateResult = validateAddress(address); not validateResult.has_value()) {
        return validateResult;
    }

    if (auto readyResult = ensureDeviceReady(); not readyResult.has_value()) {
        return readyResult;
    }

    AddressCycles cycles;
    buildAddressCycles(address, cycles);

    {
        WriteEnableGuard guard(*this);

        if (auto writeEnabledResult = verifyWriteEnabled(); not writeEnabledResult.has_value()) {
            return writeEnabledResult;
        }

        sendCommand(Commands::PAGE_PROGRAM);

        for (const auto& cycle : cycles) {
            sendAddress(cycle);
        }

        busyWaitNanoseconds(TadlNs);

        for (const auto& byte : data) {
            sendData(byte);
        }

        for (const auto& byte : spare) {
            sendData(byte);
        }

        sendCommand(Commands::PAGE_PROGRAM_CONFIRM);

        busyWaitNanoseconds(TwbNs);

        if (auto waitResult = waitForReadyOrReset(TimeoutProgramUs); not waitResult.has_value()) {
            return waitResult;
        }
    }

    if (hasOperationFailed(readStatusRegister())) {
        return etl::unexpected(NANDErrorCode::PROGRAM_FAILED);
    }

    return {};
}

etl::expected<void, NANDErrorCode> MT29F::eraseBlock(uint16_t block, uint8_t lun) {
    if (not isInitialized) {
        return etl::unexpected(NANDErrorCode::NOT_INITIALIZED);
    }

    if ((block >= BlocksPerLun) or (lun >= LunsPerCe)) {
        return etl::unexpected(NANDErrorCode::ADDRESS_OUT_OF_BOUNDS);
    }

    if (auto readyResult = ensureDeviceReady(); not readyResult.has_value()) {
        return readyResult;
    }

    const NANDAddress Address { lun, block, 0U, 0U };
    AddressCycles cycles;
    buildAddressCycles(Address, cycles);

    {
        WriteEnableGuard guard(*this);

        if (auto writeEnabledResult = verifyWriteEnabled(); not writeEnabledResult.has_value()) {
            return writeEnabledResult;
        }

        sendCommand(Commands::ERASE_BLOCK);

        sendAddress(cycles[static_cast<size_t>(AddressCycle::ROW_ADDRESS_1)]);
        sendAddress(cycles[static_cast<size_t>(AddressCycle::ROW_ADDRESS_2)]);
        sendAddress(cycles[static_cast<size_t>(AddressCycle::ROW_ADDRESS_3)]);

        sendCommand(Commands::ERASE_BLOCK_CONFIRM);

        busyWaitNanoseconds(TwbNs);

        if (auto waitResult = waitForReadyOrReset(TimeoutEraseUs); not waitResult.has_value()) {
            return waitResult;
        }
    }

    if (hasOperationFailed(readStatusRegister())) {
        return etl::unexpected(NANDErrorCode::ERASE_FAILED);
    }

    return {};
}


/* ============= Public Interface - Bad Block Management ============= */

etl::expected<bool, NANDErrorCode> MT29F::isBlockBad(uint16_t block, uint8_t lun) const {
    if ((block >= BlocksPerLun) or (lun >= LunsPerCe)) {
        return etl::unexpected(NANDErrorCode::ADDRESS_OUT_OF_BOUNDS);
    }

    return badBlockBitset[lun].test(block);
}


/* ==================== Multi-Plane Operations ==================== */

etl::expected<void, NANDErrorCode> MT29F::eraseBlockMultiPlane(uint16_t block0, uint16_t block1, uint8_t lun) {
    if (not isInitialized) {
        return etl::unexpected(NANDErrorCode::NOT_INITIALIZED);
    }

    if ((block0 >= BlocksPerLun) or (block1 >= BlocksPerLun) or (lun >= LunsPerCe)) {
        return etl::unexpected(NANDErrorCode::ADDRESS_OUT_OF_BOUNDS);
    }

    if (getPlane(block0) == getPlane(block1)) {
        return etl::unexpected(NANDErrorCode::PLANE_MISMATCH);
    }

    if (auto readyResult = ensureDeviceReady(); not readyResult.has_value()) {
        return readyResult;
    }

    const NANDAddress Address0 { lun, block0, 0U, 0U };
    const NANDAddress Address1 { lun, block1, 0U, 0U };
    AddressCycles cycles0;
    AddressCycles cycles1;
    buildAddressCycles(Address0, cycles0);
    buildAddressCycles(Address1, cycles1);

    {
        WriteEnableGuard guard(*this);

        if (auto writeEnabledResult = verifyWriteEnabled(); not writeEnabledResult.has_value()) {
            return writeEnabledResult;
        }

        sendCommand(Commands::ERASE_BLOCK);

        sendAddress(cycles0[static_cast<size_t>(AddressCycle::ROW_ADDRESS_1)]);
        sendAddress(cycles0[static_cast<size_t>(AddressCycle::ROW_ADDRESS_2)]);
        sendAddress(cycles0[static_cast<size_t>(AddressCycle::ROW_ADDRESS_3)]);

        sendCommand(Commands::ERASE_MULTIPLANE_CONFIRM);

        sendCommand(Commands::ERASE_BLOCK);

        sendAddress(cycles1[static_cast<size_t>(AddressCycle::ROW_ADDRESS_1)]);
        sendAddress(cycles1[static_cast<size_t>(AddressCycle::ROW_ADDRESS_2)]);
        sendAddress(cycles1[static_cast<size_t>(AddressCycle::ROW_ADDRESS_3)]);

        sendCommand(Commands::ERASE_BLOCK_CONFIRM);

        busyWaitNanoseconds(TwbNs);

        if (auto waitResult = waitForReadyOrReset(TimeoutEraseUs); not waitResult.has_value()) {
            return waitResult;
        }
    }

    if (hasOperationFailed(readStatusRegister())) {
        return etl::unexpected(NANDErrorCode::MULTIPLANE_FAILED);
    }

    return {};
}


/* ==================== Copyback Operations ==================== */

etl::expected<void, NANDErrorCode> MT29F::copyback(const NANDAddress& sourceAddress,
                                                   const NANDAddress& destinationAddress) {

    if (getPlane(sourceAddress.block) != getPlane(destinationAddress.block)) {
        return etl::unexpected(NANDErrorCode::PLANE_MISMATCH);
    }

    if (auto readResult = copybackRead(sourceAddress); not readResult.has_value()) {
        return readResult;
    }

    return copybackProgram(destinationAddress);
}

etl::expected<void, NANDErrorCode> MT29F::copybackRead(const NANDAddress& sourceAddress) {
    if (not isInitialized) {
        return etl::unexpected(NANDErrorCode::NOT_INITIALIZED);
    }

    if (auto validateResult = validateAddress(sourceAddress); not validateResult.has_value()) {
        return validateResult;
    }

    if (auto readyResult = ensureDeviceReady(); not readyResult.has_value()) {
        return readyResult;
    }

    AddressCycles cycles;
    buildAddressCycles(sourceAddress, cycles);

    sendCommand(Commands::READ_MODE);

    for (const auto& cycle : cycles) {
        sendAddress(cycle);
    }

    sendCommand(Commands::COPYBACK_READ_CONFIRM);

    busyWaitNanoseconds(TwbNs);

    if (auto waitResult = waitForReadyOrReset(TimeoutReadUs); not waitResult.has_value()) {
        return waitResult;
    }

    return {};
}

etl::expected<void, NANDErrorCode> MT29F::copybackProgram(const NANDAddress& destinationAddress) {
    if (not isInitialized) {
        return etl::unexpected(NANDErrorCode::NOT_INITIALIZED);
    }

    if (auto validateResult = validateAddress(destinationAddress); not validateResult.has_value()) {
        return validateResult;
    }

    if (auto readyResult = ensureDeviceReady(); not readyResult.has_value()) {
        return readyResult;
    }

    AddressCycles cycles;
    buildAddressCycles(destinationAddress, cycles);

    {
        WriteEnableGuard guard(*this);

        if (auto writeEnabledResult = verifyWriteEnabled(); not writeEnabledResult.has_value()) {
            return writeEnabledResult;
        }

        sendCommand(Commands::COPYBACK_PROGRAM);

        for (const auto& cycle : cycles) {
            sendAddress(cycle);
        }

        sendCommand(Commands::PAGE_PROGRAM_CONFIRM);

        busyWaitNanoseconds(TwbNs);

        if (auto waitResult = waitForReadyOrReset(TimeoutProgramUs); not waitResult.has_value()) {
            return waitResult;
        }
    }

    if (hasOperationFailed(readStatusRegister())) {
        return etl::unexpected(NANDErrorCode::COPYBACK_FAILED);
    }

    return {};
}

etl::expected<void, NANDErrorCode> MT29F::copybackViaHost(const NANDAddress& sourceAddress,
                                                          const NANDAddress& destinationAddress,
                                                          etl::span<uint8_t> buffer) {

    if (buffer.size() < DataBytesPerPage) {
        return etl::unexpected(NANDErrorCode::INVALID_PARAMETER);
    }

    const NANDAddress ReadAddress { sourceAddress.lun, sourceAddress.block, sourceAddress.page, 0U };

    if (auto readResult = readPage(ReadAddress, buffer.first(DataBytesPerPage)); not readResult.has_value()) {
        return readResult;
    }

    const NANDAddress WriteAddress { destinationAddress.lun, destinationAddress.block, destinationAddress.page, 0U };

    if (auto programResult = programPage(WriteAddress, buffer.first(DataBytesPerPage)); not programResult.has_value()) {
        return programResult;
    }

    return {};
}
