////////////////////////////////////////////////////////////////////////////////
///
/// \file generic.cpp
/// -----------------
///
/// (c) Copyright Domagoj Saric 2016 - 2023.
///
///  Use, modification and distribution are subject to the
///  Boost Software License, Version 1.0. (See accompanying file
///  LICENSE_1_0.txt or copy at http://www.boost.org/LICENSE_1_0.txt)
///
///  See http://www.boost.org for most recent version.
///
////////////////////////////////////////////////////////////////////////////////
//------------------------------------------------------------------------------
#include "generic.hpp"
#include <psi/build/attributes.hpp>
#include <psi/build/disable_warnings.hpp>
#include "../dispatch_tracking.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <coroutine>
#include <limits>
#include <new>
#include <thread>
#if PSI_SWEATER_MACHINE_LOAD_LIMIT
#include <unistd.h>
#endif // PSI_SWEATER_MACHINE_LOAD_LIMIT

// True when the code runs on x86 cores. ARM64EC defines the x86-64 macros but
// runs on ARM cores.
#if ( defined( __x86_64__ ) || defined( __i386__ ) || defined( _M_X64 ) || defined( _M_IX86 ) ) && !defined( _M_ARM64EC )
#   define PSI_SWEATER_X86_CORES 1
#else
#   define PSI_SWEATER_X86_CORES 0
#endif
//------------------------------------------------------------------------------
#if PSI_SWEATER_EXACT_WORKER_SELECTION && defined( _WIN32 ) && !defined( _WIN64 )
struct _IMAGE_DOS_HEADER;
extern "C" _IMAGE_DOS_HEADER __ImageBase;
#endif
//------------------------------------------------------------------------------
namespace psi::sweater::generic
{
//------------------------------------------------------------------------------

#ifdef __clang__
// Clang does not support [[ (un)likely ]] cpp attributes
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-attributes"
#endif // clang

namespace events
{
#if defined( __GNUC__ )
#   define WEAK __attribute__(( weak ))
#else
#   define WEAK
#endif

    WEAK void caller_join_begin        ( bool /*spinning*/                                                                                 ) noexcept {}
    WEAK void caller_join_end          (                                                                                                   ) noexcept {}
    WEAK void caller_work_begin        (                                          std::uint32_t /*iterations*/                             ) noexcept {}
    WEAK void caller_work_end          (                                                                                                   ) noexcept {}
    WEAK void worker_work_begin        ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}
    WEAK void worker_work_end          ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}
    WEAK void worker_sleep_begin       ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}
    WEAK void worker_sleep_end         ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}

    WEAK void spread_begin             ( std::uint32_t /*iterations*/                                                                      ) noexcept {}
    WEAK void spread_preexisting_work  (                                          hardware_concurrency_t /*items_in_shop*/                 ) noexcept {}
    WEAK void spread_recursive_call    ( hardware_concurrency_t /*worker_index*/, hardware_concurrency_t /*items_in_shop*/                 ) noexcept {}
    WEAK void spread_end               ( hardware_concurrency_t /*helpers*/         , bool /*caller_used*/                                 ) noexcept {}
    WEAK void spread_without_slot      (                                          std::uint32_t /*iterations*/                             ) noexcept {}
    WEAK void spread_invite            ( hardware_concurrency_t /*workers*/                                                                ) noexcept {}
    WEAK void spread_entry_enters      ( bool /*invited*/                                                                                  ) noexcept {}
    WEAK void alone_claims_decided     ( std::chrono::nanoseconds /*alone_for*/, bool /*larger_claims*/                                    ) noexcept {}
    WEAK void spread_leapfrog          (                                                                                                   ) noexcept {}

    WEAK void worker_thread_init       ( hardware_concurrency_t /*worker_index*/                                                           ) noexcept {}

#undef WEAK
} // namespace events

namespace
{
    // The pool the current thread is a worker of, and which of its workers it
    // is. Asking the shop's item counter instead whether a spread is a
    // recursive one does not work: an item is counted only after it was
    // queued, so it can already be running (and spreading) while the shop
    // still looks empty.
    constinit thread_local shop const *           this_threads_shop  { nullptr };
    constinit thread_local hardware_concurrency_t this_threads_worker{ 0       };

    // How many spreads this thread is the caller of (frames of
    // shop::spread_with_helpers()): a worker's spread at depth d uses the
    // worker's d-th slot (see shop::take_slot()).
    constinit thread_local std::uint8_t           this_threads_spread_depth{ 0 };
#if PSI_SWEATER_CPU_SHARING
    // The shop of a counted spread that this thread runs alone. Such a spread
    // has no slot, so spread_slot::running_in does not show it.
    constinit thread_local shop const *           this_thread_runs_alone_in{ nullptr };
#endif // PSI_SWEATER_CPU_SHARING

    // Out of line: called once per worker thread, and kept out of the code
    // generated for the worker loop.
    BOOST_NOINLINE
    void this_thread_is_worker( shop const & parent, hardware_concurrency_t const worker_index ) noexcept
    {
        this_threads_shop   = &parent;
        this_threads_worker = worker_index;
    }

    // The events receive the number of items as a hardware_concurrency_t, so a
    // larger count is clamped to the largest value of that type.
    hardware_concurrency_t event_items( std::uint32_t const items ) noexcept
    {
        return static_cast<hardware_concurrency_t>( std::min<std::uint32_t>( items, std::numeric_limits<hardware_concurrency_t>::max() ) );
    }
} // anonymous namespace

#if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
#ifdef __ANDROID__
// Android has a value of its own, not tuned together with the general default
// below.
std::uint32_t shop::worker_spin_count{ 100 * 1000 };
#else
// Small on purpose -- see generic_config.hpp's spin-before-suspension note:
// ~1k nops captures the catch-the-next-dispatch win (fire flat-to-better,
// back-to-back small-spread join ~30-40% faster on Apple Silicon) while
// large counts regress both by oversubscribing the cores after a join.
#if PSI_SWEATER_X86_CORES
// A round of the spin is eight nop()s, which x86 makes pause instructions.
// On a hybrid Intel CPU (Arrow Lake) a pause takes 9 to 39 ns, the efficiency
// cores being the slow ones, while ARM's yield takes about a cycle. 1000 rounds
// would therefore spin for 70 to 310 us there. 300 rounds spin for 20 to 90 us,
// about as long as waking a sleeping worker takes, and use less than half the
// CPU time of 1000 rounds while the pool is mostly idle. On Windows they make
// the median empty spread of 1024 iterations slower and its p99 faster (see
// docs/platforms.md, which also records why Apple silicon keeps 1000 rounds).
// TODO: the spin is counted in rounds, so its length in time depends on the
//       core: 20 to 90 us on Arrow Lake depending on whether the worker sits on
//       a performance or an efficiency core. A spin bounded by time (read the
//       clock every few rounds) would last the same on every core. It costs a
//       clock read per few rounds and changes what the public
//       `worker_spin_count` means, so it needs a new setting beside it.
std::uint32_t shop::worker_spin_count{ 300 };
#else
std::uint32_t shop::worker_spin_count{ 1000 };
#endif // PSI_SWEATER_X86_CORES
#endif // Android
#if PSI_SWEATER_USE_CALLER_THREAD
std::uint32_t shop::caller_spin_count{ 100 * 1000 };
#endif // PSI_SWEATER_USE_CALLER_THREAD
#endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION

// Whether a spread that finds the whole pool asleep invites every seat at once
// (see shop::pool_sleeps()). Only on x86, where a worker spins for tens of
// microseconds before it sleeps, so that a sleeping pool has been idle at
// least that long. On Arm the spin lasts about 3 us and the pool is asleep
// between the spreads of a burst as well: there, waking every seat made a
// burst of 8 small spreads on an Apple M4 Pro 75% slower (2.5 to 4.3 us),
// while spreads from a parked pool got only 7 to 10% faster.
// TODO: the caller makes every one of those wake calls itself before it starts
//       on its own pieces, so a spread of 20 us of work from a parked pool takes
//       34 us instead of 20 us (AMD, 32 threads). It buys a shorter time until
//       all helpers run for larger spreads. The caller could wake a few seats
//       and hand the rest to the first helpers that arrive, as the invite tree
//       does for a pool that is awake; that needs a rule for how many wake
//       calls the caller makes first, to be measured per platform (the wake
//       costs 2.9 to 5.4 us on Linux and more on Windows).
[[ maybe_unused ]] static constexpr bool invite_every_seat_of_a_sleeping_pool{ PSI_SWEATER_X86_CORES };

// Store-load (Dekker) pairings: two threads each publish their own atomic,
// fence, then read the other's
//     A: publish x; fence; read y        B: publish y; fence; read x
// and the outcome to rule out is that both reads miss the other side's
// publication. A seq_cst fence on each side rules it out: the side whose fence
// comes later in the single total order of seq_cst operations reads the
// other's publication (or a later value). Without the fences it is allowed
// even when the publication is a seq_cst read-modify-write, as the read after
// it is relaxed and so not part of that order: an ARMv8.0 exclusive pair
// (ldaxr/stlxr), for one, lets a later plain load be satisfied before its
// store is visible to other cores. On x86 every read-modify-write is a locked
// instruction, which no later load passes, so there only the compiler has to
// be kept from moving the load up (a property of the x86 mapping, not one the
// C++ model promises), which is why begin_executing() sets executing_ with an
// exchange, not a store.
//
// - The busy pairing: enqueue_on() signals the target (a fetch_add on its
//   event_ count), fences, reads its executing_; begin_executing() sets
//   executing_ (an exchange), fences, reads its event_ count (try_wait()).
//   Ruled out: the enqueuer sees the worker not running an item and the
//   worker sees no token, leaving the item queued behind the running one with
//   no other worker woken. Whichever side sees the other wakes an idle worker
//   to steal the item (both may, then one is woken for nothing). wake_idle()
//   does the enqueuer's part too, for the worker that it wakes to steal.
// - The idle pairing: a producer queues the item, fences (in wake_idle()),
//   reads the idle set; a worker sets its bit in the set (set_idle(), a
//   fetch_or), fences, reads the queue (empty()). Ruled out: the producer sees
//   no idle worker and the worker sees an empty queue, so the worker sleeps
//   while the item waits with nobody signalled. The producer side fences on
//   every architecture: the queue publishes an item with a release store, not
//   a read-modify-write.
#if PSI_SWEATER_EXACT_WORKER_SELECTION
static void fence_after_rmw() noexcept
{
#if PSI_SWEATER_X86_CORES
    std::atomic_signal_fence( std::memory_order_seq_cst );
#else
    std::atomic_thread_fence( std::memory_order_seq_cst );
#endif
}
#endif // PSI_SWEATER_EXACT_WORKER_SELECTION

// A spread whose iterations are claimed, piece by piece, by whoever gets to
// them, instead of being handed out up front. The caller claims pieces like
// everybody else (it may be a worker of this pool itself, or find the pool
// busy, and so cannot count on the workers), so the spread completes even if
// no worker ever turns up, and it waits only for the workers that have joined
// it. The state of the spread lives on the caller's stack, for the duration of
// the call: no allocation and no reference count per spread (docs/spread.md
// records what the alternatives measured).
struct shop::stack_spread
{
    using cursor_t = std::uint64_t; // counts pieces, wider than needed: late claims overshoot the last one

    // The pieces come in rounds (the factoring of parallel loops of Hummel,
    // Schonberg and Flynn): each round cuts half of the iterations that are
    // left into as many pieces as the spread has participants, and the last
    // round cuts the rest into twice as many. The first pieces are half a
    // participant's share, so a participant that comes late still finds
    // pieces left; the last ones a sixteenth of it, so the participants run
    // out of pieces close together, and the caller waits for its helpers for
    // at most about one of those. A spread is claimed in five pieces per
    // participant, about as many as in pieces of one size a quarter of a share
    // (whose last ones kept the caller waiting several times as long).
    // https://doi.org/10.1145/135226.135232
    static constexpr std::uint8_t halving_rounds{ 3 };

    stack_spread( spread_work_template_t const & work, iterations_t iterations, hardware_concurrency_t participants ) noexcept;

    // Every piece of the rounds that halve what is left has an owner, the
    // participant with its number in the round (the caller is 0, a worker its
    // index + 1), so that a thread that spreads over the same data again and
    // again runs the same seven eighths of it as the time before and finds
    // them in its own cache (the parts per worker of the spread that came
    // before did the same for all of it). Round by round, a participant takes
    // its own piece first and then the pieces of the round that nobody took
    // (a participant that is late or has no core loses its pieces to the
    // others, larger ones first, as without owners); the last round is handed
    // out by the shared cursor alone. Only a round cut into a piece for every
    // participant has owners, and the rounds before it have owners too: in a spread of
    // fewer than eight iterations per participant the later rounds have fewer
    // pieces, and their owners would be the low-numbered participants, the
    // caller first, which would then run a piece in every round of a short
    // spread (a 50 us spread of one iteration per participant took 25% longer
    // with them on a 32 thread AMD machine). A spread of more participants than
    // a round can track (64) has no owners.
    static constexpr std::uint8_t max_owned{ 64 };

    bool all_claimed() const noexcept
    {
        for ( std::uint8_t round{ 0 }; round < owned_rounds; ++round )
            if ( unclaimed[ round ].load( std::memory_order_relaxed ) )
                return false;
        return next.load( std::memory_order_relaxed ) >= pieces;
    }

    struct range { iterations_t start, end; };
    range        piece_range( cursor_t index ) const noexcept;
    std::uint8_t round_of   ( cursor_t index ) const noexcept;

    // The completion of a piece needs no signal of its own: the participant
    // that claimed it runs it and then claims the next one, and the caller
    // learns that the others are done from the slot (spread_slot::leave()).
    // Whoever claims the last piece closes the slot to newcomers: a worker
    // that would join later finds nothing to do, and the caller would have to
    // wait for it to leave all the same (for however long it is kept off its
    // core). The caller of a nested spread that has not invited anybody yet
    // passes the slot of the spread it is nested in: after each of its pieces
    // it invites as soon as the nesting rule lets it (see
    // shop::invite_helpers()).
    // A caller that found no idle worker to invite (or left them to the
    // spread around it) takes more pieces at a time while nobody has joined:
    // each claim twice the one before, up to the even shares of alone_claim_shares participants. On a pool whose workers
    // are all busy the caller usually runs the whole spread alone, and every
    // claim is an atomic read-modify-write: a spread of 1024 tiny iterations
    // made 128 of them in pieces of a quarter of a share, and took 3.2 instead
    // of 1.8 us on a 32 thread Intel machine (1.9 us with this limit, 2.2 us
    // with a limit of one share). A worker that becomes free still finds
    // pieces left: the claims start with one piece, so that none runs for
    // much longer than the caller has already been alone, and none takes more
    // than an eighth of a spread over 32 threads. As soon as a helper has
    // joined, the caller takes one piece at a time again. Inside a spread of
    // this pool the busy workers are the helpers of the spread around, who
    // come by the ticket as soon as their pieces end; the nested spreads of
    // 64 short leaves, each run by its caller alone, took 10.7 instead of 8.5
    // us on an 8 thread AMD machine when their callers claimed piece by
    // piece. The claims grow only when the caller's first piece took less
    // than alone_short_piece: a claim can last about as long as the caller has been alone, and a worker that
    // becomes free in the meantime waits for it; longer pieces are worth a
    // claim each (a 100 ms spread on a pool freed after 5 ms took 11 instead
    // of 8.2 ms on a 32 thread AMD machine when claims of 1.6 ms pieces grew).
    // TODO: a nested spread of 64 x 64 trivial leaves still takes about 15%
    //       longer than on master (8.5 against 7.6 us on an 8 thread AMD
    //       machine). Two costs remain: the search of the idle set for a
    //       worker to invite, which finds nobody when the pool is busy and is
    //       repeated by every inner spread, and the claims that start small and
    //       grow, which are more atomic operations than master's fixed split.
    //       Two ways to remove them: have the parent spread remember that its
    //       last search found no idle worker and let the inner spreads skip
    //       the search until a worker goes idle (costs one more shared word
    //       that every going-idle worker must write), or size the first claim
    //       from the piece count and the number of participants (costs a
    //       wrong guess when the pool frees up mid-spread, which is the case
    //       the 5 us limit below protects).
    static constexpr std::uint8_t             alone_claim_shares{ 4 };
    static constexpr std::chrono::nanoseconds alone_short_piece { 5000 };
    void run_pieces( spread_slot & slot, hardware_concurrency_t participant, spread_slot const * quiet_inside = nullptr, bool alone_on_a_busy_pool = false ) const noexcept;

    // A round's pieces are size iterations long, the first longer_ones of
    // them one more.
    struct round_t { std::uint32_t first_piece; iterations_t start, size, longer_ones; };

    spread_work_template_t const & piece ;
    std::uint32_t                  pieces;
    std::uint8_t                   owned_rounds{ 0 }; // the first rounds, whose pieces have owners
    round_t                        rounds[ halving_rounds + 1 ];
    alignas( thrd_lite::destructive_interference_size )
    mutable std::atomic<std::uint64_t>          unclaimed[ halving_rounds ]{}; // per round, the owned pieces nobody has taken yet, a bit each
    mutable std::atomic<cursor_t>               next   { 0 }; // the shared cursor, past the owned pieces
    mutable std::atomic<hardware_concurrency_t> helpers{ 0 }; // how many joined, for spread_slot::ran_alone and events::spread_end()
    // The workers (a bit each, the index modulo 64) that run a spread nested
    // in a piece of this one right now: where the caller looks for pieces to
    // run while it waits for its helpers (see shop::leapfrog()). A bit can
    // stand for two workers and be cleared by one of them while the other's
    // spread is still open: the caller then misses that spread, which is
    // only a lost chance to help.
    mutable std::atomic<std::uint64_t>          nested { 0 };
}; // struct stack_spread

// The gate between the queue entries for a spread and the spread's state on
// its caller's stack. An entry names a slot, never a spread: whichever spread
// is open in the slot when a worker gets to the entry is the one it helps, so
// an entry that outlives its spread touches nothing but the slot, which the
// shop owns (and frees only after it drained its queue, see
// stop_and_destroy_pool()). One word holds everything a helper must check and
// change to join, so that joining is a single compare-and-swap:
//  - joined : helpers that have joined and not yet left,
//  - seats  : helpers the spread can still use; non-zero is what makes it
//             open. Set by its owner, taken one by one by the helpers that
//             join, zeroed by whoever claims the last piece and by the owner
//             once its own claim failed,
//  - ticket : the slot's ticket is queued (or about to be): set by whoever
//             queues it, cleared by whoever dequeues it and does not put it
//             back,
//  - sleeper: the owner sleeps on done until joined drops to zero (set only
//             after seats were zeroed), so the last one to leave signals it,
//  - owned  : a slot shared by the threads that are not workers is taken,
//  - continuation: the owner is a coroutine (spread_async()) that suspended
//             with helpers still joined, so the last one to leave resumes it
//             (set only after seats were zeroed, never with sleeper),
//  - relies : the spread invited nobody and relies on the worker that runs an
//             invite still queued to invite the others (see below). Set or
//             cleared by publish(), cleared by the first invited worker that
//             sees it, which then invites them,
//  - invites: invites to the slot that are still queued: added by whoever
//             queues one, taken off by the worker that runs it.
// Every change of the word between a publish and the owner's return is a
// read-modify-write, none a plain store: the owner learns that the helpers
// are done from a value in the release sequence of each helper's leave().
// This is the lifetime split of libdispatch's dispatch_apply (the caller's
// closure is read only after an index was claimed), with the
// reference-counted heap object replaced by a gate the shop owns.
//
// Two kinds of entry name a slot, for two kinds of worker:
//  - the ticket, at most one per slot, is for workers that are busy when the
//    spread starts and run out of work while it still runs: it is an item of
//    the queue among the others, and a worker that takes it while seats are
//    left puts it back before it joins, for the next one. A ticket outlives
//    its spread only until a worker gets to it, and the next spread in the
//    slot reuses it without queueing anything, so a thread that spreads over
//    and over leaves one entry behind, not one per spread,
//  - an invite is handed to a worker that was just claimed from the idle set,
//    on that worker's own queue (wake_idle()), so it wakes, takes it first,
//    invites up to two more while seats are left and then joins: W helpers
//    after about log2( W ) wake-ups (on x86, a spread that finds the whole
//    pool asleep invites every seat itself, see shop::pool_sleeps()), with no
//    shared entry on the way
//    (the way OpenCV's pool hands each woken worker its job, and the way the
//    spread used to hand out its slices). A worker returns to the idle set
//    only after it emptied its own queue, so there is about one invite per
//    worker, each for about one wake-up (a second one can follow if the
//    inviter loses its core between claiming the worker and queueing the
//    first: the worker may run another item meanwhile, go idle again and be
//    claimed again). A spread invites nobody while an invite to its slot and
//    the slot's ticket are still queued and the spread before it in the slot
//    ran alone: that spread was over before the invited worker could come, and
//    the worker joins the spread that is open in the slot by then and invites
//    the rest. A thread that spreads over and over would otherwise wake one
//    more worker for every spread while the one it woke for the spread before
//    is still on its way, and a wake costs the caller a system call when the
//    worker sleeps. The invited worker may be past the point where it invites
//    others already: it saw how many workers the spread that ran alone wanted,
//    or that no spread was open, and lost its core before it joined. Hence the
//    relies bit, which it looks at again as it joins. A spread that has to
//    queue its ticket does not rely on that worker: it may look for idle
//    workers before the ticket is queued, and miss one that is about to sleep
//    and has found the queue empty. A spread that other workers joined says
//    nothing about the invites still queued: those that were quick have been
//    run, and the ones left may be waiting for a core.
// Neither does the other's job: a spread whose pieces block until another
// thread takes part relies on the ticket alone once every helper is inside a
// piece, and a ticket alone ramps up through one entry.
struct alignas( thrd_lite::destructive_interference_size ) shop::spread_slot
{
    using gate_t = std::uint64_t;

    static constexpr unsigned seats_shift{ 16 };
    static constexpr gate_t   joined_one { gate_t{ 1 } };
    static constexpr gate_t   joined_mask{ ( gate_t{ 1 } << seats_shift ) - 1 };
    static constexpr gate_t   seats_one  { gate_t{ 1 } << seats_shift };
    static constexpr gate_t   seats_mask { joined_mask << seats_shift };
    static constexpr gate_t   ticket_bit { gate_t{ 1 } << 32 };
    static constexpr gate_t   sleeper_bit{ gate_t{ 1 } << 33 };
    static constexpr gate_t   owned_bit  { gate_t{ 1 } << 34 };
    static constexpr gate_t   continuation_bit{ gate_t{ 1 } << 35 };
    static constexpr gate_t   relies_bit { gate_t{ 1 } << 36 };
    static constexpr unsigned invites_shift{ 40 };
    static constexpr gate_t   invite_one   { gate_t{ 1 } << invites_shift };
    static constexpr gate_t   invites_mask { joined_mask << invites_shift };
    static_assert( sizeof( hardware_concurrency_t ) <= 2, "joined, seats and invites are 16 bits each" );

    static hardware_concurrency_t seats_of( gate_t const gate ) noexcept { return static_cast<hardware_concurrency_t>( ( gate & seats_mask ) >> seats_shift ); }

    // The slot of the spread whose piece this thread runs, if any (set
    // around stack_spread::run_pieces()).
    static constinit thread_local spread_slot const * running_in;

    hardware_concurrency_t seats() const noexcept { return seats_of( gate.load( std::memory_order_relaxed ) ); }

    // The owner side ---------------------------------------------------------

    // Opens the slot. Returns whether the ticket has to be queued (whoever
    // takes a ticket that is still queued either sees the seats and joins, or
    // cleared the bit before, and then this sees it clear) and whether the
    // spread has to invite a worker, or relies on one that is on its way.
    struct published { bool queue_ticket; bool invite; };
    published publish( stack_spread const & spread, hardware_concurrency_t const seats ) noexcept
    {
        // Nobody reads p_spread now: a helper reads it only after it joined,
        // and nobody can join while seats are zero.
        p_spread = &spread;
        auto current{ gate.load( std::memory_order_relaxed ) };
        BOOST_ASSERT( !( current & ( seats_mask | joined_mask | sleeper_bit | continuation_bit ) ) );
        // Release: a helper that joins sees p_spread and the state it points
        // to. A compare-and-swap, not a store, although only the owner opens
        // a slot: the ticket bit is not the owner's alone (whoever dequeues a
        // ticket of an earlier spread clears it), and the swap says which of
        // the two happened first.
        for ( ; ; )
        {
            auto const relies { ( current & invites_mask ) && ( current & ticket_bit ) && ran_alone };
            auto const desired{ ( current & ~relies_bit ) | ( gate_t{ seats } << seats_shift ) | ticket_bit | ( relies ? relies_bit : 0 ) };
            if ( gate.compare_exchange_weak( current, desired, std::memory_order_release, std::memory_order_relaxed ) )
                return { .queue_ticket = !( current & ticket_bit ), .invite = !relies };
        }
    }

    // Called by the participant that claims the last piece: nobody joins
    // after this.
    void close_to_newcomers() noexcept { gate.fetch_and( ~seats_mask, std::memory_order_relaxed ); }

    // Closes the slot to newcomers (if the last piece did not already see to
    // it) and waits for the helpers that joined to leave. It spins first
    // (see shop::join_spin()), then sleeps on done, which a leaving helper
    // signals without touching the caller's stack.
    void wait_for_helpers( [[ maybe_unused ]] bool const caller_is_worker ) noexcept
    {
        auto current{ gate.fetch_and( ~seats_mask, std::memory_order_acquire ) };
        for ( ; ; )
        {
            if ( !( current & joined_mask ) )
                return;
            if ( gate.compare_exchange_weak( current, current | sleeper_bit, std::memory_order_acquire, std::memory_order_acquire ) )
                break;
        }
#   if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
        // The spin does not yield the core, unlike the spin of an idle worker
        // (see thrd_lite::spin_rounds_per_yield): beside 16 busy threads on a
        // 32 thread AMD machine, a caller that yielded while it waited for its
        // helpers lost its core to one of them and made empty spreads 15 to
        // 19% slower.
        auto const spin{ p_parent->join_spin( caller_is_worker ) };
        auto       left{ current & joined_mask };
        std::uint32_t rounds_without_one{ 0 };
        auto signalled{ false };
        for ( std::uint32_t round{ 0 }; round < spin.rounds; ++round )
        {
            if ( ( signalled = done.try_wait() ) )
                break;
#       if PSI_SWEATER_EXACT_WORKER_SELECTION
            // Every 64 rounds, and in the first one: pieces of spreads nested
            // in this one (see shop::leapfrog()). Running them counts as
            // progress for the patience below.
            if ( !( round % 64 ) && p_parent->leapfrog( *this ) )
            {
                rounds_without_one = 0;
                continue;
            }
#       endif // EWS
            thrd_lite::nops( 8 );
            if ( spin.patience ) // spins on only while helpers keep leaving
            {
                auto const joined{ gate.load( std::memory_order_relaxed ) & joined_mask };
                if ( joined < left )
                {
                    left               = joined;
                    rounds_without_one = 0;
                }
                else if ( ++rounds_without_one == spin.patience )
                    break;
            }
        }
#   if PSI_SWEATER_EXACT_WORKER_SELECTION
        while ( !signalled && p_parent->leapfrog( *this ) )
            signalled = done.try_wait();
#   endif // EWS
        if ( !signalled )
            done.wait();
#   else
#   if PSI_SWEATER_EXACT_WORKER_SELECTION
        auto signalled{ false };
        while ( !signalled && p_parent->leapfrog( *this ) )
            signalled = done.try_wait();
        if ( !signalled )
#   endif // EWS
        done.wait();
#   endif
        // Acquire: this is what orders every helper's last access to the
        // state before the return (the semaphore orders only the last one).
        [[ maybe_unused ]] auto const last{ gate.fetch_and( ~sleeper_bit, std::memory_order_acquire ) };
        BOOST_ASSERT( !( last & joined_mask ) );
    }

    // The owner of an awaited spread, once it has no pieces left: closes the
    // slot to newcomers and, while helpers are still joined, hands them the
    // coroutine to resume. Returns whether it did (the coroutine then
    // suspends); if not, every helper has left already.
    bool hand_over( std::coroutine_handle<> const awaiting ) noexcept
    {
        // Read only by a helper that saw continuation_bit, which is set below.
        continuation = awaiting;
        auto current{ gate.fetch_and( ~seats_mask, std::memory_order_acquire ) };
        for ( ; ; )
        {
            if ( !( current & joined_mask ) )
                return false;
            // Release: the helper that leaves last reads continuation.
            if ( gate.compare_exchange_weak( current, current | continuation_bit, std::memory_order_acq_rel, std::memory_order_acquire ) )
                return true;
        }
    }

    // The coroutine of an awaited spread runs again: every helper has left.
    void taken_back() noexcept
    {
        // Acquire: every helper's last access to the spread's state comes
        // before this, as in wait_for_helpers().
        [[ maybe_unused ]] auto const last{ gate.fetch_and( ~continuation_bit, std::memory_order_acquire ) };
        BOOST_ASSERT( !( last & joined_mask ) );
    }

    // Shared slots only. A swap that fails because a worker took or put back
    // the slot's ticket in the meantime is tried again: only the owned bit
    // says whether the slot is taken.
    bool take() noexcept
    {
        auto current{ gate.load( std::memory_order_relaxed ) };
        // Acquire: the helpers of the previous owner read p_spread before
        // they left, which that owner saw before it gave the slot back.
        while ( !( current & owned_bit ) )
        {
            if ( gate.compare_exchange_weak( current, current | owned_bit, std::memory_order_acquire, std::memory_order_relaxed ) )
                return true;
        }
        return false;
    }
    void give_back() noexcept { gate.fetch_and( ~owned_bit, std::memory_order_release ); }

    // The helper side --------------------------------------------------------

    // An invite to the slot is about to be queued (counted before, so that
    // the worker that runs it never takes off what was not added), or could
    // not be.
    void invite_sent  () noexcept { gate.fetch_add( invite_one, std::memory_order_relaxed ); }
    void invite_unsent() noexcept { gate.fetch_sub( invite_one, std::memory_order_relaxed ); }

    // Joins the spread open in the slot, if it has a seat left: only then may
    // its state be touched. A ticket gives up the ticket bit and an invite
    // its count either way; a helper that already put the ticket back gives
    // up nothing. An invite also clears the relies bit, and relied_on says
    // whether it was set.
    enum struct came_by : std::uint8_t { ticket, invite, ticket_put_back };
    struct entered { bool joined; hardware_concurrency_t seats_left; bool relied_on; };
    entered enter( came_by const how ) noexcept
    {
        auto current{ gate.load( std::memory_order_relaxed ) };
        for ( ; ; )
        {
            BOOST_ASSERT( ( how != came_by::invite ) || ( current & invites_mask ) );
            auto       desired{ ( how == came_by::ticket ) ? ( current & ~ticket_bit ) : ( how == came_by::invite ) ? ( ( current - invite_one ) & ~relies_bit ) : current };
            bool const join   { ( current & seats_mask ) != 0 };
            if ( join )
            {
                BOOST_ASSERT( ( current & joined_mask ) != joined_mask );
                desired += joined_one - seats_one;
            }
            else if ( desired == current )
                return { false, 0, false };
            if ( gate.compare_exchange_weak( current, desired, join ? std::memory_order_acquire : std::memory_order_relaxed, std::memory_order_relaxed ) )
                return { join, seats_of( desired ), ( current & ~desired & relies_bit ) != 0 };
        }
    }

    // A helper that came by the ticket, gave up the ticket bit and joined
    // with seats left puts it back (before it starts on the pieces), for the
    // next worker that runs out of other work. Returns whether it has to be
    // queued.
    bool put_ticket_back() noexcept { return !( gate.fetch_or( ticket_bit, std::memory_order_relaxed ) & ticket_bit ); }

    // The last touch of the spread's state happened before this.
    void leave() noexcept
    {
        auto const before{ gate.fetch_sub( joined_one, std::memory_order_release ) };
        BOOST_ASSERT( before & joined_mask );
        if ( ( before & ( joined_mask | sleeper_bit ) ) == ( joined_one | sleeper_bit ) ) [[ unlikely ]]
            done.signal(); // a semaphore of the shop: the owner may already be gone from the call
        else if ( ( before & ( joined_mask | continuation_bit ) ) == ( joined_one | continuation_bit ) ) [[ unlikely ]]
        {
            // Acquire: this reads a value of the release sequence of the
            // owner's hand_over() and of every other helper's leave(), so the
            // coroutine sees the owner's continuation and all their pieces.
            // Resuming it is the last access to the slot: the coroutine gives
            // the slot back, and another spread may take it at once.
            [[ maybe_unused ]] auto const synchronised{ gate.load( std::memory_order_acquire ) };
            auto const awaiting{ continuation };
            awaiting.resume();
        }
    }

    // The only thing a spread queues, a ticket or an invite (see above). It
    // is an item of the shop like any other until a worker gets to it: it
    // counts in number_of_items(), runs with the worker's executing_ set, and
    // the worker that picks it up helps with a spread that is not its own
    // until its pieces run out. A caller that waits for its own spread never
    // does: it takes nothing from the queue.
    struct entry
    {
        void operator()() noexcept;
        spread_slot * p_slot   ;
        bool          is_ticket;
    }; // struct entry

    // What a worker runs when it joins, while it spins for work, a spread
    // that asked for idle workers (see shop::spin_for_work()). Nothing was
    // queued for it, so it takes a seat and gives up nothing, and it invites
    // nobody: the other spinning workers see the spread as it did, and the
    // invites of the caller and its helpers reach the sleeping ones.
    struct spinner_entry
    {
        void operator()() noexcept;
        spread_slot * p_slot;
    }; // struct spinner_entry

    std::atomic<gate_t>  gate    { 0       };
    stack_spread const * p_spread{ nullptr }; // written by the owner before publish(), read by a helper after enter()
    // The slot of the spread in whose piece the owner opened the spread in
    // this slot (a blocking spread only), or none. Written by the owner
    // before publish(), read by callers that look for spreads nested in
    // theirs (shop::leapfrog()), and read again once they have joined.
    std::atomic<spread_slot const *> enclosing{ nullptr };
    bool                 ran_alone{ false   }; // no helper joined the spread before; only owners touch it (the owned bit orders them in a shared slot)
    std::uint32_t        announced{ 0       }; // spreads of this slot named in shop::open_spread_; only owners touch it
    shop               * p_parent{ nullptr }; // set once in create_pool()
    thrd_lite::semaphore done               ; // the owner sleeps here for its helpers to leave
    std::coroutine_handle<> continuation   ; // the coroutine of an awaited spread (see hand_over())
}; // struct spread_slot

constinit thread_local shop::spread_slot const * shop::spread_slot::running_in{ nullptr };

shop::stack_spread::stack_spread( spread_work_template_t const & work, iterations_t const iterations, hardware_concurrency_t const participants ) noexcept
    : piece{ work }
{
    iterations_t  start{ 0 };
    std::uint32_t first{ 0 };
    for ( std::uint8_t round{ 0 }; round <= halving_rounds; ++round )
    {
        auto const last  { round == halving_rounds };
        auto const length{ last ? ( iterations - start ) : ( ( iterations - start ) / 2 ) };
        auto const cut_in{ std::min<iterations_t>( std::uint32_t{ participants } * ( last ? 2U : 1U ), length ) }; // no empty pieces
        rounds[ round ] = { .first_piece = first, .start = start, .size = cut_in ? length / cut_in : 0, .longer_ones = cut_in ? length % cut_in : 0 };
        start += length;
        first += cut_in;
    }
    pieces = first;
    if ( participants <= max_owned )
    {
        for ( ; owned_rounds < halving_rounds; ++owned_rounds )
        {
            auto const owned{ rounds[ owned_rounds + 1 ].first_piece - rounds[ owned_rounds ].first_piece };
            if ( owned != participants )
                break;
            unclaimed[ owned_rounds ].store( ( owned == 64 ) ? ~std::uint64_t{ 0 } : ( ( std::uint64_t{ 1 } << owned ) - 1 ), std::memory_order_relaxed );
        }
        next.store( rounds[ owned_rounds ].first_piece, std::memory_order_relaxed );
    }
}

std::uint8_t shop::stack_spread::round_of( cursor_t const index ) const noexcept
{
    BOOST_ASSUME( index < pieces );
    std::uint8_t round{ halving_rounds };
    while ( index < rounds[ round ].first_piece )
        --round;
    return round;
}

shop::stack_spread::range shop::stack_spread::piece_range( cursor_t const index ) const noexcept
{
    auto const & round { rounds[ round_of( index ) ] };
    auto const   nth   { static_cast<iterations_t>( index - round.first_piece ) };
    auto const   longer{ nth < round.longer_ones };
    auto const   start { round.start + nth * round.size + ( longer ? nth : round.longer_ones ) };
    return { start, start + round.size + longer };
}

void shop::stack_spread::run_pieces( spread_slot & slot, hardware_concurrency_t const participant, spread_slot const * quiet_inside, bool alone_on_a_busy_pool ) const noexcept
{
    auto const enclosing{ spread_slot::running_in };
    spread_slot::running_in = &slot;
    auto const    own      { ( participant < max_owned ) ? ( std::uint64_t{ 1 } << participant ) : 0 };
    std::uint8_t  round    { 0     };
    bool          own_tried{ false };
    std::uint64_t left     { 0     }; // what was last seen unclaimed in the round, once own_tried
    std::uint64_t taken    { 0     }; // pieces of the round taken at once and not run yet
    std::uint32_t claim    { 1     }; // how many pieces to take at once (more than one only alone on a busy pool)
    auto const    alone_since{ alone_on_a_busy_pool ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{} };
    // Takes the next owned pieces for this participant, if any are left: the
    // first one and how many follow it.
    auto const take_owned{ [ & ]( cursor_t & first, std::uint32_t & count ) noexcept
    {
        while ( round < owned_rounds )
        {
            if ( taken ) // what was taken at once runs a contiguous stretch at a time
            {
                auto const lowest{ std::countr_zero( taken ) };
                auto const run   { std::countr_one( taken >> lowest ) };
                taken &= ( run == 64 ) ? 0 : ~( ( ( std::uint64_t{ 1 } << run ) - 1 ) << lowest );
                first  = rounds[ round ].first_piece + static_cast<cursor_t>( lowest );
                count  = static_cast<std::uint32_t>( run );
                return true;
            }
            auto & unclaimed_in_round{ unclaimed[ round ] };
            if ( !own_tried )
            {
                // One read-modify-write takes the own piece if it is still
                // there and reads which others are (a participant without a
                // piece of its own clears nothing).
                own_tried = true;
                left      = unclaimed_in_round.fetch_and( ~own, std::memory_order_relaxed );
                if ( left & own )
                {
                    first = rounds[ round ].first_piece + participant;
                    count = 1;
                    return true;
                }
            }
            left &= ~own;
            if ( !left )
            {
                ++round;
                own_tried = false;
                continue;
            }
            std::uint64_t wanted;
            if ( claim == 1 ) [[ likely ]]
            {
                // The first piece after the own one, so that the participants
                // that run out of pieces at once try different ones.
                wanted = std::uint64_t{ 1 } << ( ( std::countr_zero( std::rotr( left, static_cast<int>( participant % max_owned ) ) ) + participant ) % max_owned );
            }
            else
            {
                // The caller, alone: the first claim pieces that are left.
                wanted = 0;
                auto rest{ left };
                for ( auto n{ claim }; n && rest; --n, rest &= rest - 1 )
                    wanted |= rest & ( ~rest + 1 );
            }
            left   = unclaimed_in_round.fetch_and( ~wanted, std::memory_order_relaxed );
            taken  = left & wanted;
            left  &= ~wanted;
        }
        return false;
    } };
    for ( ; ; )
    {
        cursor_t      first;
        std::uint32_t count;
        if ( !take_owned( first, count ) )
        {
            first = next.fetch_add( claim, std::memory_order_relaxed );
            if ( first >= pieces )
                break;
            count = static_cast<std::uint32_t>( std::min<cursor_t>( claim, pieces - first ) );
            if ( first + count == pieces )
                slot.close_to_newcomers();
        }
        auto claimed_range{ piece_range( first ) };
        if ( count > 1 ) [[ unlikely ]]
            claimed_range.end = piece_range( first + count - 1 ).end;
        auto   claimed{ piece };
        auto & setup  { claimed.target_as<spread_work_base>() };
        setup.start_iteration = claimed_range.start;
        setup.  end_iteration = claimed_range.end;
        claimed();
        if ( alone_on_a_busy_pool ) [[ unlikely ]]
        {
            auto keep_to_one{ helpers.load( std::memory_order_relaxed ) != 0 };
            if ( !keep_to_one && ( claim == 1 ) )
            {
                auto const alone_for{ std::chrono::steady_clock::now() - alone_since };
                keep_to_one = ( alone_for > alone_short_piece );
                events::alone_claims_decided( std::chrono::duration_cast<std::chrono::nanoseconds>( alone_for ), !keep_to_one );
            }
            if ( keep_to_one )
            {
                claim                = 1;
                alone_on_a_busy_pool = false;
            }
            else // a piece of a round is half the size of one of the round before
                claim = std::min<std::uint32_t>( claim * 2, ( alone_claim_shares * 2U ) << round_of( first + count - 1 ) );
        }
        if ( quiet_inside && !all_claimed() ) [[ unlikely ]]
        {
            if ( slot.p_parent->invite_helpers( slot, quiet_inside, false ) != invite_result::quiet )
                quiet_inside = nullptr;
        }
    }
    spread_slot::running_in = enclosing;
}

void shop::spread_slot::entry::operator()() noexcept
{
    auto & slot  { *p_slot        };
    auto & parent{ *slot.p_parent };
    // A helper passes the wake on before it joins: the caller invited one of
    // the idle workers, and each helper that finds seats left invites two
    // more. The seats are all that a helper needs to see for that, because
    // they are not zero while the spread has pieces left. A helper that has
    // joined holds the caller at the end of the spread, so it must not lock
    // other workers' queues and wake them (a system call each) while it is
    // joined. A worker woken onto the waker's core can take that core over
    // and spin there for work before it sleeps, and the caller would wait for
    // the waker all that time (about 120 us at the 99th percentile of a 50 us
    // spread from a parked pool under background load, see docs/spread.md).
    // A helper that came by the ticket first puts the ticket back, for the
    // next worker that runs out of other work: it leaves the ticket bit set,
    // queues a new entry and then joins as an invited helper does. The fence
    // of the wake that follows is the producer half of the idle pairing for
    // that entry.
    // Waking up to two sleepers per step is what oneTBB's
    // private_server::wake_some(), Rayon's sub_inactive_thread() and
    // Chromium's thread group do:
    // https://github.com/uxlfoundation/oneTBB/blob/master/src/tbb/private_server.cpp
    // https://github.com/rayon-rs/rayon/blob/main/rayon-core/src/sleep/counters.rs
    // https://github.com/chromium/chromium/blob/main/base/task/thread_pool/thread_group_impl.cc
    auto ticket_put_back{ false };
    auto seen{ slot.gate.load( std::memory_order_relaxed ) };
    if ( !is_ticket && ( seen & spread_slot::relies_bit ) ) [[ unlikely ]] // this worker invites the others now, not again once it joined
        seen = slot.gate.fetch_and( ~spread_slot::relies_bit, std::memory_order_relaxed );
    if ( auto const seats{ spread_slot::seats_of( seen ) }; seats > 1 )
    {
        if ( is_ticket )
        {
            parent.queue_ticket( slot );
            ticket_put_back = true;
        }
        parent.wake_for_spread( slot, std::min<hardware_concurrency_t>( 2, static_cast<hardware_concurrency_t>( seats - 1 ) ), ticket_put_back );
    }
    events::spread_entry_enters( !is_ticket );
    auto const [ joined, seats_left, relied_on ]{ slot.enter( !is_ticket ? spread_slot::came_by::invite : ticket_put_back ? spread_slot::came_by::ticket_put_back : spread_slot::came_by::ticket ) };
    if ( !joined )
        return; // the spread has returned, is full, or has nothing left: only the slot was touched
    auto & spread{ *slot.p_spread };
    spread.helpers.fetch_add( 1, std::memory_order_relaxed );
    // The next spread in the slot can open after the look above at how many
    // workers are wanted. It may rely on this worker if an invite brought it
    // here. If a ticket did, and no more workers were wanted, the worker gave up
    // the ticket bit, which that spread counts on (its owner saw the bit set
    // and queued nothing), so it puts the ticket back. Either way it passes the
    // wake on now, although it has joined.
    if ( ( relied_on || ( is_ticket && !ticket_put_back ) ) && seats_left && !spread.all_claimed() ) [[ unlikely ]]
    {
        auto const ticket_queued{ is_ticket && slot.put_ticket_back() };
        if ( ticket_queued )
            parent.queue_ticket( slot );
        parent.wake_for_spread( slot, std::min<hardware_concurrency_t>( 2, seats_left ), ticket_queued );
    }
    spread.run_pieces( slot, static_cast<hardware_concurrency_t>( this_threads_worker + 1 ) );
    slot.leave();
}

void shop::spread_slot::spinner_entry::operator()() noexcept
{
    auto & slot{ *p_slot };
    if ( !slot.enter( spread_slot::came_by::ticket_put_back ).joined )
        return; // full, or over before this worker got to it
    auto & spread{ *slot.p_spread };
    spread.helpers.fetch_add( 1, std::memory_order_relaxed );
    spread.run_pieces( slot, static_cast<hardware_concurrency_t>( this_threads_worker + 1 ) );
    slot.leave();
}

// A worker's spreads take the worker's slots, one per level of nesting
// (frames nest, so the one at the thread's depth is free); every other caller
// takes one of the shared slots, looking at a few only, starting at one picked
// by its thread and its depth: each look is a cache line that other callers
// may be changing. A spread that finds no slot runs on its caller alone.
static constexpr std::uint32_t spread_slots_per_worker       {  4 };
static constexpr std::uint32_t spread_slots_for_other_threads{ 64 };
static constexpr std::uint32_t spread_slots_looked_at        {  8 };

auto shop::worker_loop( [[ maybe_unused ]] hardware_concurrency_t const new_worker_index ) noexcept
{
    /// \note PSI_SWEATER_EXACT_WORKER_SELECTION requires the worker
    /// index to be captured by the worker lambda - this makes it larger
    /// than a void pointer and thus requries the 'synchronized_invocation'
    /// path in the create thread call. This in turn causes deadlocks when
    /// shops are created as global variables under
    /// - Windows in DLLs (as the DLL entry procedure then blocks when it
    ///   must not do so). As a workaround the worker index and the shop
    ///   instance pointer are packed together (expecting to never be
    ///   further apart than 2GB, avoiding the 64bit address canonical
    ///   form pointer tagging complexities)
    /// - Emscripten because threads are not created until control is
    ///   yielded back to JS code (and sweat_shop constructor dead locks
    ///   waiting for the workers to start - as control is never returned
    ///   JS).
    /// https://lwn.net/Articles/718888
    /// https://source.android.com/devices/tech/debug/tagged-pointers
    ///                                   (13.08.2020.) (Domagoj Saric)
#if PSI_SWEATER_EXACT_WORKER_SELECTION && ( defined( _WIN64 ) || defined( __LP64__ ) )
    static_assert( sizeof( void * ) == 8 );
    static std::byte /*const - MSVC '& on constant'!?*/ dummy_reference_object{};
    auto const shop_offset{ reinterpret_cast<std::byte const *>( this ) - &dummy_reference_object };
#   ifdef BOOST_GCC // narrowing into the bit field, the assertion below checks that nothing is lost
#       pragma GCC diagnostic push
#       pragma GCC diagnostic ignored "-Wconversion"
#   endif
    struct shop_and_worker_t
    {
        std:: int64_t shop_offset  : 48;
        std::uint64_t worker_index : 16;
    } const shop_and_worker{ .shop_offset = shop_offset, .worker_index = new_worker_index };
#   ifdef BOOST_GCC
#       pragma GCC diagnostic pop
#   endif
    static_assert( sizeof( void * ) == sizeof( shop_and_worker ) );
    BOOST_ASSERT( shop_and_worker.shop_offset  == shop_offset  );
    BOOST_ASSERT( shop_and_worker.worker_index == new_worker_index );
#elif PSI_SWEATER_EXACT_WORKER_SELECTION
    static_assert( sizeof( void * ) == 4 );
#   ifdef _WIN32
    using global_offset_t = std::uint32_t;
    static std::byte const & dummy_reference_object{ reinterpret_cast<std::byte const &>( __ImageBase ) };
#   else
    using global_offset_t = std::int32_t;
    static std::byte const dummy_reference_object{};
#   endif
    auto const shop_offset{ static_cast<global_offset_t>( reinterpret_cast<std::byte const *>( this ) - &dummy_reference_object ) };
    struct shop_and_worker_t
    {
        global_offset_t shop_offset  : 27;
        std::uint32_t   worker_index :  5;
    } const shop_and_worker{ .shop_offset = shop_offset, .worker_index = new_worker_index };
    static_assert( sizeof( void * ) == sizeof( shop_and_worker ) );
    BOOST_ASSERT( shop_and_worker.shop_offset  == shop_offset  );
    BOOST_ASSERT( shop_and_worker.worker_index == new_worker_index );
#else
    auto const p_shop{ this };
#endif // EWS
    auto worker_loop_impl
    {
        [=]() noexcept
        {
#       if PSI_SWEATER_EXACT_WORKER_SELECTION
            // Integer arithmetic: the offset leaves the dummy object, which pointer arithmetic may not do
            // (and GCC rightly flags as out of bounds).
            auto & parent{ *reinterpret_cast<shop *>( reinterpret_cast<std::uintptr_t>( &dummy_reference_object ) + static_cast<std::uintptr_t>( static_cast<std::ptrdiff_t>( shop_and_worker.shop_offset ) ) ) };
            auto const worker_index{ static_cast<hardware_concurrency_t>( shop_and_worker.worker_index ) };
#       else
            auto & parent{ *p_shop };
            auto const worker_index{ static_cast<hardware_concurrency_t>( -1 ) };
#       endif // PSI_SWEATER_EXACT_WORKER_SELECTION

#       if PSI_SWEATER_EXACT_WORKER_SELECTION
#           ifdef __linux__
            parent.pool_[ worker_index ].thread_id_.store( ::gettid(), std::memory_order_release );
            parent.pool_[ worker_index ].thread_id_.notify_all();
#           endif // linux
            auto       & __restrict producer_token{ parent.pool_[ worker_index ].token_ };
            auto       & __restrict work_event    { parent.pool_[ worker_index ].event_ };
#       else // PSI_SWEATER_EXACT_WORKER_SELECTION
            auto       & __restrict work_event    { parent.work_semaphore_ };
#       endif // PSI_SWEATER_EXACT_WORKER_SELECTION
            auto       & __restrict queue         { parent.queue_  };
            auto const & __restrict exit          { parent.brexit_ };

            auto consumer_token{ queue.consumer_token() };

            work_t work;
#       if PSI_SWEATER_EXACT_WORKER_SELECTION && PSI_SWEATER_SPIN_BEFORE_SUSPENSION
            std::uint64_t seen_spread{ 0 }; // the last value of open_spread_ that this worker looked at
#       endif

            auto const run
            {
                [ & ]() noexcept
                {
#               if PSI_SWEATER_EXACT_WORKER_SELECTION
                    // Work queued on this worker since it last looked waits
                    // behind the item about to run, possibly for long.
                    parent.begin_executing( worker_index );
#               endif // EWS
                    events::worker_work_begin( worker_index );
                    work();
                    parent.work_completed();
                    events::worker_work_end  ( worker_index );
#               if PSI_SWEATER_EXACT_WORKER_SELECTION
                    // Relaxed, no fence: an enqueuer that still reads true
                    // only wakes an idle worker for nothing; one that reads
                    // false has signalled this worker, which no longer runs
                    // an item and takes the token (or the item) before it
                    // waits.
                    parent.pool_[ worker_index ].executing_.store( false, std::memory_order_relaxed );
#               endif // EWS
                }
            };

            // One-shot per-worker init hook (weak no-op unless a consumer
            // overrides it — e.g. rama installs mimalloc's mi_thread_init).
            events::worker_thread_init( worker_index );

            this_thread_is_worker( parent, worker_index );

            for ( ; ; )
            {
#           if PSI_SWEATER_EXACT_WORKER_SELECTION
                while ( PSI_LIKELY( queue.dequeue_from_producer( work, *producer_token ) ) ) [[ likely ]]
                {
                    run();
                }
#           endif // EWS
                // Work stealing for EWS
                while ( queue.dequeue( work, consumer_token ) ) [[ likely ]]
                {
                    run();
                }

#           if PSI_SWEATER_EXACT_WORKER_SELECTION
                // A signal that is already waiting is a look at the queue that
                // somebody asked for: take it and look, without anything
                // else (the common case of a stream of items, each of which
                // signals).
                if ( work_event.try_wait() )
                    continue;
#           endif // EWS
                if ( PSI_UNLIKELY( exit.load( std::memory_order_relaxed ) ) )
                    return;
                // Neither sleep past an item that is still queued: the
                // dequeues above can miss one that concurrent dequeues are in
                // the middle of taking (they only look empty), and every
                // producer has signalled someone else. Hence the worker half
                // of the idle pairing (see fence_after_rmw(); its partner is
                // wake_idle()): set the idle bit, fence, look at the queue
                // once more.
#           if PSI_SWEATER_EXACT_WORKER_SELECTION
                parent.set_idle( worker_index );
#           endif // EWS
                if ( !queue.empty() ) [[ unlikely ]]
                {
#               if PSI_SWEATER_EXACT_WORKER_SELECTION
                    parent.withdraw_idle( worker_index );
#               endif // EWS
                    std::this_thread::yield();
                    continue;
                }
                events::worker_sleep_begin( worker_index );
#           if PSI_SWEATER_EXACT_WORKER_SELECTION && PSI_SWEATER_SPIN_BEFORE_SUSPENSION
                // A spinning worker joins a spread that asks for idle workers
                // as soon as it sees it, instead of waiting for an invite to
                // be passed down to it.
                // The worker leaves the idle set first. If an inviter claimed it
                // in the meantime, an invite is on its way to its queue, and it
                // runs that instead: an invited helper passes the wake on, and
                // a worker that joined here would leave that invite, and the
                // sleepers below it in the tree, waiting for its pieces. The
                // join is not counted as an item of the shop, as the spreads
                // that workers run on their own are not: every spinning worker
                // joins at about the same moment. It calls begin_executing(), as
                // for an item, because items can be queued on it while it runs
                // the pieces.
                if ( auto const p_open{ parent.spin_for_work( work_event, seen_spread ) } )
                {
                    events::worker_sleep_end( worker_index );
                    if ( !parent.leave_idle( worker_index ) )
                    {
                        // Claimed: the inviter signals right after it queued
                        // the invite. Waiting for that signal here, outside
                        // the idle set, keeps the invites at one per worker.
                        work_event.wait( worker_spin_count );
                        continue;
                    }
                    parent.begin_executing( worker_index );
                    spread_slot::spinner_entry{ p_open }();
                    parent.pool_[ worker_index ].executing_.store( false, std::memory_order_relaxed );
                    continue;
                }
#           elif PSI_SWEATER_SPIN_BEFORE_SUSPENSION
                work_event.wait( worker_spin_count );
#           else
                work_event.wait();
#           endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION
                events::worker_sleep_end  ( worker_index );
#           if PSI_SWEATER_EXACT_WORKER_SELECTION
                // Woken (by a claim, which cleared the bit, or by a signal sent
                // to this worker in particular, which did not).
                parent.withdraw_idle( worker_index );
                // Freshly woken with more than one item in the shop: continue
                // the wake tree (see propagate_spread_wake) before starting to
                // consume. With a single item in the shop there is nobody else
                // to wake for: a worker woken for one fired item that wakes
                // more only adds wakes, each of which wakes more in turn. A
                // spread does not depend on this tree, because its invites
                // carry a tree of their own. The count can be ahead of what
                // the queue shows, which costs a wake, not an item. The
                // queue's depth is not read here, because that reads the head
                // and tail of every sub-queue and each woken worker would pay
                // it before it wakes the next ones (see docs/fire-path.md).
                // Only a worker that still holds a token, or that wake_idle()
                // woke for a queued item, reads it, later, when it has taken an
                // item (see wake_for_queued_items()).
                if ( parent.number_of_items() > 1 )
                    parent.propagate_spread_wake( worker_index );
#           endif // EWS
            }
        }
    }; // worker_loop_impl
#if defined( _WIN32 ) || defined( __EMSCRIPTEN__ )
    static_assert
    (
        thrd_lite::detail::fits_into_a_pointer< decltype( worker_loop_impl ) >,
        "This worker_loop_impl will cause a dead lock in the constructor of global shops inside DLLs under Windows or under Emscripten"
    );
#endif // Windows || Emscripten
    return worker_loop_impl;
}

auto shop::number_of_worker_threads() const noexcept
{
    auto const worker_threads{ static_cast<hardware_concurrency_t>( pool_.size() ) };
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    BOOST_ASSUME( worker_threads <= PSI_SWEATER_MAX_HARDWARE_CONCURRENCY );
#endif
    return worker_threads;
}

shop::shop()
    :
    consumer_token_{ queue_.consumer_token() }
{
#ifdef __GNUC__ // compilers with init_priority attribute (see hardware_concurency.hpp)
    hardware_concurrency_t local_hardware_concurrency( thrd_lite::hardware_concurrency_max );
#else
    /// \note Avoid the static-initialization-order-fiasco (for compilers
    /// not supporting the init_priority attribute) by not using the
    /// global hardware_concurrency_max variable (i.e. allow users to
    /// safely create plain global-variable sweat_shop singletons).
    ///                                   (01.05.2017.) (Domagoj Saric)
    hardware_concurrency_t local_hardware_concurrency( thrd_lite::get_hardware_concurrency_max() );
#endif // __GNUC__
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    /// \note Fail-safe for possible future devices that may overflow
    /// PSI_SWEATER_MAX_HARDWARE_CONCURRENCY or for cases like running an
    /// ARMv7 slice on modern ARMv8 hardware.
    ///                                   (14.12.2021.) (Domagoj Saric)
    local_hardware_concurrency = std::min<hardware_concurrency_t>( local_hardware_concurrency, PSI_SWEATER_MAX_HARDWARE_CONCURRENCY );
#endif
    BOOST_ASSUME( local_hardware_concurrency > 0 );
    create_pool( local_hardware_concurrency - PSI_SWEATER_USE_CALLER_THREAD );
}

shop::~shop() noexcept { stop_and_destroy_pool(); }

hardware_concurrency_t shop::number_of_workers() const noexcept
{
    auto const actual_number_of_workers{ number_of_worker_threads() + PSI_SWEATER_USE_CALLER_THREAD };
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    BOOST_ASSUME( actual_number_of_workers <= PSI_SWEATER_MAX_HARDWARE_CONCURRENCY );
#endif
    return static_cast<hardware_concurrency_t>( actual_number_of_workers );
}

// https://web.archive.org/web/20161026022836/http://www.route32.net/2016/09/ticks-scheduling-and-confighz-overview.html
// https://unix.stackexchange.com/questions/466722/how-to-change-the-length-of-time-slices-used-by-the-linux-cpu-scheduler

PSI_SWEATER_OPTIMIZE_FOR_SIZE
bool shop::set_priority( thrd_lite::priority const new_priority ) noexcept
{
#ifdef __EMSCRIPTEN__
    return new_priority == thrd_lite::priority::normal;
#else // !Emscripten
    [[ maybe_unused ]] auto const nice_value( static_cast<int>( new_priority ) );
#if defined( __linux__ ) && PSI_SWEATER_EXACT_WORKER_SELECTION // also on Android
    // The default scheduling policy has a single static priority, what counts is
    // the nice value. Linux keeps one per thread, and setpriority() accepts the
    // id of a thread.
    bool success( true );
    for ( auto const & worker : pool_ )
    {
        auto const result( ::setpriority( PRIO_PROCESS, static_cast<id_t>( worker.thread_id() ), nice_value ) );
        BOOST_ASSERT( ( result == 0 ) || ( errno == EACCES ) );
        success &= ( result == 0 );
    }
    return success;
#else
    bool success( true );
    for ( auto & thread : pool_ )
    {
        success &= thread.set_priority( new_priority );
    }

#if defined( __linux__ ) // also on Android
    if ( !success )
    {
        // The workers have no index by which they could store their thread ids,
        // so each piece of a spread sets the nice value of the thread that runs
        // it. A worker that gets no piece keeps the one it has.
#   if PSI_SWEATER_USE_CALLER_THREAD
        auto const caller_id{ ::gettid() };
#   endif // PSI_SWEATER_USE_CALLER_THREAD
        std::atomic<bool> all_set{ true };
        spread_the_sweat
        (
            thrd_lite::hardware_concurrency_max,
            [ =, &all_set ]( iterations_t, iterations_t /*worker index?*/ ) noexcept
            {
#           if PSI_SWEATER_USE_CALLER_THREAD
                /// \note Do not change the caller thread's priority.
                ///                       (05.05.2017.) (Domagoj Saric)
                if ( ::gettid() != caller_id )
#           endif // PSI_SWEATER_USE_CALLER_THREAD
                {
                    auto const result( ::setpriority( PRIO_PROCESS, 0, nice_value ) );
                    BOOST_ASSERT( ( result == 0 ) || ( errno == EACCES ) );
                    if ( result != 0 )
                        all_set.store( false, std::memory_order_relaxed );
                }
            }
        );
        success = all_set.load( std::memory_order_relaxed );
    }
#endif // Linux
    return success;
#endif // Linux with exact worker selection
#endif // !Emscripten
}

PSI_COLD
bool shop::bind_worker
(
    hardware_concurrency_t const worker_index,
    cpu_affinity_mask      const mask
) noexcept
{
    if ( worker_index >= number_of_worker_threads() ) // e.g. an empty pool (a parallelism of one)
        return false;
    auto & thread{ pool_[ worker_index ] };
    auto succeeded{ thread.bind_to_cpu( mask ) };
    if ( !succeeded )
    {
#   if defined( __linux__ )
#       if PSI_SWEATER_EXACT_WORKER_SELECTION
        succeeded |= thrd_lite::thread::bind_to_cpu( thread.thread_id(), mask );
#       else
        int result{ 2 };
        spread_the_sweat
        (
            number_of_worker_threads(),
            [ &, target_handle = thread.get_id() ]( iterations_t, iterations_t ) noexcept
            {
                auto const current{ pthread_self() };
                if ( current == target_handle )
                {
                    BOOST_ASSERT( result == 2 );
                    result = thread.bind_to_cpu( ::gettid(), mask );
                    BOOST_ASSERT( result != 2 );
                }
            }
        );
        BOOST_ASSERT( result != 2 );
        succeeded |= ( result == 1 ); // the bool of thread::bind_to_cpu()
#       endif // EWS or spread version
#   endif // Linux
    }
    return succeeded;
}

bool shop::bind_worker_to_cpu( hardware_concurrency_t const worker_index, unsigned const cpu_id ) noexcept
{
#ifdef __EMSCRIPTEN__
    (void)worker_index; (void)cpu_id;
    return false;
#else
    cpu_affinity_mask mask;
    mask.add_cpu( cpu_id );
    return bind_worker( worker_index, mask );
#endif
}

PSI_COLD
void shop::set_max_allowed_threads( hardware_concurrency_t const max_threads )
{
    // The tickets of spreads that have already completed may still be queued
    // (see spread_with_helpers()), and so may an invite handed to a worker
    // that has not woken up yet: the workers discard them as they stop.
#ifndef NDEBUG
    std::uint32_t tickets{ 0 };
    for ( std::uint32_t slot{ 0 }; slot < slot_count_; ++slot )
        tickets += ( slots_[ slot ].gate.load( std::memory_order_relaxed ) & spread_slot::ticket_bit ) != 0;
#endif // !NDEBUG
    BOOST_ASSERT_MSG( queue_.empty() || ( number_of_items() <= tickets + number_of_worker_threads() ), "Cannot change parallelism level while items are in queue." );
    stop_and_destroy_pool();
    create_pool( max_threads - PSI_SWEATER_USE_CALLER_THREAD );
}

std::uint32_t shop::number_of_items() const noexcept
{
    return work_items_.load( std::memory_order_acquire );
}

PSI_COLD
void shop::create_pool( hardware_concurrency_t const size )
{
    BOOST_ASSERT_MSG( size <= thrd_lite::get_hardware_concurrency_max(), "Requested parallelism level not offered in hardware." );
    auto const current_size( pool_.size() );
    if ( size == current_size )
        return;
    stop_and_destroy_pool();
    brexit_.store( false, std::memory_order_relaxed );
#if PSI_SWEATER_EXACT_WORKER_SELECTION && PSI_SWEATER_SPIN_BEFORE_SUSPENSION
    open_spread_.store( 0, std::memory_order_relaxed ); // names a slot of the pool that is gone
#endif
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    pool_.resize( size );
#else
    auto p_workers( std::make_unique<worker_thread[]>( size ) );
    pool_ = { p_workers.get(), size };
#endif // !PSI_SWEATER_MAX_HARDWARE_CONCURRENCY

#   if PSI_SWEATER_EXACT_WORKER_SELECTION
    idle_ = std::make_unique<idle_word[]>( ( size + idle_group - 1U ) / idle_group ); // zeroed: workers set their own bits
#   endif // EWS
    if ( size )
    {
        auto const slot_count{ std::uint32_t{ size } * spread_slots_per_worker + spread_slots_for_other_threads };
        slots_      = std::make_unique<spread_slot[]>( slot_count );
        slot_count_ = slot_count;
        for ( std::uint32_t slot{ 0 }; slot < slot_count_; ++slot )
            slots_[ slot ].p_parent = this;
    }
    for ( hardware_concurrency_t worker_index{ 0 }; worker_index < size; ++worker_index )
    {
#   if PSI_SWEATER_EXACT_WORKER_SELECTION
        pool_[ worker_index ].token_.emplace( queue_.producer_token() );
#   endif // PSI_SWEATER_EXACT_WORKER_SELECTION
        pool_[ worker_index ] = worker_loop( worker_index );
    }
#if !PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    p_workers.release();
#endif // !PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    std::atomic_thread_fence( std::memory_order_seq_cst );
}


PSI_COLD
void shop::stop_and_destroy_pool() noexcept
{
    brexit_.store( true, std::memory_order_relaxed );
    wake_all_workers();
    for ( auto & worker : pool_ )
        worker.join();
    // Whatever the workers left queued (they do not stop before the queue is
    // empty, this is the backstop) is run here: in particular, the entries
    // for spreads look at their slots, which are freed only after that.
    {
        work_t work;
        while ( queue_.dequeue( work, consumer_token_ ) )
        {
            work();
            work_completed();
        }
    }
    slots_.reset();
    slot_count_ = 0;
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    idle_.reset();
#endif
#if PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
    pool_.clear();
#else
    delete[] pool_.data();
    pool_ = {};
#endif // PSI_SWEATER_MAX_HARDWARE_CONCURRENCY
}

BOOST_NOINLINE
void shop::perform_caller_work
(
    iterations_t                   const iterations,
    spread_work_template_t const &       work_part_template
) noexcept
{
    events::caller_work_begin( iterations );
    work_t caller_chunk{ work_part_template };
    auto & chunk_setup{ caller_chunk.target_as<spread_work_base>() };
    chunk_setup.start_iteration = 0;
    chunk_setup.  end_iteration = iterations;
    // A worker that runs a spread on its own is already counted: it runs an
    // item of the shop. Counting the spread too adds nothing to what the
    // count is read for, and every worker would update the counter at every
    // nested spread: with recursive spreads that run on their callers (fork-
    // join recursion past the slots of the workers) the updates of that one
    // cache line took most of the time.
    if ( this_threads_shop == this )
    {
        caller_chunk();
    }
    else
    {
        work_added_untracked();
        caller_chunk        ();
        work_completed      ();
    }
    events::caller_work_end();
}

// Every spread hands its iterations out the same way: in pieces that are
// claimed, one at a time, by whoever gets to them (see stack_spread), which is
// also what balances the load between unequal cores, background load and slow
// thread wake-ups, and what lets spreads be started concurrently and
// recursively. Every piece is a claim on a counter that all the participants
// share, which is what limits how small they can get; the pieces shrink as the
// spread drains (see stack_spread), so that the participants finish together.

BOOST_NOINLINE
bool shop::spread_work
(
    spread_work_template_t const work_part_template,
    iterations_t           const iterations,
    iterations_t           const parallelizable_iterations_count
) noexcept
{
    if ( PSI_UNLIKELY( iterations == 0 ) ) [[ unlikely ]]
        return true;

    events::spread_begin( iterations );

    // The calling worker of a recursive spread cannot wait for parts queued
    // behind the very item it is running, and neither can anybody else count
    // on the workers being there, which is why the caller is a participant
    // like any other.
    auto const caller_is_worker{ this_threads_shop == this };
    if ( PSI_UNLIKELY( caller_is_worker ) ) [[ unlikely ]]
        events::spread_recursive_call( this_threads_worker, event_items( number_of_items() ) );
    else if ( auto const items_in_shop{ number_of_items() } ) [[ unlikely ]]
        events::spread_preexisting_work( event_items( items_in_shop ) );
    return spread_with_helpers( work_part_template, iterations, parallelizable_iterations_count, caller_is_worker );
}

shop::spread_slot * shop::take_slot( [[ maybe_unused ]] bool const caller_is_worker ) noexcept
{
    auto const depth{ std::uint32_t{ this_threads_spread_depth } };
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    if ( caller_is_worker )
        return ( depth < spread_slots_per_worker ) ? &slots_[ this_threads_worker * spread_slots_per_worker + depth ] : nullptr;
#endif // EWS
    auto const shared{ &slots_[ slot_count_ - spread_slots_for_other_threads ] };
    // No counter shared by the callers: the address of a thread-local, hashed,
    // so that the spreads of one thread keep finding the same slot.
    auto const first{ static_cast<std::uint32_t>( ( ( reinterpret_cast<std::uintptr_t>( &this_threads_spread_depth ) >> 6 ) * 0x9E3779B1U ) >> 8 ) + depth };
    for ( std::uint32_t tried{ 0 }; tried < spread_slots_looked_at; ++tried )
    {
        auto & slot{ shared[ ( first + tried ) % spread_slots_for_other_threads ] };
        if ( slot.take() )
            return &slot;
    }
    return nullptr;
}

#if PSI_SWEATER_CPU_SHARING
hardware_concurrency_t shop::limit_and_count( hardware_concurrency_t const wanted, bool const awaited, cpu_sharing::open_spread & counted ) const noexcept
{
    auto const p_sharing{ p_cpu_sharing_.load( std::memory_order_acquire ) };
    if ( !p_sharing || !wanted ) [[ likely ]]
        return wanted;
    using enum cpu_sharing::spread_kind;
    auto const p_enclosing      { spread_slot::running_in };
    auto const caller_is_counted{ ( p_enclosing && ( p_enclosing->p_parent == this ) ) || ( this_thread_runs_alone_in == this ) };
    return counted.open( *p_sharing, wanted, !caller_is_counted ? outermost : awaited ? nested_awaited : nested );
}
#endif // PSI_SWEATER_CPU_SHARING

#if PSI_SWEATER_MACHINE_LOAD_LIMIT
bool shop::limit_by_machine_load( hardware_concurrency_t const minimum_threads, char const * const file ) noexcept
{
    return machine_load_.start( minimum_threads, static_cast<std::uint32_t>( ::sysconf( _SC_NPROCESSORS_ONLN ) ), file );
}

hardware_concurrency_t shop::leave_cpus( hardware_concurrency_t const wanted ) noexcept
{
    if ( !machine_load_.limits( wanted ) ) [[ likely ]]
        return wanted;
    // A worker that spins runs, but it can join at once: it is one of the
    // threads that the kernel counts, and it does not make a CPU less free.
    auto const outside_caller{ static_cast<std::uint32_t>( this_threads_shop != this ) };
    auto const busy          { number_of_worker_threads() - idle_workers() + outside_caller };
    auto const now           { std::chrono::steady_clock::now().time_since_epoch() };
    if ( machine_load_.look_is_due( static_cast<std::uint64_t>( std::chrono::duration_cast<std::chrono::nanoseconds>( now ).count() ) ) )
        machine_load_.look( busy + spinning_workers() );
    return machine_load_.allowed_workers( wanted, busy );
}
#endif // PSI_SWEATER_MACHINE_LOAD_LIMIT

// What spread_with_helpers() and spread_async_start() begin with. Inlined into
// both, so that the caller of a spread makes no extra call.
BOOST_FORCEINLINE
shop::spread_setup shop::set_up_spread
(
    spread_work_template_t const &       work_part_template,
    iterations_t                   const iterations,
    [[ maybe_unused ]] iterations_t      parallelizable_iterations_count,
    bool                           const caller_is_worker,
    bool                           const awaited,
    [[ maybe_unused ]] spread_count &    counted
) noexcept
{
#if !PSI_SWEATER_USE_PARALLELIZATION_COST
    parallelizable_iterations_count = 1;
#endif // PSI_SWEATER_USE_PARALLELIZATION_COST

    auto const worker_threads{ static_cast<hardware_concurrency_t>( number_of_worker_threads() ) };
    auto const other_workers { static_cast<hardware_concurrency_t>( worker_threads - caller_is_worker ) };
    auto const parts         { static_cast<hardware_concurrency_t>( std::min<iterations_t>( std::max<iterations_t>( 1, iterations / parallelizable_iterations_count ), other_workers + 1U ) ) };
    // No limit on what a spread may leave queued is needed: one ticket per
    // slot, one invite per idle worker. The number of workers wanted is not
    // lowered before the last piece is claimed: doing that as pieces are
    // claimed makes small spreads slower (see docs/spread.md).
    auto       wanted        { static_cast<hardware_concurrency_t>( parts - 1 ) };
#if PSI_SWEATER_MACHINE_LOAD_LIMIT
    wanted = leave_cpus( wanted );
#endif // PSI_SWEATER_MACHINE_LOAD_LIMIT
#if PSI_SWEATER_CPU_SHARING
    wanted = limit_and_count( wanted, awaited, counted );
#endif // PSI_SWEATER_CPU_SHARING

    static_assert( !work_t::requires_allocation<spread_slot::entry>, "an entry is queued without an allocation" );
    auto const p_slot{ wanted ? take_slot( caller_is_worker && !awaited ) : nullptr };
    if ( !p_slot )
    {
        if ( wanted )
            events::spread_without_slot( iterations );
#if PSI_SWEATER_CPU_SHARING
        if ( wanted )
            counted.close(); // none of the workers that it was counted with will join
        auto const enclosing{ this_thread_runs_alone_in };
        if ( counted.is_counted() )
            this_thread_runs_alone_in = this;
#endif // PSI_SWEATER_CPU_SHARING
        perform_caller_work( iterations, work_part_template );
#if PSI_SWEATER_CPU_SHARING
        this_thread_runs_alone_in = enclosing;
#endif // PSI_SWEATER_CPU_SHARING
    }
    return { p_slot, wanted };
}

BOOST_NOINLINE
bool shop::spread_with_helpers
(
    spread_work_template_t const &       work_part_template,
    iterations_t                   const iterations,
    iterations_t                   const parallelizable_iterations_count,
    bool                           const caller_is_worker
) noexcept
{
    spread_count counted; // until the return
    auto const [ p_slot, wanted ]{ set_up_spread( work_part_template, iterations, parallelizable_iterations_count, caller_is_worker, false, counted ) };
    if ( !p_slot )
        return true;
    auto &     slot     { *p_slot };
    auto const is_shared{ p_slot >= &slots_[ slot_count_ - spread_slots_for_other_threads ] };
    ++this_threads_spread_depth;

    stack_spread const spread{ work_part_template, iterations, static_cast<hardware_concurrency_t>( wanted + 1 ) };
    auto const p_enclosing{ spread_slot::running_in };
    slot.enclosing.store( p_enclosing, std::memory_order_relaxed ); // published by publish()
    auto const published{ slot.publish( spread, wanted ) };
#if PSI_SWEATER_EXACT_WORKER_SELECTION && PSI_SWEATER_SPIN_BEFORE_SUSPENSION
    // The spinning workers learn of a spread that is not nested before
    // anything else is done for it (a nested one is announced only when it
    // invites, see invite_helpers()).
    if ( published.invite && !( p_enclosing && ( p_enclosing->p_parent == this ) ) )
        announce_spread( slot );
#endif
    // A worker that opens a spread inside a piece of another spread of this
    // pool tells that spread's caller where to find it (see leapfrog()).
    auto const nested_bit{ ( caller_is_worker && p_enclosing && ( p_enclosing->p_parent == this ) ) ? ( std::uint64_t{ 1 } << ( this_threads_worker % 64 ) ) : 0 };
    if ( nested_bit )
        p_enclosing->p_spread->nested.fetch_or( nested_bit, std::memory_order_relaxed );
    if ( published.queue_ticket )
        queue_ticket( slot );
    // None if the spread relies on a worker that is on its way (see
    // spread_slot).
    auto const invitation { published.invite ? invite_helpers( slot, p_enclosing, published.queue_ticket ) : invite_result::sent };

    events::caller_work_begin( iterations );
    work_added_untracked();
    spread.run_pieces( slot, 0, ( invitation == invite_result::quiet ) ? p_enclosing : nullptr, ( invitation != invite_result::sent ) );
    work_completed      ();
    events::caller_work_end();

    events::caller_join_begin( !caller_is_worker );
    slot.wait_for_helpers( caller_is_worker );
    events::caller_join_end();
    if ( nested_bit )
        p_enclosing->p_spread->nested.fetch_and( ~nested_bit, std::memory_order_relaxed );
    auto const helpers{ spread.helpers.load( std::memory_order_relaxed ) };
    slot.ran_alone = !helpers;
    if ( is_shared )
        slot.give_back();
    --this_threads_spread_depth;

    events::spread_end( helpers, true );
    return true;
}

// An awaited spread is a spread like the others, with two differences: it
// always takes a shared slot, because the coroutine may move to another thread
// and a worker's own slots are for the spreads it waits for itself, and its
// caller does not wait for the helpers that are still running pieces when it
// has none left. It hands the coroutine to them (spread_slot::hand_over()),
// and the last one to leave resumes it (spread_slot::leave()). A coroutine
// that waits this way holds no thread, so spreads awaited inside the pieces of
// other spreads never block a worker.
shop::stack_spread & shop::spread_in( async_spread & state ) noexcept
{
    static_assert( sizeof ( stack_spread ) <= async_spread::spread_size  );
    static_assert( alignof( stack_spread ) <= async_spread::spread_align );
    auto const address{ reinterpret_cast<std::uintptr_t>( state.spread ) };
    auto const aligned{ ( address + async_spread::spread_align - 1 ) & ~std::uintptr_t{ async_spread::spread_align - 1 } };
    return *std::launder( reinterpret_cast<stack_spread *>( aligned ) );
}

bool shop::spread_async_start( async_spread & state, spread_work_template_t const & piece, std::coroutine_handle<> const awaiting ) noexcept
{
    auto const & work_part_template{ *new ( state.piece ) spread_work_template_t{ piece } };
    auto const   iterations        { state.iterations };
    events::spread_begin( iterations );

    auto const [ p_slot, wanted ]{ set_up_spread( work_part_template, iterations, state.parallelizable_iterations_count, this_threads_shop == this, true, state.counted ) };
    state.p_slot = p_slot;
    if ( !p_slot )
        return false;
    auto & slot{ *p_slot };
    auto const & spread{ *new ( &spread_in( state ) ) stack_spread{ work_part_template, iterations, static_cast<hardware_concurrency_t>( wanted + 1 ) } };
    // Not nested in the sense of leapfrog(): the piece that awaits this may
    // return before it ends.
    slot.enclosing.store( nullptr, std::memory_order_relaxed );
    auto const published{ slot.publish( spread, wanted ) };
    if ( published.queue_ticket )
        queue_ticket( slot );
    auto const p_enclosing{ spread_slot::running_in };
    auto const invitation { published.invite ? invite_helpers( slot, p_enclosing, published.queue_ticket ) : invite_result::sent };

    events::caller_work_begin( iterations );
    work_added_untracked();
    spread.run_pieces( slot, 0, ( invitation == invite_result::quiet ) ? p_enclosing : nullptr, ( invitation != invite_result::sent ) );
    work_completed      ();
    events::caller_work_end();

    return slot.hand_over( awaiting );
}

void shop::spread_async_finish( async_spread & state ) noexcept
{
    if ( !state.iterations )
        return;
#if PSI_SWEATER_CPU_SHARING
    state.counted.close();
#endif // PSI_SWEATER_CPU_SHARING
    if ( !state.p_slot )
    {
        events::spread_end( 0, true );
        return;
    }
    auto & slot{ *state.p_slot };
    slot.taken_back();
    auto const helpers{ spread_in( state ).helpers.load( std::memory_order_relaxed ) };
    slot.ran_alone = !helpers;
    slot.give_back();
    events::spread_end( helpers, true );
}

#if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
// How the caller of a spread spins for its helpers to leave before it sleeps.
// A worker spins briefly. A thread that is not a worker spins long: a short
// spread is done by the time it would have fallen asleep, and a caller that
// sleeps under load waits for a core when it is woken. Not while the shop
// holds more items than it has threads on x86, though: then it spins on only
// while its helpers keep leaving, and sleeps once none has left for 300 rounds
// (about as long as waking a sleeping thread takes). The threads of this pool,
// the helpers of this spread among them, then wait for cores, and a caller
// that spins for a helper that has lost its core takes one from them. A pause
// takes tens of cycles on x86 and a yield about one on ARM, so
// caller_spin_count spins for 13 to 40 ms on the x86 machines of
// docs/spread.md and for about 0.2 ms on an Apple M4 Pro: with 80 outside
// callers on 32 x86 hardware threads the pool completed 10% fewer spreads per
// ms and used 10% more CPU time per spread when the callers spun that long. A
// caller that sleeps after 300 rounds whatever its helpers do made nested
// spreads under background load up to 50% slower (the helpers of a spread with
// spreads nested in it are busy for longer than that, but leave one after the
// other). On Apple silicon fewer than caller_spin_count rounds made the
// spreads of 4 and 12 outside callers slower. The pool before spreads were
// claimed piece by piece followed a similar rule: a spread from a shop with as
// many items as threads waited on a barrier without spinning.
#if PSI_SWEATER_X86_CORES
static constexpr std::uint32_t crowded_caller_patience{ 300 };
#else
static constexpr std::uint32_t crowded_caller_patience{ 0 };
#endif // PSI_SWEATER_X86_CORES
shop::join_spin_t shop::join_spin( [[ maybe_unused ]] bool const caller_is_worker ) const noexcept
{
#if PSI_SWEATER_USE_CALLER_THREAD
    if ( !caller_is_worker )
        return { .rounds = caller_spin_count, .patience = ( number_of_items() > number_of_workers() ) ? crowded_caller_patience : 0 };
#endif // PSI_SWEATER_USE_CALLER_THREAD
    return { .rounds = worker_spin_count, .patience = 0 };
}
#endif // PSI_SWEATER_SPIN_BEFORE_SUSPENSION

void shop::wake_all_workers() noexcept
{
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    for ( auto & worker : pool_ )
        worker.notify();
#else
    work_semaphore_.signal( number_of_worker_threads() );
#endif // EWS
}

// The fire path accounts for every item: inlined into the callers, see
// PSI_SWEATER_LTO_INLINE.
PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_GCC_OR_CLANG_DISABLE( -Wattributes ) // GCC: always_inline without inline, see PSI_SWEATER_LTO_INLINE
PSI_SWEATER_LTO_INLINE
void shop::work_added_untracked() noexcept { work_items_.fetch_add( 1, std::memory_order_acquire ); }
PSI_SWEATER_LTO_INLINE
void shop::work_added          () noexcept { work_added_untracked(); detail::in_flight_inc(); }
PSI_SWEATER_LTO_INLINE
void shop::work_completed      () noexcept { work_items_.fetch_sub( 1, std::memory_order_release ); }
PSI_WARNING_DISABLE_POP()

bool shop::enqueue_fire( work_t && work ) noexcept
{
    work_added();
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    auto const queued{ enqueue_on( next_dispatch_target(), std::move( work ) ) };
#else
    auto const queued{ queue_.enqueue( std::move( work ) ) };
    work_semaphore_.signal( 1 );
#endif // EWS
    if ( !queued ) [[ unlikely ]]
    {
        work_completed();
        detail::in_flight_dec();
    }
    return queued;
}

#if PSI_SWEATER_EXACT_WORKER_SELECTION
shop::worker_thread & shop::next_dispatch_target() noexcept
{
    auto const workers{ number_of_worker_threads() };
    BOOST_ASSUME( workers > 0 );
    // Depth-bounded sticky dispatch: stay on the current target while its
    // backlog is small, spill to another worker only once it piles up. The
    // backlog proxy is the target's event semaphore's unconsumed-token count:
    // one signal per enqueued item. The worker takes one when it wakes or finds
    // its queue empty, and all of them when it starts an item (see
    // wake_for_queued_items()), so the count grows while the worker is waking
    // up, and can be zero while many items are queued behind a running one.
    // Signaling a non-parked worker is syscall-free (the semaphore's exact
    // sleeper accounting), so a serial-ish stream of fires keeps hitting the
    // same warm, awake worker at fetch_add cost per item -- profiling showed
    // the previous unconditional round-robin (advance whenever ANY work was
    // in flight) scattered every burst across the whole pool, each item
    // waking a worker that had just drained its single item and parked
    // (~3/4 of the fire path's cost was the per-item wake syscall). Real,
    // non-trivial work fills the target's backlog past the threshold and
    // spills, progressively engaging the pool -- so parallelism is preserved
    // where it matters (items long enough to overlap) and traded for syscall
    // elision only where it does not (items shorter than the dispatch cost).
    // The stealing dequeue path remains the backstop for any imbalance.
    // The token count is of signals not yet taken, and a worker has already
    // taken the one for the item it runs, so that item does not show: by the
    // count a worker busy with one item looks like an idle one. executing_
    // tells the two apart: an item queued behind a running one would wait for
    // it to finish, however long that takes, while the rest of the pool sleeps
    // (sleeping workers steal only once signalled). Neither value says how
    // long an item runs.
    constexpr std::int32_t sticky_dispatch_depth{ 2 };
    auto const rotor { dispatch_rotor_.load( std::memory_order_relaxed ) };
    auto &     target{ pool_[ static_cast<hardware_concurrency_t>( rotor % workers ) ] };
    if ( !target.executing_.load( std::memory_order_relaxed ) && ( target.event_.pending() <= sticky_dispatch_depth ) ) [[ likely ]]
        return target;
    // Spill to a worker that waits for work, if there is one...
    for ( hardware_concurrency_t word{ 0 }; word * idle_group < workers; ++word )
    {
        auto const idle{ idle_[ word ].bits.load( std::memory_order_relaxed ) };
        if ( idle )
        {
            auto const found{ static_cast<hardware_concurrency_t>( word * idle_group + std::countr_zero( idle ) ) };
            dispatch_rotor_.store( found, std::memory_order_relaxed );
            return pool_[ found ];
        }
    }
    // ...or spread the backlog round-robin when nobody waits.
    auto const next{ dispatch_rotor_.fetch_add( 1, std::memory_order_relaxed ) + 1 };
    return pool_[ static_cast<hardware_concurrency_t>( next % workers ) ];
}

// The target may be running an item (it started since it was picked, or every
// worker was busy), leaving the work queued behind it. The enqueuer half of the
// busy pairing (see fence_after_rmw(); its partner is begin_executing()):
// signal the target's event_, fence, read its executing_; if set, an idle
// worker is woken to steal.
bool shop::enqueue_on( worker_thread & target, work_t && work ) noexcept
{
    auto const enqueued{ target.enqueue( std::move( work ), queue_ ) }; // publishes with the signal's fetch_add on event_
    fence_after_rmw();
    if ( target.executing_.load( std::memory_order_relaxed ) ) [[ unlikely ]]
        wake_idle( 1, static_cast<hardware_concurrency_t>( &target - &pool_[ 0 ] ) );
    return enqueued;
}

void shop::set_idle( hardware_concurrency_t const worker_index ) noexcept
{
    idle_[ worker_index / idle_group ].bits.fetch_or( std::uint64_t{ 1 } << ( worker_index % idle_group ), std::memory_order_seq_cst );
    fence_after_rmw();
}

bool shop::leave_idle( hardware_concurrency_t const worker_index ) noexcept
{
    auto const bit{ std::uint64_t{ 1 } << ( worker_index % idle_group ) };
    return ( idle_[ worker_index / idle_group ].bits.fetch_and( ~bit, std::memory_order_seq_cst ) & bit ) != 0;
}

void shop::withdraw_idle( hardware_concurrency_t const worker_index ) noexcept
{
    auto const bit { std::uint64_t{ 1 } << ( worker_index % idle_group ) };
    auto &     word{ idle_[ worker_index / idle_group ].bits };
    if ( word.load( std::memory_order_relaxed ) & bit ) // not claimed
        word.fetch_and( ~bit, std::memory_order_relaxed );
}

PSI_WARNING_DISABLE_PUSH()
PSI_WARNING_GCC_OR_CLANG_DISABLE( -Wattributes ) // GCC: always_inline without inline, see PSI_SWEATER_LTO_INLINE
PSI_SWEATER_LTO_INLINE
void shop::worker_thread::notify() noexcept { event_.signal(); }
PSI_WARNING_DISABLE_POP()

#ifdef __linux__
PSI_COLD
pid_t shop::worker_thread::thread_id() const noexcept
{
    thread_id_.wait( 0, std::memory_order_acquire );
    return thread_id_.load( std::memory_order_relaxed );
}
#endif // Linux

bool shop::worker_thread::enqueue( work_t && __restrict work, my_queue & __restrict queue ) noexcept
{
    bool success;
    {
        std::scoped_lock<thrd_lite::spin_lock> const token_lock{ token_mutex_ };
        success = queue.enqueue( std::move( work ), *token_ );
    }
    notify();
    return success;
}

bool shop::claim_idle( hardware_concurrency_t const worker_index ) noexcept
{
    auto const bit{ std::uint64_t{ 1 } << ( worker_index % idle_group ) };
    auto &     word{ idle_[ worker_index / idle_group ].bits };
    return ( word.load( std::memory_order_relaxed ) & bit ) && ( word.fetch_and( ~bit, std::memory_order_seq_cst ) & bit ); // the bit was set: it is ours to signal
}

// Called by a worker that is about to run an item, or pieces of a spread. The
// worker half of the busy pairing (see fence_after_rmw(); its partner is
// enqueue_on()): set executing_, fence, look for tokens in event_. Whoever
// queued an item on this worker either signalled it before this look, or sees
// executing_ and wakes an idle worker itself.
void shop::begin_executing( hardware_concurrency_t const worker_index ) noexcept
{
    auto & self{ pool_[ worker_index ] };
    self.executing_.exchange( true, std::memory_order_seq_cst );
    fence_after_rmw();
    if ( self.event_.try_wait() || self.wakes_more_.load( std::memory_order_relaxed ) ) [[ unlikely ]]
        wake_for_queued_items( worker_index );
}

// Called when the worker had a token in its event_, or when wake_idle() woke it
// for a queued item (wakes_more_). In both cases an item that nobody else was
// woken for may still be queued: a token stands for an item that was queued on
// this worker before it set executing_, and a worker that was woken for one
// item takes whichever it finds first, which can be another one, such as a call
// that a worker queued with submit_raw() and that nobody was woken for. This
// worker looks at the queue again only when it is done, which may take long, so
// it wakes idle workers now, one for each item in the queue, but at most
// wakes_per_worker. Each of them does the same when it has taken an item.
//
// So the wakes go on until the queue is empty or no worker is idle, and no fired
// item stays behind a busy worker while another worker is idle:
// - A worker keeps wakes_more_ until it has taken an item, and it does not sleep
//   while the queue has one. If it sleeps, others have taken all of the items.
// - A worker that finds nobody idle here need not wake anybody: all the others
//   run something or are on their way to the queue, and look there before they
//   sleep (the idle pairing).
// propagate_spread_wake() does not ensure this, because it does not reach every
// idle worker.
//
// The limit keeps a burst of short items cheap: it is over after a few wakes.
// Without it a burst of empty items would wake the whole pool, one system call
// after the other, while the item that this worker has taken waits for them
// (docs/fire-path.md has the numbers).
//
// A worker that found no item sleeps with wakes_more_ still set, so the next
// thing that it runs, however much later, brings it here once although nothing
// was left to it. That costs a look at the queue, and wakes for what is queued
// at that time.
void shop::wake_for_queued_items( hardware_concurrency_t const worker_index ) noexcept
{
    auto & self{ pool_[ worker_index ] };
    // The other tokens stand for items that are counted below. Left there, each
    // of them would bring the worker here again.
    for ( auto left{ self.event_.pending() }; ( left > 0 ) && self.event_.try_wait(); --left ) {}
    // The items that the wakers saw in the queue have to be visible to depth()
    // below. Two wakers can set the flag before it is cleared here (the second
    // one claimed this worker when it was idle again): both use an exchange, so
    // that this one synchronizes with each of them and not only with the last.
    if ( self.wakes_more_.load( std::memory_order_relaxed ) )
        self.wakes_more_.exchange( false, std::memory_order_acquire );
    if ( auto const queued{ queue_.depth() } )
        wake_idle( static_cast<hardware_concurrency_t>( std::min<std::size_t>( queued, wakes_per_worker ) ), worker_index );
}

// Wake propagation: a worker woken while the shop counts items claims and
// signals the two idle workers that are its children in a binary tree over
// the worker indices (the children of i are 2i+1 and 2i+2), so that a burst
// of work wakes log2( N ) levels of workers without its producer paying a
// wake-up per worker. A spread's invites carry a tree of their own (every
// worker that joins invites two more, see spread_slot::entry). This one serves
// fired items: a burst fired at a sleeping pool piles up on a worker that was
// signalled but has not woken yet (its idle bit is still set, so dispatch
// keeps choosing it), and this wakes others for it as soon as that worker is
// awake. It only makes them come sooner: a child that is not idle at that
// moment (it runs an item, or its thread has not started yet) passes nothing
// on, and the workers below it are not reached. That no fired item waits
// behind a busy worker while another one is idle is the task of
// wake_for_queued_items(). A false positive (items that are merely executing)
// costs a look at two idle bits.
// Prior art: oneTBB's "chain reaction", in which each woken thread wakes up to
// two more (private_server::propagate_chain_reaction()), and the binary fan-out
// of OpenXLA's Worker::Parallelize():
// https://github.com/uxlfoundation/oneTBB/blob/master/src/tbb/private_server.cpp
// https://github.com/openxla/xla/blob/main/xla/backends/cpu/runtime/work_queue.h
void shop::propagate_spread_wake( hardware_concurrency_t const worker_index ) noexcept
{
    auto const workers{ number_of_worker_threads() };
    auto const left   { static_cast<hardware_concurrency_t>( 2 * worker_index + 1 ) };
    auto const right  { static_cast<hardware_concurrency_t>( 2 * worker_index + 2 ) };
    if ( ( left  < workers ) && claim_idle( left  ) ) { pool_[ left  ].notify(); }
    if ( ( right < workers ) && claim_idle( right ) ) { pool_[ right ].notify(); }
}

#endif // PSI_SWEATER_EXACT_WORKER_SELECTION

hardware_concurrency_t shop::wake_idle( hardware_concurrency_t count, [[ maybe_unused ]] hardware_concurrency_t const skip, [[ maybe_unused ]] spread_slot * const p_slot ) noexcept
{
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    std::atomic_thread_fence( std::memory_order_seq_cst ); // producer half of the idle pairing (see fence_after_rmw()); its partner is set_idle()
    hardware_concurrency_t woken{ 0 };
    auto const words{ ( number_of_worker_threads() + idle_group - 1U ) / idle_group };
    for ( hardware_concurrency_t word_index{ 0 }; ( word_index < words ) && count; ++word_index )
    {
        auto & word{ idle_[ word_index ].bits };
        auto   idle{ word.load( std::memory_order_relaxed ) };
        if ( ( skip != no_worker ) && ( skip / idle_group == word_index ) )
            idle &= ~( std::uint64_t{ 1 } << ( skip % idle_group ) );
        while ( idle && count )
        {
            auto const bit_index{ static_cast<unsigned>( std::countr_zero( idle ) ) };
            idle &= idle - 1;
            auto const worker_index{ static_cast<hardware_concurrency_t>( word_index * idle_group + bit_index ) };
            if ( claim_idle( worker_index ) )
            {
                if ( p_slot )
                {
                    work_added_untracked();
                    p_slot->invite_sent();
                    if ( !enqueue_on( pool_[ worker_index ], spread_slot::entry{ p_slot, false } ) ) [[ unlikely ]] // signals it all the same
                    {
                        p_slot->invite_unsent();
                        work_completed();
                    }
                }
                else
                {
                    // A worker that was signalled for an item of its own is in
                    // the set until it is awake, so the one claimed here may
                    // have started that item before this signal. The busy
                    // pairing, as in enqueue_on(), tells: another worker is
                    // woken in its place.
                    auto & worker{ pool_[ worker_index ] };
                    worker.wakes_more_.exchange( true, std::memory_order_release ); // before the signal, and not a store: see wake_for_queued_items()
                    worker.notify();
                    fence_after_rmw();
                    if ( worker.executing_.load( std::memory_order_relaxed ) ) [[ unlikely ]]
                        continue;
                }
                ++woken;
                --count;
            }
        }
    }
    return woken;
#else
    work_semaphore_.signal( count );
    return count;
#endif // EWS
}

// One invite for the spread open in the slot (the helpers invite the rest,
// see spread_slot::entry), unless the spread that it is nested in can still
// seat every idle worker: the sleepers then belong to the outer spread, whose
// invites are on their way to them and whose pieces are the coarser ones, and
// a ticket of the inner spread is queued for any worker that runs out of work.
// The caller tests again after each of its pieces (see
// stack_spread::run_pieces()), so the inner spread turns to inviting within
// one of its pieces once the outer one is full or has nothing left. An outer
// spread that is narrower than the idle set leaves workers for the inner one
// at once. Returns whether it invited, left the idle workers to the spread
// around, or found none idle (docs/spread.md has the measurements).
// The leading fence of wake_idle() is the producer half of the idle pairing
// for the ticket queued just before: a top-level spread, and one whose outer
// spread is closed, always take it. Only the quiet case reads the idle set
// without it, which is bounded by the test after each piece.
// On x86, a spread that finds the whole pool asleep invites every seat at once
// instead (see pool_sleeps()).
// TODO: nested spreads of depth 3 with 100 us leaves take about 3% longer than
//       on master (6.80 against 6.60 ms on an 8 thread AMD machine), and the
//       stack before the invites is level, so the cost is here: each inner
//       spread invites workers that the spread around it would have reached
//       a moment later anyway. The nesting rule already skips the invite while
//       the outer spread can seat every idle worker; a tighter test (for
//       example, count the outer spread's unclaimed pieces against the idle
//       workers, not only its seats) would skip more of them, at the price of
//       reading one more atomic per inner spread.
shop::invite_result shop::invite_helpers( spread_slot & slot, [[ maybe_unused ]] spread_slot const * const p_enclosing, bool const ticket_queued ) noexcept
{
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    if ( p_enclosing && ( p_enclosing->p_parent == this ) )
    {
        auto const outer_seats{ p_enclosing->seats() };
        if ( outer_seats && ( idle_workers() <= outer_seats ) )
            return invite_result::quiet;
    }
#   if PSI_SWEATER_SPIN_BEFORE_SUSPENSION
    if ( p_enclosing && ( p_enclosing->p_parent == this ) ) // the others were announced when they opened
        announce_spread( slot );
#   endif
    // A spinning worker may have joined the spread, and finished it, before
    // its caller got here: no seat is left then, but the ticket queued just
    // before is, and it stays queued until a worker wakes and discards it. So
    // one worker is invited at least, as for a spread on a pool that is not
    // asleep.
    auto const count{ ( invite_every_seat_of_a_sleeping_pool && pool_sleeps() ) ? std::max<hardware_concurrency_t>( 1, slot.seats() ) : hardware_concurrency_t{ 1 } };
#else
    hardware_concurrency_t const count{ 1 };
#endif // EWS
    return wake_for_spread( slot, count, ticket_queued ) ? invite_result::sent : invite_result::nobody_idle;
}

#if PSI_SWEATER_EXACT_WORKER_SELECTION && PSI_SWEATER_SPIN_BEFORE_SUSPENSION
// Invites reach the idle workers one level of a tree at a time: on a pool that
// spins between spreads each level is a queued entry, a signal and a dequeue,
// and the last of 15 helpers joined about 2 us after the caller began. The
// workers that spin watch this word instead and join at once. The value is
// the slot and a count of its announced spreads, so that a new spread in the
// same slot is a new value. Release: a worker that reads it sees the opened
// slot, and joins only through the gate as any helper does.
void shop::announce_spread( spread_slot & slot ) noexcept
{
    auto const index{ static_cast<std::uint64_t>( &slot - slots_.get() ) };
    open_spread_.store( ( std::uint64_t{ ++slot.announced } << 32 ) | index, std::memory_order_release );
}

// The spin of an idle worker before it sleeps (see worker_spin_count): it
// takes a signal as the semaphore's own spin does, and also returns the slot
// of a spread announced since it last looked, if that spread still has seats.
shop::spread_slot * shop::spin_for_work( thrd_lite::semaphore & event, std::uint64_t & seen ) noexcept
{
    for ( std::uint32_t round{ 0 }; round < worker_spin_count; ++round )
    {
        if ( event.try_wait() )
            return nullptr;
        auto const open{ open_spread_.load( std::memory_order_acquire ) };
        if ( open != seen )
        {
            seen = open;
            auto & slot{ slots_[ static_cast<std::uint32_t>( open ) ] };
            if ( slot.seats() )
                return &slot;
        }
        thrd_lite::nops( 8 );
        if ( thrd_lite::spin_rounds_per_yield && !( ( round + 1 ) % thrd_lite::spin_rounds_per_yield ) )
            std::this_thread::yield();
    }
    event.wait();
    return nullptr;
}
#endif // EWS && PSI_SWEATER_SPIN_BEFORE_SUSPENSION

#if PSI_SWEATER_EXACT_WORKER_SELECTION
// Whether every worker waits for work and the one used most recently sleeps.
// Idle workers are claimed lowest index first, so the first worker is the last
// one that went idle: if it no longer spins, the others do not either.
// A sleeping worker costs a system call to wake, and then takes 5 to 20 us on
// the cloud machines of docs/spread.md before it runs. In a tree of invites
// each level waits for the level before it to wake, so the last helpers
// arrive several wake-ups late. When the whole pool sleeps, the caller
// therefore wakes every seat itself and the helpers arrive together. While
// any worker still runs (a nested spread, another caller, the end of the
// spread before) or the first worker still spins, one invite is cheaper:
// waking a spinning worker costs no system call, the helpers pass the wake on
// within a microsecond or two, and waking every seat would cost a small spread
// more than the spread itself (docs/spread.md has the measurements).
bool shop::pool_sleeps() const noexcept
{
    return ( idle_workers() == number_of_worker_threads() ) && ( pool_[ 0 ].event_.pending() < 0 );
}
#endif // EWS

// With exact worker selection every claimed idle worker is handed an invite.
// Otherwise the ticket is the only entry and the workers share one semaphore,
// which is signalled only for a ticket that was queued just now: a ticket that
// was already queued was signalled when it was, and a worker that takes a
// signal empties the queue before it waits again. So spreads made while every
// worker is busy leave one signal behind, not one each.
hardware_concurrency_t shop::wake_for_spread( [[ maybe_unused ]] spread_slot & slot, hardware_concurrency_t const count, [[ maybe_unused ]] bool const ticket_queued ) noexcept
{
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    events::spread_invite( count );
    return wake_idle( count, ( this_threads_shop == this ) ? this_threads_worker : no_worker, &slot );
#else
    // Which workers are idle is not known here: as if one was woken.
    if ( ticket_queued )
    {
        events::spread_invite( count );
        wake_idle( count );
    }
    return count;
#endif // EWS
}

#if PSI_SWEATER_EXACT_WORKER_SELECTION
hardware_concurrency_t shop::idle_workers() const noexcept
{
    unsigned idle{ 0 };
    auto const words{ ( number_of_worker_threads() + idle_group - 1U ) / idle_group };
    for ( hardware_concurrency_t word{ 0 }; word < words; ++word )
        idle += static_cast<unsigned>( std::popcount( idle_[ word ].bits.load( std::memory_order_relaxed ) ) );
    return static_cast<hardware_concurrency_t>( idle );
}

#if PSI_SWEATER_MACHINE_LOAD_LIMIT
std::uint32_t shop::spinning_workers() const noexcept
{
    std::uint32_t spinning{ 0 };
    auto const    words   { ( number_of_worker_threads() + idle_group - 1U ) / idle_group };
    for ( std::uint32_t word{ 0 }; word < words; ++word )
    {
        for ( auto idle{ idle_[ word ].bits.load( std::memory_order_relaxed ) }; idle; idle &= idle - 1 )
            spinning += ( pool_[ word * idle_group + static_cast<std::uint32_t>( std::countr_zero( idle ) ) ].event_.pending() >= 0 );
    }
    return spinning;
}
#endif // PSI_SWEATER_MACHINE_LOAD_LIMIT
#endif // EWS

#if PSI_SWEATER_EXACT_WORKER_SELECTION
// A caller that has no pieces of its own spread left, but waits for helpers
// that are still in it, runs pieces of the spreads that those helpers opened
// inside their pieces of its spread (leapfrogging: Wagner and Calder, "Leapfrogging:
// a portable technique for implementing efficient futures", PPoPP 1993; the
// helping join of Java's ForkJoinPool works the same way). Only spreads
// nested in its own, never other queued work: a piece may hold a lock that
// unrelated work needs, but pieces of one call follow the rules of that call
// (see spread_the_sweat()). No cycle of waits can form: a caller joins only
// spreads that are nested in the one it waits for, so every thread waits for
// threads deeper in the same tree of spreads, and the leaves of the tree wait
// for nobody.
// A spread is nested in the waiting one when the slot it is open in names
// the waiting slot as the slot it was opened from: the spreads opened from a
// piece of the waiting spread end before the piece does, and the pieces end
// before the waiting spread does, so no older spread can still be open with
// that name. The name is read before joining and again after, when the
// spread cannot change any more; a spread that changed in between is left at
// once, untouched. The workers that may have such a spread are those whose
// bit is set in the waiting spread's nested mask; each has a slot per level.
// Returns whether it ran any pieces.
bool shop::leapfrog( spread_slot const & waiting ) noexcept
{
    auto candidates{ waiting.p_spread->nested.load( std::memory_order_relaxed ) };
    if ( !candidates )
        return false;
    auto const workers    { static_cast<std::uint32_t>( number_of_worker_threads() ) };
    auto const participant{ static_cast<hardware_concurrency_t>( ( this_threads_shop == this ) ? ( this_threads_worker + 1 ) : stack_spread::max_owned ) }; // an outside caller owns no pieces
    while ( candidates )
    {
        auto const low{ static_cast<std::uint32_t>( std::countr_zero( candidates ) ) };
        candidates &= candidates - 1;
        for ( auto worker{ low }; worker < workers; worker += 64 )
        {
            for ( std::uint32_t level{ 0 }; level < spread_slots_per_worker; ++level )
            {
                auto & slot{ slots_[ worker * spread_slots_per_worker + level ] };
                if ( ( slot.enclosing.load( std::memory_order_relaxed ) != &waiting ) || !slot.seats() )
                    continue;
                if ( !slot.enter( spread_slot::came_by::ticket_put_back ).joined )
                    continue;
                if ( slot.enclosing.load( std::memory_order_relaxed ) != &waiting ) [[ unlikely ]]
                {
                    slot.leave(); // another spread took the slot in between
                    continue;
                }
                auto const & spread{ *slot.p_spread };
                spread.helpers.fetch_add( 1, std::memory_order_relaxed );
                events::spread_leapfrog();
                spread.run_pieces( slot, participant );
                slot.leave();
                return true;
            }
        }
    }
    return false;
}
#endif // EWS

// A worker that submits a raw call queues it on its own queue, as it queues a
// ticket: under its token's lock, which only it and the stealing dequeue
// touch, and without a signal, because the worker itself takes it next. As a
// fired item, every hop would go to the worker that the fire path picks, and
// coroutines that hop from many workers at once would all queue behind one
// lock.
bool shop::queue_raw( raw_item const item ) noexcept
{
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    if ( this_threads_shop == this )
    {
        // Counted like a fired item, and before it is queued: an idle worker
        // may steal and run it at once.
        struct counted_raw_item
        {
            void operator()() const noexcept { item(); detail::in_flight_dec(); }
            raw_item item;
        };
        static_assert( !work_t::requires_allocation<counted_raw_item> );
        work_added();
        auto & self{ pool_[ this_threads_worker ] };
        bool queued;
        {
            std::scoped_lock<thrd_lite::spin_lock> const token_lock{ self.token_mutex_ };
            queued = queue_.enqueue( counted_raw_item{ item }, *self.token_ );
        }
        if ( !queued ) [[ unlikely ]]
        {
            work_completed();
            detail::in_flight_dec();
        }
        return queued;
    }
#endif // EWS
    return fire_and_forget( item );
}

void shop::queue_ticket( spread_slot & slot ) noexcept
{
    work_added_untracked();
    bool queued;
#if PSI_SWEATER_EXACT_WORKER_SELECTION
    // A worker queues on its own queue, under its token's lock, and signals
    // nobody: the others reach the ticket through the stealing dequeue, which
    // visits every producer, and whoever wants them woken invites them.
    if ( this_threads_shop == this )
    {
        auto & self{ pool_[ this_threads_worker ] };
        std::scoped_lock<thrd_lite::spin_lock> const token_lock{ self.token_mutex_ };
        queued = queue_.enqueue( spread_slot::entry{ &slot, true }, *self.token_ );
    }
    else
#endif // EWS
    {
        queued = queue_.enqueue( spread_slot::entry{ &slot, true } );
    }
    if ( !queued ) [[ unlikely ]]
    {
        work_completed();
        slot.gate.fetch_and( ~spread_slot::ticket_bit, std::memory_order_relaxed );
    }
}

#ifdef __clang__
#pragma clang diagnostic pop
#endif // clang

//------------------------------------------------------------------------------
} // namespace psi::sweater::generic
//------------------------------------------------------------------------------
