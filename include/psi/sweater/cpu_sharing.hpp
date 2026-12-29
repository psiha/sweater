////////////////////////////////////////////////////////////////////////////////
///
/// \file cpu_sharing.hpp
/// ---------------------
///
/// Several processes on one machine that each have a pool and may run on the
/// same CPUs (built with PSI_SWEATER_CPU_SHARING). The open spreads of all of
/// them (those that have started and not ended) are counted in one word of
/// shared memory, and a new spread gets the CPUs that the others leave, or an
/// equal share of all CPUs if that is more. A spread with no other one beside
/// it is not limited.
///
/// Shares are per open spread, not per process: a process whose threads have
/// several spreads open at once has a share for each of them, and its own
/// spreads divide the CPUs also when it is alone. With as many open spreads as
/// CPUs, a new spread runs on its caller alone.
///
/// A spread that starts inside a piece of another one is not counted as a
/// spread. Only the workers that it gets besides its caller are counted, and
/// it may get as many of them as a spread of its own would. Spreads with others
/// nested in them can therefore use more than their share, but never more than
/// the threads of the pool. An awaited spread (spread_async()) that gets
/// workers there is counted as a spread as well, because the piece that started
/// it may return before it ends. Until then the thread that started it stays
/// counted, whatever it does meanwhile. A piece that spreads on another pool
/// opens a spread like any thread outside that pool, so its thread is counted
/// twice.
///
/// The caller of a spread always runs, so no spread waits for CPUs, and a
/// spread that has started keeps its workers. Fired items, long tasks and
/// spreads that run on their caller because they have a single piece or found
/// no free slot in the pool are not counted.
///
/// Nobody has to repair anything after a process that was killed or stopped
/// inside a spread. What it added is forgotten after 1 to 2 seconds, because
/// the word holds the counts of the current period of a second and of the one
/// before, and nothing older. A spread that runs for longer than that is
/// forgotten too: the others then get more threads than there are CPUs for.
///
/// (c) Copyright Domagoj Saric.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
////////////////////////////////////////////////////////////////////////////////
#pragma once
//------------------------------------------------------------------------------
#include "threading/hardware_concurrency.hpp"

#include <atomic>
#include <cstdint>
//------------------------------------------------------------------------------
namespace psi::sweater
{
//------------------------------------------------------------------------------

class cpu_sharing
{
public:
    /// What the program places in memory that all the processes map. Memory
    /// filled with zeros is a valid initial state.
    using shared_word = std::atomic<std::uint64_t>;
    static_assert( shared_word::is_always_lock_free, "the word is shared between processes" );

    /// Changes when the meaning of the word does (its fields or the length of
    /// a period). Processes with different values must not share a word: use
    /// it in the name of the shared memory, for example.
    static constexpr std::uint32_t layout{ 1 };

    /// The number of the current period: from a monotonic clock that all the
    /// processes share. Only the tests use another one.
    using clock = std::uint64_t () noexcept;
    static clock seconds;

    /// <VAR>cpus</VAR>: how many CPUs the processes share. All of them have to
    /// give the same number. If the processes run on some of the CPUs only (an
    /// affinity mask, a container), it is the number of those.
    cpu_sharing( shared_word & word, std::uint32_t const cpus, clock & period = seconds ) noexcept : word_{ word }, cpus_{ cpus }, period_{ period } {}

    // What follows is for the pool. A program needs only what is above, and
    // shop::share_cpus().

    /// What a spread adds to the counts besides the workers that it gets.
    enum class spread_kind : std::uint8_t
    {
        outermost,     ///< itself and its caller
        nested,        ///< nothing: it runs inside a spread that its caller is counted for, and ends before that one
        nested_awaited ///< itself, if it gets workers: it starts inside such a spread, but it may end later
    }; // enum class spread_kind

    /// One spread in the word: counted from open() to close().
    class open_spread
    {
    public:
        open_spread() noexcept = default;
        open_spread( open_spread const & ) = delete;
        ~open_spread() noexcept { close(); }

        /// Returns how many of the workers it wants the spread may have.
        thrd_lite::hardware_concurrency_t open( cpu_sharing const &, thrd_lite::hardware_concurrency_t wanted, spread_kind ) noexcept;
        void close() noexcept;

        bool is_counted() const noexcept { return p_word_ != nullptr; }

    private:
        shared_word * p_word_ { nullptr }; // none: not counted
        std::uint16_t period_ { 0 };
        std::uint16_t threads_{ 0 };
        std::uint16_t spreads_{ 0 };
    }; // class open_spread

private:
    shared_word &       word_  ;
    std::uint32_t const cpus_  ;
    clock       &       period_;
}; // class cpu_sharing

//------------------------------------------------------------------------------
} // namespace psi::sweater
//------------------------------------------------------------------------------
