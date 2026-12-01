// SPDX-FileCopyrightText: 2026 ETH Zurich, University of Bologna and EssilorLuxottica SAS
//
// SPDX-License-Identifier: Apache-2.0
//
// Authors: Germain Haugou (germain.haugou@gmail.com)

#pragma once

#include <stdint.h>

class InsnEntry;

// Multiplication or division sent by a Snitch core to the integer unit of its
// cluster (wire<SnitchIpuReq *>), which sends it back twice: when it accepts
// it and when it has the result.
struct SnitchIpuReq
{
    bool is_div;
    // Divisions: iterations of the serial divider, -1 if it ends at once
    int iterations;
    // Cycle of the issue
    int64_t cycle;
    // Set by the unit when it accepts the request
    bool accepted;

    // For the core: the held instruction, NULL if nothing waits for the result
    InsnEntry *entry;
};
