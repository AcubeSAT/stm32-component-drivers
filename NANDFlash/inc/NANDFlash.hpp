#pragma once

#include "SMC.hpp"
#include "definitions.h"
#include <etl/expected.h>
#include <etl/span.h>
#include <etl/array.h>
#include <etl/bitset.h>
#include <etl/delegate.h>

/**
 * @brief Error codes for NAND flash operations.
 */
enum class NANDErrorCode : uint8_t {
    TIMEOUT = 1U,           /*!< Operation not finished within the time limit, the device answered the reset that
                                 followed. After a program or erase the page or block state is unknown */
    ADDRESS_OUT_OF_BOUNDS,  /*!< LUN, block, page, or column address exceeds device limits */
    PROGRAM_FAILED,         /*!< Program operation failed (FAIL bit set in status) */
    ERASE_FAILED,           /*!< Erase operation failed (FAIL bit set in status) */
    WRITE_PROTECTED,        /*!< Device is write-protected (WP# asserted or status WP bit clear) */
    INVALID_PARAMETER,      /*!< Invalid parameter (size exceeds page, invalid block marker value) */
    NOT_INITIALIZED,        /*!< Driver not initialized */
    COPYBACK_FAILED,        /*!< Copyback operation failed (FAIL bit set in status) */
    MULTIPLANE_FAILED,      /*!< Multi-plane operation failed (FAIL bit set in status) */
    PLANE_MISMATCH,         /*!< Blocks not in different planes (multi-plane erase requires one even + one odd block) */
    ALREADY_INITIALIZED,    /*!< Driver already initialized (initialize() called twice) */
    BLOCK_MARKER_READ_FAILED, /*!< Factory scan could not read a block's marker after all the retries */
    DEVICE_UNRESPONSIVE,    /*!< Device not ready after a RESET command */
    DEVICE_ID_MISMATCH,     /*!< Device ready after a RESET command but READ ID returned another device ID */
};

/**
 * @brief Type alias for yield delegate.
 *
 * @details Callable that yields to OS scheduler for given milliseconds.
 *          Used for long operations where other tasks should run and not starvate.
 *          If not provided, the driver will use a busy wait loop.
 *
 * @note For FreeRTOS bind to wrapper calling vTaskDelay(pdMS_TO_TICKS(ms)).
 */
using YieldDelegate = etl::delegate<void(uint32_t)>;

/**
 * @brief Driver for MT29F64G08AFAAAWP NAND Flash.
 *
 * @note Thread Safety:
 *       - Driver requires external synchronization.
 *       - Caller must hold external mutex during all operations.
 *
 *       Bad Block Management:
 *       - Driver maintains bad block table (factory + runtime discovered).
 *       - Query via isBlockBad() before operations.
 *       - Driver does NOT enforce checks on read/program/erase (caller responsibility).
 *       - Caller must mark the runtime bad blocks via markBadBlock().
 *
 * @ingroup drivers
 * @see http://ww1.microchip.com/downloads/en/DeviceDoc/NAND-Flash-Interface-with-EBI-on-Cortex-M-Based-MCUs-DS90003184A.pdf
 * @see https://gr.mouser.com/datasheet/2/671/micron_technology_micts05995-1-1759202.pdf
 * @see https://onfi.org/files/onfi_2_0_gold.pdf
 */
class MT29F : public SMC {
public:
    /* ============== MT29F64G08AFAAAWP device constants =============== */
    static constexpr uint32_t DataBytesPerPage = 8192U;
    static constexpr uint16_t SpareBytesPerPage = 448U;
    static constexpr uint32_t TotalBytesPerPage = DataBytesPerPage + SpareBytesPerPage;
    static constexpr uint8_t PagesPerBlock = 128U;
    static constexpr uint16_t BlocksPerLun = 4096U;
    static constexpr uint8_t LunsPerCe = 1U;

    /**
     * @brief NAND address structure.
     */
    struct NANDAddress {
        uint32_t lun;
        uint32_t block;
        uint32_t page;
        uint32_t column;

        constexpr explicit NANDAddress(uint32_t lun = 0U, uint32_t block = 0U, uint32_t page = 0U, uint32_t column = 0U)
            : lun{lun}
            , block{block}
            , page{page}
            , column{column} {}
    };

    /**
     * @brief Constructor for MT29F NAND flash driver.
     *
     * @param chipSelect SMC chip select for NAND flash
     * @param readyBusyPin GPIO pin for R/B# signal monitoring
     * @param writeProtectPin GPIO pin for write protect control
     * @param yieldMs Delegate for yielding to OS during long operations
     */
    MT29F(ChipSelect chipSelect, PIO_PIN readyBusyPin, PIO_PIN writeProtectPin, YieldDelegate yieldMs)
        : SMC{chipSelect}
        , nandChipSelect{chipSelect}
        , nandReadyBusyPin{readyBusyPin}
        , nandWriteProtectPin{writeProtectPin}
        , yieldMilliseconds{yieldMs} {}

    MT29F(const MT29F&) = delete;
    MT29F& operator=(const MT29F&) = delete;
    MT29F(MT29F&&) = delete;
    MT29F& operator=(MT29F&&) = delete;

    ~MT29F() = default;


    /* ========= Driver Initialization and Basic Info ========= */

    /**
     * @brief Initialize the NAND flash driver and validate the device.
     *
     * @pre Driver must not already be initialized
     * @pre SYS_Initialize() has run
     * @post If successful, driver is reset
     * @post Bad block table is populated with factory-marked bad blocks
     * @post Write protection is enabled if a WP# pin has been provided (WP# asserted)
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::ALREADY_INITIALIZED Driver already initialized
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after a reset
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered a reset with another device ID
     * @retval NANDErrorCode::TIMEOUT Parameter page read not finished in time
     * @retval NANDErrorCode::BLOCK_MARKER_READ_FAILED The factory bad block
     *         scan could not read a marker
     *
     * @note The parameter page validation is non fatal. If all three ONFI parameter page
     *       copies fail validation (e.g. due to bit flips), the driver continues with the
     *       hardcoded geometry values for the MT29F64G08AFAAAWP and assumes the device is
     *       ONFI compliant.
     * 
     * @note Thread Safety: Caller must hold external mutex. Device state is modified.
     *
     * @see MT29F datasheet section "Device Initialization"
     * @see ONFI 2.0 specification for parameter page format
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> initialize();

    /**
     * @brief Reset the NAND flash device.
     *
     * @details Issues the FFh RESET command per ONFI specification. This command:
     *          - Returns the device to its power-on default state
     *          - Aborts any operation currently in progress
     *          - Resets the internal state machine and clears data registers
     *          - Sets the device to asynchronous timing mode 0
     *
     *          Per ONFI specification, RESET must be issued to all chip enables as the
     *          first command after power-on before any other operations.
     *
     *          When the device is ready again its ID is read, so a reset succeeds only on
     *          a device that answers as the MT29F64G08AFAAAWP.
     *
     * @pre Device must be powered on
     * @post Device is in known initial state (async timing mode 0)
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready within timeout period
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device ready but READ ID returned another device ID
     *
     * @note Thread Safety: Caller must hold external mutex. Device state is modified.
     * 
     * @note initialize() already calls reset() internally, so manual reset is not needed during
     *       normal startup. Use reset() during runtime if the device is suspected to be in a
     *       corrupted or unknown state (e.g., after power glitch or unexpected behavior).
     *
     * @see ONFI 2.0 specification section "Reset Definition"
     * @see MT29F datasheet "RESET (FFh)" command description
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> reset();

    /**
     * @brief Get the number of resets the driver made because of a fault.
     *
     * @details Counted are the reset of a device found busy before a command and the reset
     *          after an operation that did not finish in time. Calls of reset() and
     *          initialize() are not counted.
     *
     * @return Number of fault resets since construction
     */
    [[nodiscard]] uint32_t getFaultResetCount() const {
        return faultResetCount;
    }


    /* ================== Data Operations ================== */

    /**
     * @brief Read data from NAND flash page.
     *
     * @param address NAND address to read from
     * @param[out] data Buffer to store read data. Can be any size from 0 to
     *                  (TotalBytesPerPage - address.column). The span size determines
     *                  how many bytes are read starting from the specified column offset.
     *
     * @pre Driver must be initialized (call initialize() first)
     * @post On success, data buffer contains page contents starting at specified column
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::INVALID_PARAMETER data.size() exceeds (TotalBytesPerPage - address.column)
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Address validation failed
     * @retval NANDErrorCode::TIMEOUT Device did not finish the read in time
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     *
     * @note Thread Safety: Caller must hold external mutex for duration of read operation.
     *
     * @see MT29F datasheet section "READ PAGE (00h-30h)" for command sequence
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> readPage(const NANDAddress& address, etl::span<uint8_t> data);

    /**
     * @brief Program (write) data to NAND flash page.
     *
     * @param address NAND address to write to
     * @param data Data to write. Can be any size from 0 to (TotalBytesPerPage - address.column).
     *             Only the bytes in the span are sent to the device.
     *
     * @pre Driver must be initialized
     * @pre Target page must be in erased state (all 0xFF)
     * @post On success, data is programmed to specified page location
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::INVALID_PARAMETER data.size() exceeds (TotalBytesPerPage - address.column),
     *                                          or invalid block marker value at column 8192
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Address validation failed
     * @retval NANDErrorCode::TIMEOUT Device did not finish the program in time (page state unknown)
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     * @retval NANDErrorCode::PROGRAM_FAILED Status register indicates program failure
     *
     * @warning The block marker is located at column address 8192 (BlockMarkerOffset).
     *          If the caller's data includes this address, the byte at that position
     *          MUST be 0xFF.
     *
     * @warning Partial page programming: Only the bytes in the provided span are written
     *          to the NAND's internal page buffer. Bytes outside the span range (before
     *          address.column and after address.column + data.size()) are not modified
     *          in the buffer and may contain undefined data from previous operations.
     *          The MT29F has a nop (number of partial programs) of 4 before an erase is needed again.
     *          It is the caller's responsibility to keep track of that if partial writes are needed.
     *          Writing more that 4 times between erases is undefined behaviour.
     *
     * @note Thread Safety: Caller must hold external mutex. Modifies device array state.
     *
     * @see MT29F datasheet section "PROGRAM PAGE (80h-10h)" for command sequence
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> programPage(const NANDAddress& address, etl::span<const uint8_t> data);

    /**
     * @brief Read the full data area and the spare area in one operation and 
     *        separate the data into two discrete buffers.
     *
     * @param address NAND address of the page. Column MUST be 0.
     * @param[out] data Buffer for the data area. Size MUST be exactly DataBytesPerPage.
     * @param[out] spare Buffer for the spare area starting at column DataBytesPerPage.
     *                   Size must be 1 to SpareBytesPerPage.
     *
     * @pre Driver must be initialized
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::INVALID_PARAMETER Column not 0, data size not DataBytesPerPage,
     *                                          or spare size 0 or above SpareBytesPerPage
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Address validation failed
     * @retval NANDErrorCode::TIMEOUT Device did not finish the read in time
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     *
     * @note Thread Safety: Caller must hold external mutex for duration of read operation.
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> readPageWithSpare(const NANDAddress& address,
                                                                       etl::span<uint8_t> data,
                                                                       etl::span<uint8_t> spare);

    /**
     * @brief Program the full data area and the spare area in one operation by using two discrete buffers.
     *
     * @param address NAND address of the page. Column MUST be 0.
     * @param data Data area contents. Size MUST be exactly DataBytesPerPage.
     * @param spare Spare area contents starting at column DataBytesPerPage.
     *              Size must be 1 to SpareBytesPerPage. spare[0] lands on the bad-block
     *              marker (BlockMarkerOffset) and MUST be 0xFF.
     *
     * @pre Driver must be initialized
     * @pre Target page must be in erased state (all 0xFF)
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::INVALID_PARAMETER Column not 0, data size not DataBytesPerPage,
     *                                          spare size 0 or above SpareBytesPerPage,
     *                                          or spare[0] not 0xFF
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Address validation failed
     * @retval NANDErrorCode::TIMEOUT Device did not finish the program in time (page state unknown)
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     * @retval NANDErrorCode::PROGRAM_FAILED Status register indicates program failure
     *
     * @note Thread Safety: Caller must hold external mutex. Modifies device array state.
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> programPageWithSpare(const NANDAddress& address,
                                                                          etl::span<const uint8_t> data,
                                                                          etl::span<const uint8_t> spare);

    /**
     * @brief Erase a block.
     *
     * @param block Block number to erase
     * @param lun LUN number (typically 0)
     *
     * @pre Driver must be initialized
     * @post On success, all pages in block are set to 0xFF
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Block or LUN out of bounds
     * @retval NANDErrorCode::TIMEOUT Device did not finish the erase in time (block state unknown)
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     * @retval NANDErrorCode::ERASE_FAILED Status register indicates erase failure (block marked as bad)
     *
     * @note Thread Safety: Caller must hold external mutex. Modifies device array state.
     *
     * @see MT29F datasheet section "ERASE BLOCK (60h-D0h)" for command sequence
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> eraseBlock(uint16_t block, uint8_t lun = 0U);


    /* ==================== Bad Block Management ==================== */

    /**
     * @brief Check if a block is marked as bad.
     *
     * @param block Block number to check
     * @param lun LUN number (typically 0)
     *
     * @pre Driver should be initialized for accurate results
     *
     * @return true if block is bad, false if good or specific error code
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Block or LUN exceeds device geometry
     *
     * @note Thread Safety: Read-only access to bad block bitset so it's safe for concurrent reads.
     */
    [[nodiscard]] etl::expected<bool, NANDErrorCode> isBlockBad(uint16_t block, uint8_t lun = 0U) const;

    /**
     * @brief Mark a block as bad in the runtime bitset.
     *
     * @param block Block number to mark as bad
     * @param lun LUN number (typically 0)
     *
     * @pre Driver must be initialized
     * @post Block bit is set in bad block bitset
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Block or LUN exceeds device geometry
     *
     * @warning The driver does not auto-mark blocks. The caller is responsible for
     *          bad block policy decisions.
     *          Call this when program/erase operations fail.
     * 
     * @note Thread Safety: Caller must hold external mutex. Modifies bad block bitset.
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> markBadBlock(uint16_t block, uint8_t lun = 0U);


    /* ==================== Plane Helpers ==================== */

    /**
     * @brief Plane identifier (MT29F has 2 planes per LUN).
     *
     * @note Plane is determined by block number:
     *       - Even blocks (0, 2, 4, ...) are in Plane 0
     *       - Odd blocks (1, 3, 5, ...) are in Plane 1
     */
    enum class Plane : uint8_t {
        PLANE_0 = 0U,  /*!< Even blocks */
        PLANE_1 = 1U,  /*!< Odd blocks */
    };

    /**
     * @brief Get plane for a given block number.
     *
     * @param block Block number
     * 
     * @return Plane identifier
     */
    [[nodiscard]] static Plane getPlane(uint16_t block) {
        return (block & 1U) ? Plane::PLANE_1 : Plane::PLANE_0;
    }


    /* ==================== Multi-Plane Operations ==================== */

    /**
     * @brief Erase two blocks simultaneously from different planes.
     *
     * @param block0 First block (must be in different plane than block1)
     * @param block1 Second block (must be in different plane than block0)
     * @param lun LUN number (typically 0)
     *
     * @pre Driver must be initialized
     * @pre Blocks must be in different planes (one even, one odd)
     * @post Both blocks are erased (all pages set to 0xFF)
     *
     * @return Success or error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::PLANE_MISMATCH Both blocks in same plane
     * @retval NANDErrorCode::MULTIPLANE_FAILED Erase operation failed
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Block or LUN out of range
     * @retval NANDErrorCode::TIMEOUT Device did not finish the erase in time (block state unknown)
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     *
     * @note Thread Safety: Caller must hold external mutex. Modifies device array state.
     *
     * @see MT29F datasheet section "ERASE BLOCK MULTI-PLANE (60h-D1h + 60h-D0h)"
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> eraseBlockMultiPlane(uint16_t block0, uint16_t block1, uint8_t lun = 0U);


    /* ==================== Copyback Operations ==================== */

    /**
     * @brief Copy page within same plane using hardware copyback (zero RAM).
     *
     * @param sourceAddress Source page address
     * @param destinationAddress Destination page address (must be in same plane as source)
     *
     * @pre Driver must be initialized
     * @pre Source and destination blocks must be in the same plane
     * @pre Destination block must be erased
     * @post Page is copied from source to destination
     *
     * @return Success or error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::PLANE_MISMATCH Source and destination in different planes
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Address out of bounds
     * @retval NANDErrorCode::COPYBACK_FAILED Programming failed
     * @retval NANDErrorCode::TIMEOUT The source read or the program did not finish in time
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     *
     * @note Thread Safety: Caller must hold external mutex. Modifies device array state.
     *
     * @see MT29F datasheet sections "COPYBACK READ (00h-35h)" and "COPYBACK PROGRAM (85h-10h)"
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> copyback(const NANDAddress& sourceAddress, const NANDAddress& destinationAddress);

    /**
     * @brief Copy page via host buffer (works across planes).
     *
     * @details Performs standard read + program using caller-provided buffer.
     *
     * @param sourceAddress Source page address
     * @param destinationAddress Destination page address (any plane)
     * @param buffer Working buffer for page data (must be at least DataBytesPerPage bytes)
     *
     * @pre Driver must be initialized
     * @pre Destination block must be erased
     * @post Page is copied from source to destination
     *
     * @return Success or error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Address out of bounds
     * @retval NANDErrorCode::INVALID_PARAMETER Buffer too small
     * @retval NANDErrorCode::PROGRAM_FAILED Programming failed
     * @retval NANDErrorCode::TIMEOUT The source read or the program did not finish in time
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     *
     * @note Thread Safety: Caller must hold external mutex. Modifies device array state.
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> copybackViaHost(const NANDAddress& sourceAddress,
                                                                     const NANDAddress& destinationAddress,
                                                                     etl::span<uint8_t> buffer);


private:
    /* ============= ONFI Protocol Definitions ============= */

    /**
     * @brief NAND command codes per ONFI specification.
     *
     * @see MT29F datasheet "Command Definitions" section
     */
    enum class Commands : uint8_t {
        /* Device Control */
        RESET = 0xFFU,                      /*!< FFh: Reset device to power-on state (async timing mode 0) */

        /* Identification */
        READID = 0x90U,                     /*!< 90h: Read manufacturer/device ID (followed by address 00h or 20h) */
        READ_PARAM_PAGE = 0xECU,            /*!< ECh: Read ONFI parameter page (followed by address 00h) */
        READ_UNIQ_ID = 0xEDU,               /*!< EDh: Read unique device identifier */

        /* Status */
        READ_STATUS = 0x70U,                /*!< 70h: Read status register (immediate, no address cycles) */

        /* Erase Operations */
        ERASE_BLOCK = 0x60U,                /*!< 60h: Start erase sequence (followed by 3 row address cycles) */
        ERASE_BLOCK_CONFIRM = 0xD0U,        /*!< D0h: Confirm and execute block erase (60h-addr-D0h sequence) */

        /* Read Operations */
        READ_MODE = 0x00U,                  /*!< 00h: Start read sequence (followed by 5 address cycles) */
        READ_CONFIRM = 0x30U,               /*!< 30h: Confirm read and start array-to-register transfer (00h-addr-30h) */

        /* Program Operations */
        PAGE_PROGRAM = 0x80U,               /*!< 80h: Start program sequence (followed by 5 address cycles + data) */
        PAGE_PROGRAM_CONFIRM = 0x10U,       /*!< 10h: Confirm and execute page program (80h-addr-data-10h) */

        /* Copyback Operations (internal data move, no host transfer) */
        COPYBACK_READ_CONFIRM = 0x35U,      /*!< 35h: Load page to internal register (00h-addr-35h, same-plane only) */
        COPYBACK_PROGRAM = 0x85U,           /*!< 85h: Program from internal register (85h-addr-10h, same-plane only) */

        /* Multi-Plane Operations */
        ERASE_MULTIPLANE_CONFIRM = 0xD1U,   /*!< D1h: Queue block for multi-plane erase (60h-addr-D1h, then 60h-addr-D0h) */
    };

    /**
     * @brief Address parameters for Read ID command.
     */
    enum class ReadIDAddress : uint8_t {
        MANUFACTURER_ID = 0x00U,
        ONFI_SIGNATURE = 0x20U,
    };

    static constexpr uint8_t StatusFail = 0x01U;           /*!< Program/Erase operation failed */

    static constexpr uint8_t StatusArrayReady = 0x20U;    /*!< Array ready */

    static constexpr uint8_t StatusReady = 0x40U;         /*!< Device ready */

    static constexpr uint8_t StatusWriteProtect = 0x80U;  /*!< Write protected (1 = not protected, 0 = protected) */


    /* ============= Device Specifications ============= */

    static constexpr etl::array<uint8_t, 5> ExpectedDeviceId = { 0x2CU, 0x68U, 0x00U, 0x27U, 0xA9U }; /*!< Expected device ID for MT29F64G08AFAAAWP */

    static constexpr uint32_t GpioSettleTimeNs = 100U; /*!< WP# GPIO settling time */


    /* ============= ONFI Timing Parameters (Timing Mode 0) ============= */
    /** @see MT29F datasheet AC Timing Tables for Mode 0 parameters */

    static constexpr uint32_t TwhrNs = 120U;   /*!< tWHR: WE# HIGH to RE# LOW (command to read) */

    static constexpr uint32_t TadlNs = 200U;   /*!< tADL: ALE LOW to data input valid */

    static constexpr uint32_t TrhwNs = 200U;   /*!< tRHW: RE# HIGH to WE# LOW (read to write turnaround) */

    static constexpr uint32_t TrrNs = 40U;     /*!< tRR: R/B# rising edge to RE# falling edge */

    static constexpr uint32_t TwbNs = 200U;    /*!< tWB: WE# HIGH to R/B# falling edge */


    /* ============= Operation Timeout Values ============= */
    /** @note Values are ~5x datasheet maximums for safety margin */

    static constexpr uint32_t TimeoutReadUs = 200U;      /*!< tR timeout (datasheet max: 35us) */

    static constexpr uint32_t TimeoutProgramUs = 3000U;  /*!< tPROG timeout (datasheet max: 560us) */

    static constexpr uint32_t TimeoutEraseUs = 35000U;   /*!< tBERS timeout (datasheet max: 7ms) */

    static constexpr uint32_t TimeoutResetUs = 5000U;    /*!< tRST timeout (datasheet max: 1ms) */

    /**
     * @brief Type alias for 5-cycle NAND addressing.
     *
     * @note Represents the 5 address cycles required for NAND operations:
     *       [COLUMN_ADDRESS_1, COLUMN_ADDRESS_2, ROW_ADDRESS_1, ROW_ADDRESS_2, ROW_ADDRESS_3]
     *       Read and program operations use all the cycles.
     *       Erase operations use only the ROWs.
     */
    using AddressCycles = etl::array<uint8_t, 5>;

    /**
     * @brief Address cycle indices for 5-cycle NAND addressing.
     */
    enum class AddressCycle : uint8_t {
        COLUMN_ADDRESS_1,    /*!< Column address byte 1: Column[7:0] */
        COLUMN_ADDRESS_2,    /*!< Column address byte 2: Column[15:8] */
        ROW_ADDRESS_1,       /*!< Row address byte 1: Page[6:0] | Block[0] */
        ROW_ADDRESS_2,       /*!< Row address byte 2: Block[8:1] */
        ROW_ADDRESS_3,       /*!< Row address byte 3: LUN[0] | Block[11:9] */
    };


    
    /* ============= Bad Block Management Constants ============= */
    
    static constexpr uint16_t BlockMarkerOffset = 8192U;        /*!< Column address of bad block marker in spare area */
    
    static constexpr uint8_t GoodBlockMarker = 0xFFU;           /*!< Erased state indicates good block */
    
    static constexpr uint8_t BadBlockMarker = 0x00U;            /*!< Factory marks bad blocks with 0x00 */
    
    static constexpr uint16_t BlockScanYieldInterval = 64U;     /*!< Yield to scheduler every N blocks during factory bad block scan */
    
    static constexpr uint8_t BlockMarkerReadRetries = 3U;       /*!< Number of retries when reading block marker fails */
    
    etl::array<etl::bitset<BlocksPerLun>, LunsPerCe> badBlockBitset;  /*!< Bitset tracking bad blocks per LUN (1 = bad, 0 = good) */
    
    /* ================= Bad Block Management =================== */

    /**
     * @brief Read factory bad block marker byte from first spare byte of block's first page.
     *
     * @param block Block number to check
     * @param lun LUN number (default 0)
     *
     * @return Block marker byte (0xFF = good, 0x00 = bad) or specific error code
     * @retval NANDErrorCode::TIMEOUT Device did not finish the read in time
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     */
    [[nodiscard]] etl::expected<uint8_t, NANDErrorCode> readBlockMarker(uint16_t block, uint8_t lun = 0U);

    /**
     * @brief Scan all blocks in a LUN for factory bad block markers.
     *
     * @details Based on the datasheet the bad block marker is guaranteed to be stored
     *          in the first page of each block in byte 0 of the spare area.
     *          Retries failed reads up to BlockMarkerReadRetries times. A device failure
     *          ends the scan at once.
     *          A block whose marker still cannot be READ after all the retries is
     *          NOT marked bad. Is is considered a bus/driver fault and the block state unknown,
     *          so the scan aborts with BLOCK_MARKER_READ_FAILED and the caller
     *          retries initialization.
     *          Yields to other tasks periodically during the scan (every BlockScanYieldInterval blocks)
     *          if a delegate has been provided during initialization.
     *          This is done to prevent task starvation.
     *
     * @param lun LUN number to scan (default 0)
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS LUN out of bounds
     * @retval NANDErrorCode::BLOCK_MARKER_READ_FAILED A marker could not be
     *         read after all the retries
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     *
     * @see MT29F datasheet section "Error Management"
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> scanFactoryBadBlocks(uint8_t lun = 0U);


    /* ============= Write Protection ============= */

    /**
     * @brief RAII guard for write enabled state.
     */
    class WriteEnableGuard {
    public:
        explicit WriteEnableGuard(MT29F& n) : nand{n} {
            nand.enableWrites();
        }

        ~WriteEnableGuard() {
            nand.disableWrites();
        }

        WriteEnableGuard(const WriteEnableGuard&) = delete;
        WriteEnableGuard& operator=(const WriteEnableGuard&) = delete;
        WriteEnableGuard(WriteEnableGuard&&) = delete;
        WriteEnableGuard& operator=(WriteEnableGuard&&) = delete;

    private:
        MT29F& nand;
    };

    /**
     * @brief Deassert WP# pin (set HIGH) to allow program and erase operations.
     */
    void enableWrites();

    /**
     * @brief Assert WP# pin (set LOW) to hardware-protect array from program and erase.
     */
    void disableWrites();


    /* ============= Hardware Interface ============= */

    static constexpr uint32_t SmcAleTriggerOffset = 0x200000U;  /*!< Offset of ALE (Address Latch Enable) */
    
    static constexpr uint32_t SmcCleTriggerOffset = 0x400000U;  /*!< Offset of CLE (Command Latch Enable) */

    const uint32_t TriggerNANDAleAddress = moduleBaseAddress | SmcAleTriggerOffset; /*!< SMC address for triggering ALE */
    
    const uint32_t TriggerNANDCleAddress = moduleBaseAddress | SmcCleTriggerOffset; /*!< SMC address for triggering CLE */

    /**
     * @brief Pin state for active-low signals (R/B#, WP#).
     */
    enum class ActiveLowPin : bool {
        ASSERTED = false,    /*!< Active-low signal driven LOW (active state) */
        DEASSERTED = true,   /*!< Active-low signal driven HIGH (inactive state) */
    };

    const ChipSelect nandChipSelect; /*!< SMC chip select of this die */

    const PIO_PIN nandReadyBusyPin; /*!< GPIO pin for monitoring R/B# (Ready/Busy) signal */

    const PIO_PIN nandWriteProtectPin; /*!< GPIO pin for controlling WP# (Write Protect) signal */

    /**
     * @brief Send data byte to NAND flash.
     *
     * @param data Data byte to send
     */
    void sendData(uint8_t data) {
        smcWriteByte(moduleBaseAddress, data);
    }

    /**
     * @brief Send address byte to NAND flash (triggers ALE).
     *
     * @param address Address byte to send
     */
    void sendAddress(uint8_t address) {
        smcWriteByte(TriggerNANDAleAddress, address);
    }

    /**
     * @brief Send command to NAND flash (triggers CLE).
     *
     * @param command NAND command to send
     */
    void sendCommand(Commands command) {
        smcWriteByte(TriggerNANDCleAddress, static_cast<uint8_t>(command));
    }

    /**
     * @brief Read data byte from NAND flash.
     *
     * @return Data byte read from device
     */
    uint8_t readData() {
        return smcReadByte(moduleBaseAddress);
    }


    /* ============= State Management ============= */

    bool isInitialized = false; /*!< Driver initialization status */
    uint32_t faultResetCount = 0U; /*!< Resets made because of a fault */


    /* ============= Command Sequences ============= */

    /**
     * @brief Execute 00h-30h READ PAGE command sequence and wait for array transfer completion.
     *
     * @param address NAND address to read from
     *
     * @return Success (empty expected) or error code
     * @retval NANDErrorCode::TIMEOUT Device did not finish the read in time
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> executeReadCommandSequence(const NANDAddress& address);

    
    /* ============= internal Helpers for Copyback Operations ============= */
    
    /**
     * @brief Load page into internal data register (no host transfer).
     *
     * @param sourceAddress Page address to read into internal register
     *
     * @pre Driver must be initialized
     * @post Page data is in internal data register
     *
     * @return Success or error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Address out of bounds
     * @retval NANDErrorCode::TIMEOUT Device did not finish the read in time
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     *
     * @warning After this call, you must call copybackProgram() to complete
     *          the operation. Do not issue other commands in between.
     *
     * @note Thread Safety: Caller must hold external mutex. Modifies device array state.
     *
     * @see MT29F datasheet section "COPYBACK READ (00h-35h)"
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> copybackRead(const NANDAddress& sourceAddress);

    /**
     * @brief Program page from internal data register to destination.
     *
     * @details Uses COPYBACK PROGRAM (85h-10h) command.
     *          Programs the data previously loaded by copybackRead().
     *
     * @param destinationAddress Destination page address
     *
     * @pre copybackRead() must have been called first
     * @pre Destination MUST be in the same plane as source
     * @post Page is programmed at destination
     *
     * @return Success or error code
     * @retval NANDErrorCode::NOT_INITIALIZED Driver not initialized
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS Address out of bounds
     * @retval NANDErrorCode::COPYBACK_FAILED Programming failed
     * @retval NANDErrorCode::TIMEOUT Device did not finish the program in time (page state unknown)
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     *
     * @warning Same-plane constraint: source and destination blocks must
     *          both be even (plane 0) or both be odd (plane 1).
     *
     * @note Thread Safety: Caller must hold external mutex. Modifies device array state.
     *
     * @see MT29F datasheet section "COPYBACK PROGRAM (85h-10h)"
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> copybackProgram(const NANDAddress& destinationAddress);


    /* ============= Device Identification and Validation ============= */

    /**
     * @brief Read device manufacturer and device ID.
     *
     * @param[out] id Buffer to store 5-byte device ID
     */
    void readDeviceID(etl::span<uint8_t, 5> id);

    /**
     * @brief Read ONFI signature to verify ONFI compliance.
     *
     * @param[out] signature Buffer to store 4-byte ONFI signature
     */
    void readONFISignature(etl::span<uint8_t, 4> signature);

    /**
     * @brief Validate ONFI parameter page integrity using CRC-16.
     *
     * @details Implements ONFI CRC-16 algorithm with polynomial 0x8005.
     *          Initial value is 0x4F4E.
     *          Validates first 254 bytes against stored CRC in bytes 254-255.
     *
     * @param parameterPage 256-byte parameter page data
     *
     * @retval true if CRC matches
     * @retval false if invalid
     *
     * @see ONFI 2.0 specification section for CRC algorithm details
     */
    static bool validateParameterPageCRC(etl::span<const uint8_t, 256> parameterPage);

    /**
     * @brief Validate device parameters match expected geometry.
     * 
     * @details 1) ONFI requires redundant copies of the parameter page. 
     *             This device has 3 copies. We try each copy until we find a valid one.
     *          2) The values of the parameter page are stored in little-endian
     *          3) If the validation fails the function doesn't fail but
     *             instead it produces a LOG message. This happens in order
     *             to not brick the device in case of a bit flip during the mission.
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::TIMEOUT Device did not finish the read in time
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset that follows a fault
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset that follows a fault with another device ID
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> validateDeviceParameters();


    /* ============= Address and Status Utilities ============= */

    /**
     * @brief Build 5-cycle address sequence for NAND Device.
     *
     * @note Converts NAND address structure to hardware address cycles:
     *       - Cycle 1 (COLUMN_ADDRESS_1): Column[7:0]
     *       - Cycle 2 (COLUMN_ADDRESS_2): Column[15:8] (only bits [5:0] used)
     *       - Cycle 3 (ROW_ADDRESS_1): Page[6:0] | Block[0]
     *       - Cycle 4 (ROW_ADDRESS_2): Block[8:1]
     *       - Cycle 5 (ROW_ADDRESS_3): LUN[0] | Block[11:9]
     *
     * @param address NAND address structure
     * @param[out] cycles Generated address cycles
     */
    static void buildAddressCycles(const NANDAddress& address, AddressCycles& cycles);

    /**
     * @brief Validate NAND address bounds.
     *
     * @param address Address to validate
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::ADDRESS_OUT_OF_BOUNDS LUN, block, page, or column out of bounds
     */
    [[nodiscard]] static etl::expected<void, NANDErrorCode> validateAddress(const NANDAddress& address);

    /**
     * @brief Read NAND status register.
     *
     * @return Status register value
     */
    uint8_t readStatusRegister();

    /**
     * @brief Check if device is ready (both I/O interface and flash array).
     *
     * @param status Status register value
     *
     * @retval true if both RDY and ARDY bits are set
     * @retval false otherwise
     */
    [[nodiscard]] static bool isReady(uint8_t status) {
        return (status & (StatusReady | StatusArrayReady)) == (StatusReady | StatusArrayReady);
    }

    /**
     * @brief Check if device is write protected.
     *
     * @param status Status register value
     *
     * @retval true if WP bit is clear (protected)
     * @retval false otherwise
     */
    [[nodiscard]] static bool isWriteProtected(uint8_t status) {
        return (status & StatusWriteProtect) == 0U;
    }

    /**
     * @brief Check if last operation failed.
     *
     * @param status Status register value
     *
     * @retval true if the FAIL bit is set
     * @retval false otherwise
     *
     * @note This is only valid for Program/Erase operations.
     */
    [[nodiscard]] static bool hasOperationFailed(uint8_t status) {
        return (status & StatusFail) != 0U;
    }

    /**
     * @brief Check if an error means that the device itself failed and not one operation.
     *
     * @param error Error returned by a function of this driver
     *
     * @return True for DEVICE_UNRESPONSIVE and DEVICE_ID_MISMATCH
     */
    [[nodiscard]] static bool isDeviceFailure(NANDErrorCode error) {
        return (error == NANDErrorCode::DEVICE_UNRESPONSIVE) or (error == NANDErrorCode::DEVICE_ID_MISMATCH);
    }

    /**
     * @brief Make sure the device is ready for a new command.
     *
     * @details No operation is running when a command starts, so a device that is busy
     *          then (RDY=0 or ARDY=0) is in an unknown state and is reset.
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device busy and not ready after the reset
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device busy and answered the reset with another device ID
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> ensureDeviceReady();

    /**
     * @brief Verify write protection is disabled.
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::WRITE_PROTECTED WP# is asserted (status WP bit clear)
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> verifyWriteEnabled();


    /* ============= Wait Policy ============= */

    static constexpr uint32_t BusyWaitThresholdUs = 1000U;   /*!< Threshold for switching from busy-wait to OS yield (1ms) */

    static constexpr uint32_t BusyWaitPollIntervalUs = 5U;   /*!< Polling interval during busy-wait (5µs) */

    static constexpr uint32_t YieldIntervalMs = 1U;          /*!< Yield interval during hybrid wait (1ms) */

    YieldDelegate yieldMilliseconds; /*!< Delegate for yielding to OS during long operations */

    /**
     * @brief Wait for NAND device to become ready.
     *
     * @details Uses hybrid busy-wait/yield approach:
     *          - If timeout <= BusyWaitThresholdUs (1ms): pure busy-wait with 5µs polling
     *          - If timeout > BusyWaitThresholdUs: busy-wait first 1ms, then yield 1ms intervals
     *
     * @param timeoutUs Timeout in microseconds
     *
     * @return Success or specific error code
     * @retval NANDErrorCode::TIMEOUT Device not ready within timeout period
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> waitForReady(uint32_t timeoutUs);

    /**
     * @brief Wait until an operation ends, and reset the die if it does not end in time.
     *
     * @details The driver never returns with a busy die. For a program or erase this is
     *          required: the caller's WriteEnableGuard asserts WP# next and WP# may change
     *          only while the die is ready. The result of the reset tells a failed operation
     *          from a failed die.
     *
     * @param timeoutUs Timeout in microseconds
     *
     * @return Success or specific error code
     * @retval NANDErrorCode::TIMEOUT Operation not finished within timeout period, the die answered the reset
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Operation not finished and the die not ready after the reset
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Operation not finished and the die answered the reset with another device ID
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> waitForReadyOrReset(uint32_t timeoutUs);

    /**
     * @brief Reset the device because of a fault and count the reset.
     *
     * @return Success (empty expected) or specific error code
     * @retval NANDErrorCode::DEVICE_UNRESPONSIVE Device not ready after the reset
     * @retval NANDErrorCode::DEVICE_ID_MISMATCH Device answered the reset with another device ID
     */
    [[nodiscard]] etl::expected<void, NANDErrorCode> resetAfterFault();


    /* ============= Timing Utilities ============= */

    /**
     * @brief Low-level cycle-accurate delay.
     * 
     * @details Implementation uses tight assembly loop executed from RAM.
     * @param cycles Number of CPU cycles to delay
     */
    static void busyWaitCycles(uint32_t cycles);
    
    /**
     * @brief Busy-wait delay for nanosecond-precision timing.
     *
     * @details Uses CPU clock (CPU_CLOCK_FREQUENCY) for calibration.
     *          Rounds up to ensure minimum delay is met.
     * 
     * @param nanoseconds Delay duration in nanoseconds
     * 
     * @note Maximum delay for 300MHz clock is 14000ns.
     */
    static void busyWaitNanoseconds(uint32_t nanoseconds) {
        constexpr uint32_t CpuMhz = CPU_CLOCK_FREQUENCY / 1000000U;
        const uint32_t Cycles = ((nanoseconds * CpuMhz) + 999U) / 1000U;

        busyWaitCycles(Cycles);
    }

    /**
     * @brief Busy-wait delay for microsecond-precision timing.
     * 
     * @details Uses CPU clock (CPU_CLOCK_FREQUENCY) for calibration.
     *
     * @param microseconds Delay duration in microseconds
     * 
     * @note Maximum delay for 300MHz clock is 14000ms.
     */
    static void busyWaitMicroseconds(uint32_t microseconds) {
        constexpr uint32_t CpuMhz = CPU_CLOCK_FREQUENCY / 1000000U;
        const uint32_t Cycles = microseconds * CpuMhz;
        
        busyWaitCycles(Cycles);
    }


    /* ============= Hardware Configuration ============= */

    /**
     * @brief Enable NAND Flash mode for an SMC chip select.
     *
     * @details Configures the CCFG_SMCNFCS register to assign the specified chip select
     *          to NAND Flash mode. This routes NANDOE/NANDWE signals to the chip select
     *          and enables interpretation of address bits A21/A22 as CLE/ALE signals,
     *          which is required for command and address latch operations.
     *
     * @param chipSelect SMC chip select to configure for NAND Flash mode
     */
    static void enableNandFlashMode(ChipSelect chipSelect);
};
