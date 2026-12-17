#pragma once

#include "HAL_TRNG.hpp"
#include "FreeRTOS.h"

/**
 * Blocking helpers on top of the TRNG driver.
 *
 * Both helpers must be called from a task, as vTaskDelay() does not work before
 * vTaskStartScheduler(). Do not read values until startAndWarmUp() has returned:
 * getValueBlocking() and getValue() would return warm-up values.
 */
namespace HAL_TRNG {
    /**
     * How long getValueBlocking() sleeps before its second attempt. A delay of n ticks
     * lasts between n-1 and n tick periods, so 2 guarantees at least one full tick,
     * far longer than the 84 clock cycles that a new value takes.
     */
    inline constexpr TickType_t RetryDelayTicks = 2;

    /**
     * @brief Start the TRNG and block for the warm-up time.
     *
     * Call once and leave the TRNG running, as every start costs WarmUpTimeMs.
     */
    void startAndWarmUp();

    /**
     * @brief Get a random value, waiting RetryDelayTicks if none is available yet.
     *
     * @return The random value, or Error::NOT_READY if there is still none after
     *         the wait, e.g. because the TRNG was not started.
     */
    etl::expected<uint32_t, Error> getValueBlocking();
}
