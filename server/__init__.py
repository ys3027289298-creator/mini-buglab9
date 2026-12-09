"""txnconflict 事务冲突服务端包。

冲突判定的唯一实现是 C 核心 src/txnengine.c（构建为 build/libtxnengine.so），
本包通过 ctypes 调用；SQLite 保存事务/写入/冲突记录，对象存储保存提交日志，
HTTP 层与 web/ 前端只做编排与展示。
"""
