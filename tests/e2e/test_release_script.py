"""The part of tools/release.sh that puts finished packages into a folder and tags the commit (TESTING.md §12.7), how it signs the
macOS program, and tools/install-lib.sh when something goes wrong.

Each test runs exactly those lines of the script, with small files for packages, in a git repo of its own. Commands that it calls
can be replaced: by one that fails, or that is hit by Ctrl-C or TERM just after its work is done. tests/validate/step-9.sh makes whole releases.
"""
import concurrent.futures
import hashlib
import os
import pathlib
import platform
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[2]
SCRIPT = (ROOT / "tools" / "release.sh").read_text()
PUBLISH = SCRIPT[SCRIPT.index("# Puts the packages and their checksums into a folder"):SCRIPT.index('if [ "$package_only" = 1 ]; then\n    dest=')]
DIE = re.search(r"^die\(\) \{\n.*?^\}\n", SCRIPT, flags=re.S | re.M)[0]
PACKAGES = ["a.tar.gz", "liba.tar.gz"]
FILES = PACKAGES + [p + ".sha256" for p in PACKAGES]


class Place:
    """A folder for packages (repo/dist), and a build of them in repo/work."""

    def __init__(self, tmp):
        self.tmp, self.repo = pathlib.Path(tmp), pathlib.Path(tmp) / "repo"
        self.dist, self.tools = self.repo / "dist", self.tmp / "tools"
        self.tools.mkdir()
        (self.repo / "work").mkdir(parents=True)
        self.dist.mkdir()
        self.build("new")
        self.env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
        self.env.update(GIT_CONFIG_NOSYSTEM="1", GIT_CONFIG_GLOBAL="/dev/null", GIT_AUTHOR_NAME="t", GIT_AUTHOR_EMAIL="t@localhost",
                        GIT_COMMITTER_NAME="t", GIT_COMMITTER_EMAIL="t@localhost")
        for args in (["init", "-q"], ["commit", "-q", "--allow-empty", "-m", "one"]):
            subprocess.run(["git", "-C", self.repo, *args], check=True, env=self.env)

    def build(self, what):
        for p in PACKAGES:
            (self.repo / "work" / p).write_text(f"{what} {p}")
            (self.repo / "work" / (p + ".sha256")).write_text(hashlib.sha256(f"{what} {p}".encode()).hexdigest() + f"  {p}\n")

    def replace(self, command, body):
        """`command` becomes a script. In it, $real is the real one, and `hit INT` does what Ctrl-C does to release.sh."""
        path = self.tools / command
        real = shutil.which(command)
        path.write_text(f"#!/bin/bash\nreal={real}\nhit() {{ kill -$1 $PPID; }}\n{body}\n")
        path.chmod(0o755)

    def restore(self):
        for f in self.tools.iterdir():
            f.unlink()

    def publish(self, version="1.2.3", tag=True):
        """Exit status and what was said."""
        code = (f"set -u\n{DIE}\nversion={version}\nwork=$PWD/work\nmy_host=here\ncommit=$(git rev-parse HEAD)\n"
                f"packages=({' '.join(PACKAGES)})\n{PUBLISH}\npublish dist '{'v' + version if tag else ''}'\necho released\n")
        r = subprocess.run(["bash", "-c", code], cwd=self.repo, env={**self.env, "PATH": f"{self.tools}:{self.env['PATH']}"},
                           capture_output=True, text=True, timeout=60)
        return r.returncode, r.stdout + r.stderr

    def tags(self):
        return subprocess.run(["git", "-C", self.repo, "tag"], check=True, capture_output=True, text=True, env=self.env).stdout.split()

    def there(self):
        """The folder: what each name holds, also the hidden ones and the links."""
        return {p.name: os.readlink(p) if p.is_symlink() else p.read_text() if p.is_file() else sorted(q.name for q in p.iterdir())
                for p in self.dist.iterdir()}

    def built(self):
        return {f: (self.repo / "work" / f).read_text() for f in FILES}


def test_a_release_is_whole_and_replaces_nothing():
    """catches: a release that lacks a file or its tag, leaves its working files behind, gives a checksum its name before the
    packages, or takes the place of something that has the name already: a file, a folder, or a link to nothing"""
    with tempfile.TemporaryDirectory() as tmp:
        p = Place(tmp)
        (p.dist / ".other.part.123").write_text("not ours")
        others = p.there()
        for name in FILES:
            for thing in ("file", "folder", "link"):
                at = p.dist / name
                {"file": lambda: at.write_text("old"), "folder": at.mkdir, "link": lambda: at.symlink_to("nowhere")}[thing]()
                before = p.there()
                rc, said = p.publish()
                assert rc == 1 and "nothing released" in said and name in said and p.there() == before and p.tags() == [], (name, thing, said)
                at.rmdir() if thing == "folder" else at.unlink()
        p.replace("link", f'echo "${{2##*/}}" >> "{tmp}/order"\nexec $real "$@"')
        rc, said = p.publish()
        assert (rc, said) == (0, "released\n") and p.there() == {**p.built(), **others} and p.tags() == ["v1.2.3"], said
        assert (p.tmp / "order").read_text().split() == FILES, "a package has its name before it is whole"
        kind = subprocess.run(["git", "-C", p.repo, "cat-file", "-t", "v1.2.3"], capture_output=True, text=True, env=p.env).stdout
        assert kind == "tag\n"
        p.build("newer")
        before = p.there()
        rc, said = p.publish()
        assert rc == 1 and "already exists" in said and p.there() == before and p.tags() == ["v1.2.3"]

        # Something takes a name after the look at it.
        for name in FILES:
            (p.dist / name).unlink()
        p.replace("link", f'case $2 in *.sha256) [ -e "$2" ] || echo theirs > "$2" ;; esac\nexec $real "$@"')
        rc, said = p.publish("1.2.4")
        assert rc == 1 and "nothing released" in said and p.there() == {**others, FILES[2]: "theirs\n"} and p.tags() == ["v1.2.3"], said


def test_ctrl_c_at_any_step_leaves_nothing_or_everything():
    """catches: Ctrl-C, or a terminal that is closed, that leaves a tag without packages, a package without the others, or a lock that
    keeps out the next release, and says that nothing happened"""
    def interrupt(command):
        for call in range(1, 9):
            with tempfile.TemporaryDirectory() as tmp:
                p = Place(tmp)
                # The command's n-th call ends its work, and then Ctrl-C comes, or TERM, which bash never survives by itself. What the
                # command did is only known by looking.
                p.replace(command, f'echo x >> "{tmp}/calls"\n$real "$@"\nrc=$?\n[ "$(wc -l < "{tmp}/calls")" -ne {call} ] || hit {"TERM" if call % 2 else "INT"}\nexit $rc')
                rc, said = p.publish()
                calls = (pathlib.Path(tmp) / "calls").read_text().count("x")
                if calls < call and rc == 0:
                    assert "released" in said, (command, call, said)
                    return call - 1
                p.restore()
                if rc == 0:  # it came when all was done already
                    assert p.there() == p.built() and p.tags() == ["v1.2.3"], (command, call, said, p.there())
                else:
                    # TERM may end it at once while there is nothing yet to undo.
                    assert p.there() == {} and p.tags() == [], (command, call, rc, said, p.there(), p.tags())
                    assert (rc == 1 and "nothing released" in said) or (rc, said) == (-15, ""), (command, call, rc, said)
                    assert p.publish() == (0, "released\n") and p.there() == p.built(), (command, call)
        raise AssertionError(f"{command} was called more than 8 times: raise the limit")

    commands = ("mkdir", "ln", "mktemp", "cp", "git", "link", "rm", "readlink")
    with concurrent.futures.ThreadPoolExecutor(len(commands)) as pool:
        done = dict(zip(commands, pool.map(interrupt, commands)))
    assert done["cp"] == done["link"] == 4 and min(done.values()) >= 1, done


def test_what_cannot_be_undone_is_said():
    """catches: a release that failed, says that nothing was released, and has left its tag or files"""
    with tempfile.TemporaryDirectory() as tmp:
        p = Place(tmp)
        p.replace("link", f'case $2 in *lib*.sha256) touch "{p.repo}/.git/refs/tags/v1.2.3.lock"; exit 1 ;; esac\nexec $real "$@"')
        rc, said = p.publish()
        assert rc == 1 and "Remove yourself: the tag v1.2.3" in said and "nothing released" not in said and p.there() == {} and p.tags() == ["v1.2.3"], said
    with tempfile.TemporaryDirectory() as tmp:
        p = Place(tmp)
        p.replace("link", 'case $2 in *lib*.sha256) exit 1 ;; esac\nexec $real "$@"')
        p.replace("rm", 'case $2 in */a.tar.gz) exit 1 ;; esac\nexec $real "$@"')
        rc, said = p.publish()
        assert rc == 1 and "Remove yourself: 'dist/a.tar.gz'" in said and "nothing released" not in said and set(p.there()) == {"a.tar.gz"}, said
        assert p.tags() == []
    with tempfile.TemporaryDirectory() as tmp:  # a tag that somebody else has made meanwhile isn't ours to remove
        p = Place(tmp)
        p.replace("git", '[ "$1" != tag ] || $real tag v1.2.3\nexec $real "$@"')
        rc, said = p.publish()
        assert rc == 1 and "nothing released" in said and p.there() == {} and p.tags() == ["v1.2.3"], said


def test_a_test_package_replaces_the_one_before():
    """catches: an old test package that is gone after a failure, or a new one put into a folder with its name"""
    with tempfile.TemporaryDirectory() as tmp:
        p = Place(tmp)
        assert p.publish("test", tag=False) == (0, "released\n") and p.there() == p.built() and p.tags() == []
        old = p.built()
        p.build("newer")
        p.replace("mv", 'case $3 in */liba.tar.gz) exit 1 ;; esac\nexec $real "$@"')
        rc, said = p.publish("test", tag=False)
        assert rc == 1 and "may hold files of this build and of an older one" in said, said
        assert p.there() == {**old, "a.tar.gz": "newer a.tar.gz"}
        p.restore()
        assert p.publish("test", tag=False) == (0, "released\n") and p.there() == p.built()
        (p.dist / "a.tar.gz").unlink()
        (p.dist / "a.tar.gz").mkdir()
        rc, said = p.publish("test", tag=False)
        assert rc == 1 and "a.tar.gz is a folder" in said and p.there()["a.tar.gz"] == []


def test_two_releases_do_not_mix():
    """catches: two releases that write into one folder at the same time, or a lock that is taken away from its owner"""
    with tempfile.TemporaryDirectory() as tmp:
        p = Place(tmp)
        (p.dist / ".release.lock").symlink_to("there:77:1")
        rc, said = p.publish()
        assert rc == 1 and "another release (there:77:1)" in said and "rm 'dist/.release.lock'" in said, said
        assert p.there() == {".release.lock": "there:77:1"} and p.tags() == []


def test_git_that_cannot_answer_is_not_a_no():
    """catches: a release of a version whose tag is on another commit, because the question for the tag failed"""
    asks = re.search(r"^tag_exists\(\) \{\n.*?^\}\n", SCRIPT, flags=re.S | re.M)[0]
    with tempfile.TemporaryDirectory() as tmp:
        p = Place(tmp)

        def said():
            r = subprocess.run(["bash", "-c", f"set -u\n{DIE}\nversion=1.2.3\n{asks}\nif tag_exists; then echo yes; else echo no; fi"], cwd=p.repo,
                               env={**p.env, "PATH": f"{p.tools}:{p.env['PATH']}"}, capture_output=True, text=True, timeout=60)
            return r.returncode, r.stdout + r.stderr

        assert said() == (0, "no\n")
        subprocess.run(["git", "-C", p.repo, "tag", "v1.2.3"], check=True, env=p.env)
        assert said() == (0, "yes\n")
        p.replace("git", "exit 128")
        rc, text = said()
        assert rc == 1 and "git can't say" in text and "no\n" not in text, text


def test_the_macos_program_is_signed_for_pages_of_16_kib():
    """catches: a signature that macOS refuses, or that vouches for less than the whole program; or 18,000 empty bytes in it, as GitHub's
    `codesign` leaves them: step 51 had 4,694 B of room there instead of 9,148"""
    if platform.system() != "Darwin" or platform.machine() != "arm64":
        return "SKIPPED: not a Mac with an arm64 processor"
    check = ["codesign", "--verify", "--strict"]
    with tempfile.TemporaryDirectory(prefix="gpstiles-sign-") as tmp:
        program = pathlib.Path(tmp) / "gpstiles"
        sign = [sys.executable, "-I", "-B", str(ROOT / "tools/macho_sign.py"), str(program)]
        shutil.copy(os.environ["GPSTILES_BIN"], program)
        subprocess.run(["strip", "-x", program], check=True)
        linked = program.read_bytes()
        subprocess.run(sign, check=True)
        new = program.read_bytes()
        at = commands(new)
        begin, size = struct.unpack_from("<2I", new, at[0x1D] + 8)
        rest = bytearray(linked[:begin])
        for a, n in ((at[0x1D] + 12, 4), (at[0x19] + 32, 8), (at[0x19] + 48, 8)):  # how large the signature is, and the segment that ends with it
            rest[a:a + n] = new[a:a + n]
        assert begin + size == len(new) and rest == new[:begin], "more than the signature has changed"
        length = struct.unpack_from(">I", new, begin + 4)[0]
        assert length <= size < length + 16 and len(linked) - len(new) > begin // 4096 * 32 // 2, (len(linked), len(new), length, size)
        about = subprocess.run(["codesign", "-dvv", program], stderr=subprocess.PIPE, text=True, check=True).stderr
        assert f"hashes={(begin + 16383) // 16384}+0 " in about and "Signature=adhoc" in about, about
        subprocess.run([*check, program], check=True)
        says = [subprocess.run([p, "--version"], stdout=subprocess.PIPE, check=True).stdout for p in (program, os.environ["GPSTILES_BIN"])]
        assert says[0] == says[1] and says[0].startswith(b"gpstiles"), says
        for again in (["true"], ["codesign", "--force", "--sign", "-", "--pagesize", "16384", program]):  # whatever signature it had before
            subprocess.run(again, check=True, stderr=subprocess.DEVNULL)
            subprocess.run(sign, check=True)
            assert program.read_bytes() == new, again
        for a in (4095, begin // 2, begin - 1):  # no byte may change, from the first page to the last
            program.write_bytes(new[:a] + bytes([new[a] ^ 1]) + new[a + 1:])
            assert subprocess.run([*check, program], stderr=subprocess.DEVNULL).returncode != 0, a
        for wrong, why in ((new[:-1], "last part"), (new[:begin], "last part"), (b"#!/bin/sh\n" * 9, "not a macOS program"), (b"", "")):
            program.write_bytes(wrong)
            r = subprocess.run(sign, stderr=subprocess.PIPE, text=True)
            assert r.returncode == 1 and why in r.stderr and "Traceback" not in r.stderr and program.read_bytes() == wrong, r.stderr


def commands(program):
    """Where each kind of load command of a macOS program begins."""
    at, where = 32, {}
    for _ in range(struct.unpack_from("<I", program, 16)[0]):
        kind, size = struct.unpack_from("<2I", program, at)
        where[kind] = at
        at += size
    return where


def test_a_failed_installation_changes_nothing():
    """catches: a header of the new version beside the library of the old one, after `make install-lib` stopped half-way"""
    with tempfile.TemporaryDirectory() as tmp:
        build, prefix = pathlib.Path(tmp) / "build", pathlib.Path(tmp) / "prefix"
        for d in (build / "lib", build / "gen", prefix / "include", prefix / "lib" / "pkgconfig"):
            d.mkdir(parents=True)
        (build / "gen" / "version.h").write_text('#define GPSTILES_VERSION "v9.9.9"\n')
        (build / "lib" / "libgpstiles.a").write_text("new")  # and no shared library
        for f in ("include/gpstiles.h", "lib/libgpstiles.a", "lib/pkgconfig/gpstiles.pc"):
            (prefix / f).write_text("old")
        r = subprocess.run(["bash", ROOT / "tools" / "install-lib.sh", build, prefix], capture_output=True, text=True, timeout=60)
        there = {str(f.relative_to(prefix)): f.read_text() for f in prefix.rglob("*") if f.is_file()}
        assert r.returncode != 0 and there == {f: "old" for f in ("include/gpstiles.h", "lib/libgpstiles.a", "lib/pkgconfig/gpstiles.pc")}, (r.stderr, there)
