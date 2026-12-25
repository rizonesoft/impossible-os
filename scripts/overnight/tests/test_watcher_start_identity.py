"""`watcher.sh start` gives the watcher its own Heliograph address. It works in the primary checkout, whose helio.conf
names the run's lane: until 2026-12-18 its messages were signed impossible/main and their answers went to the run."""
import json
import os
import pathlib
import shlex
import subprocess

SCRIPT = pathlib.Path(__file__).resolve().parents[2] / "watcher/watcher.sh"


def test_the_watcher_starts_with_its_own_heliograph_address(tmp_path):
    for name, body in {
        "systemctl": "exit 0\n",
        "tmux": f"""shift 2
case "$1" in
  has-session) exit 1 ;;
  new-session) for a in "$@"; do printf '%q ' "$a"; done > {shlex.quote(str(tmp_path / 'made'))}; echo %7 ;;
  show-environment) echo IMPOSSIBLE_OS_WRITER_PANE=%7 ;;
esac
""",
    }.items():
        stub = tmp_path / name
        stub.write_text("#!/bin/bash\n" + body)
        stub.chmod(0o755)
    r = subprocess.run(["bash", str(SCRIPT), "start"], capture_output=True, text=True, timeout=30,
                       env={**os.environ, "PATH": f"{tmp_path}:{os.environ['PATH']}"})
    assert r.returncode == 0, r.stderr
    made = shlex.split((tmp_path / "made").read_text())
    command = next(i for i, a in enumerate(made) if a.startswith("claude "))
    assert "HELIO_AS=impossible/watcher" in [made[i + 1] for i, a in enumerate(made[:command]) if a == "-e"], made
    # The project's own MCP servers only: the operator's connectors cost about 45,000 tokens in every context.
    args = shlex.split(made[command])
    assert json.loads(args[args.index("--settings") + 1]) == {"disableClaudeAiConnectors": True}
    assert "--strict-mcp-config" in args
    servers = args.index("--mcp-config")
    assert args[servers + 1] == ".mcp.json" and args[servers + 2].startswith("--")   # it takes a list
    assert args[-1] == "/loop /watch-lanes"
