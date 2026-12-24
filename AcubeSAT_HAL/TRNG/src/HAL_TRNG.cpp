#include "HAL_TRNG.hpp"
#include <etl/optional.h>
#include "device.h"

namespace HAL_TRNG {
    static constexpr uint32_t PmcClockMask = 1U << (ID_TRNG - 32U);

    static etl::optional<uint32_t> pendingValue;

    void start() {
        pendingValue.reset();
        PMC_REGS->PMC_PCER1 = PmcClockMask;
        TRNG_REGS->TRNG_CR = TRNG_CR_KEY_PASSWD | TRNG_CR_ENABLE_Msk;
    }

    etl::expected<uint32_t, Error> getValue() {
        if (pendingValue.has_value()) {
            const uint32_t value = pendingValue.value();
            pendingValue.reset();
            return value;
        }

        uint32_t first = 0;
        uint32_t second = 0;
        bool firstReady = false;
        bool secondReady = false;

        const uint32_t primask = __get_PRIMASK();
        __disable_irq();

        firstReady = (TRNG_REGS->TRNG_ISR & TRNG_ISR_DATRDY_Msk) != 0;
        if (firstReady) {
            first = TRNG_REGS->TRNG_ODATA;
            secondReady = (TRNG_REGS->TRNG_ISR & TRNG_ISR_DATRDY_Msk) != 0;
            if (secondReady) {
                second = TRNG_REGS->TRNG_ODATA;
            }
        }

        __set_PRIMASK(primask);

        if (not firstReady) {
            return etl::unexpected(Error::NOT_READY);
        }

        if (secondReady and second != first) {
            pendingValue = second;
        }
        return first;
    }

    void stop() {
        TRNG_REGS->TRNG_CR = TRNG_CR_KEY_PASSWD;
        PMC_REGS->PMC_PCDR1 = PmcClockMask;
        pendingValue.reset();
    }
}
