// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#pragma once

#include <deque>
#include <vp/vp.hpp>
#include <cpu/iss_v2/include/types.hpp>
#include <cpu/iss_v2/include/cores/snitchv2/ipu_itf.hpp>

class Iss;

// Requests of a core not accepted by the unit yet (RTL offload cut, a spill
// register)
#define SNITCH_IPU_CUT_DEPTH 2

// Value of resource_latency of the instructions of the core which write their
// result when they are executed (the offloaded ones have their own)
#define SNITCH_WRITES_REGFILE 1000

/**
 * @brief Core side of the integer multiplications and divisions, and register
 * file write-back of the offloaded instructions.
 *
 * The Snitch core has no multiplier nor divider: it offloads these
 * instructions to a unit its cluster shares between the cores (RTL snitch_ipu
 * in the hive, see snitch_ipu.cpp) and goes on, only an instruction using the
 * result waits for it. The instruction is executed functionally at issue, its
 * destination stays pending until the result is back through the response
 * cut, in a cycle where no instruction of the core writes the register file.
 *
 * The requests the unit has not accepted yet hold the offload cut, where the
 * FP instructions and the SSR configurations issued behind them would wait:
 * the core stalls on them.
 *
 * Without unit bound, they are executed in one cycle.
 */
class SnitchIpuPort
{
public:
    SnitchIpuPort(Iss &iss);

    void start();
    void reset(bool active);

    // Stub handler of the multiplications and divisions
    template<bool fast>
    static iss_reg_t stub(Iss *iss, iss_insn_t *insn, iss_reg_t pc);

    // A request waits in the offload cut
    inline bool holds_cut(int64_t cycle)
    {
        // (accepted at best the cycle after its issue)
        return !this->cut.empty() && this->cut.front()->cycle < cycle - 1;
    }

    // Result of an offloaded instruction coming back this cycle: written to
    // the register file once through the response cut
    void result(InsnEntry *entry);

    // An instruction of the core writes the register file this cycle
    inline void write_port_used(int64_t cycle) { this->write_cycle = cycle; }

private:
    static void resp_sync(vp::Block *__this, SnitchIpuReq *req);
    static void release_handler(vp::Block *__this, vp::ClockEvent *event);
    static int div_iterations(uint32_t a, uint32_t b, bool is_signed);

    Iss &iss;
    vp::Trace trace;
    vp::WireMaster<SnitchIpuReq *> req_itf;
    vp::WireSlave<SnitchIpuReq *> resp_itf;
    // Requests the unit has not accepted yet
    std::deque<SnitchIpuReq *> cut;
    // Results in the response cut, waiting for the register file
    std::deque<InsnEntry *> results;
    vp::ClockEvent release_event;
    // Last cycle in which an instruction of the core wrote the register file
    int64_t write_cycle;
};
