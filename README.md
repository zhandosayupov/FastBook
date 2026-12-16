# FastBook

A limit order book in C++20, built as the core of a NASDAQ TotalView-ITCH 5.0 feed handler: read
the binary feed, rebuild the order book per instrument (market-by-order), serve best bid/ask and
market depth.

## Progress

Work in progress.

| Step | What | State |
|------|------|-------|
| F0 | CMake, CI, GoogleTest | done |
| F1 | Order book: support operations with orders | done |
| F2 | ITCH 5.0 binary parser | done |
| F3 | Replay of a day to benchmark | in progress: tool done, results partial |
| F4 | Differential check on a full day, optimizations | not started |
| F5 | Lock-free SPSC queue, two-thread pipeline | not started |

## Build and test

Requirements: CMake 3.20+, Ninja, a C++20 compiler, Google Test, Google Benchmark. Developed and tested with GCC 13.3 on
Ubuntu 24.04.

```bash
cmake --preset release && cmake --build --preset release && ctest --preset release
```

Other presets: `debug`, `asan` (ASan + UBSan), `tsan`

## Benchmarks

`fastbook_replay` (x86-64 Linux only) replays a recorded ITCH 5.0 day into the order books, one
thread, all symbols.

Datasets from <https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/>, not stored in the repository:
`01302019.NASDAQ_ITCH50.gz` (2019-01-30) and `S121825-v50.txt.gz` (2025-12-18).

Machine: Intel Core i7-1165G7, WSL2 (kernel 5.10.16.3), GCC 13.3.0, `-O3 -DNDEBUG`.

Run one pass at a time when reading from a pipe:

```bash
taskset -c 4 zcat data/S121825-v50.txt.gz | taskset -c 2 ./build/release/bench/fastbook_replay /dev/stdin --pass throughput
```

```bash
taskset -c 4 zcat data/S121825-v50.txt.gz | taskset -c 2 ./build/release/bench/fastbook_replay /dev/stdin --pass latency
```

With an uncompressed file, `--pass both` (the default) works too.

### Method

- Throughput: one `itch::parse` call per 64 MB chunk. Only these calls are timed (decode and book
  update), not reading or decompression.
- Latency: one `parse` call per frame, timed with the TSC, for the message types that change the
  book (A F E C X D U). The first 1M timed messages are dropped. The cost of an empty timer pair is
  printed and not subtracted. Above 8192 ticks, percentiles are bucket upper bounds (up to 12.5%
  high).
- `taskset` pins to a WSL2 virtual CPU; the host scheduler and CPU frequency are not controlled.

### Results

Preliminary: a single run, not a median.

| Dataset | Frames | Throughput | Mean per frame | Book errors |
|---------|--------|------------|----------------|-------------|
| 2025-12-18, full day | 875,281,262 | 1.8 M messages/s | 564.8 ns | 0 |

Full-day latency percentiles and the 2019-01-30 results are not measured yet.
