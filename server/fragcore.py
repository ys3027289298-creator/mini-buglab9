"""fragcore —— Python 到 C 碎片段统计核心 (build/libfrag.so) 的 ctypes 绑定。

服务端写入路径、HTTP API 与验收脚本都通过本模块调用同一份经过
tests/test_frag.c / tests/bench_frag.c 验证的 C 实现，避免 Python 侧
另写一套段计数逻辑造成口径分叉。
"""
from __future__ import annotations

import ctypes
import os
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_LIB = REPO_ROOT / "build" / "libfrag.so"


class FragCoreError(RuntimeError):
    pass


class FragRun(ctypes.Structure):
    _fields_ = [("start", ctypes.c_size_t), ("length", ctypes.c_size_t)]


def _ensure_lib_built(lib_path: Path) -> None:
    """默认库缺失时（例如直接 `python3 -m server.app`）自动构建一次。"""
    if lib_path.exists() or os.environ.get("FRAG_NO_AUTOBUILD") == "1":
        return
    if lib_path != DEFAULT_LIB:
        raise FragCoreError(
            f"找不到碎片核心动态库 {lib_path}；请先执行 `make libfrag`。"
        )
    print(f"[fragcore] {lib_path} 不存在，自动执行 make libfrag ...", file=sys.stderr)
    proc = subprocess.run(
        ["make", "libfrag"], cwd=str(REPO_ROOT),
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    if proc.returncode != 0 or not lib_path.exists():
        raise FragCoreError(
            f"自动构建碎片核心失败（make libfrag 退出码 {proc.returncode}）：\n{proc.stdout[-2000:]}"
        )


def load_lib(path: str | os.PathLike | None = None) -> ctypes.CDLL:
    lib_path = Path(path) if path else Path(os.environ.get("FRAG_LIB", DEFAULT_LIB))
    _ensure_lib_built(lib_path)
    if not lib_path.exists():
        raise FragCoreError(
            f"找不到碎片核心动态库 {lib_path}；请先在仓库根目录执行 `make libfrag`。"
        )
    lib = ctypes.CDLL(str(lib_path))

    lib.frag_new.restype = ctypes.c_void_p
    lib.frag_new.argtypes = [ctypes.c_size_t]
    lib.frag_destroy.argtypes = [ctypes.c_void_p]
    lib.frag_reset.argtypes = [ctypes.c_void_p, ctypes.c_int]

    lib.frag_reclaim.restype = ctypes.c_size_t
    lib.frag_reclaim.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t]
    lib.frag_set_used.restype = ctypes.c_int
    lib.frag_set_used.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_size_t]
    lib.frag_alloc_contig.restype = ctypes.c_size_t
    lib.frag_alloc_contig.argtypes = [ctypes.c_void_p, ctypes.c_size_t]

    for name in ("frag_blocks", "frag_free_blocks", "frag_segment_count",
                 "frag_largest_run", "frag_scan_free", "frag_scan_segments",
                 "frag_scan_largest"):
        fn = getattr(lib, name)
        fn.restype = ctypes.c_size_t
        fn.argtypes = [ctypes.c_void_p]

    lib.frag_reclaim_calls.restype = ctypes.c_uint64
    lib.frag_reclaim_calls.argtypes = [ctypes.c_void_p]
    lib.frag_fragmentation_rate.restype = ctypes.c_double
    lib.frag_fragmentation_rate.argtypes = [ctypes.c_void_p]
    lib.frag_run_density.restype = ctypes.c_double
    lib.frag_run_density.argtypes = [ctypes.c_void_p]

    lib.frag_runs.restype = ctypes.c_size_t
    lib.frag_runs.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(FragRun), ctypes.c_size_t
    ]
    return lib


LIB = load_lib()

# ctypes 中 (size_t)-1 的返回值在 64 位下为 2**64-1，统一用 BAD 表示越界/失败。
BAD = ctypes.c_size_t(-1).value


class FragGrid:
    """一个块网格的句柄包装；所有方法都是对 C 核心的薄封装。"""

    def __init__(self, blocks: int, all_free: bool = False):
        if blocks <= 0:
            raise ValueError("blocks must be positive")
        self._h = LIB.frag_new(ctypes.c_size_t(blocks))
        if not self._h:
            raise FragCoreError(f"frag_new({blocks}) returned NULL")
        if all_free:
            LIB.frag_reset(self._h, 1)

    @property
    def handle(self) -> int:
        return self._h

    def close(self) -> None:
        if self._h:
            LIB.frag_destroy(self._h)
            self._h = None  # type: ignore[assignment]

    def __enter__(self) -> "FragGrid":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def reset(self, all_free: bool = False) -> None:
        LIB.frag_reset(self._h, 1 if all_free else 0)

    def reclaim(self, start: int, length: int) -> int:
        """回收 [start, start+length)；返回真正新释放的块数，越界返回 -1。"""
        ret = LIB.frag_reclaim(self._h, ctypes.c_size_t(start), ctypes.c_size_t(length))
        return -1 if ret == BAD else int(ret)

    def set_used(self, start: int, length: int) -> bool:
        return bool(LIB.frag_set_used(self._h, ctypes.c_size_t(start), ctypes.c_size_t(length)))

    def alloc_contig(self, length: int) -> int:
        """first-fit 分配连续块；成功返回起始下标，失败返回 -1。"""
        ret = LIB.frag_alloc_contig(self._h, ctypes.c_size_t(length))
        return -1 if ret == BAD else int(ret)

    def blocks(self) -> int:
        return int(LIB.frag_blocks(self._h))

    def free_blocks(self) -> int:
        return int(LIB.frag_free_blocks(self._h))

    def segments(self) -> int:
        return int(LIB.frag_segment_count(self._h))

    def largest_run(self) -> int:
        return int(LIB.frag_largest_run(self._h))

    def reclaim_calls(self) -> int:
        return int(LIB.frag_reclaim_calls(self._h))

    def fragmentation_rate(self) -> float:
        """段密度 = segments / blocks（前端“碎片率”主口径）。"""
        return float(LIB.frag_fragmentation_rate(self._h))

    def run_density(self) -> float:
        """段/空闲块：8 连块=0.125，8 分散块=1.0。"""
        return float(LIB.frag_run_density(self._h))

    def scan_free(self) -> int:
        return int(LIB.frag_scan_free(self._h))

    def scan_segments(self) -> int:
        return int(LIB.frag_scan_segments(self._h))

    def scan_largest(self) -> int:
        return int(LIB.frag_scan_largest(self._h))

    def runs(self, cap: int | None = None) -> list[tuple[int, int]]:
        total = LIB.frag_runs(self._h, None, 0)
        if total == 0:
            return []
        take = total if cap is None else min(total, cap)
        arr = (FragRun * take)()
        filled = LIB.frag_runs(self._h, arr, take)
        return [(int(arr[i].start), int(arr[i].length)) for i in range(filled)]
