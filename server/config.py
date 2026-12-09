"""服务端配置：全部可由环境变量覆盖；测试可直接构造 ServerConfig。"""
from __future__ import annotations

import os
from dataclasses import dataclass, field
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent


@dataclass
class ServerConfig:
    host: str = "127.0.0.1"
    port: int = 8080
    data_dir: Path = field(default_factory=lambda: REPO_ROOT / "run-data")
    db_path: str | None = None
    objstore_dir: str | None = None
    objstore_backend: str = "local"  # local | s3
    s3_endpoint: str = ""
    s3_bucket: str = "txn-commit-logs"
    s3_access_key: str = ""
    s3_secret_key: str = ""
    s3_region: str = "us-east-1"
    quiet: bool = False
    latency_gate_ns: float = 100.0
    obj_bucket: str = "txn-commit-logs"

    def __post_init__(self) -> None:
        self.data_dir = Path(self.data_dir)
        if self.db_path is None:
            self.db_path = str(self.data_dir / "txnserver.db")
        if self.objstore_dir is None:
            self.objstore_dir = str(self.data_dir / "objstore")
        self.objstore_backend = os.environ.get(
            "TXN_OBJSTORE", self.objstore_backend
        ).lower()
        self.s3_endpoint = os.environ.get("TXN_S3_ENDPOINT", self.s3_endpoint)
        self.s3_bucket = os.environ.get("TXN_S3_BUCKET", self.s3_bucket)
        self.s3_access_key = os.environ.get(
            "TXN_S3_ACCESS_KEY", self.s3_access_key)
        self.s3_secret_key = os.environ.get(
            "TXN_S3_SECRET_KEY", self.s3_secret_key)
        self.s3_region = os.environ.get("TXN_S3_REGION", self.s3_region)
        if os.environ.get("TXN_HOST"):
            self.host = os.environ["TXN_HOST"]
        if os.environ.get("TXN_PORT"):
            self.port = int(os.environ["TXN_PORT"])
        if os.environ.get("TXN_DATA_DIR"):
            self.data_dir = Path(os.environ["TXN_DATA_DIR"])
            self.db_path = str(self.data_dir / "txnserver.db")
            self.objstore_dir = str(self.data_dir / "objstore")
