#include "HAL_PIO.hpp"
#include "FreeRTOS.h"
#include "task.h"

namespace {
    struct ManagedPin {
        PIO_PIN pin;
        HAL_PIO::Direction direction;
        bool level;
        uint32_t mismatchCount;
    };

    ManagedPin managedPins[HAL_PIO::MaxManagedPins];
    uint8_t managedPinCount = 0;

    ManagedPin* findPin(PIO_PIN pin) {
        for (uint8_t i = 0; i < managedPinCount; i++) {
            if (managedPins[i].pin == pin) {
                return &managedPins[i];
            }
        }
        return nullptr;
    }

    pio_registers_t* getRegisters(PIO_PIN pin) {
        return reinterpret_cast<pio_registers_t*>(PIOA_BASE_ADDRESS + 0x200U * (static_cast<uint32_t>(pin) >> 5));
    }

    uint32_t getMask(PIO_PIN pin) {
        return 1U << (static_cast<uint32_t>(pin) & 0x1FU);
    }

    void driveLevel(PIO_PIN pin, bool level) {
        if (level) {
            PIO_PinSet(pin);
        } else {
            PIO_PinClear(pin);
        }
    }

    void applyState(const ManagedPin& managedPin) {
        if (managedPin.direction == HAL_PIO::Direction::Output) {
            driveLevel(managedPin.pin, managedPin.level);
            PIO_PinOutputEnable(managedPin.pin);
        } else {
            PIO_PinInputEnable(managedPin.pin);
        }
    }

    bool isStateAsExpected(const ManagedPin& managedPin) {
        const pio_registers_t* registers = getRegisters(managedPin.pin);
        const uint32_t mask = getMask(managedPin.pin);
        const bool isOutput = (registers->PIO_OSR & mask) != 0;

        if (managedPin.direction == HAL_PIO::Direction::Input) {
            return not isOutput;
        }
        return isOutput and (((registers->PIO_ODSR & mask) != 0) == managedPin.level);
    }
}

namespace HAL_PIO {
    etl::expected<void, PIOError> registerPin(PIO_PIN pin, Direction direction, bool level) {
        taskENTER_CRITICAL();
        if (findPin(pin) != nullptr) {
            taskEXIT_CRITICAL();
            return etl::unexpected<PIOError>(PIOError::AlreadyRegistered);
        }
        if (managedPinCount >= MaxManagedPins) {
            taskEXIT_CRITICAL();
            return etl::unexpected<PIOError>(PIOError::RegistryFull);
        }

        managedPins[managedPinCount] = ManagedPin{pin, direction, level, 0};
        applyState(managedPins[managedPinCount]);
        managedPinCount++;
        taskEXIT_CRITICAL();
        return {};
    }

    etl::expected<bool, PIOError> readPin(PIO_PIN pin) {
        taskENTER_CRITICAL();
        const ManagedPin* managedPin = findPin(pin);
        if (managedPin != nullptr and managedPin->direction == Direction::Output) {
            taskEXIT_CRITICAL();
            return etl::unexpected<PIOError>(PIOError::WrongDirection);
        }
        PIO_PinInputEnable(pin);
        taskEXIT_CRITICAL();

        const bool firstRead = PIO_PinRead(pin);
        for (uint8_t i = 1; i < ReadConfirmations; i++) {
            if (PIO_PinRead(pin) != firstRead) {
                return etl::unexpected<PIOError>(PIOError::InconsistentRead);
            }
        }

        return firstRead;
    }

    etl::expected<void, PIOError> writePin(PIO_PIN pin, bool value) {
        taskENTER_CRITICAL();
        ManagedPin* managedPin = findPin(pin);
        if (managedPin != nullptr) {
            if (managedPin->direction == Direction::Input) {
                taskEXIT_CRITICAL();
                return etl::unexpected<PIOError>(PIOError::WrongDirection);
            }
            managedPin->level = value;
        }

        PIO_PinOutputEnable(pin);
        driveLevel(pin, value);
        taskEXIT_CRITICAL();
        return {};
    }

    etl::expected<void, PIOError> togglePin(PIO_PIN pin) {
        taskENTER_CRITICAL();
        ManagedPin* managedPin = findPin(pin);
        bool newLevel;
        if (managedPin != nullptr) {
            if (managedPin->direction == Direction::Input) {
                taskEXIT_CRITICAL();
                return etl::unexpected<PIOError>(PIOError::WrongDirection);
            }
            newLevel = not managedPin->level;
            managedPin->level = newLevel;
        } else {
            newLevel = not PIO_PinLatchRead(pin);
        }

        PIO_PinOutputEnable(pin);
        driveLevel(pin, newLevel);
        taskEXIT_CRITICAL();
        return {};
    }

    RefreshReport refreshPins() {
        RefreshReport report{0, 0};

        for (uint8_t i = 0; i < MaxManagedPins; i++) {
            taskENTER_CRITICAL();
            if (i >= managedPinCount) {
                taskEXIT_CRITICAL();
                break;
            }

            ManagedPin& managedPin = managedPins[i];
            report.checkedPins++;
            if (not isStateAsExpected(managedPin)) {
                managedPin.mismatchCount++;
                applyState(managedPin);
                report.repairedPins++;
            }
            taskEXIT_CRITICAL();
        }

        return report;
    }

    etl::expected<uint32_t, PIOError> getMismatchCount(PIO_PIN pin) {
        taskENTER_CRITICAL();
        const ManagedPin* managedPin = findPin(pin);
        if (managedPin == nullptr) {
            taskEXIT_CRITICAL();
            return etl::unexpected<PIOError>(PIOError::NotRegistered);
        }
        const uint32_t count = managedPin->mismatchCount;
        taskEXIT_CRITICAL();
        return count;
    }
}
