"""对象存储：回收结果（JSON 清单）落对象存储。

默认实现 LocalObjectStore 是一个以“桶/键”为语义的本地文件系统对象存储
（bucket/key -> <root>/<bucket>/<key>，原子写、sha256 校验、可列举），
离线、确定性，适合压测与集成验收。

FRAG_OBJSTORE=s3 时使用 S3 兼容端点（MinIO / AWS S3 等），
仅用标准库实现 SigV4 签名与 path-style PUT/GET。
"""
from __future__ import annotations

import dataclasses
import hashlib
import hmac
import json
import os
import re
import urllib.error
import urllib.request
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Protocol

_SAFE_BUCKET = re.compile(r"^[A-Za-z0-9._-]{1,63}$")
# key 允许路径分隔与常见安全字符；禁止 .. 段与绝对路径。
_SAFE_KEY_SEG = re.compile(r"^[A-Za-z0-9._-]+$")


class ObjectStoreError(RuntimeError):
    pass


@dataclasses.dataclass(frozen=True)
class PutResult:
    bucket: str
    key: str
    uri: str
    size: int
    sha256: str
    etag: str

    def to_dict(self) -> dict[str, Any]:
        return dataclasses.asdict(self)


class ObjectStore(Protocol):
    def put(self, bucket: str, key: str, data: bytes,
            content_type: str = "application/json") -> PutResult: ...
    def get(self, bucket: str, key: str) -> bytes: ...
    def exists(self, bucket: str, key: str) -> bool: ...
    def list_keys(self, bucket: str, prefix: str = "") -> list[str]: ...


def _validate_bucket_key(bucket: str, key: str) -> None:
    if not _SAFE_BUCKET.match(bucket):
        raise ObjectStoreError(f"非法 bucket 名: {bucket!r}")
    if not key or key.startswith("/"):
        raise ObjectStoreError(f"非法对象 key: {key!r}")
    for seg in key.split("/"):
        if seg in ("", ".", "..") or not _SAFE_KEY_SEG.match(seg):
            raise ObjectStoreError(f"非法对象 key 段: {key!r}")


class LocalObjectStore:
    """文件系统后端的对象存储：每个桶一个目录，每个 key 一个对象文件。"""

    scheme = "local"

    def __init__(self, root: str | os.PathLike):
        self.root = Path(root).resolve()
        self.root.mkdir(parents=True, exist_ok=True)

    def _path(self, bucket: str, key: str) -> Path:
        _validate_bucket_key(bucket, key)
        p = (self.root / bucket / key).resolve()
        root_bucket = (self.root / bucket).resolve()
        if p != root_bucket and root_bucket not in p.parents:
            raise ObjectStoreError("对象路径越界")
        return p

    def put(self, bucket: str, key: str, data: bytes,
            content_type: str = "application/json") -> PutResult:
        if not isinstance(data, (bytes, bytearray)):
            raise ObjectStoreError("data 必须是 bytes")
        p = self._path(bucket, key)
        p.parent.mkdir(parents=True, exist_ok=True)
        digest = hashlib.sha256(data).hexdigest()
        tmp = p.with_name(f".{p.name}.tmp-{os.getpid()}")
        try:
            tmp.write_bytes(bytes(data))
            os.replace(tmp, p)  # 原子发布
        finally:
            if tmp.exists():
                tmp.unlink()
        return PutResult(
            bucket=bucket, key=key,
            uri=f"objstore://{bucket}/{key}",
            size=len(data), sha256=digest, etag=digest[:32],
        )

    def get(self, bucket: str, key: str) -> bytes:
        p = self._path(bucket, key)
        if not p.is_file():
            raise ObjectStoreError(f"对象不存在: {bucket}/{key}")
        return p.read_bytes()

    def exists(self, bucket: str, key: str) -> bool:
        try:
            return self._path(bucket, key).is_file()
        except ObjectStoreError:
            return False

    def list_keys(self, bucket: str, prefix: str = "") -> list[str]:
        _validate_bucket_key(bucket, "k")  # 校验桶名
        bdir = (self.root / bucket).resolve()
        if not bdir.is_dir():
            return []
        out: list[str] = []
        for p in bdir.rglob("*"):
            if not p.is_file() or p.name.startswith("."):
                continue
            key = p.relative_to(bdir).as_posix()
            if key.startswith(prefix):
                out.append(key)
        return sorted(out)


# ----------------------- 可选：S3 兼容后端（SigV4） -----------------------

def _sign(key: bytes, msg: str) -> bytes:
    return hmac.new(key, msg.encode("utf-8"), hashlib.sha256).digest()


def sign_sigv4(method: str, url: str, headers: dict[str, str], body: bytes,
               access_key: str, secret_key: str, region: str,
               service: str = "s3", now: datetime | None = None) -> dict[str, str]:
    """为 S3 path-style 请求生成 SigV4 签名头（标准库实现）。"""
    from urllib.parse import urlparse
    now = now or datetime.now(timezone.utc)
    amz_date = now.strftime("%Y%m%dT%H%M%SZ")
    date_stamp = now.strftime("%Y%m%d")
    parsed = urlparse(url)
    host = parsed.netloc
    canonical_uri = parsed.path or "/"
    canonical_query = parsed.query  # path-style PUT 通常无查询

    payload_hash = hashlib.sha256(body or b"").hexdigest()
    headers = {k.lower(): v.strip() for k, v in headers.items()}
    headers.update({
        "host": host,
        "x-amz-content-sha256": payload_hash,
        "x-amz-date": amz_date,
    })
    signed_names = sorted(headers)
    signed_headers = ";".join(signed_names)
    canonical_headers = "".join(f"{n}:{headers[n]}\n" for n in signed_names)
    canonical_request = "\n".join([
        method.upper(), canonical_uri, canonical_query,
        canonical_headers, signed_headers, payload_hash,
    ])
    scope = f"{date_stamp}/{region}/{service}/aws4_request"
    string_to_sign = "\n".join([
        "AWS4-HMAC-SHA256", amz_date, scope,
        hashlib.sha256(canonical_request.encode()).hexdigest(),
    ])
    k_date = _sign(("AWS4" + secret_key).encode(), date_stamp)
    k_region = _sign(k_date, region)
    k_service = _sign(k_region, service)
    k_signing = _sign(k_service, "aws4_request")
    signature = hmac.new(k_signing, string_to_sign.encode(), hashlib.sha256).hexdigest()
    headers["authorization"] = (
        f"AWS4-HMAC-SHA256 Credential={access_key}/{scope}, "
        f"SignedHeaders={signed_headers}, Signature={signature}"
    )
    return headers


class S3ObjectStore:
    """S3 兼容对象存储（MinIO / AWS S3 等），path-style，SigV4。"""

    scheme = "s3"

    def __init__(self, endpoint: str, bucket: str, access_key: str,
                 secret_key: str, region: str = "us-east-1",
                 timeout: float = 10.0):
        self.endpoint = endpoint.rstrip("/")
        self.bucket = bucket
        self.access_key = access_key
        self.secret_key = secret_key
        self.region = region
        self.timeout = timeout

    def _url(self, key: str) -> str:
        _validate_bucket_key(self.bucket, key)
        return f"{self.endpoint}/{self.bucket}/{key}"

    def put(self, bucket: str, key: str, data: bytes,
            content_type: str = "application/json") -> PutResult:
        if bucket != self.bucket:
            raise ObjectStoreError(f"S3 后端只配置了桶 {self.bucket!r}，收到 {bucket!r}")
        url = self._url(key)
        headers = sign_sigv4("PUT", url, {"content-type": content_type}, data,
                             self.access_key, self.secret_key, self.region)
        req = urllib.request.Request(url, data=data, headers=headers, method="PUT")
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                etag = resp.headers.get("ETag", "").strip('"')
                resp.read()
        except urllib.error.HTTPError as e:
            raise ObjectStoreError(f"S3 PUT 失败 {e.code}: {e.read()[:200]!r}") from e
        digest = hashlib.sha256(data).hexdigest()
        return PutResult(bucket=bucket, key=key, uri=f"s3://{bucket}/{key}",
                         size=len(data), sha256=digest, etag=etag or digest[:32])

    def get(self, bucket: str, key: str) -> bytes:
        url = self._url(key)
        headers = sign_sigv4("GET", url, {}, b"", self.access_key,
                             self.secret_key, self.region)
        req = urllib.request.Request(url, headers=headers, method="GET")
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                return resp.read()
        except urllib.error.HTTPError as e:
            raise ObjectStoreError(f"S3 GET 失败 {e.code}") from e

    def exists(self, bucket: str, key: str) -> bool:
        try:
            self.get(bucket, key)
            return True
        except ObjectStoreError:
            return False

    def list_keys(self, bucket: str, prefix: str = "") -> list[str]:
        # 简化实现：LIST v2 未在验收路径使用；本地后端承担确定性验收。
        raise ObjectStoreError("S3 后端 list_keys 未启用")


def make_object_store(cfg: Any) -> ObjectStore:
    """按配置构造对象存储。cfg 需有 objstore_backend 及 local_dir / s3_* 字段。"""
    backend = getattr(cfg, "objstore_backend", "local")
    if backend == "s3":
        return S3ObjectStore(
            endpoint=cfg.s3_endpoint, bucket=cfg.s3_bucket,
            access_key=cfg.s3_access_key, secret_key=cfg.s3_secret_key,
            region=cfg.s3_region,
        )
    return LocalObjectStore(cfg.objstore_dir)


def manifest_bytes(payload: dict[str, Any]) -> bytes:
    """回收结果清单的标准 JSON 编码（UTF-8、键有序、末尾换行）。"""
    return (json.dumps(payload, ensure_ascii=False, indent=2, sort_keys=True) + "\n").encode("utf-8")
