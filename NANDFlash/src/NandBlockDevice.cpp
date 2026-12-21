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
            return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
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
            return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
        }

        if (not die.hasExpectedDeviceId()) {
            return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
        }
    }

    return {};
}

bool NandBlockDevice::isBlockFailure(NANDErrorCode error) {
    return (error == NANDErrorCode::PROGRAM_FAILED)
           or (error == NANDErrorCode::ERASE_FAILED)
           or (error == NANDErrorCode::TIMEOUT);
}

etl::expected<void, BlockDeviceError> NandBlockDevice::resetDieAfterFault(MT29F& die) {
    faultResetCount++;

    if (const auto resetResult = die.reset(); not resetResult.has_value()) {
        return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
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


/* ============= Page / block operations ============= */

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

        {
            BusGuard lock{*this};

            if (const auto readResult = targetDie.readPageWithSpare(address, pageData, readSpare); not readResult.has_value()) {
                if (const auto resetResult = resetDieAfterFault(targetDie); not resetResult.has_value()) {
                    return etl::unexpected(resetResult.error());
                }

                if (const auto retryResult = targetDie.readPageWithSpare(address, pageData, readSpare); not retryResult.has_value()) {
                    return etl::unexpected(BlockDeviceError::IO);
                }
            }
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

    const auto badBlockResult = targetDie.isBlockBad(localBlock);

    if (not badBlockResult.has_value()) {
        return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
    }

    if (badBlockResult.value()) {
        return etl::unexpected(BlockDeviceError::BAD_BLOCK);
    }

    const etl::span<uint8_t, NandEcc::ParityBytesPerPage> parity{programSpare.data() + ParityOffset,
                                                                 NandEcc::ParityBytesPerPage};

    for (size_t pageIndex = 0U; pageIndex < data.size() / PageSize; pageIndex++) {
        const MT29F::NANDAddress address = makePageAddress(block, offset, pageIndex);
        const etl::span<const uint8_t, PageSize> pageData = getPageSpan(data, pageIndex);

        NandEcc::computeParity(pageData, parity);

        BusGuard lock{*this};

        auto programResult = targetDie.programPageWithSpare(address, pageData, programSpare);

        const bool isBlockUnchanged = (not programResult.has_value()) and (not isBlockFailure(programResult.error()));

        if (isBlockUnchanged) {
            if (const auto resetResult = resetDieAfterFault(targetDie); not resetResult.has_value()) {
                return etl::unexpected(resetResult.error());
            }

            programResult = targetDie.programPageWithSpare(address, pageData, programSpare);
        }

        if (not programResult.has_value()) {
            if (programResult.error() == NANDErrorCode::TIMEOUT) {
                if (const auto resetResult = resetDieAfterFault(targetDie); not resetResult.has_value()) {
                    return etl::unexpected(resetResult.error());
                }
            }

            if (isBlockFailure(programResult.error())) {
                if (const auto markResult = targetDie.markBadBlock(localBlock); not markResult.has_value()) {
                    return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
                }

                return etl::unexpected(BlockDeviceError::BAD_BLOCK);
            }

            return etl::unexpected(BlockDeviceError::IO);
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

    const auto badBlockResult = targetDie.isBlockBad(localBlock);

    if (not badBlockResult.has_value()) {
        return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
    }

    if (badBlockResult.value()) {
        return etl::unexpected(BlockDeviceError::BAD_BLOCK);
    }

    BusGuard lock{*this};

    auto eraseResult = targetDie.eraseBlock(localBlock);

    const bool isBlockUnchanged = (not eraseResult.has_value()) and (not isBlockFailure(eraseResult.error()));

    if (isBlockUnchanged) {
        if (const auto resetResult = resetDieAfterFault(targetDie); not resetResult.has_value()) {
            return etl::unexpected(resetResult.error());
        }

        eraseResult = targetDie.eraseBlock(localBlock);
    }

    if (not eraseResult.has_value()) {
        if (eraseResult.error() == NANDErrorCode::TIMEOUT) {
            if (const auto resetResult = resetDieAfterFault(targetDie); not resetResult.has_value()) {
                return etl::unexpected(resetResult.error());
            }
        }

        if (isBlockFailure(eraseResult.error())) {
            if (const auto markResult = targetDie.markBadBlock(localBlock); not markResult.has_value()) {
                return etl::unexpected(BlockDeviceError::DRIVER_ERROR);
            }

            return etl::unexpected(BlockDeviceError::BAD_BLOCK);
        }

        return etl::unexpected(BlockDeviceError::IO);
    }

    return {};
}
