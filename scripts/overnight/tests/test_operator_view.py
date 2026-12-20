"""The watcher looks at the desktop shortcuts the way the operator opens them."""
import datetime
import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "watcher"))
import operator_view as ov  # noqa: E402

NOW = datetime.datetime(2026, 12, 20, 4, 0, tzinfo=datetime.timezone.utc)
ILL = "healthy=False link_ok=True\nlast_error: timed out after 600 seconds\n"


def test_a_file_windows_cannot_open_is_named_once_for_each_shortcut():
    out = list(ov.alerts("link|Page|\nbad|Page|\\\\wsl\\a.png\nbad|Page|\\\\wsl\\b.png\n", "healthy=True", NOW))
    assert out == ["Page: Windows cannot open 2 file(s) of it, first \\\\wsl\\a.png"]


def test_a_page_that_opens_and_no_longer_refreshes_is_named():
    listing = "link|Page|\nbuilt|Page|2026-12-19T18:01:43Z\n"
    assert "failed to refresh since 2026-12-19T18:01:43Z: timed out" in next(ov.alerts(listing, ILL, NOW))
    assert not list(ov.alerts(listing, "healthy=True", NOW))
    assert not list(ov.alerts("built|Page|2026-12-20T03:01:43Z\n", ILL, NOW))


def test_the_folder_and_script_a_shortcut_starts_must_exist(tmp_path):
    (tmp_path / "scripts").mkdir()
    (tmp_path / "scripts/run.sh").touch()
    for shape in ('wsl.exe -d Ubuntu --cd "{}" -- bash -l scripts/{}', "'wsl.exe' '--cd' '{}' '--exec' 'bash' '-lc' 'bash scripts/{}'"):
        assert not list(ov.alerts("link|Run|" + shape.format(tmp_path, "run.sh"), "", NOW))
        assert "script it starts is gone" in next(ov.alerts("link|Run|" + shape.format(tmp_path, "old.sh"), "", NOW))
        assert "folder it starts in is gone" in next(ov.alerts("link|Run|" + shape.format(tmp_path / "x", "run.sh"), "", NOW))


def test_a_desktop_that_cannot_be_read_is_said_so(monkeypatch, capsys):
    def fails():
        raise OSError("no interop")
    monkeypatch.setattr(ov, "read_desktop", fails)
    ov.main()
    assert "not checked, so report nothing as working" in capsys.readouterr().out
