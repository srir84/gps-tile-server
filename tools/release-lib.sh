#!/bin/bash
# release-lib.sh WORK SRC VERSION NAME EPOCH MAX_GLIBC DATASET DUCKDB_PYTHON: libgpstiles and the DuckDB extension, which
# tools/release.sh has built in WORK/obj from SRC: checks them, packs them as WORK/libNAME.tar.gz, unpacks that again and asks
# DATASET with all of it, the extension in the DuckDB of that Python, or not at all if DUCKDB_PYTHON is empty (step 44).
set -u
umask 022
work=$1 src=$2 version=$3 name=lib$4 epoch=$5 max_glibc=$6 data=$7 duckdb_python=$8
MIN_MACOS=13.0
MAX_BYTES=524288

die() {
    echo "release: library: $*" >&2
    exit 1
}

stage=$work/$name
bash "$src/tools/install-lib.sh" "$work/obj" - "$stage" || die "can't put it together"
mkdir "$stage/duckdb" && cp "$work/obj/duckdb/gpstiles.duckdb_extension" "$stage/duckdb/" &&
    cp "$src/LICENSE" "$stage/" && cp "$src/tools/README-library.md" "$stage/README.md" || die "can't put it together"
extension=$stage/duckdb/gpstiles.duckdb_extension
want=$(sed -e 's|/\*.*\*/||' "$src/include/gpstiles.h" | sed -n 's/^GPSTILES_API .*[ *]\(gpstiles_[a-z_]*\)(.*/\1/p' | LC_ALL=C sort)
[ -n "$want" ] || die "no functions found in the header"

if [ "$(uname -s)" = Darwin ]; then
    shared=$stage/lib/libgpstiles.1.dylib
    strip -x "$shared" || die "strip failed"
    symbols() { nm -gU "$1"; }
    for file in "$shared" "$extension" "$stage/lib/libgpstiles.a"; do
        commands=$(otool -l "$file") || die "otool failed on $file"
        grep -Eq "minos ${MIN_MACOS}(\$|[[:space:]])" <<< "$commands" || die "$file isn't built for macOS $MIN_MACOS"
        [ "$file" != "$stage/lib/libgpstiles.a" ] || continue
        links=$(printf '%s\n' "$commands" | awk '$1 == "cmd" { load = $2 ~ /^LC_(LOAD|REEXPORT|LAZY_LOAD).*_DYLIB$/ } load && $1 == "name" { print $2 }' |
            LC_ALL=C sort | tr '\n' ' ')
        [ "$links" = "/usr/lib/libSystem.B.dylib /usr/lib/libz.1.dylib " ] || die "$file links $links"
    done
    glibc=
else
    shared=$stage/lib/libgpstiles.so.1
    strip --strip-unneeded "$shared" || die "strip failed"
    symbols() { nm -D --defined-only "$1"; }
    for file in "$shared" "$extension"; do
        dynamic=$(LC_ALL=C readelf -d "$file") || die "readelf failed on $file"
        links=$(printf '%s\n' "$dynamic" | sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p' | grep -Ev '^(libc\.so\.6|libm\.so\.6|libpthread\.so\.0|ld-linux-.*\.so\..*)$')
        [ "$links" = libz.so.1 ] || die "$file links $links"
        printf '%s\n' "$dynamic" | grep -Eq "BIND_NOW|FLAGS_1.*NOW" || die "$file isn't linked with -z now"
        ! printf '%s\n' "$dynamic" | grep -q TEXTREL || die "$file has text relocations"
        segments=$(LC_ALL=C readelf -lW "$file") || die "readelf failed on $file"
        printf '%s\n' "$segments" | grep -q GNU_RELRO || die "$file has no RELRO"
        # Some arm64 kernels have pages of 64 KiB, and load only what is aligned to them.
        case $name in *-arm64)
            printf '%s\n' "$segments" | awk '$1 == "LOAD" { n++; if ($NF !~ /^0x[0-9a-f]*0000$/) bad++ } END { exit !n || bad }' ||
                die "$file isn't aligned for pages of 64 KiB" ;;
        esac
    done
    glibc=", $(python3 -I -B "$src/tools/glibc_floor.py" "$max_glibc" "$version" "$shared" "$extension")" || die "it needs a newer glibc"
fi
exports() { # FILE: the functions that others can see
    local all
    all=$(symbols "$1") || die "nm failed on $1"
    printf '%s\n' "$all" | awk '{ sub(/^_/, "", $3); print $3 }' | LC_ALL=C sort
}
[ "$(exports "$shared")" = "$want" ] || die "the library doesn't show exactly the header's functions: $(exports "$shared" | tr '\n' ' ')"
[ "$(exports "$extension")" = gpstiles_init_c_api ] || die "the extension shows $(exports "$extension" | tr '\n' ' ')"
bytes=$(wc -c < "$shared" | tr -d ' ')
[ "$bytes" -gt 0 ] && [ "$bytes" -le "$MAX_BYTES" ] || die "$bytes bytes"

python3 -I -B "$src/tools/pack.py" "$stage" "$work/$name.tar.gz" "$epoch" || die "can't pack it"
case $name in
*-macos-*) platform=osx linked=libgpstiles.dylib ;;
*) platform=linux linked=libgpstiles.so ;;
esac
case $name in *-x86_64) platform=${platform}_amd64 ;; *) platform=${platform}_arm64 ;; esac
members=$(tar -tzf "$work/$name.tar.gz") || die "can't read the package"
members=$(printf '%s\n' "$members" | sed -e 's|/$||' | LC_ALL=C sort)
wanted=$(for file in "" /LICENSE /README.md /duckdb /duckdb/gpstiles.duckdb_extension /include /include/gpstiles.h /lib /lib/libgpstiles.a \
    "/lib/$linked" "/lib/$(basename "$shared")" /lib/pkgconfig /lib/pkgconfig/gpstiles.pc; do echo "$name$file"; done | LC_ALL=C sort)
[ -n "$wanted" ] && [ "$members" = "$wanted" ] || die "it holds $members"

# What a user does with it, in a folder with a space: build a program with either library, load it into Python, and look at the
# extension as DuckDB does; also in DuckDB itself, if there is one.
try="$work/try the library"
mkdir "$try" && tar -C "$try" -xzf "$work/$name.tar.gz" || die "can't unpack it"
lib=$try/$name
example=$src/examples/library/count.c
pc=$lib/lib/pkgconfig/gpstiles.pc
[ "$version" = test ] && says=0.0.0 || says=$version
grep -q '^prefix=${pcfiledir}/../..$' "$pc" && [ "$(sed -n 's/^Version: //p' "$pc")" = "$says" ] || die "wrong gpstiles.pc: $(cat "$pc")"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$lib/include" -o "$try/shared" "$example" -L"$lib/lib" -Wl,-rpath,"$lib/lib" -lgpstiles &&
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I"$lib/include" -o "$try/static" "$example" "$lib/lib/libgpstiles.a" -lz -lm -lpthread ||
    die "the example can't be built with it"
programs="shared static"
cd "$work" || exit 1
if command -v pkg-config > /dev/null 2>&1; then # as README.md says it, in a folder without a space
    ln -s "$lib" moved
    # shellcheck disable=SC2046
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -o "$try/found" "$example" $(PKG_CONFIG_PATH=moved/lib/pkgconfig pkg-config --cflags --libs gpstiles) ||
        die "the example can't be built with what pkg-config says"
    programs="$programs found"
fi
for program in $programs; do
    said=$(env -i PATH=/usr/bin:/bin "$try/$program" "$data" 116 39 117 40) || die "the example failed ($program)"
    printf '%s\n' "$said" | grep -q '^in the box: 10$' || die "the example said: $said"
done
said=$("${duckdb_python:-python3}" -I -B - "$lib" "$version" "$data" "$platform" "$duckdb_python" <<'PY'
import ctypes, pathlib, sys

lib, version, data, platform, duckdb_python = pathlib.Path(sys.argv[1]), *sys.argv[2:]
c = ctypes.CDLL(str(lib / "lib" / ("libgpstiles.1.dylib" if sys.platform == "darwin" else "libgpstiles.so.1")))
c.gpstiles_version.restype = ctypes.c_char_p
assert c.gpstiles_version().decode() == version and c.gpstiles_abi_version() == 1, c.gpstiles_version()
extension = lib / "duckdb" / "gpstiles.duckdb_extension"
end = extension.read_bytes()[-512:]
fields = [end[i:i + 32].rstrip(b"\0").decode() for i in range(0, 256, 32)]
assert fields == ["", "", "", "C_STRUCT", version, "v1.2.0", platform, "4"], fields
if not duckdb_python:
    print("NOT tried: no DuckDB here")
else:
    import duckdb
    con = duckdb.connect(config={"allow_unsigned_extensions": True})
    con.execute(f"LOAD '{extension}'")
    n = con.execute("SELECT gpstiles_count(?, [116, 39, 117, 40]), count(*) FROM gpstiles_scan(?)", [data, data]).fetchall()
    assert n == [(10, 10)], n
    print(f"tried in DuckDB {duckdb.__version__}")
PY
) || die "it can't be loaded"
echo "release: library: $name.tar.gz: shared ($bytes B$glibc) and static work; extension: $(wc -c < "$extension" | tr -d ' ') B, $said"
