"""How tools/fuzz.sh judges a long fuzzing run (step 29). The lines that start the fuzzers and add up what they did are run here
with small programs in their place."""
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import time

FUZZ = pathlib.Path(__file__).resolve().parents[2] / "tools" / "fuzz.sh"
SCRIPT = FUZZ.read_text()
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


# Each says how many there are when it begins, as the `cov` of its log. The first ones wait until there are {at_once}.
SHIFTS = """import atexit
running, met = (pathlib.Path(sys.argv[0]).parents[1] / name for name in ("running", "met"))
running.mkdir(exist_ok=True)
me, late, most = running / str(os.getpid()), time.time() + 30, 0
me.touch()
atexit.register(me.unlink)
while True:
    most = max(most, len(list(running.iterdir())))
    if most >= {at_once}: met.touch()
    if met.exists() or time.time() > late: break
    time.sleep(0.01)
print(f"cov: {{most}} ft: 1")"""


def soak(does, again="pass", cpu_hours=None, where='"_wm_w0_" in prefix', begins="pass", at_once=WORKERS):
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
        assert SOAK.count("SLOW_CPU_SEC = 5.0") == SOAK.count("done_cpu > 30.0") == 1
        program = SOAK.replace("SLOW_CPU_SEC = 5.0", "SLOW_CPU_SEC = 0.5").replace("done_cpu > 30.0", "done_cpu > 1.0")
        mode = ("wall_sec", "1") if cpu_hours is None else ("cpu_hours", str(cpu_hours))
        r = subprocess.run([sys.executable, "-I", "-B", "-c", program, tmp / "out", tmp / "small", tmp / "work",
                            tmp / "logs", *mode, "f" * 64, "e" * 64, "none", str(at_once)], capture_output=True, text=True, timeout=60)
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
    """catches: a run that ends before its hours are full because one of its workers has, and one that counts a round that never was"""
    late = 'first and (pathlib.Path(prefix + "timeout-1").touch(), sys.exit(70))\n    t = time.process_time()\n    while time.process_time() < t + 0.4: pass'
    r, summary, _ = soak(late, cpu_hours=1.5 / 3600)
    assert r.returncode == 0 and summary["total_cpu_sec"] >= 1.5 and summary["failures"] == 0, (r.stdout[-900:], r.stderr[-600:])
    assert summary["rounds"] == r.stdout.count("fuzz soak round "), r.stdout[-900:]


def test_no_more_than_so_many_at_a_time():
    """catches: a long run that takes every processor of somebody who wants to go on working, workers that had to wait and are forgotten, or that begin although
    there is a finding already, and a run of shifts that takes its shifts for idle time and goes on for many hours too long (step 51)"""
    r, summary, _ = soak("pass", begins=SHIFTS.format(at_once=5), at_once=5)
    assert r.returncode == 0 and r.stdout.count("DONE worker") == WORKERS and summary["at_once"] == 5, (r.stdout[-900:], r.stderr[-600:])
    assert sum(t["execs"] for t in summary["targets"].values()) == 7 * WORKERS and max(t["max_cov"] for t in summary["targets"].values()) == 5, summary
    assert soak("pass", at_once=99)[1]["at_once"] == WORKERS
    # The first one finds something at once. Of the others only those of its shift have begun.
    r, summary, _ = soak("pass", begins='if "_gpt2_w0_" in prefix: sys.exit(77)\ntime.sleep(20)', at_once=4)
    assert r.returncode == 1 and summary["failures"] == 1 and (r.stdout.count("STOPPED worker"), r.stdout.count("DONE worker")) == (3, 0), (r.stdout[-900:], r.stderr[-600:])
    # Of 360 seconds the first round does few, and the second is to do the rest: for each worker about as long as the first, though only two are at work at a time.
    busy = "t = time.process_time()\n    while time.process_time() < t + 0.2: pass\n    '_r2_' in prefix and sys.exit(77)"
    r, summary, _ = soak(busy, where="True", cpu_hours=0.1, at_once=2)
    first, second = [int(n) for n in re.findall(r"at a time, for (\d+)s wall each", r.stdout)]
    most = 1 + 1.04 * 360 * 2 * summary["wall_sec"] / (WORKERS * WORKERS * 0.2)  # two at a time, each with at least 0.2 s of a processor: however busy the machine is, it is never planned to be more
    assert summary["rounds"] == 2 and first == 28 and second <= most, (first, second, most, r.stdout[-900:], r.stderr[-600:])
    for wrong in ("0", "-1", "x", "05", "2.5"):
        r = subprocess.run(["bash", FUZZ, "soak-wall", "1", wrong], env={**os.environ, "FUZZ_CC": "cc"}, capture_output=True, text=True, timeout=30)  # refused before any compiler is used
        assert r.returncode == 2 and "at_once is a whole number from 1 on" in r.stderr and not r.stdout, (wrong, r.stdout[-300:], r.stderr[-300:])
