"""pack.py FOLDER OUT.tar.gz EPOCH: packs a folder so that the same files give the same bytes on every system: names in order,
one date, owner root, only the modes 755 and 644 (tools/release-lib.sh)."""
import gzip
import io
import os
import pathlib
import sys
import tarfile


def main():
    folder, out, epoch = pathlib.Path(sys.argv[1]), sys.argv[2], int(sys.argv[3])
    with open(out, "wb") as raw, gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=9, mtime=0) as gz, \
            tarfile.open(fileobj=gz, mode="w", format=tarfile.USTAR_FORMAT) as tar:
        for path in [folder, *sorted(folder.rglob("*"))]:
            info = tarfile.TarInfo(path.relative_to(folder.parent).as_posix())
            info.mtime, info.uname, info.gname, info.mode = epoch, "root", "root", 0o755
            data = b""
            if path.is_symlink():
                info.type, info.linkname = tarfile.SYMTYPE, os.readlink(path)
            elif path.is_dir():
                info.type = tarfile.DIRTYPE
            else:
                data = path.read_bytes()
                info.size, info.mode = len(data), 0o755 if path.stat().st_mode & 0o100 else 0o644
            tar.addfile(info, io.BytesIO(data))


main()
