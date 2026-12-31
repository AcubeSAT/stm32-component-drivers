#include "NandBlockDevice.hpp"

#include <etl/algorithm.h>

etl::string_view NandBlockDevice::toString(BlockDeviceError error) {
    switch (error) {
        case BlockDeviceError::NOT_INITIALIZED:
            return "NOT_INITIALIZED";
        case BlockDeviceError::INVALID_DIE_COUNT:
            return "INVALID_DIE_COUNT";
        case BlockDeviceError::MISMATCHED_BUS_DELEGATES:
            return "MISMATCHED_BUS_DELEGATES";
        case BlockDeviceError::OUT_OF_BOUNDS:
            return "OUT_OF_BOUNDS";
        case BlockDeviceError::INVALID_PARAMETER:
            return "INVALID_PARAMETER";
        case BlockDeviceError::DRIVER_ERROR:
            return "DRIVER_ERROR";
        case BlockDeviceError::IO:
            return "IO";
        case BlockDeviceError::BAD_BLOCK:
            return "BAD_BLOCK";
        case BlockDeviceError::UNCORRECTABLE:
            return "UNCORRECTABLE";
        case BlockDeviceError::INCOMPATIBLE_LAYOUT:
            return "INCOMPATIBLE_LAYOUT";
        case BlockDeviceError::DIE_UNRESPONSIVE:
            return "DIE_UNRESPONSIVE";
        case BlockDeviceError::DEVICE_ID_MISMATCH:
            return "DEVICE_ID_MISMATCH";
        default:
            return "UNKNOWN";
    }
}

NandBlockDevice::NandBlockDevice(etl::span<const DieConfiguration> dieConfigurations, YieldDelegate yieldDelegate,
                                 BusLockDelegate lockBus, BusLockDelegate unlockBus)
    : hasMismatchedBusDelegates{lockBus.is_valid() != unlockBus.is_valid()},
      lockBus{lockBus},
      unlockBus{unlockBus} {
    if (dieConfigurations.empty() or (dieConfigurations.size() > MaxDieCount)) {
        return;
    }

    for (const DieConfiguration& dieConfiguration : dieConfigurations) {
        dies.emplace_back(dieConfiguration.chipSelect, dieConfiguration.readyBusyPin, dieConfiguration.writeProtectPin, yieldDelegate);
    }

    programSpare.fill(NandEcc::ErasedByte);
    etl::fill_n(programSpare.begin() + VersionOffset, NandEcc::VersionCopyCount, NandEcc::SpareAreaLayoutVersion);
}

etl::expected<void, BlockDeviceError> NandBlockDevice::initialize() {
    if (dies.empty()) {
        return etl::unexpected(BlockDeviceError::INVALID_DIE_COUNT);
    }

    if (hasMismatchedBusDelegates) {
        return etl::unexpected(BlockDeviceError::MISMATCHED_BUS_DELEGATES);
    }

    if (isInitialized) {
        return {};
    }

    for (MT29F& die : dies) {
        BusGuard lock{*this};

        if (const auto initializeResult = die.initialize();
            (not initializeResult.has_value()) and (initializeResult.error() != NANDErrorCode::ALREADY_INITIALIZED)) {
            return etl::unexpected(toBlockDeviceError(initializeResult.error()));
        }
    }

    isInitialized = true;

    return {};
}

etl::expected<void, BlockDeviceError> NandBlockDevice::resetDies() {
    if (not isInitialized) {
        return etl::unexpected(BlockDeviceError::NOT_INITIALIZED);
    }

    for (MT29F& die : dies) {
        BusGuard lock{*this};

        if (const auto resetResult = die.reset(); not resetResult.has_value()) {
            return etl::unexpected(toBlockDeviceError(resetResult.error()));
        }
    }

    return {};
}

bool NandBlockDevice::isBlockFailure(NANDErrorCode error) {
    return (error == NANDErrorCode::PROGRAM_FAILED)
           or (error == NANDErrorCode::ERASE_FAILED)
           or (error == NANDErrorCode::TIMEOUT);
}

BlockDeviceError NandBlockDevice::toBlockDeviceError(NANDErrorCode error) {
    switch (error) {
        case NANDErrorCode::DEVICE_UNRESPONSIVE:
            return BlockDeviceError::DIE_UNRESPONSIVE;
        case NANDErrorCode::DEVICE_ID_MISMATCH:
            return BlockDeviceError::DEVICE_ID_MISMATCH;
        case NANDErrorCode::TIMEOUT:
            [[fallthrough]];
        case NANDErrorCode::WRITE_PROTECTED:
            return BlockDeviceError::IO;
        default:
            return BlockDeviceError::DRIVER_ERROR;
    }
}

BlockDeviceError NandBlockDevice::handleOperationFailure(MT29F& die, uint16_t localBlock, NANDErrorCode error) {
    if (isBlockFailure(error)) {
        if (const auto markResult = die.markBadBlock(localBlock); not markResult.has_value()) {
            return BlockDeviceError::DRIVER_ERROR;
        }

        return BlockDeviceError::BAD_BLOCK;
    }

    return toBlockDeviceError(error);
}

etl::expected<void, BlockDeviceError> NandBlockDevice::ensureBlockIsGood(uint32_t block) const {
    const auto badBlockResult = isBlockBad(block);

    if (not badBlockResult.has_value()) {
        return etl::unexpected(badBlockResult.error());
    }

    if (badBlockResult.value()) {
        return etl::unexpected(BlockDeviceError::BAD_BLOCK);
    }

    return {};
}

etl::expected<bool, BlockDeviceError> NandBlockDevice::isBlockBad(uint32_t block) const {
    if (not isInitialized) {
        return etl::unexpected(BlockDeviceError::NOT_INITIALIZED);
    }

    if (block >= getBlockCount()) {
        return etl::unexpected(BlockDeviceError::INVALID_PARAMETER);
    }

    const auto badBlockResult = getDie(block).isBlockBad(toLocalBlock(block));

    if (not badBlockResult.has_value()) {
        return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
    }

    return badBlockResult.value();
}

etl::expected<uint32_t, BlockDeviceError> NandBlockDevice::countBadBlocks(size_t dieIndex) const {
    if (not isInitialized) {
        return etl::unexpected(BlockDeviceError::NOT_INITIALIZED);
    }

    if (dieIndex >= dies.size()) {
        return etl::unexpected(BlockDeviceError::OUT_OF_BOUNDS);
    }

    uint32_t count = 0U;

    for (uint16_t block = 0U; block < BlocksPerDie; block++) {
        const auto badBlockResult = dies[dieIndex].isBlockBad(block);

        if (not badBlockResult.has_value()) {
            return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
        }

        if (badBlockResult.value()) {
            count++;
        }
    }

    return count;
}

uint32_t NandBlockDevice::getFaultResetCount() const {
    uint32_t count = 0U;

    for (const MT29F& die : dies) {
        count += die.getFaultResetCount();
    }

    return count;
}


/* ============= Page / block operations ============= */

etl::expected<void, BlockDeviceError> NandBlockDevice::transferPageFromDie(MT29F& die, const MT29F::NANDAddress& address,
                                                                           etl::span<uint8_t, PageSize> pageData) {
    BusGuard lock{*this};

    auto readResult = die.readPageWithSpare(address, pageData, readSpare);

    if ((not readResult.has_value()) and (readResult.error() == NANDErrorCode::TIMEOUT)) {
        readResult = die.readPageWithSpare(address, pageData, readSpare);
    }

    if (not readResult.has_value()) {
        return etl::unexpected(toBlockDeviceError(readResult.error()));
    }

    return {};
}

etl::expected<void, BlockDeviceError> NandBlockDevice::readPages(uint32_t block, size_t offset, etl::span<uint8_t> buffer) {
    if (not isInitialized) {
        return etl::unexpected(BlockDeviceError::NOT_INITIALIZED);
    }

    if (not isValidPageRange(block, offset, buffer.size())) {
        return etl::unexpected(BlockDeviceError::INVALID_PARAMETER);
    }

    MT29F& targetDie = getDie(block);

    const etl::span<const uint8_t, NandEcc::ParityBytesPerPage> parity{readSpare.data() + ParityOffset,
                                                                       NandEcc::ParityBytesPerPage};
    const etl::span<const uint8_t, NandEcc::VersionCopyCount> version{readSpare.data() + VersionOffset,
                                                                      NandEcc::VersionCopyCount};

    for (size_t pageIndex = 0U; pageIndex < buffer.size() / PageSize; pageIndex++) {
        const MT29F::NANDAddress address = makePageAddress(block, offset, pageIndex);
        const etl::span<uint8_t, PageSize> pageData = getPageSpan(buffer, pageIndex);

        if (const auto transferResult = transferPageFromDie(targetDie, address, pageData); not transferResult.has_value()) {
            return etl::unexpected(transferResult.error());
        }

        const auto correctResult = NandEcc::correct(pageData, parity, version);
        if (not correctResult.has_value()) {
            if (correctResult.error() == NandEcc::EccError::INCOMPATIBLE_LAYOUT) {
                return etl::unexpected(BlockDeviceError::INCOMPATIBLE_LAYOUT);
            }

            return etl::unexpected(BlockDeviceError::UNCORRECTABLE);
        }

    }

    return {};
}

etl::expected<void, BlockDeviceError> NandBlockDevice::programPages(uint32_t block, size_t offset, etl::span<const uint8_t> data) {
    if (not isInitialized) {
        return etl::unexpected(BlockDeviceError::NOT_INITIALIZED);
    }

    if (not isValidPageRange(block, offset, data.size())) {
        return etl::unexpected(BlockDeviceError::INVALID_PARAMETER);
    }

    MT29F& targetDie = getDie(block);
    const uint16_t localBlock = toLocalBlock(block);

    if (const auto goodBlockResult = ensureBlockIsGood(block); not goodBlockResult.has_value()) {
        return etl::unexpected(goodBlockResult.error());
    }

    const etl::span<uint8_t, NandEcc::ParityBytesPerPage> parity{programSpare.data() + ParityOffset,
                                                                 NandEcc::ParityBytesPerPage};

    for (size_t pageIndex = 0U; pageIndex < data.size() / PageSize; pageIndex++) {
        const MT29F::NANDAddress address = makePageAddress(block, offset, pageIndex);
        const etl::span<const uint8_t, PageSize> pageData = getPageSpan(data, pageIndex);

        NandEcc::computeParity(pageData, parity);

        BusGuard lock{*this};

        if (const auto programResult = targetDie.programPageWithSpare(address, pageData, programSpare);
            not programResult.has_value()) {
            return etl::unexpected(handleOperationFailure(targetDie, localBlock, programResult.error()));
        }
    }

    return {};
}

etl::expected<void, BlockDeviceError> NandBlockDevice::eraseBlock(uint32_t block) {
    if (not isInitialized) {
        return etl::unexpected(BlockDeviceError::NOT_INITIALIZED);
    }

    if (block >= getBlockCount()) {
        return etl::unexpected(BlockDeviceError::INVALID_PARAMETER);
    }

    MT29F& targetDie = getDie(block);
    const uint16_t localBlock = toLocalBlock(block);

    if (const auto goodBlockResult = ensureBlockIsGood(block); not goodBlockResult.has_value()) {
        return etl::unexpected(goodBlockResult.error());
    }

    BusGuard lock{*this};

    if (const auto eraseResult = targetDie.eraseBlock(localBlock); not eraseResult.has_value()) {
        return etl::unexpected(handleOperationFailure(targetDie, localBlock, eraseResult.error()));
    }

    return {};
}
