import os
import time
from pathlib import Path

import numpy as np

from fastlob import ENGINE_OP_DTYPE, STP, TIF, OrderBook, Side, replay_itch

def demo_queue_position_and_semantics() -> None:
    print("=== 1. L3 Queue Position & Order Semantics (Python -> C++20) ===")
    book = OrderBook()
    book.submit_limit(1, Side.SELL, 10000, 100, account_id=1)
    book.submit_limit(2, Side.SELL, 10000, 250, account_id=2)
    book.submit_limit(3, Side.SELL, 10000, 50, account_id=3)

    print(f"Best ask: {book.best_ask}")
    print(f"Queue ahead of order #3: {book.queue_ahead(3)} shares")

    book.modify(1, 10000, 40)
    print(f"Queue ahead after order #1 reduced to 40: {book.queue_ahead(3)} shares")

    fills = book.submit_limit(4, Side.BUY, 10000, 10, account_id=9, tif=TIF.POST_ONLY)
    print(f"PostOnly crossing fills: {len(fills)} (expected 0)")

    fills = book.submit_limit(
        5, Side.BUY, 10000, 10, account_id=1, stp=STP.CANCEL_NEWEST
    )
    print(f"STP CancelNewest fills: {len(fills)} (expected 0)")

    fills = book.submit_limit(6, Side.BUY, 10000, 500, account_id=7, tif=TIF.IOC)
    print(f"IOC sweep fills: {fills} | best_bid={book.best_bid} best_ask={book.best_ask}")

def demo_numpy_zero_copy_batch() -> None:
    print("\n=== 2. Zero-Copy NumPy Batch Execution (1,000,000 ops) ===")
    n = 1_000_000
    ops = np.zeros(n, dtype=ENGINE_OP_DTYPE)
    rng = np.random.default_rng(42)
    ops["id"] = np.arange(1, n + 1, dtype=np.uint32) % 200_000 + 1
    ops["price"] = rng.integers(9990, 10011, size=n, dtype=np.int32)
    ops["quantity"] = rng.integers(10, 100, size=n, dtype=np.uint32)
    ops["side"] = rng.integers(0, 2, size=n, dtype=np.uint8)
    ops["kind"] = 0

    book = OrderBook()
    t0 = time.perf_counter()
    trades, checksum = book.submit_batch_numpy(ops)
    dt = time.perf_counter() - t0
    print(
        f"Processed {n:,} ops in {dt:.4f}s -> {n / dt / 1e6:.2f}M ops/s "
        f"| trades={trades:,} | checksum=0x{checksum:x}"
    )

def demo_itch_replay() -> None:
    itch_path = Path("data/10302019.NASDAQ_ITCH50")
    if not itch_path.exists():
        print("\n=== 3. ITCH 5.0 Replay skipped (data file not present) ===")
        return
    print("\n=== 3. NASDAQ ITCH 5.0 Replay from Python (2,000,000 msgs) ===")
    ops, secs = replay_itch(str(itch_path), max_messages=2_000_000)
    if secs > 0:
        print(f"Python call returned: {ops:,} book ops in {secs:.4f}s ({ops / secs / 1e6:.2f}M ops/s)")

if __name__ == "__main__":
    demo_queue_position_and_semantics()
    demo_numpy_zero_copy_batch()
    demo_itch_replay()
