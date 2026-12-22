# row_counts.awk: DESIGN §8's row rules in awk, for any comma-separated dataset: the independent count
# `make check-data` compares `gpstiles import` with (TESTING.md §6). The columns and the header lines to
# skip at the start of each file come in as variables, as in `gpstiles import` (DELIM: the separator, a comma if not
# given; -v DELIM='\t' for tabs, as GBIF's files, step 18):
#   LC_ALL=C awk -v LON=3 -v LAT=4 [-v SKIP=N] [-v DELIM=C] -f row_counts.awk FILE...
# LC_ALL=C so that length() counts bytes. Limit: macOS's awk ends a line at a NUL byte, so data with NUL bytes needs
# another answer source (none of ours has any).
# The fields of a row with quotes. A field that starts with a quote goes on until its quotes come in pairs, and "" in it is
# one quote. Text after the closing quote belongs to the field ("LANDON" LOBSTAH), if every field of the row then has its
# quotes in pairs. Returns the number of fields, or -1: a quote not closed or without a partner. Rows with a quote only.
function csv_split(line, out,    piece, n, i, k, field, text_after, odd) {
    n = split(line, piece, FS)
    for (i = 1; i <= n; i++) {
        field = piece[i]
        if (field ~ /^"/) {
            while (field !~ /^"([^"]|"")*"([^"]|$)/) {
                if (i == n) return -1
                field = field DELIM_CH piece[++i]
            }
        }
        if (gsub(/"/, "&", field) % 2 == 1) odd = 1
        if (field ~ /^"([^"]|"")*"$/) { field = substr(field, 2, length(field) - 2); gsub(/""/, "\"", field) }
        else if (field ~ /^"/) text_after = 1
        out[++k] = field
    }
    return text_after && odd ? -1 : k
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
        nf = csv_split($0, f)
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
