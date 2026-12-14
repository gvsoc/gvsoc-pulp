# SPDX-License-Identifier: Apache-2.0
"""SoftHier activity groups and power-domain inventory, independent of an SDK."""

import json
from pathlib import Path
import tempfile
import sys
from types import SimpleNamespace
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from pulp.chips.soft_hier_old import power_models as power, thermal


class SoftHierPowerTests(unittest.TestCase):
    def setUp(self):
        self.arch = SimpleNamespace(
            core_model='fast', num_core_per_cluster=5, spatz_attaced_core_list=[0, 1, 2, 3],
            spatz_num_vlsu_port=8, spatz_vlsu_port_width=32, spatz_num_function_unit=4,
            cluster_tcdm_size=65536, cluster_tcdm_bank_width=64, cluster_tcdm_bank_nb=64,
            multi_idma_enable=False, idma_outstand_txn=64, noc_link_width=512,
            instruction_mem_size=65536, cluster_stack_size=4096)

    def test_inventory(self):
        domains = power.cluster_power_domains(self.arch)
        self.assertEqual(len(domains), 19)
        paths = set()
        for i in range(16):
            for domain in domains:
                path = domain['simulator_path'].format(
                    cluster=f'cluster_{i}', router_x=i % 4 + 1, router_y=i // 4 + 1)
                self.assertNotIn(path, paths)
                paths.add(path)
        self.assertEqual(len(paths), 304)
        self.assertIn('/chip/cluster_0/pe0/scalar_power', paths)
        self.assertIn('/chip/cluster_0/pe0/ara', paths)
        self.assertIn('/chip/sync_bus/ni_4_4', paths)
        for path in paths:
            self.assertFalse(any(other.startswith(path + '/') for other in paths))
        params = {item['name']: item['parameters'] for item in domains}
        self.assertEqual(params['spatz0']['vrf_bytes'], 1024)
        self.assertEqual(params['transpose_engine']['buffer_bytes'], 512)

    def test_scalar_and_dma_variants(self):
        self.arch.spatz_attaced_core_list = []
        self.arch.num_core_per_cluster = 3
        domains = power.cluster_power_domains(self.arch)
        self.assertEqual(len(domains), 13)
        self.arch.multi_idma_enable = True
        names = [d['name'] for d in power.cluster_power_domains(self.arch) if d['kind'] == 'idma']
        self.assertEqual(names, ['idma_0', 'idma_1', 'idma_2'])
        self.arch.spatz_attaced_core_list = [0, 0]
        with self.assertRaises(ValueError):
            power.cluster_power_domains(self.arch)

    def test_thermal_inputs(self):
        self.arch.tech_node = '5nm'
        self.arch.redmule_ce_height, self.arch.redmule_ce_width = 64, 32
        self.arch.num_cluster_x, self.arch.num_cluster_y = 3, 2
        with tempfile.TemporaryDirectory() as tmp:
            run = Path(tmp)
            config = thermal.prepare(self.arch, work_dir=run, interval_ps=5000000)
            self.assertEqual(json.loads((run / 'mapping.json').read_text()), config)
            self.assertIn('step 5e-07, slot 5e-06', (run / config['stack']).read_text())
            regions = config['regions']
            self.assertEqual(len(regions), 3 * 2 * 19)
            self.assertEqual(regions['LOGIC.c5_sync_bus_ni']['path'], '/chip/sync_bus/ni_3_2')
            self.assertEqual(regions['LOGIC.c1_spatz0']['path'], '/chip/cluster_1/pe0/ara')
            self.assertTrue(all(r['voltage_v'] == 0.7 for r in regions.values()))
            lines = (run / 'clusters.flp').read_text().splitlines()
            names = {'LOGIC.' + line.split()[0] for line in lines if line.endswith(' :')}
            self.assertEqual(set(regions), names)

    def test_scalar_groups(self):
        sources = power.core_power_sources(tech_node='5nm', profile='constant')
        for insn, event in [('add', 'integer'), ('c.lw', 'load_store'), ('bne', 'branch'),
                            ('mul', 'multiply'), ('rem', 'divide'), ('fadd.s', 'scalar_fp'),
                            ('vadd.vv', 'vector_issue'), ('wfi', 'system')]:
            group = power.core_instruction_group(insn)
            self.assertIs(sources['insn_groups'][group], sources[event])

    def test_profiles(self):
        for domain in power.cluster_power_domains(self.arch):
            kind = domain['kind']
            if kind in ('memory', 'light_redmule'):
                continue
            args = dict(tech_node='5nm', **domain['parameters'])
            a, b = [power.logic_power_sources(kind, profile=profile, **args)
                    for profile in ('constant', 'temperature_aware')]
            self.assertEqual(a['background']['dynamic'], b['background']['dynamic'])
            for key in a.keys() - {'background'}:
                self.assertEqual(a[key], b[key])
            flat, aware = [table['background']['leakage']['values'] for table in (a, b)]
            self.assertEqual(flat['25'], aware['25'])
            self.assertEqual(flat['25'], flat['125'])
            for volt in aware['25']:
                self.assertGreater(aware['125'][volt]['any'], aware['25'][volt]['any'])


if __name__ == '__main__':
    unittest.main()
