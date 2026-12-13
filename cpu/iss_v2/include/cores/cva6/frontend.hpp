// SPDX-FileCopyrightText: 2026 ETH Zurich and University of Bologna
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#pragma once

#include <vector>
#include <vp/vp.hpp>
#include <cpu/iss_v2/include/types.hpp>
#include <cpu/iss_v2/include/prefetch/prefetch_single_line.hpp>

// CVA6 frontend timing: fetch bandwidth, branch prediction and the instruction queue, on top
// of the single-line prefetcher which still provides the opcodes and the fetch-port latency.
//
// The RTL frontend (core/frontend/frontend.sv) fetches one 32-bit word per cycle and predicts
// the control flow of that word in the same cycle, from a BHT (bht.sv), a BTB (btb.sv) and a
// RAS (ras.sv). A predicted taken control flow kills the fetch already in flight, which costs
// one bubble; a mispredict is resolved by the branch unit in execute and refetches from
// there. Fetched instructions wait in the instruction queue (instr_queue.sv), so fetch runs
// ahead of a stalled back end and hides its bubbles while the queue has room: it holds 8
// instructions, of which at most 2 predicted control flows (the address FIFO).
//
// The model keeps a timeline of fetched words: fetch(pc) computes when the word(s) of the
// instruction at pc are fetched and holds the instruction until then, retire() is told about
// every dispatched instruction, checks its outcome against what the predictors say and
// decides where and when fetch continues. The predictors are looked up and updated at
// dispatch, which is when the RTL resolves the branch.
//
// After a mispredict the frontend went on along the predicted path until the branch unit
// resolved the control flow. With the I$ probe and fill ports bound, retire() replays that
// wrong path: its returns pop the RAS, its calls push it, and its I$ misses delay the right
// path when the redirect kills them, since a killed miss holds the I$ until its refill
// returns.
class Cva6Frontend : public PrefetchSingleLine
{
public:
    Cva6Frontend(Iss &iss);

    void reset(bool active);

    // Same contract as PrefetchSingleLine::fetch: false holds the instruction at pc this cycle
    bool fetch(iss_reg_t pc);

    // Called for every dispatched instruction, once its handler has run (the next pc is in
    // exec.current_insn)
    void retire(iss_insn_t *insn);

private:
    struct BhtEntry
    {
        bool valid;
        uint8_t counter;
    };

    struct BtbEntry
    {
        bool valid;
        iss_reg_t target;
    };

    struct RasEntry
    {
        bool valid;
        iss_reg_t ra;
    };

    enum CfType
    {
        CF_NONE,
        CF_BRANCH,
        CF_JUMP,
        CF_JALR,
        CF_RETURN,
    };

    // Control-flow class of an opcode, as instr_scan.sv sees it. is_call tells if the return
    // address goes to the RAS.
    static CfType classify(iss_opcode_t opcode, int size, bool &is_call);

    // Immediate of a branch or jump, as instr_scan.sv extracts it
    static int64_t cf_imm(iss_opcode_t opcode, int size);

    // Computes when the instruction at pc is fetched and what is predicted after it
    void fetch_compute(iss_reg_t pc);

    // Earliest cycle the word holding the next instruction can be fetched, given the
    // instruction queue occupancy
    int64_t queue_bound();
    int64_t queue_cf_bound(int64_t cycle, bool is_cf);

    // Invalidates the BHT, BTB and RAS entries (flush_bp_i)
    void predictors_flush();
    void ras_push(iss_reg_t ra);
    RasEntry ras_pop();

    // Fetch on the path predicted after a mispredicted control flow, from the instruction at
    // pc, in the word fetched at cycle (word is the last word fetched), until kill_cycle.
    // The predictors are read as fetch reads them, and the RAS updated, as on the RTL. An I$
    // miss stops the frontend until its refill returns: if this is before the redirect the
    // line is filled and the frontend goes on, else the redirect kills the miss and the I$
    // stays busy until the refill returns, without filling the line (cva6_icache.sv,
    // KILL_MISS). Returns the cycle the I$ is free again, or -1 if no miss was killed.
    int64_t wrong_path_fetch(iss_reg_t pc, iss_reg_t word, int64_t cycle, int64_t kill_cycle);
    // Reads the 2 bytes of code at pc through the I$ probe, without any side effect: 1 if they
    // are there, after latency cycles; 0 if they miss the I$, whose refill takes latency
    // cycles; -1 if this cannot be known (no probe, no translation without a walk)
    int probe_half(iss_reg_t pc, uint16_t &half, int64_t &latency);
    // Fills the I$ line of pc, as a refill already completed (cache_v4 fill port)
    void fill_line(iss_reg_t pc);

#ifdef CONFIG_GVSOC_ISS_LSU_V2
    static vp::IoRespAck probe_response(vp::Block *__this, vp::IoReq *req)
    {
        return vp::IO_RESP_ACCEPTED;
    }
    static void probe_retry(vp::Block *__this, vp::IoRetryChannel channel) {}
    // Probe of the I$ (cache_v4 probe port), for the fetches on a mispredicted path; without
    // it they are not modelled
    vp::IoMaster probe_itf{&Cva6Frontend::probe_retry, &Cva6Frontend::probe_response};
    vp::IoReq probe_req;
    vp::IoMaster fill_itf{&Cva6Frontend::probe_retry, &Cva6Frontend::probe_response};
    vp::IoReq fill_req;
#endif

    inline int bht_index(iss_reg_t pc) { return (pc >> 1) & (this->bht.size() - 1); }
    inline int btb_index(iss_reg_t pc) { return (pc >> 1) & (this->btb.size() - 1); }

    Iss &iss;
    vp::Trace trace;

    std::vector<BhtEntry> bht;
    std::vector<BtbEntry> btb;
    std::vector<RasEntry> ras;

    // Address of the last fetched word and the cycle it was fetched
    iss_reg_t word_addr;
    int64_t word_cycle;
    // Fetch restarts at a new address (taken prediction, mispredict, trap): the first word of
    // the new stream is fetched at redirect_cycle
    bool redirect;
    int64_t redirect_cycle;
    // Address the frontend fetches next. Any other pc is a redirect it was not told about
    // (trap, xret, flush), fetched from the cycle it is asked for.
    iss_reg_t expected_pc;

    // Instruction whose fetch time and prediction have been computed and which is waiting
    // for dispatch
    bool pending;
    iss_reg_t pending_pc;
    int pending_size;
    int64_t pending_cycle;
    CfType pending_cf;
    // The prediction made at fetch: bp_valid is a predicted taken control flow, which costs a
    // bubble and takes an address FIFO entry
    bool pending_bp_valid;
    iss_reg_t pending_target;

    // Dispatch cycles of the last instructions, and cycles the last predicted control flows
    // left the instruction queue for decode, to bound how far fetch runs ahead
    std::vector<int64_t> dispatch_cycles;
    uint64_t nb_dispatched;
    std::vector<int64_t> cf_pop_cycles;
    uint64_t nb_cf_dispatched;
    // Dispatch cycle of the last instruction
    int64_t last_dispatch;
    // Cycle the last predicted control flow was ready to issue
    int64_t last_cf_cycle;

    // Configuration, see Cva6Config
    int queue_depth;
    int queue_cf_depth;
    int queue_restart;
    int queue_cf_restart;
    int mispredict_penalty;
    int wrong_path_kill;
    int wrong_path_restart;

    // Statistics
    uint64_t nb_branches;
    uint64_t nb_mispredicts;
    uint64_t nb_wrong_path_misses;
};
