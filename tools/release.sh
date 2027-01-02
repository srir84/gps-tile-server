#!/bin/bash
# release.sh: multi-arch reproducible release packager (TESTING.md §12.7, DESIGN §12.9 step 30).
# Usage:
#   tools/release.sh test                      package + smoke test in build/release-test/, no tag
#   tools/release.sh --package-only VER [DIR]  build + verify + pack + smoke test for VER into DIR, no tag/dist write
#   tools/release.sh VERSION                   dist/gpstiles-VERSION-<os>-<arch>.tar.gz + .sha256 + local tag vVERSION
# Each time also libgpstiles-VERSION-<os>-<arch>.tar.gz + .sha256: the C library and the DuckDB extension (tools/release-lib.sh).
# Supports macOS (arm64) and Linux (x86_64, arm64). Enforces stripped binary <= 512 KiB, exact zlib-only
# runtime dependencies, zero sanitizer/fault/fuzz symbols, deterministic USTAR tar.gz archives, and a
# full unpacked smoke test (v1 + timed v2 .gpt2, verify, /histogram, ?v= immutable + 304, /metrics, export).
set -u
umask 022 # the packages' bytes don't depend on the builder's
ORIG_PWD=$(pwd -P)
cd "$(dirname "$0")/.." || exit 1
ROOT=$(pwd -P)
MIN_MACOS=13.0
MAX_STRIPPED_BYTES=524288

die() {
    echo "release: $*" >&2
    exit 1
}

package_only=0
if [ "${1:-}" = "--package-only" ]; then
    package_only=1
    shift
fi

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
    die "usage: tools/release.sh [--package-only] test | x.y.z [out_dir]"
fi

version=$1
has_out_dir=0
out_dir=""
if [ "$#" -eq 2 ]; then
    has_out_dir=1
    out_dir=$2
    [ -n "$out_dir" ] || die "out_dir cannot be empty"
fi
# Checked before anything else, and exactly: the version becomes part of paths that are removed below.
# Accepts PEP 440 prereleases (x.y.zrcN, N >= 1) while rejecting hyphenated strings like 1.2.3-rc1.
[ "$version" = test ] || [[ $version =~ ^[0-9]+\.[0-9]+\.[0-9]+(rc[1-9][0-9]*)?$ ]] ||
    die "usage: tools/release.sh [--package-only] test | x.y.z[rcN] [out_dir]"

if [ "$package_only" = 0 ] && [ "$has_out_dir" = 1 ]; then
    die "unexpected extra argument: $out_dir"
fi
if [ "$has_out_dir" = 1 ]; then
    case "$out_dir" in
        /*) ;;
        *)  out_dir="$ORIG_PWD/$out_dir" ;;
    esac
fi

os_raw=$(uname -s)
arch_raw=$(uname -m)
case "$os_raw" in
    Darwin) os_tag=macos ;;
    Linux)  os_tag=linux ;;
    *)      die "unsupported OS: $os_raw" ;;
esac
case "$arch_raw" in
    arm64|aarch64) arch_tag=arm64 ;;
    x86_64|amd64)  arch_tag=x86_64 ;;
    *)             die "unsupported architecture: $arch_raw" ;;
esac

# Yes or no. When git can't say, that is not a no.
tag_exists() {
    git rev-parse -q --verify "refs/tags/v$version" > /dev/null
    local rc=$?
    [ "$rc" -le 1 ] || die "git can't say whether there is a tag v$version"
    return "$rc"
}

commit=""
source_epoch="${SOURCE_DATE_EPOCH:-}"
if [ "$version" != test ]; then
    # git must answer: a git that fails must not look like a clean tree or an unused tag.
    git rev-parse --is-inside-work-tree > /dev/null 2>&1 || die "not in a git work tree"
    [ "$(cd "$(git rev-parse --show-toplevel)" && pwd -P)" = "$ROOT" ] || die "$ROOT is not the top of its own git repo"
    changes=$(git status --porcelain --untracked-files=normal) || die "git status failed"
    [ -z "$changes" ] || die "the tree has changes: release only an approved, committed step"
    commit=$(git rev-parse --verify HEAD) || die "no commit to release"
    if [ "$package_only" = 0 ]; then
        git check-ref-format "refs/tags/v$version" || die "v$version can't be a tag name"
        ! tag_exists || die "tag v$version already exists"
    elif tag_exists; then
        tag_commit=$(git rev-parse --verify "refs/tags/v$version^{commit}") || die "can't resolve tag v$version"
        [ "$tag_commit" = "$commit" ] || die "HEAD ($commit) does not match existing tag v$version ($tag_commit)"
    fi
    if [ -z "$source_epoch" ]; then
        source_epoch=$(git show -s --format=%ct "$commit") || die "can't read the date of $commit"
    fi
else
    if [ -z "$source_epoch" ]; then
        source_epoch=$(git show -s --format=%ct HEAD 2> /dev/null || echo 1700000000)
    fi
fi
[[ $source_epoch =~ ^[0-9]+$ ]] || die "SOURCE_DATE_EPOCH is '$source_epoch', not a number of seconds"

# An optimized build of its own: compiler, flags and libraries are set here, not taken from the
# environment or from the make command that ran this (MAKEFLAGS), so the package never holds a sanitizer
# or debug build. A versioned release builds the commit's own files via git archive.
mkdir -p "$ROOT/build" || exit 1
if [ "$package_only" = 1 ]; then
    lockdir="$ROOT/build/.release-$version-$os_tag-$arch_tag.lock"
    work="$ROOT/build/release-$version-$os_tag-$arch_tag"
else
    lockdir="$ROOT/build/.release-$version.lock"
    work="$ROOT/build/release-$version"
fi
lock_owned=0
smoke=
server=
cleanup() {
    if [ -n "$server" ]; then
        kill "$server" 2> /dev/null
        wait "$server" 2> /dev/null
    fi
    if [ -n "$smoke" ]; then
        rm -rf "$smoke"
    fi
    if [ "${lock_owned:-0}" = 1 ]; then
        rm -f "$lockdir/pid" 2> /dev/null
        rmdir "$lockdir" 2> /dev/null
    fi
}
trap cleanup EXIT
my_host=$(hostname 2> /dev/null || echo unknown)
if ! mkdir "$lockdir" 2> /dev/null; then
    [ -f "$lockdir/pid" ] || sleep 0.5
    lock_info=$(cat "$lockdir/pid" 2> /dev/null || true)
    old_host=${lock_info%%:*}
    old_pid=${lock_info##*:}
    if [ "$old_host" = "$my_host" ] && [[ $old_pid =~ ^[0-9]+$ ]] && ! kill -0 "$old_pid" 2> /dev/null; then
        rm -f "$lockdir/pid" 2> /dev/null
        rmdir "$lockdir" 2> /dev/null || true
    fi
    if ! mkdir "$lockdir" 2> /dev/null; then
        die "another release for '$version' ($os_tag-$arch_tag) is already running ($lockdir)"
    fi
fi
lock_owned=1
printf '%s:%s\n' "$my_host" "$$" > "$lockdir/pid" 2> /dev/null || true

rm -rf "$work" && mkdir -p "$work/obj" || exit 1
src=$ROOT
if [ "$version" != test ]; then
    src=$work/src
    mkdir -p "$src" && git archive -o "$work/src.tar" "$commit" && tar -xf "$work/src.tar" -C "$src" ||
        die "can't export $commit"
fi

# A stripped C11 program has no use for the tables that C++ unwinds its stack with, nor for the one that tells debuggers where functions begin.
no_tables="-fno-asynchronous-unwind-tables -fno-unwind-tables"
printf 'int main(void) { return 0; }\n' > "$work/probe.c"
if [ "$os_tag" = macos ]; then
    mode_flags="-O2 -mmacosx-version-min=$MIN_MACOS $no_tables"
    gc_ldflags="-Wl,-dead_strip -Wl,-no_function_starts"
    build_cc=cc
    # When clang goes over the whole program once more, it has forgotten which loops aren't to be vectorized (Makefile, TIGHT), and it copies functions into
    # others a second time. GitHub's version of it (17) makes the program 7 KB larger and 6% slower by that, this Mac's (21) 6 KB larger and no faster.
    for option in -inline-threshold=0 -vectorize-loops=false -vectorize-slp=false; do
        if "$build_cc" $mode_flags -flto "-Wl,-mllvm,$option" -o "$work/probe" "$work/probe.c" 2> /dev/null; then
            gc_ldflags="$gc_ldflags -Wl,-mllvm,$option"
        fi
    done
else
    # Hardened Linux release flags: PIE + full RELRO.
    mode_flags="-O2 -fPIE $no_tables"
    gc_ldflags="-Wl,--gc-sections -pie -Wl,-z,relro,-z,now"
    build_cc="${RELEASE_CC:-cc}"
    case "$build_cc" in
        cc|gcc|clang) ;;
        *) die "RELEASE_CC must be cc, gcc, or clang (got '$build_cc')" ;;
    esac
    # The addresses of libc's functions are all looked up at the start (-z now). So on x86-64, GCC's code can call them without the detour over a table of
    # jumps: 2.6 KB less. Clang's gets larger by that, and so does any for arm64.
    if [ "$arch_tag" = x86_64 ] && ! "$build_cc" --version | grep -q clang; then
        mode_flags="$mode_flags -fno-plt"
    fi
    # Code, constants and the data made read-only at start (RELRO) each need pages of their own. GNU ld gets there by padding
    # the FILE, up to 4 KiB of nothing each time on x86-64 and 64 KiB on arm64. Its own link script with a few edits moves
    # them apart in memory only (what LLVM's lld does): same protection on every page size, no wasted bytes.
    # ld lays the file out twice, so every edit must give the same address the second time. And where alignment leaves a gap
    # between the sections of RELRO, ld would take its beginning for later than it is and leave the protection out: the first
    # of these sections (.init_array) is aligned to 128, more than all the gaps behind it together.
    "$build_cc" $mode_flags $gc_ldflags -Wl,-z,separate-code -Wl,--verbose -o "$work/probe" "$work/probe.c" 2> /dev/null |
        awk '/^=====/ { n++; next } n == 1' > "$work/default.ld"
    page='CONSTANT (MAXPAGESIZE)'
    sed -e "s/^  \\. = ALIGN($page);\$/  . = . + $page;/" -e '/^  \. = SEGMENT_START("rodata-segment", /d' \
        -e "s/^  \\. = DATA_SEGMENT_ALIGN ($page, CONSTANT (COMMONPAGESIZE));\$/  . = ALIGN (128);\\
  __code_end = .;\\
&\\
  . = ALIGN (__code_end, $page) + (__code_end \\& ($page - 1));/" \
        -e 's/^  \.init_array  *:$/& ALIGN (128)/' \
        -e "s/^  \\. = DATA_SEGMENT_RELRO_END (.*, \\.);\$/  __relro_end = .;\\
  .relro_padding (NOLOAD) : { . = ALIGN ($page); }\\
  . = DATA_SEGMENT_RELRO_END (0, .);\\
  . = . + (__relro_end \\& ($page - 1));/" "$work/default.ld" > "$work/packed.ld"
    if [ "$(grep -c '^  \. = \. + CONSTANT (MAXPAGESIZE);$\|__code_end = \.;\|: ALIGN (128)$\|__relro_end = \.;' "$work/packed.ld")" = 5 ]; then
        gc_ldflags="$gc_ldflags -Wl,-z,separate-code -Wl,-T,$work/packed.ld"
    else # a linker with another script keeps its own layout
        rm "$work/packed.ld"
        [ "$arch_tag" = x86_64 ] || gc_ldflags="$gc_ldflags -Wl,-z,noseparate-code"
    fi
    # Early Cortex-A53 processors (the Raspberry Pi 3 has them) can work out a wrong address after one sequence of instructions. GNU ld can change such
    # a place in two ways. The usual one adds a jump, and these come in blocks of 4 KB. The other one adds nothing, but reaches no further than 1 MB: if
    # that is too little for a place, ld stops with an error.
    a53=-Wl,--fix-cortex-a53-843419=adr
    if [ "$arch_tag" = arm64 ] && "$build_cc" $mode_flags $gc_ldflags $a53 -o "$work/probe" "$work/probe.c" 2> /dev/null; then
        gc_ldflags="$gc_ldflags $a53"
    fi
fi

env -u MAKEFLAGS -u MFLAGS -u GNUMAKEFLAGS -u MAKEFILES -u CFLAGS -u CPPFLAGS -u LDFLAGS -u LDLIBS \
    -u CC -u ALL_CFLAGS -u PYTHON -u CPATH -u C_INCLUDE_PATH -u LIBRARY_PATH -u LD_LIBRARY_PATH -u LD_RUN_PATH -u LD_PRELOAD \
    make -C "$src" --no-print-directory -s B="$work/obj" CC="$build_cc" LDLIBS="-lm -lz" \
    GPSTILES_VERSION="$version" MODE_FLAGS="$mode_flags" GC_LDFLAGS="$gc_ldflags" RELEASE=1 all lib duckdb \
    > "$work/make.log" 2>&1 || die "build failed: $work/make.log"

# Check unstripped binary FIRST (before stripping staged copy) so static/local symbols cannot hide!
# Also leaves $work/obj/gpstiles unstripped for step-9.sh's hidden-edit nm check.
unstripped="$work/obj/gpstiles"
command -v nm > /dev/null 2>&1 || die "nm is required to verify symbols"
nm_syms=$(nm "$unstripped") || die "nm failed on $unstripped"
[ -n "$nm_syms" ] || die "nm returned empty symbol table on $unstripped"
if printf '%s\n' "$nm_syms" | grep -Eq '__asan|__ubsan|__tsan|__lsan'; then
    die "the program holds sanitizer code"
fi
if printf '%s\n' "$nm_syms" | grep -Eq '(^|[^[:alnum:]_])_?(fi_arm|fi_step|fi_init_from_env|LLVMFuzzerTestOneInput|LLVMFuzzerCustomMutator)([^[:alnum:]_]|$)'; then
    die "the program holds fault-injection or fuzzer symbols"
fi

if [ "$os_tag" = macos ]; then
    libraries=$(otool -L "$unstripped") || die "otool -L failed on $unstripped"
    libraries=$(printf '%s\n' "$libraries" | awk 'NR > 1 { print $1 }' | LC_ALL=C sort | tr '\n' ' ')
    [ "$libraries" = "/usr/lib/libSystem.B.dylib /usr/lib/libz.1.dylib " ] || die "the program links $libraries"
    commands=$(otool -l "$unstripped") || die "otool -l failed on $unstripped"
    grep -Eq "minos ${MIN_MACOS}(\$|[[:space:]])" <<< "$commands" || die "the program isn't built for macOS $MIN_MACOS"
    file_desc=$(file "$unstripped") || die "file failed on $unstripped"
    if [ "$arch_tag" = arm64 ]; then
        echo "$file_desc" | grep -q "arm64" || die "expected arm64 Mach-O binary, got: $file_desc"
    elif [ "$arch_tag" = x86_64 ]; then
        echo "$file_desc" | grep -q "x86_64" || die "expected x86_64 Mach-O binary, got: $file_desc"
    fi
else
    command -v readelf > /dev/null 2>&1 || die "readelf is required on Linux"
    command -v objdump > /dev/null 2>&1 || die "objdump is required on Linux"
    dynamic=$(LC_ALL=C readelf -d "$unstripped") || die "readelf -d failed"
    segments=$(LC_ALL=C readelf -lW "$unstripped") || die "readelf -l failed"
    needed=$(printf '%s\n' "$dynamic" | awk '/\(NEEDED\)/ { gsub(/^.*\[|\].*$/, "", $0); print }' | LC_ALL=C sort)
    saw_z=0
    while IFS= read -r lib; do
        [ -z "$lib" ] && continue
        case "$lib" in
            libz.so.1) saw_z=1 ;;
            libc.so.6|libm.so.6|libpthread.so.0|ld-linux-*.so.*) ;;
            *) die "unexpected Linux DT_NEEDED dependency: $lib" ;;
        esac
    done <<< "$needed"
    [ "$saw_z" = 1 ] || die "missing libz.so.1 in DT_NEEDED"
    elf_hdr=$(readelf -h "$unstripped") || die "readelf -h failed"
    if [ "$arch_tag" = x86_64 ]; then
        echo "$elf_hdr" | grep -q "X86-64" || die "expected x86-64 ELF binary"
        # Strict x86-64 popcnt dispatch verification matching step-24.sh (hot functions + call + 0 __popcountdi2), in the program
        # itself: the objects of a program that is optimized as a whole hold no machine code.
        dis="$work/program.dis"
        objdump -d "$unstripped" > "$dis" || die "objdump -d failed on $unstripped"
        nr=$(awk '/<rank1_in_line_hw(\.[^>]*)?>:/{f=1} f&&/^$/{f=0} f&&/(^|[^[:alnum:]_])popcntq?([^[:alnum:]_]|$)/{c++} END{print c+0}' "$dis")
        nl=$(awk '/<line_popcount7_hw(\.[^>]*)?>:/{f=1} f&&/^$/{f=0} f&&/(^|[^[:alnum:]_])popcntq?([^[:alnum:]_]|$)/{c++} END{print c+0}' "$dis")
        nc=$(awk '/(call|jmp)q?[[:space:]].*<rank1_in_line_hw(\.[^>]*)?>/{c++} END{print c+0}' "$dis")
        [ "$nr" -gt 0 ] || die "x86-64 release: missing popcnt in rank1_in_line_hw"
        [ "$nl" -gt 0 ] || die "x86-64 release: missing popcnt in line_popcount7_hw"
        [ "$nc" -gt 0 ] || die "x86-64 release: missing call/jmp to rank1_in_line_hw"
        if grep -q "__popcountdi2" <<< "$nm_syms"; then
            die "x86-64 release holds software __popcountdi2"
        fi
    elif [ "$arch_tag" = arm64 ]; then
        echo "$elf_hdr" | grep -q "AArch64" || die "expected AArch64 ELF binary"
        # Verify 64 KiB LOAD segment alignment (never -z max-page-size=4096, which breaks 64 KiB-page ARM64 kernels).
        if ! printf '%s\n' "$segments" | python3 -I -B -c '
import sys
aligns = [int(ln.split()[-1], 16) for ln in sys.stdin if ln.lstrip().startswith("LOAD ")]
sys.exit(0 if aligns and all(a >= 65536 for a in aligns) else 1)
'; then
            die "linux-arm64 ELF LOAD alignment < 0x10000"
        fi
    fi
    # Verify PIE (ET_DYN) and full RELRO (GNU_RELRO + BIND_NOW) hardening on Linux release binaries.
    echo "$elf_hdr" | grep -q "DYN" || die "Linux release binary is not PIE (ET_DYN)"
    grep -q "GNU_RELRO" <<< "$segments" || die "Linux release binary missing GNU_RELRO"
    grep -Eq "BIND_NOW|FLAGS_1.*NOW" <<< "$dynamic" || die "Linux release binary missing full RELRO (BIND_NOW)"
    # Fail-closed check of max required GLIBC version & ABI needs: versioned releases strictly enforce
    # <= 2.28 (manylinux_2_28 compatibility for Debian 10+, Ubuntu 20.04+, RHEL 8+, Google Colab);
    # `test` builds default to <= 2.39 on modern CI hosts unless RELEASE_MAX_GLIBC=2.28 is specified.
    if [ "$version" != test ]; then
        max_glibc="${RELEASE_MAX_GLIBC:-2.28}"
    else
        max_glibc="${RELEASE_MAX_GLIBC:-2.39}"
    fi
    [[ $max_glibc =~ ^[0-9]+\.[0-9]+$ ]] || die "bad RELEASE_MAX_GLIBC '$max_glibc' (want X.Y)"
    glibc_max_found=$(python3 -I -B "$ROOT/tools/glibc_floor.py" "$max_glibc" "$version" "$unstripped") ||
        die "GLIBC version floor check failed"
fi

name=gpstiles-$([ "$version" = test ] && echo test || echo "$version")-$os_tag-$arch_tag
stage=$work/$name
mkdir -p "$stage" || exit 1
cp "$unstripped" "$stage/gpstiles" || exit 1
if [ "$os_tag" = macos ]; then
    strip -x "$stage/gpstiles" || die "strip failed"
    if [ "$arch_tag" = arm64 ]; then
        # The signature that the linker gives a program has a checksum for each 4 KiB. These processors load 16 KiB at a time, so one for each of
        # those is enough, as in Apple's own programs. It is 3 KB smaller.
        python3 -I -B "$ROOT/tools/macho_sign.py" "$stage/gpstiles" || die "the program can't be signed"
        codesign --verify --strict "$stage/gpstiles" 2> "$work/codesign.log" || die "codesign: $(cat "$work/codesign.log")"
    fi
else
    strip --strip-all "$stage/gpstiles" || die "strip failed"
fi

stripped_bytes=$(python3 -I -B -c 'import os, sys; print(os.path.getsize(sys.argv[1]))' "$stage/gpstiles") || exit 1
[ "$stripped_bytes" -gt 0 ] && [ "$stripped_bytes" -le "$MAX_STRIPPED_BYTES" ] ||
    die "stripped binary size ${stripped_bytes} B exceeds ${MAX_STRIPPED_BYTES} B limit"
GITHUB_STEP_SUMMARY='' bash "$ROOT/tools/size-gate.sh" --candidate "$stage/gpstiles" --max-bytes "$MAX_STRIPPED_BYTES" \
    > "$work/gate.log" 2>&1 || die "$(grep 'ERROR' "$work/gate.log" || tail -3 "$work/gate.log")"
LC_ALL=C grep -q 'src="/app.js"' "$stage/gpstiles" ||
    die "stripped release binary lost src=\"/app.js\" marker required by tools/deploy.sh has_page()"

cp "$src/tools/README-release.md" "$stage/README.md" || exit 1
cp "$src/www/leaflet/LICENSE" "$stage/LEAFLET-LICENSE" || exit 1
if [ -f "$src/LICENSE" ]; then
    cp "$src/LICENSE" "$stage/" || exit 1
fi

# Deterministic, portable USTAR tar.gz archive (identical on macOS BSD & Linux GNU, no ._ files,
# no pax headers, root:root, fixed gzip mtime=0, exact sorted allowlist).
python3 -I -B - "$stage" "$name" "$work/$name.tar.gz" "$source_epoch" <<'PY' || die "can't pack $name.tar.gz"
import gzip, os, pathlib, sys, tarfile

stage = pathlib.Path(sys.argv[1])
top = sys.argv[2]
out_gz = sys.argv[3]
mtime = int(sys.argv[4])

allow = ["LEAFLET-LICENSE", "README.md", "gpstiles"]
if (stage / "LICENSE").is_file():
    allow.append("LICENSE")
allow.sort()

with open(out_gz, "wb") as raw_f:
    with gzip.GzipFile(filename="", mode="wb", fileobj=raw_f, compresslevel=9, mtime=0) as gz:
        with tarfile.open(fileobj=gz, mode="w", format=tarfile.USTAR_FORMAT) as tf:
            dinfo = tarfile.TarInfo(name=top)
            dinfo.type = tarfile.DIRTYPE
            dinfo.mode = 0o755
            dinfo.uid = 0
            dinfo.gid = 0
            dinfo.uname = "root"
            dinfo.gname = "root"
            dinfo.mtime = mtime
            tf.addfile(dinfo)
            for fn in allow:
                p = stage / fn
                data = p.read_bytes()
                ti = tarfile.TarInfo(name=f"{top}/{fn}")
                ti.size = len(data)
                ti.mode = 0o755 if fn == "gpstiles" else 0o644
                ti.uid = 0
                ti.gid = 0
                ti.uname = "root"
                ti.gname = "root"
                ti.mtime = mtime
                tf.addfile(ti, fileobj=__import__("io").BytesIO(data))
PY

# Smoke test the unpacked package completely standalone (via system tar -xzf, inside a path with a space, under env -i).
smoke=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-release.XXXXXX") || exit 1
unpack_dir="$smoke/smoke dir"
mkdir -p "$unpack_dir" || exit 1
python3 -I -B - "$work/$name.tar.gz" "$name" "$MAX_STRIPPED_BYTES" "$source_epoch" "$([ -f "$stage/LICENSE" ] && echo 1 || echo 0)" <<'PY' || die "archive hygiene check failed"
import gzip, sys, tarfile
gz_path, top, max_b, exp_mtime, has_lic = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5] == "1"
with gzip.open(gz_path, "rb") as raw_tar:
    hdr0 = raw_tar.read(512)
    assert len(hdr0) == 512 and hdr0[257:265] == b"ustar\x0000", f"not POSIX USTAR: {hdr0[257:265]!r}"
want_files = {f"{top}/LEAFLET-LICENSE", f"{top}/README.md", f"{top}/gpstiles"}
if has_lic:
    want_files.add(f"{top}/LICENSE")
want_all = {top} | want_files
with tarfile.open(gz_path, "r:gz") as tf:
    members = tf.getmembers()
    names = [m.name for m in members]
    assert len(names) == len(set(names)), f"duplicate archive members: {names}"
    assert set(names) == want_all, (set(names), want_all)
    bin_size = None
    for m in members:
        assert ".." not in m.name.split("/"), m.name
        assert not m.pax_headers and m.uid == 0 and m.gid == 0, (m.name, m.pax_headers, m.uid, m.gid)
        assert m.uname in ("root", "") and m.gname in ("root", ""), (m.name, m.uname, m.gname)
        assert m.mtime == exp_mtime, (m.name, m.mtime, exp_mtime)
        assert "/._" not in "/" + m.name, m.name
        if m.name == top:
            assert m.isdir() and m.mode == 0o755, (m.name, m.type, oct(m.mode))
        else:
            assert m.isfile(), (m.name, m.type)
            exp_mode = 0o755 if m.name == f"{top}/gpstiles" else 0o644
            assert m.mode == exp_mode, (m.name, oct(m.mode), oct(exp_mode))
            if m.name == f"{top}/gpstiles":
                bin_size = m.size
    assert bin_size is not None and 0 < bin_size <= max_b, (bin_size, max_b)
PY
tar -C "$unpack_dir" -xzf "$work/$name.tar.gz" || die "system tar -xzf failed to unpack $name.tar.gz"

bin="$unpack_dir/$name/gpstiles"
run_clean() { env -i PATH=/usr/bin:/bin "$bin" "$@"; }

ver_out=$(run_clean --version) || die "the packaged gpstiles --version failed"
[ "$ver_out" = "gpstiles $version" ] || die "smoke: --version printed '$ver_out', expected 'gpstiles $version'"

printf 'lon,lat\n116.39,39.90\n116.40,39.91\n116.41,39.92\n116.42,39.93\n116.43,39.94\n116.44,39.95\n116.45,39.96\n116.46,39.97\n116.47,39.98\n116.48,39.99\n' > "$smoke/ten.csv"
run_clean import --lon-col 1 --lat-col 2 --skip 1 -o "$smoke/ten.pts" "$smoke/ten.csv" > "$smoke/import.out" ||
    die "the packaged gpstiles can't import"
grep -q "imported=10 " "$smoke/import.out" || die "import said: $(cat "$smoke/import.out")"
run_clean build -o "$smoke/ten.gpt" "$smoke/ten.pts" > /dev/null || die "the packaged gpstiles can't build"

printf 'place,lon,lat,ts\n"Pier, West",116.39,39.90,2023-11-14T22:13:20Z\n"Dock ""A, 2""",116.40,39.91,2023-11-15T00:15:00+02:00\nplain,116.41,39.92,1700000200\nplain,116.42,39.93,1700000300\nplain,116.43,39.94,1700000400\nplain,116.44,39.95,1700000500\nplain,116.45,39.96,1700000600\nplain,116.46,39.97,1700000700\nplain,116.47,39.98,1700000800\nplain,116.48,39.99,1700000900\n' > "$smoke/ten_timed.csv"
run_clean import --lon-col lon --lat-col lat --time-col ts --strict -o "$smoke/ten_timed.pts" "$smoke/ten_timed.csv" > "$smoke/import_t.out" ||
    die "the packaged gpstiles can't import timed quoted CSV by header name"
grep -q "imported=10 " "$smoke/import_t.out" || die "timed import said: $(cat "$smoke/import_t.out")"
run_clean build --time-step 100 -o "$smoke/ten_timed.gpt2" "$smoke/ten_timed.pts" > /dev/null ||
    die "the packaged gpstiles can't build timed .gpt2"
run_clean demo --count 1000 --no-serve -o "$smoke/demo_smoke.gpt2" > "$smoke/demo.out" ||
    die "the packaged gpstiles demo --no-serve failed"
grep -q "points=1000 " "$smoke/demo.out" || die "demo said: $(cat "$smoke/demo.out")"
run_clean verify "$smoke/demo_smoke.gpt2" > /dev/null || die "packaged demo .gpt2 failed verify"

# Ships with a speed: values, names and tracks.
printf 'ship,lon,lat,time,speed\nEver Given,1.5,2,1700000060,12.5\n"Anna, II",3,4,1700000000,7\nEver Given,1,2,1700000003,\nAnna II,3,4,1700000001,9\n' > "$smoke/ships.csv"
run_clean import --lon-col lon --lat-col lat --time-col time --value speed=speed:1 --category ship=ship -o "$smoke/ships.pts" "$smoke/ships.csv" > /dev/null &&
    run_clean build --tracks ship -o "$smoke/ships.gpt2" "$smoke/ships.pts" > /dev/null || die "the packaged gpstiles can't build ships with values"
run_clean verify "$smoke/ships.gpt2" | grep -q " values=2 tracks=yes " || die "smoke: unexpected verify of ships"
ships=$(run_clean export --by-track "$smoke/ships.gpt2" | cut -d, -f3-)
[ "$ships" = 'time_utc,speed,ship
2023-11-14T22:13:21Z,9.0,Anna II
2023-11-14T22:13:20Z,7.0,"Anna, II"
2023-11-14T22:13:23Z,,Ever Given
2023-11-14T22:14:20Z,12.5,Ever Given' ] || die "smoke: the tracks are $ships"
ships=$(run_clean count --of speed --by ship --where 'speed:8..' "$smoke/ships.gpt2")
[ "$ships" = '{"id":"ships","of":"speed","by":"ship","groups":[{"name":"Anna II","points":1,"with_value":1,"sum":9.0,"avg":9.0000000,"least":9.0,"most":9.0},{"name":"Ever Given","points":1,"with_value":1,"sum":12.5,"avg":12.5000000,"least":12.5,"most":12.5}]}' ] ||
    die "smoke: the values are $ships"

v1_ver=$(run_clean verify "$smoke/ten.gpt") || die "smoke: gpstiles verify failed on v1 .gpt"
echo "$v1_ver" | grep -q "ok format=1 points=10 .*checksums=none" || die "smoke: unexpected v1 verify: $v1_ver"
v2_ver=$(run_clean verify "$smoke/ten_timed.gpt2") || die "smoke: gpstiles verify failed on v2 .gpt2"
echo "$v2_ver" | grep -Eq "ok format=2 points=10 .*time=yes .*fp=[0-9a-f]{32} checksums=verified" ||
    die "smoke: unexpected v2 verify: $v2_ver"

# Negative verify control: 1-bit flip in the last byte of ten_timed.gpt2 MUST fail verify non-zero!
python3 -I -B - "$smoke/ten_timed.gpt2" "$smoke/ten_bad.gpt2" <<'PY' || exit 1
import pathlib, sys
b = bytearray(pathlib.Path(sys.argv[1]).read_bytes())
b[-1] ^= 0x01
pathlib.Path(sys.argv[2]).write_bytes(b)
PY
if run_clean verify "$smoke/ten_bad.gpt2" > /dev/null 2>&1; then
    die "smoke: gpstiles verify accepted a 1-bit corrupted .gpt2"
fi

env -i PATH=/usr/bin:/bin "$bin" serve --port 0 "$smoke/ten.gpt" "$smoke/ten_timed.gpt2" > "$smoke/serve.log" 2>&1 &
server=$!
port=
for _ in $(seq 50); do
    if [ -f "$smoke/serve.log" ]; then
        port=$(sed -n 's|^gpstiles serve: http://127.0.0.1:\([0-9]*\)/$|\1|p' "$smoke/serve.log")
        [ -n "$port" ] && break
    fi
    sleep 0.1
done
[ -n "$port" ] || die "the packaged server didn't start: $(cat "$smoke/serve.log")"
url=http://127.0.0.1:$port

# Self-contained stdlib Python HTTP smoke test (zero curl/awk platform quirks).
python3 -I -B - "$url" "$ROOT/tools/png_check.py" "$smoke" <<'PY' || die "HTTP smoke test failed"
import http.client, json, pathlib, re, subprocess, sys

url, png_check, smoke = sys.argv[1], sys.argv[2], pathlib.Path(sys.argv[3])
host_port = url.split("://", 1)[1].rstrip("/")
host, port_s = host_port.split(":")
port = int(port_s)

def req(path, headers=None):
    c = http.client.HTTPConnection(host, port, timeout=10)
    try:
        h = {"Host": f"{host}:{port}"}
        if headers:
            h.update(headers)
        c.request("GET", path, headers=h)
        r = c.getresponse()
        body = r.read()
        hdrs = {k.lower(): v for k, v in r.getheaders()}
        return r.status, hdrs, body
    finally:
        c.close()

# 1. /api/datasets (format 1 vs format 2 + v tag)
st, _, b = req("/api/datasets")
assert st == 200, st
ds_map = {d["id"]: d for d in json.loads(b)["datasets"]}
assert ds_map["ten"]["points"] == 10 and ds_map["ten"]["format"] == 1 and "v" not in ds_map["ten"], ds_map["ten"]
assert ds_map["ten_timed"]["points"] == 10 and ds_map["ten_timed"]["format"] == 2, ds_map["ten_timed"]
vtag = ds_map["ten_timed"].get("v", "")
assert re.fullmatch(r"[0-9a-f]{32}", vtag), vtag

# 2. v1 tile + PNG check + 304
st, h1, p1 = req("/tiles/ten/0/0/0.png")
assert st == 200 and h1.get("etag"), (st, h1)
(smoke / "tile.png").write_bytes(p1)
subprocess.run([sys.executable, "-I", "-B", png_check, str(smoke / "tile.png")], check=True)
st304, _, b304 = req("/tiles/ten/0/0/0.png", {"If-None-Match": h1["etag"]})
assert st304 == 304 and b304 == b"", (st304, len(b304))

# 3. v2 timed tile + PNG check + ?v=<vtag> immutable 200 & inline 304 + ?t0=&t1= + ?max= + mismatch downgrade
st, h2, p2 = req(f"/tiles/ten_timed/0/0/0.png?v={vtag}")
assert st == 200 and h2.get("etag") and int(h2.get("x-points", "0")) == 10, (st, h2)
assert h2.get("cache-control") == "private, max-age=31536000, immutable", h2.get("cache-control")
(smoke / "tile_v2.png").write_bytes(p2)
subprocess.run([sys.executable, "-I", "-B", png_check, str(smoke / "tile_v2.png")], check=True)
st304, h304, b304 = req(f"/tiles/ten_timed/0/0/0.png?v={vtag}", {"If-None-Match": h2["etag"]})
assert st304 == 304 and b304 == b"", (st304, len(b304))
assert h304.get("cache-control") == "private, max-age=31536000, immutable", h304.get("cache-control")
st_tf, h_tf, p_tf = req(f"/tiles/ten_timed/0/0/0.png?t0=1700000000&t1=1700000499&max=5&v={vtag}")
assert st_tf == 200 and int(h_tf.get("x-points", "0")) == 5 and len(p_tf) > 0, (st_tf, h_tf)
(smoke / "tile_v2_tf.png").write_bytes(p_tf)
subprocess.run([sys.executable, "-I", "-B", png_check, str(smoke / "tile_v2_tf.png")], check=True)
st_badv, h_badv, _ = req("/tiles/ten_timed/0/0/0.png?v=00000000000000000000000000000000")
assert st_badv == 200 and h_badv.get("cache-control") == "private, no-cache", (st_badv, h_badv)

# 4. 404, map page, untimed & timed /count, /histogram (exact per-bin check), untimed & timed /export.csv, /metrics
assert req("/no-such-page")[0] == 404
st_root, _, b_root = req("/")
assert st_root == 200 and b'src="/app.js"' in b_root
assert json.loads(req("/api/datasets/ten/count?bbox=116,39,117,40")[2])["count"] == 10
assert json.loads(req("/api/datasets/ten_timed/count?bbox=116,39,117,40&t0=1700000000&t1=1700000499")[2])["count"] == 5

st_h, _, b_h = req("/api/datasets/ten_timed/histogram?bbox=116,39,117,40&bins=64")
assert st_h == 200, (st_h, b_h)
hd = json.loads(b_h)
assert hd["bins"] == 64 and hd["total"] == 10 and hd["counts"] == ([1] * 10 + [0] * 54), hd

st_e, _, b_e = req("/api/datasets/ten/export.csv?bbox=116,39,117,40")
assert st_e == 200 and len(b_e.splitlines()) == 11, (st_e, len(b_e.splitlines()))
st_et, het, b_et = req("/api/datasets/ten_timed/export.csv?bbox=116,39,117,40&t0=1700000000&t1=1700000499")
assert st_et == 200 and int(het.get("x-rows", "0")) == 5 and len(b_et.splitlines()) == 6, (st_et, het)
st_e2, _, b_e2 = req("/api/datasets/ten/export.csv?bbox=116,39,117,40&limit=2")
assert st_e2 == 200 and len(b_e2.splitlines()) == 3, (st_e2, len(b_e2.splitlines()))
assert req("/api/datasets/ten/count?bbox=117,39,116,40")[0] == 400

st_m, hm, bm = req("/metrics")
assert st_m == 200 and "text/plain" in hm.get("content-type", "") and hm.get("cache-control") == "no-store", (st_m, hm)
assert b"gpstiles_http_requests_total" in bm, bm[:200]
st_hz, _, b_hz = req("/healthz")
assert st_hz == 200 and json.loads(b_hz) == {"status": "ok", "datasets": 2}, (st_hz, b_hz)
st_eit, _, b_eit = req("/api/datasets/ten_timed/export.csv?bbox=116,39,117,40&t0=1700000000&t1=1700000100&include_time=1")
eit_lines = b_eit.decode("utf-8").splitlines()
assert st_eit == 200 and eit_lines[0] == "lon,lat,time_utc" and len(eit_lines) == 3, (st_eit, eit_lines)
eit_times = sorted(ln.split(",")[2] for ln in eit_lines[1:])
assert eit_times == ["2023-11-14T22:13:20Z", "2023-11-14T22:15:00Z"], eit_lines
PY

if [ "$os_tag" = linux ]; then
    echo "release: smoke test green on the unpacked package ($url, $os_tag-$arch_tag, stripped=${stripped_bytes} B, ${glibc_max_found})"
else
    echo "release: smoke test green on the unpacked package ($url, $os_tag-$arch_tag, stripped=${stripped_bytes} B)"
fi

# The extension is tried in DuckDB with RELEASE_DUCKDB_PYTHON, a Python that has it. A release needs that; `none` does without, and
# the message says so. (Packages from --package-only are tried by whoever asked for them: wheels.yml.)
duckdb_python=${RELEASE_DUCKDB_PYTHON:-}
if [ -z "$duckdb_python" ]; then
    duckdb_python=python3
    [ ! -x "$ROOT/data/tools/venv/bin/python" ] || duckdb_python=$ROOT/data/tools/venv/bin/python
fi
if [ "$duckdb_python" = none ] || ! "$duckdb_python" -I -c 'import duckdb' > /dev/null 2>&1; then
    [ "$version" = test ] || [ "$package_only" = 1 ] || [ "$duckdb_python" = none ] ||
        die "the DuckDB extension can't be tried: set RELEASE_DUCKDB_PYTHON to a Python that has duckdb, or to 'none' to release it untried"
    duckdb_python=
fi
CC=$build_cc bash "$src/tools/release-lib.sh" "$work" "$src" "$version" "$name" "$source_epoch" "${max_glibc:-}" "$smoke/ten_timed.gpt2" "$duckdb_python" || exit 1
packages=("$name.tar.gz" "lib$name.tar.gz")

write_sha256() {
    local dir=$1 file=$2
    if command -v sha256sum > /dev/null 2>&1; then
        (cd "$dir" && sha256sum "$file" > "$file.sha256")
    else
        (cd "$dir" && shasum -a 256 "$file" > "$file.sha256")
    fi
}

for pkg in "${packages[@]}"; do
    write_sha256 "$work" "$pkg" || exit 1
done

# Puts the packages and their checksums into a folder. All of them are written into a folder of our own in it first. Then comes the
# tag, on the commit checked above, if there is to be one. Then they get their names, the checksums last: a package without one
# isn't finished. An error or Ctrl-C undoes what this run has done, and only that, or says what it couldn't undo. The files of a
# version never replace anything; those of a test do. A lock keeps out releases from other checkouts meanwhile.
place=      # the folder
own=        # ours in it
lock_name=  # what our lock says
named=()    # files that may have got their names
tagged=0
stopped=
unlock_place() {
    [ -z "$own" ] || rm -rf "$own"
    [ -z "$lock_name" ] || [ "$(readlink "$place/.release.lock")" != "$lock_name" ] || rm -f "$place/.release.lock"
}
give_up() { # WHY
    local file left=
    for file in ${named[@]+"${named[@]}"}; do
        [ "$place/$file" -ef "$own/$file" ] || continue
        rm -f "$place/$file"
        [ ! "$place/$file" -ef "$own/$file" ] || left="$left '$place/$file'"
    done
    if [ "$tagged" = 1 ]; then
        git tag -d "v$version" > /dev/null 2>&1
        git rev-parse -q --verify "refs/tags/v$version" > /dev/null 2>&1
        [ $? = 1 ] || left="$left the tag v$version"
    fi
    unlock_place
    [ -z "$left" ] || die "$1, and it couldn't all be undone. Remove yourself:$left"
    [ "$version" != test ] || [ ${#named[@]} = 0 ] || die "$1: $place may hold files of this build and of an older one"
    die "$1: nothing released"
}
go_on() { [ -z "$stopped" ] || give_up "interrupted"; }
publish() { # FOLDER TAG
    local pkg file files=()
    place=$1
    for pkg in "${packages[@]}"; do files+=("$pkg"); done
    for pkg in "${packages[@]}"; do files+=("$pkg.sha256"); done
    mkdir -p "$place" || die "can't write $place: nothing released"
    trap 'stopped=1' INT TERM HUP # looked at between two steps, so that each one is either done or not
    lock_name=$my_host:$$:$RANDOM
    ln -sn "$lock_name" "$place/.release.lock" 2> /dev/null
    if [ "$(readlink "$place/.release.lock")" != "$lock_name" ]; then
        file=$(readlink "$place/.release.lock") || die "can't write $place: nothing released"
        die "another release ($file) is writing $place: nothing released. If that one was killed: rm '$place/.release.lock'"
    fi
    go_on
    own=$(mktemp -d "$place/.release.XXXXXX") || give_up "can't write $place"
    for file in "${files[@]}"; do
        [ ! -d "$place/$file" ] || give_up "$place/$file is a folder"
        [ "$version" = test ] || { [ ! -e "$place/$file" ] && [ ! -L "$place/$file" ]; } || give_up "$place/$file already exists"
        cp "$work/$file" "$own/$file" && cmp -s "$work/$file" "$own/$file" || give_up "can't write $place"
        go_on
    done
    if [ -n "$2" ]; then
        git tag -a "$2" -m "gpstiles $version" "$commit" || give_up "can't tag $2"
        tagged=1
        go_on
    fi
    for file in "${files[@]}"; do
        named+=("$file")
        if [ "$version" = test ]; then
            mv -f "$own/$file" "$place/$file" || give_up "can't write $place/$file"
        else # link() never replaces anything, whatever has come there meanwhile
            link "$own/$file" "$place/$file" || give_up "can't write $place/$file"
        fi
        [ "$file" = "${files[${#files[@]} - 1]}" ] || go_on
    done
    unlock_place
    trap - INT TERM HUP
}

if [ "$package_only" = 1 ]; then
    dest="${out_dir:-$work}"
    mkdir -p "$dest" || exit 1
    [ "$dest" -ef "$work" ] || publish "$dest" ""
    echo "release: package-only $dest/$name.tar.gz + lib$name.tar.gz + .sha256 (no tag, dist/ untouched)"
    exit 0
fi

if [ "$version" = test ]; then
    echo "release: test packages $work/{,lib}$name.tar.gz (no tag, nothing in dist/)"
    exit 0
fi

publish dist "v$version"
echo "release: dist/$name.tar.gz · dist/$name.tar.gz.sha256 · the same for lib$name · local tag v$version on $commit (not pushed)"
