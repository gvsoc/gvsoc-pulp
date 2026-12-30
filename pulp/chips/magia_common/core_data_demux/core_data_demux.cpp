// SPDX-FileCopyrightText: 2026 Fondazione Chips-IT
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Lorenzo Zuolo, Fondazione Chips-IT (lorenzo.zuolo@chips.it)

#include <deque>
#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <pulp/chips/magia_common/core_data_demux/core_data_demux/core_data_demux_config.hpp>

/*
 * Ordering rules of the MAGIA core_data_demux (hw/tile/core_data_demux.sv),
 * in front of the router which decodes the addresses:
 *
 * - an atomic goes to the OBI output (DefaultSlv, where the AMO resolver
 *   is), once every earlier access is answered (drained);
 * - after an atomic, the next TCDM access (BypassSlv) is redirected to the
 *   OBI output too, as the resolver answers before its write-back;
 * - atomics, redirected accesses and accesses to the serializing range
 *   (SerialSlv) hold the later accesses until they are answered.
 *
 * The core keeps at most 2 accesses in flight, as MaxTrans. An access is
 * answered at the cycle of its response: issue cycle plus latency for a
 * synchronous one, the response for an asynchronous one.
 */

class CoreDataDemux : public vp::Component
{
public:
    CoreDataDemux(vp::ComponentConf &config);
    void reset(bool active) override;

private:
    CoreDataDemuxConfig cfg;

    static vp::IoReqStatus in_req(vp::Block *__this, vp::IoReq *req);
    static void out_retry(vp::Block *__this, int id, vp::IoRetryChannel channel);
    static vp::IoRespAck out_resp(vp::Block *__this, vp::IoReq *req, int id);
    static void fsm_handler(vp::Block *__this, vp::ClockEvent *event);

    bool in_range(uint64_t addr, uint64_t base, uint64_t size)
    {
        return size != 0 && addr >= base && addr - base < size;
    }
    bool is_tcdm(uint64_t addr)
    {
        return this->in_range(addr, this->cfg.tcdm0_base, this->cfg.tcdm0_size) ||
            this->in_range(addr, this->cfg.tcdm1_base, this->cfg.tcdm1_size);
    }
    void drop_answered(int64_t now);
    bool drained(int64_t now);
    void wake(int64_t now);

    enum { OUT_DEMUX = 0, OUT_OBI = 1, NB_OUT = 2 };
    static constexpr int64_t PENDING = INT64_MAX;

    vp::Trace trace;
    vp::IoSlave in{&CoreDataDemux::in_req};
    vp::IoMaster out[NB_OUT] = {
        vp::IoMaster(OUT_DEMUX, &CoreDataDemux::out_retry, &CoreDataDemux::out_resp),
        vp::IoMaster(OUT_OBI, &CoreDataDemux::out_retry, &CoreDataDemux::out_resp),
    };
    vp::ClockEvent *fsm_event;

    // Accesses in flight, oldest first, with the cycle of their response
    struct Access {
        vp::IoReq *req;
        int64_t answered;
        bool serial;
    };
    std::deque<Access> in_flight;
    // An AMO write-back may still be pending (amo_shadow)
    bool amo_shadow = false;
    // The core was denied by the ordering rules and waits for a retry
    bool in_denied = false;
    // An output denied the access, the core waits for its retry
    bool out_denied[NB_OUT] = {false, false};
};

CoreDataDemux::CoreDataDemux(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);
    this->new_slave_port("input", &this->in);
    this->new_master_port("demux", &this->out[OUT_DEMUX]);
    this->new_master_port("obi", &this->out[OUT_OBI]);
    this->fsm_event = this->event_new(&CoreDataDemux::fsm_handler);
}

void CoreDataDemux::reset(bool active)
{
    if (active)
    {
        this->in_flight.clear();
        this->amo_shadow = false;
        this->in_denied = false;
        this->out_denied[OUT_DEMUX] = false;
        this->out_denied[OUT_OBI] = false;
    }
}

void CoreDataDemux::drop_answered(int64_t now)
{
    while (!this->in_flight.empty() && this->in_flight.front().answered <= now)
    {
        this->in_flight.pop_front();
    }
}

bool CoreDataDemux::drained(int64_t now)
{
    for (Access &access : this->in_flight)
    {
        if (access.answered > now)
        {
            return false;
        }
    }
    return true;
}

vp::IoReqStatus CoreDataDemux::in_req(vp::Block *__this, vp::IoReq *req)
{
    CoreDataDemux *_this = (CoreDataDemux *)__this;
    int64_t now = _this->clock.get_cycles();
    vp::IoReqOpcode op = req->get_opcode();
    bool atomic = op != vp::IoReqOpcode::READ && op != vp::IoReqOpcode::WRITE;
    bool tcdm = _this->is_tcdm(req->get_addr());
    bool redirect = !atomic && _this->amo_shadow && tcdm;
    bool serial = atomic || redirect ||
        _this->in_range(req->get_addr(), _this->cfg.serial_base, _this->cfg.serial_size);

    _this->drop_answered(now);

    // The newest access serializes, or an atomic waits for the earlier ones
    bool serial_pending = !_this->in_flight.empty() && _this->in_flight.back().serial &&
        _this->in_flight.back().answered > now;
    if (serial_pending || (atomic && !_this->drained(now)))
    {
        _this->in_denied = true;
        _this->wake(now);
        return vp::IO_REQ_DENIED;
    }

    int out = (atomic || redirect) ? OUT_OBI : OUT_DEMUX;
    vp::IoReqStatus status = _this->out[out].req(req);
    if (status == vp::IO_REQ_DENIED)
    {
        _this->out_denied[out] = true;
        return status;
    }

    int64_t answered = status == vp::IO_REQ_DONE ? now + req->get_full_latency() : PENDING;
    _this->in_flight.push_back(Access{req, answered, serial});
    if (atomic)
    {
        _this->amo_shadow = true;
    }
    else if (redirect)
    {
        _this->amo_shadow = false;
    }

    _this->trace.msg(vp::Trace::LEVEL_TRACE, "Access (addr: 0x%lx, opcode: %d, output: %s, "
        "serial: %d, answered: %ld)\n", req->get_addr(), (int)op,
        out == OUT_OBI ? "obi" : "demux", serial, answered == PENDING ? -1 : answered);
    return status;
}

// Retries the core at the cycle the access it waits for is answered
void CoreDataDemux::wake(int64_t now)
{
    int64_t first = PENDING;
    for (Access &access : this->in_flight)
    {
        if (access.answered > now && access.answered < first)
        {
            first = access.answered;
        }
    }
    if (first != PENDING && !this->fsm_event->is_enqueued())
    {
        this->event_enqueue(this->fsm_event, first - now);
    }
}

void CoreDataDemux::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    CoreDataDemux *_this = (CoreDataDemux *)__this;
    if (_this->in_denied)
    {
        _this->in_denied = false;
        _this->in.retry();
    }
}

void CoreDataDemux::out_retry(vp::Block *__this, int id, vp::IoRetryChannel channel)
{
    CoreDataDemux *_this = (CoreDataDemux *)__this;
    if (_this->out_denied[id])
    {
        _this->out_denied[id] = false;
        _this->in.retry(channel);
    }
}

vp::IoRespAck CoreDataDemux::out_resp(vp::Block *__this, vp::IoReq *req, int id)
{
    CoreDataDemux *_this = (CoreDataDemux *)__this;
    int64_t now = _this->clock.get_cycles();
    for (Access &access : _this->in_flight)
    {
        if (access.req == req && access.answered == PENDING)
        {
            access.answered = now;
            break;
        }
    }
    vp::IoRespAck ack = _this->in.resp(req);
    if (_this->in_denied)
    {
        _this->in_denied = false;
        _this->in.retry();
    }
    return ack;
}

extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new CoreDataDemux(config);
}
