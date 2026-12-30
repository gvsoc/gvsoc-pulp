/*
 * Copyright (C) 2026 Fondazione Chips-IT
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
 * Authors: Lorenzo Zuolo, Chips-IT (lorenzo.zuolo@chips.it)
 */

#include <vp/vp.hpp>
#include <vp/itf/io_v2.hpp>
#include <pulp/chips/magia_v4/coll_page_remap/coll_page_remap/coll_page_remap_config.hpp>

/*
 * Remap of the collective page of a MAGIA tile, on the narrow port from the
 * NoC (i_coll_page_modify_address of magia_isle.sv).
 *
 * A request, step by step:
 *   1. in_req() takes a beat from the NoC.
 *   2. A write to the collective page of the tile (the destination of a
 *      collective, a multicast copy or the result of a reduction) gets the
 *      address where it lands, in the top of the L1 of the tile. Every other
 *      beat keeps its address.
 *   3. The beat goes to the AXI x-bar of the tile in the same cycle (the RTL
 *      axi_modify_address is combinational). A denied beat gets its address
 *      back, so that the NoC re-sends it as it was.
 * The responses and the retries go through unchanged.
 */

class CollPageRemap : public vp::Component
{
public:
    CollPageRemap(vp::ComponentConf &config);

private:
    // Called by the NoC: a beat towards the tile
    static vp::IoReqStatus in_req(vp::Block *__this, vp::IoReq *req);
    // Called by the NoC: it can take a response again
    static void in_resp_retry(vp::Block *__this, vp::IoRetryChannel channel);
    // Called by the AXI x-bar: a response towards the NoC
    static vp::IoRespAck out_resp(vp::Block *__this, vp::IoReq *req);
    // Called by the AXI x-bar: it can take a beat again
    static void out_retry(vp::Block *__this, vp::IoRetryChannel channel);

    CollPageRemapConfig cfg;
    vp::Trace trace;
    vp::IoSlave in{&CollPageRemap::in_req, &CollPageRemap::in_resp_retry};
    vp::IoMaster out{&CollPageRemap::out_retry, &CollPageRemap::out_resp};
};

CollPageRemap::CollPageRemap(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);

    this->new_slave_port("input", &this->in);
    this->new_master_port("output", &this->out);
}

vp::IoReqStatus CollPageRemap::in_req(vp::Block *__this, vp::IoReq *req)
{
    CollPageRemap *_this = (CollPageRemap *)__this;
    uint64_t addr = req->get_addr();
    uint64_t offset = addr - _this->cfg.page_base;
    bool page_write = req->get_opcode() == vp::WRITE && addr >= (uint64_t)_this->cfg.page_base &&
        offset < (uint64_t)_this->cfg.page_size;

    if (!page_write)
    {
        return _this->out.req(req);
    }

    _this->trace.msg(vp::Trace::LEVEL_TRACE, "Collective page write (addr: 0x%lx -> 0x%lx)\n",
        addr, _this->cfg.l1_base + offset);
    req->set_addr(_this->cfg.l1_base + offset);
    vp::IoReqStatus status = _this->out.req(req);
    if (status == vp::IO_REQ_DENIED)
    {
        req->set_addr(addr);
    }
    return status;
}

void CollPageRemap::in_resp_retry(vp::Block *__this, vp::IoRetryChannel channel)
{
    CollPageRemap *_this = (CollPageRemap *)__this;
    if (_this->out.is_resp_retry_bound())
    {
        _this->out.resp_retry(channel);
    }
}

vp::IoRespAck CollPageRemap::out_resp(vp::Block *__this, vp::IoReq *req)
{
    CollPageRemap *_this = (CollPageRemap *)__this;
    return _this->in.resp(req);
}

void CollPageRemap::out_retry(vp::Block *__this, vp::IoRetryChannel channel)
{
    CollPageRemap *_this = (CollPageRemap *)__this;
    _this->in.retry(channel);
}

extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new CollPageRemap(config);
}
