# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""下载文件，断了接着下，核对校验值；公开权重也能收下在别的电脑上下好的。只用标准库。"""
from __future__ import annotations

import http.client
import shutil
import ssl
import time
import urllib.error
import urllib.request
from collections.abc import Callable
from pathlib import Path

from oi_tools.rfdetr_init import file_digest

ATTEMPTS = 5
TIMEOUT_SEC = 30.0
_CHUNK = 1 << 20

# 国内镜像。下到的文件一样要核对校验值，所以从哪下都一样；没有镜像的照原来的地址下。
CHINA_MIRRORS: dict[str, str] = {"https://huggingface.co/": "https://hf-mirror.com/"}

# 网络的问题，值得再试；别的 OSError（磁盘满了、不能写）直接抛出去。
_NETWORK_ERRORS = (
    urllib.error.URLError,
    http.client.HTTPException,
    ssl.SSLError,
    ConnectionError,
    TimeoutError,
)

# 下了多少字节、一共多少字节（不知道时为 None）。
OnBytes = Callable[[int, "int | None"], None]


class DownloadError(RuntimeError):
    """连不上、中途断了，试了几次还是不行。"""


class ChecksumError(RuntimeError):
    """文件和清单里的校验值对不上：下坏了，或者不是这个文件。"""


def download_urls(url: str, source: str | None) -> list[str]:
    """依次从哪些地址下。"""
    if source == "china":
        for original, mirror in CHINA_MIRRORS.items():
            if url.startswith(original):
                return [mirror + url.removeprefix(original), url]
    return [url]


def _opener(proxy: str | None) -> urllib.request.OpenerDirector:
    """没给代理时用系统设的代理。"""
    if proxy is None:
        return urllib.request.build_opener()
    return urllib.request.build_opener(
        urllib.request.ProxyHandler({"http": proxy, "https": proxy})
    )


def _fetch(
    opener: urllib.request.OpenerDirector,
    url: str,
    part: Path,
    size_bytes: int | None,
    on_bytes: OnBytes,
) -> None:
    """下载一次，part 里已经有的不重下。没下完就断了时抛 OSError 或 HTTPException。"""
    done = part.stat().st_size if part.exists() else 0
    request = urllib.request.Request(url, headers={"User-Agent": "oi-tools"})
    if done > 0:
        request.add_header("Range", f"bytes={done}-")
    with opener.open(request, timeout=TIMEOUT_SEC) as response:
        if response.status != 206:
            done = 0  # 服务器不认 Range，从头给
        length = response.headers.get("Content-Length")
        total = size_bytes if length is None else done + int(length)
        with part.open("ab" if done > 0 else "wb") as f:
            while chunk := response.read(_CHUNK):
                f.write(chunk)
                done += len(chunk)
                on_bytes(done, total)
    if total is not None and done < total:
        raise ConnectionError(f"the connection closed after {done} of {total} bytes")


def _download(
    urls: list[str], part: Path, size_bytes: int | None, proxy: str | None, on_bytes: OnBytes
) -> None:
    """挨个地址试。各个地址上是同一个文件，所以换了地址也接着下，最后反正要核对校验值。"""
    opener = _opener(proxy)
    error: Exception | None = None
    for url in urls:
        for attempt in range(ATTEMPTS):
            if attempt > 0:
                time.sleep(2**attempt)
            try:
                _fetch(opener, url, part, size_bytes, on_bytes)
                return
            except urllib.error.HTTPError as exc:
                error = exc
                if exc.code == 416:  # 接着下的位置不对，从头来
                    part.unlink(missing_ok=True)
                elif exc.code < 500 and exc.code not in (408, 429):
                    break  # 地址不对、不让下，再试也一样
            except _NETWORK_ERRORS as exc:
                error = exc
    raise DownloadError(f"cannot download {urls[-1]}: {error}") from error


def fetch_file(
    *,
    urls: list[str],
    target: Path,
    size_bytes: int | None,
    algorithm: str,
    digest: str,
    proxy: str | None,
    on_bytes: OnBytes,
    on_verify: Callable[[], None] = lambda: None,
) -> None:
    """下载到 target。没下完的留在旁边的 .part 里，下次接着下；校验值不对时什么也不留。"""
    part = target.with_name(target.name + ".part")
    if size_bytes is None or not part.exists() or part.stat().st_size != size_bytes:
        _download(urls, part, size_bytes, proxy, on_bytes)
    on_verify()
    try:
        _check_digest(part, algorithm, digest)
    except ChecksumError:
        part.unlink()
        raise
    part.replace(target)


def fetch_weights(
    *,
    url: str,
    target: Path,
    size_bytes: int | None,
    algorithm: str,
    digest: str,
    source: str | None = None,
    proxy: str | None = None,
    upload: Path | None = None,
    on_bytes: OnBytes,
    on_verify: Callable[[], None],
) -> None:
    """把权重放到 target：给了 upload 就用这个文件，不联网；否则下载。校验值不对时什么也不留。"""
    if upload is not None:
        on_verify()
        _check_digest(upload, algorithm, digest)
        shutil.copyfile(upload, target)
        return
    fetch_file(
        urls=download_urls(url, source),
        target=target,
        size_bytes=size_bytes,
        algorithm=algorithm,
        digest=digest,
        proxy=proxy,
        on_bytes=on_bytes,
        on_verify=on_verify,
    )


def _check_digest(path: Path, algorithm: str, digest: str) -> None:
    actual = file_digest(path, algorithm)
    if actual != digest:
        raise ChecksumError(
            f"the {algorithm} checksum of {path.name} is {actual}, expected {digest}"
        )
