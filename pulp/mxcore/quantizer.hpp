#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace mxcore {

// Each MX output block has one E8M0 scale, even when only partially filled.
inline constexpr unsigned OutputBlockSize = 32; // elements
inline constexpr unsigned ScaleWidth = 8;       // bits

constexpr std::size_t output_block_count(std::size_t elements) {
    return elements / OutputBlockSize + (elements % OutputBlockSize != 0);
}

// A partial final byte still occupies one byte in storage.
constexpr std::size_t packed_bytes(std::size_t bits) {
    return (bits + 7) / 8;
}

enum class OutputFormat : uint8_t {
    FP32,
    E5M2,
    E2M1,
    BF16,
    E4M3
};

unsigned output_bits(OutputFormat format);
bool output_has_scale(OutputFormat format);
uint16_t quantize_bf16(uint32_t value);

struct QuantizedBlock {
    std::vector<uint8_t> data;
    uint8_t scale;
};

// Port of block_scale and the SAT E5M2/E4M3/E2M1 RTL quantizers, including poison.
QuantizedBlock quantize_block(const std::array<uint32_t, OutputBlockSize> &block,
                              OutputFormat format, bool enable_poison);

struct QuantizedRow {
    std::vector<uint8_t> data;
    std::vector<uint8_t> scales;
};

// Convert one FP32 row to BF16 or MX. Only MX produces scales.
QuantizedRow quantize_row(const std::vector<uint32_t> &row, OutputFormat format, bool enable_poison);

} // namespace mxcore
