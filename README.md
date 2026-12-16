# FastBook

Limit order book in C++20, built as the core of a NASDAQ TotalView-ITCH 5.0 feed handler: read
the binary feed, rebuild the order book per instrument (market-by-order), supports best bid/ask and
market depth.

## Progress

Work in progress.

| Step | What | State |
|------|------|-------|
| F0 | CMake, CI, GoogleTest | done |
| F1 | Order book: support operations with orders | done |
| F2 | ITCH 5.0 binary parser | done |
| F3 | Replay of a day to benchmark | done |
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

Datasets from <https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/>:
`01302019.NASDAQ_ITCH50.gz` (2019-01-30) and `S121825-v50.txt.gz` (2025-12-18).

Machine: Intel Core i7-1165G7, WSL2 (kernel 5.10.16.3), GCC 13.3.0, `-O2 -DNDEBUG`.

Run one pass at a time when reading from a pipe:

```bash
taskset -c 4 zcat data/S121825-v50.txt.gz | taskset -c 2 ./build/release/bench/fastbook_replay /dev/stdin --pass throughput
```

```bash
taskset -c 4 zcat data/S121825-v50.txt.gz | taskset -c 2 ./build/release/bench/fastbook_replay /dev/stdin --pass latency
```

### Method

- Throughput: one `itch::parse` call per 64 MB chunk. Only these calls are timed.
- Latency: one `parse` call per frame, timed with the TSC, for the message types that change book. Others already will be dropped, so there are cheap enough.
- Current results on WSL2, later will benchmark on native Linux.

### Results

Full day, median of 5 runs (min to max in brackets), commit [`7558d94`](https://github.com/zhandosayupov/FastBook/commit/7558d94). Raw logs are in [docs/results](docs/results).

| | 2025-12-18 | 2019-01-30 |
|---|---|---|
| Frames | 875,281,262 | 368,366,634 |
| Throughput, M messages/s | 2.2 (2.0 to 2.2) | 2.6 (2.6 to 2.7) |
| Mean per frame, ns | 447.8 (447.1 to 491.7) | 383.3 (377.2 to 384.3) |
| Latency p50, ns | 406 (404 to 415) | 354 (350 to 359) |
| Latency p99, ns | 1609 (1585 to 1702) | 1355 (1334 to 1388) |
| Latency p99.9, ns | 4576 (4454 to 5454) | 4190 (4155 to 4502) |
| Latency max, ms | 32.5 (30.8 to 33.3) | 33.9 (33.0 to 37.5) |
