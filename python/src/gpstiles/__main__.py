"""Console entry point (`gpstiles` on PATH) that execs the bundled stripped C binary directly."""
from __future__ import annotations

import os
import sys

from ._binary import find_binary


def main() -> None:
    bin_path = str(find_binary())
    os.execv(bin_path, [bin_path, *sys.argv[1:]])


if __name__ == "__main__":
    main()
