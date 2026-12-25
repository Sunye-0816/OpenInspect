# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""openinspect/worker.py 的测试：起真的进程，这里当 C++ 那一头。"""
from __future__ import annotations

import json
import subprocess
import sys
import time
from collections.abc import Callable, Iterator
from multiprocessing.shared_memory import SharedMemory
from pathlib import Path
from typing import Any

import numpy as np
import pytest

import openinspect

WORKER = Path(openinspect.__file__).with_name("worker.py")


class Host:
    def __init__(self, tmp_path: Path, *args: str) -> None:
        self.log = tmp_path / "log.txt"
        self.blocks: list[SharedMemory] = []
        with self.log.open("wb") as log:
            self.process = subprocess.Popen(
                [sys.executable, "-I", "-X", "utf8", "-u", str(WORKER), *args],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=log,
                cwd=tmp_path,
            )
        self.next_id = 0
        assert self.receive() == {"type": "ready", "protocol": 1}

    def send(self, message: dict[str, Any]) -> None:
        assert self.process.stdin is not None
        self.process.stdin.write(json.dumps(message).encode() + b"\n")
        self.process.stdin.flush()

    def receive(self) -> dict[str, Any]:
        assert self.process.stdout is not None
        line = self.process.stdout.readline()
        assert line, self.log.read_text("utf-8")
        return json.loads(line)

    def ask(self, kind: str, **fields: Any) -> dict[str, Any]:
        self.next_id += 1
        self.send({"id": self.next_id, "type": kind, **fields})
        reply = self.receive()
        assert reply.pop("id") == self.next_id
        return reply

    def init(self, source: str, name: str = "sample", **params: Any) -> dict[str, Any]:
        return self.ask("init", name=name, source=source, params=params)

    def run(self, *inputs: Any, timeout_ms: float = 60000, **blocks: Any) -> dict[str, Any]:
        blocks = {"in": blocks.get("input"), "out": blocks.get("output")}
        return self.ask("run", timeout_ms=timeout_ms, inputs=inputs, **blocks)

    def block(self, size: int) -> tuple[SharedMemory, dict[str, Any]]:
        block = SharedMemory(create=True, size=size)
        self.blocks.append(block)
        return block, {"name": block._name, "size": size}  # type: ignore[attr-defined]

    def image(self, image: np.ndarray) -> tuple[dict[str, Any], dict[str, Any]]:
        """放进一块新的内存，返回 (内存, 图的写法)。"""
        block, spec = self.block(image.nbytes)
        np.ndarray(image.shape, image.dtype, block.buf)[...] = image
        return spec, {
            "offset": 0, "width": image.shape[1], "height": image.shape[0], "channels": 1,
            "depth": "u8",
        }  # fmt: skip

    def wait_log(self, text: str) -> None:
        """等日志里有 text：说完是哪一行才写日志。"""
        deadline = time.monotonic() + 10
        while text not in self.log.read_text("utf-8"):
            assert time.monotonic() < deadline, self.log.read_text("utf-8")
            time.sleep(0.01)

    def close(self) -> None:
        assert self.process.stdin is not None and self.process.stdout is not None
        if self.process.poll() is None:
            self.process.stdin.close()
            assert self.process.wait(10) == 0
        self.process.stdout.close()
        while self.blocks:
            block = self.blocks.pop()
            block.close()
            block.unlink()


@pytest.fixture
def start(tmp_path: Path) -> Iterator[Callable[..., Host]]:
    hosts: list[Host] = []

    def make(*args: str) -> Host:
        hosts.append(Host(tmp_path, *args))
        return hosts[-1]

    yield make
    for host in hosts:
        host.close()


INVERT = """
import numpy as np
import openinspect as oi

class Invert(oi.Operator):
    inputs = [oi.Port("image", oi.Image)]
    outputs = [oi.Port("image", oi.Image), oi.Port("mean", float)]
    params = [oi.Param("keep", False)]

    def init(self):
        print("准备好了")
        self.kept = []

    def run(self, image):
        if self.keep:
            self.kept.append(image[1:, 1:])
        return {"image": 255 - image, "mean": image.mean()}
"""


def test_versions_and_describe(start: Callable[..., Host]) -> None:
    host = start()
    versions = host.ask("versions")["versions"]
    assert versions["python"] == ".".join(map(str, sys.version_info[:3]))
    assert versions["numpy"] == np.__version__
    info = host.ask("describe", name="invert", source=INVERT)["info"]
    assert [port["type"] for port in info["outputs"]] == ["Image", "double"]
    # 一个写错的不影响后面的，退出、改标准输出也不行。
    bad = host.ask("describe", name="bad", source="import sys\nsys.stdout = None\nexit(1)")
    assert (bad["error"]["message"], bad["error"]["line"]) == ("SystemExit: 1", 3)
    assert host.ask("describe", name="invert", source=INVERT)["info"] == info
    assert "unknown message" in host.ask("dance")["error"]["message"]


def test_images_go_through_shared_memory(start: Callable[..., Host]) -> None:
    host = start()
    assert host.init(INVERT) == {}
    image = np.arange(35, dtype=np.uint8).reshape(5, 7)
    block, spec = host.image(image)

    # 没给输出的内存，要一块再写。
    reply = host.run(spec, input=block)
    assert reply == {"need": 35}
    out, out_block = host.block(100)
    host.send({"id": host.next_id, "type": "output", "out": out_block})
    reply = host.receive()
    assert reply["outputs"] == [
        {"offset": 0, "width": 7, "height": 5, "channels": 1, "depth": "u8"},
        17.0,
    ]
    assert reply["kept"] is False
    assert 0 <= reply["ms"] < 5000
    assert np.array_equal(np.ndarray((5, 7), np.uint8, out.buf), 255 - image)

    # 两块内存接着用。
    np.ndarray((5, 7), np.uint8, host.blocks[0].buf)[...] = 9
    assert host.run(spec, input=block, output=out_block)["outputs"][1] == 9.0
    assert out.buf[34] == 246
    # 换一块大的。
    block, spec = host.image(np.full((20, 30), 3, np.uint8))
    assert host.run(spec, input=block, output=out_block) == {"need": 600}
    _, out_block = host.block(600)
    host.send({"id": host.next_id, "type": "output", "out": out_block})
    assert host.receive()["outputs"][1] == 3.0
    assert "准备好了" in host.log.read_text("utf-8")


def test_a_kept_input_is_reported(start: Callable[..., Host]) -> None:
    host = start()
    host.init(INVERT, keep=True)
    block, spec = host.image(np.zeros((4, 4), np.uint8))
    _, out = host.block(100)
    assert host.run(spec, input=block, output=out)["kept"] is True


BREAKS = """
import ctypes, os, sys, time
import openinspect as oi

class Breaks(oi.Operator):
    inputs = [oi.Port("how", str), oi.Port("image", oi.Image)]
    outputs = [oi.Port("n", int)]

    def run(self, how, image):
        if how == "raise":
            raise ValueError("bad\\n  part")
        if how == "bad result":
            return "x"
        if how == "exit":
            sys.exit()
        if how == "print":
            print("一行")
            sys.stderr.write("半行")
            os.write(1, b"from C\\n")
            sys.stdout.buffer.write(b"raw\\n")
            return len(sys.stdin.read())
        if how == "slow":
            while image[0, 0] == 0:
                pass
        if how == "crash":
            ctypes.string_at(0)
        return 1
"""


def test_errors_keep_the_process(start: Callable[..., Host]) -> None:
    host = start()
    block, spec = host.image(np.ones((2, 2), np.uint8))
    assert host.run("ok", spec, input=block)["error"]["message"] == "init() was not called"
    host.init(BREAKS, "breaks")

    reply = host.run("raise", spec, input=block)
    assert reply["error"]["message"] == "ValueError: bad part"
    assert reply["error"]["line"] == 11
    assert reply["kept"] is False
    assert 'raise ValueError("bad' in reply["error"]["traceback"]
    reply = host.run("bad result", spec, input=block)
    assert reply["error"]["message"] == 'output "n" must be an integer, not str'
    assert host.run("exit", spec, input=block)["error"]["line"] == 15
    assert host.run("print", spec, input=block)["outputs"] == [0]
    assert host.run("ok", spec, input=block)["outputs"] == [1]

    host.close()
    lines = host.log.read_text("utf-8").splitlines()
    assert [line for line in lines if line.endswith(" ValueError: bad")]
    assert "from C" in lines
    assert "raw" in lines
    stamped = [line for line in lines if line.endswith(" 一行") or line.endswith(" 半行")]
    assert len(stamped) == 2
    assert stamped[0][:2] == "20" and stamped[0][19] == "."


def test_a_slow_run_says_where_it_is(start: Callable[..., Host]) -> None:
    host = start()
    host.init(BREAKS, "breaks")
    block, spec = host.image(np.zeros((2, 2), np.uint8))
    reply = host.run("slow", spec, input=block, timeout_ms=200)
    assert reply["type"] == "slow"
    assert reply["line"] in (22, 23)
    host.wait_log(f'File "breaks.py", line {reply["line"]}, in run')
    host.blocks[0].buf[0] = 1  # 放它出来
    assert host.receive()["outputs"] == [1]
    # 说过一次就够了；下一次照常。
    assert host.run("ok", spec, input=block, timeout_ms=200)["outputs"] == [1]
    assert host.log.read_text("utf-8").count("it is here now") == 1


def test_a_busy_script_does_not_delay_the_line(start: Callable[..., Host]) -> None:
    host = start()
    # 脚本一直占着解释器时，别的线程每次要等这么久才轮到，和 Windows 上一样。
    host.init("import sys\nsys.setswitchinterval(0.016)\n" + BREAKS, "breaks")
    block, spec = host.image(np.zeros((2, 2), np.uint8))
    started = time.monotonic()
    reply = host.run("slow", spec, input=block, timeout_ms=1000)
    took = time.monotonic() - started
    assert reply["type"] == "slow"
    assert reply["line"] in (24, 25)
    assert 0.8 < took < 1.0
    host.wait_log("it is here now")
    host.blocks[0].buf[0] = 1
    assert host.receive()["outputs"] == [1]


def test_a_crash_leaves_the_line_in_the_log(start: Callable[..., Host]) -> None:
    host = start()
    host.init(BREAKS, "breaks")
    block, spec = host.image(np.zeros((2, 2), np.uint8))
    host.send({"id": 9, "type": "run", "timeout_ms": 1000, "in": block, "out": None,
               "inputs": ["crash", spec]})  # fmt: skip
    assert host.process.wait(10) != 0
    assert 'File "breaks.py", line 26 in run' in host.log.read_text("utf-8")


def test_files_are_written_out_at_the_end(start: Callable[..., Host], tmp_path: Path) -> None:
    source = """
import openinspect as oi

class Record(oi.Operator):
    outputs = [oi.Port("n", int)]

    def init(self):
        self.file = open("record.txt", "w")

    def run(self):
        return self.file.write("one part")
"""
    host = start()
    assert host.init(source) == {}
    assert host.run()["outputs"] == [8]
    host.close()
    assert (tmp_path / "record.txt").read_text() == "one part"


def test_missing_input_memory_is_an_error(start: Callable[..., Host]) -> None:
    host = start()
    assert host.init(INVERT) == {}
    spec, value = host.image(np.zeros((2, 2), np.uint8))
    reply = host.run(value, input={"name": spec["name"] + "x", "size": 4})
    assert "error" in reply and reply["kept"] is False
    # Windows 上打开没有的名字会新建一块空的，不报错也不结束进程就行。
    assert host.process.poll() is None


def test_extra_packages_come_last(start: Callable[..., Host], tmp_path: Path) -> None:
    packages = tmp_path / "包"
    packages.mkdir()
    (packages / "my_extra.py").write_text("VALUE = 5\n", "utf-8")
    (packages / "numpy.py").write_text("raise ImportError('shadowed')\n", "utf-8")
    (tmp_path / "json.py").write_text("raise ImportError('shadowed')\n", "utf-8")
    host = start("--packages", str(packages))
    source = (
        "import my_extra, numpy, json\nimport openinspect as oi\n"
        "class A(oi.Operator):\n    outputs = [oi.Port('n', int)]\n"
        "    def run(self): return my_extra.VALUE\n"
    )
    assert host.init(source) == {}
    assert host.run()["outputs"] == [5]


@pytest.mark.skipif(sys.platform == "win32", reason="the job object does this on Windows")
def test_the_process_ends_when_its_parent_dies(tmp_path: Path) -> None:
    source = BREAKS.replace("while image[0, 0] == 0", "while True")
    init = {"id": 1, "type": "init", "name": "breaks", "source": source, "params": {}}
    run = {"id": 2, "type": "run", "timeout_ms": 60000, "in": None, "out": None,
           "inputs": ["slow", None]}  # fmt: skip
    # 中间的进程起它，让它进死循环，自己退出。管道的写端留在这里，标准输入不会断。
    parent = (
        "import subprocess, sys, os\n"
        f"p = subprocess.Popen({[sys.executable, '-I', '-u', str(WORKER)]!r},"
        " stdin=0, stdout=subprocess.PIPE)\n"
        "p.stdout.readline(); p.stdout.readline(); print(p.pid, flush=True); os._exit(0)\n"
    )
    process = subprocess.Popen(
        [sys.executable, "-c", parent],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=(tmp_path / "log.txt").open("wb"),
    )
    assert process.stdin is not None and process.stdout is not None
    process.stdin.write((json.dumps(init) + "\n" + json.dumps(run) + "\n").encode())
    process.stdin.flush()
    pid = int(process.stdout.readline())
    process.wait(10)
    for _ in range(100):
        if not _alive(pid):
            break
        time.sleep(0.05)
    assert not _alive(pid)
    process.stdin.close()
    process.stdout.close()


def _alive(pid: int) -> bool:
    state = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True)
    return bool(state.stdout.strip()) and not state.stdout.startswith("Z")
