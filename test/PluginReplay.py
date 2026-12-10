"""Exercise installation discovery and the measured reader in a clean process."""
import hashlib
import ctypes
import errno
import os
from pathlib import Path
import shutil
import sys
import tempfile

from compilerinfra import Compiler
from compilerinfra.measured import unpack


def run(product, plugin, prefix):
    # Use the installation layout; the original build keeps its plugin separate
    # so explicit discovery is exercised independently by PluginTests.cpp.
    library = prefix / product.name
    shutil.copy2(product, library)
    installed = prefix / "sample_product.plugins"
    installed.mkdir()
    shutil.copy2(plugin, installed)
    assets = prefix / "sample_product.assets" / "frontend" / "mlir"
    shutil.copytree(Path(__file__).parent / "plugin_product" / "frontend" / "mlir", assets)
    ir = b"module { %c = arith.constant 11 : i32 }"
    with Compiler(library) as compiler:
        description = compiler.describe()
        plugins = description["plugins"]
        assert [p["name"] for p in plugins] == ["sample"]
        assert plugins[0]["summary"] == "Emit a sum for each integer constant"
        assert description["components"]["plugin/sample::double"]["operations"] == ["arith.constant"]
        checkpoint, _ = compiler.compile(ir, exit="text", through="math@selected", text=True, explain=True)
        package, _ = compiler.compile_replay(checkpoint, exit="text", after="math@selected")
        assert unpack(package)[0]["root_sha256"] == hashlib.sha256(ir).hexdigest()
        edited = checkpoint.replace(b"constant 11", b"constant 13")
        assert edited != checkpoint
        package, report = compiler.compile_replay(edited, exit="text", after="math@selected")
        header, payload = unpack(package)
        assert b"13" in payload and b"sample_add" in payload
        assert any(
            event["action"] == "pattern_match_failure"
            and event["boundary"] == "text@ready"
            and event["operation"] == "arith.constant"
            and event["reason"] == "sample conversion declined"
            for event in report["events"]
        )
        assert header["replayed_from"] == report["replayed_from"] == "math@selected"
        assert header["root_sha256"] == hashlib.sha256(edited).hexdigest()
        # A valid caller-supplied root overrides the handle's known origin.
        package, report = compiler.compile_replay(checkpoint, exit="text", after="math@selected",
                                                  root_sha256="a" * 64)
        assert unpack(package)[0]["root_sha256"] == "a" * 64
        again, _ = compiler.compile(ir + b" // same IR", exit="text", through="math@selected",
                                    text=True, explain=True)
        assert again == checkpoint
        package, _ = compiler.compile_replay(again, exit="text", after="math@selected")
        assert unpack(package)[0]["root_sha256"] == hashlib.sha256(again).hexdigest()
        raw = compiler.compile(ir, exit="text", through="math@selected")
        assert compiler.compile_replay(raw, exit="text", after="math@selected")[0].startswith(b"CIMEAS1\n")
    with Compiler(library, {"disabled_plugins": ["sample"]}) as compiler:
        assert not compiler.describe()["plugins"]
        assert b"sample_add" not in compiler.compile(ir, exit="text")
    if sys.platform.startswith("linux"):
        assert str(installed / plugin.name) not in Path("/proc/self/maps").read_text()
    installed.rename(prefix / "saved_plugins")
    with Compiler(library) as compiler:
        assert not compiler.describe()["plugins"]
    installed.touch()
    try:
        Compiler(library)
    except ValueError as error:
        assert str(installed) in str(error)
        assert os.strerror(errno.ENOTDIR) in str(error)
    else:
        raise AssertionError("a file at the plugin scan path must be reported")


if __name__ == "__main__":
    global_abi = ctypes.CDLL(sys.argv[3], mode=ctypes.RTLD_GLOBAL)
    assert ctypes.CDLL(None).ci_abi_version() == 99
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(sys.argv[1]), Path(sys.argv[2]), Path(tmp))
