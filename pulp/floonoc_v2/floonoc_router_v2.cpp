/*
 * Copyright (C) 2020 GreenWaves Technologies, SAS, ETH Zurich and
 *                    University of Bologna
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

#include <algorithm>
#include <string.h>
#include <vp/vp.hpp>
#include "floonoc_v2.hpp"
#include "floonoc_router_v2.hpp"

RouterV2::RouterV2(vp::ComponentConf &config)
    : vp::Component(config, this->cfg),
      fsm_event(this, &RouterV2::fsm_handler),
      signal_req(*this, "req", 64, vp::SignalCommon::ResetKind::HighZ),
      signal_req_size(*this, "req_size", 64, vp::SignalCommon::ResetKind::HighZ),
      signal_req_is_write(*this, "req_is_write", 1, vp::SignalCommon::ResetKind::HighZ)
{
    this->traces.new_trace("trace", &trace, vp::DEBUG);

    if (strcmp(this->cfg.route_algo, "xy") == 0)
    {
        this->xy_routing = true;
    }
    else if (strcmp(this->cfg.route_algo, "id_table") == 0)
    {
        this->xy_routing = false;
    }
    else
    {
        this->trace.fatal("Unknown routing algorithm: %s\n", this->cfg.route_algo);
    }

    this->nb_ports = this->cfg.ports_count;
    if (this->xy_routing && this->nb_ports != DIR_NB)
    {
        this->trace.fatal("XY routing needs %d ports, got %d\n", DIR_NB, this->nb_ports);
    }

    for (int i = 0; i < this->nb_ports; i++)
    {
        const FloonocRouterPortV2 &port = this->cfg.ports[i];

        this->input_stages.push_back(port.stages);
        this->queue_capacity.push_back(this->cfg.queue_size + port.stages);

        this->input_queues.push_back(new vp::Queue(this, "input_queue_" + std::to_string(i),
            &this->fsm_event));
        this->output_queues.push_back(new vp::Queue(this, "output_queue_" + std::to_string(i),
            &this->fsm_event));

        this->input_ports.emplace_back(new FloonocLinkSlave(i, &RouterV2::link_req));
        this->output_ports.emplace_back(new FloonocLinkMaster(i, &RouterV2::link_unstall));
        this->new_slave_port(std::string("input_") + port.name, this->input_ports[i].get());
        this->new_master_port(std::string("output_") + port.name, this->output_ports[i].get());

        this->stalled_queues.emplace_back(new vp::Signal<bool>(*this,
            std::string("stalled_queue_") + port.name, 1));

        this->unstall_cycle.push_back(-1);
        this->arbiters.push_back(OutputArbiter());
    }

    this->scratch_output_full.resize(this->nb_ports);
    this->scratch_head_outputs.resize(this->nb_ports);
    this->scratch_collect.resize(this->nb_ports);
    this->scratch_valid_in.resize(this->nb_ports);
    this->scratch_reduced.resize(this->nb_ports);
    this->scratch_sequential.resize(this->nb_ports);
    this->past_handshakes.resize(this->nb_ports);

    // The reduction unit is one more input of the arbiters (the RTL
    // LocalNumInputs), only with XY routing (collectives).
    this->red_input = this->nb_ports;
    this->arb_inputs = this->nb_ports + (this->xy_routing ? 1 : 0);

    // The arbiters keep their request vectors as 32-bit masks
    if (this->arb_inputs > 32)
    {
        this->trace.fatal("At most 31 ports, got %d\n", this->nb_ports);
    }
    while ((1 << this->arb_levels) < this->arb_inputs)
    {
        this->arb_levels++;
    }

    for (size_t i = 0; i < this->cfg.routes_count; i++)
    {
        const FloonocRouteV2 &route = this->cfg.routes[i];
        if (route.dest < 0 || route.port < 0 || route.port >= this->nb_ports)
        {
            this->trace.fatal("Invalid route (dest: %d, port: %d)\n", (int)route.dest,
                (int)route.port);
        }
        if (route.dest >= (int64_t)this->routing_table.size())
        {
            this->routing_table.resize(route.dest + 1, -1);
        }
        this->routing_table[route.dest] = route.port;
    }
}

RouterV2::~RouterV2()
{
    for (vp::Queue *queue : this->input_queues)
    {
        delete queue;
    }
    for (vp::Queue *queue : this->output_queues)
    {
        delete queue;
    }
}

bool RouterV2::link_req(vp::Block *__this, FloonocReqV2 *req, int queue_index)
{
    RouterV2 *_this = (RouterV2 *)__this;

    _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Handle request (req: %p, base: 0x%x, size: 0x%x, queue: %d)\n",
        req, req->get_addr(), req->get_size(), queue_index);

    _this->signal_req.set_and_release(req->initiator_addr);
    _this->signal_req_size.set_and_release(req->get_size());
    _this->signal_req_is_write.set_and_release(req->get_is_write());

    _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Pushed request to input queue (req: %p, queue: %d)\n",
        req, queue_index);

    // One cycle through the router input, plus the link pipeline stages.
    vp::Queue *queue = _this->input_queues[queue_index];
    queue->push_back(req, _this->input_stages[queue_index]);

    return queue->size() >= _this->queue_capacity[queue_index];
}

void RouterV2::fsm_handler(vp::Block *__this, vp::ClockEvent *event)
{
    RouterV2 *_this = (RouterV2 *)__this;
    int nb_ports = _this->nb_ports;
    bool pending = false;
    int64_t cycle = _this->clock.get_cycles();

    // Output FIFOs full at the start of the cycle can't take a flit in it
    std::vector<bool> &output_full = _this->scratch_output_full;
    for (int out = 0; out < nb_ports; out++)
    {
        output_full[out] = _this->output_queues[out]->size() >= OUTPUT_DEPTH;
    }

    // Output FIFOs: their head flit goes on the link, unless the next node
    // is full.
    for (int out = 0; out < nb_ports; out++)
    {
        vp::Queue *queue = _this->output_queues[out];
        if (*_this->stalled_queues[out] || queue->empty() || _this->unstall_cycle[out] == cycle)
        {
            continue;
        }
        FloonocReqV2 *req = (FloonocReqV2 *)queue->pop();
        _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Forwarding request (req: %p, base: 0x%x, size: 0x%x, port: %d)\n",
            req, req->get_addr(), req->get_size(), out);
        if (_this->output_ports[out]->req(req))
        {
            _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Stalling output (port: %d)\n", out);
            *_this->stalled_queues[out] = true;
        }
    }

    // Outputs of the head flit of each input, none if empty.
    std::vector<uint32_t> &head_outputs = _this->scratch_head_outputs;
    std::vector<bool> &collect = _this->scratch_collect;
    std::vector<bool> &sequential = _this->scratch_sequential;
    for (int in = 0; in < nb_ports; in++)
    {
        vp::Queue *queue = _this->input_queues[in];
        head_outputs[in] = 0;
        collect[in] = false;
        sequential[in] = false;
        if (queue->empty())
        {
            continue;
        }
        FloonocReqV2 *req = (FloonocReqV2 *)queue->head();
        if (_this->xy_routing && req->coll_op == FLOONOC_COLL_MULTICAST)
        {
            // Back where it came from only with the loopback (the RTL
            // NoLoopback)
            head_outputs[in] = _this->mcast_outputs(req);
            if (!_this->cfg.loopback)
            {
                head_outputs[in] &= ~(1u << in);
            }
            if (head_outputs[in] == 0)
            {
                _this->trace.fatal("Multicast flit with no output (src: 0x%x, dest: 0x%x, "
                    "mask: 0x%x)\n", req->src_id, req->dest_id, req->coll_mask);
            }
        }
        else
        {
            head_outputs[in] = 1u << _this->get_output_port(req->dest_id);
            if (_this->xy_routing && floonoc_coll_is_parallel(req->coll_op))
            {
                collect[in] = true;
            }
            else if (_this->xy_routing && floonoc_coll_is_sequential(req->coll_op))
            {
                // A single member here: no reduction, it goes on as a unicast
                // flit.
                uint32_t expected = _this->reduction_inputs(req);
                int members = __builtin_popcount(expected);
                if (!((expected >> in) & 1))
                {
                    _this->trace.fatal("Reduction flit on an unexpected input (input: %d, "
                        "src: 0x%x, dest: 0x%x, mask: 0x%x)\n", in, req->src_id, req->dest_id,
                        req->coll_mask);
                }
                if (members > 2)
                {
                    _this->trace.fatal("Integer reduction with %d inputs at this router, at most "
                        "2 are supported (src: 0x%x, dest: 0x%x, mask: 0x%x)\n", members,
                        req->src_id, req->dest_id, req->coll_mask);
                }
                sequential[in] = members == 2;
            }
        }
    }

    // The reduction unit (floo_reduction_unit): it takes, once per cycle,
    // the pair of sequential reduction flits of the lowest input whose other
    // expected input has one of the same reduction at its head. Its results
    // leave in order (its metadata FIFO, RdPipelineDepth + 2 deep): a pair of
    // Ws goes to the ALU if the FIFO has room, a pair of AWs, which goes
    // through without a cycle, only when the FIFO is empty, i.e. once the
    // result before it has left, in an earlier cycle, and only when it wins
    // its output (its handshake is the output's): it stays at the head of
    // its inputs until then, the Ws behind it.
    _this->red_aw_in = -1;
    if (_this->red_fifo.size() < RED_DEPTH)
    {
        for (int in = 0; in < nb_ports; in++)
        {
            if (!sequential[in])
            {
                continue;
            }
            FloonocReqV2 *req = (FloonocReqV2 *)_this->input_queues[in]->head();
            if (req->coll_op == FLOONOC_COLL_SEQ_AW && !_this->red_fifo.empty())
            {
                continue;
            }
            uint32_t other_mask = _this->reduction_inputs(req) & ~(1u << in);
            int other = __builtin_ctz(other_mask);
            FloonocReqV2 *peer = sequential[other] ?
                (FloonocReqV2 *)_this->input_queues[other]->head() : NULL;
            if (peer == NULL || peer->coll_op != req->coll_op || peer->dest_id != req->dest_id ||
                peer->coll_mask != req->coll_mask)
            {
                continue;
            }
            if (req->coll_op == FLOONOC_COLL_SEQ_AW)
            {
                _this->red_aw_in = in;
                _this->red_aw_other = other;
                break;
            }
            FloonocReqV2 *first = _this->pop_input(in);
            FloonocReqV2 *second = _this->pop_input(other);
            sequential[in] = sequential[other] = false;
            head_outputs[in] = head_outputs[other] = 0;
            int64_t latency = 0;
            if (floonoc_coll_is_int(first->coll_op))
            {
                floonoc_coll_int_reduce(first->coll_op, first->get_data(), second->get_data(),
                    first->get_size());
                latency = _this->cfg.reduction_latency;
            }
            if (second->get_resp_status() == vp::IO_RESP_INVALID)
            {
                first->set_resp_status(vp::IO_RESP_INVALID);
            }
            FloonocReqV2Allocator::get()->free(second);
            _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Reduced flits (inputs: %d, %d, op: %d)\n",
                in, other, first->coll_op);
            _this->red_fifo.push_back({first, cycle + latency});
            break;
        }
    }
    // The flits waiting for the reduction unit don't go to the arbiters.
    for (int in = 0; in < nb_ports; in++)
    {
        if (sequential[in])
        {
            head_outputs[in] = 0;
        }
    }
    uint32_t red_output = 0;
    if (_this->red_aw_in != -1)
    {
        red_output = 1u << _this->get_output_port(
            ((FloonocReqV2 *)_this->input_queues[_this->red_aw_in]->head())->dest_id);
    }
    else if (!_this->red_fifo.empty() && _this->red_fifo.front().ready_cycle <= cycle)
    {
        red_output = 1u << _this->get_output_port(_this->red_fifo.front().flit->dest_id);
    }

    // Parallel reductions and multicast Bs, ahead of the arbiters
    // (floo_output_arbiter): at each output, the flits of the lowest input
    // whose expected inputs all have one of the same collective at their
    // head leave as one.
    std::vector<bool> &reduced = _this->scratch_reduced;
    std::fill(reduced.begin(), reduced.end(), false);
    for (int in = 0; in < nb_ports; in++)
    {
        if (!collect[in])
        {
            continue;
        }
        int out = __builtin_ctz(head_outputs[in]);
        if (reduced[out] || output_full[out])
        {
            continue;
        }
        FloonocReqV2 *req = (FloonocReqV2 *)_this->input_queues[in]->head();
        uint32_t expected = _this->reduction_inputs(req);
        if (!((expected >> in) & 1))
        {
            _this->trace.fatal("Collective flit on an unexpected input (input: %d, src: 0x%x, "
                "dest: 0x%x, mask: 0x%x, op: %d)\n", in, req->src_id, req->dest_id,
                req->coll_mask, req->coll_op);
        }
        bool ready = true;
        for (int e = 0; e < nb_ports && ready; e++)
        {
            if ((expected >> e) & 1)
            {
                FloonocReqV2 *other = collect[e] ? (FloonocReqV2 *)_this->input_queues[e]->head()
                    : NULL;
                ready = other != NULL && head_outputs[e] == head_outputs[in] &&
                    other->dest_id == req->dest_id && other->coll_mask == req->coll_mask &&
                    other->coll_op == req->coll_op;
            }
        }
        if (!ready)
        {
            continue;
        }
        // The flit of the lowest input goes on, with the error of any, and
        // for a barrier the AND of bit 0 of their data.
        FloonocReqV2 *merged = NULL;
        for (int e = 0; e < nb_ports; e++)
        {
            if ((expected >> e) & 1)
            {
                FloonocReqV2 *flit = _this->pop_input(e);
                collect[e] = false;
                head_outputs[e] = 0;
                if (merged == NULL)
                {
                    merged = flit;
                }
                else
                {
                    if (flit->get_resp_status() == vp::IO_RESP_INVALID)
                    {
                        merged->set_resp_status(vp::IO_RESP_INVALID);
                    }
                    if (merged->coll_op == FLOONOC_COLL_LSB_AND && merged->get_size() > 0)
                    {
                        merged->get_data()[0] &= flit->get_data()[0] | 0xfe;
                    }
                    FloonocReqV2Allocator::get()->free(flit);
                }
            }
        }
        _this->trace.msg(vp::Trace::LEVEL_DEBUG, "Merged collective flits (inputs: 0x%x, port: %d, "
            "op: %d)\n", expected, out, merged->coll_op);
        _this->output_queues[out]->push_back(merged, 0);
        reduced[out] = true;
    }

    // One arbiter per output, as the RTL floo_wormhole_arbiter: it arbitrates
    // the inputs valid at the last tail flit (valid_q), an rr_arb_tree with
    // FairArb and LockIn, and lets the selected input through if it is valid
    // and the output FIFO has room. A flit wins only its own output, a
    // Multicast flit each of its outputs which did not take it yet.
    std::vector<uint32_t> &valid_in = _this->scratch_valid_in;
    std::fill(valid_in.begin(), valid_in.end(), 0);
    if (red_output)
    {
        valid_in[__builtin_ctz(red_output)] |= 1u << _this->red_input;
    }
    for (int in = 0; in < nb_ports; in++)
    {
        if (collect[in])
        {
            continue;
        }
        uint32_t outputs = head_outputs[in] & ~_this->past_handshakes[in];
        for (int out = 0; out < nb_ports; out++)
        {
            if ((outputs >> out) & 1)
            {
                valid_in[out] |= 1u << in;
            }
        }
    }

    for (int out = 0; out < nb_ports; out++)
    {
        OutputArbiter &arb = _this->arbiters[out];
        uint32_t valid_i = valid_in[out];
        if (valid_i == 0 && arb.valid_q == 0 && !arb.lock_q && !arb.last_q)
        {
            // Idle, the update would leave the state as it is
            continue;
        }
        uint32_t valid_d = (arb.valid_q == 0 || arb.last_q) ? valid_i : arb.valid_q;
        uint32_t req_d = arb.lock_q ? arb.req_q : valid_d;
        bool req_o = req_d != 0;
        int idx = req_o ? _this->arb_select(req_d, arb.rr_q) : 0;
        int sel = valid_i ? idx : 0;
        bool valid_o = (valid_i >> sel) & 1;
        // A multicast B going out takes the output in the cycle
        bool ready_i = !output_full[out] && !reduced[out];
        bool last_out = false;

        if (valid_o && ready_i)
        {
            FloonocReqV2 *req = _this->arb_head(sel);
            last_out = req->is_last;
            uint32_t outputs = sel == _this->red_input ? red_output : head_outputs[sel];
            if (outputs == (1u << out))
            {
                _this->output_queues[out]->push_back(_this->arb_pop(sel), 0);
            }
            else
            {
                // A copy of a Multicast flit: the last output to take it gets
                // the flit itself.
                _this->past_handshakes[sel] |= 1u << out;
                if (_this->past_handshakes[sel] == outputs)
                {
                    _this->past_handshakes[sel] = 0;
                    _this->output_queues[out]->push_back(_this->pop_input(sel), 0);
                }
                else
                {
                    _this->output_queues[out]->push_back(
                        FloonocReqV2Allocator::get()->clone(req), 0);
                }
            }
        }
        else if (valid_o)
        {
            last_out = _this->arb_head(sel)->is_last;
        }

        bool gnt_i = ready_i && last_out;
        arb.lock_q = req_o && !gnt_i;
        arb.req_q = req_d;
        if (gnt_i && req_o)
        {
            arb.rr_q = _this->arb_next(req_d, arb.rr_q);
        }
        arb.valid_q = valid_d;
        arb.last_q = last_out && ready_i;
    }

    for (int i = 0; i < nb_ports; i++)
    {
        OutputArbiter &arb = _this->arbiters[i];
        if (_this->input_queues[i]->size() || _this->output_queues[i]->size() ||
            arb.valid_q || arb.lock_q || arb.last_q)
        {
            pending = true;
        }
    }
    if (!_this->red_fifo.empty())
    {
        pending = true;
    }
    if (pending)
    {
        _this->fsm_event.enqueue();
    }
}

int RouterV2::arb_select(uint32_t req, int rr)
{
    // rr_arb_tree: at each node, the right subtree when the left one has no
    // request, or when both have one and the rr bit of the level is set.
    int lo = 0;
    for (int level = 0; level < this->arb_levels; level++)
    {
        int half = 1 << (this->arb_levels - 1 - level);
        uint32_t left = (req >> lo) & ((1u << half) - 1);
        uint32_t right = (req >> (lo + half)) & ((1u << half) - 1);
        bool bit = (rr >> (this->arb_levels - 1 - level)) & 1;
        if (!left || (right && bit))
        {
            lo += half;
        }
    }
    return lo;
}

int RouterV2::arb_next(uint32_t req, int rr)
{
    // FairArb: the first request above rr, else the first one up to it
    for (int i = rr + 1; i < this->arb_inputs; i++)
    {
        if ((req >> i) & 1) return i;
    }
    for (int i = 0; i <= rr; i++)
    {
        if ((req >> i) & 1) return i;
    }
    return rr;
}

FloonocReqV2 *RouterV2::arb_head(int in)
{
    if (in == this->red_input)
    {
        if (this->red_aw_in != -1)
        {
            return (FloonocReqV2 *)this->input_queues[this->red_aw_in]->head();
        }
        return this->red_fifo.front().flit;
    }
    return (FloonocReqV2 *)this->input_queues[in]->head();
}

FloonocReqV2 *RouterV2::arb_pop(int in)
{
    if (in == this->red_input)
    {
        if (this->red_aw_in != -1)
        {
            // The pair of AWs of the reduction unit wins its output: one of
            // them goes on.
            FloonocReqV2 *first = this->pop_input(this->red_aw_in);
            FloonocReqV2 *second = this->pop_input(this->red_aw_other);
            this->red_aw_in = -1;
            FloonocReqV2Allocator::get()->free(second);
            return first;
        }
        FloonocReqV2 *flit = this->red_fifo.front().flit;
        this->red_fifo.pop_front();
        return flit;
    }
    return this->pop_input(in);
}

FloonocReqV2 *RouterV2::pop_input(int in)
{
    vp::Queue *queue = this->input_queues[in];
    FloonocReqV2 *req = (FloonocReqV2 *)queue->pop();
    if (queue->size() == this->queue_capacity[in] - 1)
    {
        this->input_ports[in]->unstall();
    }
    return req;
}

uint32_t RouterV2::mcast_outputs(FloonocReqV2 *req)
{
    // floo_route_xymask, FwdMode: from the source, along its row (X) to the
    // columns of the set, then up and down them (Y), ejected at every node
    // of the set (its ID matches the destination outside the mask bits).
    // Positions relative to the collective base, on which the mask applies
    // (the RTL IDs are aligned on it, see collective_x_base)
    int base_x = this->cfg.collective_x_base, base_y = this->cfg.collective_y_base;
    int x = this->cfg.x - base_x, y = this->cfg.y - base_y;
    int dst_x = floonoc_xy_node_x(req->dest_id) - base_x;
    int dst_y = floonoc_xy_node_y(req->dest_id) - base_y;
    int src_x = floonoc_xy_node_x(req->src_id) - base_x;
    int src_y = floonoc_xy_node_y(req->src_id) - base_y;
    int mask_x = floonoc_xy_node_x(req->coll_mask), mask_y = floonoc_xy_node_y(req->coll_mask);
    int max_x = dst_x | mask_x, min_x = dst_x & ~mask_x;
    int max_y = dst_y | mask_y, min_y = dst_y & ~mask_y;
    bool in_x = ((x ^ dst_x) & ~mask_x) == 0;
    bool in_y = ((y ^ dst_y) & ~mask_y) == 0;

    uint32_t outputs = 0;
    if (in_x && in_y)
    {
        outputs |= 1u << DIR_LOCAL;
    }
    if (y == src_y)
    {
        if (x >= src_x && x < max_x) outputs |= 1u << DIR_RIGHT;
        if (x <= src_x && x > min_x) outputs |= 1u << DIR_LEFT;
    }
    if (in_x)
    {
        if (y >= src_y && y < max_y) outputs |= 1u << DIR_UP;
        if (y <= src_y && y > min_y) outputs |= 1u << DIR_DOWN;
    }
    return outputs;
}

uint32_t RouterV2::reduction_inputs(FloonocReqV2 *req)
{
    // floo_route_xymask, reduction mode: the flits of the members (src_id is
    // one of them; for a multicast B, the nodes of the set) come to the
    // destination (dest_id) on XY routes, along the rows of the set first,
    // then down the column of the destination. The inputs are named after
    // the neighbour they come from.
    // Positions relative to the collective base, on which the mask applies
    // (the RTL IDs are aligned on it, see collective_x_base)
    int base_x = this->cfg.collective_x_base, base_y = this->cfg.collective_y_base;
    int x = this->cfg.x - base_x, y = this->cfg.y - base_y;
    int dst_x = floonoc_xy_node_x(req->dest_id) - base_x;
    int dst_y = floonoc_xy_node_y(req->dest_id) - base_y;
    int src_x = floonoc_xy_node_x(req->src_id) - base_x;
    int src_y = floonoc_xy_node_y(req->src_id) - base_y;
    int mask_x = floonoc_xy_node_x(req->coll_mask), mask_y = floonoc_xy_node_y(req->coll_mask);
    bool in_x = ((x ^ src_x) & ~mask_x) == 0;
    bool in_y = ((y ^ src_y) & ~mask_y) == 0;

    uint32_t inputs = 0;
    if (in_x && in_y)
    {
        inputs |= 1u << DIR_LOCAL;
    }
    if (x == dst_x)
    {
        if (y >= dst_y && y < (src_y | mask_y)) inputs |= 1u << DIR_UP;
        if (y <= dst_y && y > (src_y & ~mask_y)) inputs |= 1u << DIR_DOWN;
    }
    if (in_y)
    {
        if (x >= dst_x && x < (src_x | mask_x)) inputs |= 1u << DIR_RIGHT;
        if (x <= dst_x && x > (src_x & ~mask_x)) inputs |= 1u << DIR_LEFT;
    }
    return inputs;
}

int RouterV2::get_output_port(int dest_id)
{
    if (this->xy_routing)
    {
        int next_x, next_y;
        this->get_next_router_pos(dest_id, next_x, next_y);
        return this->get_req_queue(next_x, next_y);
    }

    if (dest_id < 0 || dest_id >= (int)this->routing_table.size() ||
        this->routing_table[dest_id] == -1)
    {
        this->trace.fatal("No route to node %d\n", dest_id);
    }
    return this->routing_table[dest_id];
}

void RouterV2::get_next_router_pos(int dest_id, int &next_x, int &next_y)
{
    int x = this->cfg.x;
    int y = this->cfg.y;

    if (dest_id < 0)
    {
        // Target reached by leaving the mesh in one direction
        // (FlooNocV2Direction, -4..-1).
        switch (dest_id + 4)
        {
            case DIR_UP: next_x = x; next_y = y + 1; break;
            case DIR_DOWN: next_x = x; next_y = y - 1; break;
            case DIR_RIGHT: next_y = y; next_x = x + 1; break;
            case DIR_LEFT: next_y = y; next_x = x - 1; break;
        }
    }
    else
    {
        int dest_x = floonoc_xy_node_x(dest_id);
        int dest_y = floonoc_xy_node_y(dest_id);

        if (dest_x == x && dest_y == y)
        {
            next_x = x;
            next_y = y;
            return;
        }

        // XY routing, as the RTL floo_route_select: X first, then Y. An NI
        // of the West/East border (no router in its column) is reached
        // through the router it hangs off, with a last hop on X out of it.
        // The RTL routes on the NI's X and would eject into the border NI of
        // the source row; this only differs from it on such paths.
        int router_x = std::clamp<int64_t>(dest_x, this->cfg.router_min_x, this->cfg.router_max_x);
        if (router_x != x)
        {
            next_x = router_x < x ? x - 1 : x + 1;
            next_y = y;
        }
        else if (dest_y != y)
        {
            next_x = x;
            next_y = dest_y < y ? y - 1 : y + 1;
        }
        else
        {
            next_x = dest_x < x ? x - 1 : x + 1;
            next_y = y;
        }
    }
}

void RouterV2::link_unstall(vp::Block *__this, int output_id)
{
    RouterV2 *_this = (RouterV2 *)__this;
    _this->trace.msg(vp::Trace::LEVEL_TRACE, "Unstalling queue (queue: %d)\n", output_id);
    *_this->stalled_queues[output_id] = false;
    _this->unstall_cycle[output_id] = _this->clock.get_cycles();
    _this->fsm_event.enqueue();
}

int RouterV2::get_req_queue(int from_x, int from_y)
{
    int x = this->cfg.x;
    int y = this->cfg.y;
    int queue_index = 0;
    if (from_x != x)
    {
        queue_index = from_x < x ? DIR_LEFT : DIR_RIGHT;
    }
    else if (from_y != y)
    {
        queue_index = from_y < y ? DIR_DOWN : DIR_UP;
    }
    else
    {
        queue_index = DIR_LOCAL;
    }

    return queue_index;
}

void RouterV2::reset(bool active)
{
    if (active)
    {
        for (int i = 0; i < this->nb_ports; i++)
        {
            *this->stalled_queues[i] = false;
            this->unstall_cycle[i] = -1;
            this->arbiters[i] = OutputArbiter();
            this->past_handshakes[i] = 0;
        }
        for (ReducedFlit &red : this->red_fifo)
        {
            FloonocReqV2Allocator::get()->free(red.flit);
        }
        this->red_fifo.clear();
    }
}

extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new RouterV2(config);
}
