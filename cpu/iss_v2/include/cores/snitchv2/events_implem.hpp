// SPDX-FileCopyrightText: 2026 ETH Zurich and University of Bologna
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#pragma once

#include <cpu/iss_v2/include/iss.hpp>

// Only included with the SnitchV2Events module: cores derived from SnitchV2
// may replace it with their own events
inline void SnitchV2Events::event_retire_account(iss_insn_t *insn)
{
    this->retired_instr++;
    // The results of the offloaded instructions wait for a cycle without it
    if (insn->resource_latency == SNITCH_WRITES_REGFILE && insn->sb_out_reg_mask != 0)
    {
        this->iss.arch.ipu.write_port_used(this->iss.clock.get_cycles());
    }
}
