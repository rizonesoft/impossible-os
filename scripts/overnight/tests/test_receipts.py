#!/usr/bin/env python3
"""Contract test for receipts.py content-addressed build receipts."""
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
RECEIPTS = HERE.parent / "receipts.py"


def _run(fx, verb, *rest):
    return subprocess.run([sys.executable, str(RECEIPTS), verb, str(fx), *rest],
                          capture_output=True, text=True)


def test_receipt_lifecycle():
    with tempfile.TemporaryDirectory() as d:
        fx = pathlib.Path(d) / "fx"
        (fx / "src/kernel").mkdir(parents=True)
        (fx / "build").mkdir()
        subprocess.run(["git", "init", "-q", str(fx)], check=True)
        (fx / ".gitignore").write_text("build/\n.claude/\n")   # as the real tree ignores its outputs
        (fx / "src/kernel/a.c").write_text("int a(void){return 1;}\n")
        (fx / "Makefile").write_text("all:\n")
        subprocess.run(["git", "-C", str(fx), "add", "-A"], check=True)
        subprocess.run(["git", "-C", str(fx), "-c", "user.email=t@t",
                        "-c", "user.name=t", "commit", "-qm", "init"],
                       check=True, capture_output=True)

        # no receipt -> miss
        assert _run(fx, "check-build").returncode == 1
        # record -> valid
        assert _run(fx, "record-build").returncode == 0
        assert _run(fx, "check-build").returncode == 0
        # mtime-only touch of a tracked source -> STILL valid (content-bound)
        (fx / "src/kernel/a.c").touch()
        assert _run(fx, "check-build").returncode == 0
        # content edit -> miss
        (fx / "src/kernel/a.c").write_text("int a(void){return 2;}\n")
        r = _run(fx, "check-build")
        assert r.returncode == 1 and "changed" in r.stdout
        # revert to the receipted content -> valid again (no clock involved)
        (fx / "src/kernel/a.c").write_text("int a(void){return 1;}\n")
        assert _run(fx, "check-build").returncode == 0
        # new UNTRACKED build input -> miss; removing it -> valid
        (fx / "src/kernel/new.c").write_text("int n(void){return 0;}\n")
        assert _run(fx, "check-build").returncode == 1
        (fx / "src/kernel/new.c").unlink()
        assert _run(fx, "check-build").returncode == 0
        # non-build-input edits (docs/todo) never invalidate
        (fx / "NOTES.md").write_text("irrelevant\n")
        assert _run(fx, "check-build").returncode == 0
        # REFUSAL, section 92 round 5: an installed test manifest or a packer is read by the build, so an
        # edit after the build spoils its receipt (a saved image is never reused over it).
        for rel in ("tests/usermode.manifest", "scripts/build-eif.py"):
            (fx / rel).parent.mkdir(parents=True, exist_ok=True)
            (fx / rel).write_text("v1\n")
            assert _run(fx, "record-build").returncode == 0
            (fx / rel).write_text("v2\n")
            assert _run(fx, "check-build").returncode == 1, rel


def test_smoke_receipt_binds_image_and_inputs():
    with tempfile.TemporaryDirectory() as d:
        fx = pathlib.Path(d) / "fx"
        (fx / "src/kernel").mkdir(parents=True)
        (fx / "build").mkdir()
        subprocess.run(["git", "init", "-q", str(fx)], check=True)
        (fx / ".gitignore").write_text("build/\n.claude/\n")   # as the real tree ignores its outputs
        (fx / "src/kernel/a.c").write_text("int a(void){return 1;}\n")
        (fx / "build/kernel.exe").write_bytes(b"IMAGEv1")
        subprocess.run(["git", "-C", str(fx), "add", "src/kernel/a.c"], check=True)
        subprocess.run(["git", "-C", str(fx), "-c", "user.email=t@t", "-c",
                        "user.name=t", "commit", "-qm", "c"], check=True,
                       capture_output=True)
        # no receipt -> miss
        assert _run(fx, "check-smoke").returncode == 1
        # REFUSAL, section 92 round 6: no build receipt for the image -> nothing recorded
        r = _run(fx, "record-smoke")
        assert r.returncode == 1 and "does not match" in r.stderr, r.stderr
        # build, then record -> valid
        assert _run(fx, "record-build").returncode == 0
        assert _run(fx, "record-smoke").returncode == 0
        assert _run(fx, "check-smoke").returncode == 0
        # image changes (rebuilt/clobbered) but inputs same -> MISS (image-bound)
        (fx / "build/kernel.exe").write_bytes(b"IMAGEv2-different")
        r = _run(fx, "check-smoke")
        assert r.returncode == 1 and "image changed" in r.stdout, r.stdout
        # restore image -> valid again (content-addressed, no clock)
        (fx / "build/kernel.exe").write_bytes(b"IMAGEv1")
        assert _run(fx, "check-smoke").returncode == 0
        # a build-input content change -> MISS
        (fx / "src/kernel/a.c").write_text("int a(void){return 2;}\n")
        assert _run(fx, "check-smoke").returncode == 1
        (fx / "src/kernel/a.c").write_text("int a(void){return 1;}\n")
        # REFUSAL, section 92 round 6: an image input edited after the build (a save while the guest boots,
        # an ESP staging script) means the booted image is not this tree: the smoke is not recorded.
        for rel in ("tests/usermode.manifest", "scripts/stage-esp-loader.sh"):
            (fx / rel).parent.mkdir(parents=True, exist_ok=True)
            (fx / rel).write_text("v1\n")
            assert _run(fx, "record-build").returncode == 0
            (fx / rel).write_text("v2\n")                      # edited between admission and publication
            r = _run(fx, "record-smoke")
            assert r.returncode == 1 and "build inputs changed" in r.stderr, (rel, r.stderr)
            assert _run(fx, "check-build").returncode == 1, rel   # and the saved image is not reused


def _runner_receipts(fx):
    # What build.sh, test.sh and test-smoke.sh write: each names what it built or booted.
    assert _run(fx, "record-build").returncode == 0
    booted = _run(fx, "snapshot").stdout.split()
    assert _run(fx, "record-suite", "all", "--booted", booted[0]).returncode == 0
    assert _run(fx, "record-smoke", "--booted", *booted).returncode == 0


def test_record_rollover_records_all_three_consistently():
    # J1: record-rollover verifies that the legs' own build, suite 'all' and smoke receipts cover the SAME
    # tree and image (section 92 round 11: it writes none of them, since a receipt written there named
    # what the tree held at rollover, not what ran).
    with tempfile.TemporaryDirectory() as d:
        fx = pathlib.Path(d) / "fx"
        (fx / "src/kernel").mkdir(parents=True)
        (fx / "build").mkdir()
        subprocess.run(["git", "init", "-q", str(fx)], check=True)
        (fx / ".gitignore").write_text("build/\n.claude/\n")   # as the real tree ignores its outputs
        (fx / "src/kernel/a.c").write_text("int a(void){return 1;}\n")
        (fx / "Makefile").write_text("all:\n")
        (fx / "build/kernel.exe").write_bytes(b"IMAGEv1")
        subprocess.run(["git", "-C", str(fx), "add", "-A"], check=True)
        subprocess.run(["git", "-C", str(fx), "-c", "user.email=t@t",
                        "-c", "user.name=t", "commit", "-qm", "init"],
                       check=True, capture_output=True)
        # REFUSAL: no verdicts at all records nothing.
        assert _run(fx, "record-rollover").returncode == 1
        assert _run(fx, "check-build").returncode == 1
        _verdicts(fx)
        r = _run(fx, "record-rollover")
        assert r.returncode == 1 and "build receipt" in r.stderr        # green verdicts, no receipts
        _runner_receipts(fx)
        (fx / ".claude/state/suite-receipts.json").unlink()
        assert _run(fx, "record-rollover").returncode == 1               # a leg's receipt is missing
        _runner_receipts(fx)
        assert _run(fx, "record-rollover").returncode == 0
        # The smoke leg's `build.sh clean` empties build/; rebuilt from the same inputs, the suite evidence
        # the test leg left still stands.
        suite = (fx / ".claude/state/suite-receipts.json").read_text()
        shutil.rmtree(fx / "build")
        (fx / "build").mkdir()
        (fx / "build/kernel.exe").write_bytes(b"IMAGEv1")
        assert _run(fx, "record-build").returncode == 0
        sys.path.insert(0, str(HERE.parent))
        import receipts
        _, img = receipts.snapshot(fx)
        assert _run(fx, "record-smoke", "--booted", receipts.build_input_key(fx), img).returncode == 0
        assert (fx / ".claude/state/suite-receipts.json").read_text() == suite
        assert _run(fx, "record-rollover").returncode == 0
        # all three receipts valid over the same final tree/image
        assert _run(fx, "check-build").returncode == 0
        r = subprocess.run([sys.executable, str(RECEIPTS), "check-suite",
                            str(fx), "all"], capture_output=True, text=True)
        assert r.returncode == 0, r.stdout
        assert _run(fx, "check-smoke").returncode == 0


def _verdicts(fx, **over):
    sys.path.insert(0, str(HERE.parent))
    import receipts
    key = receipts.build_input_key(fx)
    image = receipts.image_key(fx)
    data = {label: {"state": "complete", "exit": 0, "epoch": 100 + i,
                    "build_input_key": key, "start_input_key": key, "image_key": image}
            for i, label in enumerate(("j1-build", "j1-test", "j1-smoke"))}
    for label, change in over.items():
        data[label.replace("_", "-")].update(change)
    (fx / ".claude/state/artifact-verdicts").mkdir(parents=True, exist_ok=True)
    for label, record in data.items():
        (fx / f".claude/state/artifact-verdicts/{label}.json").write_text(json.dumps(record))


def test_record_rollover_refuses_a_red_or_unfinished_j1():
    # v22: `FAIL: 1 of 35938` was followed by `rollover receipt set recorded`.
    with tempfile.TemporaryDirectory() as d:
        fx = pathlib.Path(d) / "fx"
        (fx / "src/kernel").mkdir(parents=True)
        (fx / "build").mkdir()
        subprocess.run(["git", "init", "-q", str(fx)], check=True)
        (fx / ".gitignore").write_text("build/\n.claude/\n")   # as the real tree ignores its outputs
        (fx / "src/kernel/a.c").write_text("int a(void){return 1;}\n")
        (fx / "Makefile").write_text("all:\n")
        (fx / "build/kernel.exe").write_bytes(b"IMAGEv1")
        subprocess.run(["git", "-C", str(fx), "add", "-A"], check=True)
        subprocess.run(["git", "-C", str(fx), "-c", "user.email=t@t",
                        "-c", "user.name=t", "commit", "-qm", "init"],
                       check=True, capture_output=True)
        for over in ({"j1_test": {"exit": 1}},
                     {"j1_build": {"exit": 2}},
                     {"j1_smoke": {"state": "running", "exit": None}},
                     {"j1_test": {"build_input_key": "other"}},
                     {"j1_smoke": {"epoch": 1}},
                     {"j1_build": {"start_input_key": "an input saved while the build ran"}},
                     {"j1_smoke": {"start_input_key": None}}):
            _verdicts(fx, **over)
            r = _run(fx, "record-rollover")
            assert r.returncode == 1, (over, r.stdout)
            assert "NOT recorded" in r.stderr, (over, r.stderr)
            assert _run(fx, "check-build").returncode == 1, over
        _verdicts(fx)
        _runner_receipts(fx)
        # REFUSAL, review round 6: the image changes after a green chain (a rebuild after the smoke booted).
        (fx / "build/kernel.exe").write_bytes(b"IMAGEv2")
        r = _run(fx, "record-rollover")
        assert r.returncode == 1 and "image changed" in r.stderr, r.stderr
        (fx / "build/kernel.exe").write_bytes(b"IMAGEv1")
        _verdicts(fx)
        # REFUSAL, section 92 round 2: a smoke helper changes after a green chain.
        (fx / "scripts").mkdir()
        (fx / "scripts/uki-pack.sh").write_text("echo packed differently\n")
        r = _run(fx, "record-rollover")
        assert r.returncode == 1 and "different build inputs" in r.stderr, r.stderr
        _verdicts(fx)
        _runner_receipts(fx)
        assert _run(fx, "record-rollover").returncode == 0


def _fixture_repo(d):
    fx = pathlib.Path(d) / "fx"
    (fx / "src/kernel").mkdir(parents=True)
    subprocess.run(["git", "init", "-q", str(fx)], check=True)
    (fx / ".gitignore").write_text("build/\n.claude/\nkeys/MOK.key\n")
    (fx / "src/kernel/a.c").write_text("int a(void){return 1;}\n")
    (fx / "keys").mkdir()
    (fx / "keys/MOK.cer").write_text("CERT\n")
    (fx / "Makefile").write_text("KERNEL_TESTS ?= on\nKERNEL_UBSAN ?= $(KERNEL_TESTS)\nEXCEPT_TELEMETRY ?= on\n"
                                 "ifeq ($(KERNEL_TESTS),off)\nACPICA ?= on\nelse\nACPICA ?= off\nendif\n"
                                 "MOK_KEY ?= keys/MOK.key\nMOK_CRT ?= keys/MOK.cer\n")
    subprocess.run(["git", "-C", str(fx), "add", "-A"], check=True)
    subprocess.run(["git", "-C", str(fx), "-c", "user.email=t@t", "-c", "user.name=t", "commit", "-qm", "c"],
                   check=True, capture_output=True)
    return fx


def test_the_build_key_does_not_change_when_the_same_bytes_are_staged():
    # Section 92 round 7: a new source hashed while untracked and again once staged gave two keys.
    with tempfile.TemporaryDirectory() as d:
        fx = _fixture_repo(d)
        (fx / "src/kernel/new.c").write_text("int n(void){return 0;}\n")
        (fx / "src/kernel/a.c").write_text("int a(void){return 2;}\n")
        assert _run(fx, "record-build").returncode == 0
        subprocess.run(["git", "-C", str(fx), "add", "-A"], check=True)
        assert _run(fx, "check-build").returncode == 0
        (fx / "src/kernel/new.c").unlink()                     # a deletion still changes it
        assert _run(fx, "check-build").returncode == 1


def test_provisioning_the_signing_key_invalidates_a_keyless_build():
    with tempfile.TemporaryDirectory() as d:
        fx = _fixture_repo(d)
        assert _run(fx, "record-build").returncode == 0
        (fx / "keys/MOK.key").write_text("PRIVATE\n")         # git-ignored, so not in the file inventory
        r = _run(fx, "check-build")
        assert r.returncode == 1 and "changed" in r.stdout
        (fx / "keys/MOK.key").unlink()
        assert _run(fx, "check-build").returncode == 0
        (fx / "keys/MOK.cer").write_text("ANOTHER CERT\n")
        assert _run(fx, "check-build").returncode == 1


def test_record_build_refuses_an_input_changed_while_the_build_ran():
    with tempfile.TemporaryDirectory() as d:
        fx = _fixture_repo(d)
        before = _run(fx, "key").stdout.strip()
        assert len(before) == 64
        (fx / "src/kernel/a.c").write_text("int a(void){return 3;}\n")   # saved during the build
        r = subprocess.run([sys.executable, str(RECEIPTS), "record-build", str(fx), "--expect", before],
                           capture_output=True, text=True)
        assert r.returncode == 1 and "while the build ran" in r.stderr
        assert _run(fx, "check-build").returncode == 1
        r = subprocess.run([sys.executable, str(RECEIPTS), "record-build", str(fx), "--expect",
                            _run(fx, "key").stdout.strip()], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr


def test_the_kernel_flavor_is_part_of_the_build_identity():
    with tempfile.TemporaryDirectory() as d:
        fx = _fixture_repo(d)
        env = {k: v for k, v in os.environ.items()
               if k not in ("KERNEL_TESTS", "KERNEL_UBSAN", "EXCEPT_TELEMETRY", "ACPICA")}
        def key(**extra):
            return subprocess.run([sys.executable, str(RECEIPTS), "key", str(fx)], capture_output=True,
                                  text=True, env={**env, **extra}).stdout.strip()
        assert key() == key(KERNEL_TESTS="on")                        # unset is the Makefile default
        assert key(KERNEL_TESTS="off") != key()                       # a release image is not a test image
        assert key(KERNEL_UBSAN="off") != key()
        assert key(KERNEL_UBSAN="on") == key()                        # $(KERNEL_TESTS) resolves to on
        assert key(EXCEPT_TELEMETRY="off") != key()                   # any `?=` knob, not a fixed list
        assert key(EXCEPT_TELEMETRY="on") == key()
        assert key(ACPICA="on") != key()


def test_a_refused_build_leaves_no_receipt_for_the_image_it_made():
    # Section 92 round 8: A receipted, B built, A restored mid-build: the refused record left A's receipt.
    with tempfile.TemporaryDirectory() as d:
        fx = _fixture_repo(d)
        assert _run(fx, "record-build").returncode == 0                # receipt for A
        (fx / "src/kernel/a.c").write_text("int a(void){return 2;}\n")   # B
        started = _run(fx, "begin-build")
        assert started.returncode == 0 and len(started.stdout.strip()) == 64
        assert _run(fx, "check-build").returncode == 1                # A's receipt is withdrawn
        (fx / "src/kernel/a.c").write_text("int a(void){return 1;}\n")   # A again, mid-build
        r = subprocess.run([sys.executable, str(RECEIPTS), "record-build", str(fx), "--expect",
                            started.stdout.strip()], capture_output=True, text=True)
        assert r.returncode == 1
        assert _run(fx, "check-build").returncode == 1                # nothing names the image
        r = _run(fx, "record-smoke")
        assert r.returncode == 1 and "does not match" in r.stderr


def test_a_suite_receipt_names_the_build_that_booted():
    # Section 92 round 10: receipts record the snapshot taken when the image was chosen, not a key
    # recomputed when the guest finishes.
    with tempfile.TemporaryDirectory() as d:
        fx = _fixture_repo(d)
        assert _run(fx, "snapshot").returncode == 1                     # no build receipt, no snapshot
        r = _run(fx, "record-suite", "mm")
        assert r.returncode == 1 and "does not match" in r.stderr
        assert _run(fx, "record-build").returncode == 0
        booted = _run(fx, "snapshot").stdout.split()
        assert len(booted) == 2
        (fx / "src/kernel/a.c").write_text("int a(void){return 4;}\n")   # saved while the guest ran
        assert _run(fx, "record-suite", "mm", "--booted", booted[0]).returncode == 0
        assert _run(fx, "check-suite", "mm").returncode == 1              # the receipt is for the old key
        (fx / "src/kernel/a.c").write_text("int a(void){return 1;}\n")   # the booted bytes again
        assert _run(fx, "check-suite", "mm").returncode == 0


def test_a_smoke_receipt_names_the_image_that_booted():
    with tempfile.TemporaryDirectory() as d:
        fx = _fixture_repo(d)
        (fx / "build").mkdir()
        (fx / "build/kernel.exe").write_bytes(b"IMAGE")
        assert _run(fx, "record-build").returncode == 0
        booted = _run(fx, "snapshot").stdout.split()
        (fx / "build/kernel.exe").write_bytes(b"A SAME-SOURCE REBUILD")    # replaced while the guest ran
        assert _run(fx, "record-build").returncode == 0                   # and its build receipt published
        assert _run(fx, "record-smoke", "--booted", *booted).returncode == 0
        r = _run(fx, "check-smoke")
        assert r.returncode == 1 and "image" in r.stdout
        (fx / "build/kernel.exe").write_bytes(b"IMAGE")
        assert _run(fx, "check-smoke").returncode == 0


def test_every_environment_knob_of_the_real_makefile_is_in_the_build_identity(monkeypatch):
    sys.path.insert(0, str(HERE.parent))
    import receipts
    root = HERE.parent.parent.parent
    monkeypatch.delenv("KERNEL_EXTRA_CFLAGS", raising=False)
    base = receipts.build_config(root)
    monkeypatch.setenv("KERNEL_EXTRA_CFLAGS", "-O0")                    # read, never assigned
    assert receipts.build_config(root) != base
    monkeypatch.delenv("KERNEL_EXTRA_CFLAGS")
    monkeypatch.setenv("SUITE", "mm")                                   # the test target's switch
    assert receipts.build_config(root) == base
    monkeypatch.setenv("QEMU_TIMEOUT", "31")                            # only the USB and NVMe test launches
    monkeypatch.setenv("TODO_GRAPH_MD", "/tmp/graph.md")                # where the TODO graph is written
    assert receipts.build_config(root) == base


def test_a_flavor_passed_in_makeflags_is_the_flavor_in_the_key(monkeypatch):
    sys.path.insert(0, str(HERE.parent))
    import receipts
    root = HERE.parent.parent.parent
    for name in ("MAKEFLAGS", "KERNEL_TESTS", "KERNEL_EXTRA_CFLAGS"):
        monkeypatch.delenv(name, raising=False)
    base = receipts.build_config(root)
    assert "KERNEL_TESTS=on" in base.splitlines()
    monkeypatch.setenv("MAKEFLAGS", "KERNEL_TESTS=off")                # make builds the release flavor
    assert "KERNEL_TESTS=off" in receipts.build_config(root).splitlines()
    monkeypatch.setenv("KERNEL_TESTS", "on")                           # MAKEFLAGS beats the environment
    assert "KERNEL_TESTS=off" in receipts.build_config(root).splitlines()
    monkeypatch.delenv("KERNEL_TESTS")
    monkeypatch.setenv("MAKEFLAGS", "rs -j8 --jobserver-auth=3,4 -- KERNEL_EXTRA_CFLAGS=-O1\\ -g")
    assert "KERNEL_EXTRA_CFLAGS=-O1 -g" in receipts.build_config(root).splitlines()
    monkeypatch.setenv("MAKEFLAGS", "rs -j8 --jobserver-auth=3,4")      # flags alone change nothing
    assert receipts.build_config(root) == base


def test_the_loader_sub_make_flags_are_in_the_build_identity(monkeypatch):
    sys.path.insert(0, str(HERE.parent))
    import receipts
    root = HERE.parent.parent.parent
    monkeypatch.delenv("EXTRA_CFLAGS", raising=False)
    base = receipts.build_config(root)
    monkeypatch.setenv("EXTRA_CFLAGS", "-DBOOT_INFO_VERSION=8")        # read by src/boot/uefi/Makefile
    assert receipts.build_config(root) != base
    with tempfile.TemporaryDirectory() as d:                           # read only by a sub-make
        fx = pathlib.Path(d)
        (fx / "sub").mkdir()
        (fx / "Makefile").write_text("all:\n\t$(MAKE) -C sub OUTDIR=$(CURDIR)/out\n")
        (fx / "sub/Makefile").write_text("CFLAGS := -O2\nCFLAGS += $(LOADER_ONLY_FLAGS)\n")
        monkeypatch.delenv("LOADER_ONLY_FLAGS", raising=False)
        plain = receipts.build_config(fx)
        monkeypatch.setenv("LOADER_ONLY_FLAGS", "-O0")
        assert receipts.build_config(fx) != plain


def test_the_suite_receipt_is_named_for_what_the_guest_ran():
    sys.path.insert(0, str(HERE.parent))
    import receipts
    def sc(text, launched=True):
        return receipts.suite_scope(text, launched)
    line = "[  1.234] [cpu:0] [INFO] TEST: TEST-SCOPE: suite={} kernel={} utest={}\r"
    assert sc(line.format("all", "run", "all")) == "all"
    assert sc("\x1b[0;36m" + line.format("mm", "run", "all") + "\x1b[0m") == "mm"
    assert sc(line.format("all", "run", "all"), launched=False) is None   # announced, but no framed launcher run
    assert sc(line.format("all", "run", "skipped")) is None        # test_usermode_skip=1: kernel only
    assert sc(line.format("all", "skipped", "all")) is None        # test_kernel_skip=1
    assert sc(line.format("all", "run", "filtered")) is None       # a utest_filter= narrowed the launcher
    assert sc("no scope line here\n") is None                      # an older image, or no test run
    assert sc(line.format("mm", "run", "all") + "\n" + line.format("all", "run", "all")) is None  # two boots
    assert sc("TEST-SCOPE: suite=all kernel=run utest=all trailing\n") is None
    lm = receipts.launcher_missing
    assert lm(line.format("all", "run", "all"), False) is True       # announced, no framed run: the half is missing
    assert lm(line.format("all", "run", "all"), True) is False
    assert lm(line.format("all", "run", "skipped"), False) is False  # test_usermode_skip=1 owes no launcher
    assert lm(line.format("mm", "run", "filtered"), False) is True   # the frame opens before the filter applies
    assert lm(line.format("mm", "run", "filtered"), True) is False
    la = receipts.launcher_announced
    assert la(line.format("all", "run", "all")) and la(line.format("mm", "run", "filtered"))
    assert not la(line.format("all", "run", "skipped")) and not la("no scope line\n")
    assert lm("an older image logs no scope line\n", False) is False
    with tempfile.TemporaryDirectory() as d:
        log = pathlib.Path(d) / "test.log"
        log.write_bytes(b"x\r\n[ 0.1] TEST: TEST-SCOPE: suite=ipc kernel=run utest=all\r\n\xff\n")
        r = subprocess.run([sys.executable, str(HERE.parent / "receipts.py"), "suite-scope", str(log), "1"],
                           capture_output=True, text=True)
        assert r.returncode == 0 and r.stdout.strip() == "ipc"
        r = subprocess.run([sys.executable, str(HERE.parent / "receipts.py"), "suite-scope", str(log), "0"],
                           capture_output=True, text=True)
        assert r.returncode == 1 and r.stdout == ""                      # the launcher did not complete
        r = subprocess.run([sys.executable, str(HERE.parent / "receipts.py"), "suite-scope", str(log)],
                           capture_output=True, text=True)
        assert r.returncode == 2                                          # the verdict is required
        r = subprocess.run([sys.executable, str(HERE.parent / "receipts.py"), "launcher-check", str(log), "0"],
                           capture_output=True, text=True)
        assert r.returncode == 1 and "no framed launcher run" in r.stderr
        r = subprocess.run([sys.executable, str(HERE.parent / "receipts.py"), "launcher-check", str(log), "1"],
                           capture_output=True, text=True)
        assert r.returncode == 0
        log.write_bytes(b"TEST-SCOPE: suite=all kernel=run utest=filtered\n")
        r = subprocess.run([sys.executable, str(HERE.parent / "receipts.py"), "suite-scope", str(log), "1"],
                           capture_output=True, text=True)
        assert r.returncode == 1 and r.stdout == ""
        for verb, want in ((["launcher-check", str(log), "0"], 1), (["launcher-announced", str(log)], 0),
                           (["launcher-announced", d + "/missing"], 3)):
            r = subprocess.run([sys.executable, str(HERE.parent / "receipts.py"), *verb],
                               capture_output=True, text=True)
            assert r.returncode == want, verb
        log.write_bytes(b"TEST-SCOPE: suite=all kernel=run utest=skipped\n")
        r = subprocess.run([sys.executable, str(HERE.parent / "receipts.py"), "launcher-announced", str(log)],
                           capture_output=True, text=True)
        assert r.returncode == 1
        r = subprocess.run([sys.executable, str(HERE.parent / "receipts.py"), "suite-scope", d + "/missing", "1"],
                           capture_output=True, text=True)
        assert r.returncode == 1 and r.stdout == ""


def test_the_poll_waits_for_a_launcher_the_guest_announced():
    # The kernel summary is logged before the launcher starts, so the poll asks the scope line whether a
    # launcher is owed before the kernel summary alone may end the run, and only a confirmed absence lets it.
    repo = HERE.parent.parent.parent
    text = (repo / "scripts/test.sh").read_text()
    fn = text[text.index("utest_scope_poll() {"):]
    fn = fn[:fn.index("\n}\n") + 3]
    loop = text[text.index("GUEST_ALIVE=1"):]
    scan = loop.index("POLL_SCAN=$(utest_frame_poll")
    assert loop.index("GUEST_ALIVE=0") < scan                       # liveness is sampled before the scan
    scope = loop.index('utest_scope_poll "$TEST_LOG" "$REMAIN"')
    assert scan < loop.rindex("REMAIN=$(( POLL_DEADLINE", 0, scope) < scope  # its allowance is recomputed
    wait = loop.index('if [ "$UMODE_NEEDED" -eq 1 ]; then')
    assert scope < wait
    incomplete = loop[wait:loop.index("done", wait)]
    assert '[ "$GUEST_ALIVE" -eq 1 ] || break' in incomplete       # an exited guest ends the wait
    with tempfile.TemporaryDirectory() as d:
        log = pathlib.Path(d) / "serial.log"

        def state(path):
            r = subprocess.run(["bash", "-c", f'set -euo pipefail; PROJECT="$1"; {fn} utest_scope_poll "$2" 30',
                                "x", str(repo), str(path)], capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            return r.stdout.strip()
        assert state(log) == "inconclusive"                           # not yet readable: ask again
        log.write_bytes(b"[INFO] TEST: TEST-SCOPE: suite=all kernel=run utest=all\n")
        assert state(log) == "announced"
        log.write_bytes(b"[INFO] TEST: TEST-SCOPE: suite=all kernel=run utest=skipped\n")
        assert state(log) == "absent"


def test_the_loader_objects_follow_the_flags_across_output_dirs():
    root = HERE.parent.parent.parent
    with tempfile.TemporaryDirectory() as d:
        # The production loader Makefile, read from make's own database: every object it builds depends on
        # the flags stamp beside the objects, whatever OUTDIR is.
        db = subprocess.run(["make", "-pqn", "-C", str(root / "src/boot/uefi"), f"OUTDIR={d}/out"],
                            capture_output=True, text=True).stdout.splitlines()
        objs = [ln.split(":=", 1)[1].split() for ln in db if ln.startswith("OBJS :=")][0]
        assert len(objs) >= 9
        for obj in objs:
            deps = [ln for ln in db if ln.startswith(obj + ":")]
            assert deps and ".uefi-cflags.stamp" in deps[0].split(":", 1)[1].split(), obj
        uefi = pathlib.Path(d) / "uefi"
        uefi.mkdir()
        mk = (root / "src/boot/uefi/Makefile").read_text()
        stamp = [ln for ln in mk.splitlines() if ln.startswith("CFLAGS_STAMP")]
        assert stamp == ["CFLAGS_STAMP := .uefi-cflags.stamp"], stamp   # beside the shared objects
        body = "\n".join([
            "CFLAGS := -O2", "CFLAGS += $(EXTRA_CFLAGS)", "OUTDIR ?= out", "OBJS := a.o", stamp[0],
            "$(CFLAGS_STAMP): .FORCE",
            "\t@echo '$(CFLAGS)' > $@.tmp",
            "\t@if ! cmp -s $@.tmp $@ 2>/dev/null; then mv $@.tmp $@; else rm -f $@.tmp; fi",
            "$(OBJS): $(CFLAGS_STAMP)",
            ".FORCE:",
            "a.o: a.c", "\techo '$(CFLAGS)' > $@",
            "$(OUTDIR)/x: a.o", "\tmkdir -p $(OUTDIR); cp a.o $@", ""])
        (uefi / "Makefile").write_text(body)
        (uefi / "a.c").write_text("x\n")

        def build(out, extra):
            subprocess.run(["make", "-s", "-C", str(uefi), f"OUTDIR={out}", f"{out}/x", f"EXTRA_CFLAGS={extra}"],
                           check=True, capture_output=True)
            return (uefi / out / "x").read_text().strip()

        assert build("A", "") == "-O2"
        assert build("B", "-DOVERRIDE") == "-O2 -DOVERRIDE"
        assert build("A", "") == "-O2"                                  # A again: no override carried over


def _build_sh_fixture(d):
    fx = _fixture_repo(d)
    (fx / "scripts/overnight").mkdir(parents=True)
    shutil.copy(HERE.parent.parent / "build.sh", fx / "scripts/build.sh")
    for name in ("receipts.py", "verify_tier.py"):
        shutil.copy(HERE.parent / name, fx / "scripts/overnight" / name)
    (fx / "build").mkdir(exist_ok=True)
    (fx / "build/build.log").write_text("...\n=== BUILD OK ===\n")          # the previous green build
    return fx


def test_build_sh_stops_when_the_old_receipt_cannot_be_withdrawn():
    with tempfile.TemporaryDirectory() as d:
        fx = _build_sh_fixture(d)
        (fx / "build/build-receipt.json").mkdir()                     # unlink fails: a directory
        assert _run(fx, "begin-build").returncode == 3
        r = subprocess.run(["bash", "scripts/build.sh"], cwd=fx, capture_output=True, text=True, timeout=120)
        assert r.returncode == 1 and "could not be withdrawn" in r.stderr
        assert (fx / "build/build.log").read_text().splitlines()[-1] == "=== BUILD FAILED ==="


def test_build_sh_stops_when_the_receipt_helper_cannot_start():
    with tempfile.TemporaryDirectory() as d:
        fx = _build_sh_fixture(d)
        assert _run(fx, "record-build").returncode == 0               # a valid receipt for this tree
        (fx / "scripts/overnight/receipts.py").unlink()               # the helper cannot run at all
        r = subprocess.run(["bash", "scripts/build.sh"], cwd=fx, capture_output=True, text=True, timeout=120)
        assert r.returncode == 1 and "could not be withdrawn" in r.stderr
        assert (fx / "build/build.log").read_text().splitlines()[-1] == "=== BUILD FAILED ==="
        assert (fx / "build/build-receipt.json").is_file()            # and nothing was built under it


def test_a_j1_leg_keeps_the_key_it_started_over():
    script = HERE.parent / "run-artifact.sh"
    with tempfile.TemporaryDirectory() as d:
        fx = _fixture_repo(d)
        verdict = fx / ".claude/state/artifact-verdicts/j1-build.json"
        subprocess.run(["bash", str(script), "j1-build", "--", "true"], cwd=fx, capture_output=True)
        got = json.loads(verdict.read_text())
        assert got["start_input_key"] == got["build_input_key"] and got["start_input_key"]
        subprocess.run(["bash", str(script), "j1-build", "--", "bash", "-c",
                        "echo 'int a(void){return 9;}' > src/kernel/a.c"], cwd=fx, capture_output=True)
        got = json.loads(verdict.read_text())
        assert got["start_input_key"] != got["build_input_key"]      # the rollover refuses this leg


def test_run_artifact_writes_the_verdict_record_cannot_stay_green():
    script = HERE.parent / "run-artifact.sh"
    with tempfile.TemporaryDirectory() as d:
        fx = pathlib.Path(d)
        subprocess.run(["git", "init", "-q", str(fx)], check=True)
        (fx / ".gitignore").write_text("build/\n.claude/\n")   # as the real tree ignores its outputs
        verdict = fx / ".claude/state/artifact-verdicts/j1-test.json"
        subprocess.run(["bash", str(script), "j1-test", "--", "true"], cwd=fx,
                       capture_output=True)
        got = json.loads(verdict.read_text())
        assert got["exit"] == 0 and got["state"] == "complete"
        subprocess.run(["bash", str(script), "j1-test", "--", "false"], cwd=fx,
                       capture_output=True)
        assert json.loads(verdict.read_text())["exit"] == 1
        # REFUSAL, review round 7: another label's run must not touch this verdict,
        # and a killed run must not leave its previous green behind.
        subprocess.run(["bash", str(script), "other", "--", "true"], cwd=fx,
                       capture_output=True)
        assert json.loads(verdict.read_text())["exit"] == 1
        subprocess.run(["bash", str(script), "j1-test", "--", "true"], cwd=fx,
                       capture_output=True)
        subprocess.run(["bash", str(script), "j1-test", "--", "bash", "-c", "kill -9 $PPID"],
                       cwd=fx, capture_output=True)
        assert json.loads(verdict.read_text())["state"] == "running"
        # REFUSAL, review round 8: an old green that cannot be cleared stops the leg.
        if os.geteuid() != 0:
            subprocess.run(["bash", str(script), "j1-test", "--", "true"], cwd=fx,
                           capture_output=True)
            os.chmod(verdict.parent, 0o555)
            try:
                marker = fx / "ran"
                r = subprocess.run(["bash", str(script), "j1-test", "--", "touch", str(marker)],
                                   cwd=fx, capture_output=True, text=True)
                assert r.returncode == 3 and not marker.exists(), r
                # Other labels stay best-effort, as the wrapper has always been.
                r = subprocess.run(["bash", str(script), "plain", "--", "true"], cwd=fx,
                                   capture_output=True, text=True)
                assert r.returncode == 0, r
            finally:
                os.chmod(verdict.parent, 0o755)


if __name__ == "__main__":
    test_record_rollover_refuses_a_red_or_unfinished_j1()
    test_run_artifact_writes_the_verdict_record_cannot_stay_green()
    test_receipt_lifecycle()
    test_smoke_receipt_binds_image_and_inputs()
    test_record_rollover_records_all_three_consistently()
    print("PASS: receipts")
