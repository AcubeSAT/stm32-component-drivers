#include "NandEcc.hpp"

#include <cstring>
#include <etl/algorithm.h>

namespace NandEcc {

    namespace {

        /**
         * @brief True if every byte of the span is ErasedByte.
         *
         * @details The scan compares 32-bit words rather than bytes because the
         *          cost is per loop iteration. Currently with the code in
         *          flash and no instruction cache every taken branch refetches
         *          the loop body so four times fewer iterations is close to
         *          four times less time. The word is assembled with memcpy because the
         *          span carries no alignment guarantee and a uint32_t* cast
         *          would violate both alignment and strict aliasing. The byte wise
         *          tail handles spans whose length is not a multiple of four
         *          (the 335-byte parity field).
         */
        bool areAllBytesErased(etl::span<const uint8_t> bytes) {
            static constexpr size_t WordBytes = sizeof(uint32_t);
            static constexpr uint32_t ErasedWord = 0xFFFFFFFFU;
            static_assert(ErasedByte == 0xFFU, "ErasedWord must be ErasedByte repeated");

            const uint8_t* cursor = bytes.data();
            const uint8_t* const end = cursor + bytes.size();

            for (; static_cast<size_t>(end - cursor) >= WordBytes; cursor += WordBytes) {
                uint32_t word = 0U;
                std::memcpy(&word, cursor, WordBytes);
                if (word != ErasedWord) {
                    return false;
                }
            }

            return etl::all_of(cursor, end, [](uint8_t byte) { return byte == ErasedByte; });
        }

        /**
         * @brief Find the version value with at least VersionAcceptanceThreshold identical copies.
         *
         * @return The majority value, or no value if no value reaches the threshold
         */
        etl::expected<uint8_t, EccError> findMajorityVersion(etl::span<const uint8_t, VersionCopyCount> version) {
            for (const uint8_t candidate : version) {
                const auto matches = static_cast<size_t>(etl::count(version.begin(), version.end(), candidate));

                if (matches >= VersionAcceptanceThreshold) {
                    return candidate;
                }
            }

            return etl::unexpected(EccError::CORRUPT);
        }

    } // namespace

    void computeParity([[maybe_unused]] etl::span<const uint8_t, DataBytesPerPage> data,
                       etl::span<uint8_t, ParityBytesPerPage> parity) {
        etl::fill(parity.begin(), parity.end(), ErasedByte);
    }

    etl::expected<CorrectionResult, EccError> correct(etl::span<uint8_t, DataBytesPerPage> data,
                                                      etl::span<const uint8_t, ParityBytesPerPage> parity,
                                                      etl::span<const uint8_t, VersionCopyCount> version) {
        if (areAllBytesErased(data) and areAllBytesErased(parity) and areAllBytesErased(version)) {
            return CorrectionResult{true, 0U};
        }

        const auto versionResult = findMajorityVersion(version);
        if (not versionResult.has_value()) {
            return etl::unexpected(versionResult.error());
        }

        if (versionResult.value() == SpareAreaLayoutVersion) {
            return CorrectionResult{false, 0U};
        }

        if (versionResult.value() == ErasedByte) {
            return etl::unexpected(EccError::CORRUPT);
        }

        return etl::unexpected(EccError::INCOMPATIBLE_LAYOUT);
    }

} // namespace NandEcc
