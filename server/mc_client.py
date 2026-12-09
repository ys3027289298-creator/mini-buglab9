"""
mc_client.py — libmemcompact.so 的 ctypes 绑定。

服务端的内存路径通过本模块调用 C 碎片整理引擎（mca_* ABI），
Python 侧不重新实现分配/整理逻辑，保证 80ns 热路径与八条不变量
都由经过 C 测试的同一份核心代码提供。
"""
from __future__ import annotations

import ctypes
import os
from typing import Optional

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_LIB = os.path.join(ROOT, "build", "libmemcompact.so")


class McStats(ctypes.Structure):
    _fields_ = [
        ("abi", ctypes.c_uint32),
        ("nblocks", ctypes.c_uint32),
        ("block_bytes", ctypes.c_uint32),
        ("used_blocks", ctypes.c_uint32),
        ("free_blocks", ctypes.c_uint32),
        ("largest_free_run", ctypes.c_uint32),
        ("free_hole_count", ctypes.c_uint32),
        ("fragmentation_rate", ctypes.c_double),
        ("alloc_attempts", ctypes.c_uint64),
        ("alloc_failures", ctypes.c_uint64),
        ("compaction_count", ctypes.c_uint64),
        ("blocks_moved_total", ctypes.c_uint64),
        ("auto_compact", ctypes.c_int),
    ]


class McCompactReport(ctypes.Structure):
    _fields_ = [
        ("abi", ctypes.c_uint32),
        ("nblocks", ctypes.c_uint32),
        ("used_blocks", ctypes.c_uint32),
        ("free_before", ctypes.c_uint32),
        ("free_after", ctypes.c_uint32),
        ("largest_before", ctypes.c_uint32),
        ("largest_after", ctypes.c_uint32),
        ("holes_before", ctypes.c_uint32),
        ("holes_after", ctypes.c_uint32),
        ("handles_total", ctypes.c_uint32),
        ("handles_relocated", ctypes.c_uint32),
        ("moved_blocks", ctypes.c_uint64),
        ("bytes_moved", ctypes.c_uint64),
        ("duration_ns", ctypes.c_uint64),
        ("frag_before", ctypes.c_double),
        ("frag_after", ctypes.c_double),
        ("free_unchanged", ctypes.c_int),
        ("contiguous_after", ctypes.c_int),
        ("occupied_preserved", ctypes.c_int),
        ("checksum_ok", ctypes.c_int),
        ("ok", ctypes.c_int),
    ]


class LibNotFound(RuntimeError):
    pass


def load_lib(path: Optional[str] = None) -> ctypes.CDLL:
    path = path or os.environ.get("MC_LIB") or DEFAULT_LIB
    if not os.path.exists(path):
        raise LibNotFound(
            f"找不到 {path}；请先在仓库根目录执行 `make lib` 构建 C 核心库。"
        )
    lib = ctypes.CDLL(path)
    lib.mca_version.restype = ctypes.c_char_p
    lib.mca_arena_new.restype = ctypes.c_void_p
    lib.mca_arena_new.argtypes = [ctypes.c_uint32, ctypes.c_uint32]
    lib.mca_arena_delete.argtypes = [ctypes.c_void_p]
    lib.mca_arena_set_auto_compact.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.mca_alloc.restype = ctypes.c_uint64
    lib.mca_alloc.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    lib.mca_alloc_raw.restype = ctypes.c_uint64
    lib.mca_alloc_raw.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    lib.mca_free.restype = ctypes.c_int
    lib.mca_free.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.mca_handle_info.restype = ctypes.c_int
    lib.mca_handle_info.argtypes = [
        ctypes.c_void_p, ctypes.c_uint64,
        ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32),
        ctypes.POINTER(ctypes.c_uint64),
    ]
    lib.mca_handle_data.restype = ctypes.c_void_p
    lib.mca_handle_data.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.mca_handle_store_checksum.restype = ctypes.c_int
    lib.mca_handle_store_checksum.argtypes = [ctypes.c_void_p, ctypes.c_uint64]
    lib.mca_compact.restype = ctypes.c_int
    lib.mca_compact.argtypes = [ctypes.c_void_p, ctypes.POINTER(McCompactReport)]
    lib.mca_stats.restype = ctypes.c_int
    lib.mca_stats.argtypes = [ctypes.c_void_p, ctypes.POINTER(McStats)]
    lib.mca_verify.restype = ctypes.c_int
    lib.mca_verify.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
    lib.mca_used_bitmap.restype = ctypes.c_int
    lib.mca_used_bitmap.argtypes = [
        ctypes.c_void_p, ctypes.POINTER(ctypes.c_uint8), ctypes.c_uint32
    ]
    return lib


class McArena:
    """C mca_arena 的 Python 句柄包装；所有调用方需自行加锁。"""

    def __init__(self, nblocks: int = 1024, block_bytes: int = 16,
                 lib: Optional[ctypes.CDLL] = None, auto_compact: bool = True):
        self.lib = lib or load_lib()
        self.nblocks = int(nblocks)
        self.block_bytes = int(block_bytes)
        self._p = self.lib.mca_arena_new(self.nblocks, self.block_bytes)
        if not self._p:
            raise RuntimeError(f"mca_arena_new({nblocks},{block_bytes}) 返回空")
        self.set_auto_compact(auto_compact)

    def close(self) -> None:
        if getattr(self, "_p", None):
            self.lib.mca_arena_delete(ctypes.c_void_p(self._p))
            self._p = None

    def __enter__(self) -> "McArena":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def set_auto_compact(self, on: bool) -> None:
        self.lib.mca_arena_set_auto_compact(ctypes.c_void_p(self._p), 1 if on else 0)

    def alloc(self, n: int, raw: bool = False) -> int:
        fn = self.lib.mca_alloc_raw if raw else self.lib.mca_alloc
        return int(fn(ctypes.c_void_p(self._p), ctypes.c_uint32(n)))

    def free(self, handle_id: int) -> bool:
        return bool(self.lib.mca_free(ctypes.c_void_p(self._p), ctypes.c_uint64(handle_id)))

    def info(self, handle_id: int):
        off = ctypes.c_uint32(0)
        length = ctypes.c_uint32(0)
        checksum = ctypes.c_uint64(0)
        rc = self.lib.mca_handle_info(
            ctypes.c_void_p(self._p), ctypes.c_uint64(handle_id),
            ctypes.byref(off), ctypes.byref(length), ctypes.byref(checksum))
        if rc != 0:
            return None
        return {"offset": int(off.value), "length": int(length.value),
                "checksum": int(checksum.value)}

    def read_payload(self, handle_id: int) -> Optional[bytes]:
        info = self.info(handle_id)
        if not info or self.block_bytes == 0:
            return None
        ptr = self.lib.mca_handle_data(ctypes.c_void_p(self._p),
                                       ctypes.c_uint64(handle_id))
        if not ptr:
            return None
        return ctypes.string_at(ptr, info["length"] * self.block_bytes)

    def write_payload(self, handle_id: int, data: bytes) -> None:
        ptr = self.lib.mca_handle_data(ctypes.c_void_p(self._p),
                                       ctypes.c_uint64(handle_id))
        if not ptr:
            raise RuntimeError("该竞技场没有数据面（block_bytes=0）")
        ctypes.memmove(ptr, data, len(data))

    def store_checksum(self, handle_id: int) -> None:
        rc = self.lib.mca_handle_store_checksum(
            ctypes.c_void_p(self._p), ctypes.c_uint64(handle_id))
        if rc != 0:
            raise RuntimeError(f"store_checksum({handle_id}) 失败")

    def stats(self) -> dict:
        st = McStats()
        if self.lib.mca_stats(ctypes.c_void_p(self._p), ctypes.byref(st)) != 0:
            raise RuntimeError("mca_stats 失败")
        return {f: getattr(st, f) for f, _ in McStats._fields_}

    def compact(self) -> dict:
        rep = McCompactReport()
        rc = self.lib.mca_compact(ctypes.c_void_p(self._p), ctypes.byref(rep))
        if rc != 0:
            raise RuntimeError("mca_compact 失败")
        return {f: getattr(rep, f) for f, _ in McCompactReport._fields_}

    def verify(self) -> dict:
        buf = ctypes.create_string_buffer(512)
        rc = self.lib.mca_verify(ctypes.c_void_p(self._p), buf, ctypes.sizeof(buf))
        return {"ok": rc == 0, "error": buf.value.decode("utf-8", "replace") if rc else ""}

    def used_bitmap(self) -> bytes:
        buf = (ctypes.c_uint8 * self.nblocks)()
        rc = self.lib.mca_used_bitmap(ctypes.c_void_p(self._p), buf,
                                      ctypes.c_uint32(self.nblocks))
        if rc != self.nblocks:
            raise RuntimeError(f"mca_used_bitmap rc={rc}")
        return bytes(buf)

    def version(self) -> str:
        return self.lib.mca_version().decode("utf-8")
