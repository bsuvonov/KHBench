# Mapping nearby file pages (`do_fault_around`)

On a file-backed fault, Linux can install page-table entries (PTEs) for nearby pages already in the page cache. This can happen on data reads and instruction fetches. `do_fault_around()` chooses a window aligned in virtual address space and clips it to the mapping and page-table boundaries. On linux-ext, the `memory_ext` callback `select_fault_around_pages` can change the width.

A 64 KiB window spans 16 pages on a system with 4 KiB pages. One fault can map all 16 if the pages are eligible. The cost depends on how many neighbors the reader will use and how much work the kernel does to find and install them. KHBench runs the host's current policy.

**Anomalies** · [`sparse_access`](#sparse_access) · [`dense_access`](#dense_access) · [`misaligned_window`](#misaligned_window) · [`redundant_scanning`](#redundant_scanning) · [`pte_lock_contention`](#pte_lock_contention) · [`partial_cache_residency`](#partial_cache_residency)

**Interactions** · [Redundant scanning under PTE-lock contention](#redundant-scanning-under-pte-lock-contention) · [Sparse and dense demand](#sparse-and-dense-demand-in-one-mapping) · [Dense access and window placement](#dense-access-and-window-placement)

**Normal controls** · [Tile columns](#normal) · [Repeated execution](#repeated-execution)

**Applications** · [No-op Linux rebuild, Git test suite and etcd](#applications)

## Running the cases

[Build KHBench](../README.md#build-and-replay) and run commands from the repository root. A group name selects all its cases. A case name selects one workload. Use `--case-filter FIELD=VALUE` to select [catalog](../catalog/anomalies.yaml) labels.

```sh
./khbench do_fault_around --list
./khbench do_fault_around interactions --case-filter anomalies=misaligned_window --list
./khbench do_fault_around dense_access forward --workload-scale S --workload-mode quick --repeat 3
```

### Workload scales

The microbenchmarks use Small (S), Medium (M) and Large (L). Omitting `--workload-scale` selects all three. The two [folio-order sweeps](#vary-the-folio-size) bring the total to 51 runs per scale. Selecting a scale, mode, pass count or time budget for the whole heuristic limits the run to microbenchmarks. Each application runs a complete workload per repetition.

The table and diagrams use 4 KiB pages and a 16-page window. Diagrams show Small inputs. For a custom size, supply `--budget-min` and `--budget-max` without a scale. For file-based scans, the runner applies the case’s RAM fraction and budget limits, then rounds down to complete regions.

| Testcase family | Small | Medium | Large |
|---|---:|---:|---:|
| Fixed-stride sparse access | 2 GiB | 4 GiB | 8 GiB |
| Other synthetic sparse patterns | 128 MiB | 256 MiB | 512 MiB |
| Dense access, sparse/dense and mixed-alignment interactions | 512 MiB | 1 GiB | 2 GiB |
| Misaligned window and tile controls | 128 MiB | 256 MiB | 512 MiB |
| Redundant scanning | 2 MiB | 16 MiB | 128 MiB |
| Partial cache residency | 5 MiB | 10 MiB | 15 MiB |
| PTE lock contention and contended PTE holes | 64 MiB | 128 MiB | 256 MiB |
| Repeated execution, launches per pass | 32 | 64 | 128 |

### Measurement modes

`--repeat N` runs N measurements. Each measurement contains complete passes. The scale selects the default pass count from `passes_by_scale` in the case YAML. Use `--workload-mode quick` for four passes, `standard` for 16 or `extended` for the scale’s default. Set `--workload-passes N` for a fixed count or `--min-timed-ms N` for a minimum duration. Choose one of these options or `--workload-mode`.

Each repetition restarts the seeded sequence. Within a repetition, successive passes can change the page order, offsets or initial masks. For a policy comparison, keep the seed, geometry, CPU affinity and pass count fixed. A YAML file supplied with `--config` overrides the case defaults. Explicit flags take precedence.

Use `--scratch DIR` for a writable filesystem with space for the fixture. Build workloads also need permission to execute files there. The default is `/var/tmp`. Use `--resolve-only` to inspect the plan. KHBench writes to a new directory under `../runs/` or the path given by `--output-dir`. With multiple scales, the scale directory precedes the case ID. Each run saves `case.yaml`, `resolved.yaml` and `rows.jsonl`. Replay an input with `--config case.yaml` or regenerate a summary with `./khbench --summarize PATH/rows.jsonl`.

### Separating first mappings from reader faults

The warm-file readers use `--mapping-sharing shared` by default. A helper keeps the file mapped while the reader starts with fresh PTEs. This controls the kernel work of accounting for the first mapping of a file page. Use `--mapping-sharing exclusive` to omit the helper. The `mapping_helper` records verify overlap. The cache-residency and application cases manage their own mappings.

This setting controls sharing with the helper. The [PTE contention cases](#pte_lock_contention) separately vary whether the readers share a page table.

### Parallel readers

`--threads N` applies to `dense_access/forward`, `dense_access/shuffled`, `sparse_access/fixed_stride` and `normal/tile_column`. The default is one reader. Each reader traverses the same file through its own mapping. The runner pins readers to distinct cores before using sibling threads. `touches_per_second` divides total touches by the elapsed span of the group. CPU time sums the readers' time.

A retry can count as a major fault even when the page stays cached. Parallel scans accept this only with zero block input, full residency and unchanged host `pgmajfault`.

### Evidence of fault-around

Warm scans verify the expected demand, checksum, full file residency, zero block input and unchanged reclaim counters. Serial scans also require zero major faults. A lost page invalidates the scan even if the reader skips it. The `residency_loss` record lists the missing pages and whether the reader would have used them.

With verified order-0 folios, more new PTEs than completed faults imply that some faults installed neighbors. Count both minor and major faults and subtract initial PTEs. For contention, use the shared layout. Equal counts leave `heuristic_exercised` unknown. A trace is needed to count calls or examine lock waits.

Use `--require-order-0 true` to require single-page folios on compatible mapping scans. Verification requires access to page frame numbers in `/proc/self/pagemap` and flags in `/proc/kpageflags`. Check `window_comparison_status` before comparing widths. `eligible_order_0` confirms single-page folios. `excluded_large_folios` identifies large folios and `unverified` indicates insufficient evidence.

For multi-pass file and cache scans, `timed_batches` in `summary.json` groups the passes by repetition. CPU time per touch is total reader CPU time divided by total touches. For latency comparisons, report p95 or p99 only when that percentile’s native boot estimates have a coefficient of variation below 2%. Compute this separately for each testcase and layout.

## Anomalies

### `sparse_access`

A wide window can install PTEs the reader never uses. A narrower window can reduce that work but add faults when the reader returns to nearby pages.

| Case | Demand in file order | Question |
|---|---|---|
| [`fixed_stride`](../testcases/do_fault_around/sparse_access/fixed_stride.yaml) | Page 8 of every 64-page region | What does mapping unused neighbors cost for isolated lookups? |
| [`irregular`](../testcases/do_fault_around/sparse_access/irregular.yaml) | One page per selected window, with varying gaps and offsets | Does the cost persist without a regular stride? |
| [`clustered`](../testcases/do_fault_around/sparse_access/clustered.yaml) | Four consecutive pages at a random start in each selected window | Which width saves CPU time when cluster starts vary? |
| [`dispersed_intra_window`](../testcases/do_fault_around/sparse_access/dispersed_intra_window.yaml) | Three randomly chosen nonadjacent pages in every 16-page window | Does avoiding two more faults justify mapping 13 unused pages? |
| [`variable_density`](../testcases/do_fault_around/sparse_access/variable_density.yaml) | One, two, four or eight consecutive pages at a random start in each selected window | How well can one width serve the mixture? |

![Five sparse passes in visit order. The clustered detail shows four pages per window at random offsets. Each mark represents a demanded page.](figures/fault_around_passes/sparse.svg)

[Fixed-stride fault](figures/fixed_stride.svg) · [Sparse groups in file order](figures/sparse_windows.svg)

All five patterns shuffle visits with seed 42. Only `fixed_stride` uses fixed positions. For irregular, clustered and variable-density access, the stride sets the number of groups. The reader selects their windows across the file with at least one untouched window between adjacent groups. Dispersed access visits every window.

Change cluster length with `--pages-per-region`, dispersed demand with `--window-offsets` or variable lengths with `--window-densities`. The default `--advice random` suppresses ordinary mmap readahead. Use `normal` to allow it.

```sh
./khbench do_fault_around sparse_access clustered --workload-scale S --workload-mode quick --pages-per-region 2
```

Compare reader CPU time per touch, minor faults and unused mapped pages. The latter equals final mapping RSS in pages minus distinct pages read. With verified base pages and matching window width, check that the reader mapped every visited window and no pages outside those windows.

### `dense_access`

A window that covers too few pages of a dense run can leave avoidable minor faults. Density refers to the pages used within each visited window. A cluster can use every page of four adjacent windows while skipping the rest of its region.

| Case | Demand |
|---|---|
| [`forward`](../testcases/do_fault_around/dense_access/forward.yaml) | Forward sweep through every page. |
| [`backward`](../testcases/do_fault_around/dense_access/backward.yaml) | A continuous sweep from the last page down to page 0. |
| [`clustered`](../testcases/do_fault_around/dense_access/clustered.yaml) | Read 64 consecutive pages at a seeded multiple of 64 in each 256-page region. |
| [`shuffled`](../testcases/do_fault_around/dense_access/shuffled.yaml) | Read all 64 pages per region in a seeded permutation. |
| [`shuffled_clusters`](../testcases/do_fault_around/dense_access/shuffled_clusters.yaml) | Shuffle pages inside the same separated runs as `clustered`. |
| [`variable_density`](../testcases/do_fault_around/dense_access/variable_density.yaml) | Read 32, 64, 128 or 256 pages at a seeded multiple of the run length in each 512-page region. |

![Forward, backward and shuffled passes each read 131,072 pages. The order of visits changes across the three scans.](figures/fault_around_passes/sweeps.svg)

[Forward sweep across two windows](figures/dense_forward.svg) · [Page order within dense runs](figures/dense_patterns.svg)

![Three aligned dense scans. Clustered and shuffled clusters visit the same 512 runs of 64 pages. Variable density visits 256 runs, each aligned to its own length.](figures/fault_around_passes/clusters.svg)

The separated runs start at multiples of their own length. The [mixed-alignment cases](#dense-access-and-window-placement) relax this constraint. Use `--pages-per-region` to change cluster length and `--region-lengths` for a list of powers of two from 32 through half the stride. `--reference-window-pages` changes how the runner counts coverage, with a default of 16 pages.

Compare reader CPU time per touch and minor faults for the same page sequence at different kernel widths. A reduction in both indicates that the wider window avoided faults and saved CPU time.

### `misaligned_window`

A run can fit within one window yet cross an aligned boundary. For example, pages 12–27 span two 16-page windows. A fault on page 12 can map pages 0–15, leaving a second fault on page 16. Starting the run at page 0 lets one window cover the entire demand.

By default, each case reads a run of 16 pages in each 64-page row. The generator draws a starting offset from 1 through 15 with seed 42. The four cases share the same positions and differ only in the order within each row.

| Case | Order within each row |
|---|---|
| [`forward`](../testcases/do_fault_around/misaligned_window/forward.yaml) | Ascending |
| [`reverse`](../testcases/do_fault_around/misaligned_window/reverse.yaml) | Descending |
| [`alternating`](../testcases/do_fault_around/misaligned_window/alternating.yaml) | Ascending on even rows, descending on odd rows, starting at row zero |
| [`shuffled`](../testcases/do_fault_around/misaligned_window/shuffled.yaml) | A new permutation within each row |

![First, second and final rows of a Small pass at seed 42. Each strip gives the file pages in read order, colored by which of the two aligned windows contains them.](figures/fault_around_passes/misaligned.svg)

[Four visit orders at offset 12](figures/misaligned_window.svg)

`--target-offset-pages aligned` moves each run to the second window in its row. Use `--pages-per-region random` to vary length between 2 and the reference width. For a length of L in a window of W pages, the starting offset ranges from W − L + 1 through W − 1. A numeric start and fixed length also accept an explicit permutation through `--page-order`.

```sh
for offset in random aligned; do
    ./khbench do_fault_around misaligned_window forward --workload-scale S \
        --workload-mode quick --target-offset-pages "$offset"
done
```

Match `relative_order_fingerprint` across the two placements. With verified base pages and a matching native width, the split signature requires at least three rows, two faults per row on average and mappings covering both windows. The aligned control checks for one fault per row and the expected mappings. Compare CPU time per demanded page.

### `redundant_scanning`

A file page can be cached and already mapped when a neighbor faults. On the base-page path, `filemap_map_pages()` can take a folio reference and lock the folio before finding its PTE present. The reader uses every page, so the potential waste comes from repeated checks of existing mappings.

Each pass warms the file, populates its PTEs and uses `MADV_DONTNEED` to clear selected entries without evicting the file data. A *hole* is a missing PTE. The reader then scans every page in order.

With 4 KiB pages, Small scans 512 pages in 32 groups (2 MiB) to isolate mapping costs. Medium scans 4,096 pages in 256 groups (16 MiB) to probe how CPU cache behavior changes as the working set grows. Large scans 32,768 pages in 2,048 groups (128 MiB) to test a larger working set.

| Case | Default holes per group | Comparison |
|---|---|---|
| [`single_hole`](../testcases/do_fault_around/redundant_scanning/single_hole.yaml) | Page 8 | How much work can the kernel avoid when there is only one entry to install? |
| [`random_holes`](../testcases/do_fault_around/redundant_scanning/random_holes.yaml) | 1, 2, 4 or 8 seeded positions per pass | When do the extra faults from a narrower window outweigh the checks it avoids? |
| [`contiguous_holes`](../testcases/do_fault_around/redundant_scanning/contiguous_holes.yaml) | Pages 8–11 | Can a four-page window cover every missing entry? |
| [`dispersed_holes`](../testcases/do_fault_around/redundant_scanning/dispersed_holes.yaml) | Four nonadjacent seeded positions | At the same occupancy, how many extra faults does a smaller window cause? |
| [`variable_occupancy`](../testcases/do_fault_around/redundant_scanning/variable_occupancy.yaml) | A mixture of 16, 1, 4 adjacent and 4 separated holes | Does checking occupancy pay for itself across a whole scan? |

![All five layouts read every page in order. The random layout changes the number of holes between passes.](figures/fault_around_passes/ptes.svg)

[Initial PTE masks by layout](figures/redundant_scanning_layouts.svg)

`random_holes` shuffles the four counts once per block of four passes. `variable_occupancy` shuffles the four layouts within each quartet of groups. Use `--present-pages`, `--hole-start` and `--pte-layout` to vary the initial mask.

Compare CPU time per page and minor faults per 1,000 touches. Check the initial mask in `partial_windows.population`. `single_hole_exposure` requires a verified order-0 scan with at least three 16-page windows and one hole in each. Counting redundant folio checks requires a separate trace.

#### Vary the folio size

`single_hole` and `contiguous_holes` each run orders 0, 2, 4 and 6 at every selected scale. Each order has its own `<case>/order-N/` directory. Use `--folio-order N` to select one order in any of the five layouts. A saved `case.yaml` specifies the individual order for replay.

| Folio order | Pages per folio | What to look for in both layouts |
|---|---:|---|
| 0 | 1 | Fifteen folios per group already have a PTE in `single_hole` and twelve in `contiguous_holes`. |
| 2 | 4 | Three folios per group already have every PTE present. |
| 4 | 16 | One folio covers the window and contains every hole in that group. |
| 6 | 64 | One folio spans four windows. A single fault can fill all the holes when the kernel maps the whole folio. |

![Pages 8, 24, 40 and 56 start without PTEs. The same 64 pages occupy 64, 16, 4 or 1 folio at orders 0, 2, 4 and 6.](figures/fault_around_passes/folio_orders.svg)

An explicit order requires privileged access to page frame numbers and page flags. The reader verifies the requested order before clearing PTEs and after each scan. A mixed or unexpected allocation invalidates the run.

```sh
sudo ./khbench do_fault_around redundant_scanning single_hole --workload-scale S --workload-mode quick
sudo ./khbench do_fault_around redundant_scanning contiguous_holes --workload-scale S --workload-mode quick --folio-order 2
```

### `pte_lock_contention`

A wider window can keep the PTE lock busy longer. Even readers faulting on disjoint pages can wait for the same lock. Each pass pairs a shared page table with independent tables at identical demand. The benchmark alternates layout order across passes and rotates reader roles between repetitions.

Four readers each have a 128-page slice of a 2 MiB region. A dense reader uses its full slice. A sparse reader uses one page. The starting schedule controls which faults can overlap.

| Case | Readers at the default settings | What the paired comparison measures |
|---|---|---|
| [`mixed_readers`](../testcases/do_fault_around/pte_lock_contention/mixed_readers.yaml) | Three scans and one sparse read start together in each region. Each reader has a full 128-page slice. | How sharing a page table affects scan throughput and sparse latency. |
| [`dense_readers`](../testcases/do_fault_around/pte_lock_contention/dense_readers.yaml) | Four synchronized readers consume their full 128-page slices. | Throughput and first-load latency when every mapped page is useful. |
| [`restricted_sparse`](../testcases/do_fault_around/pte_lock_contention/restricted_sparse.yaml) | Three synchronized scans and one sparse load in a one-page VMA. | Contention when the sparse load admits only its demanded page. |
| [`asymmetric_readers`](../testcases/do_fault_around/pte_lock_contention/asymmetric_readers.yaml) | One synchronized scan and three sparse loads in full slices. | Throughput and sparse latency when sparse readers outnumber dense readers. |
| [`staggered_readers`](../testcases/do_fault_around/pte_lock_contention/staggered_readers.yaml) | Three scans and one sparse load share four start slots at 0, 1, 2 and 3 µs. Each reader takes each slot once every four regions. | How start order and spacing change overlap and latency. |
| [`free_running_readers`](../testcases/do_fault_around/pte_lock_contention/free_running_readers.yaml) | The same mix starts together once. Each reader then advances independently. | How much contention the workload exposes with independent progress. |

![Six four-thread schedules repeat across 32 regions under each layout. A barrier starts each region except in the free-running case. Staggered readers add a rotating delay after each barrier.](figures/fault_around_passes/readers.svg)

[Reader timing by schedule](figures/pte_reader_patterns.svg) · [Shared and independent tables](figures/pte_mixed_readers.svg)

Use x86-64 Linux with 4 KiB pages, one physical core per reader, `CONFIG_SPLIT_PTE_PTLOCKS=y` in `/boot/config-$(uname -r)` and privileged access to verify order-0 folios. For staggered starts, use `--stagger-ns` to change spacing. `--stagger-order` accepts `balanced` (default), `dense_first` and `sparse_first`.

```sh
sudo ./khbench do_fault_around pte_lock_contention mixed_readers --workload-scale S --workload-mode quick
```

Compare `work_per_second`, `cpu_ms` and fault counts for the two layouts. The rate uses the sum of region spans, including stagger delays. Free-running readers use the whole scan span. `cpu_ms` sums reader CPU time within the reads.

Separate latency passes measure the sparse loads or the first dense loads. `--latency-passes` defaults to 16 per layout. Check `overlapping_reads` and observed start offsets. Compare fault and mapping counts before attributing a throughput difference to contention. A trace can verify waits on the same PTE lock.

### `partial_cache_residency`

All file PTEs start absent. The reader scans every page sequentially. Fault-around can map cached neighbors, but a cold page must first enter memory. Later faults may revisit the same folios as the gaps fill.

| Case | Initially cached offsets at 25% | Question |
|---|---|---|
| [`prefix_residency`](../testcases/do_fault_around/partial_cache_residency/prefix_residency.yaml) | 0–3 | How often do later misses revisit a mapped prefix? |
| [`suffix_residency`](../testcases/do_fault_around/partial_cache_residency/suffix_residency.yaml) | 12–15 | What happens when the reader starts cold and reaches the cached pages last? |
| [`center_residency`](../testcases/do_fault_around/partial_cache_residency/center_residency.yaml) | 6–9 | What happens with cold pages on both sides and cached pages across the eight-page boundary? |
| [`dispersed_residency`](../testcases/do_fault_around/partial_cache_residency/dispersed_residency.yaml) | 0, 4, 8, 12 | Can a wide mapping bridge regular gaps? |
| [`random_residency`](../testcases/do_fault_around/partial_cache_residency/random_residency.yaml) | Four seeded positions | Does irregular placement change the benefit at equal density? |
| [`variable_residency`](../testcases/do_fault_around/partial_cache_residency/variable_residency.yaml) | Varies by window, 0–100% | Can the policy react to rapid changes? |
| [`phased_residency`](../testcases/do_fault_around/partial_cache_residency/phased_residency.yaml) | Varies by region, 0–100% | How does the same policy adapt when a density persists? |

![Small, first Standard pass. Five layouts have twelve pages cached in every window. Variable and phased each have 640 cached pages across 80 windows. The two strips show how long a density persists.](figures/fault_around_passes/cache.svg)

[Fault and retry with a cached prefix](figures/residency_scan.svg)

The first five layouts use one density per pass. They rotate through 4, 8 and 12 cached pages per window. For these layouts, use `--resident-pages` to fix the count at 0, 4, 8, 12 or 16. The two mixed layouts use the same masks, with equal numbers of windows at each density. `variable_residency` shuffles each group of five windows. `phased_residency` groups them into five phases by density.

Use a disk-backed filesystem that supports targeted eviction, 4 KiB pages and privileged access to page frame numbers (PFNs). The default `--advice random` suppresses mmap readahead. Repeat with `--advice normal` to test how readahead changes the cache during the scan.

```sh
sudo ./khbench do_fault_around partial_cache_residency center_residency \
    --workload-scale S --workload-mode quick --resident-pages 4 --scratch /var/tmp
```

Compare CPU and elapsed nanoseconds per touch, faults and input bytes. The runner verifies the initial mask, final mappings, checksum and 4,096 input bytes per initially cold page. Under `MADV_RANDOM` it requires one major fault per cold page and order-0 folios. With `MADV_NORMAL`, readahead can reduce major faults and bring in larger folios. For mixed layouts, a separate replay measures CPU time by initial density. Use `--profile-windows false` to skip it.

## Interactions

### `interactions`

#### Redundant scanning under PTE-lock contention

[`contended_pte_holes`](../testcases/do_fault_around/interactions/contended_pte_holes.yaml) asks whether skipping present PTEs helps other readers waiting for the same lock. It combines [redundant scanning](#redundant_scanning) with the [paired page-table layouts](#pte_lock_contention).

![Four synchronized readers each read 128 pages. Every 16 pages, the four entries at offsets 8 through 11 start empty. The same slices occupy either one page table or four.](figures/fault_around_passes/contended_pte_holes.svg)

Four synchronized readers scan entire slices after clearing PTEs 8–11 in each 16-page group. With single-page folios, a four-page window can cover each gap without examining the surrounding entries. Compare throughput and first-hole latency across shared and independent layouts at matched fault counts. The [PTE lock prerequisites](#pte_lock_contention) apply.

#### Sparse and dense demand in one mapping

A single reader switches between dense and sparse demand in a warm mapping. In each 512-page region, dense demand covers 128 consecutive pages. Sparse demand reads eight pages at stride 64, wrapping within the region. The two schedules preserve each stream's requests.

| Testcase | Question | Order of region visits |
|---|---|---|
| [`sparse_dense_phased`](../testcases/do_fault_around/interactions/sparse_dense_phased.yaml) | How long does adaptation take after a sustained change, including the return to dense access? | Dense first quarter, sparse middle half, dense final quarter |
| [`sparse_dense_interleaved`](../testcases/do_fault_around/interactions/sparse_dense_interleaved.yaml) | Does a policy relying on recent faults make worse decisions when demand switches frequently? | Alternate dense and sparse from the first to the last region |

![Two schedules visit the same 256 regions. The phased reader switches twice. The interleaved reader switches 255 times.](figures/fault_around_passes/sparse_dense.svg)

Compare CPU per touch across the full scan. In a separate diagnostic replay, `locality_profile` records each region's CPU time, faults and mappings. Compare regions immediately after a switch with those that follow the same demand type.

#### Dense access and window placement

The aligned dense cases place runs at multiples of their own length. These cases start runs on a 16-page grid. For example, with a 64-page window, pages 192–255 fit in one window while pages 112–175 cross a boundary.

| Case | Demand |
|---|---|
| [`clustered_mixed_alignment`](../testcases/do_fault_around/interactions/clustered_mixed_alignment.yaml) | Read 64 pages in order from a seeded multiple of 16. |
| [`shuffled_clusters_mixed_alignment`](../testcases/do_fault_around/interactions/shuffled_clusters_mixed_alignment.yaml) | Shuffle the same 64 pages as `clustered_mixed_alignment`. |
| [`variable_density_mixed_alignment`](../testcases/do_fault_around/interactions/variable_density_mixed_alignment.yaml) | Keep the length schedule of `variable_density` and place runs on the 16-page grid. |

![One Small pass for the three mixed-alignment interactions. Blue markers show how a window as wide as the run splits the pages. The ordered and shuffled readers use the same runs. The third reader changes the run length.](figures/fault_around_passes/interactions.svg)

[Aligned and split runs at two widths](figures/dense_alignment.svg)

Compare each case with its `aligned_reference` in the catalog. Hold run lengths, visit order and seed fixed. Check how many runs cross a boundary at their own width, then compare faults, unused PTEs and CPU time.

## Normal controls

### `normal`

By default a tile spans one native window. Each row contains 16 tiles by default. The reader selects one tile per row, giving dense demand inside the tile and a gap before the next row.

| Case | Demand in each file row |
| --- | --- |
| [`tile_column`](../testcases/do_fault_around/normal/tile_column.yaml) | Read the selected tile from its first page to its last. |
| [`reverse_tile`](../testcases/do_fault_around/normal/reverse_tile.yaml) | Read every page of the selected tile in descending order. Rows still advance in file order. |
| [`shuffled_tile`](../testcases/do_fault_around/normal/shuffled_tile.yaml) | Visit all pages in the selected tile using a seeded permutation. |
| [`irregular_tiles`](../testcases/do_fault_around/normal/irregular_tiles.yaml) | Select one whole tile at a seeded position and read it forward. The last tile of every row stays unused so selected tiles stay separated. |
| [`variable_density`](../testcases/do_fault_around/normal/variable_density.yaml) | Read a quarter, half, three quarters or all of the selected tile. Each complete block uses every length once in seeded order. The start also varies within the tile. |

![Five passes traverse rows 0 through 127. Forward, reverse and shuffled use the first tile. Irregular moves between columns. Variable density begins with runs of 16, 12, 8 and 4 pages.](figures/fault_around_passes/tiles.svg)

[Tile coverage at two widths](figures/tile_column.svg) · [Page order inside each tile](figures/normal_tile_patterns.svg)

The default advice is `normal`. The runner reads the width from `/sys/kernel/debug/fault_around_bytes`. Use `--pages-per-region N` to fix the tile width in pages across kernels or supply it when the file is inaccessible. The runner sets `normal_case_observed` when every pass meets three conditions with verified base pages.

- Each reader scans at least three rows.
- The kernel installs at most two PTEs per touch.
- Completed faults stay within `max(total rows, floor(total touches / 4))`.

#### Repeated execution

[`repeated_exec`](../testcases/do_fault_around/normal/repeated_exec.yaml) asks what a policy costs when every launch starts with fresh page tables. Git tests and a no-op kernel rebuild repeatedly start programs that use much of the same cached code. A predictor that learns within one address space may get little time to recover its startup cost. This normal control measures launch cost without assuming the host makes a poor decision.

![The eight commands visit the same first eight windows, then enter the remaining windows in different orders.](figures/fault_around_passes/repeated-exec.svg)

The [static executable](../workloads/generators/repeated_exec.S) needs x86-64 Linux with 4 KiB pages and an executable build directory. Eight commands share 16 routines across 256 code pages. Each command visits eight shared routines, then command-specific code, then the remaining eight shared routines.

The runner times each batch from the first fork to the last wait and reports elapsed and CPU time per verified launch. A separate replay verifies the code PTEs and counts unused mappings. Optional `--observe-calls true` uses per-task probes to count `do_fault_around` or `filemap_map_pages` calls during the routine path.

## Applications

### `applications`

Git tests and Linux builds repeatedly start programs that share cached code across fresh address spaces. The [driver](../workloads/applications/make_application.py) exports a private source tree, builds once and reuses it for the warmups and timed commands. Run as an ordinary user with Git, GNU Make, GCC, Perl and zlib development headers. Linux also needs binutils, bc, bison, flex, OpenSSL and ELF development headers.

| Case | Pinned upstream commit | Default warmups | Scratch space to reserve |
|---|---|---:|---:|
| [`kernel_rebuild`](../testcases/do_fault_around/applications/kernel_rebuild.yaml) | `db76e4b3b62c3466ba829ce49da26324be6ae1f2` | 5 | 6 GiB |
| [`git_test_suite`](../testcases/do_fault_around/applications/git_test_suite.yaml) | `564d0252ca632e0264ed670534a51d18a689ef5d` | 1 | 1 GiB |

![The Linux and Git builds and warmups precede each series of timed commands. Each command ends with an untimed check.](figures/fault_around_passes/applications.svg)

Use `--jobs N` to fix parallelism and `--warmups N` to change the number of untimed runs. To use a local repository with the pinned commit, pass `--source-repo PATH`. The driver checks the Git test outcomes or the unchanged Linux source and build artifacts. Compare elapsed time, process-tree CPU time and faults per invocation.

```sh
make kernel-rebuild git-test-suite
./khbench do_fault_around applications kernel_rebuild --jobs 14 --repeat 10
./khbench do_fault_around applications git_test_suite --jobs 14 --repeat 2
```

#### etcd

The [etcd case](../testcases/do_fault_around/applications/etcd.yaml) runs a single etcd 3.7.5 member with default storage settings. Four local clients issue 40 requests/s each. Ordinary writes grow the cached part of the mapped backend and can make previously scanned fault-around windows productive again. The fixed request mix uses point reads, namespace lists and updates.

![etcd seeds a fresh store, serves mixed traffic, compacts the initial checkpoint, and verifies the final store.](figures/fault_around_passes/etcd.svg)

```sh
make etcd
sudo ./khbench do_fault_around applications etcd --repeat 3
```

Use block-backed scratch storage and permission to create a child cgroup under the cgroup v2 root with CPU and memory accounting. The workload seeds three revisions of 2,048 keys, serves requests for 300 seconds, compacts the initial checkpoint and continues for 10 seconds. Change those intervals with `--etcd-interval-s` and `--etcd-after-s`.

The primary metric is server CPU time before compaction. The runner also records request latencies, faults, I/O and compaction time. It verifies request values, revisions and the final key set.
