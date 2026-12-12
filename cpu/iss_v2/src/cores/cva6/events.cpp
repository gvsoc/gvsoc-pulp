// SPDX-FileCopyrightText: 2026 ETH Zurich and University of Bologna
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#include <cpu/iss_v2/include/iss.hpp>

Cva6Events::Cva6Events(Iss &iss)
: Events(iss), release_event(&iss, &Cva6Events::release_handler)
{
}

void Cva6Events::reset(bool active)
{
    Events::reset(active);
    if (active)
    {
        this->branch_taken = false;
        this->pending.clear();
        this->pending_regs = 0;
        this->unit_cycles = 0;
        this->flu_free = 0;
        this->fdivsqrt_free = 0;
        this->fpu_free = 0;
        this->long_commit = 0;
    }
}

void Cva6Events::schedule_release()
{
    if (this->pending.empty())
    {
        return;
    }
    int64_t first = INT64_MAX;
    for (PendingResult &result : this->pending)
    {
        first = std::min(first, result.done);
    }
    int64_t delay = first - this->iss.clock.get_cycles();
    this->release_event.enqueue(delay > 0 ? delay : 1);
}

void Cva6Events::release_handler(vp::Block *__this, vp::ClockEvent *event)
{
    Iss *iss = (Iss *)__this;
    Cva6Events *_this = &iss->timing;
    int64_t now = iss->clock.get_cycles();

    auto &pending = _this->pending;
    for (auto it = pending.begin(); it != pending.end();)
    {
        if (it->done <= now)
        {
            iss->regfile.sb_reg_invalid_clear_mask(it->reg_mask);
            _this->pending_regs &= ~it->reg_mask;
            it = pending.erase(it);
        }
        else
        {
            it++;
        }
    }
    _this->schedule_release();
}
