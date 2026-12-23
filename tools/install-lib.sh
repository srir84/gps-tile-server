#!/bin/bash
# install-lib.sh BUILD_DIR PREFIX [DESTDIR]: copies libgpstiles, which `make lib` has built in BUILD_DIR, its header and a
# pkg-config file to PREFIX (step 43; `make install-lib`). With DESTDIR, for a package, they are only put together there.
set -eu
[ $# -ge 2 ] || { echo "usage: install-lib.sh BUILD_DIR PREFIX [DESTDIR]" >&2; exit 2; }
build=$1 prefix=${2%/} dest=${3:-}
case $prefix in
/*) ;;
*) echo "install-lib: PREFIX must begin with /, not '$prefix'" >&2; exit 2 ;;
esac
here=$(cd "$(dirname "$0")/.." && pwd)
to=$dest$prefix

install -d "$to/include" "$to/lib/pkgconfig"
install -m 0644 "$here/include/gpstiles.h" "$to/include/gpstiles.h"
install -m 0644 "$build/lib/libgpstiles.a" "$to/lib/libgpstiles.a"
rpath=
if [ "$(uname -s)" = Darwin ]; then
    install -m 0755 "$build/lib/libgpstiles.1.dylib" "$to/lib/libgpstiles.1.dylib"
    install_name_tool -id "$prefix/lib/libgpstiles.1.dylib" "$to/lib/libgpstiles.1.dylib"
    ln -sf libgpstiles.1.dylib "$to/lib/libgpstiles.dylib"
else
    install -m 0755 "$build/lib/libgpstiles.so.1" "$to/lib/libgpstiles.so.1"
    ln -sf libgpstiles.so.1 "$to/lib/libgpstiles.so"
    # A Mac program remembers where its library was installed. Linux looks in the system's folders, of which ldconfig keeps a list,
    # and where the program itself says: pkg-config's flags make it say so.
    [ "$prefix" = /usr ] || rpath="-Wl,-rpath,\${prefix}/lib "
    if [ -z "$dest" ] && [ "$(id -u)" = 0 ]; then
        ldconfig 2> /dev/null || true
    fi
fi

# Not a release: version 0.0.0.
version=$(sed -n 's/.*GPSTILES_VERSION "v*\([0-9]*\.[0-9]*\.[0-9]*\)"$/\1/p' "$build/gen/version.h")
literal() { printf '%s' "$1" | sed 's/[&|\\]/\\&/g'; }
sed -e '/^#/d' -e "s|@PREFIX@|$(literal "$prefix")|" -e "s|@VERSION@|${version:-0.0.0}|" -e "s|@RPATH@|$(literal "$rpath")|" \
    "$here/tools/gpstiles.pc.in" > "$to/lib/pkgconfig/gpstiles.pc"
