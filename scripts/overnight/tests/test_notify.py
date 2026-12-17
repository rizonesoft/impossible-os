"""notify.sh: the run's alerts reach the operator as Telegram messages from Oliver (operator, 2026-12-17)."""
import os
import pathlib
import subprocess

SCRIPT = pathlib.Path(__file__).resolve().parents[1] / "notify.sh"


def fake_cadence(tmp_path, rc=0):
    bin_dir = tmp_path / "cadence/bin"
    bin_dir.mkdir(parents=True)
    fake = bin_dir / "cadence"
    fake.write_text(f'#!/usr/bin/env bash\nprintf "%s\\n" "$@" > "{tmp_path}/said"\nexit {rc}\n')
    fake.chmod(0o755)
    return fake


def notify(tmp_path, cadence, *message):
    env = {**os.environ, "OVERNIGHT_CADENCE": str(cadence)}
    env.pop("OVERNIGHT_NOTIFY_URL", None)
    return subprocess.run(["bash", str(SCRIPT), str(tmp_path), "critical", *message], env=env,
                          capture_output=True, text=True, timeout=60)


def test_an_alert_goes_out_as_olivers_telegram_message_and_keeps_its_marker(tmp_path):
    out = notify(tmp_path, fake_cadence(tmp_path), "The run's session died.")
    assert out.returncode == 0 and "sent by Oliver on Telegram" in out.stdout
    said = (tmp_path / "said").read_text().splitlines()
    assert said[:4] == ["telegram", "say", "--from", "oliver-grant"]
    assert "Impossible OS run (critical)" in said[4] and "The run's session died." in "\n".join(said[4:])
    assert "The run's session died." in (tmp_path / ".claude/overnight/NEEDS-OPERATOR.md").read_text()


def test_a_failed_send_never_fails_the_caller(tmp_path):
    out = notify(tmp_path, fake_cadence(tmp_path, rc=1), "x")
    assert out.returncode == 0 and "send failed (ignored)" in out.stdout
    out = notify(tmp_path, tmp_path / "missing", "x")
    assert out.returncode == 0 and "no cadence command" in out.stdout


def test_ntfy_is_gone():
    assert "OVERNIGHT_NOTIFY_URL" not in SCRIPT.read_text() and "curl" not in SCRIPT.read_text()
