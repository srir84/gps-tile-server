# Security Policy

## Threat Model & Built-In Defenses

`gpstiles` is a read-only, single-binary C11 (`zlib`-only) HTTP/1.1 tile & analytics server designed to expose untrusted datasets and untrusted HTTP traffic safely:

- **Loopback by default:** `gpstiles serve` binds to `127.0.0.1` unless explicitly given `--host`.
- **Read-only surface:** Only `GET` and `HEAD` (plus `OPTIONS` when `--cors` is explicitly enabled) are accepted. Requests with non-zero `Content-Length` or `Transfer-Encoding` bodies are rejected with `400`.
- **Strict request & resource caps:** 8 KiB maximum HTTP request head (`414`/`431`), 128 concurrent connections, isolated API/count/export worker pools, slow-client byte-rate floor on CSV exports, and `<= 1,000,000` export rows.
- **Host header & DNS-rebinding defense:** Only `localhost`, IPv4 address literals, `[::1]` (with valid port `1..65535`, no leading zeros), or hostnames explicitly listed via `--allow-host` are accepted (`403` otherwise). `X-Forwarded-Proto: https` is honored for TileJSON URLs only when `Host` matches an explicit `--allow-host` entry.
- **Strict CSP & clickjacking protection:** Embedded UI responses send `Content-Security-Policy` with `default-src 'none'`, `script-src 'self'`, `base-uri 'none'`, `form-action 'none'`, and `frame-ancestors 'none'` by default. Opt-in iframe embedding (`--allow-frame-origin ORIGIN`) validates strict CSP3 `http(s)://host[:port]` syntax and rejects duplicate flags at startup (`exit 2`).
- **Fail-closed storage integrity:** Every `.gpt2` header, directory, superblock, pyramid blob, and Wavelet Matrix chunk, and every piece of the points by time, of their seconds, of their values and of their tracks is protected by CRC-32 (verified whenever read from disk). Every `.gpt2` tile, box-query, and export request checks `fstat()` (`dev`/`ino`/`size`/`mtime`/`ctime`); on-disk mutation or CRC failure permanently latches the dataset fail-closed (`500` + `Cache-Control: no-store`, `/healthz` `503`), purging its checked-data block cache entries. (`/api/datasets` and `/api/datasets/{id}` go on describing such a dataset as it was when it was opened. Its TileJSON is a `500`, too.)
- **Library, Python and DuckDB:** The library, the DuckDB extension and the questions of a Python dataset read the files that you name, write none, and open no port. Python's `from_…()` functions and `zones.write()` write a file where you say, or in a temporary folder, and `serve()` and `show()` start the program on a port of this computer. DuckDB's settings `enable_external_access`, `allowed_directories` and `file_search_path` don't reach into an extension: whoever may write SQL can ask every `.gpt2` and `.gpsm` that the process can read.
- **Maps on a web host (`tools/site.py`):** The reader is the same C code as WebAssembly, in a worker of the visitor's browser: it can reach nothing that a web page can't. Every piece of data must fit the CRC-32s in the sidecar, and the sidecar's own numbers are checked for sense and fuzzed. Some things can't be seen in parts of a file: whether the indexes, the counts stored for the small zoom levels, the sums stored for blocks of values, the histogram of all points and the first and last time are those of the points ([FORMAT.md](docs/FORMAT.md) section 7.6 has the list). `gpstiles verify` checks whole files, and `tools/site.py` runs it before it writes a sidecar. CRC-32s find damage, not forgery: whoever can change the files on your host can change the map. The pages bring their own Content-Security-Policy. Only your host itself can forbid that others show the page in a frame (`frame-ancestors`). `?url=` opens data of other hosts in your page, which then names that host. Cookies go to the page's own host only.
- **Continuous memory-safety testing:** Compiled with `-Wall -Wextra -Wpedantic -Wshadow -Wconversion -Werror`, hardened Linux PIE + full RELRO (`-fPIE -pie -Wl,-z,relro,-z,now`), verified on every commit under ASan, UBSan, LSan, TSan, 5-second libFuzzer smoke checks across all 9 targets (plus 24+ CPU-hour soak runs via `tools/fuzz.sh`), and Nth-syscall fault injection.

## Reporting a Vulnerability

Please do **not** open a public GitHub issue for suspected security vulnerabilities (memory safety bugs, HTTP smuggling, sandbox/path traversal, DoS bypasses, or parser crashes).

Instead, use GitHub's private Security Advisory flow ("Report a vulnerability" under the repository's **Security** tab) with:
- A minimal reproducer (input file, HTTP request bytes, or CLI flags),
- Affected `gpstiles --version` and OS/architecture,
- Impact assessment.

We aim to acknowledge reports within 48 hours and publish a verified fix with regression tests and a new fuzz corpus seed.
