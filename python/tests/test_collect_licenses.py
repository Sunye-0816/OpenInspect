# Copyright 2026 The OpenInspect Authors
# SPDX-License-Identifier: Apache-2.0
"""tools/collect_licenses.py 的单元测试（只用标准库和 pytest）。"""
from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOLS_DIR = REPO_ROOT / "tools"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from collect_licenses import DEFAULT_REGISTRY, collect_notices, main  # noqa: E402


def _write_file(path: Path, content: str | bytes) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    if isinstance(content, bytes):
        path.write_bytes(content)
    else:
        path.write_text(content, encoding="utf-8")
    return path


def _write_registry(path: Path, deps: list[dict[str, str]]) -> Path:
    _write_file(path, json.dumps({"dependencies": deps}, ensure_ascii=False, indent=2))
    return path


def _sample_registry() -> list[dict[str, str]]:
    return [
        {
            "name": "zlib",
            "kind": "cpp",
            "license": "Zlib",
            "use": "link-dynamic",
            "status": "approved",
            "url": "https://github.com/madler/zlib",
        },
        {
            "name": "nlohmann-json",
            "kind": "cpp-vendored",
            "license": "MIT",
            "use": "link-static",
            "status": "approved",
            "url": "https://github.com/nlohmann/json",
        },
        {
            "name": "shape_based_matching (subpixel branch)",
            "kind": "cpp-vendored",
            "license": "BSD-2-Clause",
            "use": "link-static",
            "status": "approved",
            "url": "https://github.com/meiqua/shape_based_matching",
        },
        {
            "name": "MIPP (bundled in shape_based_matching)",
            "kind": "cpp-vendored",
            "license": "MIT AND Zlib",
            "use": "link-static",
            "status": "approved",
            "url": "https://github.com/aff3ct/MIPP",
        },
        {
            "name": "SQLite",
            "kind": "cpp-vendored",
            "license": "blessing",
            "use": "link-static",
            "status": "approved",
            "url": "https://sqlite.org/",
        },
        {
            "name": "react",
            "kind": "npm",
            "license": "MIT",
            "use": "link-static",
            "status": "approved",
            "url": "https://github.com/facebook/react",
        },
        {
            "name": "@xyflow/react",
            "kind": "npm",
            "license": "MIT",
            "use": "link-static",
            "status": "approved",
            "url": "https://github.com/xyflow/xyflow",
        },
        {
            "name": "vite",
            "kind": "npm",
            "license": "MIT",
            "use": "tooling-only",
            "status": "approved",
            "url": "https://github.com/vitejs/vite",
        },
        {
            "name": "NSIS",
            "kind": "tool",
            "license": "Zlib",
            "use": "link-static",
            "status": "approved",
            "url": "https://nsis.sourceforge.io/",
        },
        {
            "name": "Microsoft Visual C++ Redistributable",
            "kind": "runtime",
            "license": "LicenseRef-Microsoft-VC-Redist",
            "use": "link-dynamic",
            "status": "approved",
            "url": "https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist",
        },
        {
            "name": "pending-lib",
            "kind": "cpp",
            "license": "MIT",
            "use": "link-static",
            "status": "pending",
            "url": "https://example.invalid/pending",
        },
        {
            "name": "train-only-lib",
            "kind": "python",
            "license": "Apache-2.0",
            "use": "training-only",
            "status": "approved",
            "url": "https://example.invalid/train",
        },
        {
            "name": "weights-lib",
            "kind": "weights",
            "license": "Apache-2.0",
            "use": "weights",
            "status": "approved",
            "url": "https://example.invalid/weights",
        },
    ]


def test_all_matching_modes_and_crlf_deterministic(tmp_path: Path) -> None:
    registry = _write_registry(tmp_path / "deps.json", _sample_registry())
    stage = tmp_path / "stage_core"
    _write_file(stage / "licenses/OpenInspect/LICENSE", "Apache 2.0 text\n")
    _write_file(stage / "licenses/vcpkg/zlib/copyright", "zlib license text\n")
    _write_file(stage / "licenses/ui/licenses.txt", "react + xyflow bundled licenses\n")
    _write_file(stage / "licenses/nlohmann_json/LICENSE.MIT", "nlohmann MIT\n")
    _write_file(stage / "licenses/shape_based_matching/LICENSE", "sbm BSD\n")
    _write_file(stage / "licenses/shape_based_matching/NOTICE.md", "sbm notice with MIPP\n")
    _write_file(stage / "licenses/sqlite/NOTICE.md", "SQLite public domain\n")
    _write_file(stage / "licenses/NSIS/COPYING", "NSIS zlib copy\n")

    out = tmp_path / "THIRD-PARTY-NOTICES.txt"
    rc = main(
        [
            "--version",
            "0.1.0",
            "--out",
            str(out),
            "--registry",
            str(registry),
            "--vc-redist",
            "14.44.35211.0",
            str(stage),
        ]
    )
    assert rc == 0

    raw = out.read_bytes()
    assert not raw.startswith(b"\xef\xbb\xbf")  # 不带 BOM
    # 全部为 CRLF，不存在裸 LF 或裸 CR
    assert b"\r\n" in raw
    assert b"\n" not in raw.replace(b"\r\n", b"")
    assert b"\r" not in raw.replace(b"\r\n", b"")

    text = raw.decode("utf-8")
    assert text.startswith("OpenInspect 0.1.0\r\nLicense: Apache-2.0\r\n")
    assert "licenses\\OpenInspect\\" in text

    # OpenInspect 不进第三方清单，vite（tooling-only）也不进
    notices_section, texts_section = text.split("License Texts\r\n", 1)
    assert "vite" not in notices_section
    assert "Apache 2.0 text" not in texts_section

    # 清单包含每种映射和 bundled MIPP 与 VC++ 运行库，且按名字不区分大小写排序
    expected_order = [
        "@xyflow/react",
        "Microsoft Visual C++ Redistributable",
        "MIPP (bundled in shape_based_matching)",
        "nlohmann-json",
        "NSIS",
        "react",
        "shape_based_matching (subpixel branch)",
        "SQLite",
        "zlib",
    ]
    positions = [notices_section.index(f"\r\n{name}\r\n") for name in expected_order]
    assert positions == sorted(positions)
    assert "14.44.35211.0" in notices_section
    assert (
        "安装程序在缺少或版本较旧时把它作为独立的系统组件装上，许可条款见它自己的安装程序"
        in notices_section
    )

    # 共享同一文件的项（ui 与 bundled MIPP）全文只附一次，且顺序与清单首次出现一致
    assert texts_section.count(r"licenses\ui\licenses.txt") == 1
    assert texts_section.count(r"licenses\shape_based_matching\LICENSE") == 1
    assert texts_section.count(r"licenses\shape_based_matching\NOTICE.md") == 1
    file_order = [
        r"licenses\ui\licenses.txt",
        r"licenses\shape_based_matching\LICENSE",
        r"licenses\shape_based_matching\NOTICE.md",
        r"licenses\nlohmann_json\LICENSE.MIT",
        r"licenses\NSIS\COPYING",
        r"licenses\sqlite\NOTICE.md",
        r"licenses\vcpkg\zlib\copyright",
    ]
    file_positions = [texts_section.index(p) for p in file_order]
    assert file_positions == sorted(file_positions)

    # 同样的输入再次生成，字节级完全一致
    text2, errors2 = collect_notices("0.1.0", [stage], registry, vc_redist_version="14.44.35211.0")
    assert not errors2
    assert text2 is not None
    assert text2.encode("utf-8") == raw


def test_merge_two_dirs_and_conflict(tmp_path: Path) -> None:
    registry = _write_registry(tmp_path / "deps.json", _sample_registry())
    dir_a = tmp_path / "a"
    dir_b = tmp_path / "b"
    dir_no_lic = tmp_path / "camera"
    dir_no_lic.mkdir()

    _write_file(dir_a / "licenses/vcpkg/zlib/copyright", "same zlib text\n")
    _write_file(dir_a / "licenses/nlohmann_json/LICENSE.MIT", "mit a\n")
    _write_file(dir_b / "licenses/vcpkg/zlib/copyright", "same zlib text\n")
    _write_file(dir_b / "licenses/sqlite/NOTICE.md", "sqlite notice\n")

    text_ab, err_ab = collect_notices("0.1.0", [dir_a, dir_b, dir_no_lic], registry)
    text_ba, err_ba = collect_notices("0.1.0", [dir_no_lic, dir_b, dir_a], registry)
    assert not err_ab and not err_ba
    assert text_ab == text_ba
    assert text_ab is not None
    assert "nlohmann-json" in text_ab and "SQLite" in text_ab and "zlib" in text_ab

    # 同名文件内容不一致时报错
    _write_file(dir_b / "licenses/vcpkg/zlib/copyright", "different zlib text\n")
    text_bad, err_bad = collect_notices("0.1.0", [dir_a, dir_b], registry)
    assert text_bad is None
    assert any("conflicting content" in e and "licenses/vcpkg/zlib/copyright" in e for e in err_bad)


def test_error_reporting_collects_all_problems(tmp_path: Path) -> None:
    registry = _write_registry(tmp_path / "deps.json", _sample_registry())
    stage = tmp_path / "stage"
    _write_file(stage / "licenses/unknown_pkg/LICENSE", "mystery\n")
    _write_file(stage / "licenses/pending-lib/LICENSE", "pending\n")
    _write_file(stage / "licenses/train-only-lib/LICENSE", "train\n")
    _write_file(stage / "licenses/weights-lib/LICENSE", "weights\n")
    _write_file(stage / "licenses/vite/LICENSE", "tooling\n")
    (stage / "licenses/nlohmann_json").mkdir(parents=True)  # 空目录

    out = tmp_path / "out.txt"
    rc = main(["--version", "0.1.0", "--out", str(out), "--registry", str(registry), str(stage)])
    assert rc != 0
    assert not out.exists()

    text, errors = collect_notices("0.1.0", [stage], registry)
    assert text is None
    joined = "\n".join(errors)
    assert "unknown_pkg" in joined
    assert "pending-lib" in joined and "pending" in joined
    assert "train-only-lib" in joined and "training-only" in joined
    assert "weights-lib" in joined and "weights" in joined
    assert "vite" in joined and "tooling-only" in joined
    assert "empty license directory: 'licenses/nlohmann_json'" in joined


def test_vendored_licenses_can_ship(tmp_path: Path) -> None:
    """third_party/ 下每个带许可证的目录都会装进安装包，登记表里要有，而且是能随程序发的。"""
    stage = tmp_path / "stage"
    names = []
    for lic in sorted((REPO_ROOT / "third_party").glob("*/LICENSE*")):
        if lic.is_file():
            names.append(lic.parent.name)
            _write_file(stage / f"licenses/{lic.parent.name}/{lic.name}", lic.read_bytes())
    assert "pp-ocrv6" in names

    text, errors = collect_notices("0.1.0", [stage], DEFAULT_REGISTRY)
    assert errors == []
    assert text is not None and "PP-OCRv6 models" in text


def test_vcpkg_dll_check(tmp_path: Path) -> None:
    registry = _write_registry(tmp_path / "deps.json", _sample_registry())
    vcpkg = tmp_path / "vcpkg_installed"
    _write_file(
        vcpkg / "vcpkg/info/zlib_1.3.1_x64-windows.list",
        "x64-windows/bin/zlib1.dll\nx64-windows/share/zlib/copyright\n",
    )
    _write_file(
        vcpkg / "vcpkg/info/unlicensed_1.0_x64-windows.list",
        "x64-windows/bin/extra.dll\n",
    )

    core = tmp_path / "core"
    cam = tmp_path / "camera"
    ort = tmp_path / "onnxruntime"
    ov = tmp_path / "openvino"

    _write_file(core / "licenses/vcpkg/zlib/copyright", "zlib ok\n")
    _write_file(core / "bin/oi_core.dll", b"own")
    _write_file(core / "bin/zlib1.dll", b"z")
    _write_file(cam / "bin/plugins/oi_plugin_acquire_aravis.dll", b"own")
    _write_file(cam / "bin/plugins/ZLIB1.DLL", b"z")  # 大小写不敏感
    _write_file(ort / "bin/plugins/onnxruntime/onnxruntime.dll", b"ort")
    _write_file(ov / "bin/plugins/openvino/openvino_c.dll", b"ov")

    text, errors = collect_notices("0.1.0", [core, cam, ort, ov], registry, vcpkg_installed=vcpkg)
    assert not errors
    assert text is not None

    # 1. 属于 vcpkg 包但缺少 licenses/vcpkg/<包>/
    _write_file(cam / "bin/plugins/extra.dll", b"x")
    # 2. 任何 vcpkg 清单里都没有的未知 DLL
    _write_file(core / "bin/rogue.dll", b"r")

    text_bad, err_bad = collect_notices(
        "0.1.0", [core, cam, ort, ov], registry, vcpkg_installed=vcpkg
    )
    assert text_bad is None
    joined = "\n".join(err_bad)
    assert "extra.dll" in joined and "unlicensed" in joined
    assert "rogue.dll" in joined and "does not belong" in joined

    # 即使 vcpkg info 里全是无 DLL 的纯头文件包，未知 DLL 也不能漏检
    vcpkg_hdr = tmp_path / "vcpkg_hdr"
    _write_file(
        vcpkg_hdr / "vcpkg/info/eigen3_5.0.1_x64-windows.list",
        "x64-windows/include/Eigen\n",
    )
    text_hdr, err_hdr = collect_notices("0.1.0", [core], registry, vcpkg_installed=vcpkg_hdr)
    assert text_hdr is None
    assert any("rogue.dll" in e and "does not belong" in e for e in err_hdr)


def test_python_runtime_brings_its_own_dlls(tmp_path: Path) -> None:
    """Python 算子的运行环境：DLL 不从 vcpkg 来，几个包都登记过，许可证都收进清单。"""
    vcpkg = tmp_path / "vcpkg_installed"
    _write_file(vcpkg / "vcpkg/info/zlib_1.3.1_x64-windows.list", "x64-windows/bin/zlib1.dll\n")
    core = tmp_path / "core"
    _write_file(core / "licenses/OpenInspect/LICENSE", "Apache 2.0\n")
    _write_file(core / "licenses/cpython/LICENSES/sqlite.txt", "blessing\n")
    _write_file(core / "licenses/opencv-python-headless/LICENSES/harfbuzz.txt", "Old MIT\n")
    python = tmp_path / "python"
    _write_file(python / "bin/python/runtime/python312.dll", b"py")
    _write_file(python / "bin/python/runtime/Lib/site-packages/numpy.libs/openblas.dll", b"blas")
    _write_file(python / "licenses/cpython/LICENSE.txt", "PSF\n")
    _write_file(python / "licenses/numpy/LICENSE.txt", "BSD-3-Clause\n")
    _write_file(python / "licenses/opencv-python-headless/LICENSE-3RD-PARTY.txt", "IPP\n")

    text, errors = collect_notices("0.1.0", [core, python], DEFAULT_REGISTRY, vcpkg_installed=vcpkg)
    assert errors == []
    assert text is not None
    for name in ("CPython (python-build-standalone)", "numpy", "opencv-python-headless"):
        assert f"\r\n{name}\r\n  License: " in text
    for body in ("PSF", "blessing", "BSD-3-Clause", "IPP", "Old MIT"):
        assert f"\r\n{body}\r\n" in text


def test_openssl_dll_needs_its_license(tmp_path: Path) -> None:
    """OpenSSL 的 DLL 不从 vcpkg 来，也要带着许可证。"""
    vcpkg = tmp_path / "vcpkg_installed"
    _write_file(vcpkg / "vcpkg/info/zlib_1.3.1_x64-windows.list", "x64-windows/bin/zlib1.dll\n")
    core = tmp_path / "core"
    _write_file(core / "licenses/OpenInspect/LICENSE", "Apache 2.0\n")
    _write_file(core / "bin/libssl-3-x64.dll", b"ssl")
    _write_file(core / "bin/libcrypto-3-x64.dll", b"crypto")

    text, errors = collect_notices("0.1.0", [core], DEFAULT_REGISTRY, vcpkg_installed=vcpkg)
    assert text is None
    assert sum("licenses/openssl/ is missing" in e for e in errors) == 2

    _write_file(core / "licenses/openssl/LICENSE.txt", "Apache 2.0\n")
    text, errors = collect_notices("0.1.0", [core], DEFAULT_REGISTRY, vcpkg_installed=vcpkg)
    assert errors == []
    assert text is not None and "openssl" in text


def test_real_dependencies_registry(tmp_path: Path) -> None:
    assert DEFAULT_REGISTRY.is_file()
    stage = tmp_path / "real_stage"
    _write_file(stage / "licenses/OpenInspect/LICENSE", "Apache 2.0\n")
    _write_file(stage / "licenses/nlohmann_json/LICENSE.MIT", "MIT\n")
    _write_file(stage / "licenses/shape_based_matching/LICENSE", "BSD-2\n")
    _write_file(stage / "licenses/shape_based_matching/NOTICE.md", "MIPP notice\n")
    _write_file(stage / "licenses/vcpkg/zlib/copyright", "Zlib\n")

    out = tmp_path / "THIRD-PARTY-NOTICES.txt"
    proc = subprocess.run(
        [
            sys.executable,
            str(REPO_ROOT / "tools/collect_licenses.py"),
            "--version",
            "0.1.0",
            "--out",
            str(out),
            "--vc-redist",
            "14.44.35211.0",
            str(stage),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr
    text = out.read_bytes().decode("utf-8")
    assert "nlohmann-json" in text
    assert "shape_based_matching (subpixel branch)" in text
    assert "MIPP (bundled in shape_based_matching)" in text
    assert "zlib" in text
    assert "Microsoft Visual C++ Redistributable" in text


def test_cp1252_fallback_and_isolated_python(tmp_path: Path) -> None:
    registry = _write_registry(tmp_path / "deps.json", _sample_registry())
    stage = tmp_path / "stage"
    # cp1252 字节：版权符号 0xA9（©）、短破折号 0x96（–）、右单引号 0x92（’），都不是合法 UTF-8。
    cp1252_bytes = b"Copyright \xa9 2020\x962026 Author\x92s License\n"
    _write_file(stage / "licenses/vcpkg/zlib/copyright", cp1252_bytes)

    out = tmp_path / "notices.txt"
    # 同时验证 -I（隔离模式，不把脚本目录放进 sys.path）也能正常导入 check_licenses.norm。
    proc = subprocess.run(
        [
            sys.executable,
            "-I",
            str(REPO_ROOT / "tools/collect_licenses.py"),
            "--version",
            "0.1.0",
            "--out",
            str(out),
            "--registry",
            str(registry),
            str(stage),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr
    assert "licenses/vcpkg/zlib/copyright" in proc.stderr
    assert "cp1252" in proc.stderr

    text = out.read_bytes().decode("utf-8")
    assert "Copyright © 2020–2026 Author’s License" in text
    assert "\ufffd" not in text
