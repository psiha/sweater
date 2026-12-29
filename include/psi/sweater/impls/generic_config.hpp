////////////////////////////////////////////////////////////////////////////////
///
/// \file generic_config.hpp
/// ------------------------
///
/// (c) Copyright Domagoj Saric 2016 - 2023.
///
/// SPDX-License-Identifier: MIT
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#pragma once
//------------------------------------------------------------------------------
////////////////////////////////////////////////////////////////////////////////
// Compile time configuration
////////////////////////////////////////////////////////////////////////////////

// Whether the thread that calls a spread is counted among the threads of the
// pool. It takes part in its spread either way. With true the pool has one
// worker fewer than CPUs, and with false one for every CPU, so that the caller
// is one thread more (for callers that spend most of their time elsewhere).
#ifndef PSI_SWEATER_USE_CALLER_THREAD
#   define PSI_SWEATER_USE_CALLER_THREAD true
#endif // PSI_SWEATER_USE_CALLER_THREAD

// There is no option for heterogeneous cores (big.LITTLE, P and E cores).
// The former PSI_SWEATER_HMP (per-cluster weights supplied by the caller, a
// weighted split of each spread) was removed: chunks that are claimed first
// come, first served balance unequal cores without knowing them. What it did,
// why it went, what the operating systems and other runtimes do (with the links
// that used to be here), the measurements and how to bring it back are in
// docs/heterogeneous-cores.md. The old code: git show f589c90:include/psi/sweater/impls/generic.cpp

#ifndef PSI_SWEATER_USE_PARALLELIZATION_COST
#   define PSI_SWEATER_USE_PARALLELIZATION_COST true
#endif // PSI_SWEATER_USE_PARALLELIZATION_COST

// https://petewarden.com/2015/10/11/one-weird-trick-for-faster-android-multithreading
// https://stackoverflow.com/questions/26637654/low-latency-communication-between-threads-in-the-same-process
// https://source.android.com/devices/tech/debug/jank_jitter
// https://www.scylladb.com/2016/06/10/read-latency-and-scylla-jmx-process
// https://lwn.net/Articles/663879
// Now on EVERYWHERE (was Android-only): with sticky fire dispatch in place,
// a BRIEF spin (see shop::worker_spin_count -- the runtime knob; the
// Android-era 100k-nop count was the pathology, not spinning itself) lets a
// worker catch the next back-to-back item/spread without a sleep+wake round
// trip. Measured on Apple Silicon @ 8 workers, sweater_shop_bench: small
// counts (500-2000 nops) leave fire ops flat-to-better and improve the
// back-to-back small-spread join ~30-40% (~5 vs ~8 us); large counts
// (>=10k) regress BOTH (post-join spinners oversubscribe the cores against
// the producer/caller). Turn fully off with
// -DPSI_SWEATER_SPIN_BEFORE_SUSPENSION=false, or set worker_spin_count=0.
#ifndef PSI_SWEATER_SPIN_BEFORE_SUSPENSION
#   define PSI_SWEATER_SPIN_BEFORE_SUSPENSION true
#endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION

#ifndef PSI_SWEATER_EXACT_WORKER_SELECTION
#   define PSI_SWEATER_EXACT_WORKER_SELECTION true
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION

// shop::share_cpus() (cpu_sharing.hpp). Set it with the CMake option of the same
// name, which also builds cpu_sharing.cpp: it changes the layout of the shop.
#ifndef PSI_SWEATER_CPU_SHARING
#   define PSI_SWEATER_CPU_SHARING false
#endif // PSI_SWEATER_CPU_SHARING

// shop::limit_by_machine_load() (machine_load.hpp). The same holds for it. It
// has to know which workers are idle.
#ifndef PSI_SWEATER_MACHINE_LOAD_LIMIT
#   define PSI_SWEATER_MACHINE_LOAD_LIMIT false
#endif // PSI_SWEATER_MACHINE_LOAD_LIMIT
#if PSI_SWEATER_MACHINE_LOAD_LIMIT && !PSI_SWEATER_EXACT_WORKER_SELECTION
#   error "PSI_SWEATER_MACHINE_LOAD_LIMIT needs PSI_SWEATER_EXACT_WORKER_SELECTION"
#endif // PSI_SWEATER_MACHINE_LOAD_LIMIT

#if defined( _MSC_VER )
#   define PSI_THRD_LITE_NO_UNIQUE_ADDRESS [[ msvc::no_unique_address ]]
#else
#   define PSI_THRD_LITE_NO_UNIQUE_ADDRESS [[ no_unique_address ]]
#endif
//------------------------------------------------------------------------------
