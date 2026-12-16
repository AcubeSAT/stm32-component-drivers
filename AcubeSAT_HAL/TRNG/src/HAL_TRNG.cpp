#include "HAL_TRNG.hpp"

namespace HAL_TRNG {
    void start() {
        PMC_REGS->PMC_PCER1 = PmcClockMask;
        TRNG_REGS->TRNG_CR = TRNG_CR_KEY_PASSWD | TRNG_CR_ENABLE_Msk;
    }

    etl::expected<uint32_t, Error> getValue() {
        if ((TRNG_REGS->TRNG_ISR & TRNG_ISR_DATRDY_Msk) == 0) {
            return etl::unexpected(Error::NOT_READY);
        }

        const uint32_t value = TRNG_REGS->TRNG_ODATA;
        static_cast<void>(TRNG_REGS->TRNG_ISR);

        return value;
    }

    void stop() {
        TRNG_REGS->TRNG_CR = TRNG_CR_KEY_PASSWD;
        PMC_REGS->PMC_PCDR1 = PmcClockMask;
    }
}
