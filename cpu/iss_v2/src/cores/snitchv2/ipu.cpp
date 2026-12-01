// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#include <string.h>
#include "cpu/iss_v2/include/iss.hpp"

SnitchIpuPort::SnitchIpuPort(Iss &iss)
: iss(iss), release_event(&iss, &SnitchIpuPort::release_handler)
{
    iss.traces.new_trace("ipu", &this->trace, vp::DEBUG);
    iss.new_master_port("ipu_req", &this->req_itf);
    this->resp_itf.set_sync_meth(&SnitchIpuPort::resp_sync);
    iss.new_slave_port("ipu_resp", &this->resp_itf, (vp::Block *)this);
}

void SnitchIpuPort::start()
{
    // The decoder table is shared by all the cores, so this is idempotent
    if (!this->req_itf.is_bound()) return;

    for (const char *name: {"mul", "mulh", "mulhsu", "mulhu", "div", "divu", "rem", "remu"})
    {
        iss_decoder_item_t *item = this->iss.decode.get_insn(name);
        if (item != NULL)
        {
            item->u.insn.stub_handler = &SnitchIpuPort::stub<false>;
            item->u.insn.stub_fast_handler = &SnitchIpuPort::stub<true>;
            item->u.insn.resource_latency = 0;
        }
    }
}

void SnitchIpuPort::reset(bool active)
{
    if (active)
    {
        // The unit drops its requests on reset
        for (SnitchIpuReq *req: this->cut) delete req;
        for (SnitchIpuReq *req: this->results) delete req;
        this->cut.clear();
        this->results.clear();
        this->release_event.cancel();
        this->write_cycle = -1;
    }
}

int SnitchIpuPort::div_iterations(uint32_t a, uint32_t b, bool is_signed)
{
    // RTL snitch_serial_divider: the operands are aligned on their leading
    // one, negative ones on their complement
    uint32_t lzc_a_in = is_signed && (int32_t)a < 0 ? ~a << 1 : a;
    uint32_t lzc_b_in = is_signed && (int32_t)b < 0 ? ~b : b;
    if (lzc_b_in == 0) return 32;
    int shift = __builtin_clz(lzc_b_in) - (lzc_a_in == 0 ? 32 : __builtin_clz(lzc_a_in));
    return shift < 0 ? -1 : shift;
}

template<bool fast>
iss_reg_t SnitchIpuPort::stub(Iss *iss, iss_insn_t *insn, iss_reg_t pc)
{
    SnitchIpuPort *_this = &iss->arch.ipu;
    int64_t cycle = iss->clock.get_cycles();

    if (_this->cut.size() >= SNITCH_IPU_CUT_DEPTH)
    {
        _this->trace.msg(vp::Trace::LEVEL_TRACE, "Offload stalled (pc: 0x%lx)\n", pc);
        iss->exec.insn_stall();
        return pc;
    }

    // The handler may overwrite the operands
    const char *label = insn->decoder_item->u.insn.label;
    uint32_t a = REG_GET(0), b = REG_GET(1);

    iss_reg_t next_pc = iss_stub_handler<fast>(insn)(iss, insn, pc);

    SnitchIpuReq *req = new SnitchIpuReq();
    req->is_div = label[0] != 'm';
    req->iterations = 0;
    if (req->is_div)
    {
        req->iterations = div_iterations(a, b, label[strlen(label) - 1] != 'u');
    }
    req->cycle = cycle;
    req->accepted = false;
    req->entry = NULL;

    if (iss->arch.copift_redirect && insn->out_regs[0] == 31)
    {
        // The result goes to the I2F queue, no register waits for it
        iss->arch.i2f.back().ready = cycle + (req->is_div ? req->iterations + 5 : 4);
    }
    else
    {
        req->entry = iss->exec.insn_hold(insn);
#ifdef VP_TRACE_ACTIVE
        if (!iss->trace.insn_trace.get_active())
        {
            req->entry->trace = NULL;
        }
#else
        req->entry->trace = NULL;
#endif
    }

    _this->trace.msg(vp::Trace::LEVEL_TRACE, "Offloaded instruction (pc: 0x%lx, is_div: %d, "
        "iterations: %d)\n", pc, req->is_div, req->iterations);

    _this->cut.push_back(req);
    _this->req_itf.sync(req);

    return next_pc;
}

void SnitchIpuPort::resp_sync(vp::Block *__this, SnitchIpuReq *req)
{
    SnitchIpuPort *_this = (SnitchIpuPort *)__this;

    // Accepted by the unit, in order
    if (!_this->cut.empty() && _this->cut.front() == req)
    {
        _this->cut.pop_front();
        return;
    }

    // Result, at the core the next cycle (offload response cut)
    if (req->entry == NULL)
    {
        delete req;
        return;
    }
    _this->results.push_back(req);
    _this->release_event.enqueue(1);
}

void SnitchIpuPort::release_handler(vp::Block *__this, vp::ClockEvent *event)
{
    Iss *iss = (Iss *)__this;
    SnitchIpuPort *_this = &iss->arch.ipu;

    // After the core in the cycle: the register is readable the next one
    if (_this->write_cycle != iss->clock.get_cycles())
    {
        SnitchIpuReq *req = _this->results.front();
        _this->results.pop_front();
        _this->trace.msg(vp::Trace::LEVEL_TRACE, "Result written back\n");
        iss->exec.insn_terminate(req->entry);
        delete req;
    }
    if (!_this->results.empty())
    {
        _this->release_event.enqueue(1);
    }
}
