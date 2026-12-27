# KHBench

KHBench benchmarks Linux file fault-around. When a process faults on a cached
file page, `do_fault_around()` can install page-table entries (PTEs) for nearby
pages. A wider window can prevent later faults, but it can also increase the
work of checking and installing mappings.

The [testcase guide](docs/do_fault_around.md) covers 45 microbenchmarks and
three application workloads. The [catalog](catalog/anomalies.yaml) lists each
case, its workload and the evidence needed to identify the behavior.

| Anomaly | What the testcase varies |
| --- | --- |
| [Sparse access](docs/do_fault_around.md#sparse_access) | The spacing and size of small groups of reads |
| [Dense access](docs/do_fault_around.md#dense_access) | The length and visit order of densely read runs |
| [Misaligned window](docs/do_fault_around.md#misaligned_window) | Where a run starts relative to a window boundary |
| [Redundant scanning](docs/do_fault_around.md#redundant_scanning) | Which PTEs already exist when a page faults |
| [PTE lock contention](docs/do_fault_around.md#pte_lock_contention) | Which readers share a page table and when they fault |
| [Partial cache residency](docs/do_fault_around.md#partial_cache_residency) | Which file pages start in cache |

The guide also covers [interactions](docs/do_fault_around.md#interactions),
[normal controls](docs/do_fault_around.md#normal) and
[applications](docs/do_fault_around.md#applications).

## Build and replay

On x86-64 Linux, install a C compiler, GNU Make, Python 3.8 or later, Git,
pkg-config, GLib, libyaml and Jansson. On Ubuntu, the build packages are
`build-essential pkg-config libglib2.0-dev libyaml-dev libjansson-dev`.

```sh
make -j4
./khbench --list do_fault_around
./khbench do_fault_around dense_access forward --workload-scale S --workload-mode quick
```

To regenerate a summary, pass a saved run's `rows.jsonl` to `--summarize`.

```sh
./khbench --summarize /path/to/rows.jsonl
```

## Comparing kernels

Use the same inputs, CPU affinity, storage and application binaries on both
boots. To isolate the effect of a patch, build both kernels from the same
source revision and configuration, applying the patch to one build.

Create a fresh directory on writable ext4 for each boot. The examples use
`/var/tmp`. Choose CPU numbers for your host.

```sh
work=$(mktemp -d /var/tmp/khbench.XXXXXXXX)
mkdir "$work/scratch"
```

### Redundant scanning and lock contention

The [redundant scanning cases](docs/do_fault_around.md#redundant_scanning)
`single_hole` and `contiguous_holes` run orders 0, 2, 4 and 6 by default.
Use `--folio-order N` to select one. These runs require privileged page-frame
access and a filesystem that supplies the requested folios.

```sh
sudo ./khbench do_fault_around redundant_scanning single_hole \
  --workload-scale S --workload-mode quick --scratch "$work/scratch" --output-dir "$work/single"
sudo ./khbench do_fault_around redundant_scanning contiguous_holes \
  --workload-scale S --workload-mode quick --scratch "$work/scratch" --output-dir "$work/contiguous"
```

For [mixed readers](docs/do_fault_around.md#pte_lock_contention), select four
distinct physical cores. Each repetition pairs shared and independent page
tables with the same demand.

```sh
sudo taskset -c 1-4 ./khbench do_fault_around pte_lock_contention mixed_readers \
  --workload-scale S --workload-mode quick --repeat 8 \
  --scratch "$work/scratch" --output-dir "$work/mixed"
```

### Applications

The [application guide](docs/do_fault_around.md#applications) covers the Git
test suite, Linux rebuild and etcd. For the standalone checksum workload,
install BusyBox, e2fsprogs and `b3sum` 1.2.0. Reserve 256 MiB in `/dev/shm`.
As an ordinary user, prepare one image on ext4 and reuse it across boots so
the filesystem UUID and image contents stay fixed.

```sh
app=workloads/applications/b3sum
fixture=/var/tmp/khbench-busybox
# Once, before the first boot
bash "$app/prepare.sh" "$fixture"
# Once per boot, with a fresh $work
python3 -B "$app/cases.py" "$fixture" "$work/checksum"
```

The [driver](workloads/applications/b3sum/cases.py) times the checksum command
through receipt of the digest. It verifies each checksum outside the timer.
Each case uses two warmups and seven timed checksums. Use `--case NAME` to
select individual cases.

| Case | Preparation |
| --- | --- |
| `publish` | Copy a fresh sparse image to tmpfs using ordinary `cp` |
| `repeat` | Checksum a fresh copy once before timing its second read |
| `disk` | Read the warm source image on ext4 |
| `build` | Create a new 256 MiB image on tmpfs with `mkfs.ext4 -d` |
