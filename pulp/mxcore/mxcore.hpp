// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <vp/itf/io.hpp>

namespace mxcore {

// Shared layout selection for the model and its MMIO testbench.
// The original lane arrays are retained wherever the RTL can represent the
// geometry. Wider/narrower vectors and short scale replays use byte queues.
// This is derived from the existing configuration, never a user mode/flag.
inline bool needs_repacking(unsigned vs, unsigned npe, unsigned reuse, unsigned bandwidth,
                            unsigned m, unsigned k, unsigned n, unsigned input_bits,
                            unsigned result_bits, bool preload, bool standalone,
                            unsigned c_bits) {
    if (vs > 32 || npe < 32 || npe > 512 || reuse > 512 || bandwidth < vs ||
        m == 1024 || n == 1024 || (input_bits == 4 && !standalone && vs != 32)) return true;
    const uint64_t ar = m / reuse, bc = n / npe;
    const unsigned block = input_bits == 4 ? 64 : 32;
    const unsigned elements = vs * 8 / input_bits;
    const unsigned kb = (k + block - 1) / block;
    const uint64_t sarow = uint64_t(reuse) * kb, samat = uint64_t(m) * kb, sbmat = uint64_t(n) * kb;
    if (ar > 15 || bc > 31 || k / vs > 127 || kb > 127 || samat % 4 || sbmat % 4) return true;
    if (uint64_t(m) * n * result_bits / 8 % bandwidth ||
        ((preload || standalone) && uint64_t(m) * n * c_bits / 8 % bandwidth)) return true;
    if (preload && npe * 4 < bandwidth) return true;
    if (result_bits <= 8 && (bandwidth < npe / 32 ||
        (uint64_t(m) * n / 32 >= bandwidth && uint64_t(m) * n / 32 % bandwidth))) return true;
    if (standalone) return false;
    return uint64_t(reuse) * k * input_bits / 8 % bandwidth ||
        uint64_t(n) * k * input_bits / 8 % bandwidth || (sbmat >= bandwidth && sbmat % bandwidth) ||
        (reuse > bandwidth && ar != 1) ||
        (reuse <= bandwidth && sarow % bandwidth && (bc > 1 || samat > bandwidth)) ||
        (sbmat < bandwidth && uint64_t(kb) * bc * ar != 1) ||
        (k % block && !(k < block && ar == 1 && bc == 1)) ||
        uint64_t(k / elements) * reuse > 65535;
}

// A memory target can install a withdrawal callback while awaiting grant.
// Keep this interface shared so the TB uses the model's actual request type.
class TcdmRequest : public vp::IoReq {
  public:
    using Withdraw = bool (*)(void *, vp::IoReq *, bool after_clock_edge);

    TcdmRequest();
    void prepare();
    bool try_withdraw(bool after_clock_edge);

    void set_withdraw_callback(Withdraw callback, void *context) {
        this->withdraw_callback = callback;
        this->withdraw_context = context;
    }

  private:
    Withdraw withdraw_callback = nullptr;
    void *withdraw_context = nullptr;
};

} // namespace mxcore
