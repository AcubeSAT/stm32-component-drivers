#include "MCP9808.hpp"
#include "HAL_I2C.hpp"

MCP9808::Error MCP9808::write(etl::span<uint8_t> message) {
    return convertI2cError(HAL_I2C::writeRegister<PeripheralNumber>(I2CBusAddress, message));
}

MCP9808::Error MCP9808::read(etl::span<uint8_t> readBuffer) {
    return convertI2cError(HAL_I2C::readRegister<PeripheralNumber>(I2CBusAddress, readBuffer));
};

MCP9808::Error MCP9808::writeReadRaw(Register address, etl::span<uint8_t> readBuffer) {
    etl::array<uint8_t, 1> registerAddress{static_cast<uint8_t>(address)};
    return convertI2cError(HAL_I2C::writeReadRegister<PeripheralNumber>(I2CBusAddress, registerAddress, readBuffer));
}

MCP9808::Error MCP9808::writeRead(Register address, etl::span<uint8_t, 2> readBuffer) {
    if (auto error = writeReadRaw(address, readBuffer); error != Error::NONE) {
        return error;
    }

    if (address == Register::REG_RESOLUTION) {
        readBuffer[1] = readBuffer[0];
        readBuffer[0] = 0;
    }
    return Error::NONE;
}

MCP9808::Error MCP9808::writeRegisterValue(Register address, uint16_t value) {
    const auto LowByte = static_cast<uint8_t>(value);

    if (address == Register::REG_RESOLUTION) {
        etl::array<uint8_t, 2> message = {static_cast<uint8_t>(address), LowByte};
        return write(message);
    }

    const auto HighByte = static_cast<uint8_t>(value >> ByteShift);
    etl::array<uint8_t, 3> message = {static_cast<uint8_t>(address), HighByte, LowByte};
    return write(message);
}

MCP9808::Error MCP9808::setRegister(Register address, Mask mask, uint16_t setting) {
    etl::array<uint8_t, 2> currentValue = {};
    if (auto error = writeRead(address, currentValue); error != Error::NONE) {
        return error;
    }

    const uint16_t Previous = combineBytes(currentValue);
    const uint16_t NewSetting = (static_cast<uint16_t>(mask) & Previous) | setting;

    if (NewSetting == Previous) {
        return Error::NONE;
    }

    return writeRegisterValue(address, NewSetting);
}

MCP9808::Error MCP9808::setHysteresisTemperature(MCP9808::HysteresisTemperatureOptions option) {
    return setRegister(Register::REG_CONFIG, Mask::THYST_MASK,
                       static_cast<std::underlying_type_t<HysteresisTemperatureOptions>>(option));
}

MCP9808::Error MCP9808::setLowPowerMode(MCP9808::LowPowerMode setting) {
    return setRegister(Register::REG_CONFIG, Mask::SHDN_MASK,
                       static_cast<std::underlying_type_t<LowPowerMode>>(setting));
}

MCP9808::Error MCP9808::clearInterrupts() {
    return setRegister(Register::REG_CONFIG, Mask::IRQ_CLEAR_MASK, IrqClear);
}

MCP9808::Error MCP9808::setAlertControl(MCP9808::AlertControl setting) {
    return setRegister(Register::REG_CONFIG, Mask::ALERT_CONTROL_MASK, static_cast<std::underlying_type_t<AlertControl>>(setting));
}

MCP9808::Error MCP9808::setAlertSelection(MCP9808::AlertSelection setting) {
    return setRegister(Register::REG_CONFIG, Mask::ALERT_SELECT_MASK, static_cast<std::underlying_type_t<AlertSelection>>(setting));
}

MCP9808::Error MCP9808::setAlertPolarity(MCP9808::AlertPolarity setting) {
    return  setRegister(Register::REG_CONFIG, Mask::ALERT_POLARITY_MASK, static_cast<std::underlying_type_t<AlertPolarity>>(setting));
}

MCP9808::Error MCP9808::setAlertMode(MCP9808::AlertMode setting) {
    return setRegister(Register::REG_CONFIG, Mask::ALERT_MODE_MASK, static_cast<std::underlying_type_t<AlertMode>>(setting));
}

MCP9808::Error MCP9808::setResolution(MCP9808::MeasurementResolution setting) {
    return setRegister(Register::REG_RESOLUTION, Mask::RES_MASK, static_cast<std::underlying_type_t<MeasurementResolution>>(setting));
}

etl::expected<float, MCP9808::Error> MCP9808::getTemperature() {
    return getTemperature(Register::REG_TEMP);
}

etl::expected<float, MCP9808::Error> MCP9808::getTemperature(Register reg) {
    etl::array<uint8_t, 2> registerBytes = {};
    if (auto error = writeRead(reg, registerBytes); error != Error::NONE) {
        return etl::unexpected(error);
    }

    const auto Temperature = convertToCelsius(combineBytes(registerBytes));
    if (not (Temperature >= MinTemperatureLimit - TemperatureReadMargin &&
             Temperature <= MaxTemperatureLimit + TemperatureReadMargin)) {
        return etl::unexpected(Error::INVALID_READ);
    }
    return Temperature;
}

uint16_t MCP9808::combineBytes(etl::span<const uint8_t, 2> bytes) {
    return (static_cast<uint16_t>(bytes[0]) << ByteShift) | static_cast<uint16_t>(bytes[1]);
}

float MCP9808::convertToCelsius(uint16_t registerValue) {
    int32_t signedCounts = registerValue & TemperatureValueMask;
    if ((registerValue & TemperatureSignBit) != 0) {
        signedCounts -= TemperatureSignBit;
    }
    return static_cast<float>(signedCounts) / TemperatureCountsPerDegree;
}

etl::expected<float, MCP9808::Error> MCP9808::getCriticalTemperatureLimit() {
    return getTemperature(Register::REG_TCRIT);
}

etl::expected<float, MCP9808::Error> MCP9808::getUpperTemperatureLimit() {
    return getTemperature(Register::REG_TUPPER);
}

etl::expected<float, MCP9808::Error> MCP9808::getLowerTemperatureLimit() {
    return getTemperature(Register::REG_TLOWER);
}

MCP9808::Error MCP9808::isDeviceConnected() {
    etl::array<uint8_t, 2> registerBytes = {};
    if (auto error = writeRead(Register::REG_MFGID, registerBytes); error != Error::NONE) {
        return error;
    }

    const auto ReadValue = combineBytes(registerBytes);

    if (ReadValue == ManufacturerID) {
        return Error::NONE;
    }
    return Error::ID_READ_WAS_WRONG;
}

MCP9808::Error MCP9808::setTemperatureLimit(Register reg, float temp) {
    if (not (temp >= MinTemperatureLimit && temp <= MaxTemperatureLimit)) {
        return Error::INVALID_PARAMS;
    }
    return setRegister(reg, Mask::CLEAR_MASK, floatToCustomFormat(temp));
}

MCP9808::Error MCP9808::setUpperTemperatureLimit(float temp) {
    return setTemperatureLimit(Register::REG_TUPPER, temp);
}

MCP9808::Error MCP9808::setLowerTemperatureLimit(float temp) {
    return setTemperatureLimit(Register::REG_TLOWER, temp);
}

MCP9808::Error MCP9808::setCriticalTemperatureLimit(float temp) {
    return setTemperatureLimit(Register::REG_TCRIT, temp);
}

MCP9808::Error MCP9808::enableLowPowerMode() {
    return setLowPowerMode(LowPowerMode::LOWPWR_ENABLE);
}

MCP9808::Error MCP9808::disableLowPowerMode() {
    return setLowPowerMode(LowPowerMode::LOWPWR_DISABLE);
}

MCP9808::Error MCP9808::enableCriticalTemperatureLock() {
    return setRegister(Register::REG_CONFIG, Mask::TCRIT_LOCK_MASK, CriticalTemperatureLockBit);
}

MCP9808::Error MCP9808::enableTemperatureWindowLock() {
    return setRegister(Register::REG_CONFIG, Mask::WINLOCK_MASK, TemperatureWindowLockBit);
}

MCP9808::Error MCP9808::enableAlertControl() {
    return setAlertControl(AlertControl::ALERT_CONTROL_ENABLE);
}

MCP9808::Error MCP9808::disableAlertControl() {
    return setAlertControl(AlertControl::ALERT_CONTROL_DISABLE);
}

MCP9808::Error MCP9808::setAlertSelectionOnCriticalTemperature() {
    return setAlertSelection(AlertSelection::ALERT_SELECT_CRITONLY);
}

MCP9808::Error MCP9808::setAlertSelectionOnAll() {
    return setAlertSelection(AlertSelection::ALERT_SELECT_ALL);
}

MCP9808::Error MCP9808::setAlertPolarityActiveHigh() {
    return setAlertPolarity(AlertPolarity::ALERT_POLARITY_ACTIVE_HIGH);
}

MCP9808::Error MCP9808::setAlertPolarityActiveLow() {
    return setAlertPolarity(AlertPolarity::ALERT_POLARITY_ACTIVE_LOW);
}

MCP9808::Error MCP9808::setAlertModeComparator() {
    return setAlertMode(AlertMode::ALERT_MODE_COMPARATOR);
}

MCP9808::Error MCP9808::setAlertModeInterrupt() {
    return setAlertMode(AlertMode::ALERT_MODE_IRQ);
}

uint16_t MCP9808::floatToCustomFormat(float value) {
    const auto LimitSteps = static_cast<int16_t>(value * LimitStepsPerDegree);
    return (static_cast<uint16_t>(LimitSteps) << LimitShift) & TemperatureLimitMask;
}

MCP9808::Error MCP9808::convertI2cError(HAL_I2C::I2CError error) {
    switch (error) {
    case HAL_I2C::I2CError::NONE:
        return MCP9808::Error::NONE;
    case HAL_I2C::I2CError::BUSY:
        return MCP9808::Error::I2C_BUSY;
    case HAL_I2C::I2CError::TIMEOUT:
        return MCP9808::Error::I2C_TIMEOUT;
    case HAL_I2C::I2CError::INVALID_PARAMS:
        return MCP9808::Error::INVALID_PARAMS;
    case HAL_I2C::I2CError::OPERATION_ERROR:
        return MCP9808::Error::I2C_OPERATION_ERROR;
    default:
        return MCP9808::Error::UNKNOWN_ERROR;
    }
}