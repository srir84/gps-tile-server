# row_counts.awk: DESIGN §8's row rules in awk, for any comma-separated dataset: the independent count
# `make check-data` compares `gpstiles import` with (TESTING.md §6). The columns and the header lines to
# skip at the start of each file come in as variables, as in `gpstiles import` (DELIM: the separator, a comma if not
# given; -v DELIM='\t' for tabs, as GBIF's files, step 18):
#   LC_ALL=C awk -v LON=3 -v LAT=4 [-v SKIP=N] [-v DELIM=C] -f row_counts.awk FILE...
# LC_ALL=C so that length() counts bytes. Limit: macOS's awk ends a line at a NUL byte, so data with NUL bytes needs
# another answer source (none of ours has any).
function csv_split(line, delim, out,    i, n, k, rest, q, d, field) {
    n = length(line)
    i = 1
    k = 0
    while (1) {
        k++
        if (i <= n && substr(line, i, 1) == "\"") {
            i++
            field = ""
            while (1) {
                rest = substr(line, i)
                q = index(rest, "\"")
                if (q == 0) return -1
                field = field substr(rest, 1, q - 1)
                i += q
                if (i <= n && substr(line, i, 1) == "\"") {
                    field = field "\""
                    i++
                    continue
                }
                break
            }
            if (i <= n && substr(line, i, 1) != delim) return -1
            out[k] = field
        } else {
            rest = substr(line, i)
            d = index(rest, delim)
            if (d == 0) {
                out[k] = rest
                i = n + 1
            } else {
                out[k] = substr(rest, 1, d - 1)
                i += d - 1
            }
        }
        if (i > n) return k
        i++
    }
}
BEGIN {
    DELIM_CH = DELIM == "" ? "," : DELIM
    FS = DELIM_CH == " " ? "[ ]" : DELIM_CH
    NUM = "^[-+]?([0-9]+[.]?[0-9]*|[.][0-9]+)([eE][-+]?[0-9]+)?$"
    MAX_LAT = 85.05112877980659
}
FNR <= SKIP { next }
{ bytes = length($0); sub(/\r$/, "") }
$0 == "" { next }
{ rows++ }
{
    if (DELIM_CH != "\t" && DELIM_CH != "\"" && index($0, "\"") > 0) {
        nf = csv_split($0, DELIM_CH, f)
        if (nf < 0 || LON > nf || LAT > nf) { malformed++; next }
        lon_s = f[LON]; lat_s = f[LAT]
    } else {
        lon_s = $LON; lat_s = $LAT
    }
}
bytes > 65536 || lon_s !~ NUM || lat_s !~ NUM { malformed++; next }
# As numbers: a field like 1e999 overflows, and macOS's awk then compares the field as text.
{ lon = lon_s + 0; lat = lat_s + 0 }
lon == 0 && lat == 0 { zero++; next }
lon < -180 || lon > 180 || lat < -MAX_LAT || lat > MAX_LAT { out_of_range++; next }
{ imported++ }
END {
    printf "rows=%d imported=%d skipped_zero=%d skipped_out_of_range=%d skipped_malformed=%d\n",
        rows, imported, zero, out_of_range, malformed
}
