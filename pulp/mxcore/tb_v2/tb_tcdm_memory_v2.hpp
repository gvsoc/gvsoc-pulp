// SPDX-License-Identifier: Apache-2.0
// MXCore io_v2 testbench banked TCDM helpers.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <vector>

namespace mxcore::tb {

inline constexpr unsigned BankBytes = 4;
inline constexpr unsigned BankCount = 16;
inline constexpr unsigned BeatBytes = BankBytes * BankCount;
inline constexpr uint32_t AllBankGrants = (1u << BankCount) - 1;

struct MemoryBeat {
    uint64_t address = 0;
    unsigned size = 0;
    bool write = false;
    uint64_t write_strobes = ~uint64_t(0);
    bool byte_addressed = false; // Flexible mode permits byte-aligned tail/replay transfers.
    std::array<uint8_t, BeatBytes> data{};

    uint64_t word_address() const { return byte_addressed ? address : address & ~uint64_t(BankBytes - 1); }

    bool valid(std::size_t memory_size) const {
        const uint64_t base = word_address();
        return size && size <= BeatBytes && base <= memory_size && BeatBytes <= memory_size - base;
    }

    uint8_t byte_enable(unsigned bank) const {
        const unsigned first = bank * BankBytes;
        const unsigned count = first < size ? std::min(BankBytes, size - first) : 0;
        return uint8_t((1u << count) - 1) & uint8_t(write_strobes >> first);
    }

    // mxcore_hwpe_wrap broadcasts req to all 16 ports and ANDs their grants.
    // A partially granted beat remains asserted: writes may repeat on a bank.
    bool accept(std::vector<uint8_t> &memory, uint32_t grants) {
        const uint64_t base = word_address();
        for (unsigned bank = 0; bank < BankCount; ++bank) {
            if (!(grants & (1u << bank))) continue;
            const uint8_t enables = byte_enable(bank);
            for (unsigned byte = 0; byte < BankBytes; ++byte) {
                const unsigned offset = bank * BankBytes + byte;
                if (write) {
                    if (enables & (1u << byte)) memory[base + offset] = data[offset];
                } else {
                    data[offset] = memory[base + offset];
                }
            }
        }
        return (grants & AllBankGrants) == AllBankGrants;
    }
};

class BankGrantSampler {
public:
    BankGrantSampler(uint32_t seed, double probability) : engine(seed), stall_probability(probability) {}

    uint32_t sample(int64_t cycle) {
        // Draw once per bank per cycle, as in tb_dummy_memory. Advance through
        // idle cycles when the next request asks for a mask.
        while (sampled_cycle < cycle) {
            grants = 0;
            for (unsigned bank = 0; bank < BankCount; ++bank) {
                const double sample = double(draw(engine)) / 1000.0;
                if (sample >= stall_probability) grants |= 1u << bank;
            }
            ++sampled_cycle;
        }
        return grants;
    }

private:
    std::mt19937 engine;
    std::uniform_int_distribution<unsigned> draw{0, 1000};
    double stall_probability;
    int64_t sampled_cycle = -1;
    uint32_t grants = AllBankGrants;
};

} // namespace mxcore::tb
