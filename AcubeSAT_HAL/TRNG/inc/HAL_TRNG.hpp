#pragma once

#include <cstdint>
#include <etl/expected.h>

/**
 * @brief Non-blocking driver for the True Random Number Generator.
 *
 * Section numbers refer to the SAM E70/S70/V70/V71 datasheet DS60001527J (Rev. J, 02/2026),
 * where the TRNG is described in Section 55.
 *
 * After start(), the caller must wait WarmUpTimeMs before using values.
 */
namespace HAL_TRNG {
    /**
     * @brief Errors reported by the driver.
     */
    enum class Error : uint8_t {
        /**
         * No new value is available yet, or the TRNG is stopped.
         */
        NOT_READY,
    };

    /**
     * Minimum time the TRNG must be enabled before its output is used
     * (TRNGWUP, Section 57.13.1.15 for the V70/V71). The driver does not enforce it.
     * The note in Section 55.5 points to 58.13.1.16 and 59.13.1.16, which is wrong.
     */
    inline constexpr uint32_t WarmUpTimeMs = 100;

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
     * Reading TRNG_ISR clears DATRDY, but reading TRNG_ODATA does not. A new value
     * generated between the two reads would leave DATRDY set for a value that was
     * already taken, and the next call would return it again. To prevent that,
     * TRNG_ISR is read a second time, with interrupts disabled for the few cycles
     * that the reads take:
     *  - DATRDY is clear the second time: the value is returned.
     *  - DATRDY is set and TRNG_ODATA is unchanged: the value is returned once.
     *  - DATRDY is set and TRNG_ODATA changed: two new values arrived. The first is
     *    returned, and the second is kept and returned by the next call.
     *
     * Not safe to call from several tasks at once.
     *
     * @return The random value, or Error::NOT_READY.
     */
    etl::expected<uint32_t, Error> getValue();

    /**
     * @brief Stop the generator and disable its peripheral clock.
     *
     * A value kept by getValue() is discarded.
     */
    void stop();
}
