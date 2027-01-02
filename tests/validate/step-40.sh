#!/bin/bash
# step-40.sh: validates Step 40 (room to grow under the 512 KiB ceiling, with no speed given up):
#   - no static initializer costs a page: no pthread_once_t, _Thread_local or atexit() in src/, and no __DATA in the file
#   - the shrunk map page is the same program, styles and page to parsers written by others (tests/e2e/test_minify.py)
#   - tools/size-gate.sh keeps its promise: real programs grown by exactly the room it reports still fit
#   - the packages people download have the room the later steps need (tools/size-gate.sh --min-gap plan; at the end of this
#     step 40 KiB, and 64 KiB on Linux arm64): macOS, and Linux arm64 and x86_64 in the pinned manylinux_2_28 images (Docker).
#     A package made with any other compiler on Linux needs only 8 KiB
#   - the same answers as step 38's program, and as fast (tests/bench/compare_builds.py, needs data/build/)
# STEP40_SKIP_DOCKER=1 leaves the Linux part out; STEP40_REQUIRE_ALL=1 makes a skipped part a failure.
# "step-40.sh gate-only" checks only the gate's promise (used inside the images).
set -u
# shellcheck source=lib.sh
source "$(dirname "$0")/lib.sh"
cd "$ROOT" || exit 1
work=$(mktemp -d "${TMPDIR:-/tmp}/gpstiles-step40.XXXXXX") || exit 1
trap 'rm -rf "$work"' EXIT
skipped=0
skip() {
    [ "${STEP40_REQUIRE_ALL:-0}" = 1 ] && fail "$1 is required (STEP40_REQUIRE_ALL=1)"
    echo "  SKIPPED ($1)"
    skipped=1
}
gate() { GITHUB_STEP_SUMMARY='' bash tools/size-gate.sh "$@"; }
room_of() { sed -n 's/.*ceiling_gap=\(-*[0-9,]*\) B.*/\1/p' | tr -d ,; }

# Builds a program with N more bytes of code, constant tables or tables of pointers. A pointer takes 8 bytes and, on Linux,
# a 24-byte relocation; what is left over goes into a constant table.
probe() {
    local each=8 pie=""
    [ "$(uname -s)" = Darwin ] || { each=32; pie="-fPIE -pie"; }
    case $1 in
    code) body="__asm__(\".text\\n.space $2\\n\");" ;;
    tables) body="__attribute__((used)) static const char t[$2 + 1] = {1};" ;;
    pointers) body="extern int main(void); __attribute__((used)) static int (*const p[])(void) = {[0 ... $(($2 / each))] = main};
        __attribute__((used)) static const char rest[$(($2 % each + 1))] = {1};" ;;
    esac
    printf '%s\nint main(void) { return 0; }\n' "$body" > "$work/probe.c"
    # shellcheck disable=SC2086
    "${RELEASE_CC:-cc}" -O2 $pie $layout -o "$work/probe-$1-$2" "$work/probe.c" && strip "$work/probe-$1-$2" || fail "can't build the probe ($1 $2)" >&2
    wc -c < "$work/probe-$1-$2" | tr -d ' '
}
# Page steps show only where the last page is nearly full and the free bytes aren't whole pages: so sizes half a page apart,
# and 0.6 of a page more than whole ones free. One of the two sizes then crosses a boundary too many if the gate forgets them.
# With the linker script tools/release.sh made for a package (`layout`) there are no page steps, and only alignment is held back.
layout=""
ask_gate() { # the room that the gate reports for the probe `kind` `at` if `spare` bytes are free
    size=$(probe $kind $at) || exit 1
    limit=$((size + spare))
    room=$(gate --candidate "$work/probe-$kind-$at" --max-bytes $limit 2> /dev/null | room_of)
}
check_gate() {
    local kind at size limit room grown page spare least note=""
    case $(uname -sm) in Darwin*) page=16384 ;; *aarch64 | *arm64) page=65536 ;; *) page=4096 ;; esac
    for kind in code tables pointers; do
        for at in "50000 65536" "$((50000 + page / 2)) 65536" "50000 262144"; do
            spare=$((${at#* } + page * 6 / 10))
            at=${at% *}
            ask_gate
            least=$(((spare - 3 * page) * 64 / 65))
            if [ -n "$layout" ]; then
                # A part that fills its last page exactly looks like one that is padded, and costs a page: not so with 64 bytes more.
                least=$((spare - 1024))
                [ "${room:-0}" -ge $least ] || { at=$((at + 64)); ask_gate; }
            fi
            [ -n "$room" ] && [ "$room" -gt 0 ] || fail "no room reported for the $kind probe with $spare B free"
            [ "$room" -ge $least ] || fail "only $room B of $spare reported: less than ${layout:+a packed file or }three page steps cost"
            grown=$(probe $kind $((at + room))) || exit 1
            [ "$grown" -le $limit ] || fail "$room B more $kind made $grown B: over the limit of $limit B the gate promised"
            gate --candidate "$work/probe-$kind-$at" --max-bytes $limit --min-gap "$room" > /dev/null 2>&1 ||
                fail "the gate refused exactly the room it reported"
            gate --candidate "$work/probe-$kind-$at" --max-bytes $limit --min-gap $((room + 1)) > /dev/null 2>&1 &&
                fail "the gate accepted one byte too little room"
            note="$note $kind $room of $spare;"
        done
    done
    printf 'not a program' > "$work/text"
    gate --candidate "$work/text" --min-gap 1 > /dev/null 2>&1 && fail "the gate accepted a text file as a program"
    ok "the gate's promise holds on real programs${layout:+ without padding} (room of free bytes:${note%;})"
}
# Linux: linked with the script tools/release.sh made for its package, a program has no padding in its file, runs, and can be
# loaded and protected, however much code and read-only-after-start data it has, and wherever alignment leaves gaps in that data.
# (The first version of that script padded up to 62 KB for half of all sizes. The second one lost the protection, GNU_RELRO,
# for each program with such a gap. Both times the program of the day happened to have another size.)
script=$(ls build/release-test-linux-*/packed.ld 2> /dev/null | head -1)
padding() { # the largest gap between two parts of a program's file
    LC_ALL=C readelf -lW "$1" | python3 -I -B -c '
import sys
parts = [[int(x, 16) for x in line.split()[1:5]] for line in sys.stdin if line.split()[:1] == ["LOAD"]]
print(max(b[0] - a[0] - a[3] for a, b in zip(parts, parts[1:])))'
}
check_packed() {
    local start pointers kib line i n=0 seen=0
    layout="-Wl,-z,relro,-z,now,-z,separate-code -Wl,-T,$script"
    for start in 1 2 3 4 5 8; do # functions to run at start: 8 bytes each in front of data that is aligned to 32 or 64
        for pointers in 10 11 700 1500; do
            for kib in 0 4 12 30 61; do
                n=$((n + 1))
                {
                    printf '__asm__(".text\\n.space %d\\n");\nextern int main(void);\n__attribute__((aligned(%d), used)) static int (*const p[])(void) = {[0 ... %d] = main};\nint x;\nint main(void) { return x - %d; }\n' \
                        $((kib * 1021 + 4)) $((32 << n % 2)) $pointers $start
                    for i in $(seq $start); do echo "__attribute__((constructor)) static void f$i(void) { x++; }"; done
                } > "$work/packed.c"
                # shellcheck disable=SC2086
                "${RELEASE_CC:-cc}" -O2 -fPIE -pie $layout -o "$work/packed" "$work/packed.c" && strip "$work/packed" || fail "can't link with $script"
                line=$(gate --candidate "$work/packed" 2>&1) && "$work/packed" || fail "$kib KiB of code, $pointers pointers, $start functions: $line"
                [ "$(padding "$work/packed")" -lt 128 ] || fail "$kib KiB of code, $pointers pointers, $start functions: padding of $(padding "$work/packed") B"
                echo "$line" | grep -q 'no padding in the file' && seen=$((seen + 1))
            done
        done
    done
    # The gate can't tell code that begins and ends on a page by chance from code that is padded up to one: one program in thousands.
    [ $seen -ge $((n - 1)) ] || fail "the gate saw only $seen of $n programs without padding as such"
    ok "$(uname -sm): no padding in the file for $n sizes of code and data, each runs and is protected"
    check_gate
}
if [ "${1:-}" = gate-only ]; then
    check_gate
    [ -z "$script" ] || check_packed
    exit 0
fi

# 1. One context per thread, one key, nothing registered to run at exit. Comments may name them.
found=$(python3 -I -B - src/*.c src/*.h <<'PY'
import re, sys
for path in sys.argv[1:]:
    code = re.sub(r"/\*.*?\*/", lambda m: re.sub(r"[^\n]", " ", m[0]), open(path, encoding="utf-8").read(), flags=re.S)
    for number, line in enumerate(code.split("\n"), 1):
        if re.search(r"\b(_Thread_local|__thread|PTHREAD_ONCE_INIT|pthread_once|atexit)\b", line):
            print(f"{path}:{number}: {line.strip()}")
PY
) || fail "can't read src/"
[ -z "$found" ] || fail "static thread state is back: $found"
[ "$(cat src/*.c | grep -c 'pthread_key_create(')" = 1 ] || fail "more than one pthread key"
ok "one pthread key for all per-thread state; no pthread_once_t, _Thread_local or atexit() in src/"

# 2. The page's own files, shrunk. One of the tests asks the program for them.
make --no-print-directory -s build/gpstiles > "$work/make.log" 2>&1 || fail "can't build this tree: $(tail -3 "$work/make.log")"
out=$(python3 -I -B - 2>&1 <<'PY'
import importlib.util, sys
spec = importlib.util.spec_from_file_location("t", "tests/e2e/test_minify.py")
t = importlib.util.module_from_spec(spec)
spec.loader.exec_module(t)
for name in sorted(n for n in dir(t) if n.startswith("test_")):
    print(name, getattr(t, name)() or "ok")
for f in ("app.js", "app.css", "index.html"):
    text = (t.ROOT / "www" / f).read_text(encoding="utf-8")
    print(f"{f} {len(text.encode())} -> {len(t.minify.minify(f, text).encode())} B")
PY
) || fail "the shrunk page isn't the same page: $(echo "$out" | tail -3)"
sizes=$(echo "$out" | grep -e '->' | tr '\n' ',' | sed 's/,$//; s/,/, /g')
if echo "$out" | grep -q SKIPPED; then
    skip "part of the page comparison: $(echo "$out" | grep SKIPPED | tr '\n' ' '); $sizes"
else
    ok "acorn and Chrome read the shrunk page as the same page ($sizes)"
fi

# 3. The gate, then this machine's release package.
check_gate
if [ "$(uname -s)" = Darwin ]; then
    # The same small program with and without one non-zero static: only the first costs a page, and the gate says so.
    for start in 1 0; do
        printf 'static volatile int x = %s;\nint main(void) { x++; return 0; }\n' $start > "$work/x.c"
        cc -O2 -o "$work/x$start" "$work/x.c" || fail "can't build the probe"
    done
    gate --candidate "$work/x1" 2>&1 | grep -q '__DATA takes 16,384 B' || fail "the gate missed a page of initialized data"
    gate --candidate "$work/x0" 2>&1 | grep -q '__DATA takes' && fail "the gate reported a page that isn't there"
    gate --candidate "$work/x1" --min-gap plan > /dev/null 2>&1 && fail "the plan allows a page of initialized data"
    gate --candidate "$work/x0" --min-gap plan > /dev/null 2>&1 || fail "the gate refused a program without that page"
fi
make --no-print-directory -s release-test > "$work/release.log" 2>&1 || fail "make release-test: $(tail -3 "$work/release.log")"
if [ "$(uname -s)" = Darwin ]; then need=plan; else need=8192; fi
line=$(gate --candidate "$(ls build/release-test/gpstiles-test-*.tar.gz)" --min-gap $need --label "$(uname -sm)" 2>&1) || fail "$line"
echo "$line" | grep -q WARNING && fail "$line"
ok "$(echo "$line" | grep 'size-gate \[PASS\]')"
script=$(ls build/release-test-linux-*/packed.ld 2> /dev/null | head -1)
if [ "$(uname -s)" = Linux ]; then
    [ -n "$script" ] || fail "tools/release.sh made no linker script"
    check_packed
fi

# 4. Linux, in the pinned images.
if [ "${STEP40_SKIP_DOCKER:-0}" = 1 ] || ! docker info > /dev/null 2>&1; then
    skip "Linux packages: no Docker, or STEP40_SKIP_DOCKER=1"
else
    for pair in \
        "arm64 quay.io/pypa/manylinux_2_28_aarch64@sha256:1f465d74b21124b939ef162897c89b92d97d287e3e82480618edd5a9ae5126a6" \
        "amd64 quay.io/pypa/manylinux_2_28_x86_64@sha256:70ef1f19865cfe172f19bc340a8937d119f29a00822803ae3f1880a6e5ae4de7"; do
        read -r arch image <<< "$pair"
        docker image inspect "$image" > /dev/null 2>&1 || { skip "Linux $arch: image not here"; continue; }
        docker run --rm --platform "linux/$arch" --cpus=4 --memory=4g -v "$ROOT:/src:ro" "$image" bash -eu -c "
            mkdir -p /tmp/repo /tmp/out
            tar -C /src --exclude=./data --exclude=./build --exclude=./dist --exclude=./wasm/dist --exclude=./.review --exclude=./.git -cf - . | tar -C /tmp/repo -xf -
            cd /tmp/repo
            RELEASE_MAX_GLIBC=2.28 SOURCE_DATE_EPOCH=1700000000 bash tools/release.sh --package-only test /tmp/out > /tmp/log 2>&1 || { tail -5 /tmp/log; exit 1; }
            bash tests/validate/step-40.sh gate-only
            GITHUB_STEP_SUMMARY='' bash tools/size-gate.sh --candidate /tmp/out/gpstiles-test-*.tar.gz --min-gap plan --label linux-$arch" > "$work/$arch.log" 2>&1 &
    done
    wait
    for arch in arm64 amd64; do
        [ -f "$work/$arch.log" ] || continue
        line=$(grep 'size-gate \[PASS\]' "$work/$arch.log") || fail "Linux $arch: $(tail -5 "$work/$arch.log")"
        echo "$line" | grep -q 'no padding in the file' || fail "Linux $arch pads its file: $line"
        grep 'no padding in the file for 120 sizes' "$work/$arch.log" || fail "the linker script for Linux $arch wasn't checked"
        [ "$(grep -c "the gate's promise" "$work/$arch.log")" = 2 ] || fail "the gate's promise wasn't checked for both layouts on Linux $arch"
        ok "Linux $arch: $(grep "the gate's promise" "$work/$arch.log" | tail -1 | sed 's/^ *ok *//')"
        ok "$line"
    done
fi

# 5. Answers and speed against the program before this step.
before=fa24eb0
files=""
for name in ais-2023-timed nyc-taxi-timed tdrive-timed; do
    if [ -f data/build/$name.gpt2 ]; then files="$files data/build/$name.gpt2"; else skip "comparison on data/build/$name.gpt2: not here"; fi
done
if ! git cat-file -e "$before^{commit}" 2> /dev/null; then
    skip "comparison with step 38's program: its commit ($before) isn't here"
elif [ -n "$files" ]; then
    mkdir "$work/old" && git archive "$before" | tar -xf - -C "$work/old" &&
        make --no-print-directory -s -C "$work/old" -j4 build/gpstiles > "$work/old.log" 2>&1 || fail "can't build $before: $(tail -3 "$work/old.log")"
    make --no-print-directory -s build/gpstiles || fail "can't build this tree"
    # shellcheck disable=SC2086
    out=$(python3 -I -B tests/bench/compare_builds.py "$work/old/build/gpstiles" build/gpstiles $files) || fail "against step 38: $out"
    printf '%s\n' "$out" | sed 's/^/    /'
    ok "against step 38's program: $(echo "$out" | tail -1)"
fi
if [ $skipped = 0 ]; then echo "STEP 40 VALIDATION PASSED"; else echo "STEP 40 VALIDATION PASSED WITH SKIPS"; fi
