"""Every pytest run of these suites starts outside the live run, however it was launched, with a state
directory of its own (never the live lane and run records under ~/.local/state)."""

import os
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from run_all import SESSION_ENV_KEYS, private_state_home  # noqa: E402

for _key in SESSION_ENV_KEYS:
    os.environ.pop(_key, None)
os.environ["XDG_STATE_HOME"] = private_state_home()
