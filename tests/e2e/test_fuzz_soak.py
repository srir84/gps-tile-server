"""How tools/fuzz.sh judges a long fuzzing run (step 29). The lines that start the fuzzers and add up what they did are run here
with small programs in their place."""
import json
import pathlib
import re
import subprocess
import sys
import tempfile
import time

SCRIPT = (pathlib.Path(__file__).resolve().parents[2] / "tools" / "fuzz.sh").read_text()
SOAK = re.search(r"<<'PY'\n(import glob, json, math.*?)\nPY\n", SCRIPT, flags=re.S)[1]

WORKERS = sum(int(n) for n in re.findall(r'^    \("\w+", +\w+, +(\d+), \d+\),$', SOAK, flags=re.M))

FAKE = """#!{python} -I
import os, pathlib, signal, sys, time
args = dict(a[1:].split("=", 1) for a in sys.argv[1:] if a.startswith("-"))
signal.signal(signal.SIGTERM, lambda *_: (print("stat::number_of_executed_units: 3", flush=True), os._exit(72)))
prefix, seen = args.get("artifact_prefix"), pathlib.Path(sys.argv[0] + ".seen")
if prefix is None:  # one input again
    again
    sys.exit(0)
{begins}
time.sleep(max(0.0, float(pathlib.Path(sys.argv[0]).parents[1].joinpath("end").read_text()) - time.time()))
if {where}:
    first = not seen.exists()
    seen.touch()
    {does}
print("stat::number_of_executed_units: 7")
"""

# They wait until all are there, and nobody can stop them before their end.
UNSTOPPABLE = f"""signal.signal(signal.SIGTERM, signal.SIG_IGN)
ready, late = pathlib.Path(sys.argv[0]).parents[1] / "ready", time.time() + 30
ready.mkdir(exist_ok=True)
(ready / str(os.getpid())).touch()
while len(list(ready.iterdir())) < {WORKERS} and time.time() < late: time.sleep(0.01)"""


def soak(does, again="pass", cpu_hours=None, where='"_wm_w0_" in prefix', begins="pass"):
    """Runs one: what the first wm worker does, or others, and what happens when an input that it saved runs again."""
    with tempfile.TemporaryDirectory() as tmp:
        tmp = pathlib.Path(tmp)
        for folder, targets in (("out", ("gpt2", "wm", "for64", "http", "import", "counts", "manifest", "sidecar", "zones")), ("small", ("gpt2",))):
            (tmp / folder).mkdir()
            for t in targets:
                f = tmp / folder / f"fuzz_{t}"
                f.write_text(FAKE.replace("again\n", again + "\n").replace("{begins}", begins).replace("{python}", sys.executable).replace("{where}", where).replace("{does}", does))
                f.chmod(0o755)
        (tmp / "work").mkdir()
        (tmp / "logs").mkdir()
        (tmp / "end").write_text(str(time.time() + 0.5))  # the first round ends for all of them at the same moment
        assert SOAK.count("SLOW_CPU_SEC = 5.0") == 1
        mode = ("wall_sec", "1") if cpu_hours is None else ("cpu_hours", str(cpu_hours))
        r = subprocess.run([sys.executable, "-I", "-B", "-c", SOAK.replace("SLOW_CPU_SEC = 5.0", "SLOW_CPU_SEC = 0.5"), tmp / "out", tmp / "small", tmp / "work",
                            tmp / "logs", *mode, "f" * 64, "e" * 64, "none"], capture_output=True, text=True, timeout=60)
        summary = tmp / "logs" / "soak_summary.json"
        return r, json.loads(summary.read_text()) if summary.exists() else None, sorted(p.name.split("_r1_")[0] for p in (tmp / "logs").iterdir() if "_r1_" in p.name)


def test_a_busy_machine_is_not_a_finding():
    """catches: a run of a day that ends with a false alarm, because the machine was busy and an input took 10 seconds on the clock
    (step 42), or an input that is slow and passes for a busy machine"""
    late = 'first and (pathlib.Path(prefix + "timeout-1").touch(), pathlib.Path(prefix + "slow-unit-2").touch(), sys.exit(70))'
    r, summary, saved = soak(late)
    assert r.returncode == 0 and summary["failures"] == 0 and summary["starved"] == 2 and saved == ["starved_crash_wm_w0"] * 2, (r.stdout[-900:], r.stderr[-600:])
    assert "not slow: crash_wm_w0_r1_timeout-1" in r.stdout and summary["targets"]["wm"]["execs"] == 7, r.stdout
    for again in ("sys.exit(77)", "t = time.process_time()\n    while time.process_time() < t + 0.7: pass"):
        r, summary, saved = soak(late, again)
        assert r.returncode == 1 and summary["failures"] == 1 and "FAIL worker wm_w0_r1 rc=70" in r.stdout and "crash_wm_w0" in saved, (again, r.stdout[-900:], r.stderr[-600:])
    r, summary, _ = soak("sys.exit(70)")  # a timeout without its input
    assert r.returncode == 1 and summary["failures"] == 1, r.stdout


def test_a_finding_ends_the_run_and_is_written_down():
    """catches: a crash that ends the run without a summary, one that is only seen in the exit code, or stopped workers that are
    called crashes"""
    for does in ('(pathlib.Path(prefix + "crash-1").touch(), sys.exit(77))', "sys.exit(77)", 'pathlib.Path(prefix + "leak-1").touch()'):
        r, summary, _ = soak(does)
        assert r.returncode == 1 and summary["failures"] == 1 and "Traceback" not in r.stderr and r.stdout.count("FAIL worker") == 1, (does, r.stdout[-900:], r.stderr[-900:])
        assert r.stdout.count("STOPPED") + r.stdout.count("DONE") == WORKERS - 1, r.stdout
    # All of them: some have ended when they are to be stopped.
    r, summary, _ = soak("sys.exit(77)", where="True", begins=UNSTOPPABLE)
    assert WORKERS > 10 and summary["failures"] == WORKERS and r.returncode == 1 and "Traceback" not in r.stderr, (r.stdout[-900:], r.stderr[-900:])


def test_the_time_of_a_starved_worker_is_made_up_for():
    """catches: a run that ends before its hours are full because one of its workers has"""
    late = 'first and (pathlib.Path(prefix + "timeout-1").touch(), sys.exit(70))\n    t = time.process_time()\n    while time.process_time() < t + 0.4: pass'
    r, summary, _ = soak(late, cpu_hours=1.5 / 3600)
    assert r.returncode == 0 and summary["total_cpu_sec"] >= 1.5 and summary["failures"] == 0, (r.stdout[-900:], r.stderr[-600:])
