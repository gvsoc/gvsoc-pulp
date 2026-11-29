// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <vp/itf/io.hpp>

namespace mxcore {

// The IO interface transfers ownership even on DENIED. A target can opt in
// to HCI req withdrawal by installing this callback while awaiting grant.
// Successful withdrawal releases ownership without grant/response callbacks.
// after_clock_edge=true preserves the last edge's grant/bank side effects
// before withdrawal. A target that has already accepted must return false
// and deliver its ordinary response; it clears the callback before grant.
class TcdmRequest : public vp::IoReq {
  public:
    using Withdraw = bool (*)(void *, vp::IoReq *, bool after_clock_edge);

    TcdmRequest() : vp::IoReq(0, nullptr, 0, false) {}

    void prepare() {
        vp::IoReq::prepare();
        set_withdraw_callback(nullptr, nullptr);
    }

    void set_withdraw_callback(Withdraw callback, void *context) {
        this->withdraw_callback = callback;
        this->withdraw_context = context;
    }

    bool try_withdraw(bool after_clock_edge) {
        if (!this->withdraw_callback ||
            !this->withdraw_callback(this->withdraw_context, this, after_clock_edge)) {
            return false;
        }
        set_withdraw_callback(nullptr, nullptr);
        return true;
    }

  private:
    Withdraw withdraw_callback = nullptr;
    void *withdraw_context = nullptr;
};

} // namespace mxcore
