// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <vp/itf/io.hpp>

namespace mxcore {

inline constexpr unsigned DefaultInputBlockBytes = 32;

inline constexpr bool valid_input_block_bytes(unsigned bytes) {
    return bytes >= 2 && bytes <= 1024 && !(bytes & (bytes - 1));
}

// A memory target can install a withdrawal callback while awaiting grant.
// Keep this interface shared so the TB uses the model's actual request type.
class TcdmRequest : public vp::IoReq {
  public:
    using Withdraw = bool (*)(void *, vp::IoReq *, bool after_clock_edge);

    TcdmRequest();
    void prepare(bool byte_addressed);
    bool is_byte_addressed() const { return byte_addressed; }
    bool try_withdraw(bool after_clock_edge);

    void set_withdraw_callback(Withdraw callback, void *context) {
        this->withdraw_callback = callback;
        this->withdraw_context = context;
    }

  private:
    bool byte_addressed = false;
    Withdraw withdraw_callback = nullptr;
    void *withdraw_context = nullptr;
};

} // namespace mxcore
