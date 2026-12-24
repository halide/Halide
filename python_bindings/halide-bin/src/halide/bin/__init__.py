import ctypes
import os
from pathlib import Path


def install_dir():
    # CMake's binary payload is installed under the shared ``halide`` package.
    return str(Path(__file__).resolve().parents[1])


_root = Path(install_dir())
# In pip wheels, Halide.dll / libHalide lives under site-packages/halide/{bin,lib}.
# In monolithic CMake installs (lib/python3/site-packages/halide), it lives at
# the install prefix three levels above site-packages/halide.
_search_roots = [_root]
if len(_root.parents) > 3:
    _search_roots.append(_root.parents[3])

for _candidate_root in _search_roots:
    _bin_dir = _candidate_root / "bin"
    if hasattr(os, "add_dll_directory") and _bin_dir.is_dir():
        os.add_dll_directory(str(_bin_dir))

for _candidate_root in _search_roots:
    for _relpath in (
        "bin/Halide.dll",
        "lib/libHalide.dylib",
        "lib64/libHalide.so",
        "lib/libHalide.so",
    ):
        _library = _candidate_root / _relpath
        if _library.exists():
            ctypes.CDLL(str(_library))
            break
    else:
        continue
    break
