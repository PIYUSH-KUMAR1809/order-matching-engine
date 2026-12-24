import numpy as np

from fastlob import GPU_STRATEGY_DTYPE, gpu_available, gpu_quant_sweep

def make_feed(num_steps: int = 65536) -> np.ndarray:
    rng = np.random.default_rng(20240110)
    price = rng.integers(2, 14, size=num_steps, dtype=np.uint32)
    side = rng.integers(0, 2, size=num_steps, dtype=np.uint32)
    kind = (rng.integers(0, 100, size=num_steps) < 25).astype(np.uint32)
    ioc = np.zeros(num_steps, dtype=np.uint32)
    tag = np.arange(num_steps, dtype=np.uint32) & 0x1FF
    qty = rng.integers(5, 60, size=num_steps, dtype=np.uint32)
    return price | (side << 4) | (kind << 5) | (ioc << 6) | (tag << 7) | (qty << 16)

def main() -> None:
    if not gpu_available():
        print("Metal GPU unavailable on this platform.")
        return

    num_books = 32768
    num_steps = 65536
    feed = make_feed(num_steps)

    rng = np.random.default_rng(7)
    params = np.zeros(num_books, dtype=GPU_STRATEGY_DTYPE)
    params["halfSpreadTicks"] = rng.integers(1, 5, size=num_books, dtype=np.uint8)
    params["skewTicks"] = rng.integers(0, 3, size=num_books, dtype=np.uint8)
    params["quoteQty"] = rng.integers(5, 45, size=num_books, dtype=np.uint16)

    gpu_quant_sweep(feed, params, passes=1)

    results, total_ops, total_trades, checksum, secs = gpu_quant_sweep(
        feed, params, passes=1
    )
    print(f"=== GPU Quant Market-Making Sweep ({num_books:,} strategies x {num_steps:,} events) ===")
    print(
        f"Total Order-Book Ops: {total_ops:,} | Time: {secs:.4f}s "
        f"| Throughput: {total_ops / secs / 1e9:.2f}B ops/sec"
    )
    print(f"Total Trades: {total_trades:,} | Checksum: 0x{checksum:x}")

    top_idx = np.argsort(results["pnlTicks"])[::-1][:5]
    print("\nTop 5 Strategy Configs by Mark-to-Market PnL (ticks):")
    for rank, idx in enumerate(top_idx, 1):
        p = params[idx]
        r = results[idx]
        print(
            f"  #{rank}: spread={p['halfSpreadTicks']} skew={p['skewTicks']} "
            f"qty={p['quoteQty']:2d} | pnl={r['pnlTicks']:>10,} "
            f"| trades={r['trades']:>6,} | netPos={r['netPosition']:>7,}"
        )

if __name__ == "__main__":
    main()
