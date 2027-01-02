"""`gpstiles build` (DESIGN §5.3, §9.1, step 3a): whole .gpt files against tests/oracle/gpt_rules.py,
with lots of memory and with little (many runs), plus bad input and file errors (TESTING.md §9)."""
import getpass
import importlib.util
import os
import pathlib
import random
import resource
import signal
import struct
import subprocess
import sys
import tempfile
import time
import zlib

TESTS = pathlib.Path(__file__).resolve().parents[1]
FIXTURES = TESTS / "fixtures"

spec = importlib.util.spec_from_file_location("gpt_rules", TESTS / "oracle" / "gpt_rules.py")
gpt = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gpt)


def gpstiles(*args, timeout=60):
    return subprocess.run([os.environ["GPSTILES_BIN"], *map(str, args)], capture_output=True, text=True,
                          timeout=timeout)


def build(out, *inputs, extra=()):
    return gpstiles("build", *extra, "-o", out, *inputs)


def random_codes(n):
    """Seeded by TEST_SEED: half random, half from a small pool (many equal codes), and both extremes."""
    rng = random.Random(int(os.environ.get("TEST_SEED", "1")))
    pool = [rng.getrandbits(64) for _ in range(40)]
    return [rng.getrandbits(64) if i % 2 else rng.choice(pool) for i in range(n - 2)] + [0, 2**64 - 1]


def test_random_codes_build_to_the_oracle_file_with_any_mem():
    """catches: codes lost, repeated or misordered when the merge spans runs or input files; a header field wrong; a different file for a different --mem"""
    codes = random_codes(300_000)  # 2.4 MB: 3 runs with --mem 1M
    expected = gpt.gpt_bytes(codes)
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        (tmp / "a.pts").write_bytes(gpt.to_le_bytes(codes[:123_457]))
        (tmp / "b.pts").write_bytes(gpt.to_le_bytes(codes[123_457:]))
        (tmp / "runs").mkdir()
        for name, extra, runs in [("big.gpt", (), 1), ("small.gpt", ("--mem", "1M", "--tmp", tmp / "runs"), 3)]:
            result = build(tmp / name, tmp / "a.pts", tmp / "b.pts", extra=extra)
            assert result.returncode == 0 and result.stderr == "", result
            assert result.stdout == f"points=300000 runs={runs}\n", result.stdout
            got = (tmp / name).read_bytes()
            assert gpt.parse_header(got) == gpt.parse_header(expected), (name, gpt.parse_header(got))
            assert got == expected, f"{name}: points differ from a plain sort"
        assert os.listdir(tmp / "runs") == [], "run files left behind"
        assert sorted(os.listdir(tmp)) == ["a.pts", "b.pts", "big.gpt", "runs", "small.gpt"], os.listdir(tmp)


def test_stdin_from_a_file_or_a_pipe_keeps_every_point():
    """catches: the check for a .gpt given as input reading the first 16 bytes of /dev/stdin, which on macOS shares its offset with a redirected file, so 2 points are silently lost (Fable audit F1)"""
    codes = random_codes(1000)
    expected = gpt.gpt_bytes(codes)
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        (tmp / "a.pts").write_bytes(gpt.to_le_bytes(codes))
        for how in ("file", "pipe"):
            out = tmp / f"{how}.gpt"
            command = [os.environ["GPSTILES_BIN"], "build", "-o", str(out), "/dev/stdin"]
            with open(tmp / "a.pts", "rb") as source:
                if how == "file":
                    result = subprocess.run(command, stdin=source, capture_output=True, text=True, timeout=60)
                else:
                    result = subprocess.run(command, input=source.read(), capture_output=True, timeout=60)
            assert result.returncode == 0 and "points=1000 " in str(result.stdout), (how, result)
            assert out.read_bytes() == expected, f"{how}: points differ from a plain sort"


def test_tdrive_small_imports_and_builds_to_the_oracle_file():
    """catches: wrong bounds, densest pixel or view box on real-style clustered points"""
    with tempfile.TemporaryDirectory() as tmp:
        pts, out = pathlib.Path(tmp) / "small.pts", pathlib.Path(tmp) / "small.gpt"
        assert gpstiles("import", "--lon-col", "3", "--lat-col", "4", "-o", pts,
                        FIXTURES / "tdrive_small.txt").returncode == 0
        result = build(out, pts)
        assert result.returncode == 0 and result.stdout == "points=44 runs=1\n", result
        codes = [int.from_bytes(pts.read_bytes()[i:i + 8], "little") for i in range(0, 44 * 8, 8)]
        assert out.read_bytes() == gpt.gpt_bytes(codes), gpt.parse_header(out.read_bytes())
        assert gpt.parse_header(out.read_bytes())["max_pixel"][0] > 1  # the points cluster


def test_an_empty_pts_builds_to_just_a_header():
    """catches: a crash or junk stats when a dataset has no points"""
    with tempfile.TemporaryDirectory() as tmp:
        empty, out = pathlib.Path(tmp) / "empty.pts", pathlib.Path(tmp) / "empty.gpt"
        empty.write_bytes(b"")
        result = build(out, empty)
        assert result.returncode == 0 and result.stdout == "points=0 runs=0\n", result
        assert out.read_bytes() == gpt.gpt_bytes([])


def assert_usage_error(args, word):
    result = gpstiles("build", *args, timeout=10)
    assert result.returncode == 2, (args, result)
    lines = result.stderr.splitlines()
    assert result.stdout == "" and len(lines) == 1 and word in lines[0], (args, lines)


def test_bad_arguments_are_a_usage_error():
    """catches: a bad --mem or option ignored, so a typo silently builds with the wrong memory or overwrites an input"""
    with tempfile.TemporaryDirectory() as tmp:
        pts, out = pathlib.Path(tmp) / "in.pts", str(pathlib.Path(tmp) / "out.gpt")
        pts.write_bytes(gpt.to_le_bytes([1, 2, 3]))
        cases = [([], "missing"), ([pts], "missing"), (["-o", out], "missing"), (["-o"], "-o"),
                 (["--colour", "red", "-o", out, pts], "--colour"), (["-o", pts, pts], "also an input"),
                 (["-o", "", pts], "-o"), (["--tmp", "", "-o", out, pts], "--tmp"),
                 (["-o", out, pts, "--mem", "1M"], "options go before the input files")]
        for mem in ["0M", "512K", "65G", "1X", "abc", "1", "", "M", "-1M", "1.5G", "1000000000M", " 1G"]:
            cases.append((["--mem", mem, "-o", out, pts], "--mem"))
        for args, word in cases:
            assert_usage_error(args, word)
        assert sorted(os.listdir(tmp)) == ["in.pts"], f"files left: {os.listdir(tmp)}"
        for mem in ["1M", "1024k", "64G", "1g"]:  # accepted: the edges and lower case
            assert build(out, pts, extra=("--mem", mem)).returncode == 0, mem


def test_file_errors_exit_1_and_leave_no_files():
    """catches: a missing input, a cut .pts, a missing --tmp folder or an unwritable output ignored, or temp files left behind"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        good, cut = tmp / "good.pts", tmp / "cut.pts"
        good.write_bytes(gpt.to_le_bytes([5, 4, 3]))
        cut.write_bytes(gpt.to_le_bytes([5, 4]) + b"\x01\x02\x03")
        out = tmp / "out" / "data.gpt"
        out.parent.mkdir()
        out.write_bytes(b"previous dataset")
        old_gpt = tmp / "old.gpt"
        old_gpt.write_bytes(gpt.gpt_bytes([7, 8]))
        cases = [([good, tmp / "missing.pts"], (), "missing.pts"), ([good, tmp], (), str(tmp)),
                 ([good, cut], (), "not a .pts file"), ([good], ("--tmp", tmp / "no-such-folder"), "no-such-folder"),
                 ([good, old_gpt], (), "is a .gpt file")]
        for inputs, extra, word in cases:
            result = build(out, *inputs, extra=extra)
            assert result.returncode == 1, (inputs, extra, result)
            lines = result.stderr.splitlines()
            assert result.stdout == "" and len(lines) == 1 and word in lines[0], (inputs, extra, lines)
            assert out.read_bytes() == b"previous dataset", "existing output changed by a failed build"
            assert os.listdir(out.parent) == ["data.gpt"], f"temp files left: {os.listdir(out.parent)}"
        result = build(tmp / "no-such-folder" / "x.gpt", good)
        assert result.returncode == 1 and "no-such-folder" in result.stderr, result
        result = build(out.parent, good)  # -o names a folder: refused before sorting anything
        assert result.returncode == 1 and "is a folder" in result.stderr, result
        out.parent.chmod(0o555)  # can't create the temp output: refused before anything is written
        try:
            result = build(out, good)
        finally:
            out.parent.chmod(0o755)
        assert result.returncode == 1 and len(result.stderr.splitlines()) == 1, result
        assert out.read_bytes() == b"previous dataset"
        assert build(out, good).returncode == 0
        assert out.read_bytes() == gpt.gpt_bytes([3, 4, 5]), "a good build didn't replace the old output"
        assert sorted(os.listdir(tmp)) == ["cut.pts", "good.pts", "old.gpt", "out"], os.listdir(tmp)
        assert os.listdir(out.parent) == ["data.gpt"], os.listdir(out.parent)


def test_a_run_file_that_cannot_be_hidden_is_reported_not_filled():
    """catches: unlink of the run file failing silently, so the sorted runs are written to a file that is then left behind (Codex step 3a round 1)"""
    if sys.platform != "darwin":
        return "SKIPPED: needs macOS (the ACL below is its way to allow creating but not deleting files)"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        good, runs = tmp / "good.pts", tmp / "runs"
        good.write_bytes(gpt.to_le_bytes([5, 4, 3]))
        runs.mkdir()
        (runs / "probe").touch()
        deny = f"{getpass.getuser()} deny delete_child"
        subprocess.run(["chmod", "+a", deny, str(runs)], check=True)
        try:
            for _ in range(100):  # does the system heed the rule? Once, on a very busy Mac, it didn't
                try:
                    (runs / "probe").unlink()
                except PermissionError:
                    break
                (runs / "probe").touch()
                time.sleep(0.05)
            result = build(tmp / "out.gpt", good, extra=("--tmp", runs))
            left = [path for path in runs.iterdir() if path.name != "probe"]
        finally:
            subprocess.run(["chmod", "-a", deny, str(runs)], check=True)
        assert result.returncode == 1 and result.stdout == "", result
        assert len(left) == 1 and left[0].stat().st_size == 0, "runs written to a file that stays behind"
        lines = result.stderr.splitlines()
        assert len(lines) == 1 and lines[0].startswith(f"gpstiles build: {left[0]}: "), lines  # names the leftover
        assert sorted(os.listdir(tmp)) == ["good.pts", "runs"], os.listdir(tmp)


def test_a_temp_output_that_cannot_be_removed_is_reported():
    """catches: removing the temp .gpt (or .pts) after a failure failing silently, so it stays behind unreported (Codex step 3a round 2)"""
    if sys.platform != "darwin":
        return "SKIPPED: needs macOS (the ACL below is its way to allow creating but not deleting files)"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        good, out = tmp / "good.pts", tmp / "out"
        good.write_bytes(gpt.to_le_bytes([5, 4, 3]))
        late = tmp / "late.fifo"  # a pipe is checked only as it is read: 12 bytes, half a code too many
        os.mkfifo(late)
        writer = subprocess.Popen(["sh", "-c", f"printf 123456789012 > '{late}'"])
        out.mkdir()
        (tmp / "runs").mkdir()
        deny = f"{getpass.getuser()} deny delete_child"
        subprocess.run(["chmod", "+a", deny, str(out)], check=True)
        try:
            results = [build(out / "x.gpt", good, late, extra=("--tmp", tmp / "runs")),
                       gpstiles("import", "--lon-col", "3", "--lat-col", "4", "-o", out / "x.pts",
                                FIXTURES / "tdrive_small.txt", tmp / "missing.txt")]
            left = sorted(out.iterdir())
        finally:
            subprocess.run(["chmod", "-a", deny, str(out)], check=True)
            writer.kill()
            writer.wait()
        assert len(left) == 2, left
        for result, leftover in zip(results, [p for p in left if ".gpt" in p.name] + [p for p in left if ".pts" in p.name]):
            lines = result.stderr.splitlines()
            assert result.returncode == 1 and len(lines) == 2, result
            assert ("late.fifo: not a .pts file" if result.args[1] == "build" else "missing") in lines[0], lines
            assert lines[1].startswith(f"gpstiles {result.args[1]}: {leftover}: left behind, delete it by hand"), lines


def test_more_than_256_runs_is_refused_at_once_with_the_mem_that_works():
    """catches: a too-small --mem found only after 256 runs were sorted and written (256 GiB at --mem 1G), or no hint how much to raise it"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        big = tmp / "big.pts"
        with open(big, "wb") as f:
            f.truncate(256 * 2**20 + 8)  # sparse: takes no disk space; one byte past 256 runs of 1 MiB
        start = time.monotonic()
        result = build(tmp / "x.gpt", big, extra=("--mem", "1M"))
        assert result.returncode == 2 and "use --mem 2M or more" in result.stderr, result
        assert time.monotonic() - start < 2 and sorted(os.listdir(tmp)) == ["big.pts"]


def test_inputs_are_checked_before_any_is_read():
    """catches: a .gpt or an unreadable file among the inputs found only after the inputs before it were sorted (a whole sort pass lost at NYC scale)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        first = tmp / "first.fifo"  # nobody writes to it: reading it first would wait forever
        os.mkfifo(first)
        old_gpt, locked = tmp / "old.gpt", tmp / "locked.pts"
        old_gpt.write_bytes(gpt.gpt_bytes([7, 8]))
        locked.write_bytes(gpt.to_le_bytes([1]))
        locked.chmod(0)
        try:
            for later, word in [(old_gpt, "is a .gpt file"), (locked, "Permission denied")]:
                result = gpstiles("build", "-o", tmp / "x.gpt", first, later, timeout=10)
                assert result.returncode == 1 and word in result.stderr, (later.name, result)
        finally:
            locked.chmod(0o644)
        assert sorted(os.listdir(tmp)) == ["first.fifo", "locked.pts", "old.gpt"], os.listdir(tmp)


def wait_for_temp(folder, process):
    """Waits until the command has created its temp output in `folder`."""
    for _ in range(100):
        if any(".tmp-" in name for name in os.listdir(folder)):
            return
        assert process.poll() is None, process.communicate()
        time.sleep(0.05)
    raise AssertionError(f"no temp output appeared in {folder}")


def as_in_a_terminal():
    """For a command that a test starts: whoever runs the tests in the background has Ctrl-C ignored, and the command would go on ignoring it (see the test after this one)."""
    for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP, signal.SIGQUIT):
        signal.signal(sig, signal.SIG_DFL)


def test_a_killed_build_or_import_leaves_no_temp_file():
    """catches: Ctrl-C, kill or a closed terminal leaving OUT.tmp-XXXXXX behind, which a later build of the folder would take in as points (Claude step 3a review)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        pipe = tmp / "in.fifo"  # nobody writes to it, so the command waits there with its temp output open
        os.mkfifo(pipe)
        out = tmp / "out"
        out.mkdir()
        for command in (["build", "-o", out / "x.gpt", pipe],
                        ["import", "--lon-col", "1", "--lat-col", "2", "-o", out / "x.pts", pipe]):
            for sig in (signal.SIGTERM, signal.SIGINT, signal.SIGHUP, signal.SIGQUIT):
                (out / "x.gpt").write_bytes(b"previous dataset")
                process = subprocess.Popen([os.environ["GPSTILES_BIN"], *map(str, command)],
                                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, preexec_fn=as_in_a_terminal)
                try:
                    wait_for_temp(out, process)
                    process.send_signal(sig)
                    assert process.wait(timeout=10) == -sig, (command[0], sig)
                finally:
                    process.kill()
                    process.wait()
                assert os.listdir(out) == ["x.gpt"], (command[0], sig, os.listdir(out))
                assert (out / "x.gpt").read_bytes() == b"previous dataset"


def test_a_signal_ignored_at_start_stays_ignored():
    """catches: `nohup gpstiles build` dying when the terminal closes (SIGHUP), or a build in the background of a script dying on Ctrl-C, because the cleanup handler replaced an ignored signal (Claude step 3a round 2)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        pipe, out = tmp / "in.fifo", tmp / "out"
        os.mkfifo(pipe)
        out.mkdir()
        for sig in (signal.SIGHUP, signal.SIGINT):
            def ignore(sig=sig):
                signal.signal(sig, signal.SIG_IGN)  # what nohup (SIGHUP) and a background job (SIGINT) do
            process = subprocess.Popen([os.environ["GPSTILES_BIN"], "build", "-o", str(out / "x.gpt"), str(pipe)],
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, preexec_fn=ignore)
            try:
                wait_for_temp(out, process)
                process.send_signal(sig)
                time.sleep(0.3)
                assert process.poll() is None, f"the build died on {sig.name}, which it was started to ignore"
                process.send_signal(signal.SIGTERM)
                assert process.wait(timeout=10) == -signal.SIGTERM
            finally:
                process.kill()
                process.wait()
            assert os.listdir(out) == [], os.listdir(out)


def test_the_run_file_goes_next_to_the_output_by_default():
    """catches: runs written to the system temp folder (tmpfile, $TMPDIR) instead of next to the output, which can fill the system disk (DESIGN §5.3)"""
    if sys.platform != "darwin":
        return "SKIPPED: needs macOS (the ACL below is its way to allow creating but not deleting files)"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        good, out = tmp / "good.pts", tmp / "out"
        good.write_bytes(gpt.to_le_bytes([5, 4, 3]))
        out.mkdir()
        deny = f"{getpass.getuser()} deny delete_child"
        subprocess.run(["chmod", "+a", deny, str(out)], check=True)
        try:
            result = build(out / "x.gpt", good)
            left = sorted(p.name for p in out.iterdir())
        finally:
            subprocess.run(["chmod", "-a", deny, str(out)], check=True)
        lines = result.stderr.splitlines()
        assert result.returncode == 1 and len(lines) == 2 and len(left) == 2, (result, left)
        run_file = [name for name in left if name.startswith("gpstiles-runs-")]
        assert run_file and lines[0] == f"gpstiles build: {out / run_file[0]}: left behind, delete it by hand (Permission denied)", lines


def test_a_file_size_limit_is_a_clean_error():
    """catches: a failed write (disk full, file too large) killing the program or skipped by the cleanup, leaving a temp file or a changed output"""
    if sys.platform == "linux" and ("/tsan/" in os.environ.get("GPSTILES_BIN", "") or "TSAN_OPTIONS" in os.environ):
        return "SKIPPED: Linux TSan v3 runtime fails to map /tmp/tsan.rodata (512 KiB) before main() under RLIMIT_FSIZE < 512 KiB"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        pts, out, runs = tmp / "in.pts", tmp / "out", tmp / "runs"
        pts.write_bytes(gpt.to_le_bytes(random_codes(1000)))  # runs: 8,000 bytes; .gpt: 8,256 bytes
        out.mkdir()
        runs.mkdir()
        (out / "x.gpt").write_bytes(b"previous dataset")
        for limit, failing in [(4000, runs), (8100, out / "x.gpt")]:
            def limit_file_size(limit=limit):
                resource.setrlimit(resource.RLIMIT_FSIZE, (limit, limit))
            result = subprocess.run([os.environ["GPSTILES_BIN"], "build", "--tmp", str(runs), "-o", str(out / "x.gpt"),
                                     str(pts)], capture_output=True, text=True, timeout=30, preexec_fn=limit_file_size)
            assert result.returncode == 1, (limit, result)
            assert result.stderr == f"gpstiles build: {failing}: File too large\n", (limit, result.stderr)
            assert os.listdir(out) == ["x.gpt"] and os.listdir(runs) == [], (os.listdir(out), os.listdir(runs))
            assert (out / "x.gpt").read_bytes() == b"previous dataset"


def test_parent_dir_sync_error_is_reported_cleanly():
    """catches: parent directory not opened for fsync before rename, or a parent-dir open error leaving temp files, printing a bogus 'left behind' line, or overwriting the previous output"""
    if hasattr(os, "geteuid") and os.geteuid() == 0:
        return "SKIPPED: running as root bypasses 0o300 directory read-permission denial"
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        pts = tmp / "in.pts"
        pts.write_bytes(gpt.to_le_bytes([1, 2, 3]))
        gpt_in = tmp / "in.gpt"
        gpt_in.write_bytes(gpt.gpt_bytes([1, 2, 3]))
        out = tmp / "out"
        out.mkdir()
        targets = [
            (out / "x.pts", ["import", "--lon-col", "3", "--lat-col", "4", "-o", out / "x.pts", FIXTURES / "tdrive_small.txt"]),
            (out / "x.gpt", ["build", "--tmp", tmp, "-o", out / "x.gpt", pts]),
            (out / "x.png", ["render", gpt_in, "0", "0", "0", "-o", out / "x.png"]),
        ]
        for path, _ in targets:
            path.write_bytes(b"previous output")
        out.chmod(0o300)  # write + search allowed (mkstemp/write/unlink work), read denied (open parent dir fails EACCES)
        try:
            results = [gpstiles(*cmd) for _, cmd in targets]
        finally:
            out.chmod(0o755)
        for (path, cmd), result in zip(targets, results):
            lines = result.stderr.splitlines()
            assert result.returncode == 1 and result.stdout == "", (cmd[0], result)
            assert len(lines) == 1 and path.name in lines[0] and "Permission denied" in lines[0] and "left behind" not in lines[0], (cmd[0], lines)
            assert path.read_bytes() == b"previous output", (cmd[0], "existing output changed despite parent-dir open failure")
        assert sorted(os.listdir(out)) == ["x.gpt", "x.png", "x.pts"], os.listdir(out)


def test_folder_output_paths_are_refused_upfront():
    """catches: -o naming a folder, symlink to folder, '.', '..', or trailing-slash path doing input work before failing at rename"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        pts = tmp / "in.pts"
        pts.write_bytes(gpt.to_le_bytes([1, 2, 3]))
        gpt_in = tmp / "in.gpt"
        gpt_in.write_bytes(gpt.gpt_bytes([1, 2, 3]))
        folder = tmp / "dir"
        folder.mkdir()
        dir_link = tmp / "dir-link"
        dir_link.symlink_to(folder)
        for bad_out in (str(folder), f"{folder}/", str(dir_link), ".", ".."):
            for cmd in (
                ["import", "--lon-col", "3", "--lat-col", "4", "-o", bad_out, str(FIXTURES / "tdrive_small.txt")],
                ["build", "-o", bad_out, str(pts)],
                ["render", str(gpt_in), "0", "0", "0", "-o", bad_out],
            ):
                res = subprocess.run([os.path.abspath(os.environ["GPSTILES_BIN"]), *cmd],
                                     cwd=folder, capture_output=True, text=True, timeout=30)
                assert res.returncode == 1 and res.stdout == "", (bad_out, cmd[0], res)
                assert len(res.stderr.splitlines()) == 1 and "is a folder" in res.stderr, (bad_out, cmd[0], res.stderr)
        assert dir_link.is_symlink(), "symlink to folder was replaced"
        assert os.listdir(folder) == [], os.listdir(folder)
        # Destination validation runs BEFORE input work: bad input + folder output reports the folder first.
        for cmd in (
            ["render", "/dev/null", "0", "0", "0", "-o", "."],
            ["build", "-o", ".", "/dev/null"],
            ["import", "--lon-col", "3", "--lat-col", "4", "-o", ".", str(tmp / "missing.txt")],
        ):
            res = subprocess.run([os.path.abspath(os.environ["GPSTILES_BIN"]), *cmd],
                                 cwd=folder, capture_output=True, text=True, timeout=30)
            assert res.returncode == 1 and "is a folder" in res.stderr, (cmd[0], res)


def test_parent_dir_rotation_publishes_to_pinned_dir():
    """catches: pathname-based rename/unlink publishing into a newly rotated directory instead of the pinned parent directory fd"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        fifo = tmp / "in.fifo"
        os.mkfifo(fifo)
        rot = tmp / "rot"
        moved = tmp / "rot_moved"
        rot.mkdir()
        proc = subprocess.Popen(
            [os.environ["GPSTILES_BIN"], "import", "--lon-col", "3", "--lat-col", "4", "-o", str(rot / "out.pts"), str(fifo)],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        try:
            wait_for_temp(rot, proc)
            rot.rename(moved)
            rot.mkdir()  # fresh empty directory now sits at the original pathname
            with open(fifo, "wb") as w:
                w.write(b"1,t,116.51172,39.92123\n2,t,116.51173,39.92124\n")
            out_s, err_s = proc.communicate(timeout=15)
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()
        assert proc.returncode == 0 and err_s == "" and "imported=2 " in out_s, (proc.returncode, out_s, err_s)
        assert sorted(os.listdir(rot)) == [], f"replacement dir touched: {os.listdir(rot)}"
        assert sorted(os.listdir(moved)) == ["out.pts"] and (moved / "out.pts").stat().st_size == 16, os.listdir(moved)


def test_relative_output_paths_sync_current_directory():
    """catches: folder_of() mishandling a bare relative output filename (no slash) when opening '.' for parent-dir fsync"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        bin_path = os.path.abspath(os.environ["GPSTILES_BIN"])
        r1 = subprocess.run([bin_path, "import", "--lon-col", "3", "--lat-col", "4", "-o", "out.pts",
                             str(FIXTURES / "tdrive_small.txt")], cwd=tmp, capture_output=True, text=True, timeout=30)
        assert r1.returncode == 0 and r1.stderr == "", r1
        r2 = subprocess.run([bin_path, "build", "-o", "out.gpt", "out.pts"],
                            cwd=tmp, capture_output=True, text=True, timeout=30)
        assert r2.returncode == 0 and r2.stderr == "", r2
        r3 = subprocess.run([bin_path, "build", "-o", "./sub.gpt", "out.pts"],
                            cwd=tmp, capture_output=True, text=True, timeout=30)
        assert r3.returncode == 0 and r3.stderr == "", r3
        assert (tmp / "out.gpt").read_bytes() == (tmp / "sub.gpt").read_bytes()
        r4 = subprocess.run([bin_path, "render", "out.gpt", "0", "0", "0", "-o", "out.png"],
                            cwd=tmp, capture_output=True, text=True, timeout=30)
        assert r4.returncode == 0 and r4.stderr == "", r4
        assert sorted(os.listdir(tmp)) == ["out.gpt", "out.png", "out.pts", "sub.gpt"], os.listdir(tmp)


def test_the_memory_that_it_asks_for_is_enough():
    """catches: a --mem that is refused with the advice to give as much, because a run holds only whole records (step 50)"""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        (tmp / "few.csv").write_text("lon,lat,time,speed\n1,2,1700000000,3\n4,5,1700000060,\n")
        made = gpstiles("import", "--lon-col", "lon", "--lat-col", "lat", "--time-col", "time", "--value", "speed=speed", "-o", tmp / "few.pts", tmp / "few.csv")
        assert made.returncode == 0, made
        few = (tmp / "few.pts").read_bytes()
        head, columns = bytearray(few[:60]), few[60 + 2 * 24:]
        most = 256 * 2 ** 20  # as many bytes as fit into the 256 runs of 1 MiB
        for size, n in ((8, most // 8), (8, most // 8 + 1), (24, most // 24 - 256), (24, most // 24), (24, 2 * most // 24)):
            with open(tmp / "many.pts", "wb") as f:  # nothing but a header, and holes
                if size == 24:
                    struct.pack_into("<Q", head, 16, n)
                    struct.pack_into("<I", head, 56, zlib.crc32(head[:56]))
                    f.write(head)
                f.truncate(f.tell() + n * size)
                f.seek(0, os.SEEK_END)
                f.write(columns if size == 24 else b"")
            least = -(-(-(-n // 256) * size) // 2 ** 20)  # a 256th of the records, in MiB
            for mem in {1, least - 1, least} - {0}:
                said = build(tmp / "out.gpt2", tmp / "many.pts", extra=("--tmp", tmp / "no such folder", "--mem", f"{mem}M", *(("--time-step", 60) if size == 24 else ())))
                assert said.returncode != 0 and (f"use --mem {least}M or more" in said.stderr) == ("--mem is too small" in said.stderr) == (mem < least), (size, n, mem, least, said)
