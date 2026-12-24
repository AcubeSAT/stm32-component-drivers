#pragma once

#include <cstdint>
#include <etl/span.h>
#include <etl/expected.h>
#include "FreeRTOS.h"
#include "Logger.hpp"
#include "task.h"
#include "Peripheral_Definitions.hpp"
#include "HAL_I2C.hpp"

/**
 * The MCP9808_TWI_PORT definition is used to select which TWI peripheral of the ATSAMV71Q21B MCU will be used.
 * By giving the corresponding value to MCP9808_TWI_PORT, the user can choose between TWI0, TWI1 or TWI2 respectively.
 * Each subsystem shall define MCP9808_TWI_PORT in its Peripheral_Definitions.hpp.
 */
#ifndef MCP9808_TWI_PORT
#error "MCP9808_TWI_PORT must be defined in Peripheral_Definitions.hpp"
#endif

/**
 * MCP9808 temperature sensor driver by Grigorios Pavlakis and Dimitrios Sourlantzis
 *
 * This is a simple driver to use the MCP9808 sensor on ATSAMV71Q21B microcontrollers. All Microchip-specific
 * functions are used solely within the core read and write functions.
 *
 * For more details about the operation of the sensor, see the datasheet found at:
 * http://ww1.microchip.com/downloads/en/DeviceDoc/25095A.pdf
 *
 * This is a modified version of the already existed driver writen for STM32 microcontrollers by Grigorios Pavlakis and can be found at:
 * https://gitlab.com/acubesat/obc/atsam-component-drivers/-/tree/old-stm32
 */
class MCP9808 {
public:
    /**
     * Set the I2C address depending on the pin configuration of the physical device
     * @see I2cAddress
     * @param i2cUserAddress user selectable address
     */
    explicit MCP9808(uint8_t i2cUserAddress)
        : I2CBusAddress((I2CBaseAddress & I2CUserAddressMask) | i2cUserAddress) {}

    /**
     * Hysteresis temperature options.
     */
    enum class HysteresisTemperatureOptions : uint16_t {
        THYST_0C = 0x000u,
        THYST_1_5C = 0x200u,
        THYST_3C = 0x400u,
        THYST_6C = 0x600u
    };

    /**
     * Every measurement resolution option.
     */
    enum class MeasurementResolution : uint16_t {
        RES_0_50C = 0x00,
        RES_0_25C = 0x01,
        RES_0_125C = 0x02,
        RES_0_0625C = 0x03
    };

    /**
     * Specifies the type of error occurred in reading and writing operations
     */
    enum class Error {
        NONE,
        /**
         * Internal error during I2C write or read
         */
        I2C_OPERATION_ERROR,
        /**
         * Provided parameters were invalid, e.g. a temperature limit outside the sensor's operating range
         */
        INVALID_PARAMS,
        /**
         * The operation took to long to complete
         */
        I2C_TIMEOUT,
        /**
         *Manufacturer ID was read but instead of 0x54
         *a random non zero value is read, possibly due to a bit flip
         */
        ID_READ_WAS_WRONG,
        /**
         * A previous operation is still ongoing
         */
        I2C_BUSY,
        /**
         * Temperature value is out of boundary
         */
        INVALID_READ,
        UNKNOWN_ERROR
    };



    /**
     * Enter low power mode (SHDN - shutdown mode)
     * @return an error code
     */
    Error enableLowPowerMode();

    /**
     * Exit low power mode (SHDN - shutdown mode)
     * @return an error code
     */
    Error disableLowPowerMode();

    /**
     * Enable locking of the critical temperature (TCRIT) register.
     * The lock can only be cleared by a reset of the sensor (datasheet Register 5-2, bit 7).
     * While any lock is set, THYST, Alert Control, Alert Polarity and Alert Mode cannot be changed
     * and SHDN cannot be set.
     * @return an error code
     */
    Error enableCriticalTemperatureLock();

    /**
     * Enable locking of the temperature window (T_UPPER, T_LOWER) registers.
     * The lock can only be cleared by a power-on reset of the sensor (datasheet Register 5-2, bit 6).
     * While any lock is set, THYST, Alert Control, Alert Polarity and Alert Mode cannot be changed
     * and SHDN cannot be set. While this lock is set, Alert Selection cannot be changed either.
     * @return an error code
     */
    Error enableTemperatureWindowLock();

    /**
     * Enable alert control mode.
     * @return an error code
     */
    Error enableAlertControl();

    /**
     * Disable alert control mode.
     * @return an error code
     */
    Error disableAlertControl();

    /**
     * An alert is emitted only when T_ambient > T_crit (T_UPPER and T_LOWER temperature boundaries are disabled)
     * @return an error code
     */
    Error setAlertSelectionOnCriticalTemperature();

    /**
     * Alert output for T_UPPER, T_LOWER and T_CRIT (power-up default)
     * @return an error code
     */
    Error setAlertSelectionOnAll();

    /**
     * Set the polarity of the emitted alert active-high
     * @return an error code
     */
    Error setAlertPolarityActiveHigh();

    /**
     * Set the polarity of the emitted alert active-low
     * @return an error code
     */
    Error setAlertPolarityActiveLow();

    /**
     * Set the alert mode to comparator output
     * @return an error code
     */
    Error setAlertModeComparator();

    /**
     * Set the alert mode to interrupt output
     * @return an error code
     */
    Error setAlertModeInterrupt();

    /**
     * Set the hysteresis temperature (THYST)
     * Available options are: 0, 1.5, 3, 6 degrees Celsius
     * @param option desired hysteresis temperature option
     * @return an error code
     */
    Error setHysteresisTemperature(HysteresisTemperatureOptions option);

    /**
     * Set the interrupts to be cleared on the next read attempt (namely, a temperature
     * reading or a command in general)
     * @return an error code
     */
    Error clearInterrupts();

    /**
     * Set the measurement resolution. The resolution register is 8 bits wide, so a single data byte is written
     * after the register pointer.
     * @param setting the desired measurement resolution option
     * @return an error code
     */
    Error setResolution(MeasurementResolution setting);

    /**
     * Set upper temperature limit
     * @param temp the desired upper temperature limit in degrees Celsius, between MinTemperatureLimit and
     * MaxTemperatureLimit
     * @return an error code
     */
    Error setUpperTemperatureLimit(float temp);

    /**
     * Set lower temperature limit
     * @param temp the desired lower temperature limit in degrees Celsius, between MinTemperatureLimit and
     * MaxTemperatureLimit
     * @return an error code
     */
    Error setLowerTemperatureLimit(float temp);

    /**
     * Set critical temperature limit
     * @param temp the desired critical temperature limit in degrees Celsius, between MinTemperatureLimit and
     * MaxTemperatureLimit
     * @return an error code
     */
    Error setCriticalTemperatureLimit(float temp);

    /**
    * Get the current ambient temperature (in Celsius)
    * @return the current ambient temperature, Error::INVALID_READ if it is outside the operating range of the
    * sensor (see getTemperature(Register)), or the I2C error
    */
    etl::expected<float, Error> getTemperature();
    /**
     * Returns the Critical Temperature (in Celsius)
     * @return the Critical Temperature or an error
     */
    etl::expected<float, MCP9808::Error> getCriticalTemperatureLimit();

    /**
     * Returns the Upper Temperature Limit (in Celsius)
     * @return the Upper Temperature Limit or an error
     */
    etl::expected<float, MCP9808::Error> getUpperTemperatureLimit();

    /**
     * Returns the Lower Temperature Limit (in Celsius)
     * @return the Lower Temperature Limit or an error
     */
    etl::expected<float, MCP9808::Error> getLowerTemperatureLimit();

    /**
     * Check the Manufacturer ID register against the expected value.
     * @return Error::NONE if the device responds with the expected ID, Error::ID_READ_WAS_WRONG if it
     * responds with another ID, or the I2C error otherwise
     */
    Error isDeviceConnected();

private:
/**
 * Low-power mode (SHDN) options.
 */
    enum class LowPowerMode : uint16_t {
        LOWPWR_ENABLE = 0x100,
        LOWPWR_DISABLE = 0x000
    };

    /**
     * CONFIG register bit that locks the critical temperature (TCRIT) register (datasheet Register 5-2, bit 7).
     */
    static constexpr uint16_t CriticalTemperatureLockBit = 0x80;

    /**
     * CONFIG register bit that locks the T_UPPER and T_LOWER registers (datasheet Register 5-2, bit 6).
     */
    static constexpr uint16_t TemperatureWindowLockBit = 0x40;

    /**
     * Every output control option.
     */
    enum class AlertControl : uint16_t {
        ALERT_CONTROL_ENABLE = 0x08,
        ALERT_CONTROL_DISABLE = 0x00
    };

    /**
     * Every alert output selection option.
     */
    enum class AlertSelection : uint16_t {
        ALERT_SELECT_CRITONLY = 0x04,
        ALERT_SELECT_ALL = 0x00
    };

    /**
     * Every alert output modes.
     */
    enum class AlertMode : uint16_t {
        ALERT_MODE_IRQ = 0x01,
        ALERT_MODE_COMPARATOR = 0x00
    };

    /**
     * Every polarity of alerts option.
     */
    enum class AlertPolarity : uint16_t {
        ALERT_POLARITY_ACTIVE_HIGH = 0x02,
        ALERT_POLARITY_ACTIVE_LOW = 0x00
    };


    /**
     * Wait period before a sensor read is skipped
     */
    static constexpr TickType_t TimeoutTicks = 100;

    /**
     * User constants - FOR USE IN FUNCTION CALLS AND CONFIGURATION
     */

    /**
     * MCP9808 temperature sensor register addresses.
     */
    enum class Register : uint8_t {
        REG_RFU = 0x00u,
        REG_CONFIG = 0x01u,
        REG_TUPPER = 0x02u,
        REG_TLOWER = 0x03u,
        REG_TCRIT = 0x04u,
        REG_TEMP = 0x05u,
        REG_MFGID = 0x06u,
        REG_DEVID = 0x07u,
        REG_RESOLUTION = 0x08u
    };

    /**
     * The required value in order to set interrupts to be cleared on next read of CONFIG register.
     */
    static constexpr uint8_t IrqClear = 0x20;

    /**
     * Configuration masks
     */
    enum class Mask : uint16_t {
        TCRIT_LOCK_MASK = 0xFF7Fu,
        WINLOCK_MASK = 0xFFBFu,
        IRQ_CLEAR_MASK = 0xFFDFu,
        ALERT_CONTROL_MASK = 0xFFF7u,
        ALERT_SELECT_MASK = 0xFFFBu,
        ALERT_POLARITY_MASK = 0xFFFDu,
        ALERT_MODE_MASK = 0xFFFEu,
        RES_MASK = 0x00FCu,
        THYST_MASK = 0xF9FFu,
        SHDN_MASK = 0xFEFFu,
        CLEAR_MASK = 0x0000u
    };

    /**
     * Base slave bus address manufacturer-defined, used on the I2C bus.
     */
    static constexpr uint8_t I2CBaseAddress = 0x18u;

    /**
     * Bit mask that keeps the manufacturer-defined bits of the bus address and clears the user-settable bits A2-A1-A0.
     */
    static constexpr uint8_t I2CUserAddressMask = 0b01111000u;

    /**
     * Custom bus address for usage in read-write requests.
     */
    const uint8_t I2CBusAddress;

    /**
     * Manufacturer's ID.
     */
    static constexpr uint8_t ManufacturerID = 0x54u;

    /**
     * Bits of a temperature register that hold the temperature, without the sign bit and the three alert flags.
     */
    static constexpr uint16_t TemperatureValueMask = 0x0FFF;

    /**
     * Sign bit of a temperature register. The temperature is in two's complement, so this bit counts as -0x1000.
     */
    static constexpr uint16_t TemperatureSignBit = 0x1000;

    /**
     * Counts per degree Celsius of a temperature register, which has a resolution of 1/16 degrees.
     */
    static constexpr float TemperatureCountsPerDegree = 16.0f;

    /**
     * Bits of a limit register that hold the sign and the temperature limit (bits 12-2).
     */
    static constexpr uint16_t TemperatureLimitMask = 0x1FFC;

    /**
     * Steps per degree Celsius of the temperature limit registers, which have a resolution of 0.25 degrees.
     */
    static constexpr float LimitStepsPerDegree = 4.0f;

    /**
     * Position of the 0.25 degree bit in a limit register.
     */
    static constexpr uint8_t LimitShift = 2;

    /**
     * Number of bits in a byte, used to combine two bytes into a register value and to split it again.
     */
    static constexpr uint8_t ByteShift = 8;

    /**
     * Lowest temperature limit that can be set, the minimum operating temperature of the sensor (datasheet p. 1).
     */
    static constexpr float MinTemperatureLimit = -40.0f;

    /**
     * Highest temperature limit that can be set, the maximum operating temperature of the sensor (datasheet p. 1).
     */
    static constexpr float MaxTemperatureLimit = 125.0f;

    /**
     * Tolerance past MinTemperatureLimit and MaxTemperatureLimit for a read temperature to still be accepted.
     * At coarser resolutions the sensor zeroes the low bits, so a reading can be up to one step below the real
     * temperature. This is one step of the coarsest resolution (0.5 degrees Celsius), so readings at the edges of
     * the range are kept whatever resolution is set, without the driver tracking it.
     */
    static constexpr float TemperatureReadMargin = 0.5f;

    /**
     * TWIHS peripheral the sensor is connected to, selected by MCP9808_TWI_PORT in each platform's
     * Peripheral_Definitions.hpp.
     **/
    static constexpr auto PeripheralNumber = static_cast<HAL_I2C::PeripheralNumber>(MCP9808_TWI_PORT);

    /**
     * Enter/exit low power mode (SHDN - shutdown mode)
     * @param setting the desired low power mode option
     * @return an error code
     */
    Error setLowPowerMode(LowPowerMode setting);

    /**
     * Enable or disable alert control mode.
     * @param setting the desired alert control option
     * @return an error code
     */
    Error setAlertControl(AlertControl setting);

    /**
     * Select the event for which an alert will be emitted, if triggered.
     * If set to CONFIG_ALERT_SELECT_CRITONLY, then an alert is emitted only when
     * T_ambient > T_crit.
     * @param setting the desired alert selection option
     * @return an error code
     */
    Error setAlertSelection(AlertSelection setting);

    /**
     * Set the polarity of the emitted alert (active-low or active-high)
     * @param setting desired alert polarity option
     * @return an error code
     */
    Error setAlertPolarity(AlertPolarity setting);

    /**
     * Set the alert mode (comparator or interrupt output)
     * @param setting the desired alert mode option
     * @return an error code
     */
    Error setAlertMode(AlertMode setting);

    /**
     * Write a value to a register. Microchip-specific functions are used.
     * NOTE: this writes data as they are, so be careful!
     *
     * @param message the register address followed by the data octets to be written
     * @return an error code
     */
    Error write(etl::span<uint8_t> message);

    /**
     * Read a value from a register. About register reading operations
     * in MCP9808, refer to documentation page 21, figure 5.3. Microchip-specific functions are used.
     * @param readBuffer the buffer filled with the octets read from the sensor
     * @return an error code
     */
    Error read(etl::span<uint8_t> readBuffer);

    /**
     * Completes a write operation and then a read operation
     * Used only for reading from a register, not for changing a setting
     * @param address the address of the register to read
     * @param readBuffer the buffer filled with the octets read from the register
     * @return Error if the I2C communication fails or data received is unprecedented.
     */
    Error writeReadRaw(Register address, etl::span<uint8_t> readBuffer);

    /**
     * Completes a write operation and then a read operation
     * Used only for reading from a register, not for changing a setting
     * @param address the address of the register to read
     * @param readBuffer filled with the two octets of the register, most significant first. The resolution register
     * has only one octet, which is placed second, with the first one set to 0.
     * @return Error if the I2C communication fails or data received is unprecedented.
     */
    Error writeRead(Register address, etl::span<uint8_t, 2> readBuffer);

    /**
     * Write a whole new value to a register, replacing the previous one.
     * @param address the address of the desired register
     * @param value the new value. Only its low byte is sent to the resolution register, which is 8 bits wide.
     * @return an error code
     */
    Error writeRegisterValue(Register address, uint16_t value);

    /**
     * Safely change a setting on the register
     * This is the recommended function to use when changing settings,
     * and is used in all public functions that change settings.
     * Nothing is written if the register already holds the requested value.
     *
     * @param address the address of the desired register
     * @param mask the appropriate bitmask to access the particular
     * setting bit or group of bits
     * @param setting the new value of the setting to be changed
     * @return an error code
     */
    Error setRegister(Register address, Mask mask, uint16_t setting);

    /**
     * Combines the two octets read from a register into its 16-bit value.
     * @param bytes the octets of the register, most significant first
     * @return the 16-bit value of the register
     */
    static uint16_t combineBytes(etl::span<const uint8_t, 2> bytes);

    /**
     * Converts the value of a TEMP, TUPPER, TLOWER or TCRIT register to degrees Celsius.
     * @param registerValue the 16-bit value of the register
     * @return the temperature in Celsius
     */
    static float convertToCelsius(uint16_t registerValue);

    /**
     * Converts floating point number to the binary representation
     * specified at page 22 of the datasheet. Values between two 0.25 degree steps are rounded towards zero.
     *
     * None of the steps can overflow: setTemperatureLimit only accepts limits from -40 to 125 degrees, so there are
     * between -160 and 500 steps of 0.25 degrees, which fit in an int16_t. The shift is done in a 32-bit int, and
     * TemperatureLimitMask then keeps only the bits of the register.
     *
     * @param value the floating point number to be converted
     * @return the binary representation
     */
    static uint16_t floatToCustomFormat(float value);

    /**
     * Write a temperature limit to the TUPPER, TLOWER or TCRIT register.
     * @param reg the limit register to write
     * @param temp the desired limit in Celsius, within [MinTemperatureLimit, MaxTemperatureLimit]
     * @return INVALID_PARAMS if temp is out of range or NaN, otherwise an error code
     */
    Error setTemperatureLimit(Register reg, float temp);


    /**
     * Reads the temperature from TEMP, TUPPER, TLOWER and TCRIT registers.
     *
     * The register can hold -256 to +255.9375 degrees Celsius, but the sensor only operates between
     * MinTemperatureLimit and MaxTemperatureLimit, and the limit registers are only written within that range.
     * A value outside it, widened by TemperatureReadMargin on each side, means the read was corrupted, so it is
     * rejected. This does not catch every corruption: 0xFFFF reads as -0.0625 and 0x0000 as 0 degrees Celsius.
     * @param reg the register to read
     * @return the temperature stored in the register, Error::INVALID_READ if it is out of range, or the I2C error
     */
    etl::expected<float, MCP9808::Error> getTemperature(Register reg);

    /**
     * Wrapper function for converting the I2C error to MCP9808 enum class error
     * @param error
     * @return Error
     */
    Error convertI2cError(HAL_I2C::I2CError error);

};

