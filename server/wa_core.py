"""
wa_core.py —— 写放大服务端与 C 核心之间的 ctypes 绑定。

计数与块帧格式的唯一实现是仓库根目录的 src/writeamp.c（-O2 编译成
build/libwriteamp.so）。Python 服务不另写一套物理公式：
  - wa_physical_for / wa_ratio_of 直接调 C；
  - 每次写入的块帧由 C 的 wa_frame_write 写进服务端的数据文件，
    Python 只负责把返回的实际字节数登记进计数和数据库。
这样“服务端统计口径 / C 验收测试 / 20ns 热路径基准”三者同源。

无第三方依赖：ctypes 是标准库；共享库缺失时自动调用 make 构建。
"""
from __future__ import annotations

import ctypes
import os
import subprocess
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
LIB_PATH = REPO_ROOT / "build" / "libwriteamp.so"

WA_COMMIT_BYTES = 1024
WA_BLOCK_MIN = 512
WA_BLOCK_MAX = 1024 * 1024
GEARS = [512 << i for i in range(12)]  # 512 .. 1 MiB


class WaCoreError(RuntimeError):
    pass


class WaCore:
    """加载 libwriteamp.so 并暴露类型化的 C 接口。"""

    def __init__(self, lib_path: Path | str = LIB_PATH):
        self.lib_path = Path(lib_path)
        if not self.lib_path.exists():
            self._build_lib()
        try:
            self.lib = ctypes.CDLL(str(self.lib_path))
        except OSError as exc:  # pragma: no cover - 环境缺编译器时
            raise WaCoreError(f"无法加载 {self.lib_path}: {exc}") from exc
        self._bind()

    def _build_lib(self) -> None:
        self.lib_path.parent.mkdir(parents=True, exist_ok=True)
        proc = subprocess.run(
            ["make", "-C", str(REPO_ROOT), "build/libwriteamp.so"],
            capture_output=True, text=True,
        )
        if proc.returncode != 0 or not self.lib_path.exists():
            raise WaCoreError(
                "构建 libwriteamp.so 失败：\n"
                f"stdout:\n{proc.stdout[-2000:]}\nstderr:\n{proc.stderr[-2000:]}"
            )

    def _bind(self) -> None:
        L = self.lib
        L.wa_physical_for.argtypes = [ctypes.c_ulong, ctypes.c_uint]
        L.wa_physical_for.restype = ctypes.c_ulong

        L.wa_ratio_of.argtypes = [ctypes.c_ulong, ctypes.c_ulong]
        L.wa_ratio_of.restype = ctypes.c_double

        L.wa_frame_write.argtypes = [
            ctypes.c_int, ctypes.c_void_p, ctypes.c_ulong, ctypes.c_uint
        ]
        L.wa_frame_write.restype = ctypes.c_ulong

    # ---- 与 C 头文件对应的纯函数 ----
    def physical_for(self, logical: int, block_size: int) -> int:
        if logical < 0 or block_size < 0:
            raise ValueError("计数不能为负")
        return int(self.lib.wa_physical_for(ctypes.c_ulong(logical),
                                            ctypes.c_uint(block_size)))

    def ratio_of(self, logical: int, physical: int) -> float:
        return float(self.lib.wa_ratio_of(ctypes.c_ulong(logical),
                                          ctypes.c_ulong(physical)))

    def frame_write(self, fd: int, payload: bytes, block_size: int) -> int:
        """把一次写入的块帧实际写到 fd，返回实际落盘字节数。"""
        if len(payload) == 0:
            return 0
        buf = (ctypes.c_ubyte * len(payload)).from_buffer_copy(payload)
        got = self.lib.wa_frame_write(
            ctypes.c_int(fd), ctypes.cast(buf, ctypes.c_void_p),
            ctypes.c_ulong(len(payload)), ctypes.c_uint(block_size),
        )
        if got == ctypes.c_ulong(-1).value:
            raise WaCoreError("wa_frame_write 返回 -1（写盘失败）")
        return int(got)


def human_bytes(n: float) -> str:
    """给前端/日志用的字节格式化：B / KiB / MiB / GiB。"""
    n = float(n)
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if abs(n) < 1024.0 or unit == "TiB":
            if unit == "B":
                return f"{int(n)} B"
            return f"{n:.3f} {unit}"
        n /= 1024.0
    return f"{n:.3f} TiB"
