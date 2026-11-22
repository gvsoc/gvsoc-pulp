/*
 * Copyright (C) 2024 ETH Zurich and University of Bologna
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
 * Authors: Germain Haugou, ETH Zurich (germain.haugou@iis.ee.ethz.ch)
 */

#pragma once

#include <vp/vp.hpp>
#include <ips/pulp/idma_v2/reg_dma_config/reg_dma_config.hpp>
#include "fe/idma_fe_xdma.hpp"
#include "me/idma_me_2d.hpp"
#include "be/idma_be.hpp"
#include "be/idma_be_axi.hpp"



/**
 * @brief Snitch DMA
 *
 * This puts together:
 *   - Xdma front-end to handle xdma custom instructions from snitch core
 *   - 2D middle end to add support for 2D transfers
 *   - AXI read/write back-ends used for every transfer (the iDMA's only
 *     egress is the AXI master pair, matching RTL)
 *
 * The front-end is a template parameter, for a variant extending the Xdma one
 * (e.g. with more instructions), see IDmaFeXdma::custom_insn.
 */
template<class Fe=IDmaFeXdma>
class SnitchDma : public vp::Component
{
public:
    SnitchDma(vp::ComponentConf &config);

private:
    RegDmaConfig cfg;
    Fe fe;
    IDmaMe2D me;
    IDmaBeAxi be_axi_read;
    IDmaBeAxi be_axi_write;
    IDmaBe be;
};



template<class Fe>
SnitchDma<Fe>::SnitchDma(vp::ComponentConf &config)
    : vp::Component(config, this->cfg),
    fe(this, &this->me),
    me(this, &this->fe, &this->be, this->cfg.transfer_queue_size),
    be_axi_read(this, "axi_read", &this->be, this->cfg.burst_queue_size, this->cfg.burst_size,
        this->cfg.axi_width),
    be_axi_write(this, "axi_write", &this->be, this->cfg.burst_queue_size, this->cfg.burst_size,
        this->cfg.axi_width),
    be(this, &this->me, &this->be_axi_read, &this->be_axi_write)
{
}
