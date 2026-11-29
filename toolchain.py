"""Find the LLVM 10.0.1 tools used by a RIST entry point."""
import os
import re
import subprocess
import sys
from pathlib import Path


def llvm_bin_dir(*tools):
    default = Path(__file__).resolve().parent / "../../build/bin"
    directory = Path(os.environ.get("LLVM_BIN_DIR") or default).resolve()
    for name in tools:
        path = directory / name
        try:
            probe = subprocess.run([path, "--version"], capture_output=True, text=True, check=True)
        except OSError as error:
            sys.exit(f"Cannot execute {path}: {error.strerror}. Set LLVM_BIN_DIR to the LLVM 10.0.1 bin directory.")
        except subprocess.CalledProcessError as error:
            sys.exit(f"{path} --version failed (exit {error.returncode}): {error.stderr.strip()}")
        output = probe.stdout.strip()
        if name == "llvm-config":
            version = output
        else:
            match = re.search(r"\b(?:LLVM|clang) version (\S+)", output)
            version = match[1] if match else output
        if version != "10.0.1":
            sys.exit(f"Expected LLVM 10.0.1 from {path}, got {version!r}. Check LLVM_BIN_DIR.")
    return directory


if __name__ == "__main__":
    print(llvm_bin_dir(*sys.argv[1:]))
