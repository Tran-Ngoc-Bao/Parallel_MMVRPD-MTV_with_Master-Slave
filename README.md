# Parallel MMVRPD-MTV with Master-Slave

A parallel, cooperative **Tabu Search** solver for the min-max Vehicle Routing Problem with Drones and multiple trips (**MMVRPD-MTV**). The objective is to minimise the `working_time` (makespan) of a fleet of trucks and drones serving a set of customers from one depot.

The repository has three solvers:

| Solver | Path | Description |
|---|---|---|
| **master-slave** | `master-slave/` | Current version. C++17 + MPI. One master process keeps a shared **elite pool**. Worker processes run tabu search and push/pull elite solutions through the master. Includes the improvements made after the SOICT 2026 experiments (see below). |
| **master-slave (SOICT 2026)** | `master-slave-soict2026/` | The version used for the August–September 2026 experiments (exp2, exp1-full) of the SOICT 2026 paper, also C++17 + MPI. Its sources are frozen at commit `37dea1f` (2026-08-31), except the built-in default of `--elite-replace-strategy`, changed from `td-crowding` to `edge-crowding` to match `script/script.sh` (every published run used `edge-crowding`). |
| **sequence** | `sequence/cpp/`, `sequence/rust/` | Sequential baseline (one tabu search per process), in C++ and Rust. Used for the `sats` (single run) and `ims` (island model: independent runs, best picked afterwards) baselines. |

## Repository layout

```
.
├── data/                 # Benchmark instances: <customers>.<group>.<id>.txt (n = 6 … 1000)
├── bks/                  # Best-known solutions per instance (<n>/<instance>-bks.json)
│   └── capacity-1400_baseline.xlsx   # Source baseline used to generate the BKS files
├── bks-new/              # Best-known solutions from the master-slave-soict2026 exp1-full coop runs (same format as bks/)
├── master-slave/         # Current version (MPI)
│   ├── src/              # Solver sources (parallel.cpp = MPI master/worker logic)
│   ├── problems/config_parameter/    # Truck & drone parameter files (JSON)
│   └── script/           # build.sh, script.sh (mpirun), experiment scripts (exp1-full, exp2/*)
├── master-slave-soict2026/   # SOICT 2026 version (MPI, August–September 2026 experiments)
│   ├── src/
│   ├── problems/config_parameter/
│   ├── script/           # build.sh, script.sh (mpirun), experiment scripts, gen_bks_new.py
│   └── outputs/          # Results of exp2 and exp1-full (JSON), produced by this version
├── sequence/
│   ├── cpp/              # Sequential C++ solver + exp1 / exp1-full scripts, gen_bks.py
│   └── rust/             # Sequential Rust solver
└── install-linux.sh      # Installs build dependencies (Debian/Ubuntu)
```

## Algorithm overview

Every search process runs an **adaptive tabu search** over these neighborhoods: Move (1,0), (1,1), (2,0), (2,1), (2,2), 2-opt and Ejection-chain. It supports several energy models for the drones (`linear`, `non-linear`, `endurance`, `unlimited`).

In both **master-slave** versions (`src/parallel.cpp`), every rank is an MPI process (`mpirun -np N+1`):

- **Rank 0 (master)** keeps an elite pool of solutions. It does not run a search itself.
- **Ranks 1..N (workers)** each build an initial solution and run tabu search with their own seed, config and penalty coefficients. They:
  - **push** good solutions to the master (`--elite-push-strategy`: `new-best`, `segment-best`, `significant-best`);
  - **pull** an elite solution from the master every few non-improving segments (`--adaptive-pull-elite-segments`, `--elite-pull-strategy`: `random`, `topk`, `rank`, `pullcount`, `off`);
  - accept a pulled solution either always or only when it is good and diverse enough (`--elite-pull-accept-strategy`, `--elite-pull-quality-tolerance-pct`).
- When the pool is full, the master picks which solution to replace with `--elite-replace-strategy` (`td-crowding`, `edge-crowding` (default), `quality-only`, `random-target`). The same structural distance is used wherever the pool measures diversity: when a new solution is added and when the master checks that an elite is diverse enough to send to a worker. It is `edge_distance` under `edge-crowding` and `td_distance` otherwise.
- At the end, the master collects every worker's result and returns the best solution.

The ranks exchange serialized (JSON) messages with MPI point-to-point calls. With a single MPI process (`mpirun -np 1`), the binary runs a plain sequential tabu search.

### Differences between the two versions

| | `master-slave` | `master-slave-soict2026` |
|---|---|---|
| CPU pinning | `--cpus` (`CPUS` in `script.sh`), any CPU list | Fixed layout for an Intel i5-14400F in `src/main.cpp` |
| Diversity check of an elite sent to a worker | Same distance as the pool replacement (`edge_distance` under `edge-crowding`, `td_distance` otherwise) | Always `edge_distance` (same results under `edge-crowding`) |
| Inter-route neighbours | Scored without building them (same results, about 1.6–2.2× faster) | Built, then scored |
| Elite resend | The master never resends an elite to the worker it was already sent to | — |
| Dead elites (`selective` accept) | An elite that every worker it may still go to would reject on cost (beyond the tolerance of their personal best) is never sent, and is the first replaced by a new elite the replace strategy turned down; `elite_dead_replaced` in the output | — |
| Results | — (new runs go to `master-slave/outputs/`) | `master-slave-soict2026/outputs/` (exp2, exp1-full) |

## Requirements

- Linux (Debian/Ubuntu recommended)
- CMake ≥ 3.16 and a C++17 compiler (GCC)
- Open MPI (`openmpi-bin`, `libopenmpi-dev`)
- Python 3 + `matplotlib` (for the statistics and plotting scripts)
- Rust / Cargo (only for `sequence/rust`)

To install everything on Debian/Ubuntu:

```bash
bash install-linux.sh
```

CLI11, nlohmann/json and mimalloc are downloaded automatically by CMake (`FetchContent`).

## Build

```bash
# Master-slave, current version
bash master-slave/script/build.sh          # release build  -> master-slave/build/master_slave

# Master-slave, SOICT 2026 version
bash master-slave-soict2026/script/build.sh   # -> master-slave-soict2026/build/master_slave

# Sequential C++
bash sequence/cpp/script/build.sh          # -> sequence/cpp/build/sequence

# Sequential Rust
bash sequence/rust/script/build.sh         # -> sequence/rust/target/release/sequence
```

The binaries are built with `-march=native`, so rebuild them on each machine where you run them.

## Usage

### Quick run

```bash
# Master-slave: 7 MPI processes = 1 master + 6 workers on data/200.10.2.txt,
# pinned to CPUs 0,2,...,12
NUM_WORKERS=7 CPUS=0,2,4,6,8,10,12 bash master-slave/script/script.sh data/200.10.2.txt

# Master-slave, SOICT 2026 version (pins with its own i5-14400F layout)
NUM_WORKERS=7 bash master-slave-soict2026/script/script.sh data/200.10.2.txt

# Sequential
bash sequence/cpp/script/script.sh data/200.10.2.txt
```

`master-slave/script/script.sh` reads these environment variables: `NUM_WORKERS` (MPI processes, master included: `mpirun -np NUM_WORKERS`), `CPUS` (CPU list for `--cpus`, empty = no pinning), `MPIRUN_ARGS` (extra `mpirun` options), `SEED`, `TIME_LIMIT`, `MAX_EVALUATIONS`, `OUTPUTS_DIR`, `RUN_ID`, `COMPACT_OUTPUT`, and the `ELITE_*` / `ADAPTIVE_*` parameters. It runs `mpirun --bind-to none` (the program pins the ranks itself) and adds `--allow-run-as-root` when run as root. `master-slave-soict2026/script/script.sh` reads the same variables except `CPUS` and `MPIRUN_ARGS`.

### Calling the binary directly

Run from inside the solver folder, because the default truck/drone config paths are relative:

```bash
cd master-slave
mpirun --bind-to none -np 7 ./build/master_slave run ../data/200.10.2.txt \
    --cpus 0,2,4,6,8,10,12 \
    --seed 1 --time-limit 35 \
    --elite-pool-size 4 \
    --elite-pull-strategy rank \
    --elite-pull-accept-strategy selective \
    --elite-push-strategy significant-best \
    --elite-replace-strategy edge-crowding \
    --outputs outputs/
```

Useful options (see `src/main.cpp` and `src/cli.hpp` for the full list):

| Option | Meaning |
|---|---|
| `-c, --config` | Drone energy model: `linear`, `non-linear`, `endurance` (default), `unlimited` |
| `--truck-cfg`, `--drone-cfg` | Truck/drone parameter JSON files |
| `--trucks-count`, `--drones-count` | Override the fleet size given in the instance |
| `--cpus` | CPU list (`0,2,4-7`) to pin the ranks to: worker r on the r-th CPU, the master on the next one if the list has one left (current version only) |
| `--strategy` | Neighborhood selection: `random`, `cyclic`, `vns`, `adaptive` (default) |
| `--time-limit` | Stop after N seconds per worker |
| `--max-evaluations` | Stop after N neighborhood evaluations per worker (takes priority over `--time-limit`) |
| `--elite-pool-size` / `--elite-pool-factor` | Elite pool capacity (a fixed size, or derived from a factor) |
| `--elite-replace-strategy` | Pool replacement and diversity distance: `td-crowding`, `edge-crowding` (default), `quality-only`, `random-target` |
| `--seed` | Random seed |
| `--dry-run` | Only build and print the config, without searching |
| `--compact-output`, `--outputs`, `--run-id` | Output format and location |

Add `--allow-run-as-root` to `mpirun` when running as root. The SOICT 2026 version is called the same way, without `--cpus` and `--bind-to none`.

To check a saved solution:

```bash
./build/master_slave evaluate <solution.json> <config.json>
```

### Output

Each run writes a JSON file with the final `solution` (`truck_routes`, `drone_routes`, `working_time`, `feasible`, violation terms), the `config` used, the run time, and the cooperation statistics (elite pushes/pulls, pool diversity, evaluation/time checkpoints).

## Instances and best-known solutions

- `data/<n>.<group>.<id>.txt`: the header gives `trucks_count`, `drones_count`, `customers` and the `depot` position, followed by one line per customer: `X Y Dronable Demand`.
- `bks/<n>/<instance>-bks.json`: best-known solutions, used to compute the **RPD** (Relative Percentage Deviation) `(working_time − BKS) / BKS × 100`. To (re)generate them from the Excel baseline:

  ```bash
  python3 sequence/cpp/script/gen_bks.py            # all instances
  python3 sequence/cpp/script/gen_bks.py --customers 6,10
  ```

- `bks-new/<n>/<instance>-bks.json`: best-known solutions built from the master-slave-soict2026 `exp1-full/coop` runs (best feasible run per instance), independently of `bks/`. Every solution is re-evaluated with the `sequence` binary, so the files have the same format as `bks/`; `bks-new/summary.csv` lists the source run and the gap to the old BKS. To (re)generate them (needs `sequence/cpp/build/sequence`):

  ```bash
  python3 master-slave-soict2026/script/gen_bks_new.py            # all instances
  python3 master-slave-soict2026/script/gen_bks_new.py --customers 6,10
  ```

## Experiments

| Experiment | Script | Purpose |
|---|---|---|
| exp1-full (sequence) | `sequence/cpp/script/exp1-full/run_all.sh` | `ims` and `sats` baselines on every instance (n = 6 … 1000) |
| exp1-full (master-slave) | `master-slave-*/script/exp1-full/run_all.sh` | Cooperative (`coop`) search on the same instances and time limits |
| exp2/a | `master-slave-*/script/exp2/a/` | Compare elite push strategies |
| exp2/b | `master-slave-*/script/exp2/b/` | Compare elite pool sizes |
| exp2/c | `master-slave-*/script/exp2/c/` | Pull strategies × pull-accept strategies |
| exp2/d | `master-slave-*/script/exp2/d/` | `adaptive_pull_elite_segments` ∈ {2, 4, 8} |
| exp2/e, e-1 | `master-slave-*/script/exp2/e*/` | `elite_pull_quality_tolerance_pct` ∈ {0.5, 1, 2} |
| exp2/g | `master-slave-*/script/exp2/g/` | Elite replace strategies × pool sizes |

Both versions have the same experiment scripts; each writes to its own `outputs/`. The published results are in `master-slave-soict2026/outputs/`.

Example:

```bash
# exp1-full: RUNS=10, SLEEP_SEC=0, NUM_WORKERS=7
bash master-slave/script/exp1-full/run_all.sh 10 0 7

# Summary statistics (RPD of sats / ims / coop, win/tie/loss)
cd master-slave-soict2026/script/exp1-full && python3 stats.py   # default paths are relative to this folder
```

The run scripts skip result files that already exist, so an interrupted experiment can be restarted.

## Notes

- **CPU pinning:** in `master-slave`, the ranks are pinned only with `--cpus` (`CPUS` in `script.sh`). `master-slave-soict2026` pins each rank in `src/main.cpp` with a layout written for an **Intel i5-14400F**: workers on `0,2,4,6,8,10`, then `1,3,…`, then the E-cores `12-15`, and the master on a leftover P-core or `12`; `CPUS=0,2,4,6,8,10,12` gives the same layout for 6 workers. The sequence scripts use `CPU_CORES=0,2,4,6,8,10` by default. Check the core IDs of other hardware with `lscpu -e`.
- Results in `master-slave-soict2026/outputs/` were produced by `master-slave-soict2026`. `master-slave` has changed since (see the table above), so compare its runs with them statistically, not run by run.
- `master-slave-soict2026/script/script.sh` always calls `mpirun --allow-run-as-root`. Remove this flag if you do not run as root.
- `sequence/cpp/src` is kept at the SOICT 2026 version (commit `37dea1f`), without the later speed-up of `master-slave`: with `--no-reset` (the default of `sequence/cpp/script/script.sh`, `NO_RESET=1`) it follows exactly the same search as `master-slave-soict2026` run with a single MPI process (same seed and evaluation budget: same solution, iterations and evaluations). The `sats` runs for n ≤ 500 and the `ims` runs for n = 500 in `sequence/cpp/outputs/exp1-full` were made before `--no-reset` existed (before 2026-08-31), with the restart from a local elite on stagnation always on.
