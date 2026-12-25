# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""运行一个脚本，找出里面的算子；出错时说清楚是第几行。"""
from __future__ import annotations

import ast
import linecache
import sys
import traceback
from pathlib import Path
from types import ModuleType
from typing import Any

from openinspect.declare import Operator, ScriptError

_PACKAGE_DIR = str(Path(__file__).resolve().parent)
_MAX_MESSAGE = 2000
_MAX_TRACEBACK = 64 * 1024


def file_name(name: str) -> str:
    """报错里显示的文件名。"""
    return f"{name}.py"


def load(name: str, source: str) -> type[Operator]:
    """运行脚本最外层的代码，返回里面的算子。"""
    source = source.removeprefix("\ufeff")
    filename = file_name(name)
    # 报错时要显示那一行的内容，可是脚本不在这个位置，先放进缓存。修改时间是 None 表示不去核对文件。
    linecache.cache[filename] = (len(source), None, source.splitlines(keepends=True), filename)
    tree = ast.parse(source, filename)
    code = compile(tree, filename, "exec", dont_inherit=True)
    # 换个名字，脚本叫 cv2.py 时里面的 import cv2 才不会找到它自己。
    module = ModuleType(f"openinspect_script_{name}")
    module.__file__ = filename
    sys.modules[module.__name__] = module
    exec(code, module.__dict__)

    found = [
        value
        for value in vars(module).values()
        if isinstance(value, type)
        and issubclass(value, Operator)
        and value.__module__ == module.__name__
    ]
    # 脚本自己写的基类不算。
    operators = [c for c in dict.fromkeys(found) if not any(c in o.__mro__[1:] for o in found)]
    if not operators:
        raise ScriptError("there is no operator: write a class that derives from oi.Operator")
    if len(operators) > 1:
        names = ", ".join(c.__name__ for c in operators)
        raise ScriptError(
            f"one file is one operator, but there are {len(operators)}: {names}",
            _class_line(tree, operators[1].__name__),
        )
    if operators[0].run is Operator.run:
        raise ScriptError(
            f"{operators[0].__name__} has no run()", _class_line(tree, operators[0].__name__)
        )
    return operators[0]


def _class_line(tree: ast.AST, name: str) -> int | None:
    lines = [n.lineno for n in ast.walk(tree) if isinstance(n, ast.ClassDef) and n.name == name]
    return max(lines, default=None)


def explain(exc: BaseException, name: str) -> dict[str, Any]:
    """{"message", "line", "traceback"}：一句话，脚本的第几行（不知道时是 None），完整的报错。"""
    filename = file_name(name)
    detail = traceback.TracebackException.from_exception(exc)
    _only_script_frames(detail, set())
    if isinstance(exc, ScriptError):
        message, line = str(exc), exc.line
    elif isinstance(exc, SyntaxError) and exc.filename == filename:
        message, line = f"{type(exc).__name__}: {exc.msg}", exc.lineno
    else:
        message, line = " ".join("".join(detail.format_exception_only()).split()), None
    if line is None:
        in_script = [frame.lineno for frame in detail.stack if frame.filename == filename]
        line = in_script[-1] if in_script else None
    text = "".join(detail.format())
    return {
        "message": _clean(message)[:_MAX_MESSAGE],
        "line": line,
        "traceback": _clean(text)[-_MAX_TRACEBACK:],
    }


def _only_script_frames(detail: traceback.TracebackException, seen: set[int]) -> None:
    """去掉这个包自己的调用，写脚本的人用不着看。"""
    if id(detail) in seen:
        return
    seen.add(id(detail))
    detail.stack[:] = [f for f in detail.stack if not f.filename.startswith(_PACKAGE_DIR)]
    for other in (detail.__cause__, detail.__context__):
        if other is not None:
            _only_script_frames(other, seen)


def _clean(text: str) -> str:
    return text.encode("utf-8", "replace").decode("utf-8")
