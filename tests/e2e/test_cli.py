"""The gpstiles command line: exit codes and messages scripts rely on (TESTING.md §10)."""
import os
import pathlib
import subprocess


def run(*args):
    return subprocess.run([os.environ["GPSTILES_BIN"], *args], capture_output=True, text=True, timeout=10)


def test_help_succeeds_on_stdout():
    """catches: `gpstiles help` exits non-zero or prints to stderr, so scripts think help failed"""
    result = run("help")
    assert result.returncode == 0, result.returncode
    assert result.stdout.startswith("usage: gpstiles"), result.stdout
    assert result.stderr == "", result.stderr


def test_no_command_is_a_one_line_usage_error():
    """catches: running gpstiles with no command exits 0 or prints a multi-line message, so a broken script looks successful"""
    result = run()
    assert result.returncode == 2, result.returncode
    lines = result.stderr.splitlines()
    assert len(lines) == 1, lines
    assert "missing command" in lines[0], lines[0]
    assert result.stdout == "", result.stdout


def test_unknown_command_is_one_line_error():
    """catches: a mistyped command exits 0 or floods the screen instead of one clear line"""
    result = run("biuld")
    assert result.returncode == 2, result.returncode
    lines = result.stderr.splitlines()
    assert len(lines) == 1, lines
    assert "unknown command 'biuld'" in lines[0], lines[0]
    assert result.stdout == "", result.stdout


def test_unknown_command_name_is_cut_short():
    """catches: a huge command name is echoed in full, so the 'one-line message' rule breaks"""
    result = run("x" * 5000)
    assert result.returncode == 2, result.returncode
    assert len(result.stderr) < 200, len(result.stderr)


def test_control_characters_in_name_stay_on_one_line():
    """catches: a command name with a newline or escape code splits the error or sends codes to the terminal"""
    result = run("bad\ncommand\x1b[31m")
    assert result.returncode == 2, result.returncode
    lines = result.stderr.splitlines()
    assert len(lines) == 1, lines
    assert "unknown command 'bad?command?[31m'" in lines[0], lines[0]


def test_subcommand_help_and_version_work():
    """catches: `gpstiles <cmd> --help` or `-h` failing with exit 2, or `--version` stuck on stale hardcoded version"""
    assert run("-h").returncode == 0
    assert run("--help").stdout.startswith("usage: gpstiles")
    for cmd in ("demo", "where", "import", "build", "info", "verify", "count", "render", "bench", "serve", "version"):
        for flag in ("--help", "-h"):
            r = run(cmd, flag)
            assert r.returncode == 0 and r.stderr == "", (cmd, flag, r)
            assert f"usage: gpstiles {cmd}" in r.stdout, (cmd, flag, r.stdout)
    r_help = run("help", "import")
    assert r_help.returncode == 0 and "--strict" in r_help.stdout, r_help
    r_ver = run("--version")
    assert r_ver.returncode == 0 and r_ver.stdout.startswith("gpstiles "), r_ver
    assert "1.1.0-dev" not in r_ver.stdout, r_ver.stdout


def test_help_and_usage_errors_say_what_the_help_file_says():
    """catches: a command without a text in src/help.txt, a text that is cut or runs into the next one, a usage error that explains another command"""
    text = (pathlib.Path(__file__).resolve().parents[2] / "src/help.txt").read_text(encoding="utf-8")
    texts = dict(part.split("\n", 1) for part in ("\n" + text).split("\n@ ")[1:])
    texts = {name: body.rstrip("\n") + "\n" for name, body in texts.items()}
    commands = [name for name in texts if name not in ("help", "version", "metrics")]
    assert len(commands) == 14 and all(f"\n  {name} " in texts["help"] for name in commands), commands
    assert run("help").stdout == run("--help").stdout == run("help", "help").stdout == run("help", "nonsense").stdout == texts["help"]
    for name in commands + ["version"]:
        assert run("help", name).stdout == run(name, "--help").stdout == texts[name], name
        usage = texts[name].split("\n")[0]
        assert usage.startswith(f"usage: gpstiles {name}"), usage
        wrong = run(name, "--nonsense")
        assert wrong.returncode == 2 and wrong.stdout == "" and wrong.stderr.count("\n") == 1, (name, wrong)
        assert usage in wrong.stderr or name == "manifest" and "want add, drop, or gc" in wrong.stderr, (name, wrong.stderr)
    assert run("help", "metrics").stdout == texts["metrics"] and "'gpstiles help metrics'" in texts["help"]
    assert run("manifest").stderr == f"gpstiles manifest: missing subcommand ({texts['manifest'].splitlines()[0]})\n"


def test_a_usage_line_names_every_option():
    """catches: an option that a command takes and its help doesn't name, or one that the help names and the command refuses (step 50)"""
    import concurrent.futures
    import re
    root = pathlib.Path(__file__).resolve().parents[2]
    texts = dict(part.split("\n", 1) for part in ("\n" + (root / "src/help.txt").read_text(encoding="utf-8")).split("\n@ ")[1:])
    names = re.findall(r'^    X\(\w+, "(-[^"]+)"', (root / "src/cli.h").read_text(encoding="utf-8"), re.M)
    assert len(names) == len(set(names)) > 50, names
    usage = {name: text.split("\n")[0] for name, text in texts.items() if name not in ("help", "metrics")}
    _, add, drop, gc = re.split(r"\b(?:add|drop|gc) (?=MANIFEST)", usage.pop("manifest"))
    usage |= {"manifest add": add, "manifest drop": drop, "manifest gc": gc, "version": usage["version"].removesuffix(" | --version")}
    assert len(usage) == 17, sorted(usage)

    def takes(asked):
        command, name = asked
        result = run(*command.split(), name, "?!", "--nonsense")  # so that it never does anything
        assert result.returncode == 2 and result.stdout == "" and result.stderr.count("\n") == 1, (asked, result)
        return f"bad argument '{name}'" not in result.stderr

    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        for command, line in usage.items():
            told = {name for name in names if re.search(rf"(?<![\w-]){name}(?![\w-])", line)}
            assert told == set(re.findall(r"(?<![\w-])--?[a-z][a-z0-9-]*", line)), (command, line)
            taken = {name for name, yes in zip(names, pool.map(takes, [(command, name) for name in names])) if yes}
            taken -= {"-o"} if command == "where" else set()  # read as a longitude, which can begin with a "-"
            assert taken == told, (command, "not told:", sorted(taken - told), "refused:", sorted(told - taken))


def test_an_option_given_twice():
    """catches: a script that adds an option behind the usual ones being refused, or answered with the first one; a question with two times that is answered as if one weren't there (step 50)"""
    import tempfile
    with tempfile.TemporaryDirectory() as folder:
        csv, pts, data = (os.path.join(folder, name) for name in ("p.csv", "p.pts", "p.gpt2"))
        with open(csv, "w", encoding="utf-8") as f:
            f.write("a,b,c,t\n1,2,3,1700000000\n4,5,6,1700000100\n")
        said = run("import", "--lon-col", "a", "--lat-col", "b", "--time-col", "t", "--lon-col", "3", "-o", csv, "-o", pts, csv)
        assert said.returncode == 0 and os.path.exists(pts), said
        assert run("build", "--time-step", "50", "--time-step", "7", "-o", data, pts).returncode == 0
        info = run("info", data).stdout
        assert "time_step=7\n" in info and "bounds=3.0" in info, info
        for twice in (("--t0", "5"), ("--t1", "6"), ("--bbox", "0,0,9,9"), ("--cache-mib", "0")):
            said = run("count", data, "--bbox", "0,0,9,9", "--t0", "5", "--t1", "6", "--cache-mib", "0", *twice)
            assert (said.returncode, said.stderr) == (2, f"gpstiles count: bad argument '{twice[0]}' (given more than once)\n"), said
        # These four decide what the numbers mean, or who may show the page: never a second one.
        for command, option, value, files in (("import", "--raw", "16", pts), ("build", "--grid", "0:60", pts), ("build", "--slot", "0", pts), ("merge", "--grid", "0:60", data),
                                              ("serve", "--allow-frame-origin", "http://localhost:1", data)):
            said = run(command, option, value, option, value, files)
            assert (said.returncode, said.stderr) == (2, f"gpstiles {command}: bad argument '{option}' (given more than once)\n"), said


def test_help_without_memory():
    """catches: help that ends well without a word, or a usage error with another exit code, when there's no memory for the text"""
    faulty = os.environ.get("GPSTILES_FI_BIN")
    if not faulty:
        return "SKIPPED: needs the fault-injection binary"

    def ask(*args):
        result = subprocess.run([faulty, *args], capture_output=True, text=True, timeout=10,
                                env=dict(os.environ, GPSTILES_FAULT="alloc:1:enomem:sticky"))
        return result.returncode, result.stdout, result.stderr

    for args, name in ((["help"], "help"), (["-h"], "help"), (["help", "count"], "help"), (["count", "--help"], "count"), (["version", "-h"], "version")):
        assert ask(*args) == (1, "", f"gpstiles {name}: out of memory\n"), (args, ask(*args))
    assert ask("count") == (2, "", "gpstiles count: missing arguments (try 'gpstiles help')\n"), ask("count")


def test_demo_command_builds_verified_gpt2_and_serves():
    """catches: `gpstiles demo` producing invalid .gpt2, failing to serve tiles/API, or leaking temp .gpt2 on SIGTERM"""
    import json
    import pathlib
    import re
    import signal
    import tempfile
    import urllib.request

    with tempfile.TemporaryDirectory() as tmp:
        out = pathlib.Path(tmp) / "flights.gpt2"
        r = run("demo", "--count", "4000", "--seed", "42", "--no-serve", "-o", str(out))
        assert r.returncode == 0 and "points=4000 " in r.stdout, r
        rv = run("verify", str(out))
        assert rv.returncode == 0 and "time=yes" in rv.stdout, rv

        assert run("demo", "--no-serve").returncode == 2
        assert run("demo", "--count", "0", "--no-serve", "-o", str(out)).returncode == 2
        assert run("demo", "--seed", "0", "--no-serve", "-o", str(out)).returncode == 2

        tdir = pathlib.Path(tmp) / "ephem"
        tdir.mkdir()
        env = dict(os.environ, TMPDIR=str(tdir))
        proc = subprocess.Popen(
            [os.environ["GPSTILES_BIN"], "demo", "--count", "2000", "--port", "0"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env,
        )
        try:
            line = proc.stdout.readline()
            m = re.search(r"http://127\.0\.0\.1:(\d+)/", line)
            assert m, f"expected listen URL, got {line!r} (stderr={proc.stderr.read()!r})"
            port = int(m.group(1))
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/datasets", timeout=5) as resp:
                data = json.loads(resp.read().decode("utf-8"))
            assert len(data["datasets"]) == 1 and data["datasets"][0]["id"] == "demo", data
            assert data["datasets"][0]["points"] == 2000 and data["datasets"][0]["time"]["min"] > 0, data
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/tiles/demo/0/0/0.png", timeout=5) as resp:
                png = resp.read()
            assert resp.status == 200 and png[:8] == b"\x89PNG\r\n\x1a\n", len(png)
        finally:
            proc.send_signal(signal.SIGTERM)
            proc.wait(timeout=5)
        leftover = list(tdir.iterdir())
        assert leftover == [], f"ephemeral demo .gpt2 leaked after SIGTERM: {leftover}"
