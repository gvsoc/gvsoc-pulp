// SPDX-FileCopyrightText: 2026 Fondazione Chips-IT
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Lorenzo Zuolo, Fondazione Chips-IT (lorenzo.zuolo@chips.it)

#include <cstring>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <pulp/chips/magia_common/obi_atop_resolver/obi_atop_resolver/obi_atop_resolver_config.hpp>

/*
 * RTL obi_atop_resolver (pulp-platform/obi), with LrScEnable and NumTxns 1,
 * in front of a memory port which only reads and writes.
 *
 * An AMO granted at cycle a sends a read to the memory at a. Its data go
 * back to the master with the read response (a + 1 on a 1-cycle memory),
 * the result is written back the cycle after (WriteBackAMO, RegisterAmo),
 * and the resolver takes a new request the cycle after that write is
 * granted. Without RegisterAmo the write goes out with the read response.
 *
 * LR is a read which takes the reservation (one for the whole port), SC a
 * write if the reservation is on that address, else a read; the SC answers
 * 0 on success and 1 on failure and ends the reservation, as does a write
 * or an AMO to the reserved address.
 *
 * Unlike the RTL, the masters are not told apart (the RTL compares the OBI
 * aid): the identity of a master does not reach the resolver across the
 * NoC. So an LR always takes the reservation, and a write of the reserving
 * master itself ends it. Of two masters racing on the same address, one SC
 * still wins and the other fails.
 */

class ObiAtopResolver : public vp::Component
{
public:
    ObiAtopResolver(vp::ComponentConf &config);
    void reset(bool active) override;

private:
    ObiAtopResolverConfig cfg;

    static vp::IoReqStatus in_req(vp::Block *__this, vp::IoReq *req);
    static void out_retry(vp::Block *__this, vp::IoRetryChannel channel);
    static vp::IoRespAck out_resp(vp::Block *__this, vp::IoReq *req);
    static void fsm_handler(vp::Block *__this, vp::ClockEvent *event);

    vp::IoReqStatus forward(vp::IoReq *req);
    vp::IoReqStatus start_amo(vp::IoReq *req);
    void send_write_back();
    void check_reservation(vp::IoReq *req);

    vp::Trace trace;
    vp::IoSlave in{&ObiAtopResolver::in_req};
    vp::IoMaster out{&ObiAtopResolver::out_retry, &ObiAtopResolver::out_resp};
    vp::ClockEvent *fsm_event;

    // Busy from the AMO read to the cycle after its write-back
    bool busy = false;
    // Cycle of the write-back, then of the return to idle
    int64_t wb_cycle = -1;
    int64_t idle_cycle = -1;
    bool wb_sent = false;
    // The master was denied and waits for a retry
    bool in_denied = false;
    // The memory denied a request: a master's (forwarded) or the write-back
    bool out_denied = false;

    // Read and write-back of the AMO, with their data
    vp::IoReq amo_req;
    uint8_t amo_data[8];
    uint64_t amo_addr = 0;
    int amo_size = 0;
    uint64_t amo_result = 0;

    struct {
        bool valid;
        uint64_t addr;
    } reservation;
};

ObiAtopResolver::ObiAtopResolver(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);
    this->new_slave_port("input", &this->in);
    this->new_master_port("output", &this->out);
    this->fsm_event = this->event_new(&ObiAtopResolver::fsm_handler);
}

void ObiAtopResolver::reset(bool active)
{
    if (active)
    {
        this->busy = false;
        this->wb_cycle = -1;
        this->idle_cycle = -1;
        this->wb_sent = false;
        this->in_denied = false;
        this->out_denied = false;
        this->reservation.valid = false;
    }
}

static inline int64_t sign_extend(uint64_t value, int size)
{
    int bits = size * 8;
    if (bits >= 64)
    {
        return (int64_t)value;
    }
    uint64_t mask = 1ULL << (bits - 1);
    value &= (1ULL << bits) - 1;
    return (int64_t)((value ^ mask) - mask);
}

// A write, or an AMO, to the reserved address
void ObiAtopResolver::check_reservation(vp::IoReq *req)
{
    vp::IoReqOpcode op = req->get_opcode();
    if (this->reservation.valid && req->get_addr() == this->reservation.addr &&
        op != vp::IoReqOpcode::READ && op != vp::IoReqOpcode::LR &&
        op != vp::IoReqOpcode::SC)
    {
        this->trace.msg(vp::Trace::LEVEL_TRACE, "Reservation ended (addr: 0x%lx, opcode: %d)\n",
            req->get_addr(), (int)op);
        this->reservation.valid = false;
    }
}

// Sends a master's request to the memory as it is
vp::IoReqStatus ObiAtopResolver::forward(vp::IoReq *req)
{
    vp::IoReqStatus status = this->out.req(req);
    if (status == vp::IO_REQ_DENIED)
    {
        this->out_denied = true;
        this->in_denied = true;
    }
    return status;
}

vp::IoReqStatus ObiAtopResolver::in_req(vp::Block *__this, vp::IoReq *req)
{
    ObiAtopResolver *_this = (ObiAtopResolver *)__this;
    vp::IoReqOpcode op = req->get_opcode();

    if (_this->busy || _this->out_denied)
    {
        _this->in_denied = true;
        return vp::IO_REQ_DENIED;
    }

    if (op == vp::IoReqOpcode::READ || op == vp::IoReqOpcode::WRITE)
    {
        if (op == vp::IoReqOpcode::WRITE)
        {
            _this->check_reservation(req);
        }
        return _this->forward(req);
    }

    if (op == vp::IoReqOpcode::LR || op == vp::IoReqOpcode::SC)
    {
        // The memory side rewrites the address of the request it takes
        uint64_t addr = req->get_addr();
        bool sc = op == vp::IoReqOpcode::SC;
        bool success = false;
        if (sc)
        {
            success = _this->reservation.valid && _this->reservation.addr == addr;
        }

        // LR reads into the result, SC writes its operand or, when it fails,
        // reads into a scratch buffer
        uint8_t *data = req->get_data();
        uint8_t scratch[8];
        req->set_opcode(sc && success ? vp::IoReqOpcode::WRITE : vp::IoReqOpcode::READ);
        if (!sc)
        {
            req->set_data(req->get_second_data());
        }
        else if (!success)
        {
            req->set_data(scratch);
        }
        vp::IoReqStatus status = _this->forward(req);
        req->set_opcode(op);
        req->set_data(data);
        if (status == vp::IO_REQ_DENIED)
        {
            return status;
        }
        vp_assert_always(status == vp::IO_REQ_DONE, &_this->trace,
            "Memory answered LR/SC asynchronously\n");

        if (!sc)
        {
            _this->reservation.valid = true;
            _this->reservation.addr = addr;
        }
        _this->trace.msg(vp::Trace::LEVEL_TRACE, "%s (addr: 0x%lx, success: %d)\n",
            sc ? "SC" : "LR", addr, success);
        if (sc)
        {
            _this->reservation.valid = false;
            uint64_t result = success ? 0 : 1;
            if (req->get_second_data() != NULL)
            {
                memcpy(req->get_second_data(), &result, req->get_size());
            }
        }
        return status;
    }

    _this->check_reservation(req);
    return _this->start_amo(req);
}

// AMO: read now, answer the master with the read data, write back after
vp::IoReqStatus ObiAtopResolver::start_amo(vp::IoReq *req)
{
    int size = req->get_size();
    vp::IoReq *rd = &this->amo_req;
    rd->prepare();
    rd->initiator = req->initiator;
    rd->set_addr(req->get_addr());
    rd->set_size(size);
    rd->set_opcode(vp::IoReqOpcode::READ);
    rd->set_data(this->amo_data);
    rd->is_first = true;
    rd->is_last = true;

    vp::IoReqStatus status = this->out.req(rd);
    if (status == vp::IO_REQ_DENIED)
    {
        this->out_denied = true;
        this->in_denied = true;
        return status;
    }
    vp_assert_always(status == vp::IO_REQ_DONE, &this->trace,
        "Memory answered an AMO read asynchronously\n");

    uint64_t prev = 0, operand = 0;
    memcpy(&prev, this->amo_data, size);
    memcpy(&operand, req->get_data(), size);
    int64_t sprev = sign_extend(prev, size);
    int64_t sop = sign_extend(operand, size);
    uint64_t mask = size >= 8 ? ~0ULL : (1ULL << (size * 8)) - 1;
    uint64_t uprev = prev & mask, uop = operand & mask;
    uint64_t result = 0;
    switch (req->get_opcode())
    {
        case vp::IoReqOpcode::SWAP: result = operand; break;
        case vp::IoReqOpcode::ADD:  result = prev + operand; break;
        case vp::IoReqOpcode::XOR:  result = prev ^ operand; break;
        case vp::IoReqOpcode::AND:  result = prev & operand; break;
        case vp::IoReqOpcode::OR:   result = prev | operand; break;
        case vp::IoReqOpcode::MIN:  result = sprev < sop ? prev : operand; break;
        case vp::IoReqOpcode::MAX:  result = sprev > sop ? prev : operand; break;
        case vp::IoReqOpcode::MINU: result = uprev < uop ? prev : operand; break;
        case vp::IoReqOpcode::MAXU: result = uprev > uop ? prev : operand; break;
        default:
            this->trace.force_warning("Unsupported atomic opcode %d\n", (int)req->get_opcode());
            break;
    }
    if (req->get_second_data() != NULL)
    {
        memcpy(req->get_second_data(), &prev, size);
    }

    int64_t latency = rd->get_full_latency();
    req->inc_latency(latency);

    this->busy = true;
    this->wb_sent = false;
    this->amo_addr = req->get_addr();
    this->amo_size = size;
    this->amo_result = result;
    this->wb_cycle = this->clock.get_cycles() + latency + (this->cfg.register_amo ? 1 : 0);
    this->idle_cycle = -1;
    this->event_enqueue(this->fsm_event, this->wb_cycle - this->clock.get_cycles());

    this->trace.msg(vp::Trace::LEVEL_TRACE, "AMO (addr: 0x%lx, opcode: %d, old: 0x%lx, "
        "new: 0x%lx, write-back at %ld)\n", this->amo_addr, (int)req->get_opcode(), prev,
        result, this->wb_cycle);

    return vp::IO_REQ_DONE;
}

void ObiAtopResolver::send_write_back()
{
    vp::IoReq *wr = &this->amo_req;
    wr->prepare();
    wr->set_addr(this->amo_addr);
    wr->set_size(this->amo_size);
    wr->set_opcode(vp::IoReqOpcode::WRITE);
    memcpy(this->amo_data, &this->amo_result, this->amo_size);
    wr->set_data(this->amo_data);
    wr->is_first = true;
    wr->is_last = true;

    vp::IoReqStatus status = this->out.req(wr);
    if (status == vp::IO_REQ_DENIED)
    {
        this->out_denied = true;
        return;
    }
    this->wb_sent = true;
    // Back to Idle the cycle after the write is granted
    this->idle_cycle = this->clock.get_cycles() + 1;
    this->event_enqueue(this->fsm_event, 1);
}

void ObiAtopResolver::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    ObiAtopResolver *_this = (ObiAtopResolver *)__this;
    int64_t now = _this->clock.get_cycles();

    if (_this->busy && !_this->wb_sent && now >= _this->wb_cycle && !_this->out_denied)
    {
        _this->send_write_back();
        return;
    }

    if (_this->busy && _this->wb_sent && now >= _this->idle_cycle)
    {
        _this->busy = false;
        if (_this->in_denied)
        {
            _this->in_denied = false;
            _this->in.retry();
        }
    }
}

void ObiAtopResolver::out_retry(vp::Block *__this, vp::IoRetryChannel channel)
{
    ObiAtopResolver *_this = (ObiAtopResolver *)__this;
    if (!_this->out_denied)
    {
        return;
    }
    _this->out_denied = false;

    if (_this->busy && !_this->wb_sent)
    {
        // The write-back was denied: send it again inside the retry
        _this->send_write_back();
        return;
    }

    if (_this->in_denied)
    {
        _this->in_denied = false;
        _this->in.retry(channel);
    }
}

vp::IoRespAck ObiAtopResolver::out_resp(vp::Block *__this, vp::IoReq *req)
{
    ObiAtopResolver *_this = (ObiAtopResolver *)__this;
    // A forwarded read or write answered later
    return _this->in.resp(req);
}

extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new ObiAtopResolver(config);
}
