#pragma once

#include "SMC.hpp"
#include "xdmac/plib_xdmac.h"
#include "etl/array.h"
#include <cstdint>
#include <cstddef>

/**
 * Error codes for MRAM operations
 */
enum class MRAMError : uint8_t {
    NONE = 0, ///< Operation completed successfully
    TIMEOUT = 1, ///< Operation timed out
    ADDRESS_OUT_OF_BOUNDS = 2, ///< Attempted to access invalid address
    READY = 3, ///< Device is ready for operation
    NOT_READY = 4, ///< Device is not ready for operation
    INVALID_ARGUMENT = 5, ///< Invalid argument provided
    DATA_MISMATCH = 6, ///< Unexpected read value
    DMA_IN_PROGRESS = 7, ///< A DMA transfer is already running
    DMA_TRANSFER_ERROR = 8, ///< The DMA channel reported a bus or overflow error
};

/**
 * Hard-coded MRAM memory map, per ASAT_DDJF_OBSW Section 4.2.4 ("OBC MRAM"), Figure 9.
 * Regions are not required to be contiguous; there may be reserved space between them.
 */
namespace MRAMLayout {
    constexpr uintptr_t ParameterPoolAddress = 0x000000;
    constexpr size_t ParameterPoolSize = 32 * 1024;

    constexpr uintptr_t ServiceConfigStateAddress = 0x008000;
    constexpr size_t ServiceConfigStateSize = 32 * 1024;

    constexpr uintptr_t CriticalVariablesAddress = 0x010000;
    constexpr size_t CriticalVariablesSize = 8 * 1024;

    constexpr uintptr_t PatchUncompressedAddress = 0x012000;
    constexpr size_t PatchUncompressedSize = 1016 * 1024;

    constexpr uintptr_t PatchCompressedAddress = 0x110000;
    constexpr size_t PatchCompressedSize = 960 * 1024;
}

/**
 * Driver for MR4A08BUYS45 MRAM device (2,097,152 bytes, x8).
 *
 * Access to MRAM data is done by the caller
 * directly, via pointers/references into this device's mapped address range
 * (or, preferably, via linker-defined variables placed in MRAM) — not
 * through this class. This class owns only:
 *   - this chip select's SMC timing configuration,
 *   - this device's address bounds,
 *   - an async bulk copy (RAM -> MRAM) via DMA
 *
 * Errors are reported directly via MRAMError return values
 */
class MRAM final : public SMC {
public:
    explicit MRAM(ChipSelect chipSelect)
        : SMC(chipSelect), chipSelectNumber(static_cast<uint8_t>(chipSelect)) {
        configureSmcTiming();
        configureDmaChannel();
    }

    /**
     * Starts an asynchronous copy from a RAM buffer into MRAM. Returns
     * immediately; does not block the CPU while the transfer runs.
     * @warning The transfer runs in the background. Do not modify or free
     *          the source buffer, and do not read or write the destination
     *          range, until checkDMACompletion() returns NONE.
     * @param dest  Destination address, must fall within this device's
     *              mapped, writeable range.
     * @param src   Source buffer in RAM.
     * @param count Number of bytes to copy.
     * @return NONE if the transfer was started, an error otherwise.
     */
    MRAMError startCopyFromRAM(void *dest, const void *src, size_t count);

    /**
     * Non-blocking poll for the status of the last transfer started with
     * startCopyFromRAM().
     * @return DMA_IN_PROGRESS while running, NONE on success,
     *         DMA_TRANSFER_ERROR if the channel reported a bus/overflow
     *         error.
     */
    MRAMError checkDMACompletion();

    /**
     * Checks if the device is responding correctly.
     * @note Performs a small, direct (non-DMA) read/write at a fixed internal address
     * @return READY if device is working correctly, error code otherwise.
     */
    MRAMError isMRAMAlive();

private:
    /**
     * This instance's chip select number (0-3)
     */
    const uint8_t chipSelectNumber;

    /**
     * XDMAC channel reserved for RAM -> MRAM bulk transfers. Channel 2 is
     * configured for memory-to-memory transfers in plib_xdmac.c's
     * XDMAC_Initialize(); channels 0-1 remain reserved for UART.
     */
    static constexpr XDMAC_CHANNEL DmaChannel = XDMAC_CHANNEL_2;

    static constexpr uint8_t CustomIDSize = 4;
    static constexpr etl::array<uint8_t, CustomIDSize> CustomID = {0xDE, 0xAD, 0xBE, 0xEF};
    static constexpr uint32_t MaxAllowedAddress = 0x1FFFFF;
    static constexpr uint32_t CustomMRAMIDAddress = MaxAllowedAddress - CustomIDSize;
    static constexpr uint32_t MaxWriteableAddress = CustomMRAMIDAddress - 1;

    /**
     * @return true if startAddress lies within the writeable range.
     */
    static constexpr bool isStartAddressValid(uint32_t startAddress) {
        return startAddress <= MaxWriteableAddress;
    }

    /**
     * @return true if size does not exceed the writeable range.
     */
    static constexpr bool isSizeValid(size_t size) {
        return size <= MaxWriteableAddress;
    }

    /**
     * @return true if the last byte of the range lies within the writeable range.
     * @note Only meaningful once isStartAddressValid() and isSizeValid() hold,
     *       which guarantee the addition cannot overflow.
     */
    static constexpr bool isEndAddressValid(uint32_t startAddress, size_t size) {
        return (startAddress + size - 1) <= MaxWriteableAddress;
    }

    /**
     * @return true if the last byte of the range maps inside this chip select's EBI window.
     */
    bool isWithinChipSelectWindow(uint32_t startAddress, size_t size) const {
        return (moduleBaseAddress | (startAddress + size - 1)) <= moduleEndAddress;
    }

    /**
     * Validates that [startAddress, startAddress+size) lies within this
     * device's writeable range. Runs before every DMA transfer is started.
     */
    bool isAddressRangeValid(uint32_t startAddress, size_t size) const;

    /**
     * Programs SMC_SETUP/PULSE/CYCLE/MODE for this chip select from the
     * MR4A08BUYS45's AC timing table
     */
    void configureSmcTiming();

    /**
     * Configures XDMAC channel 2 for memory-to-memory transfers, and
     * registers this instance's completion callback.
     */
    void configureDmaChannel();

    /**
     * Set by the DMA completion callback; read by checkDMACompletion().
     */
    inline static volatile XDMAC_TRANSFER_EVENT lastTransferStatus = XDMAC_TRANSFER_NONE;
    inline static volatile bool transferPending = false;
};
