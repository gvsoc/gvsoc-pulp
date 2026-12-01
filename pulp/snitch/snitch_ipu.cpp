// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

// Integer multiplier and divider of a Snitch cluster, shared by its cores
// (RTL snitch_ipu, behind the stream arbiter of snitch_hive).
//
// One request is accepted per cycle, elected by a round-robin arbiter which
// locks on the elected one until it is accepted: a division waiting for the
// divider blocks the multiplications of the other cores. The multiplier is
// pipelined, with a result the cycle after. The serial divider executes one
// division at a time, its iterations depend on the operands. Both share one
// response port.

#include <deque>
#include <vector>
#include <vp/vp.hpp>
#include <cpu/iss_v2/include/cores/snitchv2/ipu_itf.hpp>
#include <pulp/snitch/snitch_ipu/snitch_ipu_config.hpp>

class SnitchIpu : public vp::Component
{
public:
    SnitchIpu(vp::ComponentConf &config);

    void reset(bool active) override;

private:
    static void req_sync(vp::Block *__this, SnitchIpuReq *req, int id);
    static void fsm_handler(vp::Block *__this, vp::ClockEvent *event);
    // Request elected this cycle, -1 if there is none
    int arbitrate(int64_t cycle);
    // Round-robin pointer after the grant of an input (rr_arb_tree)
    int next_rr(uint32_t reqs, int rr);

    SnitchIpuConfig cfg;
    vp::Trace trace;
    vp::ClockEvent fsm_event;
    std::vector<vp::WireSlave<SnitchIpuReq *>> req_itf;
    std::vector<vp::WireMaster<SnitchIpuReq *>> resp_itf;

    std::vector<std::deque<SnitchIpuReq *>> queues;
    // Arbiter: round-robin pointer, input it is locked on (-1 if none) and
    // requests it was elected among
    int rr;
    int locked;
    uint32_t rr_reqs;
    // Result of the multiplier
    SnitchIpuReq *mul;
    int mul_core;
    // Division in the divider, and cycle from which its result is there
    SnitchIpuReq *div;
    int div_core;
    int64_t div_cycle;
    // Round-robin pointer of the response port (0: multiplier, 1: divider)
    int out_rr;
};

SnitchIpu::SnitchIpu(vp::ComponentConf &config)
: vp::Component(config, this->cfg), fsm_event(this, &SnitchIpu::fsm_handler)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    int nb_cores = this->cfg.nb_cores;
    this->req_itf.resize(nb_cores);
    this->resp_itf.resize(nb_cores);
    this->queues.resize(nb_cores);
    for (int i = 0; i < nb_cores; i++)
    {
        this->req_itf[i].set_sync_meth_muxed(&SnitchIpu::req_sync, i);
        this->new_slave_port("req_" + std::to_string(i), &this->req_itf[i]);
        this->new_master_port("resp_" + std::to_string(i), &this->resp_itf[i]);
    }
}

void SnitchIpu::reset(bool active)
{
    if (active)
    {
        for (auto &queue: this->queues) queue.clear();
        this->rr = 0;
        this->locked = -1;
        this->mul = NULL;
        this->div = NULL;
        this->out_rr = 0;
        this->fsm_event.cancel();
    }
}

void SnitchIpu::req_sync(vp::Block *__this, SnitchIpuReq *req, int id)
{
    SnitchIpu *_this = (SnitchIpu *)__this;
    _this->queues[id].push_back(req);
    // The request goes through the offload cut of the core
    _this->fsm_event.enqueue(1);
}

int SnitchIpu::next_rr(uint32_t reqs, int rr)
{
    uint32_t upper = reqs & ~((2U << rr) - 1);
    return __builtin_ctz(upper ? upper : reqs);
}

int SnitchIpu::arbitrate(int64_t cycle)
{
    if (this->locked != -1) return this->locked;

    int nb = this->cfg.nb_cores;
    uint32_t reqs = 0;
    for (int i = 0; i < nb; i++)
    {
        // (a request of this cycle is still in the offload cut)
        if (!this->queues[i].empty() && this->queues[i].front()->cycle < cycle) reqs |= 1U << i;
    }
    if (reqs == 0) return -1;

    // Tree of 2-input nodes: the right one if it is alone, or on the bit of
    // the pointer of the level
    int levels = 0;
    while ((1 << levels) < nb) levels++;
    int lo = 0;
    for (int bit = levels - 1; bit >= 0; bit--)
    {
        uint32_t half = (1U << (1 << bit)) - 1;
        bool left = (reqs >> lo) & half;
        bool right = (reqs >> (lo + (1 << bit))) & half;
        if (!left || (right && ((this->rr >> bit) & 1))) lo += 1 << bit;
    }

    this->locked = lo;
    this->rr_reqs = reqs;
    return lo;
}

void SnitchIpu::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    SnitchIpu *_this = (SnitchIpu *)__this;
    int64_t cycle = _this->clock.get_cycles();

    bool div_idle = _this->div == NULL;

    // One result goes out
    bool div_valid = _this->div && _this->div_cycle <= cycle;
    if (_this->mul || div_valid)
    {
        uint32_t valid = (_this->mul ? 1 : 0) | (div_valid ? 2 : 0);
        bool out_div = !_this->mul || (div_valid && _this->out_rr);
        _this->out_rr = _this->next_rr(valid, _this->out_rr);
        if (out_div)
        {
            SnitchIpuReq *req = _this->div;
            _this->div = NULL;
            _this->resp_itf[_this->div_core].sync(req);
        }
        else
        {
            SnitchIpuReq *req = _this->mul;
            _this->mul = NULL;
            _this->resp_itf[_this->mul_core].sync(req);
        }
    }

    // One request is accepted
    int id = _this->arbitrate(cycle);
    if (id != -1)
    {
        SnitchIpuReq *req = _this->queues[id].front();
        if (req->is_div ? div_idle : _this->mul == NULL)
        {
            _this->rr = _this->next_rr(_this->rr_reqs, _this->rr);
            _this->locked = -1;
            _this->queues[id].pop_front();
            req->accepted = true;
            if (req->is_div)
            {
                _this->div = req;
                _this->div_core = id;
                _this->div_cycle = cycle + (req->iterations < 0 ? 1 : req->iterations + 2);
            }
            else
            {
                _this->mul = req;
                _this->mul_core = id;
            }
            _this->trace.msg(vp::Trace::LEVEL_TRACE, "Accepted request (core: %d, is_div: %d, "
                "iterations: %d)\n", id, req->is_div, req->iterations);
            _this->resp_itf[id].sync(req);
        }
    }

    // Next cycle, or directly the end of the division if it is alone
    bool waiting = false;
    for (auto &queue: _this->queues) waiting |= !queue.empty();
    if (waiting || _this->mul)
    {
        _this->fsm_event.enqueue(1);
    }
    else if (_this->div)
    {
        _this->fsm_event.enqueue(_this->div_cycle > cycle ? _this->div_cycle - cycle : 1);
    }
}

extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new SnitchIpu(config);
}
