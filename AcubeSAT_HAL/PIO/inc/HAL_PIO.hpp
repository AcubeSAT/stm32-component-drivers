#pragma once

#include <cstdint>
#include <etl/expected.h>
#include "peripheral/pio/plib_pio.h"

/**
 * @brief HAL_PIO namespace for controlling the PIO (GPIO) pins.
 *
 * The I/O configuration registers can be affected by SEUs, which can silently change the direction
 * and the value of a pin. Following Microchip's "Safety Management for Space Environment SAMV71Q21RT"
 * (AN3719, section 4.1), this HAL:
 *  - sets a pin as an input before every read, and repeats the read to confirm the value
 *  - sets a pin as an output before every write
 *  - keeps a record of the expected state of the pins registered with registerPin(), and periodically
 *    compares it with the live registers and repairs any difference (refreshPins())
 *
 * The HAL covers detection and recovery only. It does not decide what a faulty pin means for the rest of
 * the system. The caller is expected to call refreshPins() periodically, for example from a task, and to
 * react to the reported mismatches (isolation), for example with getMismatchCount().
 *
 * The record of expected states is kept in RAM, so it is itself exposed to SEUs.
 *
 * Use this HAL instead of calling the PIO_Pin* plib functions directly.
 */
namespace HAL_PIO {
    /**
     * Number of consecutive reads that must agree for a pin read to be accepted.
     */
    static constexpr uint8_t ReadConfirmations = 3;

    /**
     * Maximum number of pins that can be registered with registerPin().
     */
    static constexpr uint8_t MaxManagedPins = 16;

    /**
     * Direction of a pin.
     */
    enum class Direction : uint8_t {
        Input,
        Output
    };

    /**
     * Errors that can be returned by the HAL_PIO functions.
     */
    enum class PIOError : uint8_t {
        /**
         * The consecutive reads of the pin did not all return the same value.
         */
        InconsistentRead,
        /**
         * The pin was registered with the opposite direction (an input cannot be written, an output cannot
         * be read), so the access was refused instead of changing the direction of a managed pin.
         */
        WrongDirection,
        /**
         * MaxManagedPins pins are already registered.
         */
        RegistryFull,
        /**
         * The pin is already registered.
         */
        AlreadyRegistered,
        /**
         * The pin is not registered.
         */
        NotRegistered
    };

    /**
     * Result of one refreshPins() call.
     */
    struct RefreshReport {
        /**
         * Number of registered pins that were checked.
         */
        uint8_t checkedPins;
        /**
         * Number of registered pins whose live state differed from the expected state and was repaired.
         */
        uint8_t repairedPins;
    };

    /**
     * @brief Registers a pin, so that its expected state is checked and repaired by refreshPins().
     *
     * Applies the given direction (and level, for outputs) to the pin immediately.
     *
     * @param pin The pin to register.
     * @param direction The direction the pin is expected to have.
     * @param level The level an output pin is expected to drive (true = high). Ignored for inputs.
     * @return Nothing, or PIOError::RegistryFull or PIOError::AlreadyRegistered.
     */
    etl::expected<void, PIOError> registerPin(PIO_PIN pin, Direction direction, bool level = false);

    /**
     * @brief Reads the level of a pin.
     *
     * Sets the pin as an input, then reads it ReadConfirmations times. The read is only accepted if all
     * the reads agree. A pin registered as an output is not read, to avoid disabling its output.
     *
     * @param pin The pin to read.
     * @return The pin level (true = high), PIOError::InconsistentRead if the reads disagreed, or
     *         PIOError::WrongDirection if the pin is registered as an output.
     */
    etl::expected<bool, PIOError> readPin(PIO_PIN pin);

    /**
     * @brief Writes a level to a pin.
     *
     * Sets the pin as an output, then drives it. The level is written with the atomic set/clear
     * registers, so it is safe against other writers of the same PIO port. For a registered pin the
     * expected level is updated as well, so refreshPins() does not undo the write.
     *
     * @param pin The pin to write.
     * @param value The level to drive (true = high).
     * @return Nothing, or PIOError::WrongDirection if the pin is registered as an input.
     */
    etl::expected<void, PIOError> writePin(PIO_PIN pin, bool value);

    /**
     * @brief Toggles the output level of a pin.
     *
     * Sets the pin as an output, then drives the opposite of its expected level (for a registered pin) or
     * of its latched output value (for any other pin).
     *
     * @param pin The pin to toggle.
     * @return Nothing, or PIOError::WrongDirection if the pin is registered as an input.
     */
    etl::expected<void, PIOError> togglePin(PIO_PIN pin);

    /**
     * @brief Compares the live state of every registered pin with its expected state, and repairs it.
     *
     * For each registered pin the direction (and the output level, for outputs) is compared with the
     * expected one. On a difference the mismatch counter of the pin is increased and the expected state is
     * written back. The expected state is never read from the pin registers, since they may be the
     * corrupted ones.
     *
     * Call this periodically, from a task. Each pin is checked and repaired in a critical section, so it
     * cannot undo a concurrent writePin().
     *
     * @return How many pins were checked and how many had to be repaired.
     */
    RefreshReport refreshPins();

    /**
     * @brief Gets how many times refreshPins() found a registered pin in a different state than expected.
     *
     * @param pin The registered pin.
     * @return The mismatch count, or PIOError::NotRegistered.
     */
    etl::expected<uint32_t, PIOError> getMismatchCount(PIO_PIN pin);
}
