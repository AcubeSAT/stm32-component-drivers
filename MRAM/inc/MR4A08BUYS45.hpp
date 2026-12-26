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
    NOT_READY = 4, ///< Device is not ready for operation
    INVALID_ARGUMENT = 5, ///< Invalid argument provided
    DATA_MISMATCH = 6, ///< Unexpected read value
    DMA_IN_PROGRESS = 7, ///< A DMA transfer is already running, or has not finished yet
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
 *
 * @note The caller must hold the SMC_BUS mutex while calling any member function.
 *       The driver itself does not protect against concurrent callers.
 */
class MRAM final : public SMC {
public:
    /**
     * Programs the SMC timing for this chip select and registers the DMA callback.
     * @note Must be constructed after SYS_Initialize(), which runs CLOCK_Initialize()
     *       (MCK is read from PMC_MCKR) and XDMAC_Initialize().
     */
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
     * @param count Number of bytes to copy. A count of 0 is a no-op.
     * @return NONE if the transfer was started (or count is 0),
     *         ADDRESS_OUT_OF_BOUNDS if the destination range is not writeable,
     *         DMA_IN_PROGRESS if a previous transfer has not finished yet.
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
     * Checks if the device is responding correctly, by reading CustomID back from
     * CustomMRAMIDAddress. If it is missing (e.g. first boot), it is written and read back once.
     * @note Performs a small, direct (non-DMA) read/write at a fixed internal address
     * @return NONE if the device is working correctly, NOT_READY otherwise.
     */
    MRAMError isMRAMAlive();

private:
    /**
     * This instance's chip select number (0-3)
     */
    const uint8_t chipSelectNumber;

    /**
     * XDMAC channel reserved for RAM -> MRAM bulk transfers. Channels 0-1 are reserved for UART.
     */
    static constexpr XDMAC_CHANNEL DmaChannel = XDMAC_CHANNEL_2;

    static constexpr uint8_t CustomIDSize = 4;

    /**
     * Signature stored at CustomMRAMIDAddress. isMRAMAlive() reads it back to check that the
     * device responds and retains data.
     */
    static constexpr etl::array<uint8_t, CustomIDSize> CustomID = {0xDE, 0xAD, 0xBE, 0xEF};
    static constexpr uint32_t MaxAllowedAddress = 0x1FFFFF;
    static constexpr uint32_t CustomMRAMIDAddress = MaxAllowedAddress - CustomIDSize;
    static constexpr uint32_t MaxWriteableAddress = CustomMRAMIDAddress - 1;

    static constexpr uint32_t HzPerMHz = 1'000'000;
    static constexpr uint32_t NanosecondsPerMicrosecond = 1'000;

    /**
     * MR4A08BUYS45 AC timings in ns, from the datasheet: Table 11 (read) and
     * Table 12 (write, W-controlled).
     */
    static constexpr uint32_t ReadCycleTimeNs = 45; ///< t_AVAV, read cycle time
    static constexpr uint32_t WriteCycleTimeNs = 45; ///< t_AVAV, write cycle time
    static constexpr uint32_t WritePulseWidthNs = 15; ///< t_WLWH, write pulse width
    static constexpr uint32_t WriteRecoveryTimeNs = 12; ///< t_WHAX, write recovery time

    /**
     * @return true if startAddress lies within the writeable range.
     * @note The minimum is checked in startCopyFromRAM(), which rejects any
     *       destination below moduleBaseAddress before computing the offset.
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
     * Reads CustomIDSize bytes from CustomMRAMIDAddress with direct (non-DMA) accesses.
     * @return true if they match CustomID.
     */
    bool checkMRAMId();

    /**
     * Computes MCK, which clocks the SMC, from the processor clock and the
     * divider currently programmed in PMC_MCKR.MDIV.
     * @note Must be called after CLOCK_Initialize().
     */
    static uint32_t getMasterClockHz();

    /**
     * Converts a duration to clock cycles, rounding up so that timings never
     * fall below the datasheet minimum. Works in MHz to stay within 32-bit arithmetic,
     * which is exact because every MCK option on this board is a whole number of MHz.
     */
    static constexpr uint32_t convertNsToCycles(uint32_t nanoseconds, uint32_t clockHz) {
        return (nanoseconds * (clockHz / HzPerMHz) + NanosecondsPerMicrosecond - 1)
               / NanosecondsPerMicrosecond;
    }

    /**
     * Programs SMC_SETUP/PULSE/CYCLE/MODE for this chip select from the
     * MR4A08BUYS45's AC timing table.
     * Uses null setup/hold on NCS so the chip stays selected for the whole cycle.
     * SMC_MODE is written last: writing it triggers the SMC's "reload configuration
     * wait state", which is how the new SETUP/PULSE/CYCLE values take effect.
     */
    void configureSmcTiming();

    /**
     * Registers the completion callback for DmaChannel. The channel itself is
     * configured by XDMAC_Initialize().
     */
    void configureDmaChannel();

    /**
     * Status of the last transfer, and whether one is running. Written by the DMA completion
     * callback, which runs in the XDMAC interrupt, and read from task context. They are
     * volatile so that the compiler re-reads them from memory on every access instead of
     * caching them in a register.
     */
    inline static volatile XDMAC_TRANSFER_EVENT lastTransferStatus = XDMAC_TRANSFER_NONE;
    inline static volatile bool transferPending = false;
};
