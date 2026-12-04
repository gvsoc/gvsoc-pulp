#
# Copyright (C) 2020 GreenWaves Technologies, SAS, ETH Zurich and University of Bologna
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

from __future__ import annotations

from enum import IntEnum
from typing import ClassVar
import gvsoc.systree
from config_tree import Config, cfg_field
from gvsoc.signature import IoV2Beat
from pulp.floonoc_v2 import floonoc_v2_routing
from pulp.floonoc_v2.floonoc_v2_floogen import load_floogen


class FlooNocV2Direction(IntEnum):
    RIGHT = -4
    LEFT = -3
    UP = -2
    DOWN = -1


# Direction indices of the router link ports. Must match RouterV2::DIR_* in
# floonoc_router_v2.hpp.
DIR_RIGHT = 0
DIR_LEFT = 1
DIR_UP = 2
DIR_DOWN = 3
DIR_LOCAL = 4

_DIR_NAMES = ['right', 'left', 'up', 'down', 'local']
_DIR_OPPOSITE = {DIR_RIGHT: DIR_LEFT, DIR_LEFT: DIR_RIGHT, DIR_UP: DIR_DOWN, DIR_DOWN: DIR_UP}

# Network indices of the NI link ports. Must match NetworkInterfaceV2::NW_* in
# floonoc_network_interface_v2.hpp.
NW_REQ = 0
NW_RSP = 1
NW_WIDE = 2

_NW_NAMES = ['req', 'rsp', 'wide']
_NW_ROUTER_PREFIXES = ['req_router_', 'rsp_router_', 'wide_router_']

# Router routing algorithms, mirroring the RTL floo_pkg::route_algo_e.
ROUTE_XY = 'xy'
ROUTE_ID_TABLE = 'id_table'


def xy_node_id(x: int, y: int) -> int:
    """Node ID of mesh position (x, y) under XY routing.

    Packs the position into the ID like the RTL XY dst_id. Must match
    floonoc_xy_node_id() in floonoc_v2.hpp.
    """
    if not (0 <= x < 0x10000 and 0 <= y < 0x8000):
        raise RuntimeError(f'Mesh position ({x}, {y}) out of the XY node ID range')
    return (y << 16) | x


class FloonocRouterPortV2(Config):
    """One port of a router: an input/output 'floonoc_link' pair.

    The config name is the port name, used for the component port names
    (``input_<name>`` / ``output_<name>``) and the traces.
    """

    _defer_parent_init: ClassVar[bool] = True

    stages: int = cfg_field(default=0, dump=True, desc=(
        "Pipeline stages on the link feeding this input: each one adds a cycle "
        "of latency and a flit of buffering, like a floo_cut register"
    ))


class FloonocRouteV2(Config):
    """One routing-table entry: destination node ID -> output port."""

    _defer_parent_init: ClassVar[bool] = True

    dest: int = cfg_field(default=0, dump=True, desc="Destination node ID")
    port: int = cfg_field(default=0, dump=True, desc="Output port index")


class FloonocRouterV2Config(Config):
    """Configuration of one router (one node of one physical network)."""

    route_algo: str = cfg_field(default=ROUTE_XY, dump=True, desc=(
        "Routing algorithm: 'xy' (2D mesh dimension-order routing, five "
        "direction ports) or 'id_table' (routing table, any topology)"
    ))
    x: int = cfg_field(default=0, dump=True, desc="Mesh X position (XY routing)")
    y: int = cfg_field(default=0, dump=True, desc="Mesh Y position (XY routing)")
    dim_x: int = cfg_field(default=0, dump=True, desc="Mesh width (XY routing)")
    dim_y: int = cfg_field(default=0, dump=True, desc="Mesh height (XY routing)")
    router_min_x: int = cfg_field(default=0, dump=True, desc=(
        "Lowest X with routers (XY routing); NIs left of it hang off a router's West port"
    ))
    router_max_x: int = cfg_field(default=0, dump=True, desc=(
        "Highest X with routers (XY routing); NIs right of it hang off a router's East port"
    ))
    queue_size: int = cfg_field(default=2, dump=True, desc=(
        "Input queue size: requests buffered per input before the sender is stalled"
    ))
    loopback: bool = cfg_field(default=False, dump=True, desc=(
        "A multicast flit may also leave through the port it came in on (the "
        "RTL NoLoopback = 0), needed by the reductions, whose destination is "
        "a member"
    ))
    collective_x_base: int = cfg_field(default=0, dump=True, desc=(
        "X of the nodes whose collective X field is 0: a multicast mask "
        "applies to x - collective_x_base (the RTL mask_x base_id, which "
        "aligns the IDs of the nodes on the mask)"
    ))
    collective_y_base: int = cfg_field(default=0, dump=True, desc=(
        "Y of the nodes whose collective Y field is 0 (mask_y base_id)"
    ))
    reduction_latency: int = cfg_field(default=1, dump=True, desc=(
        "Cycles the ALU of the sequential (integer) reductions adds to the "
        "write data it reduces (the RTL floo_reduction_alu, its output cut)"
    ))
    ports: list[FloonocRouterPortV2] = cfg_field(default_factory=list, init=False, desc=(
        "Router ports, in port index order"
    ))
    routes: list[FloonocRouteV2] = cfg_field(default_factory=list, init=False, desc=(
        "Routing table (ID-table routing)"
    ))

    def add_port(self, name: str, stages: int=0) -> int:
        """Append a port and return its index."""
        port = FloonocRouterPortV2(name=name, stages=stages)
        port.adopt(self)
        self.ports.append(port)
        return len(self.ports) - 1

    def add_route(self, dest: int, port: int):
        route = FloonocRouteV2(dest=dest, port=port)
        route.adopt(self)
        self.routes.append(route)

    @staticmethod
    def xy(x: int, y: int, dim_x: int, dim_y: int, queue_size: int=2,
            loopback: bool=False, collective_x_base: int=0,
            collective_y_base: int=0) -> FloonocRouterV2Config:
        """Config of an XY-routed mesh router, with the five direction ports."""
        config = FloonocRouterV2Config(route_algo=ROUTE_XY, x=x, y=y, dim_x=dim_x,
            dim_y=dim_y, router_min_x=0, router_max_x=dim_x - 1, queue_size=queue_size,
            loopback=loopback, collective_x_base=collective_x_base,
            collective_y_base=collective_y_base)
        for name in _DIR_NAMES:
            config.add_port(name)
        return config


class FloonocMappingV2(Config):
    """One memory-map entry of an NI: address range -> destination node."""

    _defer_parent_init: ClassVar[bool] = True

    base: int = cfg_field(default=0, fmt="hex", dump=True, desc="Base address")
    size: int = cfg_field(default=0, fmt="hex", dump=True, desc="Size in bytes")
    node_id: int = cfg_field(default=0, dump=True, desc="Destination node ID")
    remove_offset: int = cfg_field(default=0, fmt="hex", dump=True, desc=(
        "Offset removed from the address of requests forwarded to the target"
    ))


class FloonocNetworkInterfaceV2Config(Config):
    """Configuration of one network interface."""

    node_id: int = cfg_field(default=0, dump=True, desc="Node ID of this NI")
    narrow_width: int = cfg_field(default=8, dump=True, desc="Narrow network width in bytes")
    wide_width: int = cfg_field(default=64, dump=True, desc="Wide network width in bytes")
    ni_outstanding_reqs: int = cfg_field(default=8, dump=True, desc=(
        "Maximum number of bursts in flight, like the RTL chimney MaxTxns"
    ))
    max_burst_size: int = cfg_field(default=4096, dump=True, desc=(
        "Largest input burst the NI accepts, and the boundary a burst may not "
        "cross (the AXI 4 KB rule). Guarantees a burst targets a single node, "
        "so a wormhole packet is always single-destination. Checked against "
        "the memory map at construction and against each request at runtime "
        "(asserts builds). 0 disables the checks"
    ))
    wide_user_width: int = cfg_field(default=0, dump=True, desc=(
        "Bytes of AXI user bits on the wide input (AWUSER), 0 for none"
    ))
    wide_multicast: bool = cfg_field(default=False, dump=True, desc=(
        "Wide multicast (the RTL EnWideMulticast): a wide write whose user "
        "bits {collective_mask, collective_op} have the Multicast op goes to "
        "every node whose address matches it outside the mask bits"
    ))
    narrow_user_width: int = cfg_field(default=0, dump=True, desc=(
        "Bytes of AXI user bits on the narrow input (AWUSER), 0 for none"
    ))
    narrow_multicast: bool = cfg_field(default=False, dump=True, desc=(
        "Narrow multicast (the RTL EnNarrowMulticast), as the wide one"
    ))
    narrow_reduction: bool = cfg_field(default=False, dump=True, desc=(
        "Narrow reductions (the RTL EnLsbAnd and EnInt*): a narrow write whose "
        "user bits have a reduction op is one member's contribution, the "
        "members (the nodes whose ID matches the source's outside the mask "
        "bits) all writing to the same address of one of them, which gets "
        "the result, and each of them the write response"
    ))
    loopback: bool = cfg_field(default=False, dump=True, desc=(
        "The routers have the loopback (FloonocRouterV2Config.loopback): a "
        "multicast set may include its source"
    ))
    collective_x_offset: int = cfg_field(default=0, dump=True, desc=(
        "Address bit of the node X field the collective mask applies to (the "
        "RTL CollectiveSam mask_x offset)"
    ))
    collective_x_len: int = cfg_field(default=0, dump=True, desc="Bits of the node X field")
    collective_y_offset: int = cfg_field(default=0, dump=True, desc=(
        "Address bit of the node Y field (CollectiveSam mask_y offset)"
    ))
    collective_y_len: int = cfg_field(default=0, dump=True, desc="Bits of the node Y field")
    collective_x_base: int = cfg_field(default=0, dump=True, desc=(
        "X of the nodes whose X field is 0 (CollectiveSam mask_x base_id)"
    ))
    collective_y_base: int = cfg_field(default=0, dump=True, desc=(
        "Y of the nodes whose Y field is 0 (mask_y base_id)"
    ))
    mappings: list[FloonocMappingV2] = cfg_field(default_factory=list, init=False, desc=(
        "Memory map of the NoC, the same list for all its NIs (FloonocMemoryMapV2)"
    ))

    def set_memory_map(self, memory_map: 'FloonocMemoryMapV2'):
        """Make the NI use the memory map of its NoC, shared with the other NIs
        (the compiled tree holds it once)."""
        self.mappings = memory_map.mappings
        self._shared_memory_map = True

    def add_mapping(self, name: str, base: int, size: int, node_id: int, remove_offset: int=0):
        """Add a mapping to the memory map of this NI only, for an NI used
        outside of a NoC (e.g. a test bench). The NIs of a NoC get its shared
        map with set_memory_map instead."""
        if getattr(self, '_shared_memory_map', False):
            raise RuntimeError('Cannot add a mapping to an NI using the shared memory '
                'map of its NoC, add it to the NoC instead')
        mapping = FloonocMappingV2(name=name, base=base, size=size, node_id=node_id,
            remove_offset=remove_offset)
        mapping.adopt(self)
        self.mappings.append(mapping)


class FloonocMemoryMapV2(Config):
    """Memory map of a NoC: address range -> destination node, built once by the
    NoC and shared by all its NIs."""

    _defer_parent_init: ClassVar[bool] = True

    mappings: list[FloonocMappingV2] = cfg_field(default_factory=list, init=False, desc=(
        "Mappings, in the order the NIs look them up (the first matching one wins)"
    ))

    def add_mapping(self, name: str, base: int, size: int, node_id: int, remove_offset: int=0):
        mapping = FloonocMappingV2(name=name, base=base, size=size, node_id=node_id,
            remove_offset=remove_offset)
        mapping.adopt(self)
        self.mappings.append(mapping)


class FlooNocV2Collective:
    """Collective operations of a mesh (the RTL collective_cfg_t and
    CollectiveSam).

    A write with a collective op in its AXI user bits ({collective_mask,
    collective_op}, user_width bytes) applies to the nodes whose address
    matches it outside the mask bits (a multicast) or whose ID matches the
    source's outside them (the members of a reduction, all writing to the
    same address of one of them). The mask applies to the node X and Y
    fields of the addresses: x_len bits at x_offset, y_len bits at y_offset,
    the node at mesh position (x, y) owning the addresses with the values
    x - x_base and y - y_base (the RTL base_id: on the RTL the IDs are aligned
    on the mask, here the node positions may start anywhere, e.g. after a
    column of memory NIs).

    wide_multicast: multicast of the wide writes; narrow_multicast: of the
    narrow ones; narrow_reduction: barrier (LsbAnd) and integer reductions of
    the narrow writes, which need the loopback. loopback: the routers have it
    (the RTL NoLoopback = 0), a multicast set may include its source.
    """

    def __init__(self, user_width: int, x_offset: int, x_len: int, y_offset: int, y_len: int,
            wide_multicast: bool=True, narrow_multicast: bool=False,
            narrow_reduction: bool=False, loopback: bool=False, x_base: int=0,
            y_base: int=0):
        if narrow_reduction and not loopback:
            raise RuntimeError('FlooNoC reductions need the loopback')
        self.user_width = user_width
        self.x_offset = x_offset
        self.x_len = x_len
        self.y_offset = y_offset
        self.y_len = y_len
        self.wide_multicast = wide_multicast
        self.narrow_multicast = narrow_multicast
        self.narrow_reduction = narrow_reduction
        self.loopback = loopback
        self.x_base = x_base
        self.y_base = y_base

    @property
    def wide_user_width(self) -> int:
        return self.user_width if self.wide_multicast else 0

    @property
    def narrow_user_width(self) -> int:
        return self.user_width if self.narrow_multicast or self.narrow_reduction else 0

    def ni_fields(self) -> dict:
        """The fields of the NI config."""
        return dict(wide_user_width=self.wide_user_width, wide_multicast=self.wide_multicast,
            narrow_user_width=self.narrow_user_width, narrow_multicast=self.narrow_multicast,
            narrow_reduction=self.narrow_reduction, loopback=self.loopback,
            collective_x_offset=self.x_offset, collective_x_len=self.x_len,
            collective_y_offset=self.y_offset, collective_y_len=self.y_len,
            collective_x_base=self.x_base, collective_y_base=self.y_base)


class FloonocRouterV2(gvsoc.systree.Component):
    """One FlooNoC router (one physical network at one node).

    One 'floonoc_link' input and output per port of the config. Ports of
    absent neighbours are simply left unbound.
    """

    def __init__(self, parent: gvsoc.systree.Component, name, config: FloonocRouterV2Config):
        super().__init__(parent, name, config=config)

        self.add_sources(['pulp/floonoc_v2/floonoc_router_v2.cpp'])

        self.router_config = config

    def i_INPUT(self, port: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'input_{self.router_config.ports[port].name}',
            signature='floonoc_link')

    def o_OUTPUT(self, port: int, itf: gvsoc.systree.SlaveItf):
        self.itf_bind(f'output_{self.router_config.ports[port].name}', itf,
            signature='floonoc_link')


class FloonocNetworkInterfaceV2(gvsoc.systree.Component):
    """One FlooNoC network interface (network entry/exit point at one node).

    External ports speak the v2 io protocol; three 'floonoc_link' output ports
    inject into the routers of the req/rsp/wide networks and three input ports
    receive what they deliver.
    """

    def __init__(self, parent: gvsoc.systree.Component, name,
            config: FloonocNetworkInterfaceV2Config):
        super().__init__(parent, name, config=config)

        self.add_sources(['pulp/floonoc_v2/floonoc_network_interface_v2.cpp'])

        self.narrow_width = config.narrow_width
        self.wide_width = config.wide_width
        self.wide_user_width = config.wide_user_width
        self.narrow_user_width = config.narrow_user_width

    def i_NARROW_INPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'narrow_input', signature=IoV2Beat(self.narrow_width,
            user_width=self.narrow_user_width))

    def i_WIDE_INPUT(self) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, 'wide_input', signature=IoV2Beat(self.wide_width,
            user_width=self.wide_user_width))

    def o_NARROW_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('narrow_output', itf, signature=IoV2Beat(self.narrow_width))

    def o_WIDE_OUTPUT(self, itf: gvsoc.systree.SlaveItf):
        self.itf_bind('wide_output', itf, signature=IoV2Beat(self.wide_width))

    def i_LINK(self, nw: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'{_NW_NAMES[nw]}_link_in', signature='floonoc_link')

    def o_LINK(self, nw: int, itf: gvsoc.systree.SlaveItf):
        self.itf_bind(f'{_NW_NAMES[nw]}_link_out', itf, signature='floonoc_link')


class FloonocTileV2(gvsoc.systree.Component):
    """Composite grouping the routers and the NI of one mesh position.

    Pure grouping component with no behavior of its own: it only makes the
    GUI model view and the traces show the mesh as one block per tile
    (e.g. one per compute unit) instead of a flat sea of routers and NIs.
    Mesh links and external NI ports are passed through tile-level virtual
    ports, which the engine flattens away at binding time — the runtime
    connections (and so the timing) are identical to the ungrouped layout.

    Created by FlooNocV2MeshFabric when add_router() /
    add_network_interface() are called with a tile name; one tile per mesh
    position.
    """

    def __init__(self, parent: gvsoc.systree.Component, name, x: int, y: int):
        super().__init__(parent, name)

        self.x = x
        self.y = y
        # Filled by the mesh fabric.
        self.routers = None
        self.ni = None


class FlooNocV2MeshFabric:
    """FlooNoC v2 mesh builder.

    Plain helper (not a component): instantiates the routers, NIs and optional
    grouping tiles of a 2D mesh as children of ``container``, and binds the
    mesh together in finalize(). Two ways to use it:

    - Directly, with the surrounding component (e.g. the chip) as container:
      the mesh elements sit at the same hierarchy level as the units they
      serve, with no wrapping composite. The container must call
      ``fabric.finalize()`` from its own ``finalize()`` hook.

    - Through FlooNocV22dMeshNarrowWide, which wraps the fabric in a composite
      exposing the classic per-position ports and address-map API.
    """

    def __init__(self, container: gvsoc.systree.Component, narrow_width: int, wide_width: int,
            dim_x: int, dim_y: int, ni_outstanding_reqs: int=8, router_input_queue_size: int=2,
            mappings: dict=None, max_burst_size: int=4096,
            collective: FlooNocV2Collective=None):
        self.container = container
        # Wide multicast, None for none.
        self.collective = collective
        self.wide_user_width = collective.wide_user_width if collective is not None else 0
        self.narrow_user_width = collective.narrow_user_width if collective is not None else 0
        self.narrow_width = narrow_width
        self.wide_width = wide_width
        self.dim_x = dim_x
        self.dim_y = dim_y
        self.ni_outstanding_reqs = ni_outstanding_reqs
        self.router_input_queue_size = router_input_queue_size
        self.max_burst_size = max_burst_size

        # Memory map, name -> {base, size, x, y, remove_offset}. Distributed to
        # every NI in finalize(), so entries can keep being added after
        # construction.
        self.mappings = mappings if mappings is not None else {}

        # (x, y) -> [req, rsp, wide] router components / (NI component, tile).
        # Children are created eagerly in add_router()/add_network_interface();
        # only the link bindings are deferred to finalize().
        self._routers = {}
        self._nis = {}
        # Optional per-position grouping composites: tile name -> FloonocTileV2
        # and (x, y) -> tile of the routers there. Tile-level pass-through
        # ports are created eagerly (with the children) because composite
        # virtual ports must exist before the tree is built; the bindings
        # between tiles are deferred to finalize() like everything else.
        self._tiles = {}
        self._router_tiles = {}

    def add_mapping(self, name: str, base: int, size: int, x: int, y: int, remove_offset: int=0):
        self.mappings[name] = {'base': base, 'size': size, 'x': x, 'y': y,
            'remove_offset': remove_offset}

    def _router_config(self, x: int, y: int) -> FloonocRouterV2Config:
        return FloonocRouterV2Config.xy(x, y, self.dim_x, self.dim_y,
            queue_size=self.router_input_queue_size,
            loopback=self.collective is not None and self.collective.loopback,
            collective_x_base=self.collective.x_base if self.collective is not None else 0,
            collective_y_base=self.collective.y_base if self.collective is not None else 0)

    def _ni_config(self, x: int, y: int) -> FloonocNetworkInterfaceV2Config:
        return FloonocNetworkInterfaceV2Config(node_id=xy_node_id(x, y),
            narrow_width=self.narrow_width, wide_width=self.wide_width,
            ni_outstanding_reqs=self.ni_outstanding_reqs,
            max_burst_size=self.max_burst_size,
            **(self.collective.ni_fields() if self.collective is not None else {}))

    def _get_tile(self, name: str, x: int, y: int) -> FloonocTileV2:
        tile = self._tiles.get(name)
        if tile is None:
            tile = FloonocTileV2(self.container, name, x, y)
            self._tiles[name] = tile
        elif (tile.x, tile.y) != (x, y):
            raise RuntimeError(f'Tile {name} is at position ({tile.x}, {tile.y}), '
                f'cannot also be used at ({x}, {y}) — one tile per mesh position')
        return tile

    def add_router(self, x: int, y: int, tile: str=None):
        if (x, y) in self._routers:
            raise RuntimeError(f'Routers already added at position ({x}, {y})')
        if (x, y) in self._nis:
            raise RuntimeError(f'add_router must be called before '
                f'add_network_interface for position ({x}, {y})')

        if tile is None:
            self._routers[(x, y)] = [
                FloonocRouterV2(self.container, f'{_NW_ROUTER_PREFIXES[nw]}{x}_{y}',
                    config=self._router_config(x, y))
                for nw in range(len(_NW_NAMES))
            ]
            return

        tile_comp = self._get_tile(tile, x, y)
        routers = [
            FloonocRouterV2(tile_comp, f'{_NW_NAMES[nw]}_router',
                config=self._router_config(x, y))
            for nw in range(len(_NW_NAMES))
        ]
        self._routers[(x, y)] = routers
        self._router_tiles[(x, y)] = tile_comp
        tile_comp.routers = routers

        # Tile-level pass-throughs of the mesh link ports, for every direction
        # that can face another position of the mesh. finalize() binds tiles
        # together through these.
        neighbours = {DIR_RIGHT: (x+1, y), DIR_LEFT: (x-1, y), DIR_UP: (x, y+1), DIR_DOWN: (x, y-1)}
        for dir, (n_x, n_y) in neighbours.items():
            if 0 <= n_x < self.dim_x and 0 <= n_y < self.dim_y:
                for nw in range(len(_NW_NAMES)):
                    tile_comp.itf_bind(f'{_NW_NAMES[nw]}_input_{_DIR_NAMES[dir]}',
                        routers[nw].i_INPUT(dir), signature='floonoc_link',
                        composite_bind=True)
                    routers[nw].o_OUTPUT(dir, gvsoc.systree.SlaveItf(tile_comp,
                        f'{_NW_NAMES[nw]}_output_{_DIR_NAMES[dir]}', signature='floonoc_link'))

    def add_network_interface(self, x: int, y: int, tile: str=None):
        tile_comp = self._get_tile(tile, x, y) if tile is not None else None

        if (x, y) in self._routers and self._router_tiles.get((x, y)) is not tile_comp:
            raise RuntimeError(f'Routers and NI at position ({x}, {y}) must use '
                'the same tile')

        if tile_comp is None:
            ni = FloonocNetworkInterfaceV2(self.container, f'ni_{x}_{y}',
                config=self._ni_config(x, y))
        else:
            ni = FloonocNetworkInterfaceV2(tile_comp, 'ni', config=self._ni_config(x, y))
            tile_comp.ni = ni

            # Chain the NI's external ports through the tile.
            tile_comp.itf_bind('narrow_input', ni.i_NARROW_INPUT(),
                signature=IoV2Beat(self.narrow_width, user_width=self.narrow_user_width),
                composite_bind=True)
            tile_comp.itf_bind('wide_input', ni.i_WIDE_INPUT(),
                signature=IoV2Beat(self.wide_width, user_width=self.wide_user_width),
                composite_bind=True)
            ni.o_NARROW_OUTPUT(gvsoc.systree.SlaveItf(tile_comp, 'narrow_output',
                signature=IoV2Beat(self.narrow_width)))
            ni.o_WIDE_OUTPUT(gvsoc.systree.SlaveItf(tile_comp, 'wide_output',
                signature=IoV2Beat(self.wide_width)))

            # Border NI (no router in this tile): its mesh links leave the tile,
            # so they also need tile-level pass-throughs.
            if self._router_tiles.get((x, y)) is not tile_comp:
                for nw in range(len(_NW_NAMES)):
                    tile_comp.itf_bind(f'{_NW_NAMES[nw]}_ni_link_in', ni.i_LINK(nw),
                        signature='floonoc_link', composite_bind=True)
                    ni.o_LINK(nw, gvsoc.systree.SlaveItf(tile_comp,
                        f'{_NW_NAMES[nw]}_ni_link_out', signature='floonoc_link'))

        self._nis[(x, y)] = (ni, tile_comp)

    def i_NARROW_INPUT(self, x: int, y: int) -> gvsoc.systree.SlaveItf:
        """Bindable narrow input of the NI at (x, y) — the tile port when tiled."""
        ni, tile = self._nis[(x, y)]
        if tile is not None:
            return gvsoc.systree.SlaveItf(tile, 'narrow_input',
                signature=IoV2Beat(self.narrow_width, user_width=self.narrow_user_width))
        return ni.i_NARROW_INPUT()

    def i_WIDE_INPUT(self, x: int, y: int) -> gvsoc.systree.SlaveItf:
        """Bindable wide input of the NI at (x, y) — the tile port when tiled."""
        ni, tile = self._nis[(x, y)]
        if tile is not None:
            return gvsoc.systree.SlaveItf(tile, 'wide_input',
                signature=IoV2Beat(self.wide_width, user_width=self.wide_user_width))
        return ni.i_WIDE_INPUT()

    def o_NARROW_BIND(self, itf: gvsoc.systree.SlaveItf, x: int, y: int):
        """Bind the narrow output of the NI at (x, y) — through its tile when tiled."""
        ni, tile = self._nis[(x, y)]
        comp = tile if tile is not None else ni
        comp.itf_bind('narrow_output', itf, signature=IoV2Beat(self.narrow_width))

    def o_WIDE_BIND(self, itf: gvsoc.systree.SlaveItf, x: int, y: int):
        """Bind the wide output of the NI at (x, y) — through its tile when tiled."""
        ni, tile = self._nis[(x, y)]
        comp = tile if tile is not None else ni
        comp.itf_bind('wide_output', itf, signature=IoV2Beat(self.wide_width))

    def _ni_router_pos(self, x: int, y: int):
        """Position of the router an NI attaches to.

        NIs on tiles without a router (mesh borders) attach to the nearest
        adjacent router: x+1 first, then x-1, y+1, y-1.
        """
        r_x, r_y = x, y
        if (r_x, r_y) not in self._routers:
            r_x = x + 1

            if x == self.dim_x - 1 or (r_x, r_y) not in self._routers:
                r_x = x - 1

                if x == 0 or (r_x, r_y) not in self._routers:
                    r_x = x
                    r_y = y + 1

                    if y >= self.dim_y - 1 or (r_x, r_y) not in self._routers:
                        r_y = y - 1
                        if y == 0:
                            r_x = x
                            r_y = y

        if (r_x, r_y) not in self._routers:
            raise RuntimeError(f'No router found for network interface (position: ({x}, {y}))')

        return r_x, r_y

    @staticmethod
    def _dir_from(router_x: int, router_y: int, from_x: int, from_y: int) -> int:
        """Direction of a router port serving position (from_x, from_y)."""
        if from_x != router_x:
            return DIR_LEFT if from_x < router_x else DIR_RIGHT
        elif from_y != router_y:
            return DIR_DOWN if from_y < router_y else DIR_UP
        else:
            return DIR_LOCAL

    def _router_in_itf(self, pos, nw: int, dir: int) -> gvsoc.systree.SlaveItf:
        """Bindable input of a position's router — the tile port when tiled."""
        tile = self._router_tiles.get(pos)
        if tile is not None:
            return gvsoc.systree.SlaveItf(tile,
                f'{_NW_NAMES[nw]}_input_{_DIR_NAMES[dir]}', signature='floonoc_link')
        return self._routers[pos][nw].i_INPUT(dir)

    def _router_out_bind(self, pos, nw: int, dir: int, itf: gvsoc.systree.SlaveItf):
        """Bind a position's router output — through the tile port when tiled."""
        tile = self._router_tiles.get(pos)
        if tile is not None:
            tile.itf_bind(f'{_NW_NAMES[nw]}_output_{_DIR_NAMES[dir]}', itf,
                signature='floonoc_link')
        else:
            self._routers[pos][nw].o_OUTPUT(dir, itf)

    def finalize(self):
        # The X extent of the routers, for the routing to the NIs of the
        # West/East borders, which have no router.
        if self._routers:
            min_x = min(x for x, _ in self._routers)
            max_x = max(x for x, _ in self._routers)
            for routers in self._routers.values():
                for router in routers:
                    router.router_config.router_min_x = min_x
                    router.router_config.router_max_x = max_x

        # Every NI uses the full memory map so it can translate addresses to
        # mesh positions on its own. The map is built once, here so callers can
        # keep adding mappings after construction, and shared by all the NIs.
        # Entries are sorted by name: the NI takes the first matching one, and
        # callers rely on this order. A negative x is a FlooNocV2Direction: the
        # target is reached by leaving the mesh in that direction.
        memory_map = FloonocMemoryMapV2()
        for name, mapping in sorted(self.mappings.items()):
            x, y = mapping['x'], mapping['y']
            node_id = x if x < 0 else xy_node_id(x, y)
            memory_map.add_mapping(name, base=mapping['base'], size=mapping['size'],
                node_id=node_id, remove_offset=mapping['remove_offset'])
        for ni, _tile in self._nis.values():
            ni.get_config().set_memory_map(memory_map)

        # Router meshes: bind each router's directional outputs to the
        # matching input of the neighbouring router of the same network.
        # Directions with no router are left for the NI attachment below
        # (border NIs) or stay unbound (mesh edges).
        for (x, y), routers in self._routers.items():
            neighbours = {DIR_RIGHT: (x+1, y), DIR_LEFT: (x-1, y), DIR_UP: (x, y+1), DIR_DOWN: (x, y-1)}
            for dir, pos in neighbours.items():
                if pos in self._routers:
                    for nw in range(len(_NW_NAMES)):
                        self._router_out_bind((x, y), nw, dir,
                            self._router_in_itf(pos, nw, _DIR_OPPOSITE[dir]))

        # NI attachment: each NI injects into and receives from the routers of
        # the three networks at its attachment position, through the router
        # ports facing the NI's own position (LOCAL for same-tile NIs, the
        # facing directional ports for border NIs).
        for (x, y), (ni, ni_tile) in self._nis.items():
            r_pos = self._ni_router_pos(x, y)
            dir = self._dir_from(*r_pos, x, y)

            if ni_tile is not None and ni_tile is self._router_tiles.get(r_pos):
                # NI and routers grouped in the same tile: plain sibling
                # bindings inside the tile.
                for nw in range(len(_NW_NAMES)):
                    router = self._routers[r_pos][nw]
                    ni.o_LINK(nw, router.i_INPUT(dir))
                    router.o_OUTPUT(dir, ni.i_LINK(nw))
            else:
                # Flat NI, or border NI in its own tile: bind through the
                # tile-level pass-throughs of whichever side is tiled.
                for nw in range(len(_NW_NAMES)):
                    in_itf = self._router_in_itf(r_pos, nw, dir)
                    if ni_tile is not None:
                        ni_tile.itf_bind(f'{_NW_NAMES[nw]}_ni_link_out', in_itf,
                            signature='floonoc_link')
                        ni_in_itf = gvsoc.systree.SlaveItf(ni_tile,
                            f'{_NW_NAMES[nw]}_ni_link_in', signature='floonoc_link')
                    else:
                        ni.o_LINK(nw, in_itf)
                        ni_in_itf = ni.i_LINK(nw)
                    self._router_out_bind(r_pos, nw, dir, ni_in_itf)


class FlooNocV22dMeshNarrowWide(gvsoc.systree.Component):
    """FlooNoC v2 (io v2 protocol) instance for a 2D mesh.

    Mirrors the v1 FlooNoc2dMeshNarrowWide generator API: a composite wrapping
    a FlooNocV2MeshFabric, exposing per-position external ports and the
    address-map API. add_router() and add_network_interface() instantiate real
    router/NI components (optionally grouped into per-position tiles), and
    finalize() binds the mesh together with 'floonoc_link' ports. External
    ports speak the v2 io protocol (vp/itf/io_v2.hpp) — burst beats with
    is_first/is_last/burst_id and the retry() deny handshake.
    """
    def __init__(self, parent: gvsoc.systree.Component, name, narrow_width: int, wide_width:int,
            dim_x: int, dim_y:int, ni_outstanding_reqs: int=8, router_input_queue_size: int=2,
            max_burst_size: int=4096, collective: FlooNocV2Collective=None):
        super().__init__(parent, name)

        self.add_property('mappings', {})
        self.add_property('routers', [])
        self.add_property('network_interfaces', [])
        self.add_property('ni_outstanding_reqs', ni_outstanding_reqs)
        self.add_property('narrow_width', narrow_width)
        self.add_property('wide_width', wide_width)
        self.add_property('dim_x', dim_x)
        self.add_property('dim_y', dim_y)
        self.add_property('router_input_queue_size', router_input_queue_size)
        self.wide_user_width = collective.wide_user_width if collective is not None else 0
        self.narrow_user_width = collective.narrow_user_width if collective is not None else 0

        # The fabric shares the 'mappings' property dict so both o_MAP-style
        # calls and direct property pokes keep feeding the NIs.
        self._fabric = FlooNocV2MeshFabric(self, narrow_width=narrow_width,
            wide_width=wide_width, dim_x=dim_x, dim_y=dim_y,
            ni_outstanding_reqs=ni_outstanding_reqs,
            router_input_queue_size=router_input_queue_size,
            mappings=self.get_property('mappings'), max_burst_size=max_burst_size,
            collective=collective)

    def __add_mapping(self, name: str, base: int, size: int, x: int, y: int, remove_offset:int =0):
        self._fabric.add_mapping(name, base=base, size=size, x=x, y=y, remove_offset=remove_offset)

    def add_router(self, x: int, y: int, tile: str=None):
        self.get_property('routers').append([x, y])
        self._fabric.add_router(x, y, tile=tile)

    def add_network_interface(self, x: int, y: int, tile: str=None):
        self.get_property('network_interfaces').append([x, y])
        self._fabric.add_network_interface(x, y, tile=tile)

        # External port pass-throughs at noc level. These must be registered
        # eagerly (not in finalize) so the composite-level virtual ports are
        # part of the generated ports list.
        narrow_width = self.get_property('narrow_width')
        wide_width = self.get_property('wide_width')
        self.itf_bind(f'narrow_input_{x}_{y}', self._fabric.i_NARROW_INPUT(x, y),
            signature=IoV2Beat(narrow_width, user_width=self.narrow_user_width), composite_bind=True)
        self.itf_bind(f'wide_input_{x}_{y}', self._fabric.i_WIDE_INPUT(x, y),
            signature=IoV2Beat(wide_width, user_width=self.wide_user_width), composite_bind=True)
        self._fabric.o_NARROW_BIND(gvsoc.systree.SlaveItf(self, f'ni_narrow_{x}_{y}',
            signature=IoV2Beat(narrow_width)), x, y)
        self._fabric.o_WIDE_BIND(gvsoc.systree.SlaveItf(self, f'ni_wide_{x}_{y}',
            signature=IoV2Beat(wide_width)), x, y)

    def o_NARROW_MAP(self, itf: gvsoc.systree.SlaveItf, base: int, size: int,
            x: int, y: int, name: str=None, rm_base: bool=False, remove_offset:int =0):
        if name is None:
            name = itf.component.name
        if rm_base and remove_offset == 0:
            remove_offset = base
        self.__add_mapping(f"narrow_{name}", base=base, size=size, x=x, y=y, remove_offset=remove_offset)
        self.itf_bind(f"ni_narrow_{x}_{y}", itf, signature=IoV2Beat(self.get_property('narrow_width')))

    def o_WIDE_BIND(self, itf: gvsoc.systree.SlaveItf, x: int, y: int):
        self.itf_bind(f"ni_wide_{x}_{y}", itf, signature=IoV2Beat(self.get_property('wide_width')))

    def o_NARROW_BIND(self, itf: gvsoc.systree.SlaveItf, x: int, y: int):
        self.itf_bind(f"ni_narrow_{x}_{y}", itf, signature=IoV2Beat(self.get_property('narrow_width')))

    def o_MAP_DIR(self, base: int, size: int, dir: FlooNocV2Direction, name: str,
            rm_base: bool=False, remove_offset:int =0):
        if rm_base and remove_offset == 0:
            remove_offset = base
        self.__add_mapping(f"ni_{name}", base=base, size=size, x=dir, y=0, remove_offset=remove_offset)

    def o_MAP(self, base: int, size: int,
            x: int, y: int,
            rm_base: bool=False, remove_offset:int =0):
        if rm_base and remove_offset == 0:
            remove_offset = base
        self.__add_mapping(f"ni_{x}_{y}", base=base, size=size, x=x, y=y, remove_offset=remove_offset)

    def i_NARROW_INPUT(self, x: int, y: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'narrow_input_{x}_{y}',
            signature=IoV2Beat(self.get_property('narrow_width'), user_width=self.narrow_user_width))

    def i_WIDE_INPUT(self, x: int, y: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'wide_input_{x}_{y}',
            signature=IoV2Beat(self.get_property('wide_width'), user_width=self.wide_user_width))

    def finalize(self):
        self._fabric.finalize()


class FlooNocV2ClusterGridNarrowWide(FlooNocV22dMeshNarrowWide):
    """FlooNoC v2 instance for a grid of clusters (mirrors v1's variant).

    With tiles=True, the routers and NI of each position are grouped into a
    per-position FloonocTileV2 composite (tile_x_y) for GUI/trace clarity.
    """
    def __init__(self, parent: gvsoc.systree.Component, name, wide_width: int, narrow_width:int, nb_x_clusters: int,
            nb_y_clusters, router_input_queue_size=2, ni_outstanding_reqs: int=2,
            tiles: bool=False, max_burst_size: int=4096):
        super().__init__(parent, name, wide_width=wide_width, narrow_width=narrow_width,
            dim_x=nb_x_clusters+2, dim_y=nb_y_clusters+2,
            router_input_queue_size=router_input_queue_size,
            ni_outstanding_reqs=ni_outstanding_reqs, max_burst_size=max_burst_size)

        def tile_name(x, y):
            return f'tile_{x}_{y}' if tiles else None

        for tile_x in range(0, nb_x_clusters):
            for tile_y in range(0, nb_y_clusters):
                self.add_router(tile_x+1, tile_y+1, tile=tile_name(tile_x+1, tile_y+1))
        for tile_x in range(0, nb_x_clusters+2):
            for tile_y in range(0, nb_y_clusters+2):
                if not ((tile_x == 0 and tile_y == 0) or (tile_x == 0 and tile_y == nb_y_clusters+1) \
                        or (tile_x == nb_x_clusters+1 and tile_y == 0) or \
                        (tile_x == nb_x_clusters+1 and tile_y == nb_y_clusters+1)):
                    self.add_network_interface(tile_x, tile_y, tile=tile_name(tile_x, tile_y))

    def i_CLUSTER_NARROW_INPUT(self, x: int, y: int) -> gvsoc.systree.SlaveItf:
        return self.i_NARROW_INPUT(x+1, y+1)

    def i_CLUSTER_WIDE_INPUT(self, x: int, y: int) -> gvsoc.systree.SlaveItf:
        return self.i_WIDE_INPUT(x+1, y+1)


class FlooNocV2GraphFabric:
    """FlooNoC v2 builder for an arbitrary topology.

    Plain helper (not a component), like FlooNocV2MeshFabric: instantiates
    the routers and NIs as children of ``container``, binds them as links are
    added, and builds the routing tables in finalize(), which the container
    must call from its own finalize() hook.

    A node can instead be placed in a tile, a composite child of
    ``container`` given by the caller, which can also hold what the node
    serves (e.g. a compute cluster with its NI and router): the GUI model view
    then shows the topology as one box per tile. A tile holds at most one
    router node and one NI node, named after their network ('req_router', ...,
    'ni'). Links leaving a tile go through tile-level ports, which the engine
    flattens away at binding time: the timing is the same as without tiles.

    Nodes are routers and NIs sharing one integer node ID space. Links are
    bidirectional; each router gets one port per link, in link order, named
    after the node on the other side. Routers use ID-table routing (the RTL
    IdTable): the tables come from a routing algorithm of
    floonoc_v2_routing, run on the topology at finalize() time, and are
    checked for unreachable destinations, loops and deadlocks (see
    floonoc_v2_routing.check_routes).

    Parameters
    ----------
    routing: str | dict | callable
        Routing algorithm: a floonoc_v2_routing.GENERATORS name
        ('shortest_path', 'up_down', 'multi_tree', 'dimension_order',
        'hexamesh'), an explicit next-hop table {router: {dest: next_node}}
        (IDs or names), or a callable taking the Topology and returning the
        next-hop tables.
    routing_args: dict
        Extra keyword arguments of the routing algorithm (e.g. order='yx'
        for dimension_order).
    allow_deadlock: bool
        Accept tables whose channel dependency graph has cycles. For
        exploration only: such a network can deadlock under load.
    """

    def __init__(self, container: gvsoc.systree.Component, narrow_width: int, wide_width: int,
            ni_outstanding_reqs: int=8, router_input_queue_size: int=2,
            max_burst_size: int=4096, routing='shortest_path', routing_args: dict=None,
            allow_deadlock: bool=False):
        self.container = container
        self.narrow_width = narrow_width
        self.wide_width = wide_width
        self.ni_outstanding_reqs = ni_outstanding_reqs
        self.router_input_queue_size = router_input_queue_size
        self.max_burst_size = max_burst_size
        self.routing = routing
        self.routing_args = routing_args if routing_args is not None else {}
        self.allow_deadlock = allow_deadlock

        self.topology = floonoc_v2_routing.Topology()
        # node ID -> [req, rsp, wide] routers / NI
        self._routers = {}
        self._nis = {}
        # node ID -> tile of the node, None when directly in the container
        self._tiles = {}
        # tile -> kinds of nodes it holds ('router', 'ni')
        self._tile_kinds = {}
        # (src, dst) -> pipeline stages of the link direction src -> dst
        self._link_stages = {}
        self.mappings = {}
        # Every NI-to-NI route, filled by finalize(), for inspection.
        self.routes = None

    @property
    def fabric(self) -> 'FlooNocV2GraphFabric':
        # load_floogen() takes a FlooNocV2Graph or a fabric
        return self

    def _node_parent(self, node_id: int, kind: str, tile) -> gvsoc.systree.Component:
        """Component to create a node in, and record its tile."""
        self._tiles[node_id] = tile
        if tile is None:
            return self.container
        if tile.parent is not self.container:
            raise RuntimeError(f'Tile {tile.get_path()} must be a child of the NoC container')
        kinds = self._tile_kinds.setdefault(tile, set())
        if kind in kinds:
            raise RuntimeError(f'Tile {tile.get_path()} already holds a {kind} node')
        kinds.add(kind)
        return tile

    def add_router(self, node_id: int, name: str=None, coord: tuple=None, tile=None):
        """Add a router node (one router per physical network).

        coord gives the router coordinates used by the coordinate-based
        routing algorithms (dimension_order, hexamesh). tile is the
        composite to create the routers in (see the class description).
        """
        if name is None:
            name = f'router_{node_id}'
        self.topology.add_router(node_id, name, coord)
        parent = self._node_parent(node_id, 'router', tile)
        self._routers[node_id] = [
            FloonocRouterV2(parent,
                f'{_NW_NAMES[nw]}_router' if tile is not None else f'{_NW_NAMES[nw]}_{name}',
                config=FloonocRouterV2Config(route_algo=ROUTE_ID_TABLE,
                    queue_size=self.router_input_queue_size))
            for nw in range(len(_NW_NAMES))
        ]

    def add_network_interface(self, node_id: int, name: str=None, tile=None):
        """Add an NI node. It must be linked to exactly one router.

        tile is the composite to create the NI in (see the class
        description).
        """
        if name is None:
            name = f'ni_{node_id}'
        self.topology.add_ni(node_id, name)
        parent = self._node_parent(node_id, 'ni', tile)
        self._nis[node_id] = FloonocNetworkInterfaceV2(parent,
            'ni' if tile is not None else name,
            config=FloonocNetworkInterfaceV2Config(node_id=node_id,
                narrow_width=self.narrow_width, wide_width=self.wide_width,
                ni_outstanding_reqs=self.ni_outstanding_reqs,
                max_burst_size=self.max_burst_size))

    def add_link(self, node_a: int, node_b: int, stages: int=0, stages_back: int=None):
        """Link two nodes in both directions.

        stages adds pipeline stages on the link from node_a to node_b, and
        stages_back from node_b to node_a (same as stages if None). Stages
        are only modelled on links into a router: a link direction ending in
        an NI must have none.
        """
        if stages_back is None:
            stages_back = stages
        self.topology.add_link(node_a, node_b)
        for src, dst, nb_stages in ((node_a, node_b, stages), (node_b, node_a, stages_back)):
            if nb_stages < 0:
                raise RuntimeError(f'Negative stages on link {src} -> {dst}')
            if nb_stages > 0 and dst in self._nis:
                raise RuntimeError(f'Link {self.topology.name(src)} -> '
                    f'{self.topology.name(dst)}: pipeline stages on a link into an NI '
                    'are not modelled')
            self._link_stages[(src, dst)] = nb_stages

        self._bind_link(node_a, node_b)
        self._bind_link(node_b, node_a)

    def _node_input(self, node_id: int, nw: int, peer: int) -> gvsoc.systree.SlaveItf:
        """Input of a node, on network nw, of the link coming from peer."""
        if node_id in self._routers:
            # Router ports are named after the neighbour (see finalize())
            return gvsoc.systree.SlaveItf(self._routers[node_id][nw],
                f'input_{self.topology.name(peer)}', signature='floonoc_link')
        return self._nis[node_id].i_LINK(nw)

    def _node_output_bind(self, node_id: int, nw: int, peer: int, itf: gvsoc.systree.SlaveItf):
        """Bind the output of a node, on network nw, of the link going to peer."""
        if node_id in self._routers:
            self._routers[node_id][nw].itf_bind(f'output_{self.topology.name(peer)}', itf,
                signature='floonoc_link')
        else:
            self._nis[node_id].o_LINK(nw, itf)

    def _bind_link(self, src: int, dst: int):
        """Bind the link direction src -> dst on every network, through the
        tile-level ports of the tiles it leaves and enters."""
        src_tile, dst_tile = self._tiles[src], self._tiles[dst]
        for nw in range(len(_NW_NAMES)):
            input_itf = self._node_input(dst, nw, src)
            if dst_tile is not None and dst_tile is not src_tile:
                port = f'{_NW_NAMES[nw]}_in_{self.topology.name(src)}'
                dst_tile.itf_bind(port, input_itf, signature='floonoc_link',
                    composite_bind=True)
                input_itf = gvsoc.systree.SlaveItf(dst_tile, port, signature='floonoc_link')

            if src_tile is not None and src_tile is not dst_tile:
                port = f'{_NW_NAMES[nw]}_out_{self.topology.name(dst)}'
                self._node_output_bind(src, nw, dst,
                    gvsoc.systree.SlaveItf(src_tile, port, signature='floonoc_link'))
                src_tile.itf_bind(port, input_itf, signature='floonoc_link')
            else:
                self._node_output_bind(src, nw, dst, input_itf)

    def set_port_order(self, node_id: int, neighbours: list[int]):
        """Set the port order of a router (default: link order).

        The port order is the round-robin arbitration order, so it matters
        when mirroring an RTL router. neighbours lists the node IDs of all
        the router's neighbours.
        """
        self.topology.set_port_order(node_id, neighbours)

    def add_mapping(self, name: str, base: int, size: int, node_id: int, remove_offset: int=0):
        """Route the address range [base, base+size) to NI node_id."""
        self.mappings[name] = {'base': base, 'size': size, 'node_id': node_id,
            'remove_offset': remove_offset}

    def i_NARROW_INPUT(self, node_id: int) -> gvsoc.systree.SlaveItf:
        return self._nis[node_id].i_NARROW_INPUT()

    def i_WIDE_INPUT(self, node_id: int) -> gvsoc.systree.SlaveItf:
        return self._nis[node_id].i_WIDE_INPUT()

    def o_NARROW_BIND(self, itf: gvsoc.systree.SlaveItf, node_id: int):
        self._nis[node_id].o_NARROW_OUTPUT(itf)

    def o_WIDE_BIND(self, itf: gvsoc.systree.SlaveItf, node_id: int):
        self._nis[node_id].o_WIDE_OUTPUT(itf)

    def compute_routing(self) -> dict:
        """Run the routing algorithm and return the next-hop tables."""
        topo = self.topology
        if isinstance(self.routing, str):
            generator = floonoc_v2_routing.GENERATORS.get(self.routing)
            if generator is None:
                raise RuntimeError(f'Unknown routing algorithm {self.routing!r}, available: '
                    f'{list(floonoc_v2_routing.GENERATORS)}')
            return generator(topo, **self.routing_args)
        if isinstance(self.routing, dict):
            return floonoc_v2_routing.next_hops(topo, self.routing)
        return self.routing(topo, **self.routing_args)

    def finalize(self):
        topo = self.topology
        topo.check()
        tables = self.compute_routing()
        self.routes = floonoc_v2_routing.check_routes(topo, tables,
            allow_deadlock=self.allow_deadlock)

        # One memory map for the whole NoC, shared by all the NIs
        memory_map = FloonocMemoryMapV2()
        for name, mapping in sorted(self.mappings.items()):
            if mapping['node_id'] not in self._nis:
                raise RuntimeError(f'Mapping {name} targets node {mapping["node_id"]}, '
                    'which is not an NI')
            memory_map.add_mapping(name, base=mapping['base'], size=mapping['size'],
                node_id=mapping['node_id'], remove_offset=mapping['remove_offset'])
        for ni in self._nis.values():
            ni.get_config().set_memory_map(memory_map)

        # One port per link, in port order, named after the neighbour (the
        # links are bound in add_link() through these names). The table maps
        # each destination NI to the port facing its next hop.
        for node_id, routers in self._routers.items():
            neighbours = topo.adj[node_id]
            for router in routers:
                config = router.router_config
                for neighbour in neighbours:
                    config.add_port(topo.name(neighbour),
                        stages=self._link_stages[(neighbour, node_id)])
                for dest, next_node in tables[node_id].items():
                    config.add_route(dest, neighbours.index(next_node))


class FlooNocV2Graph(gvsoc.systree.Component):
    """FlooNoC v2 instance for an arbitrary topology.

    Composite wrapping a FlooNocV2GraphFabric, exposing per-NI external ports
    and the address-map API, like FlooNocV22dMeshNarrowWide does for the 2D
    mesh. The topology is either built with add_router() /
    add_network_interface() / add_link(), or loaded from a FlooGen
    description with load_floogen().

    See FlooNocV2GraphFabric for the routing parameters.
    """

    def __init__(self, parent: gvsoc.systree.Component, name, narrow_width: int, wide_width: int,
            ni_outstanding_reqs: int=8, router_input_queue_size: int=2,
            max_burst_size: int=4096, routing='shortest_path', routing_args: dict=None,
            allow_deadlock: bool=False):
        super().__init__(parent, name)

        self.narrow_width = narrow_width
        self.wide_width = wide_width
        self._fabric = FlooNocV2GraphFabric(self, narrow_width=narrow_width,
            wide_width=wide_width, ni_outstanding_reqs=ni_outstanding_reqs,
            router_input_queue_size=router_input_queue_size, max_burst_size=max_burst_size,
            routing=routing, routing_args=routing_args, allow_deadlock=allow_deadlock)
        # Node name -> node ID, filled by load_floogen().
        self.id_map = {}

    @property
    def fabric(self) -> FlooNocV2GraphFabric:
        return self._fabric

    def add_router(self, node_id: int, name: str=None, coord: tuple=None):
        self._fabric.add_router(node_id, name=name, coord=coord)

    def add_network_interface(self, node_id: int, name: str=None):
        self._fabric.add_network_interface(node_id, name=name)

        # External port pass-throughs at noc level, registered eagerly so the
        # composite-level virtual ports are part of the generated ports list.
        self.itf_bind(f'narrow_input_{node_id}', self._fabric.i_NARROW_INPUT(node_id),
            signature=IoV2Beat(self.narrow_width), composite_bind=True)
        self.itf_bind(f'wide_input_{node_id}', self._fabric.i_WIDE_INPUT(node_id),
            signature=IoV2Beat(self.wide_width), composite_bind=True)
        self._fabric.o_NARROW_BIND(gvsoc.systree.SlaveItf(self, f'ni_narrow_{node_id}',
            signature=IoV2Beat(self.narrow_width)), node_id)
        self._fabric.o_WIDE_BIND(gvsoc.systree.SlaveItf(self, f'ni_wide_{node_id}',
            signature=IoV2Beat(self.wide_width)), node_id)

    def add_link(self, node_a: int, node_b: int, stages: int=0, stages_back: int=None):
        self._fabric.add_link(node_a, node_b, stages=stages, stages_back=stages_back)

    def set_port_order(self, node_id: int, neighbours: list[int]):
        self._fabric.set_port_order(node_id, neighbours)

    def load_floogen(self, network_path: str, routing_path: str=None,
            link_latencies_path: str=None, default_link_latency: int=1) -> dict:
        """Build the topology from a FlooGen network description.

        See floonoc_v2_floogen.load_floogen() for the parameters. Returns (and keeps in
        id_map) the node name -> node ID map.
        """
        self.id_map = load_floogen(self, network_path, routing_path=routing_path,
            link_latencies_path=link_latencies_path,
            default_link_latency=default_link_latency)
        return self.id_map

    def o_MAP(self, base: int, size: int, node_id: int, name: str=None,
            rm_base: bool=False, remove_offset: int=0):
        """Route the address range [base, base+size) to NI node_id."""
        if name is None:
            name = f'ni_{node_id}_{base:x}'
        if rm_base and remove_offset == 0:
            remove_offset = base
        self._fabric.add_mapping(name, base=base, size=size, node_id=node_id,
            remove_offset=remove_offset)

    def o_NARROW_MAP(self, itf: gvsoc.systree.SlaveItf, base: int, size: int, node_id: int,
            name: str=None, rm_base: bool=False, remove_offset: int=0):
        """Route an address range to NI node_id and bind its narrow output to itf."""
        if name is None:
            name = itf.component.name
        self.o_MAP(base, size, node_id, name=f'narrow_{name}', rm_base=rm_base,
            remove_offset=remove_offset)
        self.o_NARROW_BIND(itf, node_id)

    def o_NARROW_BIND(self, itf: gvsoc.systree.SlaveItf, node_id: int):
        self.itf_bind(f'ni_narrow_{node_id}', itf, signature=IoV2Beat(self.narrow_width))

    def o_WIDE_BIND(self, itf: gvsoc.systree.SlaveItf, node_id: int):
        self.itf_bind(f'ni_wide_{node_id}', itf, signature=IoV2Beat(self.wide_width))

    def i_NARROW_INPUT(self, node_id: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'narrow_input_{node_id}',
            signature=IoV2Beat(self.narrow_width))

    def i_WIDE_INPUT(self, node_id: int) -> gvsoc.systree.SlaveItf:
        return gvsoc.systree.SlaveItf(self, f'wide_input_{node_id}',
            signature=IoV2Beat(self.wide_width))

    def finalize(self):
        self._fabric.finalize()

