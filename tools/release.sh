#!/bin/bash
# release.sh: multi-arch reproducible release packager (TESTING.md §12.7, DESIGN §12.9 step 30).
# Usage:
#   tools/release.sh test                      package + smoke test in build/release-test/, no tag
#   tools/release.sh --package-only VER [DIR]  build + verify + pack + smoke test for VER into DIR, no tag/dist write
#   tools/release.sh VERSION                   dist/gpstiles-VERSION-<os>-<arch>.tar.gz + .sha256 + local tag vVERSION
# Supports macOS (arm64) and Linux (x86_64, arm64). Enforces stripped binary <= 512 KiB, exact zlib-only
# runtime dependencies, zero sanitizer/fault/fuzz symbols, deterministic USTAR tar.gz archives, and a
# full unpacked smoke test (v1 + timed v2 .gpt2, verify, /histogram, ?v= immutable + 304, /metrics, export).
set -u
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
        git rev-parse -q --verify "refs/tags/v$version" > /dev/null && die "tag v$version already exists"
    elif git rev-parse -q --verify "refs/tags/v$version" > /dev/null; then
        tag_commit=$(git rev-parse --verify "refs/tags/v$version^{commit}") || die "can't resolve tag v$version"
        [ "$tag_commit" = "$commit" ] || die "HEAD ($commit) does not match existing tag v$version ($tag_commit)"
    fi
    if [ -z "$source_epoch" ]; then
        source_epoch=$(git show -s --format=%ct "$commit" 2> /dev/null || echo 1700000000)
    fi
else
    if [ -z "$source_epoch" ]; then
        source_epoch=$(git show -s --format=%ct HEAD 2> /dev/null || echo 1700000000)
    fi
fi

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

if [ "$os_tag" = macos ]; then
    mode_flags="-O2 -mmacosx-version-min=$MIN_MACOS"
    gc_ldflags="-Wl,-dead_strip"
    build_cc=cc
else
    # Hardened Linux release flags: PIE + full RELRO, no unused C++ unwind tables in stripped C11
    # binary, and 2-LOAD 64 KiB alignment on arm64 (matching Ubuntu 24.04 arm64's layout so
    # binutils 2.41 separate-code does not add ~110 KiB of zero-page padding).
    mode_flags="-O2 -fPIE -fno-asynchronous-unwind-tables -fno-unwind-tables"
    gc_ldflags="-Wl,--gc-sections -pie -Wl,-z,relro,-z,now"
    build_cc="${RELEASE_CC:-cc}"
    case "$build_cc" in
        cc|gcc|clang) ;;
        *) die "RELEASE_CC must be cc, gcc, or clang (got '$build_cc')" ;;
    esac
    if [ "$arch_tag" = arm64 ]; then
        gc_ldflags="$gc_ldflags -Wl,-z,noseparate-code"
        # The data made read-only at start (RELRO) must end on a 64 KiB page. GNU ld gets there by padding the FILE, up
        # to 64 KiB of nothing. Its own link script with two edits pads in memory instead (what LLVM's lld does): same
        # protection on every page size, no wasted bytes. A linker that prints another script keeps its own layout.
        # ld lays the file out twice, so both edits must give the same address the second time.
        printf 'int main(void) { return 0; }\n' > "$work/probe.c"
        "$build_cc" $mode_flags $gc_ldflags -Wl,--verbose -o "$work/probe" "$work/probe.c" 2> /dev/null |
            awk '/^=====/ { n++; next } n == 1' > "$work/default.ld"
        page='CONSTANT (MAXPAGESIZE)'
        sed -e "s/^  \\. = DATA_SEGMENT_ALIGN ($page, CONSTANT (COMMONPAGESIZE));\$/  __code_end = .;\\
&\\
  . = ALIGN (__code_end, $page) + (__code_end \\& ($page - 1));/" \
            -e "s/^  \\. = DATA_SEGMENT_RELRO_END (.*, \\.);\$/  __relro_end = .;\\
  .relro_padding (NOLOAD) : { . = ALIGN ($page); }\\
  . = DATA_SEGMENT_RELRO_END (0, .);\\
  . = . + (__relro_end \\& ($page - 1));/" "$work/default.ld" > "$work/packed.ld"
        if [ "$(grep -c '__code_end = \.;\|__relro_end = \.;' "$work/packed.ld")" = 2 ]; then
            gc_ldflags="$gc_ldflags -Wl,-T,$work/packed.ld"
        fi
    fi
fi

env -u MAKEFLAGS -u MFLAGS -u GNUMAKEFLAGS -u MAKEFILES -u CFLAGS -u CPPFLAGS -u LDFLAGS -u LDLIBS \
    -u CC -u ALL_CFLAGS -u PYTHON -u CPATH -u C_INCLUDE_PATH -u LIBRARY_PATH -u LD_LIBRARY_PATH -u LD_RUN_PATH -u LD_PRELOAD \
    make -C "$src" --no-print-directory -s B="$work/obj" CC="$build_cc" LDLIBS="-lm -lz" \
    GPSTILES_VERSION="$version" MODE_FLAGS="$mode_flags" GC_LDFLAGS="$gc_ldflags" all \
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
    libraries=$(otool -L "$unstripped" | tail -n +2 | awk '{print $1}' | LC_ALL=C sort | tr '\n' ' ')
    [ "$libraries" = "/usr/lib/libSystem.B.dylib /usr/lib/libz.1.dylib " ] || die "the program links $libraries"
    otool -l "$unstripped" | grep -Eq "minos ${MIN_MACOS}(\$|[[:space:]])" || die "the program isn't built for macOS $MIN_MACOS"
    file_desc=$(file "$unstripped") || die "file failed on $unstripped"
    if [ "$arch_tag" = arm64 ]; then
        echo "$file_desc" | grep -q "arm64" || die "expected arm64 Mach-O binary, got: $file_desc"
    elif [ "$arch_tag" = x86_64 ]; then
        echo "$file_desc" | grep -q "x86_64" || die "expected x86_64 Mach-O binary, got: $file_desc"
    fi
else
    command -v readelf > /dev/null 2>&1 || die "readelf is required on Linux"
    command -v objdump > /dev/null 2>&1 || die "objdump is required on Linux"
    needed=$(readelf -d "$unstripped" | awk '/\(NEEDED\)/ { gsub(/^.*\[|\].*$/, "", $0); print }' | LC_ALL=C sort) || die "readelf -d failed"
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
        # Strict x86-64 popcnt dispatch verification matching step-24.sh (hot functions + call + 0 __popcountdi2)
        wm_obj="$work/obj/obj/src/wm.o"
        [ -f "$wm_obj" ] || die "missing $wm_obj for x86-64 popcnt check"
        wm_dis=$(objdump -dr "$wm_obj") || die "objdump -dr failed on $wm_obj"
        wm_undef=$(nm -u "$wm_obj") || die "nm -u failed on $wm_obj"
        nr=$(printf '%s\n' "$wm_dis" | awk '/<rank1_in_line_hw(\.[^>]*)?>:/{f=1} f&&/^$/{f=0} f&&/(^|[^[:alnum:]_])popcntq?([^[:alnum:]_]|$)/{c++} END{print c+0}')
        nl=$(printf '%s\n' "$wm_dis" | awk '/<line_popcount7_hw(\.[^>]*)?>:/{f=1} f&&/^$/{f=0} f&&/(^|[^[:alnum:]_])popcntq?([^[:alnum:]_]|$)/{c++} END{print c+0}')
        nc=$(printf '%s\n' "$wm_dis" | awk '/(call|jmp)q?[[:space:]].*<rank1_in_line_hw(\.[^>]*)?>/{c++; prev=0; next} /(call|jmp)q?[[:space:]]/{prev=1; next} prev && /R_X86_64_(PC32|PLT32)[[:space:]]+\.text\.rank1_in_line_hw/{c++} {prev=0} END{print c+0}')
        [ "$nr" -gt 0 ] || die "x86-64 release wm.o missing popcnt in rank1_in_line_hw"
        [ "$nl" -gt 0 ] || die "x86-64 release wm.o missing popcnt in line_popcount7_hw"
        [ "$nc" -gt 0 ] || die "x86-64 release wm.o missing call/jmp to rank1_in_line_hw"
        if printf '%s\n' "$wm_undef" | grep -q "__popcountdi2"; then
            die "x86-64 release wm.o references software __popcountdi2"
        fi
    elif [ "$arch_tag" = arm64 ]; then
        echo "$elf_hdr" | grep -q "AArch64" || die "expected AArch64 ELF binary"
        # Verify 64 KiB LOAD segment alignment (never -z max-page-size=4096, which breaks 64 KiB-page ARM64 kernels).
        if ! readelf -lW "$unstripped" | python3 -I -B -c '
import sys
aligns = [int(ln.split()[-1], 16) for ln in sys.stdin if ln.lstrip().startswith("LOAD ")]
sys.exit(0 if aligns and all(a >= 65536 for a in aligns) else 1)
'; then
            die "linux-arm64 ELF LOAD alignment < 0x10000"
        fi
    fi
    # Verify PIE (ET_DYN) and full RELRO (GNU_RELRO + BIND_NOW) hardening on Linux release binaries.
    echo "$elf_hdr" | grep -q "DYN" || die "Linux release binary is not PIE (ET_DYN)"
    readelf -lW "$unstripped" | grep -q "GNU_RELRO" || die "Linux release binary missing GNU_RELRO"
    readelf -d "$unstripped" | grep -Eq "BIND_NOW|FLAGS_1.*NOW" || die "Linux release binary missing full RELRO (BIND_NOW)"
    # Fail-closed check of max required GLIBC version & ABI needs: versioned releases strictly enforce
    # <= 2.28 (manylinux_2_28 compatibility for Debian 10+, Ubuntu 20.04+, RHEL 8+, Google Colab);
    # `test` builds default to <= 2.39 on modern CI hosts unless RELEASE_MAX_GLIBC=2.28 is specified.
    if [ "$version" != test ]; then
        max_glibc="${RELEASE_MAX_GLIBC:-2.28}"
    else
        max_glibc="${RELEASE_MAX_GLIBC:-2.39}"
    fi
    [[ $max_glibc =~ ^[0-9]+\.[0-9]+$ ]] || die "bad RELEASE_MAX_GLIBC '$max_glibc' (want X.Y)"
    dyn_syms=$(LC_ALL=C objdump -T "$unstripped") || die "objdump -T failed on $unstripped"
    ver_info=$(LC_ALL=C readelf -V "$unstripped") || die "readelf -V failed on $unstripped"
    dyn_hdr=$(LC_ALL=C readelf -d "$unstripped") || die "readelf -d failed on $unstripped"
    glibc_max_found=$(printf '%s\n---VER---\n%s\n---DYN---\n%s\n' "$dyn_syms" "$ver_info" "$dyn_hdr" | python3 -I -B -c '
import re, sys
lim = tuple(int(x) for x in sys.argv[1].split("."))
ver = sys.argv[2]
hard_cap = (2, 28) if ver != "test" else (2, 39)
if lim > hard_cap:
    sys.stderr.write(f"RELEASE_MAX_GLIBC={sys.argv[1]} exceeds allowed ceiling {hard_cap[0]}.{hard_cap[1]} for {ver}\n")
    sys.exit(1)
raw = sys.stdin.read()
syms_part, rest = raw.split("\n---VER---\n", 1)
ver_part, dyn_part = rest.split("\n---DYN---\n", 1)
vers = [tuple(int(x) for x in m.split(".")) for m in re.findall(r"GLIBC_([0-9]+(?:\.[0-9]+)+)", syms_part + "\n" + ver_part)]
if not vers:
    sys.stderr.write("no GLIBC_ symbol versions found in dynamic Linux binary\n")
    sys.exit(1)
mx = max(vers)
mx_s = ".".join(map(str, mx))
if mx > lim:
    sys.stderr.write(f"Linux binary requires GLIBC_{mx_s} (> {sys.argv[1]} floor)\n")
    sys.exit(1)
if lim < (2, 36):
    abi_tags = re.findall(r"GLIBC_ABI_[A-Za-z0-9_]+", ver_part)
    if abi_tags or re.search(r"\((?:RELR|RELRSZ|RELRENT)\)", dyn_part):
        why = ", ".join(abi_tags) if abi_tags else "DT_RELR"
        sys.stderr.write(f"Linux binary requires post-2.35 glibc ABI/RELR ({why}) incompatible with <= {sys.argv[1]}\n")
        sys.exit(1)
print(f"GLIBC_{mx_s}")
' "$max_glibc" "$version") || die "GLIBC version floor check failed"
fi

name=gpstiles-$([ "$version" = test ] && echo test || echo "$version")-$os_tag-$arch_tag
stage=$work/$name
mkdir -p "$stage" || exit 1
cp "$unstripped" "$stage/gpstiles" || exit 1
if [ "$os_tag" = macos ]; then
    strip -x "$stage/gpstiles" || die "strip failed"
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

write_sha256() {
    local dir=$1 file=$2
    if command -v sha256sum > /dev/null 2>&1; then
        (cd "$dir" && sha256sum "$file" > "$file.sha256")
    else
        (cd "$dir" && shasum -a 256 "$file" > "$file.sha256")
    fi
}

if [ "$package_only" = 1 ]; then
    dest="${out_dir:-$work}"
    mkdir -p "$dest" || exit 1
    dest_real=$(cd "$dest" && pwd -P)
    work_real=$(cd "$work" && pwd -P)
    if [ "$version" != test ] && [ "$dest_real" != "$work_real" ]; then
        [ ! -e "$dest/$name.tar.gz" ] && [ ! -e "$dest/$name.tar.gz.sha256" ] ||
            die "$dest/$name.tar.gz already exists: refusing to overwrite published artifact"
    fi
    if [ "$dest_real" != "$work_real" ]; then
        tmp_pkg="$dest/.$name.tar.gz.part.$$"
        cp "$work/$name.tar.gz" "$tmp_pkg" && mv "$tmp_pkg" "$dest/$name.tar.gz" || { rm -f "$tmp_pkg"; exit 1; }
    fi
    tmp_sha="$dest/.$name.tar.gz.sha256.part.$$"
    if command -v sha256sum > /dev/null 2>&1; then
        (cd "$dest" && sha256sum "$name.tar.gz" > "$tmp_sha") && mv "$tmp_sha" "$dest/$name.tar.gz.sha256" || { rm -f "$tmp_sha"; exit 1; }
    else
        (cd "$dest" && shasum -a 256 "$name.tar.gz" > "$tmp_sha") && mv "$tmp_sha" "$dest/$name.tar.gz.sha256" || { rm -f "$tmp_sha"; exit 1; }
    fi
    echo "release: package-only $dest/$name.tar.gz + .sha256 (no tag, dist/ untouched)"
    exit 0
fi

if [ "$version" = test ]; then
    echo "release: test package $work/$name.tar.gz (no tag, nothing in dist/)"
    exit 0
fi

# The package and its checksum go into dist/ under temporary names first, then the tag on the commit
# checked above, then the files take their names. Any failure undoes the steps before it: no half release,
# and no tag left to block a retry.
[ ! -e "dist/$name.tar.gz" ] && [ ! -e "dist/$name.tar.gz.sha256" ] ||
    die "dist/$name.tar.gz already exists: nothing released"
write_sha256 "$work" "$name.tar.gz" || exit 1
staged=(dist/".$name.tar.gz.part.$$" dist/".$name.tar.gz.sha256.part.$$")
mkdir -p dist && cp "$work/$name.tar.gz" "${staged[0]}" && cp "$work/$name.tar.gz.sha256" "${staged[1]}" ||
    { rm -f "${staged[@]}"; die "can't write dist/: nothing released"; }
tag_created=0
moved_to_dist=0
undo_release() { # only undo resources created by THIS invocation
    if [ "$moved_to_dist" = 1 ]; then
        rm -f "dist/$name.tar.gz" "dist/$name.tar.gz.sha256"
    fi
    if [ "$tag_created" = 1 ]; then
        git tag -d "v$version" > /dev/null 2>&1
    fi
    rm -f "${staged[@]}"
}
trap 'undo_release; echo "release: interrupted: nothing released" >&2; exit 1' INT TERM HUP
git tag -a "v$version" -m "gpstiles $version" "$commit" || { rm -f "${staged[@]}"; die "can't tag v$version: nothing released"; }
tag_created=1
moved_to_dist=1
if ! { mv "${staged[0]}" "dist/$name.tar.gz" && mv "${staged[1]}" "dist/$name.tar.gz.sha256"; }; then
    undo_release
    die "can't finish dist/: tag v$version removed, nothing released"
fi
trap - INT TERM HUP
echo "release: dist/$name.tar.gz · dist/$name.tar.gz.sha256 · local tag v$version on $commit (not pushed)"
