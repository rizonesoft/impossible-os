"""Every pytest run of these suites starts outside the live run, however it was launched."""

import os
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from run_all import SESSION_ENV_KEYS  # noqa: E402

for _key in SESSION_ENV_KEYS:
    os.environ.pop(_key, None)
