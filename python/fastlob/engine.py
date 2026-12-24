import ctypes
import os
from enum import IntEnum
from pathlib import Path
from typing import List, Tuple

try:
    import numpy as np

    ENGINE_OP_DTYPE = np.dtype(
        [
            ("id", np.uint32),
            ("price", np.int32),
            ("quantity", np.uint32),
            ("side", np.uint8),
            ("kind", np.uint8),
            ("pad", np.uint16),
        ],
        align=False,
    )
    GPU_OP_DTYPE = np.dtype(
        [
            ("priceTick", np.uint16),
            ("quantity", np.uint16),
            ("slot", np.uint8),
            ("side", np.uint8),
            ("kind", np.uint8),
            ("flags", np.uint8),
        ],
        align=False,
    )
    GPU_STRATEGY_DTYPE = np.dtype(
        [
            ("halfSpreadTicks", np.uint8),
            ("skewTicks", np.uint8),
            ("quoteQty", np.uint16),
        ],
        align=False,
    )
    GPU_SWEEP_RESULT_DTYPE = np.dtype(
        [
            ("trades", np.uint64),
            ("volume", np.uint64),
            ("pnlTicks", np.int64),
            ("netPosition", np.int32),
            ("checksum", np.uint32),
        ],
        align=False,
    )
except ImportError:
    np = None
    ENGINE_OP_DTYPE = None
    GPU_OP_DTYPE = None
    GPU_STRATEGY_DTYPE = None
    GPU_SWEEP_RESULT_DTYPE = None

class Side(IntEnum):
    BUY = 0
    SELL = 1

class TIF(IntEnum):
    GTC = 0
    IOC = 1
    FOK = 2
    POST_ONLY = 3

class STP(IntEnum):
    NONE = 0
    CANCEL_NEWEST = 1
    CANCEL_OLDEST = 2
    CANCEL_BOTH = 3

class _FastLobTrade(ctypes.Structure):
    _fields_ = [
        ("maker_id", ctypes.c_uint64),
        ("taker_id", ctypes.c_uint64),
        ("price", ctypes.c_int64),
        ("quantity", ctypes.c_uint32),
        ("symbol_id", ctypes.c_int32),
    ]

def _load_library() -> ctypes.CDLL:
    env_path = os.environ.get("FASTLOB_LIB")
    if env_path:
        return ctypes.CDLL(env_path)

    pkg_dir = Path(__file__).resolve().parent
    root = Path(__file__).resolve().parents[2]
    candidates = [
        pkg_dir / "libfastlob.dylib",
        pkg_dir / "libfastlob.so",
        root / "build" / "src" / "libfastlob.dylib",
        root / "build" / "src" / "libfastlob.so",
    ]
    for path in candidates:
        if path.exists():
            return ctypes.CDLL(str(path))
    raise FileNotFoundError(
        "libfastlob not found. Build with CMake or set FASTLOB_LIB."
    )

_LIB = _load_library()
_LIB.fastlob_create.argtypes = [ctypes.c_int64]
_LIB.fastlob_create.restype = ctypes.c_void_p
_LIB.fastlob_destroy.argtypes = [ctypes.c_void_p]
_LIB.fastlob_destroy.restype = None
_LIB.fastlob_reset.argtypes = [ctypes.c_void_p]
_LIB.fastlob_reset.restype = None
_LIB.fastlob_submit_limit.argtypes = [
    ctypes.c_void_p,
    ctypes.c_uint64,
    ctypes.c_uint8,
    ctypes.c_int64,
    ctypes.c_uint32,
    ctypes.c_uint32,
    ctypes.c_uint8,
    ctypes.c_uint8,
    ctypes.POINTER(_FastLobTrade),
    ctypes.c_size_t,
]
_LIB.fastlob_submit_limit.restype = ctypes.c_size_t
_LIB.fastlob_cancel.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
_LIB.fastlob_cancel.restype = None
_LIB.fastlob_reduce.argtypes = [
    ctypes.c_void_p,
    ctypes.c_uint64,
    ctypes.c_uint32,
]
_LIB.fastlob_reduce.restype = None
_LIB.fastlob_modify.argtypes = [
    ctypes.c_void_p,
    ctypes.c_uint64,
    ctypes.c_int64,
    ctypes.c_uint32,
    ctypes.POINTER(_FastLobTrade),
    ctypes.c_size_t,
]
_LIB.fastlob_modify.restype = ctypes.c_size_t
_LIB.fastlob_best_bid.argtypes = [ctypes.c_void_p]
_LIB.fastlob_best_bid.restype = ctypes.c_int64
_LIB.fastlob_best_ask.argtypes = [ctypes.c_void_p]
_LIB.fastlob_best_ask.restype = ctypes.c_int64
_LIB.fastlob_queue_ahead.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
_LIB.fastlob_queue_ahead.restype = ctypes.c_uint64
_LIB.fastlob_submit_batch.argtypes = [
    ctypes.c_void_p,
    ctypes.c_void_p,
    ctypes.c_size_t,
    ctypes.c_int32,
    ctypes.POINTER(ctypes.c_uint64),
    ctypes.POINTER(ctypes.c_uint64),
]
_LIB.fastlob_submit_batch.restype = None
_LIB.fastlob_replay_itch_summary.argtypes = [
    ctypes.c_char_p,
    ctypes.c_uint64,
    ctypes.POINTER(ctypes.c_uint64),
    ctypes.POINTER(ctypes.c_double),
]
_LIB.fastlob_replay_itch_summary.restype = ctypes.c_int
_LIB.fastlob_gpu_available.argtypes = []
_LIB.fastlob_gpu_available.restype = ctypes.c_int
_LIB.fastlob_gpu_execute_batch.argtypes = [
    ctypes.c_void_p,
    ctypes.c_uint32,
    ctypes.c_uint32,
    ctypes.c_uint32,
    ctypes.POINTER(ctypes.c_uint64),
    ctypes.POINTER(ctypes.c_uint64),
    ctypes.POINTER(ctypes.c_uint64),
    ctypes.POINTER(ctypes.c_double),
]
_LIB.fastlob_gpu_execute_batch.restype = ctypes.c_int
_LIB.fastlob_gpu_quant_sweep.argtypes = [
    ctypes.POINTER(ctypes.c_uint32),
    ctypes.c_uint32,
    ctypes.c_void_p,
    ctypes.c_uint32,
    ctypes.c_uint32,
    ctypes.c_void_p,
    ctypes.POINTER(ctypes.c_uint64),
    ctypes.POINTER(ctypes.c_uint64),
    ctypes.POINTER(ctypes.c_uint64),
    ctypes.POINTER(ctypes.c_double),
]
_LIB.fastlob_gpu_quant_sweep.restype = ctypes.c_int

class OrderBook:
    def __init__(self, base_price: int = 0) -> None:
        self._handle = _LIB.fastlob_create(base_price)
        if not self._handle:
            raise RuntimeError("Failed to create FastLob OrderBook")

    def __del__(self) -> None:
        handle = getattr(self, "_handle", None)
        if handle:
            _LIB.fastlob_destroy(handle)
            self._handle = None

    def reset(self) -> None:
        _LIB.fastlob_reset(self._handle)

    def submit_limit(
        self,
        order_id: int,
        side: Side,
        price: int,
        qty: int,
        account_id: int = 0,
        tif: TIF = TIF.GTC,
        stp: STP = STP.NONE,
        max_trades: int = 256,
    ) -> List[Tuple[int, int, int, int]]:
        buf = (_FastLobTrade * max_trades)()
        n = _LIB.fastlob_submit_limit(
            self._handle,
            order_id,
            int(side),
            price,
            qty,
            account_id,
            int(tif),
            int(stp),
            buf,
            max_trades,
        )
        return [
            (buf[i].maker_id, buf[i].taker_id, buf[i].price, buf[i].quantity)
            for i in range(min(n, max_trades))
        ]

    def cancel(self, order_id: int) -> None:
        _LIB.fastlob_cancel(self._handle, order_id)

    def reduce(self, order_id: int, cancel_qty: int) -> None:
        _LIB.fastlob_reduce(self._handle, order_id, cancel_qty)

    def modify(
        self,
        order_id: int,
        new_price: int,
        new_qty: int,
        max_trades: int = 256,
    ) -> List[Tuple[int, int, int, int]]:
        buf = (_FastLobTrade * max_trades)()
        n = _LIB.fastlob_modify(
            self._handle, order_id, new_price, new_qty, buf, max_trades
        )
        return [
            (buf[i].maker_id, buf[i].taker_id, buf[i].price, buf[i].quantity)
            for i in range(min(n, max_trades))
        ]

    @property
    def best_bid(self) -> int:
        return int(_LIB.fastlob_best_bid(self._handle))

    @property
    def best_ask(self) -> int:
        return int(_LIB.fastlob_best_ask(self._handle))

    def queue_ahead(self, order_id: int) -> int:
        val = int(_LIB.fastlob_queue_ahead(self._handle, order_id))
        return -1 if val == (1 << 64) - 1 else val

    def submit_batch_numpy(self, ops, symbol_id: int = 0) -> Tuple[int, int]:
        if np is None:
            raise RuntimeError("NumPy is required for submit_batch_numpy")
        arr = np.ascontiguousarray(ops, dtype=ENGINE_OP_DTYPE)
        trades = ctypes.c_uint64(0)
        checksum = ctypes.c_uint64(0)
        _LIB.fastlob_submit_batch(
            self._handle,
            arr.ctypes.data,
            arr.shape[0],
            symbol_id,
            ctypes.byref(trades),
            ctypes.byref(checksum),
        )
        return int(trades.value), int(checksum.value)

def replay_itch(path: str, max_messages: int = 2_000_000) -> Tuple[int, float]:
    ops = ctypes.c_uint64(0)
    secs = ctypes.c_double(0.0)
    rc = _LIB.fastlob_replay_itch_summary(
        path.encode("utf-8"),
        max_messages,
        ctypes.byref(ops),
        ctypes.byref(secs),
    )
    if rc != 0:
        raise RuntimeError(f"ITCH replay failed with code {rc}")
    return int(ops.value), float(secs.value)

def gpu_available() -> bool:
    return bool(_LIB.fastlob_gpu_available())

def gpu_execute_batch(
    ops, num_books: int, num_steps: int, passes: int = 1
) -> Tuple[int, int, int, float]:
    if np is None:
        raise RuntimeError("NumPy is required for gpu_execute_batch")
    arr = np.ascontiguousarray(ops, dtype=GPU_OP_DTYPE)
    trades = ctypes.c_uint64(0)
    volume = ctypes.c_uint64(0)
    checksum = ctypes.c_uint64(0)
    secs = ctypes.c_double(0.0)
    rc = _LIB.fastlob_gpu_execute_batch(
        arr.ctypes.data,
        num_books,
        num_steps,
        passes,
        ctypes.byref(trades),
        ctypes.byref(volume),
        ctypes.byref(checksum),
        ctypes.byref(secs),
    )
    if rc != 0:
        raise RuntimeError(f"GPU batch execution failed with code {rc}")
    return int(trades.value), int(volume.value), int(checksum.value), float(secs.value)

def gpu_quant_sweep(feed, params, passes: int = 1):
    if np is None:
        raise RuntimeError("NumPy is required for gpu_quant_sweep")
    feed_arr = np.ascontiguousarray(feed, dtype=np.uint32)
    param_arr = np.ascontiguousarray(params, dtype=GPU_STRATEGY_DTYPE)
    num_books = param_arr.shape[0]
    results = np.zeros(num_books, dtype=GPU_SWEEP_RESULT_DTYPE)
    total_ops = ctypes.c_uint64(0)
    trades = ctypes.c_uint64(0)
    checksum = ctypes.c_uint64(0)
    secs = ctypes.c_double(0.0)
    rc = _LIB.fastlob_gpu_quant_sweep(
        feed_arr.ctypes.data_as(ctypes.POINTER(ctypes.c_uint32)),
        feed_arr.shape[0],
        param_arr.ctypes.data,
        num_books,
        passes,
        results.ctypes.data,
        ctypes.byref(total_ops),
        ctypes.byref(trades),
        ctypes.byref(checksum),
        ctypes.byref(secs),
    )
    if rc != 0:
        raise RuntimeError(f"GPU quant sweep failed with code {rc}")
    return results, int(total_ops.value), int(trades.value), int(checksum.value), float(secs.value)
