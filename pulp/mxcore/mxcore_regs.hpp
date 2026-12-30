#pragma once

#include "input_fmt.hpp"
#include "quantizer.hpp"

#include <array>
#include <cstdint>

namespace mxcore {

// Byte offsets within an MXCore MMIO context window.
enum RegisterOffset : uint32_t {
    TRIGGER     = 0x00,
    ACQUIRE     = 0x04,
    FINISHED    = 0x08,
    STATUS      = 0x0c,
    RUNNING     = 0x10,
    SOFT_CLEAR  = 0x14,
    SWEVT       = 0x1c,
    CONFIG_BASE = 0x20
};

// Word indices in reg_file.hwpe_params, matching mxcore_hwpe_package.sv.
// The MMIO byte offset of a configuration register is CONFIG_BASE + 4 * index.
enum ConfigRegister : unsigned {
    VECTOR_A_PTR           = 0,
    VECTORS_B_PTR          = 1,
    SCALE_A_PTR            = 2,
    SCALE_B_PTR            = 3,
    PRELOAD_BIAS_PTR       = 4,
    RESULT_PTR             = 5,
    RESULT_SCALE_PTR       = 6,
    GEMM_SIZE              = 7,
    CTRL_ENGINE            = 8,
    TILE_COUNTS            = 9,
    A_TILE_SIZE            = 10,
    B_TILE_SIZE            = 11,
    PRELOAD_TILE_SIZE      = 12,
    RESULT_TILE_SIZE       = 13,
    RESULT_SCALE_TILE_SIZE = 14,
    ITER_COUNT             = 15
};

inline constexpr unsigned NB_IO_REGS = ITER_COUNT + 1;
using ConfigBank = std::array<uint32_t, NB_IO_REGS>;

// Match the inclusive [MSB:LSB] and [N] selections to make the code more readable.
template <unsigned MSB, unsigned LSB>
constexpr uint32_t bits(uint32_t value) {
    static_assert(LSB <= MSB && MSB < 32, "Invalid MXCore register bit range");
    constexpr unsigned width = MSB - LSB + 1;
    constexpr uint32_t mask = UINT32_MAX >> (32 - width);
    return (value >> LSB) & mask;
}

template <unsigned N>
constexpr bool bit(uint32_t value) {
    return bits<N, N>(value) != 0;
}

struct GemmSize {
    unsigned m;
    unsigned k;
    unsigned n;
};

// Only M and N encode 1024 as zero.
constexpr GemmSize decode_gemm_size(uint32_t value) {
    const unsigned m = bits<9, 0>(value);
    const unsigned k = bits<21, 10>(value);
    const unsigned n = bits<31, 22>(value);
    return {m ? m : 1024, k, n ? n : 1024};
}

// The highest set bit in CTRL_ENGINE[24:21] selects the output format.
constexpr OutputFormat decode_output_format(uint32_t ctrl) {
    if (bit<24>(ctrl)) {
        return OutputFormat::BF16;
    }
    if (bit<23>(ctrl)) {
        return OutputFormat::E5M2;
    }
    if (bit<22>(ctrl)) {
        return OutputFormat::E4M3;
    }
    if (bit<21>(ctrl)) {
        return OutputFormat::E2M1;
    }
    return OutputFormat::FP32;
}

// Operation codes accepted by the GEMM path, matching fpnew_pkg::operation_e.
enum class Operation : uint8_t {
    SDOTP   = 19,
    MXDOTPF = 22
};

struct CtrlEngine {
    RoundingMode rnd_mode;
    Operation    op;
    InputFormat  src_fmt;
    bool         dst_fp32;
    bool         flush;
    OutputFormat output_format;
    bool         block_poison;
    bool         preload;
    bool         standalone;
    bool         standalone_input_bf16;
};

// Extract the fields used by MXCore. Only GEMM validates SRC_FMT and the FP operation.
constexpr CtrlEngine decode_ctrl_engine(uint32_t value) {
    CtrlEngine ctrl{};
    ctrl.rnd_mode = RoundingMode(bits<2, 0>(value));
    ctrl.op       = Operation(bits<7, 3>(value));
    ctrl.src_fmt  = InputFormat(bits<12, 9>(value));
    ctrl.dst_fp32 = bits<16, 13>(value) == 0; // FP32 accumulator, before output quantization.
    ctrl.flush    = bit<20>(value);

    ctrl.output_format         = decode_output_format(value);
    ctrl.block_poison          = bit<25>(value);
    ctrl.preload               = bit<26>(value);
    ctrl.standalone            = bit<27>(value);
    ctrl.standalone_input_bf16 = bit<28>(value);
    return ctrl;
}

struct TileCounts {
    unsigned a_row_tiles;
    unsigned b_col_tiles;
    unsigned inner_tiles;
    unsigned inner_blocks;
    unsigned sa_vec_per_block;
};

constexpr TileCounts decode_tile_counts(uint32_t value) {
    TileCounts counts{};
    counts.a_row_tiles      = bits<3, 0>(value);
    counts.b_col_tiles      = bits<8, 4>(value);
    counts.inner_tiles      = bits<15, 9>(value);
    counts.inner_blocks     = bits<22, 16>(value);
    counts.sa_vec_per_block = bits<28, 23>(value);
    return counts;
}

// Repacking uses the largest count representable in each TILE_COUNTS field.
inline constexpr TileCounts MaxTileCounts = decode_tile_counts(UINT32_MAX);

constexpr unsigned decode_iter_count(uint32_t value) {
    return bits<15, 0>(value);
}

} // namespace mxcore
