# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""跑一个 Python 算子的进程，由 C++ 那边（apps/python_host/）起。

    python -I -X utf8 -u <这个包的目录>/worker.py [--packages <另外装的包的目录>]

标准输入输出上一行一条 JSON，一问一答，答的 id 和问的一样；只有这里往标准输出写。脚本自己打印的东西
带上时间写到标准错误，就是这个算子的日志。标准输入断了就退出。

起来以后先说 {"type": "ready", "protocol": 1}。然后能问的：

- {"id", "type": "versions"}：Python、numpy、OpenCV 的版本，答 {"versions": {...}}。
- {"id", "type": "describe", "name", "source"}：运行一遍脚本最外层的代码，答 {"info": {...}}，见
  declare.describe。
- {"id", "type": "init", "name", "source", "params"}：造好算子，调 init()，答 {}。一个进程只做一次。
- {"id", "type": "run", "timeout_ms", "in", "out", "inputs"}：跑一次。inputs 按端口的顺序，写法见
  codec。in、out 是放输入、输出图像的共享内存 {"name", "size"}，没有时是 null，都由 C++ 那边建和删。
  答 {"outputs": [...], "ms": run() 用了多久, "kept": 脚本是不是还留着输入的图}，留着时那块内存不能
  再写别的图。输出的图放不下时先说 {"need": 要多少字节}，等 {"type": "output", "out"} 给一块够大的。

出错时答 {"error": {"message", "line", "traceback"}}，见 script.explain；run 的还有 "kept"。run() 快
要超时了还没做完，先说 {"type": "slow", "line"}：现在停在哪一行。超时了由 C++ 那边结束进程。
"""
from __future__ import annotations

import sys

if __name__ == "__main__":
    # 用 -I 起的，不从当前目录和这个文件的目录找模块，自己把 openinspect 所在的目录加上。
    import os.path

    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

import argparse
import faulthandler
import gc
import io
import json
import mmap
import os
import threading
import time
import traceback
from collections.abc import Mapping
from datetime import datetime
from typing import Any

import numpy as np

from openinspect import codec, declare, script

PROTOCOL = 1
_POLL_SEC = 0.05
_SLOW_AT = 0.9  # 用掉这么多时间还没做完，就说一声停在哪


class Channel:
    """和 C++ 那边说话的通道。"""

    def __init__(self, read_fd: int, write_fd: int) -> None:
        self._input = os.fdopen(read_fd, "rb")
        self._output = write_fd
        self._lock = threading.Lock()

    def receive(self) -> dict[str, Any] | None:
        """下一条消息，断了时是 None。"""
        line = self._input.readline()
        return json.loads(line) if line else None

    def send(self, message: Mapping[str, Any]) -> None:
        data = memoryview(json.dumps(message, separators=(",", ":")).encode("ascii") + b"\n")
        with self._lock:
            while data:
                data = data[os.write(self._output, data) :]


class LogStream(io.TextIOBase):
    """顶替 sys.stdout、sys.stderr：每行前面加上时间，一行一次写完。"""

    encoding = "utf-8"

    def __init__(self, fd: int) -> None:
        self._fd = fd
        self._lock = threading.Lock()
        self._pending = ""
        self.buffer = open(fd, "wb", 0, closefd=False)  # 有的库直接往 sys.stdout.buffer 写

    def writable(self) -> bool:
        return True

    def fileno(self) -> int:
        return self._fd

    def write(self, text: str) -> int:
        with self._lock:
            *lines, self._pending = (self._pending + text).split("\n")
            if lines:
                stamp = datetime.now().isoformat(" ", "milliseconds")
                self._write("".join(f"{stamp} {line}\n" for line in lines))
        return len(text)

    def finish(self) -> None:
        """最后一行没有换行也写出来。"""
        if self._pending:
            self.write("\n")

    def _write(self, text: str) -> None:
        data = text.encode("utf-8", "replace")
        try:
            while data:
                data = data[os.write(self._fd, data) :]
        except OSError:  # 磁盘满了，日志不写就算了，不能让检测停下来
            pass


class SharedMemory:
    """打开 C++ 那边建的共享内存。名字没变就接着用上次打开的。"""

    def __init__(self, writable: bool) -> None:
        self._writable = writable
        self._name = ""
        self._map: mmap.mmap | None = None

    def open(self, block: Mapping[str, Any] | None) -> mmap.mmap | None:
        if block is None:
            return None
        if self._map is None or block["name"] != self._name:
            # 旧的不用关：脚本还留着里面的图时关不掉，没人用了自己会关。
            self._map = _open_shared(block["name"], block["size"], self._writable)
            self._name = block["name"]
        return self._map


if sys.platform == "win32":

    def _open_shared(name: str, size: int, writable: bool) -> mmap.mmap:
        access = mmap.ACCESS_WRITE if writable else mmap.ACCESS_READ
        return mmap.mmap(-1, size, tagname=name, access=access)

else:
    # 不用 multiprocessing.shared_memory：它会另起一个进程，退出时把别人的共享内存也删掉。
    import _posixshmem

    def _open_shared(name: str, size: int, writable: bool) -> mmap.mmap:
        fd = _posixshmem.shm_open(name, os.O_RDWR if writable else os.O_RDONLY, 0)
        try:
            return mmap.mmap(fd, size, access=mmap.ACCESS_WRITE if writable else mmap.ACCESS_READ)
        finally:
            os.close(fd)


class Watchdog:
    """另一个线程：run() 快超时了说一声停在哪一行；C++ 那边没了就退出。"""

    def __init__(self, channel: Channel, log: LogStream) -> None:
        self._channel = channel
        self._log = log
        self._main = threading.main_thread().ident
        self._parent = os.getppid()
        self._running: tuple[int, str, float] | None = None  # 消息的 id、脚本名、什么时候说
        threading.Thread(target=self._watch, daemon=True).start()

    def begin(self, message_id: int, name: str, timeout_ms: float) -> None:
        self._running = (message_id, name, time.monotonic() + timeout_ms * _SLOW_AT / 1000)

    def end(self) -> None:
        self._running = None

    def _watch(self) -> None:
        told = None
        while True:
            running = self._running
            left = _POLL_SEC
            if running is not None and running is not told:
                left = min(left, max(running[2] - time.monotonic(), 0))
            time.sleep(left)
            # Windows 上由作业对象结束这个进程。
            if sys.platform != "win32" and os.getppid() != self._parent:
                os._exit(0)
            running = self._running
            if running is None or running is told or time.monotonic() < running[2]:
                continue
            told = running
            self._tell(running[0], running[1])

    def _tell(self, message_id: int, name: str) -> None:
        frames = [
            (frame, line)
            for frame, line in traceback.walk_stack(sys._current_frames()[self._main])
            if not frame.f_code.co_filename.startswith(_PACKAGE_DIR)
        ]
        filename = script.file_name(name)
        lines = [line for frame, line in frames if frame.f_code.co_filename == filename]
        # 先说是哪一行，再写日志：脚本一直占着解释器时，每碰一次文件都要等它让出来，Windows 上一次
        # 十几毫秒，等日志写完可能已经超时了。
        self._channel.send({"id": message_id, "type": "slow", "line": lines[0] if lines else None})
        text = "".join(traceback.StackSummary.extract(reversed(frames)).format())
        self._log.write(f"run() takes too long, it is here now:\n{text}")


_PACKAGE_DIR = os.path.dirname(os.path.abspath(__file__))


class Worker:
    def __init__(self, channel: Channel, log: LogStream) -> None:
        self._channel = channel
        self._log = log
        self._watchdog = Watchdog(channel, log)
        self._name = ""
        self._operator: declare.Operator | None = None
        self._input = SharedMemory(writable=False)
        self._output = SharedMemory(writable=True)

    def serve(self) -> None:
        self._channel.send({"type": "ready", "protocol": PROTOCOL})
        while (message := self._channel.receive()) is not None:
            reply = self._handle(message)
            if reply is None:
                return
            self._channel.send({"id": message["id"], **reply})

    def _handle(self, message: dict[str, Any]) -> dict[str, Any] | None:
        if message["type"] == "run":
            return self._run(message)
        try:
            if message["type"] == "versions":
                return {"versions": _versions()}
            if message["type"] == "describe":
                cls = script.load(message["name"], message["source"])
                return {"info": declare.describe(cls)}
            if message["type"] == "init":
                self._init(message)
                return {}
        except BaseException as e:  # 脚本里的 sys.exit() 也算出错，不能让它结束进程
            return {"error": self._report(e, message.get("name", ""))}
        return {"error": {"message": "unknown message", "line": None, "traceback": ""}}

    def _init(self, message: Mapping[str, Any]) -> None:
        self._name = message["name"]
        operator = declare.create(script.load(self._name, message["source"]), message["params"])
        operator.init()
        self._operator = operator
        # 模型、模板以后一直都在，不用每次都查一遍它们是不是垃圾。
        gc.collect()
        gc.freeze()

    def _run(self, message: Mapping[str, Any]) -> dict[str, Any] | None:
        reader = None
        self._watchdog.begin(message["id"], self._name, message["timeout_ms"])
        try:
            reader = codec.ImageReader(self._input.open(message["in"]))
            reply = self._run_script(message, reader)
        except BaseException as e:
            reply = {"error": self._report(e, self._name)}
        finally:
            self._watchdog.end()
        # 到这里 _run_script 的变量和异常都没了，图还在的话就是脚本留着的。
        if reply is not None:
            reply["kept"] = reader is not None and reader.kept()
        return reply

    def _run_script(
        self, message: Mapping[str, Any], reader: codec.ImageReader
    ) -> dict[str, Any] | None:
        operator = self._operator
        if operator is None:
            raise declare.ScriptError("init() was not called")
        inputs = {
            port.name: codec.decode_value(port.type, value, reader)
            for port, value in zip(operator.inputs, message["inputs"], strict=True)
        }
        start = time.perf_counter()
        result = operator.run(**inputs)
        elapsed_ms = (time.perf_counter() - start) * 1000
        images = codec.ImageWriter()
        outputs = codec.encode_outputs(type(operator), result, images)
        if images.size:
            block = message["out"]
            if block is None or block["size"] < images.size:
                self._channel.send({"id": message["id"], "need": images.size})
                answer = self._channel.receive()
                if answer is None:
                    return None
                block = answer["out"]
            images.write(self._output.open(block))
        return {"outputs": outputs, "ms": elapsed_ms}

    def _report(self, exc: BaseException, name: str) -> dict[str, Any]:
        error = script.explain(exc, name)
        self._log.write(error["traceback"])
        return error


def _versions() -> dict[str, str | None]:
    try:
        import cv2

        opencv = cv2.__version__
    except ImportError:
        opencv = None
    return {
        "python": ".".join(map(str, sys.version_info[:3])),
        "numpy": np.__version__,
        "opencv": opencv,
    }


def _take_stdio() -> tuple[int, int]:
    """把标准输入、输出换成只有这里知道的两个文件描述符，返回它们。

    之后脚本和 C 库往标准输出写的都进日志，弄不乱消息；读标准输入读到空的。
    """
    stdin, stdout = os.dup(0), os.dup(1)
    null = os.open(os.devnull, os.O_RDONLY)
    os.dup2(null, 0)
    os.close(null)
    os.dup2(2, 1)
    return stdin, stdout


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--packages")
    args = parser.parse_args()
    if args.packages:
        sys.path.append(args.packages)  # 放在最后，换不掉软件自带的包
    channel = Channel(*_take_stdio())
    log = LogStream(2)
    sys.stdout = sys.stderr = log
    faulthandler.enable(log.fileno())  # 崩溃时把停在哪一行写进日志
    Worker(channel, log).serve()
    log.finish()
    # 正常退出，脚本打开的文件会写完。脚本自己开的线程不停、退不出去时，由 C++ 那边结束这个进程。


if __name__ == "__main__":
    main()
