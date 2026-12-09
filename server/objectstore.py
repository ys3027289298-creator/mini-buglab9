"""
objectstore.py — 整理结果的对象存储层。

* LocalObjectStore（默认）：文件系统支撑的对象存储，具备 bucket/key 语义、
  ETag、内容类型与元数据 sidecar，PUT 原子落盘，可 LIST/GET/STAT。
  运行期对象落在 <root>/<bucket>/<key>，验证脚本与前端可直接核对。
* S3ObjectStore（可选）：任意 S3 兼容端点（MinIO/AWS/…），仅用 Python
  标准库实现 AWS SigV4 签名与 path-style 请求；设置 MC_OBJECT_STORE=s3
  及 MC_S3_ENDPOINT / MC_S3_BUCKET / MC_S3_ACCESS_KEY / MC_S3_SECRET_KEY
  即可启用。

两种后端实现同一个 ObjectStore 接口，整理流水线不感知后端差异。
"""
from __future__ import annotations

import datetime as _dt
import hashlib
import hmac
import json
import os
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
from dataclasses import dataclass, asdict
from typing import List, Optional


@dataclass
class ObjectMeta:
    backend: str
    bucket: str
    key: str
    size: int
    etag: str
    content_type: str
    updated_at: str

    def to_dict(self) -> dict:
        return asdict(self)


class ObjectStore:
    backend = "base"

    def put(self, bucket: str, key: str, data: bytes,
            content_type: str = "application/json") -> ObjectMeta:
        raise NotImplementedError

    def get(self, bucket: str, key: str) -> bytes:
        raise NotImplementedError

    def stat(self, bucket: str, key: str) -> Optional[ObjectMeta]:
        raise NotImplementedError

    def list(self, bucket: str, prefix: str = "") -> List[ObjectMeta]:
        raise NotImplementedError


def _utc_now_iso() -> str:
    return _dt.datetime.now(_dt.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")


class LocalObjectStore(ObjectStore):
    """目录即对象存储：root/bucket/key 为对象字节，key.meta.json 为元数据。"""

    backend = "local"

    def __init__(self, root: str):
        self.root = os.path.abspath(root)
        os.makedirs(self.root, exist_ok=True)

    def _safe_path(self, bucket: str, key: str) -> str:
        if not bucket or not key:
            raise ValueError("bucket/key 不能为空")
        parts = key.split("/")
        if key.startswith("/") or any(p in ("", "..") for p in parts):
            raise ValueError(f"非法对象 key: {key!r}")
        if ".." in bucket.split("/"):
            raise ValueError(f"非法 bucket: {bucket!r}")
        return os.path.join(self.root, bucket, *parts)

    def _meta_path(self, path: str) -> str:
        return path + ".meta.json"

    def put(self, bucket: str, key: str, data: bytes,
            content_type: str = "application/json") -> ObjectMeta:
        path = self._safe_path(bucket, key)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        etag = hashlib.md5(data).hexdigest()
        meta = ObjectMeta(self.backend, bucket, key, len(data), etag,
                          content_type, _utc_now_iso())
        tmp = f"{path}.tmp-{os.getpid()}"
        with open(tmp, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, path)
        with open(self._meta_path(path), "w", encoding="utf-8") as f:
            json.dump(meta.to_dict(), f, ensure_ascii=False, indent=2)
        return meta

    def get(self, bucket: str, key: str) -> bytes:
        path = self._safe_path(bucket, key)
        with open(path, "rb") as f:
            return f.read()

    def stat(self, bucket: str, key: str) -> Optional[ObjectMeta]:
        path = self._safe_path(bucket, key)
        if not os.path.isfile(path):
            return None
        mp = self._meta_path(path)
        if os.path.isfile(mp):
            with open(mp, "r", encoding="utf-8") as f:
                return ObjectMeta(**json.load(f))
        st = os.stat(path)
        return ObjectMeta(self.backend, bucket, key, st.st_size,
                          hashlib.md5(open(path, "rb").read()).hexdigest(),
                          "application/octet-stream", _utc_now_iso())

    def list(self, bucket: str, prefix: str = "") -> List[ObjectMeta]:
        bdir = os.path.join(self.root, bucket)
        out: List[ObjectMeta] = []
        if not os.path.isdir(bdir):
            return out
        for dirpath, _dirs, files in os.walk(bdir):
            for name in files:
                if name.endswith(".meta.json") or ".tmp-" in name:
                    continue
                full = os.path.join(dirpath, name)
                key = os.path.relpath(full, bdir).replace(os.sep, "/")
                if prefix and not key.startswith(prefix):
                    continue
                meta = self.stat(bucket, key)
                if meta:
                    out.append(meta)
        out.sort(key=lambda m: m.key)
        return out


class S3ObjectStore(ObjectStore):
    """S3 兼容对象存储（SigV4，标准库实现；path-style）。"""

    backend = "s3"

    def __init__(self, endpoint: str, bucket: str, access_key: str,
                 secret_key: str, region: str = "us-east-1",
                 timeout: float = 15.0):
        self.endpoint = endpoint.rstrip("/")
        self.bucket = bucket
        self.ak = access_key
        self.sk = secret_key
        self.region = region
        self.timeout = timeout

    @staticmethod
    def _sign_key(secret: str, date_stamp: str, region: str, service: str) -> bytes:
        k = hmac.new(("AWS4" + secret).encode(), date_stamp.encode(), hashlib.sha256).digest()
        k = hmac.new(k, region.encode(), hashlib.sha256).digest()
        k = hmac.new(k, service.encode(), hashlib.sha256).digest()
        return hmac.new(k, b"aws4_request", hashlib.sha256).digest()

    def _signed_headers(self, method: str, url: str, payload: bytes,
                        content_type: Optional[str], query: dict) -> dict:
        u = urllib.parse.urlsplit(url)
        now = _dt.datetime.now(_dt.timezone.utc)
        amz_date = now.strftime("%Y%m%dT%H%M%SZ")
        date_stamp = amz_date[:8]
        payload_hash = hashlib.sha256(payload).hexdigest()
        host = u.netloc

        canonical_uri = urllib.parse.quote(u.path or "/", safe="/-_.~")
        if query:
            qs = "&".join(
                f"{urllib.parse.quote(k, safe='-_.~')}={urllib.parse.quote(str(v), safe='-_.~')}"
                for k, v in sorted(query.items()))
        else:
            qs = ""
        headers = {
            "host": host,
            "x-amz-content-sha256": payload_hash,
            "x-amz-date": amz_date,
        }
        if content_type:
            headers["content-type"] = content_type
        signed_names = ";".join(sorted(h.lower() for h in headers))
        canonical_headers = "".join(
            f"{h.lower()}:{headers[h].strip()}\n" for h in sorted(headers, key=str.lower))
        canonical_request = "\n".join([
            method, canonical_uri, qs, canonical_headers, signed_names, payload_hash])
        scope = f"{date_stamp}/{self.region}/s3/aws4_request"
        string_to_sign = "\n".join([
            "AWS4-HMAC-SHA256", amz_date, scope,
            hashlib.sha256(canonical_request.encode("utf-8")).hexdigest()])
        sig = hmac.new(self._sign_key(self.sk, date_stamp, self.region, "s3"),
                       string_to_sign.encode("utf-8"), hashlib.sha256).hexdigest()
        headers["Authorization"] = (
            f"AWS4-HMAC-SHA256 Credential={self.ak}/{scope}, "
            f"SignedHeaders={signed_names}, Signature={sig}")
        return headers

    def _request(self, method: str, key: str, payload: bytes = b"",
                 content_type: Optional[str] = None, query: Optional[dict] = None):
        url = f"{self.endpoint}/{urllib.parse.quote(self.bucket, safe='')}/" \
              f"{urllib.parse.quote(key, safe='/-_.~')}"
        if query:
            url += "?" + urllib.parse.urlencode(query)
        headers = self._signed_headers(method, url, payload, content_type, query or {})
        req = urllib.request.Request(url, data=payload if method == "PUT" else None,
                                     headers=headers, method=method)
        with urllib.request.urlopen(req, timeout=self.timeout) as resp:
            body = resp.read()
            etag = resp.headers.get("ETag", "").strip('"')
            return resp.status, body, etag

    def put(self, bucket: str, key: str, data: bytes,
            content_type: str = "application/json") -> ObjectMeta:
        if bucket != self.bucket:
            raise ValueError("S3 后端只配置了 bucket=%s" % self.bucket)
        _status, _body, etag = self._request("PUT", key, data, content_type)
        return ObjectMeta(self.backend, bucket, key, len(data),
                          etag or hashlib.md5(data).hexdigest(),
                          content_type, _utc_now_iso())

    def get(self, bucket: str, key: str) -> bytes:
        if bucket != self.bucket:
            raise ValueError("S3 后端只配置了 bucket=%s" % self.bucket)
        _status, body, _etag = self._request("GET", key)
        return body

    def stat(self, bucket: str, key: str) -> Optional[ObjectMeta]:
        try:
            _status, body, etag = self._request("HEAD", key)
            return ObjectMeta(self.backend, bucket, key, len(body), etag,
                              "application/json", _utc_now_iso())
        except Exception:
            return None

    def list(self, bucket: str, prefix: str = "") -> List[ObjectMeta]:
        if bucket != self.bucket:
            raise ValueError("S3 后端只配置了 bucket=%s" % self.bucket)
        query = {"list-type": "2"}
        if prefix:
            query["prefix"] = prefix
        _status, body, _etag = self._request("GET", "", query=query)
        root = ET.fromstring(body)
        out: List[ObjectMeta] = []
        for elem in root.iter():
            if elem.tag.endswith("Contents"):
                key = size = etag = None
                for child in elem:
                    if child.tag.endswith("Key"):
                        key = child.text
                    elif child.tag.endswith("Size"):
                        size = int(child.text or 0)
                    elif child.tag.endswith("ETag"):
                        etag = (child.text or "").strip('"')
                if key:
                    out.append(ObjectMeta(self.backend, bucket, key, size or 0,
                                          etag or "", "application/json", _utc_now_iso()))
        out.sort(key=lambda m: m.key)
        return out


def make_store() -> ObjectStore:
    """按环境变量选择对象存储后端。"""
    backend = os.environ.get("MC_OBJECT_STORE", "local").strip().lower()
    root = os.environ.get("MC_OBJECT_ROOT",
                          os.path.join(os.path.dirname(os.path.dirname(
                              os.path.abspath(__file__))), "var", "objectstore"))
    if backend == "s3":
        return S3ObjectStore(
            endpoint=os.environ["MC_S3_ENDPOINT"],
            bucket=os.environ.get("MC_S3_BUCKET", "mc-compaction"),
            access_key=os.environ.get("MC_S3_ACCESS_KEY", "minioadmin"),
            secret_key=os.environ.get("MC_S3_SECRET_KEY", "minioadmin"),
            region=os.environ.get("MC_S3_REGION", "us-east-1"),
        )
    return LocalObjectStore(root)
