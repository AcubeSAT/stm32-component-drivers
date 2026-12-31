#pragma once

#include "NANDFlash.hpp"
#include "NandEcc.hpp"
#include <cstddef>
#include <cstdint>
#include <etl/algorithm.h>
#include <etl/array.h>
#include <etl/delegate.h>
#include <etl/expected.h>
#include <etl/span.h>
#include <etl/string_view.h>
#include <etl/vector.h>

/**
 * @brief Error codes for NandBlockDevice operations.
 */
enum class BlockDeviceError : uint8_t {
    NOT_INITIALIZED = 1U,      /*!< initialize() not called or failed */
    INVALID_DIE_COUNT,         /*!< DieConfiguration span does not hold 1..MaxDieCount entries */
    MISMATCHED_BUS_DELEGATES,  /*!< Only one of lockBus/unlockBus is bound */
    OUT_OF_BOUNDS,             /*!< Die index exceeds the configured geometry */
    INVALID_PARAMETER,         /*!< Block index, offset, size or alignment outside the geometry (page/block operations) */
    DRIVER_ERROR,              /*!< The MT29F driver failed for a reason other than a timeout, a refused write or a failed die */
    IO,                        /*!< An operation timed out on a die that answers the reset or a write was refused as write protected */
    BAD_BLOCK,                 /*!< Program/erase failed or timed out after confirm or erase of a known bad block */
    UNCORRECTABLE,             /*!< The page failed ECC correction  */
    INCOMPATIBLE_LAYOUT,       /*!< The page has a valid spare area layout version of another ECC version */
    DIE_UNRESPONSIVE,          /*!< A die was not ready after a reset */
    DEVICE_ID_MISMATCH,        /*!< A die was ready after a reset but answered with another device ID */
};

/**
 * @brief Per die hardware configuration for NandBlockDevice.
 */
struct DieConfiguration {
    SMC::ChipSelect chipSelect;
    PIO_PIN readyBusyPin;
    PIO_PIN writeProtectPin;
};

/**
 * @brief Type alias for the injected bus lock/unlock delegates.
 */
using BusLockDelegate = etl::delegate<void()>;

/**
 * @brief Filesystem agnostic page/block device over 1..MaxDieCount MT29F NAND dies.
 *
 * @details Presents all dies as ONE flat array of erase blocks: logical block
 *          b maps to die b / BlocksPerDie, physical block b % BlocksPerDie.
 *          (filesystem needs to handle logical placement and bad block avoidance by 
 *          relocation on its own).
 *
 *          Per page on flash layout:
 *          - columns 0-8191: data area
 *          - column 8192: bad block marker, always programmed 0xFF
 *          - columns 8193-8200: spare area layout version field (4 redundant copies,
 *            then 4 bytes programmed 0xFF)
 *          - columns 8201-8535: 335B BCH parity
 *
 *          The MT29F driver makes every die reset after a fault. This
 *          class decides about the block: a read that timed out is repeated
 *          once and a block that failed a program or an erase is marked bad.
 *
 * @note Thread Safety:
 *       - Bus locking is injected via lock/unlock delegates in the constructor
 *       - Serializing concurrent filesystem actions is the callers's job
 *
 * @ingroup drivers
 */
class NandBlockDevice {
public:
    static constexpr size_t MaxDieCount = 2U;
    static constexpr uint32_t BlocksPerDie = MT29F::BlocksPerLun;

    /* ============= Geometry ============= */

    static constexpr size_t PageSize = MT29F::DataBytesPerPage;     /*!< Read/program granularity */
    static constexpr size_t BlockSize = static_cast<size_t>(MT29F::PagesPerBlock) * MT29F::DataBytesPerPage; /*!< Physical erase block, spare excluded */

    /* ============= Spare area layout ============= */

    static constexpr size_t MarkerOffset = 0U;   /*!< Bad block marker */
    static constexpr size_t VersionOffset = 1U;  /*!< Spare area layout version field, 8 bytes in every layout */
    static constexpr size_t ParityOffset = 9U;   /*!< 335B parity field */
    static constexpr size_t SpareUsedBytes = ParityOffset + NandEcc::ParityBytesPerPage; /*!< 344B, spare bytes transferred with every page read and program */

    static_assert(VersionOffset + NandEcc::VersionCopyCount <= ParityOffset);
    static_assert(NandEcc::DataBytesPerPage == MT29F::DataBytesPerPage);
    static_assert(SpareUsedBytes <= MT29F::SpareBytesPerPage);
    static_assert(BlockSize % PageSize == 0U);

    /**
     * @brief Construct the block device over the given dies.
     *
     * @param dieConfigurations Per die hardware configuration
     * @param yieldDelegate Yield delegate forwarded to each MT29F
     * @param lockBus Delegate acquiring the shared memory bus lock
     * @param unlockBus Delegate releasing the shared memory bus lock
     */
    NandBlockDevice(etl::span<const DieConfiguration> dieConfigurations, YieldDelegate yieldDelegate,
                    BusLockDelegate lockBus, BusLockDelegate unlockBus);

    NandBlockDevice(const NandBlockDevice&) = delete;
    NandBlockDevice& operator=(const NandBlockDevice&) = delete;
    NandBlockDevice(NandBlockDevice&&) = delete;
    NandBlockDevice& operator=(NandBlockDevice&&) = delete;

    ~NandBlockDevice() = default;

    /**
     * @brief Initialize every die (reset + factory bad block scan).
     *
     * @return Success (empty expected) or specific error code
     * @retval BlockDeviceError::INVALID_DIE_COUNT DieConfiguration span not 1..MaxDieCount
     * @retval BlockDeviceError::MISMATCHED_BUS_DELEGATES Only one bus delegate is bound
     * @retval BlockDeviceError::IO The parameter page read of a die timed out
     * @retval BlockDeviceError::DRIVER_ERROR A die failed to initialize for another reason
     * @retval BlockDeviceError::DIE_UNRESPONSIVE A die was not ready after a reset
     * @retval BlockDeviceError::DEVICE_ID_MISMATCH A die answered a reset with another device ID
     */
    [[nodiscard]] etl::expected<void, BlockDeviceError> initialize();

    /**
     * @brief Reset every die and check its device ID.
     *
     * @details For the owner of the NAND supply: RESET must be the first command
     *          after the supply came back. The bad block table is kept.
     *
     * @return Success (empty expected) or specific error code
     * @retval BlockDeviceError::NOT_INITIALIZED initialize() has not succeeded
     * @retval BlockDeviceError::DIE_UNRESPONSIVE A die was not ready after a reset
     * @retval BlockDeviceError::DEVICE_ID_MISMATCH A die answered a reset with another device ID
     */
    [[nodiscard]] etl::expected<void, BlockDeviceError> resetDies();

    /**
     * @brief Number of logical erase blocks.
     * 
     * @note 0 if the DieConfiguration span size was invalid.
     */
    [[nodiscard]] uint32_t getBlockCount() const {
        return static_cast<uint32_t>(dies.size()) * BlocksPerDie;
    }

    /**
     * @brief Number of configured dies.
     *
     * @note 0 if the DieConfiguration span size was invalid.
     */
    [[nodiscard]] size_t getDieCount() const {
        return dies.size();
    }

    /**
     * @brief Read whole pages from a block.
     *
     * @param block Logical block < getBlockCount()
     * @param offset Byte offset within the block
     * @param[out] buffer Destination buffer for the data
     *
     * @retval BlockDeviceError::NOT_INITIALIZED initialize() has not succeeded
     * @retval BlockDeviceError::INVALID_PARAMETER Bounds/alignment violated
     * @retval BlockDeviceError::IO A page read timed out twice in a row on a die that answers the reset
     * @retval BlockDeviceError::DIE_UNRESPONSIVE A die was not ready after a reset
     * @retval BlockDeviceError::DEVICE_ID_MISMATCH A die answered a reset with another device ID
     * @retval BlockDeviceError::UNCORRECTABLE A page failed ECC correction
     * @retval BlockDeviceError::INCOMPATIBLE_LAYOUT A page carries a valid spare area layout version 
     *         of another ECC version
     */
    [[nodiscard]] etl::expected<void, BlockDeviceError> readPages(uint32_t block, size_t offset, etl::span<uint8_t> buffer);

    /**
     * @brief Program whole pages of an erased block.
     *
     * @param block Logical block < getBlockCount()
     * @param offset Byte offset within the block
     * @param data Data to program
     *
     * @retval BlockDeviceError::NOT_INITIALIZED initialize() has not succeeded
     * @retval BlockDeviceError::INVALID_PARAMETER Bounds/alignment violated
     * @retval BlockDeviceError::BAD_BLOCK Block is known as bad or a page
     *         failed to program / timed out after confirm on a die that
     *         answers the reset
     * @retval BlockDeviceError::DRIVER_ERROR The bad block lookup failed or
     *         the failed block could not be marked as bad
     * @retval BlockDeviceError::DIE_UNRESPONSIVE A die was not ready after a reset
     * @retval BlockDeviceError::DEVICE_ID_MISMATCH A die answered a reset with another device ID
     * @retval BlockDeviceError::IO The die refused the write as write protected
     */
    [[nodiscard]] etl::expected<void, BlockDeviceError> programPages(uint32_t block, size_t offset, etl::span<const uint8_t> data);

    /**
     * @brief Erase a block.
     *
     * @param block Logical block < getBlockCount()
     *
     * @retval BlockDeviceError::NOT_INITIALIZED initialize() has not succeeded
     * @retval BlockDeviceError::INVALID_PARAMETER Block out of range
     * @retval BlockDeviceError::BAD_BLOCK Block is known as bad or the erase
     *         failed / timed out after confirm on a die that answers the reset
     * @retval BlockDeviceError::DRIVER_ERROR The bad block lookup failed or
     *         the failed block could not be marked as bad
     * @retval BlockDeviceError::DIE_UNRESPONSIVE A die was not ready after a reset
     * @retval BlockDeviceError::DEVICE_ID_MISMATCH A die answered a reset with another device ID
     * @retval BlockDeviceError::IO The die refused the write as write protected
     */
    [[nodiscard]] etl::expected<void, BlockDeviceError> eraseBlock(uint32_t block);

    /**
     * @brief Whether a block of the flat address space is marked bad (factory or runtime).
     *
     * @param block Flat block index
     *
     * @return true if the block is marked bad or specific error code
     * @retval BlockDeviceError::NOT_INITIALIZED initialize() has not succeeded
     * @retval BlockDeviceError::INVALID_PARAMETER Block out of range
     * @retval BlockDeviceError::DRIVER_ERROR The lookup itself failed
     */
    [[nodiscard]] etl::expected<bool, BlockDeviceError> isBlockBad(uint32_t block) const;

    /**
     * @brief Number of blocks currently marked bad on one die (factory + runtime).
     *
     * @param dieIndex Die to query
     *
     * @return Bad block count or specific error code
     * @retval BlockDeviceError::NOT_INITIALIZED initialize() has not succeeded
     * @retval BlockDeviceError::OUT_OF_BOUNDS dieIndex exceeds configured dies
     */
    [[nodiscard]] etl::expected<uint32_t, BlockDeviceError> countBadBlocks(size_t dieIndex) const;

    /**
     * @brief Get the number of resets the die drivers made because of a fault since construction.
     *
     * @details The sum of MT29F::getFaultResetCount() over the dies. Resets
     *          made by resetDies() are not counted.
     */
    [[nodiscard]] uint32_t getFaultResetCount() const;

    /**
     * @brief Name of a BlockDeviceError, for log output.
     *
     * @param error The error code
     *
     * @return The name of the enumerator or "UNKNOWN" for a value outside the enum
     */
    [[nodiscard]] static etl::string_view toString(BlockDeviceError error);

private:
    /**
     * @brief RAII guard invoking the injected bus lock/unlock delegates.
     */
    class BusGuard {
    public:
        explicit BusGuard(const NandBlockDevice& device) : device{device} {
            device.lockBus.call_if();
        }

        ~BusGuard() {
            device.unlockBus.call_if();
        }

        BusGuard(const BusGuard&) = delete;
        BusGuard& operator=(const BusGuard&) = delete;
        BusGuard(BusGuard&&) = delete;
        BusGuard& operator=(BusGuard&&) = delete;

    private:
        const NandBlockDevice& device;
    };

    /**
     * @brief Validate block/offset/size against the geometry.
     */
    [[nodiscard]] bool isValidPageRange(uint32_t block, size_t offset, size_t size) const {
        return (block < getBlockCount())
               and (offset % PageSize == 0U)
               and (size % PageSize == 0U)
               and (offset < BlockSize)
               and (size <= BlockSize - offset);
    }

    /**
     * @brief The die that holds a block of the flat address space.
     */
    [[nodiscard]] MT29F& getDie(uint32_t block) {
        return dies[block / BlocksPerDie];
    }

    [[nodiscard]] const MT29F& getDie(uint32_t block) const {
        return dies[block / BlocksPerDie];
    }

    /**
     * @brief The block index within its die.
     */
    [[nodiscard]] static uint16_t toLocalBlock(uint32_t block) {
        return static_cast<uint16_t>(block % BlocksPerDie);
    }

    /**
     * @brief The MT29F address of one page of a page aligned range.
     *
     * @param block Flat block index 
     * @param offset Byte offset of the range within the block as a multiple of PageSize
     * @param pageIndex Index of the page within the range
     */
    [[nodiscard]] static MT29F::NANDAddress makePageAddress(uint32_t block, size_t offset, size_t pageIndex) {
        return MT29F::NANDAddress{0U, toLocalBlock(block), static_cast<uint32_t>((offset / PageSize) + pageIndex), 0U};
    }

    /**
     * @brief The PageSize bytes of a page aligned buffer that belong to one page.
     *
     * @tparam Byte uint8_t for a read buffer, const uint8_t for a program buffer
     */
    template<typename Byte>
    [[nodiscard]] static etl::span<Byte, PageSize> getPageSpan(etl::span<Byte> buffer, size_t pageIndex) {
        return etl::span<Byte, PageSize>{buffer.data() + (pageIndex * PageSize), PageSize};
    }

    /**
     * @brief Whether the error of a program or an erase means the block must be given up.
     *
     * @param error The error of the failed program or erase
     *
     * @return true for PROGRAM_FAILED, ERASE_FAILED and TIMEOUT, false for every other error
     */
    [[nodiscard]] static bool isBlockFailure(NANDErrorCode error);

    /**
     * @brief Convert an error of the MT29F driver to the block device's error.
     *
     * @details Every driver error has one meaning here, whichever call returned it.
     *
     * @param error The error of the failed driver call
     *
     * @retval BlockDeviceError::DIE_UNRESPONSIVE For DEVICE_UNRESPONSIVE
     * @retval BlockDeviceError::DEVICE_ID_MISMATCH For DEVICE_ID_MISMATCH
     * @retval BlockDeviceError::IO For TIMEOUT and WRITE_PROTECTED
     * @retval BlockDeviceError::DRIVER_ERROR For every other error
     */
    [[nodiscard]] static BlockDeviceError toBlockDeviceError(NANDErrorCode error);

    /**
     * @brief Map the error of a failed program or erase and give up the block if the block failed.
     *
     * @details A block is marked bad only when the die is healthy: after a
     *          timeout the driver has already reset the die and reports a die
     *          that did not come back with its own error. There is no second
     *          attempt, because the block may be partly written.
     *
     * @param die The die that holds the block
     * @param localBlock Block index inside the die
     * @param error The error of the failed program or erase
     *
     * @retval BlockDeviceError::BAD_BLOCK The block failed and is now marked bad
     * @retval BlockDeviceError::DRIVER_ERROR The block failed and could not be marked bad
     * @retval BlockDeviceError::DIE_UNRESPONSIVE The die failed, the block is not marked
     * @retval BlockDeviceError::DEVICE_ID_MISMATCH The die failed, the block is not marked
     * @retval BlockDeviceError::IO The die refused the write as write protected, the block is not marked
     */
    [[nodiscard]] static BlockDeviceError handleOperationFailure(MT29F& die, uint16_t localBlock, NANDErrorCode error);

    /**
     * @brief Refuse a program or an erase of a block that is marked bad.
     *
     * @param block Logical block < getBlockCount()
     *
     * @retval BlockDeviceError::BAD_BLOCK The block is marked bad
     * @retval BlockDeviceError::NOT_INITIALIZED As isBlockBad()
     * @retval BlockDeviceError::INVALID_PARAMETER As isBlockBad()
     * @retval BlockDeviceError::DRIVER_ERROR As isBlockBad()
     */
    [[nodiscard]] etl::expected<void, BlockDeviceError> ensureBlockIsGood(uint32_t block) const;

    /**
     * @brief Transfer one page into pageData and readSpare without ECC.
     *
     * @details Holds the bus lock. A transfer that timed out is tried once
     *          more (the driver has already reset the die).
     *
     * @param die The die that holds the page
     * @param address Address of the page within the die
     * @param[out] pageData The data area
     *
     * @retval BlockDeviceError::IO The transfer timed out again
     * @retval BlockDeviceError::DIE_UNRESPONSIVE A die was not ready after a reset
     * @retval BlockDeviceError::DEVICE_ID_MISMATCH A die answered a reset with another device ID
     */
    [[nodiscard]] etl::expected<void, BlockDeviceError> transferPageFromDie(MT29F& die, const MT29F::NANDAddress& address,
                                                                            etl::span<uint8_t, PageSize> pageData);

    /* ============= State ============= */

    etl::vector<MT29F, MaxDieCount> dies;               /*!< One driver per DieConfiguration */
    const bool hasMismatchedBusDelegates;               /*!< Only one of lockBus/unlockBus was bound at construction */
    bool isInitialized = false;

    const BusLockDelegate lockBus;   /*!< Acquires the shared bus lock */
    const BusLockDelegate unlockBus; /*!< Releases the shared bus lock */

    /* ============= Spare buffers ============= */

    etl::array<uint8_t, SpareUsedBytes> readSpare = {};     /*!< Buffer for the spare area during a read operation */
    etl::array<uint8_t, SpareUsedBytes> programSpare = {};  /*!< Buffer for the spare area during a program operation */
};
