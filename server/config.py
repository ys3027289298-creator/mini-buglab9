"""服务端配置：全部可由环境变量覆盖，测试用临时目录直接构造 ServerConfig。"""
from __future__ import annotations

import os
from dataclasses import dataclass
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_RUN_DIR = REPO_ROOT / "run-data"


def _env_int(name: str, default: int) -> int:
    try:
        return int(os.environ.get(name, str(default)))
    except ValueError:
        return default


@dataclass
class ServerConfig:
    host: str = "127.0.0.1"
    port: int = 8080
    blocks: int = 4096                 # 块数（验收规模上限 1,000,000）
    block_bytes: int = 4096            # 每块 4 KiB
    db_path: str = str(DEFAULT_RUN_DIR / "fragserver.db")
    objstore_dir: str = str(DEFAULT_RUN_DIR / "objstore")
    volume_path: str = str(DEFAULT_RUN_DIR / "volume.bin")
    objstore_backend: str = "local"    # local | s3
    s3_endpoint: str = ""
    s3_bucket: str = "frag-reclaim-results"
    s3_access_key: str = ""
    s3_secret_key: str = ""
    s3_region: str = "us-east-1"
    quiet: bool = False

    @classmethod
    def from_env(cls) -> "ServerConfig":
        run_dir = Path(os.environ.get("FRAG_RUN_DIR", DEFAULT_RUN_DIR))
        return cls(
            host=os.environ.get("FRAG_HOST", "127.0.0.1"),
            port=_env_int("FRAG_PORT", 8080),
            blocks=_env_int("FRAG_BLOCKS", 4096),
            block_bytes=_env_int("FRAG_BLOCK_BYTES", 4096),
            db_path=os.environ.get("FRAG_DB", str(run_dir / "fragserver.db")),
            objstore_dir=os.environ.get("FRAG_OBJSTORE_DIR", str(run_dir / "objstore")),
            volume_path=os.environ.get("FRAG_VOLUME", str(run_dir / "volume.bin")),
            objstore_backend=os.environ.get("FRAG_OBJSTORE", "local").lower(),
            s3_endpoint=os.environ.get("FRAG_S3_ENDPOINT", ""),
            s3_bucket=os.environ.get("FRAG_S3_BUCKET", "frag-reclaim-results"),
            s3_access_key=os.environ.get("FRAG_S3_ACCESS_KEY", ""),
            s3_secret_key=os.environ.get("FRAG_S3_SECRET_KEY", ""),
            s3_region=os.environ.get("FRAG_S3_REGION", "us-east-1"),
            quiet=os.environ.get("FRAG_QUIET", "0") == "1",
        )
