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

I am benchmarking on 2019/01/30 and 2025/18/12.

```bash
taskset -c 4 zcat <gz_file> | taskset -c 2 ./build/release/bench/fastbook_replay /dev/-pass latency | tee <output.txt>
```

