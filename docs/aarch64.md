# AArch64 revisions and the pool's atomics

This document records what the Armv8.x and Armv9 extensions change on the hot
paths of the generic pool: its semaphore, spin lock, barriers, work queue, idle
set and busy flag. No extension earned a change in the library.

## What the targets guarantee

Measured with the compilers' predefined macros and defaults (Clang 21 to 23,
GCC 15, Apple Clang 21, the MSVC 14.52 headers).

| target                  | default                                            | atomics as compiled                                    |
|-------------------------|----------------------------------------------------|--------------------------------------------------------|
| macOS                   | `apple-m1`: LSE, LSE2, LRCPC                       | inline LSE, `ldapr` for acquire loads                  |
| iOS and tvOS            | `apple-a7` (v8.0) unless the deployment target raises it | exclusive pairs; LSE from `ios26` with Apple Clang 21 or Clang 22 |
| arm64e and visionOS     | `apple-a12`: LSE, LRCPC                            | inline LSE                                             |
| Linux                   | v8.0                                               | outline atomics that pick LSE when the program loads   |
| Android (`arm64-v8a`)   | v8.0                                               | exclusive pairs; outline atomics from Clang 22         |
| Windows on Arm          | v8.0                                               | exclusive pairs and a `dmb` after sequentially consistent writes |

The default of Linux depends on the toolchain that the driver finds. A consumer
that knows its machines can pass `-march=armv8.2-a` or a `-mcpu=` value to inline
the extensions.

## Large System Extensions and RCpc loads

Building with inline LSE and `ldapr` (`-march=armv8.2-a+rcpc`) instead of the
Linux default was measured on Neoverse V2 (15 rounds) and Neoverse N1 (10 rounds).
On V2 every row is within noise. On N1 empty spreads got about 9% faster in 9 of 10
rounds, with overlapping ranges, which suggests a gain but does not establish one.
Outline atomics already use LSE at run time on Linux, so the remaining cost is a
call and a branch per atomic, and it does not show in the rows. The library detects
no processor features itself.

Acquire loads ask for exactly the RCpc order, so the compilers use `ldapr` for them
where the target has it. Sequentially consistent loads must stay `ldar`: a litmus
test with herd7 shows that an `ldapr` after a store release is not ordered.

LSE2 (16 byte single copy atomicity), CSSC and the memory copy instructions do not
apply: the pool has no 16 byte atomics, no bit counting off the hot path that CSSC
would speed up, and no bulk copies.

## The handshake with a busy worker

A thread that queues an item behind a busy worker and the worker itself agree on
who wakes an idle worker through a store and a load on each side, with a
sequentially consistent fence between them (`fence_after_rmw()`). The same
handshake can be written with four sequentially consistent operations and no
fence. herd7 accepts both forms, under the C++ memory model (RC11) and the
AArch64 model, and rejects weaker orders on either side.

Neither form is faster on any machine:

| form                                       | Neoverse N1                                                        | Neoverse V2 and Apple M4 |
|--------------------------------------------|--------------------------------------------------------------------|--------------------------|
| store release instead of exchange, no fence | spreads of 1 us iterations 21% slower in 30 of 30 rounds, disjoint | within noise             |
| the same with a `dmb` added                 | the same spreads 32% slower                                         | not measured             |
| exchange without the fence                  | the same spreads 5% faster, idle CPU 5 times higher, empty spreads of 1024 iterations 14% slower | within noise             |

The slowdown of the first form does not come from code placement: padding the code
of the unchanged form moves nothing. It comes from publishing the busy flag with a
store release. The microarchitectural cause is not known. The pool keeps the
fenced handshake. On x86 all forms compile to the same code.

A form without the fence also has to make the semaphore's read of the token count
sequentially consistent. An acquire or relaxed read there is not ordered after the
worker's store, neither by C++ nor, with exclusive pairs, by the hardware.
