# MXCore GVSoC model

GVSoC model of the MXCore matrix accelerator: MMIO control, buffering, TCDM
transfers, GEMM with FP32 accumulation and optional C preload, and output
quantization. Standalone FP32/BF16 quantization is also supported.

Supported computation formats:

- Input: `fp4` (E2M1), `fp8` (E5M2), `fp8alt` (E4M3).
- Output: `fp4`, `fp8`, `fp8alt`, `fp32`, `bf16`.

For the Make/TB options below, use `e4m3` to select `fp8alt`.

| Files / directory | Purpose |
| --- | --- |
| `mxcore.{py,cpp,hpp}` | Component configuration and accelerator model using the `io` interface. |
| `mxcore_v2.{py,cpp,hpp}` | Accelerator model using `io_v2`. |
| `input_fmt.*`, `mxdotp.*`, `quantizer.*` | Shared format decoding, dot-product arithmetic, and output conversion. |
| [tests/mxcore/tb](../../tests/mxcore/tb), [tests/mxcore/tb_v2](../../tests/mxcore/tb_v2) | Standalone testbenches for `io` and `io_v2`, with memory models, result checking, and timing reports. |
| `PyGolden/` | Python reference model and input/golden test-data generators. |
| `testdata/input/`, `testdata/golden/` | Shared generated memory images and expected results; ignored by Git. |

## Run the MXCore tests

With the GVSoC environment set up, run both tests from the PULP repository
root (`gvsoc/pulp`).

```sh
gvtest --testset tests/testset.cfg --test pulp:mxcore run summary
```

`pulp:mxcore:io` and `pulp:mxcore:io_v2` check the same FP4 GEMM with
`vs=1`, `npe=1`, and `reuse=1`. The input and expected output are included
in [tests/mxcore](../../tests/mxcore).

## Run a custom case

Install PyGolden's `numpy` and `mpmath`. Run the remaining commands from
`pulp/mxcore` in the PULP repository.

The TB needs an input memory image containing 32-bit hexadecimal words and a
golden file containing the expected output. If you need data for a particular
matrix shape or hardware configuration, use PyGolden to generate both. For
example, the command below generates FP8 data for a `4 x 32` matrix multiplied
by a `32 x 4` matrix, using `vs=8` (--mxdotp_vector_size) byte lanes, `npe=4` (--num_mx_units) parallel dot products,
`reuse=4` (--num_out_buffers) rows, and the default 32 input bytes per scale (--mx_block_size). It also generates
golden results for the supported output formats. The Configuration table below
maps the PyGolden argument names to the TB options.

```sh
python3 -m PyGolden.tests --memory_export --data_type FP8 \
  --gemm_mdim 4 --gemm_kdim 32 --gemm_ndim 4 \
  --mxdotp_vector_size 8 --num_mx_units 4 --num_out_buffers 4 \
  --mx_block_size 32 --scale -4 4
```

Build and run the `io_v2` testbench against the generated FP32 result.

```sh
make -C ../../tests/mxcore/tb_v2 run m=4 k=32 n=4 vs=8 npe=4 reuse=4 input_block_bytes=32 \
  input=fp8 output=fp32 preload=0 case_id=smoke vcd=1 \
  memory_file="$PWD/testdata/input/nopreload/data_memory_FP8_VS8_MX4_O4_M4_K32_N4_BS32.txt" \
  golden_file="$PWD/testdata/golden/nopreload/result/result_FP8_VS8_MX4_O4_M4_K32_N4_BS32.txt"
```

Use `-C ../../tests/mxcore/tb` for the `io` version. `make run` builds GVSoC, loads data, programs
the DUT through MMIO, and checks the golden result. Expect
`[TB] Golden check (PASS/FAIL): PASS`. Make resolves relative file paths from the selected TB.

This example writes `report.txt`, `output.txt`, and `all.vcd` to
`output_tb_v2/benchmark_smoke/` (or `output_tb/benchmark_smoke/`) inside the selected TB.
`case_id=smoke` names this run and its output directory.
`vcd=1` enables waveforms and cycle timing; the default is `0`.
Re-read timing with `make -C ../../tests/mxcore/tb_v2 timing case_id=smoke`.

## Configuration

Override these single-job defaults on the Make command line. Generated data
must match the TB configuration and golden output format.

| TB option | PyGolden argument | Meaning | TB default |
| --- | --- | --- | --- |
| `m` | `--gemm_mdim` | Matrix A rows. | `128` |
| `k` | `--gemm_kdim` | GEMM inner dimension. | `128` |
| `n` | `--gemm_ndim` | Matrix B columns. | `128` |
| `vs` | `--mxdotp_vector_size` | Hardware byte lanes. Each dot-product unit processes `vs` FP8 pairs or `2*vs` packed FP4 pairs per vector. | `32` |
| `npe` | `--num_mx_units` | Parallel dot-product units, corresponding to output columns. | `32` |
| `reuse` | `--num_out_buffers` | Buffered output rows sharing B data. | `64` |
| `input_block_bytes` | `--mx_block_size` | Input bytes sharing one E8M0 scale, independent of `vs`. Normally keep the default. | `32` |
| `input` | `--data_type` | `fp8`, `e4m3`, `fp4` correspond to generator values `FP8`, `FP8ALT`, `FP4`. | `fp8` |
| `output` | Select the matching generated golden file. | `fp32`, `bf16`, `fp8`, `e4m3`, or `fp4`. | `fp8` |
| `preload` | `--preload` for `preload=1`; omit for `preload=0`. | Initialize the accumulator from FP32 C, or start from zero. | `1` |
| — | `--scale MIN MAX` | Random input-scale exponent range; `--scale -4 4` selects integer exponents from -4 to 4, giving scale factors of `2^exponent`. | — |
| `standalone`, `standalone_input` | See PyGolden's standalone data generator. | Set `standalone=1` to quantize C without GEMM; C is `fp32` or `bf16`. | `0`, `fp32` |
| `no_stalls` | — | `1`: always grant memory requests. `0`: enable bank stalls. | `1` |
| `stall_probability`, `stall_seed` | — | Per-port stall probability and reproducible random seed. | `0.1`, `1` |
| `grant_file` | — | With `no_stalls=0`, replay decimal absolute cycle + hex 16-bit grant mask per line. Missing cycles grant all ports. | Empty |

`vs`, `npe` and `reuse` must be powers of two in `[1,1024]`.
`input_block_bytes` remains a power of two in `[2,1024]`.
M must be a multiple of `reuse`, N a multiple of `npe`, and GEMM K
a multiple of `vs` for FP8/FP8ALT or `2*vs` for FP4. M/N are limited to 1024;
for power-of-two matrix sizes, the maximum K is 2048.

For quantized outputs (FP4, FP8, FP8ALT), each group of up to 32 elements
within an NPE row shares one scale, independent of `input_block_bytes`. FP32
and BF16 outputs do not use shared scales.

With `npe=1`, each FP4 result has its own scale. Z packs two consecutive
results per byte, low nibble first. An odd final result leaves the high nibble
zero. Each job starts at a new byte. A 64-byte beat holds 128 Z values or
64 scales. This configuration uses the repacked path with exploratory timing.

## Multiple jobs and more vectors

Pass a JSON job list through `runner_args`:

```sh
make -C ../../tests/mxcore/tb_v2 run vs=8 npe=4 reuse=4 input_block_bytes=32 \
  runner_args="--parameter=soc/testbench/jobs_file=/absolute/path/to/jobs.json"
```

The JSON is a list or `{"jobs": [...]}`. Entries require `memory_file`,
`golden_file`, `m`, `k`, and `n`. Optional `input`, `output`, `preload`,
`standalone`, and `standalone_input` default to `fp8`, `fp32`, `0`, `0`, and
`fp32`. Paths are relative to the JSON; hardware geometry is shared. The TB
queues jobs through MMIO and checks each output.

For configuration-driven vector generation, use
`python3 -m PyGolden.run_tests --generate-only --tag ci`.
See [PyGolden/README.md](PyGolden/README.md) for generating standalone
quantization data and using custom test configurations.
