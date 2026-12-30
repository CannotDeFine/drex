"""Locate the Python compute SDK for both in-tree and installed tools."""

from pathlib import Path
import sys


def load_sdk():
    here = Path(__file__).resolve().parent
    library = here.parent / "python" if here.name == "scripts" else here / "@DREX_SDK_PATH@"
    if not (library / "drex" / "__init__.py").is_file():
        raise RuntimeError("missing DReX Python SDK; rebuild or reinstall the tools")
    sys.path.insert(0, str(library))
    import drex
    return drex
