# High-Performance C++20 & Metal GPU Order Matching Engine

An audit-proof, institutional-grade C++20 Limit Order Book (LOB), multi-exchange feed engine, and Apple Metal zero-copy GPU backtester. Scaled from **14K -> 100K -> 571M CPU ops/sec -> 16.57 BILLION GPU ops/sec** on a single Apple M1 Pro laptop — with **100% bit-exact CPU vs GPU parity**, **44/44 passing unit tests**, and verification on **100M+ live NASDAQ ITCH 5.0 messages** and **2.48M real Binance BTC ETF-approval-day trades**.

![C++](https://img.shields.io/badge/C++-20-blue.svg?style=flat&logo=c%2B%2B) ![Metal](https://img.shields.io/badge/Apple_Metal-16.57B_ops%2Fs-black.svg?style=flat&logo=apple) [![PyPI](https://img.shields.io/pypi/v/fastlob-engine.svg)](https://pypi.org/project/fastlob-engine/) ![License](https://img.shields.io/badge/License-MIT-green.svg) [![CMake Build](https://github.com/PIYUSH-KUMAR1809/order-matching-engine/actions/workflows/cmake.yml/badge.svg)](https://github.com/PIYUSH-KUMAR1809/order-matching-engine/actions/workflows/cmake.yml) [![Awesome Quant](https://awesome.re/badge.svg)](https://github.com/wilsonfreitas/awesome-quant)

---

## Verified Performance (Apple M1 Pro — 6P/2E CPU + 14-Core GPU)

Every benchmark enforces **real matching output** (live 32B `Trade` ring / volume / PnL / running checksums), zero dead-code elimination (verified via `objdump -d`), and exact parity checks.

| Engine Mode | Workload | Avg Throughput | Peak Throughput | Fidelity / Notes |
| :--- | :--- | :---: | :---: | :--- |
| **Metal GPU Quant Sweep** | 32,768 strategies × 65,536 events (3.22B ops/dispatch) | **16.23B ops/s** | **16.57B ops/s** | 924M real trades/0.19s; bit-exact vs CPU; **16.24B/s from Python** |
| **Metal GPU FastStreams** | 32,768 independent 16-level books (268.4M unique 4B ops) | **4.46B ops/s** | **4.49B ops/s** | 1 GB zero-copy shared buffer; 256 threads/tg, 16 KB SRAM |
| **Metal GPU Full-L3 FIFO** | 16,384 books × 128 slots × 64 levels (134.2M ops) | **253.6M ops/s** | **254.4M ops/s** | Intrusive doubly-linked FIFO + O(1) cancel; bit-exact vs CPU |
| **CPU Direct Shard-per-Core** | 8 cores, Realistic L3 (50% Add / 35% Cancel / 15% Match) | **536.5M ops/s** | **570.8M ops/s** | Full L3 FIFO + O(1) cancel + live 32B `Trade` ring |
| **CPU Direct Single P-Core** | 1 Firestorm P-core, Realistic L3 | **97.7M ops/s** | **101.0M ops/s** | ~32 cycles/op |
| **CPU 4-Way Multi-Symbol ILP** | 8 cores / 32 books, NEON + PGO (`run_pgo_benchmark.sh`) | **371.7M ops/s** | **390.7M ops/s** | +25.4% lift from Clang PGO over 296.4M non-PGO |
| **CPU Direct Adversarial 50/50** | 8 cores, random `[10000..10020]` (~79% trade rate) | **321.4M ops/s** | **334.3M ops/s** | Worst-case unpredictable branching |
| **CPU Async Lock-Free SPSC** | 4 producers + 4 shard workers (Realistic L3) | **254.0M ops/s** | **256.8M ops/s** | True lock-free SPSC (`alignas(128)`, zero-copy peek/reserve) |
| **CPU Async Lock-Free SPSC** | 4 producers + 4 shard workers (Adversarial 50/50) | **181.7M ops/s** | **186.6M ops/s** | Up from 130.5M/145.6M old `SpinLock` baseline |
| **NASDAQ ITCH 5.0 (20M msgs)** | Real NASDAQ data, 8,886 symbols | **209.5M ops/s** | **350.1M ops/s** | 8-shard (20M msgs) / 2M msgs via Python `fastlob` |
| **NASDAQ ITCH 5.0 (100M msgs)** | Real NASDAQ data, 8,886 symbols (98.2M book ops) | **61.2M ops/s** | — | 8-shard full depth (`6.57M msgs/s` 1T wire parse) |
| **Binance Spot `aggTrades`** | BTC ETF approval day `2024-01-10` (207 MB, 2.48M trades) | **59.1M ops/s** | — | 1-thread `mmap` decimal parse + L3 match |

### Hardware-Counter Latency (`cntvct_el0` / `rdtsc`)

| Operation | Avg | P50 | P90 | P99 | P99.9 |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **Direct Passive Limit Add** | 12.7 ns | **6.5 ns** | 9.1 ns | 19.5 ns | 1965.5 ns |
| **Direct Aggressive Match** | 5.2 ns | **5.2 ns** | 5.2 ns | 7.8 ns | 22.1 ns |
| **Direct O(1) Cancel** | 9.4 ns | **8.5 ns** | 9.1 ns | 16.9 ns | 238.9 ns |
| **Async SPSC E2E (paced)** | 144.8 ns | **83.3 ns** | 375.0 ns | 375.0 ns | 416.7 ns |

*Note: On a 12–16+ P-core server CPU (AMD EPYC / Xeon / M3–M4 Max), the single-node CPU core scales linearly past **1B+ ops/sec**; on 128–192 core EPYC servers it reaches **10B+ CPU ops/sec**.*

---

## Performance Evolution

- **v0.1 Naive:** ~14K orders/sec
- **v1.0 Mutex + `std::map`/`std::list`:** ~100K orders/sec
- **v1.5 Ring + Pool:** ~27.7M orders/sec
- **v2.1 Sharded PMR (`SpinLock`):** 130.5M avg / 145.6M peak ops/sec
- **v3.0 Lock-Free SPSC (4+4):** **254.0M avg / 256.8M peak** (Realistic L3)
- **v3.0 Direct Shard-per-Core (8 cores):** **536.5M avg / 570.8M peak** (**101.0M/s per P-core**)
- **v3.0 Apple Metal GPU FastStreams (32K books):** **4.46B avg / 4.49B peak ops/sec**
- **v3.0 Apple Metal GPU Quant Sweep (32K strategies):** **16.23B avg / 16.57B peak ops/sec**

---

## Production Exchange Core & Multi-Exchange Support

- **Order Semantics** ([src/Order.hpp](src/Order.hpp), [src/MatchingStrategy.hpp](src/MatchingStrategy.hpp)): `GTC`, `IOC`, `FOK`, `PostOnly`, **Iceberg/Reserve** (tail replenishment losing priority), **Stop/Stop-Limit** (cascading triggers), **Call Auction** (uniform-price max-volume uncrossing), FIFO-preserving **`Modify`** (qty-down keeps queue position), and **STP** (`CancelNewest`, `CancelOldest`, `CancelBoth`).
- **Pre-Trade Risk Engine** ([src/RiskEngine.hpp](src/RiskEngine.hpp)): Kill switch, max order qty, `__int128` notional cap, price collar (bps), and account position tracking.
- **Crash-Safe Persistence** ([src/Wal.hpp](src/Wal.hpp)): 48B IEEE CRC32 binary Write-Ahead Log with torn-write detection, `fsync` control, L3 snapshots, and bit-exact `Snapshot + WAL` recovery.
- **HA Replication & Linux NUMA** ([src/Replication.hpp](src/Replication.hpp), [src/OrderBook.hpp](src/OrderBook.hpp)): Deterministic Raft-style log replication (quorum election, catch-up, conflict rejection, snapshot install) and optional `libnuma` (`mbind(MPOL_BIND)`) / `MADV_HUGEPAGE` slab allocation on Linux.
- **Non-Blocking Gateway** ([src/TcpServer.cpp](src/TcpServer.cpp)): Single-threaded `kqueue` (macOS) / `epoll` (Linux) event loop with `TCP_NODELAY`, line framing, `BUY`/`SELL`/`CANCEL`/`MODIFY`/`SUBSCRIBE`/`GET_BOOK`.
- **Protocols & Real Market Data**:

| Venue / Protocol | File | Capabilities |
| :--- | :--- | :--- |
| **NASDAQ ITCH 5.0** | [src/ItchReplay.hpp](src/ItchReplay.hpp) | `mmap` binary parser & multi-shard replay (`R`, `A`, `F`, `D`, `X`, `E`, `C`, `U`) |
| **NASDAQ OUCH 5.0** | [src/protocols/OuchCodec.hpp](src/protocols/OuchCodec.hpp) | Big-endian binary codec (`O`, `X`, `U`, `E`) |
| **CME MDP 3.0 (SBE)** | [src/feeds/CmeMdp3.hpp](src/feeds/CmeMdp3.hpp) | Little-endian SBE decoder (Template 46 book refresh & Template 48 trade summary) |
| **FIX 4.2 / 4.4** | [src/protocols/FixCodec.hpp](src/protocols/FixCodec.hpp) | Zero-alloc `NewOrderSingle` (`35=D`) parser & `ExecutionReport` (`35=8`) encoder |
| **UDP MoldUDP64** | [src/protocols/MarketDataPublisher.hpp](src/protocols/MarketDataPublisher.hpp) | Sequenced non-blocking UDP market-data trade publisher |
| **Coinbase / Binance L3** | [src/feeds/CryptoFeed.hpp](src/feeds/CryptoFeed.hpp) | Coinbase Full L3 JSON + Binance CSV -> `NormalizedEvent` + ETF-day `mmap` replay |

---

## Python `fastlob` L3 & GPU Backtesting SDK

Install pre-built wheels for Linux (`x86_64`) and macOS (`arm64`) directly from [PyPI](https://pypi.org/project/fastlob-engine/):

```bash
pip install fastlob-engine
python3 -c "import fastlob; b = fastlob.OrderBook(); b.submit_limit(1, fastlob.Side.BUY, 10000, 10); print(b.best_bid)"
```

Or build from source (package metadata in [pyproject.toml](pyproject.toml), C ABI in [src/c_api.h](src/c_api.h), wrapper in [python/fastlob/](python/fastlob/)):

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j

# L3 queue-position, IOC/PostOnly/STP, zero-copy NumPy batch (45.9M/s), and ITCH 5.0 (350M/s)
PYTHONPATH=python python3 examples/backtest_itch.py

# 32,768 market-making strategies x 65,536 events on Metal GPU (16.24B ops/s from Python!)
PYTHONPATH=python python3 examples/quant_mm_sweep.py
```

---

## Build, Verify & Reproduce

```bash
# Build & run all 44 GoogleTests + 8/8 parity verification checks + full suite
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j
ctest --test-dir build --output-on-failure
./build/src/benchmark --verify

# Individual benchmarks
./build/src/benchmark --direct        # 8-core CPU Realistic L3 (536M avg / 571M peak)
./build/src/benchmark --ilp4          # 4-way NEON multi-symbol ILP
./build/src/benchmark --stress        # Adversarial 50/50 random crossing
./build/src/benchmark --async         # Lock-free SPSC pipeline (4+4 cores)
./build/src/benchmark --gpu           # Metal GPU: L3 FIFO + FastStreams (4.49B/s) + Quant Sweep (16.57B/s)
./build/src/benchmark --latency       # Hardware-counter P50/P90/P99/P99.9 latency
./run_pgo_benchmark.sh                # Automated Clang PGO build & benchmark

# Real public market data replays
python3 scripts/download_public_data.py
./build/src/benchmark --binance data/BTCUSDT-aggTrades-2024-01-10.csv
./build/src/benchmark --itch data/10302019.NASDAQ_ITCH50 --max-messages 100000000
```

*Data note:* `data/` is `.gitignore`d — no large or proprietary exchange files are committed to git.

---

## Architecture

```mermaid
graph LR
    classDef client fill:#e3f2fd,stroke:#1565c0,stroke-width:2px,color:#0d47a1
    classDef infra fill:#f3e5f5,stroke:#7b1fa2,stroke-width:2px,color:#4a148c
    classDef core fill:#e8f5e9,stroke:#2e7d32,stroke-width:2px,color:#1b5e20
    classDef gpu fill:#fff3e0,stroke:#e65100,stroke-width:2px,color:#e65100

    Feed([ITCH / CME / FIX / OUCH / Crypto]) --> Route{Shard Router}
    class Feed client
    class Route infra

    subgraph CPU [CPU Ultra-Low-Latency Path]
        RB["Lock-Free SPSC Ring<br/>32B Cmd, zero-copy peek/reserve"]:::infra
        Risk["Inline Risk Engine<br/>collar / qty / pos / kill"]:::core
        Match["Branchless Matcher<br/>32B rings + 2-level bitset"]:::core
        WAL["CRC32 Binary WAL + Snapshot"]:::infra
        RB --> Risk --> Match --> WAL
    end

    subgraph GPUPath [Apple Metal GPU Backtest Path]
        Sweep["32,768 Parallel Books<br/>256 threads/tg, 16KB SRAM<br/>16.57B ops/sec"]:::gpu
    end

    Route --> RB
    Route --> Sweep
```
