# Heterogeneous cores (big.LITTLE, P and E cores)

Sweater once had an option for processors whose cores are not all alike
(`PSI_SWEATER_HMP`, "heterogeneous multi-core processing"). It was removed.
This document keeps what is known about it, so that nobody has to dig the
knowledge up again if the subject comes back: what the code did, why it went,
what operating systems and other runtimes do about unequal cores, what was
measured, and what a revival would need.

Two terms are used throughout. A *spread* is one call of `spread_the_sweat()`.
A *piece* is a run of consecutive iterations that one participant (a worker or
the caller) claims from a shared counter and runs.

## 1. What the removed code did

### Where the code lives in the history

Use `git show <commit>:<path>` to read any of it.

| what | where |
|------|-------|
| last tree that still has the weighted split | `f589c90` (the master commit just before every spread started claiming pieces, `4e9bf5e`) |
| the macro and its links | `include/psi/sweater/impls/generic_config.hpp`, lines 26-37 (the macro) and 70-76 (forces `PSI_SWEATER_EXACT_WORKER_SELECTION`) |
| the cluster types | `generic.hpp`, lines 81-110 (`shop::hmp`, `hmp_clusters_info`, `hmp_config`, `hmp_clusters`) and 395-397 (`configure_hmp()` declaration) |
| `configure_hmp()` | `generic.cpp`, lines 554-597 |
| the split of a spread between clusters | `generic.cpp`, lines 844-931 (`if ( hmp && !items_in_shop )`) |
| handing the shares to workers | `dispatch_workers()`, `generic.cpp`, lines 696-768 |
| the adaptive slice count | `spread_work_stealing_division`, `generic.cpp`, lines 691-693, 708, 973, 1121-1125 |
| first version | `cf74270` (2020-07-10), file `include/boost/sweater/detail/generic.hpp` (the library was still called Boost.Sweater and header-only) |
| the version just before the macro was turned off | `e642092~1` (2023-09), `include/boost/sweater/impls/generic.cpp` and `generic.hpp` |
| the removal | `3f46f83` (macro, `shop::hmp`, `hmp_clusters_info`, `configure_hmp()`, the toggles and the assert); the weighted split itself had already gone with `4e9bf5e` |

### The configuration

The caller described the machine. `shop::configure_hmp( hmp_clusters_info, number_of_clusters )`
took up to three clusters (`max_clusters = 3`, commented "big - medium - little /
turbo - big - little"), each with a core count and a float `power`, "capacity as
in capacity aware scheduling". It normalised the powers to integers that sum to
128 (`hmp_config::max_power`, with the rounding error added to cluster 0 or taken
from the last cluster), kept them in static `hmp_clusters`, set the static flag
`hmp = !slow_thread_signals`, and created the pool with `sum(cores) - 1` workers
(one core is the caller's).

The library never detected anything. There was no read of sysfs `cpu_capacity`,
no CPUID hybrid leaf, no `GetSystemCpuSetInformation`, no `hw.perflevel` sysctl.
Detecting the machine was left to the application, on purpose: on Android (arm64
and Linux) the core information is hard to get and often hidden, so the
application decoded it with the external cpuinfo library and passed the result
to `configure_hmp()`. Nothing inside this repository called `configure_hmp()`,
and Android is still a target of sweater.

That caller gained nothing from it since the weighted split went (`4e9bf5e`, see
section 3): the weights were stored and never read, and the macro that enabled
all of this has been off since 2023-09, so a build that calls the function
stopped getting it then. Of everything `configure_hmp()` did, only the sizing of
the pool from the clusters' core counts remains observable, and
`set_max_allowed_threads()` does the same.

### The split

On an idle shop (`hmp && !items_in_shop`) a spread was cut up per cluster in
proportion to the cluster's power: `iterations * power / 128`, but at least
`parallelizable_iterations_count * cluster_cores`, and the remainder went to
cluster 0. Inside a cluster the share was split evenly over the cores. Cluster 0
was assumed to be the strongest, and the caller took one core's share of it.

The shares went to workers in index order (a running `worker` counter across
the clusters), through `dispatch_workers()`. Each worker's share was cut into
`spread_work_stealing_division` slices (4 to 16) and put on that worker's own
sub-queue. Only the first worker of the dispatch was woken directly, the others
by the wake tree. Idle workers and the caller could steal slices.

Per-worker events and sub-queues (`PSI_SWEATER_EXACT_WORKER_SELECTION`) came
with the same commit as HMP and were described as "required for HMP support".

`PSI_SWEATER_CALLER_BOOST` and `PSI_SWEATER_USE_PARALLELIZATION_COST` defaulted
to the HMP setting in the first version. The caller boost (the caller takes extra
iterations, raised when it stalled, lowered otherwise) was removed in `2d06929`
as redundant with work stealing.

### No affinity

Nothing tied a worker to its cluster. `bind_worker()` and `bind_worker_to_cpu()`
existed as separate calls and `configure_hmp()` never called them, so "worker i
runs on cluster c" was only true if the user also pinned the workers. On Apple
Silicon it cannot be made true at all (section 3.3).

### Timeline

| commit | date | change |
|--------|------|--------|
| `cf74270` | 2020-07-10 | HMP introduced with per-worker queues and events, caller boost and affinity calls. Default: on for every `__aarch64__` target. Apple used its own pool then, so in practice Android arm64 and Linux arm64. |
| `3fcabb1` | 2020-09-26 | Android workarounds for slow thread signals. |
| `add3cd4` | 2020-10-05 | HMP disabled for recursive or concurrent spreads. |
| `b971f0d` | 2021-07-24 | Sweater became a non-header-only library; the aarch64 default was briefly false. |
| `2d06929` | 2021-07-28 | Work stealing between spreads; caller boost removed. The HMP split stayed as "leftovers ... which cooperate good enough with the work-stealing ... TODO: revisit"; the new comment calls stealing "another dynamic way of handling heterogenous CPU configurations". aarch64 default back to on. |
| `32dc3b9` | 2021-08-10 | Parallelization cost off by default; a link about Android scheduling added. |
| `e642092` | 2023-09-08 | "Fixed HMP-relevant hardware detection to 'target' only phones (AArch64 servers are not HMP). Turned HMP off by default everywhere (simple workstealing should do the job just fine/better)." |
| `72ea2b7` | 2026-07-28 | The stealing division became an atomic with a monotone compare-and-swap. |
| `4e9bf5e` | 2026-11-27 | Every spread claims its pieces. Removes `dispatch_workers()`, the weighted split, the adaptive slice count and caller stealing of queued work. |
| `3f46f83` | 2026-11-30 | Removes the macro, the flag, the structs, `configure_hmp()`, the toggles and the assert. |

So the code was compiled in by default on non-Apple aarch64 from 2020-07-10 to
2023-09-08 (except 2021-07-24 to 28), and compiled out everywhere since.

## 2. Why it was removed

1. **It had no input in this library.** The weights came only from
   `configure_hmp()`, which no code in the repository called: the application
   had to detect the machine itself (on Android through the cpuinfo library) and
   pass the result in. Where an application did that, the weights still had no
   effect once the weighted split was removed (`4e9bf5e`), and the macro has
   been off since 2023-09.
2. **Compiled in but not configured it was broken.** `hmp` started true while
   `hmp_clusters` was all zero, so every spread on an idle shop failed
   `BOOST_ASSERT_MSG( number_of_clusters, "HMP not configured" )`; in a release
   build the loop over clusters ran zero times, a `BOOST_ASSUME` was violated
   (undefined behaviour) and the likely outcome was a spread that ran no
   iterations. That is probably what the 2023 "AArch64 servers are not HMP" fix
   addressed. (The "no iterations" outcome was read from the code, not run.)
3. **Weights per worker index without pinning.** The operating system places
   threads (section 3), so the split matched the hardware only if the user also
   bound the workers, which is impossible on macOS.
4. **Other defects.** The caller was counted as a cluster-0 core wherever it
   ran. The configuration and the flag were static and shared by all shops while
   `configure_hmp()` sized only one pool. `set_priority()` and `bind_worker()`
   toggled the plain static `hmp` bool around a spread (a data race). The
   product `iterations * power` is computed in 32 bits and wraps from about 33.5
   million iterations (power 128). Only idle, non-nested spreads used it.
   `configure_hmp()` could not be combined with `set_max_allowed_threads()`.
   It never had a test.
5. **Its author's own verdict**, 2021 and 2023: work stealing is the better
   answer ("simple workstealing should do the job just fine/better").
6. **The only reader of the weights was already gone.** `4e9bf5e` deleted the
   weighted split with `dispatch_workers()`. After that the macro only sized the
   pool, which `set_max_allowed_threads()` does directly.

`4e9bf5e` also removed the adaptive slice count (raised from 4 up to 16 each
time the caller's spin wait ran out, global and never lowered). The 2021 comment
named it a way of handling unequal cores. Today the piece count is a fixed 4 per
participant (`spread_pieces_per_participant`); see the measurements for what
that costs and gains.

Links that were in the macro's comment (kept here, they are prior art for the
topic):

- https://android.googlesource.com/kernel/msm/+/android-msm-bullhead-3.10-marshmallow-dr/Documentation/scheduler/sched-hmp.txt
  (Qualcomm's HMP scheduler for Android, old)
- https://android.googlesource.com/kernel/common/+/experimental/android-4.14%5E1..experimental/android-4.14
  (Energy Aware Scheduling in the Android common kernel)
- https://www.kernel.org/doc/html/latest/scheduler/sched-energy.html
- https://www.sisoftware.co.uk/2015/06/22/arm-big-little-the-trouble-with-heterogeneous-multi-processing-when-4-are-better-than-8-or-when-8-is-not-always-the-lucky-number
- https://lwn.net/Articles/352286

## 3. What operating systems do

Researched on 2026-12-01 from vendor documentation and source code, not from
hardware, except where section 5 says so. "Inference" marks a conclusion drawn
here rather than stated by the source.

### 3.1 Linux

Capacity-aware scheduling (CAS)
- https://docs.kernel.org/scheduler/sched-capacity.html . "CPU capacity is a
  measure of the performance a CPU can reach, normalized against the most
  performant CPU in the system." The architecture has to supply it. Tasks that do
  not fit the CPU they run on are "misfit" and the load balancer moves them to
  bigger CPUs. uclamp clamps the utilisation used for placement.

Energy-aware scheduling (EAS)
- https://docs.kernel.org/scheduler/sched-energy.html . Only on asymmetric
  capacity topologies, without SMT, with `schedutil`. Above 80% use of any CPU's
  capacity the root domain is "over-utilized", EAS is switched off and the
  ordinary load balancer takes over. So a compute pool that saturates the machine
  runs under the load balancer, not under EAS.

x86 hybrid
- ITMT / asymmetric packing gives each CPU a priority and the scheduler prefers
  the higher ones: https://github.com/torvalds/linux/blob/master/arch/x86/kernel/itmt.c
  (debugfs switch `/sys/kernel/debug/x86/sched_itmt_enabled`).
- https://docs.kernel.org/admin-guide/pm/intel_pstate.html : CAS is on by default
  on hybrid processors without SMT; capacity is the highest HWP level ratio
  scaled to 1024. In the source (`hybrid_init_cpu_capacity_scaling()` in
  https://github.com/torvalds/linux/blob/master/drivers/cpufreq/intel_pstate.c)
  asymmetric capacity is used only if `hwp_is_hybrid && !cpu_smt_possible()`, and
  then ITMT support is cleared ("the capacity of SMT threads is not deterministic
  even approximately"). With SMT the ITMT priority stays.
- By grepping tags: capacity scaling is present in v6.12; energy model
  registration and `topology_set_cpu_scale()` (so that sysfs shows it) appear in
  v6.16 and are absent in v6.15.
- Intel Thread Director / HFI, https://docs.kernel.org/arch/x86/intel-hfi.html :
  per-CPU performance and efficiency values 0..255 that change at run time and
  are relayed to user space through thermal netlink. The page documents no
  scheduler use. The scheduler series that would use per-task classes ("IPC
  classes", latest posting found: v4, June 2023,
  https://lore.kernel.org/lkml/20230614002908.GA7443@ranerica-svr.sc.intel.com/T/ )
  does not appear in mainline (no `arch_get_ipcc_score`).
- AMD, https://docs.kernel.org/arch/x86/amd-hfi.html : in the mainline driver
  (https://github.com/torvalds/linux/blob/master/drivers/platform/x86/amd/hfi/hfi.c)
  only the class-0 performance score is passed on, as an ITMT priority.
  `amd-pstate.c` sets an ITMT priority from the preferred-core ranking and calls
  neither `arch_set_cpu_capacity` nor `topology_set_cpu_scale`, so for Zen 5
  plus Zen 5c the mainline kernel exports no capacity difference.

sched_ext
- https://docs.kernel.org/scheduler/sched-ext.html : schedulers written as BPF
  programs, loaded at run time. Some are core-class aware, for example scx_lavd
  (big/little capacity tracking, core compaction): https://github.com/sched-ext/scx

What an application can set
- uclamp through `sched_setattr` (`sched_util_min` / `sched_util_max`, 0..1024):
  https://docs.kernel.org/scheduler/sched-util-clamp.html . A placement hint that
  works through capacity, so it has no effect where all capacities are equal.
- Hard affinity (`sched_setaffinity`). Inference: pinned workers cannot be
  rescued by misfit migration.

What an application can read
- `/sys/devices/system/cpu/cpuN/cpu_capacity`
  (https://github.com/torvalds/linux/blob/master/drivers/base/topology.c).
  Trap: on recent x86 kernels the file exists but holds the default 1024 on every
  CPU unless a driver set it, so on SMT hybrid Intel and on AMD hybrid it looks
  homogeneous (read from the source, not tried on hardware).
- `/sys/devices/cpu_core/cpus` and `/sys/devices/cpu_atom/cpus` from the Intel
  PMU (https://github.com/torvalds/linux/blob/master/tools/perf/Documentation/intel-hybrid.txt ;
  hwloc also reads `cpu_lowpower`).
- `/sys/devices/system/cpu/cpuN/acpi_cppc/highest_perf`
  (https://docs.kernel.org/admin-guide/acpi/cppc_sysfs.html).
- The cpufreq maximum frequency; on Arm `regs/identification/midr_el1`.
- CPUID leaf 0x1A (Intel core type) and 0x80000026 (AMD), read on each CPU.
- All of these in one implementation: hwloc,
  https://github.com/open-mpi/hwloc/blob/master/hwloc/topology-linux.c and
  topology-x86.c .

### 3.2 Windows

- Quality of service and EcoQoS:
  https://learn.microsoft.com/en-us/windows/win32/procthread/quality-of-service .
  "On platforms with heterogeneous processors, the QoS of a thread may restrict
  scheduling to a subset of processors, or indicate a preference for a particular
  class of processor." Levels: High (focused window or explicit), Medium
  (visible), Low (minimized or occluded; efficient cores on battery), Utility
  (efficient cores on battery), Eco (explicit; always efficient cores).
  Unclassified threads get a level by heuristics, including lowered priority.
- Per thread opt in or out with `SetThreadInformation( ThreadPowerThrottling )`
  (https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-setthreadinformation):
  ControlMask = EXECUTION_SPEED with StateMask = 0 is High QoS, StateMask =
  EXECUTION_SPEED is EcoQoS, ControlMask = 0 leaves it to the system.
- The power policy has hidden settings per QoS level, for example
  SchedulingPolicy (all / performant / prefer performant / efficient / prefer
  efficient / automatic):
  https://learn.microsoft.com/en-us/windows-hardware/customize/power-settings/configuration-for-hetero-power-scheduling-schedulingpolicy and
  https://learn.microsoft.com/en-us/windows-hardware/customize/power-settings/configure-processor-power-management-options
- Intel Thread Director, which the Windows 11 scheduler uses. Intel's game
  developer guide says to avoid hard affinity, to use CPU Sets if anything, to
  prefer dynamic load balancing and work stealing, and to use UMWAIT/TPAUSE in
  place of active spins:
  https://www.intel.com/content/www/us/en/developer/articles/guide/12th-gen-intel-core-processor-gamedev-guide.html
- CPU Sets are "soft" affinity compatible with power management; a restrictive
  affinity mask wins over them:
  https://learn.microsoft.com/en-us/windows/win32/procthread/cpu-sets
- Detection. `GetSystemCpuSetInformation` gives per logical processor
  `EfficiencyClass` (higher = faster and less efficient), `SchedulingClass`,
  `CoreIndex`, `LastLevelCacheIndex` and `Parked`:
  https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-system_cpu_set_information .
  `GetLogicalProcessorInformationEx( RelationProcessorCore )` has `EfficiencyClass`
  (nonzero only on heterogeneous systems) and the undocumented-in-prose
  `RelativePerformance` / `RelativeEfficiency` (hwloc prefers `RelativePerformance`):
  https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-processor_relationship ,
  https://github.com/open-mpi/hwloc/blob/master/hwloc/topology-windows.c

### 3.3 macOS (Apple Silicon)

- Apple, "Tuning your code's performance for Apple silicon":
  https://developer.apple.com/documentation/apple-silicon/tuning-your-code-s-performance-for-apple-silicon
  - The QoS class "influences" placement; "the system is more likely to run
    background tasks on lower performance cores". For POSIX threads use
    `pthread_set_qos_class_self_np`.
  - For concurrent loops: "make the number of iterations at least three times the
    total number of cores on the system."
  - "If you implement parallel computations using your own thread pools, use you
    own work-stealing algorithm to distribute tasks dynamically. If you use a
    static distribution, threads running on higher efficiency cores will finish
    much sooner than threads running on lower efficiency cores." (quoted as
    published)
  - Remove spin locks and spin waits, and `pthread_yield_np`.
- QoS classes:
  https://developer.apple.com/library/archive/documentation/Performance/Conceptual/power_efficiency_guidelines_osx/PrioritizeWorkAtTheTaskLevel.html
- There is no affinity. "Explicit thread to processor binding is not supported";
  affinity tags are only a cache-sharing hint
  (https://developer.apple.com/library/content/releasenotes/Performance/RN-AffinityAPI).
  On arm the kernel returns `KERN_NOT_SUPPORTED` for `THREAD_AFFINITY_POLICY`
  because `ml_get_max_affinity_sets()` returns 0:
  https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/arm/cpu_affinity.h ,
  https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/kern/thread_policy.c ,
  https://github.com/apple-oss-distributions/xnu/blob/main/osfmk/kern/affinity.c
- The scheduler ("Edge"): per-cluster run queues, stealing and rebalancing across
  clusters, and "stir-the-pot": at quantum expiry long-running threads are swapped
  between core types, "essential for the performance of statically partitioned,
  multi-threaded workloads with NCPUs threads".
  https://github.com/apple-oss-distributions/xnu/blob/main/doc/scheduler/sched_clutch_edge.md
  Inference: it cannot help spreads shorter than a quantum.
- Detection: `hw.nperflevels` and `hw.perflevel<N>.*`, lower N = higher
  performance:
  https://developer.apple.com/documentation/kernel/1387446-sysctlbyname/determining_system_capabilities .
  hwloc also reads the cluster type from the IOKit device tree:
  https://github.com/open-mpi/hwloc/blob/master/hwloc/topology-darwin.c
- The names are not stable. The M5 Pro and Max (March 2026) have "super" and
  "performance" cores and the announcement mentions no efficiency cores:
  https://www.apple.com/newsroom/2026/03/apple-debuts-m5-pro-and-m5-max-to-supercharge-the-most-demanding-pro-workflows/
  Use the level order, never the level name.

## 4. What other runtimes do

| Runtime | Distribution | Knows core classes? | Source |
|---|---|---|---|
| libdispatch `dispatch_apply` | every thread claims the next index with an atomic increment; "striding is the responsibility of the caller" | thread count from QoS; optional per-cluster width attribute | https://github.com/apple-oss-distributions/libdispatch/blob/main/src/apply.c |
| oneTBB | auto_partitioner plus work stealing; `static_partitioner` is uniform with no balancing | `info::core_types()` (sorted slowest to fastest, needs hwloc, else one "automatic" entry); an arena can be constrained to a `core_type`; no per-core weighting seen | https://github.com/uxlfoundation/oneTBB/blob/master/doc/main/tbb_userguide/Guiding_Task_Scheduler_Execution.rst , .../Partitioner_Summary.rst , https://github.com/uxlfoundation/oneAPI-spec/blob/main/source/elements/oneTBB/source/info_namespace.rst , .../src/tbbbind/tbb_bind.cpp |
| LLVM libomp | `static_steal`; on x86 hybrid with affinity set the initial chunks are weighted 60/40 P to E (falls back if there are too few chunks); guided = remaining * 0.5 / nthreads; default blocktime 0 on hybrid | yes (CPUID); `KMP_HW_SUBSET=...:intel_core / :intel_atom / :effN` filters cores | https://github.com/llvm/llvm-project/blob/main/openmp/runtime/src/kmp_dispatch.cpp , kmp.h , kmp_dispatch.h , openmp/docs/design/Runtimes.md |
| GCC libgomp | guided chunk = ceil(remaining / nthreads) | none seen in `iter.c` (the only file read) | https://github.com/gcc-mirror/gcc/blob/master/libgomp/iter.c |
| rayon | recursive splitting; the split budget starts at the thread count and is reset when a job is stolen | none in the splitter | https://github.com/rayon-rs/rayon/blob/main/src/iter/plumbing/mod.rs |
| Taskflow | guided by default (0.5 / workers of the remainder in code); static, dynamic and random exist | the docs do not mention it | https://taskflow.github.io/taskflow/PartitioningAlgorithm.html , https://github.com/taskflow/taskflow/blob/master/taskflow/algorithm/partitioner.hpp |
| pthreadpool | equal initial range per thread, then steals single items from the tail of other ranges | `*_with_uarch` variants tell the task which microarchitecture it runs on (to pick a kernel); the split is not weighted | https://github.com/google/pthreadpool/blob/main/src/portable-api.c |
| Highway ThreadPool | per-worker ranges plus stealing; a comment says guided-style allocation was dropped because its atomic counter "did not scale to > 30 threads" | has topology code; no class weighting seen | https://github.com/google/highway/blob/master/hwy/contrib/thread_pool/thread_pool.h |
| llama.cpp ggml CPU | matrix multiply: the first chunk by thread index, the rest claimed from a shared counter; one chunk per thread below 4 chunks per thread or on NUMA | not in this path | https://github.com/ggml-org/llama.cpp/blob/master/ggml/src/ggml-cpu/ggml-cpu.c |
| oneMKL (guidance) | "static load balancing ... is likely to result in lower performance"; dynamic for large GEMM and GETRF; also recommends P cores only | n/a | https://www.intel.com/content/www/us/en/docs/onemkl/developer-guide-linux/2025-2/managing-performance-with-heterogeneous-cores.html |

"No class weighting seen" means not found in the files named, not proven absent.

### Papers

- AID (Saez, Castro, Prieto-Matias): weighted distribution in libgomp with the
  speed ratio sampled at run time; up to 56% better than static and 16.8% better
  than dynamic on their asymmetric platforms. The ratio "varies greatly across
  loops in the same application", so a configured or per-application ratio is not
  practical. Dynamic scheduling's claim overhead can hurt, especially where the
  asymmetry is small. https://arxiv.org/abs/2402.07664 (full text
  https://ar5iv.labs.arxiv.org/html/2402.07664)
- A 2024 paper keeps a per-core performance table that is updated after each
  kernel and splits work in proportion, for LLM inference on Intel hybrid
  laptops: https://arxiv.org/abs/2411.19542 (abstract read only).
- Morsel-driven parallelism (Leis et al., SIGMOD 2014): fixed morsels of about
  100,000 tuples claimed at run time, per-socket ranges with stealing; all
  threads finish within one morsel's time of each other. With one unrelated
  process on a core, static n/t chunks lost 36.8% and morsels 4.7% (homogeneous
  server). https://db.in.tum.de/~leis/papers/morsels.pdf

### Why a static split loses (derivation, not measured)

P participants with speeds s_i, mean speed a, slowest speed s, equal-cost
iterations, everybody starting together. The ideal time is T = N / sum(s_i).
- An equal static split takes a / s times T.
- Greedy claiming of m equal pieces per participant takes at most
  (1 + a / (m * s)) times T.
- Guided pieces of remaining / (k * P): a slow participant that takes the first
  chunk still does not finish last only if k >= a / s. libgomp's k = 1 gives a
  slow core a static-share chunk; libomp and Taskflow use k = 2.

Illustration with invented speeds, 8 cores at 1.0 and 4 at 0.4 (a / s = 2):

| scheme | worst case time / ideal |
|---|---|
| static equal split | 2.00 |
| 4 pieces per participant | <= 1.50 |
| 8 pieces | <= 1.25 |
| 16 pieces | <= 1.13 |

The shipped value, 4 pieces per participant, meets Apple's "at least three"
figure.

## 5. Measurements

### 5.1 The machines

Windows 11 on an Intel Core Ultra 7 255H, 6 P cores, 8 E cores and 2 low-power E
cores (16 logical processors, no SMT). One read-only snapshot of
`GetSystemCpuSetInformation`:

| logical CPUs | physical kind | EfficiencyClass | SchedulingClass | LLC index | parked then |
|---|---|---|---|---|---|
| 0, 1, 10-13 | 6 P | 1 | 1 or 2 | 0 | no |
| 2-9 | 8 E | 0 | 1 | 0 | only CPU 2 |
| 14, 15 | 2 low-power E | 0 | 0 | 14 | yes |

Three physical kinds, two EfficiencyClass values: a reader of `EfficiencyClass`
alone would take the low-power pair for ordinary E cores. Parking changes at run
time, and Windows would not schedule ordinary threads on CPUs 14 and 15 even
under full load, so 14 of the 16 are usable. Speed of the benchmark's work on one
core (ns per round): P 0.098-0.129 (varies with turbo and load), E 0.142-0.179
(1.36-1.42 times slower than P), low-power E 0.30-0.38 (about 2.9 times slower).
The ideal capacity is 6 + 8/1.38 = 11.8 P-equivalents at single-core turbo; with
all cores busy the clocks are lower (6 pinned P threads reached 4.4-4.6 of 6).

An Apple M4 Pro (8 performance and 4 efficiency cores) was measured only in the
before-and-after comparison of section 5.4, on a machine that also ran CI jobs.

All runs used the generic pool (forced on, it is not the default on Windows and
macOS), a Release build with clang-cl, and a benchmark that spreads calibrated
spin work (`test/hybrid_bench.cpp`, not part of the repository: it reported per
row p10/p50/p90 time, speedup over one idle P core, the CPU class each piece
ended on, and the load of the rest of the machine). "k" is the number of
iterations per participant (k = 64 on 16 participants: 1024 iterations in a
spread of the stated total length). Other processes were running during all
runs (1.2-16 cores busy elsewhere, mostly 2-4 in the quieter batches), so
differences under about 10% are noise, and the maximum column is unreliable (one
process calibrated the P core at half speed, which gave impossible maxima). The
work was ALU only; memory-bound work may behave differently.

### 5.2 Speedup against the core mix (16 participants, 4 pieces each, median)

| spread (total work) | k = 4 | k = 64 |
|---|---|---|
| 10 ms | 7.6-8.0 | 7.8-8.2 |
| 1 ms | 6.6-6.9 | 6.7-7.5 |
| 100 us | 5.8-6.4 | 6.2-7.0 |
| 20 us | 2.3 | 2.9 |

One iteration per participant (piece size 1, no balancing possible) lost 25-35%
against k >= 4 on long spreads: the slowest core decides.

The share of iterations that ended on P cores was 0.46-0.55 in every spinning
configuration, which is close to the 0.51 expected from speed. Do not read that
as proof that claiming follows core speed: the CPU was recorded at the end of
each piece, and the build with one piece per participant gives the same share.
While all cores are busy the P share is the P cores' share of the throughput
whatever the split, and Windows moves busy threads onto P cores. Only the
speedups are evidence.

### 5.3 Pieces per participant (local builds with 1, 4 (shipped) and 16)

| spread | 1 piece | 4 pieces | 16 pieces |
|---|---|---|---|
| 10 ms | 6.4 | 7.8 | 9.1 |
| 1 ms | 4.8 | 6.7 | 8.3 |
| 100 us | 6.8 | 6.2 | 3.8 |
| 20 us | 4.5 | 2.9 | 0.8 (slower than one thread) |

Long spreads want more pieces (+17% from 4 to 16 at 10 ms, +24% at 1 ms), very
short ones want fewer (with 16 pieces, 1024 iterations of 20 ns get pieces of
about 80 ns and the claims on the shared counter cost more than the work). No
fixed count suits both ends; what matters is the duration of a piece. Note that
one piece per participant is an *equal* split. It shows what ignoring core speed
costs. It says nothing about a correctly weighted static split, which in a model
(section 5.6) is ideal. The case against a weighted split rests on what is true
at run time (weights unknown and varying per loop, the OS moving threads, no
pinning on macOS), not on this row.

The loss at 20 us is the number of claims, not the number or kind of
participants: one piece per participant on all 16 gives 4.3-4.5 at 20 us, equal
to 6 threads pinned to P cores (4.5) and above 6 unpinned (3.9).

### 5.4 Which cores take part

| configuration (speedup, k = 64) | 10 ms | 1 ms | 100 us | 20 us |
|---|---|---|---|---|
| 16 participants, unpinned (default) | 8.2 | 7.5 | 7.0 | 2.9 |
| 14, masked off the low-power pair | 8.2 | 8.3 | 7.0 | 3.0 |
| 6 pinned to P | 4.4 | 4.5 | 5.3 | 4.5 |
| 6 unpinned | 4.4 | 4.3 | 4.4 | 3.9 |
| 6 pinned to E | 3.6 | 4.2 | 4.0 | 3.5 |
| 8 pinned to E | 4.5 | 5.0 | 4.6 | 3.5 |

- All cores win for spreads of 100 us and longer (1.3-1.9 times the P-only pool).
- 14 against 16 participants: no difference beyond noise.
- Caller pinned to a P or an E core, pool awake: no measurable difference at any
  length (10 ms 8.4 against 8.2, 20 us 2.85 against 2.81), because pieces go to
  whoever is fastest.
- Pool asleep (workers parked), 20 us spread: caller on P 0.48, on E 0.21. The
  caller does most of the work itself then (P share 0.97 against 0.39), so its
  core decides.
- Waking a parked pool for a short spread costs more than it gains: 0.66-0.98
  at 100 us and 0.2-0.5 at 20 us (slower than the caller alone), 2.3-2.8 at 1 ms.
  Not a hybrid effect, but short spreads should not wake a sleeping pool.

### 5.5 Worker quality of service (Windows)

On a quiet machine, workers and caller at High QoS (throttling off), default and
EcoQoS workers were within noise (10 ms: 7.8, 7.8, 7.8). On a saturated machine
(12-13 cores busy elsewhere) EcoQoS workers collapsed to 0.7-0.9 (slower than one
thread) in all four 10 ms rows of that one round, while default-QoS runs in the
same round kept 6-7. A worker that is throttled while it holds a claimed piece
makes the caller wait for it. Seen in one round only, not reproduced. Not
measured: battery power or a background window (where Windows may throttle on its
own), a macOS caller at user-interactive QoS waiting on default-class workers,
Linux uclamp.

### 5.6 Model

A small script modelled greedy claiming on invented speeds (uniform work, no
wake latency, W = 1e6 iterations); numbers are makespan divided by the ideal
proportional split.

| configuration (fast cores plus slow cores at speed s) | 4 pieces/participant (shipped) | 8 | 16 | guided (remaining / 2P) |
|---|---|---|---|---|
| 8 + 4, s 0.3..0.8 (M4 Pro-like) | 1.00 - 1.28 | 1.00 - 1.05 | 1.00 - 1.04 | 1.00 - 1.02 |
| 6 + 8, s 0.3..0.8 (Arrow Lake H-like) | 1.05 - 1.23 | 1.03 - 1.11 | 1.00 - 1.04 | 1.00 |
| 4 + 4, s 0.3..0.8 | 1.03 - 1.12 | 1.01 - 1.09 | 1.01 - 1.08 | 1.00 |
| 12 equal cores | 1.00 | 1.00 | 1.00 | 1.00 |

An equal static split (what HMP tried to replace) gives 2.0 (8 + 4 at 0.4) and
1.23 (6 + 8 at 0.65). A weighted split with exact weights gives 1.00. The model
has no claim cost, so it says nothing about short spreads, where guided pieces
make *more* claims than today near the end of the range (1024 iterations, 16
participants: 64 claims with 4 pieces each, 256 with 16, 158 guided with
remaining / 2P, 89 with remaining / P). Where the slow core still decides the
finish time today:

1. Piece quantisation: there are always about 4 x participants pieces whatever
   the iteration count, so the tail does not shrink for long spreads.
2. Few pieces: iterations <= participants (piece size 1) is an equal split.
3. A short spread starts on the caller alone until the helpers arrive (wake
   tree, 1.2-2 us per wake on an M4), so a caller on an efficiency core makes it
   run at slow-core speed (model: 2.0 at 12 iterations on 12 participants).
4. Spreads that run on the caller alone run entirely at the caller's speed.
5. When a spread has fewer parts than workers, the first helpers to arrive take
   the seats; arrival order is the wake order (lowest idle index) and OS
   placement, not speed.
6. The default pool size is the hardware concurrency, which counts SMT siblings
   and cores the OS will not use for ordinary threads (the low-power pair above).
   Extra participants time-share cores and can be preempted while holding a piece.
7. The spin budget is counted in rounds, so it lasts 2-4 times longer on E cores.

### 5.7 Before and after on two machines

Interleaved runs of the old master before spreads claimed pieces (`f589c90`),
the stack at the time of writing, and two prototypes that size pieces by
duration (section 6, minimum 2 us and 5 us). Time ratios; below 1 is faster than
the base of the ratio. 12 rounds on Windows (the 255H, 16 participants), 5 rounds
and a second batch on the M4 Pro (12 participants, CI jobs running, load average
about 2). "Spinning" means the pool is awake; "parked" means the workers are
asleep when the spread starts.

| spread, k, pool | Windows new/old | Windows dur2/new | M4 new/old | M4 dur2/new |
|---|---|---|---|---|
| 10 ms, 4, spinning | 0.84 | 1.06 | 1.01-1.13 | 0.98-1.01 |
| 10 ms, 64, spinning | 0.82 | 1.09 | 1.06-1.07 | 0.91-0.94 |
| 1 ms, 4, spinning | 1.04 | 1.01 | 0.97-1.01 | 0.92-0.99 |
| 1 ms, 64, spinning | 1.12 | 1.11 | 1.07-1.09 | 0.68 |
| 100 us, 4, spinning | 1.04 | 1.00 | 0.92 | 1.01-1.03 |
| 100 us, 64, spinning | 0.43 | 0.95 | 0.43-0.55 | 0.85-0.94 |
| 20 us, 4, spinning | 0.96 | 0.69 | 0.84-0.89 | 0.78-0.79 |
| 20 us, 64, spinning | 0.23 | 0.71 | 0.30 | 0.60 |
| parked, all lengths | 0.74-1.03 | 1.02-1.07 | 1.00-1.01 | 0.98-1.04 |

Reading: claiming pieces (the new column) is clearly better than the old split
for short spreads with many iterations and about as good elsewhere, with a
5-12% loss on the 1 ms and 10 ms rows with many iterations on the M4 and at 1 ms
on Windows. Duration-based pieces with a 2 us minimum recover the 20 us loss (20-40%
faster) and, on the M4, the 1 ms loss with many iterations (32% faster), at the
price of 6-11% on 10 ms and 1 ms spreads on Windows. A 5 us minimum gave a
smaller and less consistent gain (20 us: 0.98 and 0.72 against the shipped
pieces at k = 64 on Windows and the M4; 100 us, k = 4 on the M4: 19-34% worse). These are single-machine
prototype numbers under background load.

## 6. How to bring it back

This is a guide, not a plan: the evidence says the old shape is not worth
restoring, and what a revival needs is more than the old code had.

What a weighted scheme needs, none of which the old code had:

1. **Detection per platform**, ordered so that unknown means "all equal":
   - Linux: `cpu_capacity` (but see the trap in 3.1), the Intel PMU lists
     `cpu_core` / `cpu_atom` / `cpu_lowpower`, `acpi_cppc/highest_perf`, maximum
     cpufreq, Arm MIDR; CPUID leaf 0x1A / 0x80000026 on x86. hwloc already does
     all of this and is the reference to copy.
   - Windows: `GetSystemCpuSetInformation` (`EfficiencyClass`, `SchedulingClass`,
     `Parked`), `RelativePerformance`. Beware that the lowest class can hold two
     kinds of core.
   - macOS: `hw.nperflevels` and `hw.perflevel<N>.*`, by order, never by name.
2. **Weights learnt at run time**, not configured. The ratio varies per loop,
   per time and per power state (AID, section 4). Measure the speed of each
   participant from the pieces it ran (the duration prototype below already
   times a piece) and keep a per-participant or per-class estimate.
3. **A way to know where a thread runs**, or to not need it. Hard pinning is
   impossible on macOS and discouraged on Windows (CPU Sets at most). Learning
   per participant, not per cluster, removes the need.
4. **Seeding, not partitioning.** The one shipped example, libomp, uses weights
   only as the initial split of a work-stealing schedule. If weights are ever
   used they should seed per-participant ranges that others can still steal
   from. That needs per-participant ranges instead of one shared counter, which
   only makes sense if a shared claim counter stops scaling (as Highway and
   pthreadpool found).
5. A **test** that fakes the speeds (a worker that sleeps in proportion) so that
   the split can be checked on a machine that is not hybrid.

## 7. Candidates to measure

None of these is verified on production-like hardware. Each should be measured
on Linux x86-64 (the homogeneous case, which must not regress), a Windows hybrid
machine and Apple Silicon, on short and long spreads.

1. **Piece size by duration, not by count.** Long spreads gain 17-24% from more
   pieces, short ones lose up to 3.6 times (16 pieces at 20 us). The library
   does not know the cost of an iteration, so it needs a caller hint (a minimum
   number of iterations per piece, next to `parallelizable_iterations_count`) or
   it must time a piece. Plain guided pieces are not the answer (more claims at
   the end). The prototype in the appendix times each piece, keeps the cost per
   iteration, takes a piece as a fraction of what is left and never below a
   minimum duration; results are in 5.7.
2. **More pieces per participant only on hybrid machines**, leaving the
   homogeneous server path unchanged. Needs only a "more than one class" flag.
3. **Fewer participants for very short spreads.** At 20 us, 6 threads beat 16
   (3.9 unpinned, 4.5 on P cores, against 2.9). Callers can already cap this
   with `parallelizable_iterations_count`, but the native Apple and Windows
   backends ignore that argument. Choosing P cores for those seats gains little
   over unpinned and needs the current core; not recommended now. The same cost
   signal can keep short spreads from waking a parked pool.
4. **Opt-in worker QoS**: macOS `pthread_set_qos_class_self_np`, Windows
   `ThreadPowerThrottling`. Do not set EcoQoS or background classes. Whether
   opting out of OS throttling, or matching the caller's class, helps is
   untested. At the time of writing only the GCD backend picks a QoS class.
5. **Spin budget in time instead of rounds**, and whether to spin before suspend
   at all on Apple Silicon (Apple says remove spinning, Intel says use pause-type
   waits). Worth an A/B.
6. **Per-participant ranges with stealing**, if claim contention on many cores
   limits the piece count.
7. A "run once on every worker" path for `set_priority()` and the non-default
   `bind_worker()` fallback, which still assume that a spread reaches every
   worker. With claiming it may not (a related defect that is not specific to
   HMP).

Not recommended: caller-configured cluster weights tied to worker indices.

## 8. What was not verified

- Linux statements come from documentation and source, not from a hybrid Linux
  machine.
- No Apple Silicon run of the hybrid benchmark itself, only the before-and-after
  comparison in 5.7.
- Which programs outside this repository called `configure_hmp()`. One is known: an Android application that read the core information with the cpuinfo library. It gained nothing from the call after `4e9bf5e`.
- Which macOS releases ship "stir-the-pot" and its quantum length.
- Apple does not document which QoS classes are restricted to which cores; the
  common claim that background stays on efficiency cores is only hedged in
  Apple's text.
- Whether a given console or service process can use all cores in the
  foreground, in the background and on battery on Windows.

## Appendix: the duration-pieces prototype

A local experiment, not part of the library. It lets a piece shrink as the
spread drains (a fraction of what is left, divisor = participants x
`SWEATER_LOCAL_GUIDED_DIV`) but never below a minimum duration
(`SWEATER_LOCAL_DURATION_PIECES`, in microseconds), measured from the pieces
already run. It applies on top of the claiming spread of `generic.cpp`.

```diff
@@ struct shop::stack_spread
     mutable std::atomic<cursor_t>               next   { 0 };
     mutable std::atomic<hardware_concurrency_t> helpers{ 0 };
+#ifdef SWEATER_LOCAL_DURATION_PIECES
+    // Pieces shrink as the spread drains (a fraction of what is left), but never
+    // below a minimum duration, measured from the pieces already run.
+    // piece_size is the divisor (participants * GUIDED_DIV).
+    mutable std::atomic<std::uint64_t> ps_per_iteration{ 0 };
+#endif
@@ void shop::stack_spread::run_pieces( ... )
     for ( ; ; )
     {
+#ifdef SWEATER_LOCAL_DURATION_PIECES
+        auto start{ next.load( std::memory_order_relaxed ) };
+        cursor_t size;
+        do
+        {
+            if ( start >= end )
+                break;
+            auto const left { end - start };
+            auto const ps   { ps_per_iteration.load( std::memory_order_relaxed ) };
+            auto const floor{ ps ? std::max<cursor_t>( 1, cursor_t( SWEATER_LOCAL_DURATION_PIECES ) * 1000u / ps ) : cursor_t( 1 ) };
+            size = std::min<cursor_t>( left, std::max<cursor_t>( floor, left / piece_size ) );
+        } while ( !next.compare_exchange_weak( start, start + size, std::memory_order_relaxed ) );
+        if ( start >= end )
+            break;
+        auto const piece_end{ start + size };
+        auto const t0{ std::chrono::steady_clock::now() };
+#else
         auto const start{ next.fetch_add( piece_size, std::memory_order_relaxed ) };
         if ( start >= end )
             break;
         auto const piece_end{ std::min<cursor_t>( start + piece_size, end ) };
+#endif
         ...
         claimed();
+#ifdef SWEATER_LOCAL_DURATION_PIECES
+        {
+            auto const ns{ std::chrono::duration_cast<std::chrono::nanoseconds>( std::chrono::steady_clock::now() - t0 ).count() };
+            ps_per_iteration.store( std::max<std::uint64_t>( 1, std::uint64_t( ns ) * 1000u / size ), std::memory_order_relaxed );
+        }
+#endif
@@ bool shop::spread_with_helpers( ... )
+#ifdef SWEATER_LOCAL_DURATION_PIECES
+    auto const piece_size{ static_cast<iterations_t>( ( wanted + 1 ) * SWEATER_LOCAL_GUIDED_DIV ) }; // divisor of what is left
+#else
     auto const piece_size{ std::max<iterations_t>( 1, iterations / ( static_cast<iterations_t>( wanted + 1 ) * spread_pieces_per_participant ) ) };
+#endif
```

The measurements in 5.7 used minimum durations of 2 us and 5 us.
