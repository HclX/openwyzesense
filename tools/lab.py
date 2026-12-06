#!/usr/bin/env python3
"""Check a hardware bench's lab.toml (docs/lab.md) without touching any radio or flash:

uv run python tools/lab.py check [--lab PATH] [--probe]
uv run python tools/lab.py resolve ROLE [ROLE...]
uv run python tools/lab.py roles
"""

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[1] / 'reference'))
from owslab.__main__ import main  # noqa: E402

if __name__ == '__main__':
    sys.exit(main())
