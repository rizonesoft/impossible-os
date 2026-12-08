"""Every pytest run of these suites starts outside the live run, however it was launched, with a state
directory of its own (never the live lane and run records under ~/.local/state)."""

import os
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from run_all import is_session_key, lane_boundary_env  # noqa: E402

for _key in [k for k in os.environ if is_session_key(k)]:
    os.environ.pop(_key, None)
os.environ.update(lane_boundary_env())
