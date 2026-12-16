#include "HAL_TRNG_Helpers.hpp"
#include "FreeRTOS.h"
#include "task.h"

namespace HAL_TRNG {
    void startAndWarmUp() {
        start();
        vTaskDelay(pdMS_TO_TICKS(WarmUpTimeMs) + 1);
        static_cast<void>(getValue());
    }

    etl::expected<uint32_t, Error> getValueBlocking() {
        const auto value = getValue();
        if (value.has_value()) {
            return value;
        }

        vTaskDelay(RetryDelayTicks);
        return getValue();
    }
}
