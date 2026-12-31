#pragma once

#include "input_fmt.hpp"

#include <climits>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mxcore {

// Functional dot-product unit. The owning GVSoC component/PE passes its configuration
// to the constructor; each instance keeps the same vector size for all operations.
class MXDotp {
  public:
    using DotpWide = __int128;

    static constexpr unsigned DotpFractionBits = InputFractionBits;
    static constexpr unsigned DotpFp32FractionBits = Fp32FractionBits;
    static constexpr unsigned DotpPrecisionBits = DotpFractionBits + 1;
    static constexpr unsigned DotpFp32PrecisionBits = DotpFp32FractionBits + 1;
    static constexpr unsigned DotpProductBits = 2 * DotpPrecisionBits + 1;
    static constexpr unsigned DotpAnchor = 34;
    static constexpr unsigned DotpIntegerBits = 32;
    static constexpr unsigned DotpProductShiftWidth = 1 + DotpIntegerBits + DotpAnchor;
    static constexpr int      DotpProductShiftOffset = DotpAnchor - 2 * DotpFractionBits;
    static constexpr int      DotpFp32Bias = Fp32Bias;
    static constexpr int      DotpScaleBias = 127;
    static constexpr unsigned DotpWideBits = sizeof(DotpWide) * CHAR_BIT;

    // Derived from vector_size using the same formulas as fpnew_mxdotp_multi.sv.
    // Callers configure vector_size; the other fields are computed by the constructor.
    struct Parameters {
        std::size_t vector_size;
        unsigned    vector_bits;
        unsigned    sum_width;
        unsigned    fixed_sum_width;
        unsigned    extended_sum_width;
        int         exponent_major_offset;
        int         max_acc_shift;
    };

    struct Inputs {
        explicit Inputs(std::size_t vector_size) : a(vector_size), b(vector_size) {
        }

        std::vector<uint8_t> a{};
        std::vector<uint8_t> b{};
        uint8_t              scale_a = DotpScaleBias; // Default scale exponent is zero.
        uint8_t              scale_b = DotpScaleBias;
        uint32_t             d_bits = 0; // Raw FP32 bits of input D.
    };

    struct LaneTrace {
        unsigned significand_a = 0;
        unsigned significand_b = 0;
        int      product_signed = 0; // significand_a * significand_b with sign

        int      exponent_a = 0;
        int      exponent_b = 0;
        unsigned shift_amount =
            0; // 34 - 2 * DotpFractionBits + (exponent_a + exponent_b) = 28 + (exponent_a + exponent_b)

        DotpWide shifted_product = 0; // product_signed << shift_amount
    };

    struct Result {
        explicit Result(std::size_t vector_size) : lanes(vector_size) {
        }

        std::vector<LaneTrace> lanes{};
        // for i_scale_adder
        int scale_exp_a = 0;
        int scale_exp_b = 0;
        int scale_sum = 0;
        int exponent_major = 0;        // scale_sum + parameters().exponent_major_offset
        int main_lsb_exponent = 0;     // scale_sum - 34
        int extended_lsb_exponent = 0; // scale_sum - 34 - 24

        // for i_accumulator_prep
        int32_t signed_integer_d = 0;
        int     accumulator_shift_amount = 0;

        // for i_accumulator_shift
        DotpWide accumulator_shifted = 0;
        uint32_t accumulator_remaining = 0;
        bool     accumulator_sticky = false;
        bool     result_is_accumulator_uncond = false;
        bool     result_is_accumulator_if_sop_zero = false;
        bool     result_is_accumulator = false;

        DotpWide sum_product = 0;
        bool     sum_product_is_zero = false;
        DotpWide sum_product_accumulator = 0;
        DotpWide sum_product_accumulator_extended = 0;

        // {is_special, NV, is_inf, inf_sign}。
        // When bit 3 is set, the function returns before arithmetic; its traces and flags
        // remain at their defaults. Select the special result using this verdict.
        uint8_t special_raw = 0;

        uint32_t d_bits = 0; // Original FP32 bits of D, preserved for bypass.
    };

    // Both dot-product paths return the rounded FP32 bits and exception flags.
    struct Fp32Result {
        uint32_t bits;
        uint8_t  status;
    };

    explicit MXDotp(std::size_t vector_size);

    const Parameters &parameters() const noexcept {
        return parameters_;
    }

    Inputs make_inputs() const {
        return Inputs(parameters_.vector_size);
    }

    Result compute(const Inputs &input, InputFormat format) const;

    // Round the intermediate result from compute() using this unit's accumulator width.
    Fp32Result round_fp32(const Result &r) const;

    // A repacked vector may span several scale blocks. Block g uses sa[g] and sb[g * sb_stride].
    // Add the FP32 accumulator and round once for the entire vector.
    Fp32Result flexible_dotp(const uint8_t *a, const uint8_t *b, unsigned block_bytes,
                             const uint8_t *sa, const uint8_t *sb, unsigned sb_stride,
                             InputFormat format, uint32_t accumulator) const;

  private:
    static Parameters make_parameters(std::size_t vector_size);
    Result            accumulate(Result result, const Inputs &input) const;
    Parameters        parameters_;
};

inline MXDotp::Fp32Result MXDotp::round_fp32(const Result &r) const {
    if (r.special_raw & 8) {
        return {(r.special_raw & 2) ? 0x7f800000u | ((r.special_raw & 1u) << 31) : 0x7fc00000u,
                uint8_t((r.special_raw & 4) ? FpStatus::NV : 0)};
    }

    if (r.result_is_accumulator) {
        return {r.d_bits, uint8_t(r.sum_product_is_zero ? 0 : FpStatus::NX)};
    }

    using U = unsigned __int128;
    constexpr unsigned precision = DotpFp32PrecisionBits;
    const unsigned     width = parameters_.extended_sum_width;
    const U            mask = (U(1) << width) - 1;

    const bool sign = r.sum_product_accumulator_extended < 0;
    U          magnitude = U(r.sum_product_accumulator_extended) & mask;

    if (sign) {
        // Negating a discarded nonzero tail borrows one unit from the retained magnitude.
        magnitude = ((~magnitude) + !r.accumulator_sticky) & mask;
    }

    unsigned leading = 0;

    if (magnitude) {
        for (U bit = U(1) << (width - 1); !(magnitude & bit); bit >>= 1) {
            ++leading;
        }
    }

    // Shift out the implicit leading one for normal results. For subnormals the exponent
    // limits the shift, leaving leading zeros in the fraction.
    const int      tentative = r.exponent_major - int(leading);
    const bool     normal = tentative > 0 && magnitude;
    const unsigned shift = normal ? leading + 1 : unsigned(r.exponent_major) & 511u;
    const U        window = shift >= width ? 0 : (magnitude << shift) & mask;
    const unsigned tail = width - precision;
    const uint32_t mantissa = uint32_t(window >> tail);

    // The low bit of mantissa is the guard bit. Round exact ties toward an even LSB.
    const bool overflow = normal && tentative >= 255;
    uint32_t   absolute = overflow ? 0x7f7fffffu : (normal ? unsigned(tentative) << 23 : 0) | (mantissa >> 1);
    const bool guard = (mantissa & 1) || overflow;
    const bool sticky = (window & ((U(1) << tail) - 1)) || r.accumulator_sticky || overflow;
    const bool inexact = guard || sticky;
    absolute += guard && (sticky || (absolute & 1));

    // Rounding the largest finite value up can also produce infinity.
    const bool overflow_after = (absolute >> 23) == 255;

    return {(uint32_t(sign) << 31) | absolute,
            uint8_t((inexact || overflow_after ? FpStatus::NX : 0) |
                    (overflow || overflow_after ? FpStatus::OF : 0) |
                    ((absolute >> 23) == 0 && inexact ? FpStatus::UF : 0))};
}

} // namespace mxcore
