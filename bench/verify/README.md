# Single-B60 verification of the hybrid result, and old vs new scheduler A/B

Docs: `docs/xmx-backend-study.md` section 29. Generated report: [`results/report.md`](results/report.md). Raw data: `results/r2` (full
run), `results/r3`, `results/r4` (two repeats of the llamaperf stage).

Every engine process here runs on **one** Arc Pro B60 (PCI 0000:03:00.0, UUID 868011e2-0000-0000-0300-000000000000). The second B60
(0000:08:00.0) is hidden from the process at the Level Zero driver level (`ZE_AFFINITY_MASK=0`) and from SYCL
(`ONEAPI_DEVICE_SELECTOR=level_zero:0`). Nothing in these runs uses `XIK_MGPU` (the two-GPU mode). No number here is a two-GPU total.

## What is recorded, and how

| item | source | kind |
|---|---|---|
| GPUs the process can see, the device / context / queue the engine uses, the number of SYCL queues | `XIK_DEVINFO=1` (libxik: SYCL device list, `zeDeviceGetProperties`, `zeDevicePciGetPropertiesExt`, native context / queue handles, queue counters) | runtime, in-process |
| device nodes the process opened, per-client VRAM and engine busy cycles | `procstat.py`: `/proc/<pid>/fd`, xe driver fdinfo (`drm-pdev`, `drm-cycles-ccs`, `drm-total-cycles-ccs`, `drm-resident-vram0`), CPU time | measured, kernel driver |
| both GPUs over time: VRAM used, GT busy, frequency, card power | `gpustat.c`: Level Zero Sysman `zesMemoryGetState`; sysfs `gtidle/idle_residency_ms` (busy = 1 - C6 residency), `freq0/act_freq`, hwmon `energy1_input`; 250 ms samples | measured |
| CPU offload | stack samples of the engine thread (gdb, `results/r2/stacks.txt`), CPU time, the source code (all model arithmetic is in SYCL kernels) | measured + code |
| bytes per token by category, wasted verify bytes, pass counts | `XIK_BYTES_EST=<prompt length>` (+ `XIK_BYTES_EST_LOG`) | **estimate from the model's tensor sizes and the routing actually chosen; not a DRAM counter** |

`intel_gpu_top` is not installed on this host, and no package was installed for these runs. Sysman engine activity
(`zesEngineGetActivity`) and the xe PMU / OA counters need perf privileges: `perf_event_paranoid=4` and `observation_paranoid=1` on
this host. These settings were not changed. So **no hardware DRAM-traffic counter was read**, and the byte figures are estimates.

## Reproduce on one B60

Prerequisites: oneAPI 2026.2 (icpx, SYCL Level Zero), Rust (see the top-level README), and the model directory with K3x weights and
`k3env.sh` (as in `bench/localmaxxing/README.md`). `rundev.sh <dev> <lib dir> cmd...` sets `ONEAPI_DEVICE_SELECTOR=level_zero:<dev>`,
`ZES_ENABLE_SYSMAN=1` and a per-device `flock`. On a host with a single B60, `ZE_AFFINITY_MASK=0` is a no-op.

```bash
cd xeinkling
bash kernels/build.sh /data/inkling/build_exp135                       # libxik.so (diagnostics compiled in, off by default)
cargo build --release --target-dir /data/inkling/target_sched          # xi-run, xi-serve
cc -O2 bench/verify/gpustat.c -o /data/inkling/gpustat -lze_loader      # read-only monitor
# optional: build_exp136 = same source with the attention / dense split of XIK_BYTES_EST (used by the diag stage only)
LIB0=<a libxik without the diagnostic code, e.g. built from 122b834> \
  bench/verify/run_all.sh /data/inkling/verify/r2                      # all stages: serve (llamaperf), xirun (A/B, ablations), diag (bytes)
bench/verify/run_all.sh /data/inkling/verify/r3 serve                  # repeat the llamaperf stage
python3 bench/verify/analyze.py /data/inkling/verify/r2 /data/inkling/verify/r3 > report.md
```

Single-run checks:

```bash
# device / queue report (printed after load and at exit)
XIK_DEVINFO=1 ZE_AFFINITY_MASK=0 ./rundev.sh 0 <lib> <target>/release/xi-run model "<prompt>" 256 --bench 1 --hybrid
# server for llamaperf-bench (244 tok/s configuration), then: npx llamaperf-bench@1.1.0 --endpoint http://localhost:8080/v1 --json
. ./k3env.sh; export XIK_AW4="$XIK_AW4;attn_sink_proj=0-23;k_sconv.weight_proj=0-23;v_sconv.weight_proj=0-23"
ZE_AFFINITY_MASK=0 XI_SPEC=1 XIK_MKQ=1 ./rundev.sh 0 <lib> <target>/release/xi-serve model 8080
# old scheduler, same binary and kernels:  XI_SCHED=old XI_MAX_COPY=31
```

`XIK_BYTES_EST` syncs the host after every MoE call, so timings of a run with it set are not valid. The speed runs never set it.
`XIK_DEVINFO` only prints after load. The `new63_nodiag` runs use a library without the diagnostic code and with nothing enabled.

## Files

- `run_all.sh` runs the experiment. `analyze.py` writes the report.
- `gpustat.c` monitors both GPUs. `procstat.py` samples the engine process.
- `results/r*/`, one set of files per configuration:
  - `<cfg>.server.log` and `<cfg>.log`: DEVINFO lines, per-request counters, speeds.
  - `<cfg>.llamaperf.json`
  - `<cfg>.proc.jsonl`
  - `<cfg>.rounds`: round log of the last request.
  - `<cfg>.ids`: generated token ids.
  - `<cfg>.window`: wall-clock window used to slice `gpustat_all.txt`.
- `results/r2/d_<cfg>.{log,bytes,rounds,ids}`: the byte-estimate runs.
- `results/r2/stacks.txt`: stack samples.

Configurations:

| config | binaries | scheduler | copy cap |
|---|---|---|---|
| `orig_old` | the exact binaries of the 187.71 run (`build_exp131` + `target_exp27` xi-serve) | old | 31 |
| `old31` | this build | old (`XI_SCHED=old`) | 31 |
| `old63` | this build | old | 63 |
| `new31` | this build | new | 31 |
| `new63` | this build | new (the 244.56 configuration) | 63 |
| `new63_nodiag` | library without diagnostic code | new | 63 |
| `x_*` | xi-run on the fixed std prompt, same build | as named | as named |

The `x_*` runs also cover ablations: `notrim`, `nomargin`, `noctx` and `nodspark`.
