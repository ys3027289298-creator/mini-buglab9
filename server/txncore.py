"""txncore —— Python 到 C 事务冲突核心 (build/libtxnengine.so) 的 ctypes 绑定。

服务端写入路径、HTTP API、压测场景与 Python 集成测试都通过本模块调用同一份
经过 tests/test_txn_accept.c / tests/txn_tiers.c / tests/bench_txnconflict.c
验证的 C 实现，Python 侧不另写一套冲突口径。
"""
from __future__ import annotations

import ctypes
import os
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_LIB = REPO_ROOT / "build" / "libtxnengine.so"

# 与 include/txnengine.h 保持一致
VERDICT_CLEAN = 0
VERDICT_SELF = 1
VERDICT_CONFLICT = 2

TXN_ACTIVE = 0
TXN_COMMITTED = 1
TXN_ABORTED = 2
TXN_CONFLICT = 3

STATUS_NAME = {
    TXN_ACTIVE: "active",
    TXN_COMMITTED: "committed",
    TXN_ABORTED: "aborted",
    TXN_CONFLICT: "conflict",
}
VERDICT_NAME = {
    VERDICT_CLEAN: "clean",
    VERDICT_SELF: "self",
    VERDICT_CONFLICT: "conflict",
}


class TxnCoreError(RuntimeError):
    pass


def _ensure_lib_built(lib_path: Path) -> None:
    if lib_path.exists() or os.environ.get("TXN_NO_AUTOBUILD") == "1":
        return
    if lib_path != DEFAULT_LIB:
        raise TxnCoreError(
            f"找不到事务核心动态库 {lib_path}；请先执行 `make libtxn`。")
    print(f"[txncore] {lib_path} 不存在，自动执行 make libtxn ...",
          file=sys.stderr)
    proc = subprocess.run(
        ["make", "libtxn"], cwd=str(REPO_ROOT),
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    if proc.returncode != 0 or not lib_path.exists():
        raise TxnCoreError(
            f"自动构建事务核心失败（make libtxn 退出码 {proc.returncode}）：\n"
            f"{proc.stdout[-2000:]}")


def load_lib(path: str | os.PathLike | None = None) -> ctypes.CDLL:
    lib_path = Path(path) if path else Path(
        os.environ.get("TXN_LIB", DEFAULT_LIB))
    _ensure_lib_built(lib_path)
    if not lib_path.exists():
        raise TxnCoreError(
            f"找不到事务核心动态库 {lib_path}；请先在仓库根目录执行 make libtxn。")
    lib = ctypes.CDLL(str(lib_path))

    lib.te_new.restype = ctypes.c_void_p
    lib.te_new.argtypes = []
    lib.te_free.restype = None
    lib.te_free.argtypes = [ctypes.c_void_p]
    lib.te_reset.restype = None
    lib.te_reset.argtypes = [ctypes.c_void_p]

    lib.te_begin.restype = ctypes.c_int
    lib.te_begin.argtypes = [ctypes.c_void_p, ctypes.c_uint32]

    lib.te_write.restype = ctypes.c_int
    lib.te_write.argtypes = [
        ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32,
        ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_int),
    ]
    lib.te_judge.restype = ctypes.c_int
    lib.te_judge.argtypes = [
        ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32,
        ctypes.POINTER(ctypes.c_uint32),
    ]

    lib.te_commit.restype = ctypes.c_int
    lib.te_commit.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
    lib.te_abort.restype = ctypes.c_int
    lib.te_abort.argtypes = [ctypes.c_void_p, ctypes.c_uint32]

    lib.te_pair_conflict.restype = ctypes.c_int
    lib.te_pair_conflict.argtypes = [
        ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32]
    lib.te_txn_relation_conflict.restype = ctypes.c_int
    lib.te_txn_relation_conflict.argtypes = [ctypes.c_void_p, ctypes.c_uint32]

    for name in ("te_txn_status", "te_txn_key_count", "te_txn_write_count",
                 "te_key_writer_count"):
        fn = getattr(lib, name)
        fn.restype = ctypes.c_int if name == "te_txn_status" else ctypes.c_uint32
        fn.argtypes = [ctypes.c_void_p, ctypes.c_uint32]

    lib.te_key_count.restype = ctypes.c_uint32
    lib.te_key_count.argtypes = [ctypes.c_void_p]

    for name in ("te_write_count", "te_conflict_count",
                 "te_self_write_count", "te_judge_count",
                 "te_conflict_total", "te_write_total"):
        fn = getattr(lib, name)
        fn.restype = ctypes.c_uint64
        fn.argtypes = [ctypes.c_void_p]

    lib.te_conflict_get.restype = ctypes.c_int
    lib.te_conflict_get.argtypes = [
        ctypes.c_void_p, ctypes.c_uint64,
        ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32),
        ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32),
        ctypes.POINTER(ctypes.c_uint64),
    ]
    lib.te_write_get.restype = ctypes.c_int
    lib.te_write_get.argtypes = [
        ctypes.c_void_p, ctypes.c_uint64,
        ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32),
        ctypes.POINTER(ctypes.c_uint32),
    ]
    return lib


LIB = load_lib()


class TxnCore:
    """C 引擎句柄的薄封装；所有方法均为对 C 核心的直接调用。"""

    def __init__(self, lib: ctypes.CDLL | None = None):
        self.lib = lib or LIB
        self.h = self.lib.te_new()
        if not self.h:
            raise TxnCoreError("te_new 返回 NULL")

    def close(self) -> None:
        if self.h:
            self.lib.te_free(self.h)
            self.h = None  # type: ignore[assignment]

    def __enter__(self) -> "TxnCore":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def begin(self, txn: int) -> None:
        rc = self.lib.te_begin(self.h, ctypes.c_uint32(txn))
        if rc != 0:
            raise TxnCoreError(f"te_begin({txn}) 失败 rc={rc}")

    def write(self, txn: int, key: int) -> tuple[int, int]:
        """返回 (verdict, peer)；verdict 见 VERDICT_*。"""
        peer = ctypes.c_uint32(0)
        verdict = ctypes.c_int(-1)
        rc = self.lib.te_write(
            self.h, ctypes.c_uint32(txn), ctypes.c_uint32(key),
            ctypes.byref(peer), ctypes.byref(verdict))
        if rc < 0:
            raise TxnCoreError(f"te_write(txn={txn},key={key}) rc={rc}")
        return int(verdict.value), int(peer.value)

    def judge(self, txn: int, key: int) -> tuple[int, int]:
        peer = ctypes.c_uint32(0)
        v = self.lib.te_judge(
            self.h, ctypes.c_uint32(txn), ctypes.c_uint32(key),
            ctypes.byref(peer))
        if v < 0:
            raise TxnCoreError(f"te_judge({txn},{key}) rc={v}")
        return int(v), int(peer.value)

    def commit(self, txn: int) -> int:
        """0=已提交；1=冲突/中止被拒。"""
        return int(self.lib.te_commit(self.h, ctypes.c_uint32(txn)))

    def abort(self, txn: int) -> None:
        self.lib.te_abort(self.h, ctypes.c_uint32(txn))

    def pair_conflict(self, a: int, b: int) -> bool:
        return bool(self.lib.te_pair_conflict(
            self.h, ctypes.c_uint32(a), ctypes.c_uint32(b)))

    def relation_conflict(self, txn: int) -> bool:
        return bool(self.lib.te_txn_relation_conflict(
            self.h, ctypes.c_uint32(txn)))

    def status(self, txn: int) -> int:
        return int(self.lib.te_txn_status(
            self.h, ctypes.c_uint32(txn)))

    def txn_key_count(self, txn: int) -> int:
        return int(self.lib.te_txn_key_count(
            self.h, ctypes.c_uint32(txn)))

    def key_writer_count(self, key: int) -> int:
        return int(self.lib.te_key_writer_count(
            self.h, ctypes.c_uint32(key)))

    def key_count(self) -> int:
        return int(self.lib.te_key_count(self.h))

    def counts(self) -> dict[str, int]:
        return {
            "writes": int(self.lib.te_write_count(self.h)),
            "conflicts": int(self.lib.te_conflict_count(self.h)),
            "self_writes": int(self.lib.te_self_write_count(self.h)),
            "judge_calls": int(self.lib.te_judge_count(self.h)),
            "keys": int(self.lib.te_key_count(self.h)),
        }

    def conflicts(self) -> list[dict]:
        total = int(self.lib.te_conflict_total(self.h))
        out = []
        for i in range(total):
            nw = ctypes.c_uint32(0); pr = ctypes.c_uint32(0)
            ky = ctypes.c_uint32(0); ph = ctypes.c_uint32(0)
            sq = ctypes.c_uint64(0)
            rc = self.lib.te_conflict_get(
                self.h, i, ctypes.byref(nw), ctypes.byref(pr),
                ctypes.byref(ky), ctypes.byref(ph), ctypes.byref(sq))
            if rc == 0:
                out.append({
                    "newcomer": int(nw.value), "peer": int(pr.value),
                    "key_id": int(ky.value), "phase": int(ph.value),
                    "seq": int(sq.value),
                })
        return out

    def writes(self) -> list[dict]:
        total = int(self.lib.te_write_total(self.h))
        out = []
        for i in range(total):
            tx = ctypes.c_uint32(0); ky = ctypes.c_uint32(0)
            sq = ctypes.c_uint32(0)
            rc = self.lib.te_write_get(
                self.h, i, ctypes.byref(tx), ctypes.byref(ky),
                ctypes.byref(sq))
            if rc == 0:
                out.append({"txn": int(tx.value), "key_id": int(ky.value),
                            "seq": int(sq.value)})
        return out
