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
#include <vector>
#include <pulp/chips/magia_common/hci_interconnect/hci_ctrl/hci_ctrl_config.hpp>

/*
 * Control registers of the HCI arbiters of a MAGIA tile
 * (obi_slave_ctrl_hci). Each register goes to its arbiter in the HCI
 * interconnect on the wire arb_ctrl_<a>, sent after every write.
 *
 * A request, step by step:
 *   1. req() takes the access, at an offset from the base of the window.
 *   2. ARB_CTRL[a] is the word at offset 4 * a, for a below the number of
 *      arbiters; any other offset answers with an error.
 *   3. A write changes the bytes it enables, a read gives the register.
 *
 * ARB_CTRL[a], reset 0 (a = 0: the wide-vs-narrow arbiter, a > 0: node a - 1
 * of the wide tree):
 *   [0]     invert_prio              0: the high side wins, 1: the low one
 *   [15:8]  priority_cnt_numerator   conflict cycles the higher side wins
 *                                    per window, 0: strict
 *   [23:16] priority_cnt_denominator conflict cycles per window, 0: the
 *                                    default ratio
 * The RTL answers one cycle after the request (registered rvalid), which the
 * cut in front of the control demux adds.
 */

class HciCtrl : public vp::Component
{
public:
    HciCtrl(vp::ComponentConf &config);
    void reset(bool active) override;

private:
    // Called by the control demux: an access to the registers
    static vp::IoReqStatus req(vp::Block *__this, vp::IoReq *req);

    HciCtrlConfig cfg;
    vp::Trace trace;
    vp::IoSlave input_itf{&HciCtrl::req};
    // ARB_CTRL of each arbiter
    std::vector<uint32_t> arb_ctrl;
    // One wire per arbiter, to the HCI interconnect
    std::vector<vp::WireMaster<uint32_t>> arb_ctrl_itf;
};

HciCtrl::HciCtrl(vp::ComponentConf &config)
    : vp::Component(config, this->cfg)
{
    this->traces.new_trace("trace", &this->trace, vp::DEBUG);
    this->new_slave_port("input", &this->input_itf);
    this->arb_ctrl.resize(this->cfg.nb_arbiters);
    this->arb_ctrl_itf.resize(this->cfg.nb_arbiters);
    for (int a = 0; a < this->cfg.nb_arbiters; a++)
    {
        this->new_master_port("arb_ctrl_" + std::to_string(a), &this->arb_ctrl_itf[a]);
    }
}

void HciCtrl::reset(bool active)
{
    if (active)
    {
        for (uint32_t &reg : this->arb_ctrl)
        {
            reg = 0;
        }
    }
}

vp::IoReqStatus HciCtrl::req(vp::Block *__this, vp::IoReq *req)
{
    HciCtrl *_this = (HciCtrl *)__this;
    uint64_t addr = req->get_addr();
    uint64_t index = addr / 4;
    uint64_t byte = addr & 0x3;
    uint64_t len = req->get_size();
    uint8_t *data = req->get_data();

    if (len == 0 || byte + len > 4 || index >= (uint64_t)_this->cfg.nb_arbiters)
    {
        _this->trace.force_warning("Invalid access (offset: 0x%lx, size: %ld)\n", addr, len);
        req->set_resp_status(vp::IO_RESP_INVALID);
        return vp::IO_REQ_DONE;
    }

    uint32_t *reg = &_this->arb_ctrl[index];
    if (req->get_is_write())
    {
        for (uint64_t i = 0; i < len; i++)
        {
            if (req->get_strb() == NULL || req->get_strb()[i] != 0)
            {
                int shift = 8 * (byte + i);
                *reg = (*reg & ~(0xFFu << shift)) | ((uint32_t)data[i] << shift);
            }
        }
        _this->trace.msg(vp::Trace::LEVEL_TRACE, "Write (arbiter: %ld, value: 0x%08x)\n", index,
            *reg);
        if (_this->arb_ctrl_itf[index].is_bound())
        {
            _this->arb_ctrl_itf[index].sync(*reg);
        }
    }
    else
    {
        for (uint64_t i = 0; i < len; i++)
        {
            data[i] = (uint8_t)(*reg >> (8 * (byte + i)));
        }
    }
    return vp::IO_REQ_DONE;
}

extern "C" vp::Component *gv_new(vp::ComponentConf &config)
{
    return new HciCtrl(config);
}
