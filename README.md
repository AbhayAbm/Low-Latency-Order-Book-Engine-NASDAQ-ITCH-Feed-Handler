# Low-Latency Order Book Engine & NASDAQ ITCH Feed Handler

A C++20 limit order book and the market-data pipeline around it: a UDP
multicast receiver, MoldUDP64 sequencing, a lock-free handoff between threads,
an ITCH 5.0 decoder, and the book itself.

Validated against a real NASDAQ trading day, not only against data it generated
for itself.

| | |
|---|---|
| engine, per operation | **20.2 ns** (from 34 ns), ~49 M ops/s |
| engine, worst case | **20 us** (from 957 us) |
| ITCH replay, single thread | **~68 M messages/s** once the file is in page cache |
| real NASDAQ messages replayed | **16,650,543** |
| length-prefix mismatches | **0** -- every decoder offset confirmed |
| crossed books | **0** -- the invariant never broke |
| tests | **195**, passing under release, ASan+UBSan, and ThreadSanitizer |

## Two modes

**Matching mode** acts like an exchange: it takes order *requests* -- limit,
market, cancel -- and decides trades by price-time priority.

**Book-building mode** acts like a trading firm: it takes NASDAQ TotalView-ITCH
*reports* -- add, execute, cancel, delete, replace -- and rebuilds NASDAQ's own
book per symbol. No matching, because NASDAQ already did it.

The same engine serves both. Only the input differs.

## Architecture

```
            ┌─────────────── live path ───────────────┐
UDP socket → MoldUDP64 → SPSC ring → ITCH decode → order book
  (M8)        (M8)         (M7)         (M6)         (M2-M5)
              sequence     lock-free    8 message    price-time
              gaps,        handoff      types        priority
              duplicates   across cores

            ┌─────────────── file path ───────────────┐
ITCH file ──────────────────────────────────────────→ order book
  (M9)       mmap, no socket, no loss
```

Two entry points on purpose. The file path validates the decoder and the book
at full speed with nothing lost to confuse the result; the socket path
validates the transport. Replaying stored day files is also how research and
backtesting actually work, so it is not a shortcut.

| component | what it is |
|---|---|
| `engine/order_book` | price-level array, intrusive FIFO queues, cached best bid/ask |
| `engine/order_index` | flat open-addressed id → slot map, fixed capacity |
| `engine/level_bitmap` | three-level bitmap: best price, and the next level in either direction |
| `feed/itch` | zero-copy ITCH 5.0 decoder, 8 message types |
| `feed/book_builder` | applies reports to one book per symbol, counts every refusal |
| `feed/moldudp64` | sequence tracking: gaps, duplicates, partial overlap, heartbeats |
| `feed/spsc_ring` | single-producer single-consumer lock-free queue |
| `feed/udp_receiver` | RAII socket, multicast join, `SO_RCVBUF` read back |
| `feed/feed_handler` | the two-threaded pipeline |
| `matching/simulator` | seeded order flow for benchmarking |

## Results

**Engine, per operation.** Amortised over 2M operations from the simulator,
median of 8 runs. Per-operation percentiles cannot resolve 20 ns at all,
because the counter steps every ~42 ns.

| | v1 | final |
|---|---|---|
| ns per operation | 33.7-34.5 | **20.2** (19.9-20.9 over 8 runs) |
| throughput | ~29 M ops/s | **~49 M ops/s** |
| worst single operation | **957,087 ns** | **20,250 ns** |
| run-to-run spread | cv ~50% | **5%** |

An earlier draft of this file quoted 19.7 ns, which was the best of a handful of
runs rather than the median. 20.2 is the figure the distribution supports.

Where the 14 ns went, measured separately rather than assumed:

| removed | gain |
|---|---|
| rehashing (`unordered_map` growing at load factor 1.0) | **-8.2 ns** |
| allocation (a `malloc` per add, a `free` per cancel) | -3.2 ns |
| an L2 spill caused by a carelessly chosen `max_orders` | -3.0 ns |
| the pointer chase, which is the usual headline argument | **-0.56 ns** |

**Best-price lookup**, linear scan versus the bitmap, by distance to the next
non-empty level:

| gap | linear | bitmap |
|---|---|---|
| 1 level (half of all cases) | 0.6 ns | 0.44 ns |
| 143 levels (p99.9) | 60 ns | 0.36 ns |
| 4,961 levels (observed max) | **1,140 ns** | **0.25 ns** |

**Ring buffer.** ~148 M handoffs/s; **~78 ns** one-way latency, which is about
four times an entire book operation. The cached opposite index is worth ~9x;
the cache-line padding is correct but its size could not be proven on this
machine.

**Real NASDAQ day**, 16.65M messages, 0 mismatches, 0 crossed books.

Throughput here is bimodal and the reason matters:

| | messages/s |
|---|---|
| file already in page cache (9 of 10 runs) | **63-73**, median ~68 |
| first run on a cold 511 MB file | **~30** |

The low mode is I/O, not processing: the second figure measures how fast the
kernel can fault in half a gigabyte, the first measures the decoder and the
book. An earlier draft quoted 28.4 M/s as if it were the processing rate, which
was a cold run reported as a warm one.

Adding the crossed-book check to every message costs nothing measurable at this
spread.

End to end over UDP, 4M real messages: 0 gaps, 0 crossed books, every packet
count reconciling exactly. Over the socket the ceiling is far lower -- roughly
1.2 M messages/s sustained before the book thread falls behind and the ring
starts dropping, against ~9 M/s offered. The handoff and the syscall, not the
book, are the limit there.

## Design decisions and what each one cost

Nothing here is free. The second column is the point.

| decision | bought | cost |
|---|---|---|
| price levels in an **array**, indexed by `price - base_tick` | O(1) price lookup, no hashing | memory proportional to the window, so the window has to be sized per symbol |
| **object pool**, fixed capacity, never grows | no `malloc` on the hot path; pointers stay valid | a hard ceiling -- a full book **rejects** rather than growing |
| **flat open-addressed index**, never grows | no rehashing, so no O(n) stall | load factor capped at 0.5 wastes half the table; entries move, so no pointer can be held into it |
| **backward-shift deletion**, not tombstones | the table never needs rebuilding, and 42% of flow is cancels | more work per delete, and subtle enough to need a 200,000-operation differential test |
| **three-level bitmap** for the best price | 3 loads regardless of window width; worst case 1,140 ns → 0.25 ns | **did not improve the mean at all** -- half of all scans already finished in one step |
| **lock-free SPSC ring** between threads | a stalled book thread can never block the socket reader | **+~78 ns per message**; one producer and one consumer only |
| **per-symbol tick size and window** | sub-$1 symbols representable; expensive symbols fit | memory per symbol scales with its price; a symbol can still outgrow its window (496 of 1.39M adds). **Throughput cost: none measurable** |
| **integer ticks**, never floating point | prices are exact; `$0.10` added ten times is `$1.00` | conversion and a divisibility check at the boundary |
| **single-threaded book**, no locks | deterministic, and the same input always gives the same output | a third reader needs a snapshot mechanism, which is designed but not built |
| **count every refusal** instead of discarding | a wrong book announces itself | more state, and two counters that cannot separate their causes |

The recurring shape: **accept a small average cost to make the bad case
impossible rather than merely unlikely.** `unordered_map` was fine on average
and 957 us at worst. A mutex would be fine on average and milliseconds at
worst. The bitmap did nothing for the mean. In each case the average was never
the problem.

## Testing

**GoogleTest, 195 tests across 17 suites in 13 files, about 3,500 lines of
test code.** They run under three build configurations:

```bash
cmake --workflow --preset release   # optimized
cmake --workflow --preset debug     # + AddressSanitizer and UBSan
cmake --workflow --preset tsan      # + ThreadSanitizer (cannot combine with ASan)
```

All 195 pass under all three.

| area | tests |
|---|---|
| engine: order, price level, book, matching | 44 |
| engine: flat hash index, bitmap, reduce, depth | 38 |
| ITCH decoder and book builder | 46 |
| MoldUDP64 and the end-to-end Mold-over-ITCH path | 18 |
| UDP socket and the threaded feed handler | 25 |
| the SPSC ring buffer | 13 |
| the order-flow simulator | 13 |

Unit tests are the floor, not the interesting part. Six other techniques did
most of the work, because the bugs this project can have are mostly not the
kind a unit test is shaped to catch.

### 1. Differential testing: compare against something already trusted

For the two hand-written data structures, rather than writing expected values
by hand, the test runs the same operations against a reference implementation
and compares.

**The flat hash map** (`OrderIndex.MatchesUnorderedMapUnderRandomChurn`):
200,000 random inserts and erases are applied to both our open-addressed table
and `std::unordered_map`, then every id in the reference is looked up in ours,
and every id *not* in the reference is confirmed absent.

**The hierarchical bitmap**
(`LevelBitmap.DirectionalScansMatchBruteForceUnderRandomChurn`): 4,000 random
set/clear operations, and after each one the bitmap's answer is compared
against a brute-force linear scan at ten probe positions -- deliberately
including 0, 63, 64, 4095 and 4096, which are where the three levels of
masking meet. About 40,000 comparisons.

**Why it matters:** backward-shift deletion can strand an entry under one
particular collision pattern, and a wrong mask only misbehaves at a word
boundary. Neither is a case anyone thinks to write a test for. A differential
test finds them without having to think of them.

### 2. Sanitizers -- and checking the sanitizer actually works

AddressSanitizer and UBSan catch memory errors and undefined behaviour;
ThreadSanitizer catches data races. TSan cannot be combined with ASan, so it is
a third build rather than part of the debug one.

A clean report from a tool that is not running proves nothing, so both were
confirmed to fire first. A deliberately unsynchronised counter makes TSan
report a data race; a deliberate out-of-bounds write makes ASan abort. Only
then is "zero findings" worth anything.

### 3. Proving a safety mechanism is load-bearing by removing it

The ring buffer's correctness rests on one release/acquire pair: the producer
fills a slot, then publishes the index; the consumer reads the index, then the
slot.

To check that was doing real work rather than being decoration, a copy of the
ring was generated with every `memory_order_release` and `memory_order_acquire`
downgraded to `memory_order_relaxed`, and the same producer/consumer test run
under TSan.

| | result |
|---|---|
| the ring as written | **0 races** |
| identical, ordering downgraded to `relaxed` | **data race reported in `pop`** |

So the ordering is necessary, and TSan is capable of catching exactly that
class of bug in exactly that code. Neither statement is safe to assume.

### 4. Two independent implementations of the wire format

The decoder reads fields at offsets. The test writer appends them in order.
Both were written from the specification's own tables rather than from each
other, so an offset wrong in either one makes them disagree and the test fail.

There is a third: `ob_publish` writes MoldUDP64 headers itself rather than
reusing the test writer, so the sender and receiver are independent too.

### 5. Redundancy in the format, used as a check

Every ITCH message states its length twice: once in the stream's own two-byte
prefix, and once implicitly by its type in our `expected_length` table. The
decoder compares them and refuses the message if they disagree, because if
they do then one of them is wrong and every offset in that message is suspect.

This is the only check that can catch *our own* off-by-one against real NASDAQ
data, and it is why 16.65 million real messages with zero mismatches is a
meaningful result rather than a tautology.

### 6. Real data: invariants and fault injection

Everything above tests the code against assumptions this project made itself.
So the whole thing was pointed at a real NASDAQ day file (2019-01-30).

**A continuous invariant.** A correctly rebuilt book cannot cross: if the best
bid reached the best ask, somebody would have traded. `best_bid < best_ask` is
checked after **every single message** -- 16.65 million of them -- and never
failed.

**Fault injection.** The publisher drops, duplicates and reorders packets
deliberately, which a live feed would never do on request:

| run | gaps detected | crossed books |
|---|---|---|
| clean | **0** | **0** |
| 418 packets dropped on purpose | **418** -- exactly | **709,753** |

That pair is the argument for sequence numbers in one line: **losing 418
packets made the book visibly, massively wrong**, and a handler without
sequence numbers would have carried on and never known.

**Reconciliation.** Counts have to add up exactly. In one run the handler
received 41,695 packets, which is 41,446 sent plus 165 deliberate duplicates
plus 83 heartbeats plus one end-of-session marker. Any discrepancy would mean
something was lost or invented.

### What testing found that was wrong

**The bug:** replaying the real file, the decoder rejected **47,636 display
prices** for not being a whole number of pennies. I had predicted zero, on the
grounds that Reg NMS Rule 612 forbids sub-penny quoting.

**How it was found:** the book builder counts every reason a message is
refused, rather than discarding silently. `display_price_not_a_tick` was simply
not zero, and it was not zero by a lot.

**The diagnosis:** rather than guess twice, a diagnostic scanned all 8.36
million display-priced messages and reported the distribution. Every single
sub-penny price was under one dollar, and the most expensive was **$0.9999** --
exactly the boundary. Rule 612 applies *at or above* $1; below it, symbols
quote in 1/100 of a cent, and a penny tick cannot represent that. The symbols
were penny stocks.

**The fix:** the tick size became per symbol instead of global, derived from
the first price seen for that symbol -- penny ticks at or above $1, raw
1/10000-dollar ticks below it. The same change fixed a second finding the file
exposed, 7,741 prices falling outside the book's price window, because both
were the same mistake: one fixed setting for every symbol.

**Why that fix rather than another:** rounding the price would have been easier
and wrong -- two distinct prices would collapse onto one level and the book
would be silently incorrect. Rejecting was right; what was wrong was having
only one tick size to offer.

| | before | after |
|---|---|---|
| sub-penny display prices rejected | 47,636 | **186** |
| adds outside the price window | 7,741 | **496** |

**It cost no measurable throughput**, which was not what I expected. Widening
the window from ±25% to ±100% makes the level arrays several times bigger, so it
should hurt cache behaviour. Medians of 8 warm runs each:

| window | M messages/s |
|---|---|
| ±25% | 73.3 |
| ±100% | 72.9 |

Nothing. The reason is that the book only ever touches levels near the touch --
a small contiguous region -- and untouched pages never enter cache at all. The
*array bounds* are irrelevant; the *working set* is what costs, and that is set
by how spread out the active levels are.

An earlier draft of this file claimed a 14% cost here. That was wrong: it
compared two cold runs and attributed the difference to the window width. This
is the second time in this project that an obvious-looking memory-layout cost
measured as zero -- the first was the pointer chase, at 0.56 ns.


## Known limitations

- **`max_orders` and `max_symbols` are hard ceilings.** A full pool rejects a
  valid order, and it would happen during a volatility spike, when the book is
  deepest.
- **A symbol can move outside its price window.** 496 of 1.39M real adds did. A
  production handler would re-centre the window; this one counts and refuses.
- **Gaps are detected, not repaired.** Recovery means a separate TCP
  retransmission server, which there is no counterpart for here.
- **The object pool hides use-after-free.** A recycled slot is valid memory
  holding a different live order, so a stale pointer corrupts quietly instead
  of tripping AddressSanitizer.
- **Benchmarks run on simulated flow whose cancel-to-execution ratio is 6.4:1.**
  The real figure is 40.9:1, so the 20.2 ns is measured against an operation mix
  that is not the real one.
- **macOS cannot pin threads to cores.** That made the false-sharing effect
  unmeasurable and leaves the ring's throughput numbers noisy.
- **The replay covers the open, not a whole session**, and the socket path has
  only ever seen our own publisher.
- **No live analytics consumer.** A seqlock-published book snapshot is designed
  but not implemented.

## Build and run

Needs CMake 3.25+, Ninja, and a C++20 compiler. GoogleTest and Google Benchmark
are fetched on first configure.

```bash
cmake --workflow --preset release    # build and test, optimized
cmake --workflow --preset debug      # + AddressSanitizer and UBSan
cmake --workflow --preset tsan       # + ThreadSanitizer (cannot combine with ASan)
```

| preset | for |
|---|---|
| `release` | `-O3`, host CPU, no sanitizers. **The only source of benchmark numbers.** |
| `debug` | correctness. ASan + UBSan. Slow; never benchmark here. |
| `tsan` | data races. Separate because TSan and ASan cannot coexist. |

```bash
# replay a real ITCH day file
./build/release/bin/ob_replay --file data/01302019.itch --symbols 64 --orders 65536

# the live pipeline: two processes, two terminals
./build/release/bin/ob_feed_handler --port 26477 --symbols 64 --orders 262144 --check
./build/release/bin/ob_publish --file data/01302019.itch --port 26477 --drop-every 100

# benchmarks
./build/release/bin/ob_latency       # engine, amortised and per-operation
./build/release/bin/ob_bench         # Google Benchmark
./build/release/bin/ob_ring_bench    # ring throughput and handoff latency
```

A real ITCH file is a few GB. ITCH is a sequential stream, so a prefix of one is
a valid truncated stream and a range request is enough:

```bash
curl -r 0-209715199 -o data/sample.gz \
  "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/01302019.NASDAQ_ITCH50.gz"
gunzip -c data/sample.gz > data/01302019.itch    # exits non-zero; the tail is cut
```

## Engine rules (non-negotiable)

- Prices are **integer ticks** (`int64_t`). No floating point inside the engine.
- Fixed-width integer types for ids and quantities.
- **The book is single-threaded.** No locks inside the engine.
- **No heap allocation on the hot path.** Everything is allocated at
  construction; the engine never calls `malloc` again.

## Repo layout

```
CMakeLists.txt   the whole build, in one file
CMakePresets.json
engine/          the order book core
feed/            ITCH decoder, book builder, MoldUDP64, SPSC ring, UDP receiver
matching/        order-flow simulator
apps/            the runnable programs: feed handler, publisher, replay
bench/           benchmark harnesses
tests/           GoogleTest suites
data/            ITCH files (gitignored -- they are gigabytes)
```

## Engineering log

What follows is milestone by milestone: what was built, what was measured, and
what turned out to be wrong. The measurements are kept as they were taken,
including the ones that contradicted a prediction.

| # | Milestone | |
|---|---|---|
| 1 | Setup — CMake, GoogleTest, Google Benchmark, presets | ✅ |
| 2 | Engine v1 (matching mode) | ✅ |
| 3 | Order-flow simulator | ✅ |
| 4 | Benchmarks — throughput and latency distribution | ✅ |
| 5 | Optimisations — object pool, flat hash map, hierarchical bitmap | ✅ |
| 6 | ITCH 5.0 decoder + book-building mode | ✅ |
| 7 | Lock-free SPSC ring buffer | ✅ |
| 8 | UDP multicast and MoldUDP64, two threads | ✅ |
| 9 | Validation against a real NASDAQ day; per-symbol price scaling | ✅ |
| 10 | This write-up | ✅ |

### Milestone 1 — Setup

One `CMakeLists.txt`, one `CMakePresets.json`, and one placeholder file each for
tests and benchmarks. The placeholders exist only to prove the two frameworks
link and run; Milestones 2 and 4 replace them.

Three decisions worth defending:

- **Dependencies pinned by git tag via `FetchContent`**, not found on the
  system. Milestone 10 has to document how to reproduce every benchmark number,
  and that claim is void if the harness version differs per machine.
- **`-Wconversion` is on.** Prices are `int64_t` ticks and quantities are
  fixed-width ints, so a silent narrowing or sign change is exactly the bug
  class that corrupts a book. Plain `-Wall -Wextra` misses it.
- **UBSan uses `-fno-sanitize-recover=undefined`.** By default UBSan prints a
  diagnostic and continues, which lets a test hit undefined behaviour and still
  report `PASS`. This turns the first report into a hard abort.

### Milestone 2 — Engine v1 (matching mode)

A single-symbol limit order book with price-time priority. 390 lines of engine,
625 of tests.

```cpp
submit_limit(id, side, price, qty, trades)   // match, then rest the remainder
submit_market(id, side, qty, trades)         // match, then cancel the remainder
add_resting(id, side, price, qty)            // no matching (book-building mode)
remove_order(id)                             // cancel
best_bid() / best_ask() / qty_at() / level_at()
```

Three data structures, one per question the engine has to answer fast:

| Question | Structure | Cost |
|---|---|---|
| Who is waiting at this price, in arrival order? | intrusive doubly linked list per level | O(1) append, O(1) unlink |
| Jump to a given price | `vector<PriceLevel>` indexed by `price - base_tick` | O(1), paid for in memory |
| Find order #12345 for a cancel | `unordered_map<OrderId, Order>` | O(1) average |

Design decisions:

- **The map owns the orders, by value.** `std::unordered_map` is node-based, so
  `&orders_[id]` stays valid across rehashes — which is what makes it safe for
  the linked lists to hold `Order*`. A `vector<Order>` would move every order on
  growth and dangle every `prev`/`next` in the book.
- **Intrusive lists, null-terminated, no sentinel nodes.** The four unlink cases
  (head/tail/middle/only) collapse into two branches, so sentinels would only
  move a branch from the removal path to the more frequent add path, and add an
  indirection to every traversal.
- **`Order` is 40 bytes**, fields declared largest-first to minimise padding
  (the same fields shuffled reach 48). A test holds it under 64 so it fits one
  cache line on x86 too, not just on Apple Silicon's 128-byte lines.
- **Empty sides are `INT64_MIN` / `INT64_MAX`**, not a flag. Matching then needs
  no special case for an empty book: nothing is ever `<= kNoAsk`.
- **Trades execute at the resting order's price.** The maker set the terms; the
  taker accepted them, so price improvement goes to the aggressor.
- **Best price is a cached integer with a linear rescan** when the top level
  empties. Deliberately the slow version — Milestone 4 measures it and Milestone
  5 replaces it with a hierarchical bitmap, so the improvement is a number
  rather than a claim.

Tested invariants (all from the spec):

- the book is never crossed, checked after every operation
- `filled + resting + cancelled == submitted`, per submission
- total trade volume equals the sum of reported fills
- FIFO order at a price, and a partial fill does not cost the maker its priority
- each of the four unlink cases, with the list checked in both directions
- cancel of an unknown, already-cancelled, or fully-filled id is rejected
- best price moves to the next non-empty level, and does not move when it should not


### Milestone 3 — Order-flow simulator

Generates a deterministic stream of order requests to drive the engine. 150
lines of simulator, 300 of tests.

```cpp
Simulator sim(cfg);
Request r = sim.next();     // Limit, Market, or Cancel
```

Four moving parts:

| Part | How | Why |
|---|---|---|
| Randomness | `std::mt19937_64`, explicit seed | a benchmark number or a crash must be replayable |
| Fair value | Gaussian random walk, `fv += normal(0, sigma)` | without drift, every order piles onto the same ticks |
| Limit prices | `fv ± Exponential(mean)` | dense at the touch, thin in the tail — the shape of a real book |
| Event kind | chosen with probability `rate_i / sum(rates)` | limit / market / cancel mix, controlled by three relative rates |

Measured over 200,000 events: the event mix lands within 0.05% of the configured
proportions, and the limit-price offsets show the exponential shape (63.2% of
mass below the mean, which a uniform distribution would not produce).

**No arrival times are generated.** Only the relative rates matter, because
nothing in the project consumes a simulated clock: Milestone 4 times the engine
with a real clock, and Milestones 6-9 read NASDAQ's own nanosecond timestamps
off the ITCH messages. Generating inter-arrival times would make the stream a
literal Poisson process, but the field would never be read.

**No feedback loop, deliberately.** The simulator never learns which orders were
filled, so some of the cancels it emits refer to orders the engine already
consumed. Two reasons: Milestone 4 requires the stream pre-generated so that
only the engine is timed, and real clients race the same way. An integration
test asserts that some cancels *do* miss, so that path stays exercised.

**Sizing the price window.** A random walk has no mean reversion, so its drift
after n steps has standard deviation `sigma * sqrt(n)`. Once fair value leaves
the window every price clamps to an edge, the book collapses into two giant
levels, and a benchmark measures a pathological case. Measured: sigma 0.5 over
10M events drifts ~2900 ticks and clamps **67% of orders** in a 1000-tick
window — the same run needs ~10,000 ticks (480 KB of price levels), or sigma
reduced to about 0.05. The rule, encoded in `SimConfig`:

```
tick_count > 6 * fair_value_sigma * sqrt(n)
```

Two tests pin this down: one asserts an undersized window clamps heavily, the
other that a window sized by the rule clamps nothing.

**Determinism is per-platform.** The C++ standard specifies `mt19937_64`'s
output exactly, but *not* `normal_distribution` or `exponential_distribution` —
those may differ between libc++ and libstdc++. Same seed gives the same stream
on one toolchain, which is what reproducible benchmarking needs. Cross-language
comparison (the optional differential test against the Python engine) therefore
has to go through a shared order file rather than a shared seed.

Tested: determinism under a fixed seed, divergence under a different one, prices
always inside the range, quantities inside their bounds, event mix matching the
configured rates, exponential offset shape (63.2% of mass below the mean, which
a uniform distribution would not produce), buys below fair value and sells
above, ids unique and increasing, cancels only for previously-emitted limit ids,
never the same id twice, market orders never cancelled, and a 50,000-event
stream through the engine holding both invariants after every submission.


### Milestone 4 — Benchmarks

Two harnesses, both release-build only.

```bash
./build/release/bin/ob_bench      # throughput, Google Benchmark
./build/release/bin/ob_latency    # per-operation latency distribution
```

**Throughput** (Apple M5, release, unpinned). These are reported as a range,
not a single figure, because they are not stable on this machine -- see below:

| Benchmark | Rate |
|---|---|
| Mixed stream (53% add, 42% cancel, 5% market) | **median 20.5 M ops/s**, range 15.3 - 32.8 over 12 runs |
| `add_resting` only | 29.3 M ops/s |
| `remove_order`, hit | 56.8 M ops/s |
| `remove_order`, miss | 359.6 M ops/s |

**The throughput figure has a 2x spread across identical runs**, and the number
also moves with `--benchmark_min_time` (32 M/s at 0.1 s, 16 M/s at 2 s). Same
binary, same seed, same input. The cause is core migration: Apple Silicon mixes
performance and efficiency cores, macOS schedules across them freely, and there
is no `sched_setaffinity` to prevent it. A single quoted throughput number from
this machine would be meaningless; a credible one needs a pinned core on Linux.

**Latency**, 2M measured operations after a 500k warm-up, in nanoseconds:

| Operation | p50 | p90 | p99 | p99.9 | max |
|---|---|---|---|---|---|
| baseline (harness itself) | 0 | 42 | 42 | 42 | 6,833 |
| limit, rested | 42 | 42 | 84 | 791 | 873,784 |
| limit, crossed | 42 | 84 | 167 | 958 | 35,934 |
| market | 42 | 84 | 167 | 958 | 35,643 |
| cancel, hit | 42 | 84 | 84 | 166 | 16,642 |
| cancel, miss | 41 | 42 | 84 | 84 | 9,625 |

Four things these numbers do *not* say, which matter more than the numbers:

- **p50 and p99 sit at the timer floor.** The counter steps in ~42 ns and the
  observed quantiles land on exact multiples (42, 84). The honest statement is
  "p50 is at or below 42 ns", not "p50 is 42 ns". Resolving further needs a
  cycle counter the kernel does not expose to userspace on Apple Silicon.
- **The max is a hash rehash, and it is enormous.** ~870,000 ns, 20,000x the
  median. Adding `orders_.reserve()` drops it to ~30,000 ns — confirmed by
  experiment, then reverted, because Milestone 5 is where it gets fixed with a
  measured before and after.
- **No core pinning.** macOS has no `sched_setaffinity` equivalent, and Apple
  Silicon mixes performance and efficiency cores. Runs that land on an
  efficiency core measure 3-6x slower; the table above is from a quiet machine
  across eight consistent runs, which is a weaker guarantee than pinning.
- **The blended throughput figure depends on the operation mix**, and 13% of
  that mix is cancel-misses at ~360 M/s. Quote it with the mix or not at all.

Design notes:

- **The timer is `cntvct_el0` with an `isb` barrier** on arm64, `rdtsc` with
  `lfence` on x86-64, chosen at compile time. `steady_clock` was measured at
  18 ns per call with 41 ns granularity — a tenth of the operation being
  measured, so unusable. The barrier is required: without it the CPU reorders
  the counter read around the work and short measurements read as zero.
- **The harness measures its own floor**, interleaved one iteration in sixteen,
  so the overhead is visible in the same table rather than assumed to be small.
- **The order stream is generated before the timer starts.** The simulator does
  a normal draw, an exponential draw and two uniforms per call, which would
  otherwise be measured alongside the engine.
- **Google Benchmark's per-operation figures are optimistic.** `BM_CancelMiss`
  reports 2.78 ns against the latency harness's 83 ns for the same call: a tight
  loop repeating one operation keeps the hash table in cache, which a real order
  stream never does. The two harnesses answer different questions and both are
  reported.


### Milestone 5 — Optimizations

Each change is measured before and after. The amortised figure is the one used
for comparison: per-operation percentiles are quantised to ~42 ns by the timer
and cannot resolve a change smaller than that.

#### 5.1-5.2 Object pool and flat hash map

These are one change. They were built in two steps so each could be measured,
and the measurement is the interesting part: the pool alone does nothing.

**The pool.** Orders moved out of `unordered_map<OrderId, Order>` into a
preallocated `vector<Order>` plus a free-list stack of slot indices. The pool
never grows -- a reallocation would move every `Order` and dangle every
`prev`/`next` link in the book -- so a full pool rejects the order instead.

**The index.** `unordered_map<OrderId, uint32_t>` replaced by `OrderIndex`: one
flat array of 16-byte `{OrderId, uint32_t}` entries, linear probing, capacity a
power of two at least twice `max_orders` so the load factor never exceeds 0.5
(~1.5 probes on average). It never grows, so it never rehashes.

Deletion shifts entries backward rather than leaving tombstones. 42% of the
simulated stream is cancels, so tombstones would accumulate and force exactly
the rehashing this change removes.

| | v1 baseline | pool only | pool + `reserve()` | pool + flat index |
|---|---|---|---|---|
| Amortised | 33.7-34.5 ns/op | 34.7 ns/op | 25.9 ns/op | **19.5-20.2 ns/op** |
| Throughput | ~29 M ops/s | ~29 M ops/s | 38.6 M ops/s | **49.4-51.4 M ops/s** |
| limit p99 | 84 ns | 84 ns | 42 ns | 167-208 ns |
| **max** | **957,087 ns** | **844,867 ns** | **15,184 ns** | **20,250 ns** |

**43% fewer nanoseconds per operation end to end**, and the worst case fell
from 957 us to 20 us -- a 47x improvement on the tail, which for an order book
matters more than the mean. The last column depends on `max_orders` being sized
sensibly; see below.

Two things worth being precise about:

**The pool contributed none of the improvement on its own.** In isolation it ran
at 34.7 ns/op against a 33.7-34.5 ns baseline, inside run-to-run noise.
`std::unordered_map` allocates a node per entry regardless of what the entry
contains, so moving the 40-byte `Order` out shrank the allocation from 48 bytes
to 12 but did not remove it: measured, 100,000 orders cost 100,000 mallocs
before and 100,000 after. The pool is an enabling change -- it is what lets the
index store a 4-byte slot number instead of owning the order.

**The per-operation p99 got worse, not better.** 42 ns to ~200 ns. This is a
measurement artefact, not a regression: p99 numbers are quantised to the ~42 ns
timer period, so they can only move in 42 ns steps, and a true value anywhere
near a boundary flips a whole bucket between runs. The amortised figure, which
has no quantization, is the one that reflects the change -- and it improved on
every run. The tail that is large enough to measure reliably (`max`) is
dominated by scheduling, which is why it is still tens of microseconds.

#### Where the 14 ns actually went

Three costs were removed. They were measured separately, because the intuitive
ranking turned out to be wrong -- the one that sounds most impressive turned out
to be worth almost nothing, and a parameter chosen without thinking was worth as
much as the data structure change.

| step | ns/op | delta | removed |
|---|---|---|---|
| v1 | 34.1 | - | - |
| + `index_.reserve()` | 25.9 | **-8.2** | **rehashing** |
| + pool and flat index | 22.7 | **-3.2** | allocation, and part of the pointer chase |
| + `max_orders` right-sized | 19.7 | **-3.0** | L2 spill from an oversized index |

These are the readings as taken at the time. Re-measured later over 8 runs the
final figure is a median of 20.2 ns (19.9-20.9); 19.7 was the best of a small
sample. The deltas between steps are unaffected.

**Rehashing dominated.** libc++ grows at load factor 1.0 and its nodes cache
their own hash, so a rehash does not recompute any key -- it re-buckets and
relinks every node by walking one global intrusive chain through all of them.
Measured peak book depth is 96,845 resting orders, and 957,087 ns / 96,845
nodes is 9.9 ns per node, consistent with an L2-resident dependent chase plus a
bucket write.

This kept recurring rather than happening once, because the simulated book grows
across the whole run (`limit_rate` 10 > `cancel_rate` 8): 17k resting orders at
250k ops, 56k at 1M, 95k at 2M. That is why `reserve()` moved the mean and not
just the tail.

**Allocation was second.** Measured on this machine, steady-state churn of
64-byte nodes at a 100k live working set: 26.6 ns per free+malloc pair, so
~13 ns each. Not every operation allocates, so this is worth less than 13 ns
per operation on average.

**Cache residency was third, and is covered in the next section.** An index
sized 2,000,000 instead of 262,144 costs 3.0 ns -- as much as removing
allocation did.

**What did *not* matter: the pointer chase.** A node-based lookup is two
dependent loads (bucket, then node) where a flat table can answer an existence
check in one, because the id is stored inline in the entry. This is the usual
headline argument for flat containers, so it was measured: over 2M random
lookups, 1.11 ns node-based vs 0.54 ns flat. **0.56 ns.**

Two reasons it is so small here. The working set never misses to DRAM -- 121k
nodes at 64 bytes is 7.8 MB against a 16 MB L2 -- and an out-of-order core
overlaps independent lookups rather than stalling on each. It is also only half
removed: a cancel still does two dependent loads (index entry, then pool slot).
The flat layout is still the right default, and it is what makes the index small
enough to stay cache-resident, which is where the real 3.0 ns came from. But as
a direct effect it was negligible at this depth.

The reason it is so cheap here is that it never misses to DRAM. 96,845 nodes at
64 bytes is 6.2 MB, and this machine's P-core L2 is 16 MB
(`hw.perflevel0.l2cachesize`), so the nodes stay resident. An out-of-order core
also overlaps independent lookups rather than stalling on each one.

So flat layout is the right default, but at this depth it was not what paid.
It would matter on a book ten times deeper, once the nodes spill out of L2.

#### Sizing max_orders is itself worth 3 ns

`max_orders` sets both the pool size and the index capacity (2x, rounded to a
power of two), so picking it carelessly costs real time. Peak resting depth over
the benchmark stream is 121,147 orders. Measured on this machine:

| `max_orders` | index capacity | index size | load factor | ns/op |
|---|---|---|---|---|
| 2,000,000 | 4,194,304 | 67 MB | 0.03 | 22.7 |
| **262,144** | 524,288 | 8 MB | 0.23 | **19.7** |
| 131,072 | 262,144 | 4 MB | 0.46 | 22.6 |

It is a U-curve, not "smaller is better", because two effects oppose each other:

- **Oversized**: collisions are rare, but 121k live entries scattered across
  4.2M slots touch ~15 MB of cache lines, and the 16 MB L2 cannot also hold the
  4.8 MB pool. It spills.
- **Undersized**: everything fits in L2, but load factor reaches 0.46 and probe
  runs lengthen. That hurts more than it sounds, because 42% of the stream is
  cancels and backward-shift deletion has to walk the run. Deletion cost grows
  faster with load factor than lookup cost does.

262,144 is the only setting that gets both: load 0.23 keeps probe runs near 1,
and an 8 MB index plus a 4.8 MB pool still fits in 16 MB of L2. The harness
default is now 262,144, and `argv[1]` overrides it to re-measure the curve.

The amortised figure is also now reproducible: 22.4 / 21.7 / 22.3 ns across three runs at the old 2M sizing, and 19.8 / 20.2 / 19.5 at the right sizing,
against v1 where Google Benchmark showed a coefficient of variation
of 50%. Removing all allocation from the hot path removed most of the variance
with it.

Tests: four for the pool (rejection when full, slot reuse after a cancel, slot
reuse after a full fill, and that a reused slot does not keep the previous
order's `prev`/`next` links -- the last would corrupt the book in a way no other
test would catch) and nine for `OrderIndex`. The important one of those nine is
a differential test: 200,000 random inserts and erases run against
`std::unordered_map`, then every id checked both ways. Backward-shift deletion
is easy to get subtly wrong in a way that only strands an entry under a
specific collision pattern, and only a brute-force comparison finds that.


#### 5.3 Hierarchical bitmap for the best price

When the best-priced level empties, the cached `best_bid_` / `best_ask_` has to
be recomputed. v1 did that by walking the price array one tick at a time until
a non-empty level turned up.

**Measured before building anything.** Instrumenting the scan over the
benchmark stream (2.5M operations, 10,000-tick window):

| | |
|---|---|
| rescans triggered | 50,028 -- **2.00% of operations** |
| mean steps per rescan | 4.01 |
| p50 / p99 / p99.9 | **1** / 41 / 143 steps |
| **max** | **4,961 steps** |
| steps per operation, amortised | **0.080** |

Half of all rescans find a level on their first step, and amortised the scan
costs 0.08 array reads per operation. **There was nothing in the mean to
improve, and this was known before a line was written.**

The worst case was the real problem, and it scales with the price window: the
same stream in a 2,000-tick window maxed at 977 steps, and in the 10,000-tick
window at 4,961 -- half the entire book in one operation.

**The structure.** Three levels. Level 0 is one bit per price level. Each bit of
level 1 marks a non-empty level-0 word, and each bit of the single level-2 word
marks a non-empty level-1 word. For a 10,000-tick window that is 157 + 3 + 1
words, about 1.3 KB.

Best bid is the highest set bit, best ask the lowest -- three loads and three
`countl_zero` / `countr_zero` instructions, each one `clz`/`rbit+clz` on ARM:

```cpp
std::size_t highest() const {
    if (l2_ == 0) return npos;
    const std::size_t w1 = top(l2_);
    const std::size_t w0 = (w1 << 6) + top(l1_[w1]);
    return (w0 << 6) + top(l0_[w0]);
}
```

Maintenance is two hooks: set a bit when a level goes empty -> non-empty, clear
it when it goes non-empty -> empty. A summary bit only drops once the level
below it is completely empty, which is the one place this is easy to get wrong.

**Result.** The same lookup, both implementations, at varying distance to the
nearest non-empty level:

| gap | linear scan | bitmap | ratio |
|---|---|---|---|
| 1 level (p50) | 0.6 ns | 0.44 ns | ~1x |
| 41 levels (p99) | 18.0 ns | 0.50 ns | 36x |
| 143 levels (p99.9) | 60.2 ns | 0.36 ns | 166x |
| 1,000 levels | 279.1 ns | 0.26 ns | 1,061x |
| **4,961 levels (observed max)** | **1,140.4 ns** | **0.25 ns** | **4,537x** |
| 10,000 levels (whole window) | 2,279.6 ns | 0.25 ns | 9,290x |

The bitmap is flat. The linear scan is linear. They meet at the p50 case, which
is why the amortised engine figure did not move: 20.2 / 19.8 / 20.8 ns/op with
the bitmap against 19.8 / 20.2 / 19.5 without it -- the same number within
noise, and arguably a hair worse, since every empty/non-empty transition now
pays a set or clear it did not before.

**So this milestone bought a bounded worst case, not throughput.** For an order
book that is the right trade -- the scan was worst exactly when the book was
most volatile -- but it would be dishonest to quote it as a speedup.

**Capacity.** One level-2 word indexes 64 level-1 words, each indexing 64
level-0 words of 64 bits: 64^3 = 262,144 price levels. Past that, level-1 word
64 would alias word 0 through the `& 63` mask -- defined behaviour, no crash, no
sanitizer report, just tens of thousands of levels going invisible when the
wrong one empties. So the `OrderBook` constructor throws instead. The first version of this was two levels,
capped at 4,096 -- the benchmark window is 10,000, and the test suite caught it
immediately.

**Tests.** Eleven, including the two that matter: a summary bit must not drop
while its word still holds other bits (otherwise those levels become
invisible), and a differential test running 200,000 random set/clear operations
against the brute-force scan this replaced, checking both extremes after every
single one.

### Milestone 6 — ITCH 5.0 and book-building mode

#### 6.1 The decoder

Every offset in [feed/include/feed/itch.hpp](feed/include/feed/itch.hpp) was
read out of the TotalView-ITCH 5.0 specification rather than recalled. The
properties the decoder leans on, quoted:

> "All integer fields are big endian (network byte order) binary encoded
> numbers. Unless otherwise noted, they are unsigned."
> "A field flagged as Price(4) has an implied 4 decimal places. The maximum
> value of price(4) in TotalView ITCH is 200,000.0000"
> "Timestamps are represented as nanoseconds since midnight"

Common header on every message: type at 0, stock locate at 1 (2 bytes),
tracking number at 3 (2), timestamp at 5 (6). Bodies start at offset 11.

| message | type | total |
|---|---|---|
| Stock Directory | `R` | 39 |
| Add Order | `A` | 36 |
| Add Order with MPID | `F` | 40 |
| Order Executed | `E` | 31 |
| Order Executed With Price | `C` | 36 |
| Order Cancel (partial) | `X` | 23 |
| Order Delete | `D` | 19 |
| Order Replace | `U` | 35 |

Eight of roughly twenty message types. The rest are skipped by the stream's
length prefix, so they never need decoding.

**Zero copy.** Each decode reads straight out of the caller's buffer and
returns a small struct of fields. `AddOrder::stock` is a pointer into the
message, not a copy -- one test asserts that by mutating the buffer and
checking the decoded value follows.

**Integers are assembled byte by byte**, not cast. ITCH messages are not
aligned, so `reinterpret_cast` to a `uint32_t*` would be undefined behaviour.
The byte-wise version is well defined and compilers fold it into a single
byte-reverse instruction.

**`expected_length()` is a correctness check, not decoration.** The stream
carries its own 2-byte length prefix, so comparing the two turns an off-by-one
offset into a loud mismatch on the first real file instead of silently wrong
prices. The tests build each message with an independent big-endian writer and
assert the assembled size equals `expected_length()`, so the offsets are
checked from both directions.

Three semantics from the spec that shape the book builder, and are easy to get
backwards:

- **`X` carries shares to DEDUCT**, not a new total. "ITCH subscribers must
  deduct the number of shares stated in the Modify message from the original
  number of shares... the effects are cumulative. When the number of display
  shares for an order reaches zero, the order is dead and should be removed."
- **`U` carries a new TOTAL**, and two reference numbers. The original order is
  removed outright and the new one takes over under the new number.
- **`U` omits side and symbol.** "Firms should retain the side, stock symbol and
  MPID from the original Add Order message." So the builder has to read them off
  the existing order before deleting it.

Fourteen tests, using field values whose every byte differs, so a shifted
offset or a flipped byte order changes the decoded number rather than
coincidentally matching.


#### 6.2 One new engine operation

Book-building needs something matching mode never did: **removing part of an
order**. `E`, `C` and `X` all take some shares off and leave the rest resting,
and `remove_order` was all-or-nothing.

```cpp
Reduction reduce_order(OrderId id, Qty qty);
```

It reports more than success, because two ITCH messages do not carry what the
caller needs:

| field | why it is returned |
|---|---|
| `found` | the id may not be on the book |
| `removed` | clamped to what was there, so a feed asking for too much is visible |
| `price` | `E` carries **no price** -- the trade happened wherever the order rested |
| `side` | `U` carries **no side** -- "retain the side ... from the original Add Order" |
| `emptied` | whether the order died, so the caller knows an order left the book |

One call covers five messages: `E`, `C` and `X` pass the share count, `D` and
`U` pass the maximum.

**`remove_order` now delegates to it.** Removing is reducing by more than can
possibly be there, so there is one copy of the unlink-erase-free-slot sequence
rather than two. The 40 existing book and matching tests cover that path, so
the refactor was checked by tests written before it.

**Partial reduce deliberately does not relink the order.** Only `qty` and the
level total change, so the order holds its place in the queue. That is the real
distinction between `X` and `U`: an exchange lets you shrink for free but makes
you cancel-replace to grow, which costs time priority. Two tests pin it down --
one inspects the list directly, one proves it through matching by checking a
shrunken order is still filled first.

Thirteen tests, including the three ITCH sequences that matter: the normal
`A -> E -> E -> D` lifecycle, a replace that has to recover the side from the
dying order and lands at the back of the queue, and `C` leaving the book in the
same state as `E` while reporting a different price.

Cost: amortised 20.0-21.5 ns/op over five runs, median 20.2, against 19.5-20.2
before. The ranges overlap, so this is at or just inside noise -- but cancels
are 42% of the stream and they now build a five-field result, so a fraction of
a nanosecond is plausible rather than free.


#### 6.3 The book builder

[feed/src/book_builder.cpp](feed/src/book_builder.cpp) applies decoded ITCH
reports to one `OrderBook` per symbol. No matching anywhere: NASDAQ already
decided, so this replays rather than decides.

**Routing is free.** Every ITCH message carries a 2-byte `stock_locate`, so the
locate code indexes straight into a vector of books -- no symbol strings on the
hot path, no id-to-symbol map.

**Books are created lazily, by the symbol's first Add Order.** ITCH never states
a symbol's price range, and the engine needs `base_tick` up front, so the first
price seen centres the window. Only symbols that actually appear cost anything.

**Price scale.** ITCH prices are 1/10000 of a dollar, and the engine indexes
price levels into an array, so the scale decides the memory:

| scale | a $40 window | per symbol |
|---|---|---|
| raw ITCH units | 400,000 levels | ~19 MB |
| **divide by 100 (penny ticks)** | **4,096 levels** | **~200 KB** |

Penny ticks are safe for *display* prices because Reg NMS Rule 612 forbids
sub-penny quotes at or above $1. Execution prices in `C` messages are a
different matter -- midpoint pegs and retail price improvement are deliberately
sub-penny. So the two are handled differently and counted separately:

- a display price (`A`, `F`, `U`) that is not a whole tick is **rejected**,
  because rounding would collapse two distinct prices onto one level
- an execution price (`C`) that is not a whole tick is **counted and applied**

That makes it a prediction rather than an assumption: on a real file,
`display_price_not_a_tick` should be ~0 and `exec_price_not_a_tick` should not
be. Neither has been measured yet -- there is no ITCH file on this machine.

**Every rejection is counted.** `BuilderStats` carries a reason for each way a
message can fail to land: length mismatch, bad side, zero shares, price outside
the window, sub-penny display or execution price, unknown order id, add
rejected, over-reduction. Two of these are deliberately honest about their
limits -- `adds_rejected` cannot separate a duplicate order reference from an
exhausted pool, because the engine does not report which, and a `U` whose
replacement will not fit leaves the book missing an order with no way to undo
the removal that already happened.

**The length prefix does real work.** `apply()` compares the stream's own
2-byte length against `expected_length()` for that type and refuses on
disagreement, because if those two disagree then one of them is wrong and every
offset is suspect. Unknown types are skipped by the prefix, which is why only
eight of roughly twenty message types need layouts at all.

**Tested through the wire format, not the API.** There is no ITCH file here, so
[tests/itch_writer.hpp](tests/itch_writer.hpp) assembles real length-prefixed
ITCH bytes and the tests feed those to `run()`. The writer appends fields in
order while the decoder reads them at offsets, and the two were written
independently -- so an offset wrong in one makes them disagree. It will also
feed the UDP tests in M8.

Twenty-one tests. The ones that matter most are the bad-input ones: a wrong
length prefix followed by a valid message (the stream must recover), a partial
message at the tail (`run()` must leave it unconsumed rather than read past the
buffer), messages for an order that was never added, an execution larger than
the order, and a sub-penny display price. Plus the three sequences that encode
spec semantics: cumulative cancels, a replace recovering the side from the
dying order and landing at the back of the queue, and a non-printable execution
changing the book while reporting no trade.


### Milestone 7 — SPSC ring buffer

Nothing in milestone 6 needed threads: a file waits for you. A UDP socket does
not. If the thread reading the socket is busy, the kernel's receive buffer
fills and packets are **discarded permanently** -- UDP has no retransmission,
so a lost Add Order leaves the book wrong for the rest of the day.

So the pipeline splits in two, and the ring is the handoff:

```
socket -> [thread A: read only] -> ring -> [thread B: decode + book]
```

Thread A does nothing but receive, so it is almost never busy when a packet
arrives. Thread B can stall freely -- an OS pause costs queue space instead of
data.

#### Why lock-free rather than a mutex

A mutex is not as bad as it is usually made out to be: thread B holds it only
while pushing or popping, not while decoding, so the critical section is
nanoseconds. The problem is the tail. **If the OS deschedules B while B holds
the lock, A blocks until B is scheduled again** -- milliseconds, during which
nobody is reading the socket. Lock-free makes that state unreachable: there is
no lock to be asleep holding.

| | average | worst case |
|---|---|---|
| single thread | A blocked for every decode | same |
| mutex queue | nanoseconds | **milliseconds** if B sleeps holding the lock |
| lock-free | nanoseconds | nanoseconds |

Which is the same shape as milestone 5: `unordered_map` was fine on average and
957 us at worst. The average was never the problem.

#### The structure

Single producer, single consumer is the whole trick: **each index has exactly
one writer**, so nothing ever competes for one. No compare-and-swap, no retry
loop, no lock -- just two atomic stores with the right ordering. A
multi-producer queue cannot do this.

Counters climb forever and only the derived index is masked, so `empty`
(`read == write`) and `full` (`write - read == Capacity`) cannot be confused
and no slot is wasted to tell them apart.

Two refinements, both measured below:

- **One release/acquire pair.** The producer fills a slot then stores the index
  with release; the consumer loads it with acquire then reads the slot. That
  pairing is what makes the data visible before the index advertising it.
- **Each side caches its stale view of the other index** and refreshes only
  when the ring looks full or empty, because the other index lives on a cache
  line the other core owns.
- **Each index gets its own cache line.** `sysctl hw.cachelinesize` reports
  **128** here, not the 64 an x86 habit would suggest, and a test checks the
  constant against the machine rather than trusting the number.

#### Validation: the tests prove less than the sanitizer

Thirteen tests cover order, wraparound, a full ring refusing rather than
overwriting, multi-word payloads surviving the handoff, and a deliberately
stalled consumer. **But concurrent tests that merely pass prove very little --
a race is free to not happen.**

So there is a third preset. ThreadSanitizer cannot be combined with
AddressSanitizer, so `tsan` is its own build. All 136 tests pass under it with
zero races.

A clean report from a tool that is not working proves nothing either, so two
checks:

| | result |
|---|---|
| a deliberate unsynchronised counter | TSan reports a data race |
| the ring, every release/acquire downgraded to `relaxed` | **TSan reports a data race in `pop`** |
| the ring as written | **0 races** |

The second line is the one that matters: the memory ordering is load-bearing,
not decoration, and TSan can catch exactly this bug in exactly this code.

#### What it costs

```
throughput:                 ~148 M handoffs/s   (median of 12, range 0.1-400)
one-way handoff latency:    ~78 ns              (amortised, range 70-88)
```

The handoff latency is the honest answer to "does threading make it faster".
**It does not.** A message now crosses between cores, and ~78 ns is roughly
four times the engine's entire ~20 ns per-operation cost. Two threads work on
*different* messages at once, which raises throughput; no single message gets
faster. Throughput is the reason this is still right -- at ~148 M handoffs/s
the ring is about three times faster than the engine can consume, so it is not
the bottleneck.

The per-round median came out at exactly 83.5 ns on every run, which is four
counter steps: quantised and unable to resolve anything. Milestone 4 learned
this; the benchmark prints both columns so the quantisation is visible rather
than mistaken for precision.

#### What the two refinements are actually worth

Same loop, three rings, 12 samples each:

| variant | median | range |
|---|---|---|
| baseline | **~148 M/s** | 0.1 - 400 |
| no cache-line padding | ~118 M/s | 83 - 148 |
| **no cached opposite index** | **~16.3 M/s** | 14.7 - 17.5 |

**The cached index is worth about 9x**, and the tight spread explains why:
16.3 M/s is 61 ns per handoff, which matches the independently measured 78 ns
one-way latency. Without the cache every push reads a line the consumer just
wrote, so **every operation pays a cross-core round trip**. It is slow for a
deterministic reason, so it barely varies.

**The false-sharing claim is not established.** 118 against 148 looks like 20%,
but the unpadded version reached 148 and the baseline dipped to 94. macOS
offers no `sched_setaffinity`, so threads migrate between performance and
efficiency cores mid-run. The padding is still correct -- two cores bouncing one
line is a real effect -- but this machine cannot prove its size.

That 0.1 M baseline sample is kept rather than discarded: with spin-waiting and
no core pinning, the scheduler sometimes puts both threads on one core, and the
spinning consumer then starves the producer it is waiting for. It is a hazard of
measuring this on a laptop, not a property of the ring.


### Milestone 8 — UDP multicast and MoldUDP64

Market data arrives over UDP multicast, which changes the problem. TCP would
need a connection and a separate copy per subscriber -- 100 Mbit/s times
thousands of firms -- and worse, its ordering guarantee means one lost packet
**holds back every packet behind it**. A stale price is worthless, so stalling
the fresh ones to recover a dead one is the wrong trade.

Multicast sends one copy and lets the network duplicate it. The price is that
the sender has no idea who is listening, so it cannot retransmit to you even in
principle. **Detecting loss becomes your job**, and MoldUDP64 is the layer that
makes it possible.

#### 8.1 The protocol

Layout verified against the NASDAQ v1.00 specification and cross-checked with
Wireshark's dissector, which states it in code:

```c
#define MOLDUDP64_SESSION_LEN  10
#define MOLDUDP64_SEQUENCE_LEN  8
#define MOLDUDP64_COUNT_LEN     2
#define MOLDUDP64_HEARTBEAT 0x0000
#define MOLDUDP64_ENDOFSESS 0xFFFF
```

A 20-byte header, then `count` blocks of `[2-byte length][message]`. The length
counts the data only -- so everything past byte 20 is exactly the stream layout
`BookBuilder::run()` already walked in M6. **The framing came for free; what
MoldUDP64 added was the sequence number.**

Four cases, and the overlap one is the easy one to get wrong:

| received | action |
|---|---|
| `S == expected` | deliver all |
| `S > expected` | **count the gap**, resync, deliver all |
| `S + count <= expected` | pure duplicate, deliver nothing |
| `S <= expected < S + count` | skip the already-applied prefix, deliver the rest |

Plus heartbeats, end of session, upstream requests, short packets, truncated
blocks, count mismatches, and a session change restarting the numbering.

**Heartbeats matter more than they look.** If the last packet of a burst is
lost, nothing later ever arrives to expose the hole -- the heartbeat's "next
expected sequence" is the only thing that will tell you.

One real bug caught here: `expected_` began at 0, but MoldUDP64 numbers from 1
and a live listener joins mid-day at whatever is current. Either would have been
reported as a gap of millions on the very first packet. The first sequence seen
is now adopted as the baseline.

#### 8.2 The socket

An RAII socket that owns its descriptor, closes it on destruction, and is
movable but not copyable -- two owners would close the same fd twice.

Three deliberate choices, and the first turned out to be load-bearing:

**`SO_RCVBUF` is read back.** The request is clamped to a system-wide cap with
no error. Measured here, where `kern.ipc.maxsockbuf` is 8 MB:

| requested | granted |
|---|---|
| 8 MB | 8 MB |
| 32 MB | **8 MB, silently** |
| 512 MB | **8 MB, silently** |

Believing the requested figure is how a buffer ends up many times smaller than
intended, discovered later as unexplained loss. A test asserts the clamp.

**The multicast interface is named explicitly**, never `INADDR_ANY`. A machine
has several interfaces, and joining on the wrong one succeeds and then receives
nothing, forever, with no error. That is the classic multicast bug.

**No `kernel_drops()`.** Linux has `SO_RXQ_OVFL`; macOS has no per-socket
equivalent. Rather than invent a number or shell out to `netstat`, the accessor
does not exist, and MoldUDP64 sequence gaps remain the measure of loss -- the
better instrument anyway, since they also catch packets dropped out on the
network before they ever reached this machine.

Both paths were probed before any test relied on them: unicast loopback and
multicast loopback (`239.255.42.99` via `127.0.0.1`) both work here, so the
multicast path is genuinely exercised -- real `IP_ADD_MEMBERSHIP`, real IGMP,
real datagrams -- rather than skipped. `239.255.0.0/16` is administratively
scoped, so the tests cannot spray a real network.

#### 8.3 The pipeline, on two threads

```
receive thread:  reserve a ring slot -> recv() straight into it -> commit
book thread:     peek the slot in place -> MoldUDP64 -> ITCH -> book
```

**The ring gained in-place access on both sides.** `push(const T&)` and
`pop(T&)` copy by value, which is right for a `uint64_t` and wasteful for a
2 KB packet -- and the receive path is the one caller that matters. So:

| producer | consumer |
|---|---|
| `reserve()` -> a writable slot, or null if full | `peek()` -> the next item, or null if empty |
| `commit()` -> publish it | `consume()` -> release it |

`push` and `pop` now delegate to these, so the 13 existing ring tests validated
the refactor. The result is that **the kernel writes into the ring slot and the
book thread reads that same memory** -- one copy from kernel to user space, and
none after it.

That was a design mistake in M7, honestly: the ring was built before its only
real caller existed, and `push`-by-value was the wrong shape for it.

**When the ring is full the socket is still drained.** The receive thread
receives into a scratch buffer and discards, counting `ring_full_drops`. If it
instead stopped reading whenever the consumer fell behind, the two threads
would be coupled again and the kernel buffer would overflow -- which is the
exact failure this design exists to prevent. The receive thread's behaviour must
not depend on the consumer's state.

**Shutdown drains.** `stop()` halts the receive thread and joins it, *then*
sets a flag telling the book thread no more packets can arrive, so the backlog
is finished rather than abandoned. The book thread re-checks the ring after
reading that flag -- without the second look, a packet pushed between the first
check and the flag read would be lost.

**A zero receive timeout is overridden.** A blocking socket would park the
receive thread in `recv()` forever, never noticing the stop flag, and `stop()`
would hang. There is a test that would hang without the override.

**Thread ownership is stated rather than guarded.** The socket and
`HandlerStats` belong to the receive thread; the MoldUDP64 session, the book
builder and the trade list belong to the book thread. The accessors are valid
only once `stop()` has returned. One atomic counter, `packets_received_live()`,
is safe to read while running, so a caller can wait for progress instead of
sleeping and hoping -- which is also what keeps the tests race free.

179 tests pass under ThreadSanitizer with zero races, on a pipeline that is
genuinely two-threaded and genuinely reading from a socket.

#### What this does not test

**There is no real feed.** NASDAQ multicast is not reachable from a laptop, so
the sender is ours: synthetic ITCH from `tests/itch_writer.hpp`, wrapped in
MoldUDP64 packets, sent to a local socket.

That is a real socket, a real `recv`, and real datagrams crossing the kernel.
It also buys something a live feed would not: packets can be **dropped,
duplicated and reordered on purpose**, so the gap detection is proved rather
than hoped for. Three tests do exactly that, and each one checks the loss
surfaces in *both* layers -- a MoldUDP64 gap and then a book rejecting a cancel
for an order it never saw.

What it cannot test: genuine network loss, IGMP against a real switch, and
production burst rates. And macOS offers no `sched_setaffinity`, so the receive
thread cannot be pinned to a core -- the same limitation that made the
false-sharing effect unmeasurable in milestone 7.


### Milestone 9 — against a real NASDAQ day

Everything in milestones 6 to 8 was tested against bytes this project generated
itself, which validates the code against its own assumptions and nothing else.
This milestone points it at `01302019.NASDAQ_ITCH50` -- the real feed for
2019-01-30, taken as a 200 MB prefix that decompresses to 511 MB, since ITCH is
a sequential stream and a prefix of one is a valid truncated stream.

`ob_replay` maps the file and walks it, checking as it goes. The headline:

```
16,650,543 messages in 0.59s  =  28.4 M messages/s, 871 MB/s, 35 ns per message
          (a cold run; warm it is ~68 M messages/s -- see Results)
length prefix vs spec length  =  0 mismatches
crossed books                 =  0
```

#### What that validates

**Every offset we decode is confirmed.** Each message states its length twice
-- once in the stream's 2-byte prefix, once implicitly by its type in our
`expected_length` table. Across 16.65 million real messages they never
disagreed. An off-by-one anywhere in the decoder would have shown up here.

**The book-building logic is right.** A correctly rebuilt book cannot cross:
if the best bid reached the best ask, someone would have traded. The replay
checks `best_bid < best_ask` after **every single message** and it never
failed. That is a far stronger statement than any unit test on synthetic data.

#### What a real trading day actually looks like

| | message | share |
|---|---|---|
| `A` | Add Order | 39.3% |
| `D` | Order Delete | 34.0% |
| `X` | Order Cancel | 6.9% |
| `U` | Order Replace | 6.4% |
| `I` | NOII (auction imbalance) | 6.3% |
| `F` | Add Order with MPID | 4.4% |
| `E` | Order Executed | 0.98% |
| `C` | Executed With Price | **0.02%** |
| | everything else | ~1.9% |

8,714 symbols were named in the day, which is what forced `max_symbols`: a book
costs megabytes of level arrays, and several thousand of them does not fit.

**Cancel-to-execution ratio: 40.9 : 1.** Our own simulator was tuned to 6.4 : 1
and called realistic. It was off by more than six times. Real markets cancel
roughly forty orders for every one that trades. The simulator was left as it is
-- it exists to exercise the engine, not to model the market -- but the
benchmark numbers in milestone 5 are therefore measured against an operation
mix that is not the real one, and that is worth knowing.

#### Two predictions, both wrong, both fixed

**I predicted zero sub-penny display prices.** Reg NMS Rule 612 forbids
sub-penny quotes, so a penny tick should lose nothing. The file reported
**47,636**.

A diagnostic over all 8.36 million display-priced messages found the reason:

```
not a whole penny      53,002   (0.634%)
of those, under $1     53,002   (100.0%)
most expensive         $0.9999
```

**Every single one was under a dollar**, and the dearest was $0.9999 -- exactly
the Rule 612 boundary. The rule applies *at or above* $1; below it, symbols
quote in 1/100 of a cent. I had noted that exception earlier and then forgot it
when making the prediction. The symbols were penny stocks: NVCN, HMNY, MNGA.

**I predicted some sub-penny execution prices**, from midpoint pegs and retail
price improvement. The file reported **zero** -- but `C` messages are 0.02% of
the feed and few of those landed on a watched symbol, so this is an
inconclusive sample rather than a refutation.

#### The fix: tick size and window are per symbol

Both failures were the same mistake -- one fixed setting for every symbol -- so
both got the same fix. From the first price seen for a symbol:

```
scale   = (price >= $1) ? 100 : 1       penny ticks, or raw 1/10000-dollar ticks
window  = 2 * window_fraction * price
ticks   = window / scale, rounded up to a power of two, clamped
base    = price/scale - ticks/2         so the window is centred on it
```

A cheap symbol gets fine ticks over a narrow range; an expensive one coarse
ticks over a wide range. The same array size serves both.

The window fraction was then chosen by measurement rather than taste, counting
adds that fell outside it:

| window | out of window | clamped |
|---|---|---|
| ±25% | 7,907 | 3 |
| ±50% | 2,155 | 2 |
| **±100%** | **496** | **0** |
| ±200% | 304 | 4 |
| ±400% | 201 | 11 |

±100% is the knee: past it the gain is small and symbols start hitting
`max_tick_count`. Result:

| | before | after |
|---|---|---|
| sub-penny display prices rejected | 47,636 | **186** |
| adds outside the window | 7,741 | **496** |

The remaining 186 are almost certainly symbols that opened at or above $1 and
fell below it during the day, so their scale was fixed at pennies before they
began quoting finer. The remaining 496 are extreme movers. A production handler
would re-centre or rescale such a symbol rather than reject; this does not, and
counts them instead.

**The throughput cost turned out to be nil.** The wider window makes the level
arrays several times bigger, so it looked certain to hurt. Measured warm, 8 runs
each: ±25% gives a median of 73.3 M messages/s and ±100% gives 72.9. No
difference.

The level arrays are mostly untouched -- the book only works near the touch --
and untouched pages never reach the cache. Array size does not matter; the
working set does.

What it does cost is memory: peak resident for 64 watched symbols was 906 MB, of
which 511 MB is the mapped file.

#### What is still untested

The replay covers the pre-open and the open, not the whole session. Nothing here
exercises the UDP path against real traffic -- the file is read from disk, and
the socket path is still only tested over loopback against our own publisher.
And per-symbol latency through the live pipeline is still unmeasured; the 35 ns
per message above is amortised over the whole replay, not a distribution.


## Platform notes

Measured on an Apple M5, macOS. Everything below is something that caught this
project out rather than general advice.

- **Host CPU flag.** On x86 it is `-march=native`; on ARM it must be
  `-mcpu=native`, because only `-mcpu` selects the CPU *core* and therefore the
  instruction scheduling model. `-march=native` is accepted on Apple Silicon but
  leaves the compiler targeting `apple-m1` rather than the actual core.

- **Cache line is 128 bytes, not 64.** `sysctl hw.cachelinesize` reports 128 on
  Apple Silicon against 64 on x86. The ring buffer pads its indices by 128, and
  a test reads the real value and checks the constant against it rather than
  trusting the number. `std::hardware_destructive_interference_size` would be
  the standard way to ask, but libc++ does not provide it.

- **No core pinning.** Darwin has no `sched_setaffinity`, so threads migrate
  between performance and efficiency cores mid-run. The consequences are real
  and are recorded where they bite: Google Benchmark's throughput showed a
  coefficient of variation near 50%, the ring buffer's false-sharing effect
  could not be measured at all, and roughly one replay run in ten lands in a
  mode about half as fast as the rest. Any tail-latency claim from this machine
  is weaker than the same claim from a pinned Linux core.

- **The counter is a fixed-frequency timer, not a cycle counter.** `cntvct_el0`
  on ARM, `rdtsc` on x86. Measured here it steps every ~42 ns, which is why
  per-operation percentiles cannot resolve a 20 ns operation and the benchmarks
  report an amortised figure alongside them.

- **`SO_RCVBUF` is clamped silently.** `kern.ipc.maxsockbuf` is 8 MB here, and a
  request above it is granted as 8 MB with no error. The receiver always reads
  the value back and reports what it actually got.

- **Milestones 7 and 8 did not need Linux.** An earlier version of this file
  predicted they would, on the grounds that `recvmmsg` and several socket
  options are Linux-only. In the event `recvmmsg` was never needed -- messages
  are batched inside each MoldUDP64 datagram, so one `recv` already collects
  dozens -- and multicast over loopback works on macOS. The prediction was
  wrong and the work was done natively.

## References

- [NASDAQ TotalView-ITCH 5.0 specification](https://nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/NQTVITCHspecification.pdf)
- [MoldUDP64 specification](https://m.nasdaqtrader.com/content/technicalsupport/specifications/dataproducts/moldudp64.pdf)
- [Wireshark's MoldUDP64 dissector](https://gitea.osmocom.org/osmith/wireshark/src/branch/master/epan/dissectors/packet-moldudp64.c) — used to cross-check the packet layout, since it states the offsets in code
- ITCH day files: `emi.nasdaq.com/ITCH/Nasdaq ITCH/` — about 4.7 GB compressed each
- Reg NMS Rule 612 (the sub-penny rule) — the regulation this project got wrong and then measured
