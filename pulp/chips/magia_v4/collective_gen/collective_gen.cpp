// SPDX-FileCopyrightText: 2026 ETH Zurich and University of Bologna
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#include <string.h>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <vp/itf/wire.hpp>
#include <pulp/chips/magia_v4/collective_gen/collective_gen/collective_gen_config.hpp>

/*
 * Collective generator of a MAGIA tile (collective_gen.sv), on the narrow AXI
 * port of the tile towards the NoC.
 *
 * The RTL is combinational: a write whose address bits 31:28 are 0xB leaves
 * with them cleared and with AW user {collective_mask, collective_op}, the
 * values of the tile's collective registers; every other write has user 0,
 * the reads and the responses go through unchanged.
 *
 * Here too everything happens in the cycle of the request. Requests which are
 * not collectives go through as they are: their user bits are already 0, the
 * masters of the tile drive none. A collective beat is not ours to modify (the
 * user bytes of a request are its owner's, see io_v2.hpp "User bits"), so it
 * is sent as a copy drawn from a user pool, with the address and the user
 * bits of the collective and the same burst framing and initiator:
 *   - DENIED: the copy is freed and the master retries its beat, on the
 *     retry of the output, which goes through;
 *   - GRANTED: the NoC consumed and frees the copy, and we consume the
 *     master's beat, as a target;
 *   - DONE: the copy stays ours and is freed, its status goes to the beat.
 * The write acknowledgement of the burst comes back with the master's
 * initiator and goes through like any response.
 */

class CollectiveGen : public vp::Component
{
public:
    CollectiveGen(vp::ComponentConf &config);
    void reset(bool active) override;

private:
    CollectiveGenConfig cfg;

    static vp::IoReqStatus in_req(vp::Block *__this, vp::IoReq *req);
    static void in_resp_retry(vp::Block *__this, vp::IoRetryChannel channel);
    static vp::IoRespAck out_resp(vp::Block *__this, vp::IoReq *req);
    static void out_retry(vp::Block *__this, vp::IoRetryChannel channel);
    static void coll_mask_sync(vp::Block *__this, uint32_t value);
    static void coll_op_sync(vp::Block *__this, uint32_t value);

    // True if the request is a write of the collective window
    bool is_collective(vp::IoReq *req);
    // Send a collective write beat, as a copy carrying the user bits
    vp::IoReqStatus send_collective(vp::IoReq *req);

    vp::Trace trace;
    vp::IoSlave in{&CollectiveGen::in_req, &CollectiveGen::in_resp_retry};
    vp::IoMaster out{&CollectiveGen::out_retry, &CollectiveGen::out_resp};
    vp::WireSlave<uint32_t> coll_mask_itf;
    vp::WireSlave<uint32_t> coll_op_itf;

    // Pool of the collective copies: payload and byte strobes (2 x width)
    // and the user bytes
    vp::IoReqAllocator *allocator;
    // The collective registers
    uint32_t coll_mask;
    uint32_t coll_op;
};

CollectiveGen::CollectiveGen(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->new_slave_port("input", &this->in);
    this->new_master_port("output", &this->out);

    this->coll_mask_itf.set_sync_meth(&CollectiveGen::coll_mask_sync);
    this->new_slave_port("coll_mask", &this->coll_mask_itf);
    this->coll_op_itf.set_sync_meth(&CollectiveGen::coll_op_sync);
    this->new_slave_port("coll_op", &this->coll_op_itf);

    if (this->cfg.user_width * 8 < this->cfg.op_bits + 32 || this->cfg.user_width > 8)
    {
        this->trace.fatal("Invalid user width %d (op bits: %d)\n", this->cfg.user_width,
            this->cfg.op_bits);
    }
    this->allocator = vp::IoReqAllocator::get(2 * this->cfg.width, this->cfg.user_width);
}

void CollectiveGen::reset(bool active)
{
    if (active)
    {
        this->coll_mask = 0;
        this->coll_op = 0;
    }
}

void CollectiveGen::coll_mask_sync(vp::Block *__this, uint32_t value)
{
    CollectiveGen *_this = (CollectiveGen *)__this;
    _this->coll_mask = value;
}

void CollectiveGen::coll_op_sync(vp::Block *__this, uint32_t value)
{
    CollectiveGen *_this = (CollectiveGen *)__this;
    _this->coll_op = value & ((1 << _this->cfg.op_bits) - 1);
}

bool CollectiveGen::is_collective(vp::IoReq *req)
{
    return req->get_opcode() == vp::WRITE && req->get_data() != NULL &&
        ((req->get_addr() >> 28) & 0xF) == (uint64_t)this->cfg.window;
}

vp::IoReqStatus CollectiveGen::send_collective(vp::IoReq *req)
{
    this->traces.assert(req->allocator != nullptr,
        "collective write beat is not allocator-backed (req=%p)", req);
    this->traces.assert(req->get_size() <= (uint64_t)this->cfg.width,
        "collective write beat wider than the port (size: %ld)", req->get_size());

    vp::IoReq *copy = this->allocator->alloc();
    copy->prepare();
    copy->set_opcode(req->get_opcode());
    copy->set_addr(req->get_addr() & 0x0FFFFFFFULL);
    copy->set_size(req->get_size());
    memcpy(copy->get_data(), req->get_data(), req->get_size());
    if (req->get_strb() != NULL)
    {
        uint8_t *strb = copy->get_data() + this->cfg.width;
        memcpy(strb, req->get_strb(), req->get_size());
        copy->set_strb(strb);
    }
    copy->is_first = req->is_first;
    copy->is_last = req->is_last;
    copy->burst_id = req->burst_id;
    copy->initiator = req->initiator;

    // {collective_mask, collective_op}, least significant byte first. The
    // pool's user bytes are not cleared between allocations: write them all.
    uint64_t user = ((uint64_t)this->coll_mask << this->cfg.op_bits) | this->coll_op;
    uint8_t *user_bytes = copy->get_user();
    for (int i = 0; i < this->cfg.user_width; i++)
    {
        user_bytes[i] = (uint8_t)(user >> (8 * i));
    }

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Collective write (addr: 0x%lx, size: 0x%lx, "
        "mask: 0x%x, op: %d, first: %d, last: %d)\n", copy->get_addr(), copy->get_size(),
        this->coll_mask, this->coll_op, copy->is_first, copy->is_last);

    vp::IoReqStatus status = this->out.req(copy);

    if (status == vp::IO_REQ_DENIED)
    {
        copy->free();
    }
    else if (status == vp::IO_REQ_GRANTED)
    {
        // The NoC owns the copy, the master's beat was consumed here
        req->free();
    }
    else
    {
        req->set_resp_status(copy->get_resp_status());
        req->set_latency(copy->get_latency());
        req->set_duration(copy->get_duration());
        copy->free();
    }

    return status;
}

vp::IoReqStatus CollectiveGen::in_req(vp::Block *__this, vp::IoReq *req)
{
    CollectiveGen *_this = (CollectiveGen *)__this;

    if (_this->is_collective(req))
    {
        return _this->send_collective(req);
    }

    return _this->out.req(req);
}

void CollectiveGen::in_resp_retry(vp::Block *__this, vp::IoRetryChannel channel)
{
    CollectiveGen *_this = (CollectiveGen *)__this;
    if (_this->out.is_resp_retry_bound())
    {
        _this->out.resp_retry(channel);
    }
}

vp::IoRespAck CollectiveGen::out_resp(vp::Block *__this, vp::IoReq *req)
{
    CollectiveGen *_this = (CollectiveGen *)__this;
    return _this->in.resp(req);
}

void CollectiveGen::out_retry(vp::Block *__this, vp::IoRetryChannel channel)
{
    CollectiveGen *_this = (CollectiveGen *)__this;
    _this->in.retry(channel);
}

extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new CollectiveGen(config);
}
