#!/bin/bash
# install-lib.sh BUILD_DIR PREFIX [DESTDIR]: copies libgpstiles, which `make lib` has built in BUILD_DIR, its header and a
# pkg-config file to PREFIX (step 43; `make install-lib`). With DESTDIR, for a package, they are only put together there. With - as
# PREFIX, they work wherever DESTDIR is moved to (tools/release-lib.sh). An installation that is already there is replaced as a
# whole or, if anything goes wrong before the last step, left as it is.
set -eu
umask 022
[ $# -ge 2 ] || { echo "usage: install-lib.sh BUILD_DIR PREFIX [DESTDIR]" >&2; exit 2; }
build=$1 prefix=${2%/} dest=${3:-}
case $prefix in
/*) ;;
-) [ -n "$dest" ] || { echo "install-lib: PREFIX - needs a DESTDIR" >&2; exit 2; } ;;
*) echo "install-lib: PREFIX must begin with /, not '$prefix'" >&2; exit 2 ;;
esac
here=$(cd "$(dirname "$0")/.." && pwd)
movable=
[ "$prefix" != - ] || { movable=1 prefix=; }
to=$dest$prefix
if [ "$(uname -s)" = Darwin ]; then
    shared=libgpstiles.1.dylib linked=libgpstiles.dylib
else
    shared=libgpstiles.so.1 linked=libgpstiles.so
fi

# Everything is made under other names first, in the folders where it belongs.
new=.new.$$
trap 'rm -f "$to/include/gpstiles.h$new" "$to/lib/"*"$new" "$to/lib/pkgconfig/gpstiles.pc$new"' EXIT
install -d "$to/include" "$to/lib/pkgconfig"
install -m 0644 "$here/include/gpstiles.h" "$to/include/gpstiles.h$new"
install -m 0644 "$build/lib/libgpstiles.a" "$to/lib/libgpstiles.a$new"
install -m 0755 "$build/lib/$shared" "$to/lib/$shared$new"
ln -s "$shared" "$to/lib/$linked$new"
rpath=
[ -z "$movable" ] || rpath='-Wl,-rpath,${prefix}/lib '
if [ "$(uname -s)" = Darwin ]; then
    [ -n "$movable" ] || install_name_tool -id "$prefix/lib/$shared" "$to/lib/$shared$new"
else
    # A Mac program remembers where its library was installed. Linux looks in the system's folders, of which ldconfig keeps a list,
    # and where the program itself says: pkg-config's flags make it say so.
    [ "$prefix" = /usr ] || rpath='-Wl,-rpath,${prefix}/lib '
fi

# Not a release, nor a candidate for one (2.4.0rc1): version 0.0.0.
version=$(sed -n 's/.*GPSTILES_VERSION "v*\([0-9]*\.[0-9]*\.[0-9]*\(rc[0-9]*\)\{0,1\}\)"$/\1/p' "$build/gen/version.h")
# pkg-config reads these as the end of a flag or of the line, unless there is a backslash before them. In pcfiledir, pkgconf
# writes the backslash itself.
where=$(printf '%s' "$prefix" | sed "s/[ '\"#\\\\]/\\\\&/g")
[ -z "$movable" ] || where='${pcfiledir}/../..'
literal() { printf '%s' "$1" | sed 's/[&|\\]/\\&/g'; }
sed -e '/^#/d' -e "s|@PREFIX@|$(literal "$where")|" -e "s|@VERSION@|${version:-0.0.0}|" -e "s|@RPATH@|$(literal "$rpath")|" \
    "$here/tools/gpstiles.pc.in" > "$to/lib/pkgconfig/gpstiles.pc$new"

for file in include/gpstiles.h lib/libgpstiles.a "lib/$shared" "lib/$linked" lib/pkgconfig/gpstiles.pc; do
    mv -f "$to/$file$new" "$to/$file"
done
if [ "$(uname -s)" != Darwin ] && [ -z "$dest" ] && [ "$(id -u)" = 0 ]; then
    ldconfig 2> /dev/null || true
fi
