/*
 * Copyright (C) 2026 ETH Zurich and University of Bologna
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Authors: Germain Haugou (germain.haugou@gmail.com)
 */

#include <algorithm>
#include <cstring>
#include <vp/vp.hpp>
#include "idma_obi_port_group.hpp"



// ---------------------------------------------------------------------------
// Port group
// ---------------------------------------------------------------------------

IdmaObiPortGroup::IdmaObiPortGroup(vp::Component *idma, std::string name, int nb_ports,
    int port_width, uint64_t addr_mask)
:   Block(idma, name),
    fsm_event(this, &IdmaObiPortGroup::fsm_handler),
    done_event(this, &IdmaObiPortGroup::done_handler),
    wait_event(this, &IdmaObiPortGroup::wait_handler),
    sig_addr(*this, "addr", 32, vp::SignalCommon::ResetKind::HighZ),
    sig_size(*this, "size", 8, vp::SignalCommon::ResetKind::HighZ),
    sig_grant_wait(*this, "grant_wait", 1, vp::SignalCommon::ResetKind::HighZ)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->nb_ports = nb_ports;
    this->port_width = port_width;
    this->addr_mask = addr_mask;

    this->sig_port.reserve(nb_ports);
    for (int i = 0; i < nb_ports; i++)
    {
        this->sig_port.emplace_back(*this, "port_" + std::to_string(i), 32,
            vp::SignalCommon::ResetKind::HighZ);
        vp::IoMaster *port = new vp::IoMaster(i, &IdmaObiPortGroup::retry_meth,
            &IdmaObiPortGroup::resp_meth);
        idma->new_master_port(name + "_" + std::to_string(i), port, this);
        this->ports.push_back(port);
        this->reqs.push_back(new vp::IoReq());
    }

    this->port_addr.resize(nb_ports);
    this->port_denied.resize(nb_ports);
    this->port_pending.resize(nb_ports);

    this->rr_next = 0;
    this->issuing = false;
    this->nb_pending_grants = 0;
    this->next_issue_cycle = 0;
}



static uint64_t obi_addr_mask(int addr_width)
{
    if (addr_width <= 0 || addr_width >= 64)
    {
        return ~(uint64_t)0;
    }
    return ((uint64_t)1 << addr_width) - 1;
}



IdmaObiPortGroup::IdmaObiPortGroup(vp::Component *idma, std::string name, int data_width,
    const IdmaObiConfig &cfg)
:   IdmaObiPortGroup(idma, name, data_width / cfg.port_width, cfg.port_width,
        obi_addr_mask(cfg.addr_width))
{
    if (cfg.port_width <= 0 || data_width % cfg.port_width != 0)
    {
        this->trace.fatal("idma_v3: the OBI port width (%ld) must divide the data width (%d)\n",
            cfg.port_width, data_width);
    }
}



void IdmaObiPortGroup::reset(bool active)
{
    if (active)
    {
        this->rr_next = 0;
        this->issuing = false;
        this->nb_pending_grants = 0;
        this->next_issue_cycle = 0;
        this->pending_done.clear();
        this->waiting = false;
        for (int i = 0; i < this->nb_ports; i++)
        {
            this->port_denied[i] = false;
            this->port_pending[i] = false;
        }
    }
}



void IdmaObiPortGroup::add_client(IdmaObiClient *client)
{
    this->clients.push_back(client);
}



void IdmaObiPortGroup::update()
{
    this->arbitrate();
}



void IdmaObiPortGroup::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    IdmaObiPortGroup *_this = (IdmaObiPortGroup *)__this;
    _this->arbitrate();
}



void IdmaObiPortGroup::arbitrate()
{
    int64_t cycles = this->clock.get_cycles();

    // One access at a time until all its ports are granted, and at most one
    // per cycle
    if (this->issuing)
    {
        return;
    }

    if (cycles < this->next_issue_cycle)
    {
        this->fsm_event.enqueue(this->next_issue_cycle - cycles);
        return;
    }

    int nb_clients = this->clients.size();
    for (int i = 0; i < nb_clients; i++)
    {
        int index = (this->rr_next + i) % nb_clients;
        IdmaObiClient *client = this->clients[index];
        if (client->obi_has_word())
        {
            this->rr_next = (index + 1) % nb_clients;
            client->obi_issue_word();
            return;
        }
    }
}



void IdmaObiPortGroup::send(IdmaObiClient *client, void *token, uint64_t addr, uint8_t *data,
    uint64_t size, bool is_write)
{
    int access_width = this->access_width();
    uint64_t base = addr & ~((uint64_t)access_width - 1);

    this->traces.assert(!this->issuing, "OBI access issued while another one is being granted");
    this->traces.assert(addr + size <= base + access_width,
        "OBI access crosses an access boundary (addr: 0x%lx, size: 0x%lx)", addr, size);

    this->trace.msg(vp::Trace::LEVEL_TRACE, "Issuing %s access (addr: 0x%lx, size: 0x%lx)\n",
        is_write ? "write" : "read", addr, size);

    this->issuing = true;
    this->in_send = true;
    this->current_addr = addr;
    this->current_size = size;
    this->current.client = client;
    this->current.token = token;
    this->current.done_cycle = this->clock.get_cycles();
    this->nb_pending_grants = 0;

    // Split the access over the ports: port i holds bytes [i*w, (i+1)*w) of
    // the aligned word, the access only touches the ports it covers
    for (int i = 0; i < this->nb_ports; i++)
    {
        uint64_t lo = std::max(addr, base + (uint64_t)i * this->port_width);
        uint64_t hi = std::min(addr + size, base + (uint64_t)(i + 1) * this->port_width);

        if (hi <= lo)
        {
            this->port_pending[i] = false;
            continue;
        }

        vp::IoReq *req = this->reqs[i];
        req->prepare();
        req->set_addr(lo & this->addr_mask);
        this->port_addr[i] = lo;
        req->set_size(hi - lo);
        req->set_is_write(is_write);
        req->set_data(data + (lo - addr));
        this->port_pending[i] = true;
        this->port_denied[i] = false;
        this->nb_pending_grants++;
    }

    for (int i = 0; i < this->nb_ports; i++)
    {
        if (!this->port_pending[i])
        {
            continue;
        }

        vp::IoReq *req = this->reqs[i];
        this->traces.declare_access(req->get_addr(), req->get_size(), is_write);
        vp::IoReqStatus status = this->ports[i]->req(req);
        if (status == vp::IO_REQ_DONE)
        {
            this->port_granted(i);
        }
        else if (status == vp::IO_REQ_DENIED)
        {
            // Bank conflict: the request is held, the crossbar calls retry()
            // once this port wins its election
            this->port_denied[i] = true;
        }
        // IO_REQ_GRANTED: the port is granted with its response (resp_meth).
        // This is a port split again downstream (e.g. a 64-bit port into
        // two 32-bit ones, the RTL lint_downconv), part of which waits for
        // its election: the RTL grants the port only once all its parts are,
        // and the splitter answers once the last one is.
    }

    this->in_send = false;
    if (this->issuing)
    {
        // Some ports wait for their grant, which normally comes later in this
        // cycle: the access only shows as waiting if it still is next cycle
        this->wait_event.enqueue(1);
    }
    else
    {
        this->sig_addr.set_and_release(addr);
        this->sig_size.set_and_release(size);
    }
}



void IdmaObiPortGroup::wait_handler(vp::Block *__this, vp::ClockEvent *event)
{
    IdmaObiPortGroup *_this = (IdmaObiPortGroup *)__this;
    if (!_this->issuing)
    {
        return;
    }
    _this->waiting = true;
    _this->sig_addr.set(_this->current_addr);
    _this->sig_size.set(_this->current_size);
    _this->sig_grant_wait.set(true);
    for (int i = 0; i < _this->nb_ports; i++)
    {
        if (_this->port_pending[i])
        {
            _this->sig_port[i].set(_this->port_addr[i]);
        }
    }
}



void IdmaObiPortGroup::port_granted(int id)
{
    vp::IoReq *req = this->reqs[id];

    if (req->get_resp_status() == vp::IO_RESP_INVALID)
    {
        this->trace.force_warning("Invalid access on OBI port (port: %d, addr: 0x%lx, "
            "size: 0x%lx)\n", id, req->get_addr(), req->get_size());
    }

    this->port_pending[id] = false;
    this->port_denied[id] = false;
    this->nb_pending_grants--;
    this->sig_port[id].set_and_release(this->port_addr[id]);

    // The word is valid once the slowest port has answered
    int64_t done_cycle = this->clock.get_cycles() + req->get_full_latency();
    if (done_cycle > this->current.done_cycle)
    {
        this->current.done_cycle = done_cycle;
    }

    if (this->nb_pending_grants == 0)
    {
        this->issuing = false;
        if (!this->in_send)
        {
            // The last port was granted on a retry
            this->sig_addr.set_and_release(this->current_addr);
            this->sig_size.set_and_release(this->current_size);
            if (this->waiting)
            {
                this->waiting = false;
                this->sig_grant_wait.release();
            }
        }
        this->next_issue_cycle = this->clock.get_cycles() + 1;
        this->pending_done.push_back(this->current);
        this->schedule_done();
        this->current.client->obi_word_granted(this->current.token);
        this->fsm_event.enqueue(1);
    }
}



void IdmaObiPortGroup::schedule_done()
{
    if (this->pending_done.size() > 0)
    {
        int64_t delay = this->pending_done.front().done_cycle - this->clock.get_cycles();
        if (delay < 0) delay = 0;
        this->done_event.enqueue(delay);
    }
}



void IdmaObiPortGroup::done_handler(vp::Block *__this, vp::ClockEvent *event)
{
    IdmaObiPortGroup *_this = (IdmaObiPortGroup *)__this;
    int64_t cycles = _this->clock.get_cycles();

    while (_this->pending_done.size() > 0 && _this->pending_done.front().done_cycle <= cycles)
    {
        Access access = _this->pending_done.front();
        _this->pending_done.pop_front();
        access.client->obi_word_done(access.token);
    }

    _this->schedule_done();
}



void IdmaObiPortGroup::retry_meth(vp::Block *__this, int id, vp::IoRetryChannel channel)
{
    IdmaObiPortGroup *_this = (IdmaObiPortGroup *)__this;

    if (!_this->port_denied[id])
    {
        return;
    }

    // The crossbar only forwards inline during its election: re-issue the
    // held request from here, in the same cycle
    vp::IoReqStatus status = _this->ports[id]->req(_this->reqs[id]);
    if (status == vp::IO_REQ_DONE)
    {
        _this->port_granted(id);
    }
    else if (status == vp::IO_REQ_GRANTED)
    {
        // Granted with its response, see send()
        _this->port_denied[id] = false;
    }
}



vp::IoRespAck IdmaObiPortGroup::resp_meth(vp::Block *__this, vp::IoReq *req, int id)
{
    IdmaObiPortGroup *_this = (IdmaObiPortGroup *)__this;
    // A port the interconnect accepted without answering inline (see send()):
    // it is granted now, its data valid after the latency of the response
    if (!_this->port_pending[id] || _this->port_denied[id])
    {
        _this->trace.fatal("OBI port group received an unexpected response (port: %d)\n", id);
    }
    _this->port_granted(id);
    return vp::IO_RESP_ACCEPTED;
}

