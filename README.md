# sweater

A C++ library that runs work on several threads: parallel loops, single items, long tasks and coroutines. It
has a thread pool of its own and can also use the pool of the operating system, with the same calls. A
parallel loop may start inside another one, and on sweater's own pool it allocates nothing. The locks and
wait objects that the pool is built on can be used by themselves, also in memory that several processes
share.

(A shop full of workers that sweat for you, legally: hence the name.)


## Quick start

```cpp
#include <psi/sweater/sweater.hpp>
```

```cpp
psi::sweater::shop pool;
std::vector<float> values( 1'000'000, 2.0f );

// Returns when every iteration has run.
pool.spread_the_sweat( static_cast<std::uint32_t>( values.size() ), [ & ]( std::uint32_t const begin, std::uint32_t const end ) noexcept
{
    for ( auto i{ begin }; i < end; ++i )
        values[ i ] *= values[ i ];
} );
```

A shop owns threads: make one for the program and keep it, not one for each loop.


## Which call

- A loop with many cheap iterations: `spread_the_sweat()`.
- A few items of very different cost, or work that throws: `spread_each()`.
- One short item: `fire_and_forget()`, or `dispatch()` when you need its result.
- Work that blocks or runs for a long time: `start_long_task()`.
- A coroutine: `co_await` of `schedule()`, `spread_async()` or `when_all()`.

[The guide](docs/guide.md) has a sample of each, and the rules that the work must follow.


## Add it to a build

```cmake
add_subdirectory( sweater )
target_link_libraries( my_program PRIVATE psi::sweater )
```

- CMake 3.27 or later.
- C++20 or later for the code that includes the headers; the target asks for it by itself. The library's own
  source files are compiled with the newest standard that the compiler has, up to C++26.
- On Windows, define `NOMINMAX`.
- The configure step downloads the dependencies below, except libuv, at fixed versions. A project that
  already has them can `include( sweater/sweater.cmake )` instead. It then supplies the target
  `Boost::boost`, which also has to lead to the headers of psiha/config_ex, build and err. functionoid (with
  the dependencies of its own) and concurrentqueue are still downloaded, unless the targets
  `Psi::Functionoid` and `concurrentqueue` exist.

There are no releases yet: pin a commit. [Build options](docs/tuning.md#build-options) lists the options.


## Platforms

| System                            | Pool by default                                     | Compilers in CI  |
|-----------------------------------|-----------------------------------------------------|------------------|
| Linux                             | sweater's own (generic)                             | Clang 23, GCC 16 |
| Windows on x64, Arm64 and ARM64EC | the Windows thread pool                             | MSVC, clang-cl   |
| macOS                             | Grand Central Dispatch                              | Apple Clang      |
| Android                           | sweater's own (generic)                             | not built in CI  |
| iOS, tvOS, watchOS, visionOS      | Grand Central Dispatch                              | not built in CI  |
| Emscripten                        | none (single-threaded); with pthreads sweater's own | not built in CI  |

`-DPSI_SWEATER_IMPL=generic` selects sweater's own pool on Windows and macOS, `libuv` the pool of libuv, and
`single_threaded` no pool. [How the implementations differ](docs/guide.md#how-the-implementations-differ)
shows what each one can do.


## Dependencies

| Library                                                                                              | Used for                                                                                | Needed                                                            |
|------------------------------------------------------------------------------------------------------|-----------------------------------------------------------------------------------------|-------------------------------------------------------------------|
| [psiha/functionoid](https://github.com/psiha/functionoid)                                            | the function objects of queued items                                                    | always                                                            |
| [psiha/config_ex](https://github.com/psiha/config_ex), [psiha/build](https://github.com/psiha/build) | compiler macros                                                                         | always                                                            |
| [psiha/err](https://github.com/psiha/err)                                                            | the result of `start_long_task()`                                                       | always                                                            |
| [moodycamel::ConcurrentQueue](https://github.com/cameron314/concurrentqueue)                         | the queue of the generic pool                                                           | always; your own target `concurrentqueue` is used if there is one |
| [Boost](https://www.boost.org)                                                                       | some headers (assert, config, container, core, preprocessor, winapi and what they need) | always                                                            |
| [libuv](https://libuv.org)                                                                           | its pool                                                                                | with `PSI_SWEATER_IMPL=libuv`                                     |
| [Outcome](https://github.com/ned14/outcome)                                                          | `dispatch_outcome()`, `lazy` tasks                                                      | with `PSI_SWEATER_WITH_OUTCOME`                                   |


## Documents

| For                   | Document                                                                              |
|-----------------------|---------------------------------------------------------------------------------------|
| using the pool        | [Guide](docs/guide.md)                                                                |
| using the locks       | [Locks, wait objects and shared memory](docs/threading.md)                            |
| choosing a library    | [Comparison with other libraries](docs/comparison.md)                                 |
| settings and options  | [Tuning](docs/tuning.md)                                                              |
| changing the pool     | [Design of the generic pool](docs/design.md)                                          |
| testing and measuring | [Measuring and testing](docs/measuring.md), [The benchmark suite](docs/benchmarks.md) |


## Licence

[MIT](LICENSE).
