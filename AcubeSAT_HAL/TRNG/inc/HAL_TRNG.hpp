#pragma once

#include <cstdint>
#include <etl/expected.h>
#include "device.h"

/**
 * @brief Non-blocking driver for the True Random Number Generator (datasheet Section 55).
 *
 * None of these functions wait. See HAL_TRNG_Helpers.hpp for blocking versions.
 */
namespace HAL_TRNG {
    /**
     * @brief Errors reported by the driver.
     */
    enum class Error : uint8_t {
        NOT_READY, /**< No new value is available yet, or the TRNG is stopped. */
    };

    /**
     * Minimum time the TRNG must be enabled before its output is used
     * (TRNGWUP, datasheet Section 58.13.1.15). The driver does not enforce it.
     */
    inline constexpr uint32_t WarmUpTimeMs = 100;

    /**
     * The TRNG clock bit in PMC_PCER1 and PMC_PCDR1, which cover peripheral IDs 32-63.
     */
    inline constexpr uint32_t PmcClockMask = 1U << (ID_TRNG - 32U);

    /**
     * @brief Enable the TRNG peripheral clock and start the generator.
     *
     * Values must not be used until WarmUpTimeMs has passed. After that, a new
     * 32-bit value is produced every 84 peripheral clock cycles.
     */
    void start();

    /**
     * @brief Get a new random value, if one is available.
     *
     * TRNG_ISR is read again after TRNG_ODATA: a value completed between the first
     * status read and the data read would otherwise leave DATRDY set, and the next
     * call would return the same value again.
     *
     * Not safe to call from several tasks at once.
     *
     * @return The random value, or Error::NOT_READY.
     */
    etl::expected<uint32_t, Error> getValue();

    /**
     * @brief Stop the generator and disable its peripheral clock.
     */
    void stop();
}
