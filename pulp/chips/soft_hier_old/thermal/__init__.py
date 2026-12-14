# SPDX-License-Identifier: Apache-2.0
"""Build the demonstration floorplan from the resolved SoftHier board."""
import json
import math
from pathlib import Path

from .. import power_models as power


def _area(arch, domain, tech):
    """Approximate placed area in square micrometres."""
    kind, parameters = domain['kind'], domain['parameters']
    if kind == 'memory':
        # Illustrative bit-cell areas, before macro overhead.
        cell = {'5nm': 0.021, '7nm': 0.027, '12nm': 0.055, '22nm': 0.10}
        return parameters['size_bytes'] * 8 * cell[arch.tech_node]
    if kind == 'light_redmule':
        gates = power.redmule_area_kge(arch.redmule_ce_height, arch.redmule_ce_width)
    else:
        gates = power.logic_area_kge(kind, **parameters)
    return gates * tech['cell_um2_per_kge'] / 0.66


def _layout(items, x, y, width, height):
    """Partition a cluster by estimated area, cutting along the longer axis."""
    if len(items) == 1:
        yield items[0][0], x, y, width, height
        return
    total = sum(area for _, area in items)
    left = items[0][1]
    split = 1
    while split < len(items) - 1 and left + items[split][1] <= total / 2:
        left += items[split][1]
        split += 1
    if width >= height:
        cut = width * left / total
        yield from _layout(items[:split], x, y, cut, height)
        yield from _layout(items[split:], x + cut, y, width - cut, height)
    else:
        cut = height * left / total
        yield from _layout(items[:split], x, y, width, cut)
        yield from _layout(items[split:], x, y + cut, width, height - cut)


def prepare(arch, *, work_dir, interval_ps):
    tech = power.technology_spec(arch.tech_node)
    items = [(d, _area(arch, d, tech)) for d in power.cluster_power_domains(arch)]
    if any(area <= 0 for _, area in items):
        raise ValueError('Every SoftHier power domain needs positive area')
    items.sort(key=lambda pair: -pair[1])
    pitch = math.sqrt(sum(area for _, area in items))
    layout = list(_layout(items, 0, 0, pitch, pitch))
    regions = {}
    with (work_dir / 'clusters.flp').open('w') as output:
        for index in range(arch.num_cluster_x * arch.num_cluster_y):
            row, col = divmod(index, arch.num_cluster_x)
            for domain, x, y, width, height in layout:
                name = f"c{index}_{domain['name']}"
                path = domain['simulator_path'].format(
                    cluster=f'cluster_{index}', router_x=col + 1, router_y=row + 1)
                regions[f'LOGIC.{name}'] = dict(path=path, voltage_v=tech['nominal_voltage_v'])
                nx = max(1, round(8 * width / pitch))
                ny = max(1, round(8 * height / pitch))
                output.write(f'{name} :\n    position {x + col*pitch}, {y + row*pitch} ;\n'
                             f'    dimension {width}, {height} ;\n'
                             f'    discretization {nx}, {ny} ;\n\n')

    template = Path(__file__).with_name('logic.stk.in').read_text()
    stack = template.format(length=arch.num_cluster_x * pitch, width=arch.num_cluster_y * pitch,
                            step=f'{interval_ps / 1e13:.15g}', slot=f'{interval_ps / 1e12:.15g}')
    (work_dir / 'logic.stk').write_text(stack)
    config = dict(stack='logic.stk', regions=regions)
    # The generated configuration can also be replayed as an explicit mapping.
    (work_dir / 'mapping.json').write_text(json.dumps(config, indent=2) + '\n')
    return config
