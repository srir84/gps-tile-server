# Step 45: Maps straight from object storage

## Summary

| | |
|---|---|
| **Built** | A map that needs no server of ours. `python3 tools/site.py site/ ships.gpsm` makes a folder for any web host or object storage. The visitor's browser fetches the few parts of the data that an answer needs, checks each part, and computes the same exact numbers as `gpstiles serve` |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing. A public example on a real host needs the developer's word and account |
| **Date** | 2026-12-23 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: GPT 6.2 Astra, GPT 6.3 Astra, Claude Fable 5.2, Claude Opus 5.5, Claude Opus 5.6 |

## Design

DESIGN [§9.7](../DESIGN.md) has the picture and the tables. In short:

| Problem | Answer |
|---|---|
| The C code reads a file and expects the bytes at once. In a browser they come later, and threads that wait need special headers from the web host | No waiting. A piece that isn't here is noted, something that could stand there takes its place, and the question runs on to its end. The result is thrown away, all noted pieces are fetched at once, and the question is asked again. The answer comes from a run in which every piece was real and had passed its CRC-32 |
| The index of a billion points has 17 MB | `tools/site.py` cuts it into pages in a file of its own beside the data (`.gpri`, the "sidecar", FORMAT [§7](../FORMAT.md)): of about 4 KiB, larger ones for large data. Its first 128 KiB open the dataset, in one round trip |
| Somebody has only a `.gpt2` or `.gpsm` on the web, without a sidecar | It opens, too: the reader then fetches the indexes themselves, up to 64 MB, in at most four round trips |
| Web hosts fail, and somebody uploads new data while a page is open | Every byte is checked against a CRC-32 that hangs on the sidecar's own. A wrong piece is named and fetched again; if it stays wrong, the dataset is opened anew. An answer never mixes two versions |
| Counting a view exactly at its edges needs many blocks | A view consists of whole pixels, so the pixels of the tiles that it shows anyway are counted. A box that somebody draws is counted at its exact edges, as everywhere |

- **The program has hardly grown**: its file has the same size as before on macOS (487,864 bytes) and x86-64 Linux (485,872), and 528 bytes more on ARM64 (455,704). The places where a piece may be missing exist only in the browser reader. Exports of a window of time are much faster in the program, too, because the browser reader showed that they were slow: [the numbers](#exports-before-and-after).
- **Nothing special is asked of the host**: no `Cross-Origin-*` headers, no server code, only HTTP `Range`. Tried on nginx, Caddy and an S3 store.

## Files changed

| File | Change | Why |
|---|---|---|
| `tools/site.py` | added | makes the folder and the sidecars, after `gpstiles verify` has checked all of the data |
| `src/remote.h`, `wasm/{remote.c,remote_set.h}` | added | what is here, what is missing, and pages of the index |
| `src/{gpt2,wm,manifest,area}.c` | changed | the places where a piece may be missing, compiled for the browser only; exports that read no more than they need, everywhere |
| `wasm/{pixels.c,pixels.h}` | added | counts of views from tiles |
| `wasm/{remote.js,worker.js,index.html,sw.js,gpsw.c,io_*}` | added, changed | fetching, storing, asking again; a page that lies in any folder and opens `site.json` or `?url=` |
| `www/app.js` | changed | the timeline of remote data shows all points; "Copy API" isn't offered where nobody else could use the address |
| `docs/FORMAT.md`, `tools/{format_ref,gen_golden_format}.py`, `tests/golden/format/` | changed | the sidecar's format, its independent reader, 94 example files |
| `tests/wasm/{remote_host.h,remote_test.c,range_server.py,ask.mjs}`, `tests/fuzz/fuzz_sidecar.c`, `tests/fuzz/corpus/sidecar/`, `tests/e2e/test_remote.py`, `tests/validate/{online.py,step-45.sh}` | added, changed | tests below |
| `Makefile`, `tools/fuzz.sh`, `tests/validate/step-29.sh` | changed | the browser reader's C code is compiled and tried in `make check`, plain and under each sanitizer; an eighth fuzz target |
| `tests/e2e/test_wasm_sources.py` | removed | it compiled the browser reader's sources to see that they fit; the Makefile does that now in every mode, and runs them |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `tests/wasm/remote_test.c`, run by `test_remote.py` | The browser reader's C code against a simulated server: a byte can be read only after it was asked for and has come, and is garbage before. Random questions to six datasets, each with large and with tiny pages: the same answers as from the file. With wrong bytes in what comes, the reader has to name exactly those pieces. All that a question needs comes in fewer than 3 waves on average, with tiny pages in fewer than 4 | an answer from made-up data, damage that nobody notices, one more round trip for each level of an index, what a question that was given up left behind |
| `test_remote.py`: golden sidecars | 94 sidecars, 85 of them wrong in one way, one for each rule, for the independent reader of FORMAT.md, and 93 of them for the browser reader | a sidecar that breaks a rule and is opened all the same |
| `test_remote.py`: other data | sidecars beside data that they weren't made from | an answer about data that aren't there any more |
| `test_wm.c`: the window up to the last bucket | how many pieces a count reads for "the last days" | looking for an end that can't be there |
| `test_remote.py`: the folder | which files are in it, twice the same; what is refused, and that nothing is left behind then | a dataset that the page can't find, a sidecar for damaged data |
| `fuzz_sidecar.c` | sidecars and files with random changes, parts of other sizes, and repaired checksums: where a sidecar belongs to its file, the answers have to be the file's own | a crash or a wrong answer from a file that somebody made on purpose |
| `step-45.sh` | 2,000 random questions while every tenth answer of the web server is a wrong one, in 19 ways, and the browser's store loses, spoils and refuses pieces · other data from one moment to the next, one file at a time · damage that stays · no sidecar, no sizes, no `Range` · little memory, little traffic allowed · datasets closed and opened while they are asked · speed over 40 ms and 50 Mbit/s · Chrome: first and second visit, exports, two tabs, a login, data on another host, slow and failing hosts, names that are taken | anything between the browser's network and its page |

```text
make check     unit 157 passed 0 failed · fuzz-replay 380 inputs across 7 targets passed · 29 sidecars passed
               fault-inject 13459 sweeps (14414 faults injected) — 100% exact or clean error · e2e 290 passed 0 failed 0 skipped
make sanitize  the same: unit 157, fuzz-replay 380, 29 sidecars, fault-inject 13459 sweeps, e2e 286 passed 0 failed 4 skipped, no report
make tsan      the same: unit 157, fuzz-replay 380, 29 sidecars, fault-inject 13459 sweeps, e2e 287 passed 0 failed 3 skipped, no report
               (skipped: what loads the library into another program, which a sanitizer's library can't do; they pass without one)
contract.c     160,070 checks passed, 0 failed (macOS)
Linux arm64    unit, fault-inject, fuzz-replay, sidecars, contract and test_remote.py with GCC 13.3 and clang 18.1, plain, ASan+UBSan and TSan:
               all pass, no report
FORMAT.md      228 of 228 golden files judged rightly by the independent Python reader; the browser reader's own test passes
DuckDB         24 tests, 0 failed: 1.2.2, 1.4.4, 2.0.1
fuzzing        24.1 CPU-hours on these sources: 1,375,385,221 inputs, no finding (tools/fuzz.sh soak 24.0)
```

## Review

Round 1: GPT 6.2 Astra (the C code, twice with different questions), GPT 6.3 Astra (requests, storage, replaced data), Claude Fable 5.2 (browser code, page) and Claude Opus 5.5 (format, `site.py`, documents), each alone and read-only. Round 2, on the corrected code: GPT 6.2 Astra (C), GPT 6.3 Astra (browser code), Claude Fable 5.2 (page, service worker, `site.py`) and Claude Opus 5.6 (format, words, tests). GPT 6.3 was stopped by its provider's filter in the middle, twice, after five findings. So GPT 6.2 read the browser code once more to its end, with the corrections of round 2 in it, and Claude Opus 5.5 the C code that had changed. What was corrected after that has tests, but no further reader.

| Round · reviewer | Finding | What happened |
|---|---|---|
| 1 · GPT 6.2, Opus 5.5 | High: a sidecar that lies beside other or newer data was used, and gave wrong counts | the reader fetches the data's first 512 bytes. If the sidecar wasn't made from them, it is as if there were none |
| 1 · GPT 6.2 | High: a histogram of all points with another total than the data was handed on | its sums are checked |
| 1 · GPT 6.2 | High: numbers in a sidecar that wrap around in 32 bits, two tiles that name the same pixels, tables that overlap | refused, with an example file for each |
| 1 · GPT 6.2 | High: a file whose index contradicts its points, with right checksums, gives an empty tile where `gpstiles serve` refuses the file | stays: parts of a file can't show it. `gpstiles verify`, which `site.py` runs, finds it. Said in SECURITY.md and FORMAT §7.5 |
| 1 · GPT 6.2 | Medium: made-up times later than the last one; a time index in the sidecar of a file without times | cut; refused |
| 1 · GPT 6.2 | Medium: the simulated server let a reader pass that names too much as damaged, never ends, or mixes two open datasets | it demands exactly the piece that is wrong, gives up fewer questions, and has several datasets open at once |
| 1 · GPT 6.3 | High: a server that stops in the middle of an answer kept the question for ever, and with it all memory | 20 seconds without a byte, then the next try; one limit for the memory of all questions together |
| 1 · GPT 6.3, Opus 5.5 | High: `site.py` could write a sidecar of two versions if the data changed while it ran | the files are looked at before and after, by content |
| 1 · GPT 6.3 | High: the page could show tiles, or places in a list, from two versions at once | it asks again until all are from one |
| 1 · GPT 6.3, Fable | Medium: from a server without `Range`, 16 small pieces fetched the file 16 times | fetched once, for all |
| 1 · GPT 6.3 | Medium: one wrong piece of 4 KB threw 33 MB away; four reports of it in one run used up its repairs | the C code names exactly the piece, once a run |
| 1 · GPT 6.3 | Medium: a file that is gone (404) didn't make the reader look for new data | the dataset is opened again |
| 1 · Fable | High: pieces from one server could be used for the data of another one: the browser's store had no host in its keys | the whole address is in them |
| 1 · Fable | High: a link with `?url=` deleted a dataset of the same name that the visitor kept in the browser | each gets its own name |
| 1 · Fable | Medium: a site in a folder called `tiles` got the reader's answers for its own files | only the map of this folder is answered |
| 1 · Fable | Medium: a stored piece that can't be read made its place fail for good; a full store never made room | fetched instead, and forgotten; the older half goes |
| 1 · Fable | Medium: opening without a sidecar could fetch 1 GB, four times | 64 MB, like every question, then a message that names `site.py` |
| 1 · Fable | Low: an error that the next tile wiped off the page, `%` in addresses, requests lost when a new service worker takes over, and eight more | corrected, but for two: a clicked export can't be stopped (at most 64 MB), and several tabs together may keep more than 256 MB for a while |
| 1 · Opus 5.5 | Medium: fingerprint and histogram were not specified, some rules were unclear, and nothing said what to do with a newer version | FORMAT §4.7, §7.3 to §7.5 |
| 1 · Opus 5.5 | Medium: files called `week #1.gpt2`; a folder that is made again, or half | escaped; what is left from earlier runs is named, and nothing half-made stays |
| 1 · Opus 5.5 | Medium: no example had two pages in one level of the time index | 15 more examples |
| 1 · Opus 5.5 | Medium: the README promised more than web hosts give | the table "The host needs" |
| 2 · GPT 6.2 | Medium: a question that waits for a server's data kept a file on the visitor's disk from being opened | each starts afresh |
| 2 · GPT 6.2 | Medium: without a sidecar, a wrong piece of an index wasn't named, so it came from the browser's store again each time | named |
| 2 · GPT 6.2 | Medium: a file cut off after its header was opened as if it were whole | the server's size is compared |
| 2 · GPT 6.3 | High: a dataset that was closed and another one opened under its name: a waiting count came back with the other one's number | "this dataset was closed" |
| 2 · GPT 6.3 | High: when a server stopped sending parts, a stored piece was read again without end | whole files take the store's place |
| 2 · GPT 6.3 | High: a request without an answer never ran out of time while other requests to the same server got theirs | only requests that were sent with it, or before, count for it |
| 2 · GPT 6.3 | Medium: the memory limit was looked at before requests were joined | what they bring along is counted |
| 2 · Fable | High: one slow address in `?url=` kept the whole page from opening, with its own data | after 3 seconds the page shows what is open |
| 2 · Fable | Medium: a tile that comes after the map was moved can be of newer data than its neighbors | stays, for a moment: DESIGN says so. No frame of the slider mixes versions |
| 2 · Fable | Medium: `site.py --index-only` with several files could write an old index beside new data; an interrupted run left an empty list of datasets | each is checked again right before it is written, and gets its name last |
| 2 · Fable | Medium: other pages of the site with `?tab=` in their address got the reader's answers | only `map.html` |
| 2 · Fable | Medium: an export that failed took the map's place | it has its own frame, and the page says what went wrong |
| 2 · Fable | Low: links to the metrics, folders called `api/datasets`, questions that went on after a reload, files of earlier runs that would be uploaded, file rights, symbolic links, and five more | corrected |
| 2 · Opus 5.6 | Medium: with 55 files or more, a sidecar had hundreds of MB however small the data were | pages grow only as far as that helps |
| 2 · Opus 5.6 | Medium: nine wrong readers that pass the tests: one that never uses a sidecar, one that never gives up, a store that never deletes, … | a check for each |
| 2 · Opus 5.6 | Low: the independent reader of the format was weaker than the C code; five passages in the documents promised too much | the same rules in both; corrected |
| after round 2 · GPT 6.2 | High: of two files with one name, a shared link could mean the other one on the next visit | the address names them in the order in which they were opened |
| after round 2 · GPT 6.2 | High: a file that is still being copied into the browser, and one from a server, could get the same name | names are taken from the start |
| after round 2 · GPT 6.2 | High: the first request of an opening got more time with each later opening; a list of data (`site.json`) that never ends blocked `?url=` | each opening counts for itself; 20 seconds |
| after round 2 · GPT 6.2 | Medium: on a fast server the list of datasets from the start replaced the newer one, and hid the map | the newest list counts |
| after round 2 · GPT 6.2 | Medium: servers that don't say how long a file is; a download that others wait for ended with the question that had begun it; two whole files together over 64 MB; questions that couldn't be given up any more after 1,000 newer ones | all four |
| after round 2 · GPT 6.2 | Medium: pieces that overlap count twice for the limit of 64 MB; memory is estimated | stays. Measured: overlaps are 0.5 % of the bytes. The memory limit is a soft one |
| after round 2 · Opus 5.5 | Low: a window up to the end of the data had its end looked for in every level of the time index, though nothing is later | only its start. The last days of the ships take 130 requests instead of 190 |
| after round 2 · our own runs | Medium: 26 of 2,000 questions got an error while the store lost pieces: a piece was forgotten in one of its two lists only | both |
| after round 2 · our own runs | Medium: an export read each row's time to the last bit, in the server too, even if it shows none, and began with 65,536 points for 20 rows | only as far as the window needs it, and as many points as rows |
| after round 2 · our own runs | Medium: with hundreds of requests at once, connections failed; the browser reader's cache had never been switched on | at most 100; 64 MiB |
| after round 2 · our own runs | Medium: 12 of 78 planted bugs passed all tests: each part was tried, but not the case where it matters. Room for less than one question, for example, says nothing about how many questions share the room; and a store gone bad and a server without `Range` were never tried together | a sharper test for each of them. One wasn't a bug, but the better way: blocks from a server now go into the cache, too, and polygons asked again are answered 2.6 times faster |
| after round 2 · our own runs | Medium: the reader refuses a sidecar for 80 reasons. We took them out one at a time, and for 52 no test noticed: another check caught the same example, or there was none | 38 more examples, so that each reason has its own; eight checks that could never matter are gone. The fuzzer can now change the size of a sidecar's parts, and finds a missing check in seconds that it didn't find in a minute |

## Proof the tests catch bugs

80 bugs, one at a time, in copies of the tree: each one is caught now. The first run of the list missed twelve of 78. Two of those did no harm, and others took their place. For the other ten the tests looked at the right part, but not at the case where it matters.

<details><summary>All 80 and the test that caught each</summary>

| Deliberate break (in a scratch copy) | Test that failed |
|---|---|
| What a question that was given up left behind gets into the next answer | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| A chunk of the time index isn't checked | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| A page of the sidecar isn't checked | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| One more round trip for every level of the time index | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| Tiles with made-up pixels are kept | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| A tile of a shorter time is taken for this one | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| The pixels of a closed dataset are those of the next one | the fuzz corpus of `fuzz_sidecar.c` |
| A sidecar of other data is taken | `test_remote.py`: `test_golden_sidecars` |
| A view lacks its tiles' last column of pixels | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| A page of the time index that doesn't add up is taken | `test_remote.py`: `test_golden_sidecars` |
| A page's first key is looked for one page too early | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| One piece is asked for at a time | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| The reader refuses a large export of a polygon that the server gives | `step-45.sh`, the answers |
| The time index of the sidecar counts one 1-bit too many | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| A map behind a login gets no cookies | `step-45.sh`, Chrome |
| What failed isn't asked for again | `step-45.sh`, the answers |
| A piece that was wrong comes from the store again | `step-45.sh`, the answers |
| Pieces go while another question needs them | `step-45.sh`, the answers |
| The store grows without a limit | `step-45.sh`, the answers |
| One question may fetch without a limit | `step-45.sh`, the answers |
| A whole file is taken for the part that was asked for | `step-45.sh`, the answers |
| A box's histogram is that of all points | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| Replaced data are never opened again | `step-45.sh`, the answers |
| What nobody waits for any more is fetched all the same | `step-45.sh`, Chrome |
| A click on an export leaves the page's folder | `step-45.sh`, Chrome |
| A click on an export doesn't say which tab it is in | `step-45.sh`, Chrome |
| What waits for its turn isn't counted | `step-45.sh`, the answers |
| A question that waits for its data to be opened again keeps the room | `step-45.sh`, the answers |
| Questions that wait for room aren't woken | `step-45.sh`, the answers |
| The page shows two versions of the data side by side | `test_manifest.py`: `test_the_page_shows_nothing_of_two_versions_at_once` |
| A tab answers for other pages of the web site | `step-45.sh`, Chrome |
| The sidecar of older data is used | `test_remote.py`: `test_a_sidecar_of_other_data` |
| A file that is gone is no reason to look for new data | `step-45.sh`, the answers |
| Where only whole files are sent, each may have 64 MB | `step-45.sh`, the answers |
| A wrong piece ends the opening of a dataset | `step-45.sh`, the answers |
| The files of a dataset without a sidecar are opened one after the other | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| Made-up data are judged while a file is opened | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| A dataset is handed out although some of its index is made up | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| An answer may be longer than what was asked for | `step-45.sh`, the answers |
| The server's word about which part it sends isn't heard | `step-45.sh`, the answers |
| A server that says nothing is waited for for ever | `step-45.sh`, the answers |
| What came before a connection broke is thrown away | `step-45.sh`, the answers |
| A slow answer is given up although the reader still reads | `step-45.sh`, Chrome |
| A made-up piece of the time index gets into the cache, for counts | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| A made-up piece of the time index gets into the cache, for times | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| The browser reader works without its cache | `step-45.sh`, the answers |
| Hundreds of requests at the same time | `step-45.sh`, the answers |
| Requests that wait for their turn count as silent | `step-45.sh`, the answers |
| A request without an answer is waited for as long as others get theirs | `step-45.sh`, the answers |
| A wrong piece of an earlier visit stays in a file that came as a whole | `step-45.sh`, the answers |
| A whole file is fetched once for each request | `step-45.sh`, the answers |
| A piece that was counted again meanwhile stays in one of the store's lists | `step-45.sh`, the answers |
| What one server sent is taken for another one's | `step-45.sh`, the answers |
| Times are read to the end for an export that shows none, from several files | `step-45.sh`, the answers |
| What an earlier question left behind keeps a file on the user's disk from being opened | `test_remote.py`: `test_a_server_gives_the_same_answers_as_the_disk` |
| A sidecar gets its name before the data are there | `test_remote.py`: `test_site_folder` |
| A web server may not read what site.py writes | `test_remote.py`: `test_site_folder` |
| One slow address keeps all others from being shown | `step-45.sh`, Chrome |
| An export that fails takes the map's place | `step-45.sh`, Chrome |
| A site in a folder called api/datasets gets the reader's answers for its own files | `step-45.sh`, Chrome |
| Another page of the site is taken for ours | `step-45.sh`, Chrome |
| The place in the address is forgotten when its dataset comes late | `step-45.sh`, Chrome |
| A sidecar for data of another size is taken | `test_remote.py`: `test_golden_sidecars` |
| What joined requests bring along isn't counted | `step-45.sh`, the answers |
| The store keeps pieces that lie within others | `step-45.sh`, the answers |
| Of two files with one name, a link means the other one | `step-45.sh`, Chrome |
| A file that is being copied and another one get the same name | `step-45.sh`, Chrome |
| An opening without an answer waits as long as others are opened | `step-45.sh`, the answers |
| The list of datasets from the start replaces the newer one | `step-45.sh`, Chrome |
| A short first answer is taken for the whole file | `step-45.sh`, the answers |
| A connection that breaks is taken for the file's end | `step-45.sh`, the answers |
| Two files that are sent as a whole pass the limit together | `step-45.sh`, the answers |
| A download that others wait for ends with the question that began it | `step-45.sh`, the answers |
| The map is loaded again and again when a dataset came late | `step-45.sh`, Chrome |
| Who asks second for an address that can't be opened hears nothing of it | `step-45.sh`, the answers |
| In a folder called parts the store doesn't find what it keeps | `step-45.sh`, the answers |
| A question can't be given up any more after a thousand newer ones | `step-45.sh`, the answers |
| The end of the last seven days is looked for in every level | `test_wm.c`: `wm_window_up_to_the_last_bucket_has_one_border` |
| Times are read to the end for an export that shows none, from one file | `step-45.sh`, the answers |
| Blocks from a server aren't kept in the cache | `step-45.sh`, the answers |

</details>

The browser reader refuses a sidecar, or a page of one, in 74 places. With each of them taken out in turn, a test fails: 71 times `test_golden_sidecars`, twice `test_sidecar_sizes`, once `test_a_server_gives_the_same_answers_as_the_disk`. Before the last examples were added, 52 of 78 went unnoticed.

<details><summary>All 74</summary>

header shorter than 512 · magic · header CRC · version · kind · reserved 60 · reserved 160 · section name · section place · section begins after the end · section longer than the file · four sections · sections fill the file · root at most 4 MiB · page at most 1 MiB · no entries, no pages · empty table's place · not all of the root given · manifest CRC · root CRC · histogram CRC · no room for the first header · another file's header · room for the files' records · number of files · reserved in the root · room for a file's header · directory's table · tiles' table · time index's table · time pages without times · root has a record for each page · pages fill PAGE (sum) · pages fill PAGE (order) · histogram's size · histogram has all points · histogram: more than all · histogram of 64 · histogram of 128 · histogram of 256 · directory: number of pages · tiles: number of pages · directory without pages · tiles without pages · directory's pages in order · tiles: first page starts at 0 · tiles' pages in order · dir page: starts with its key · dir page: first block at 512 · dir page: ends before the pyramid · dir page: last key · dir page: smallest block · dir page: largest block · dir page: keys in order · dir page: fits its neighbours · tile page: starts with its key · tile page: last key · tile page: each record · tile page: first blob ends at the directory · tile page: blobs in order · tile page: fits the next one · time pages of nothing · time pages of 64s · time pages of at most 65,536 · time pages for whole levels · time index: number of pages · time pages: more than all bits · time pages: a level starts at 0 · time page: more than a chunk's bits · time page: adds up · first fingerprint · second fingerprint · the data's size · the data's points

</details>

The fuzzer finds each of five planted bugs within 3 seconds: a page that isn't checked, a file's header beyond the sidecar's root, a missing piece that isn't counted, a place looked for one page too early, and a table with fewer pages than the file needs.

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-45.sh` | `step 45: PASSED` | `step 45: PASSED` in 2:55 · with the 1.2 billion ships (`STEP45_SITE=…/ais.gpsm`) in 4:02 · without any downloaded data, as on GitHub, in 2:00 |
| `make && make wasm`, `python3 tools/site.py /tmp/site data/build/tdrive-timed.gpt2 --serve 8765`, and open `http://127.0.0.1:8765/` | the map of Beijing's taxis; the bar at the top says how much was fetched | 28 tiles, 9,850,354 points in view, "Fetched 2.2 MB of 57.7 MB"; on the second visit 125 kB. Three times the same, no error in the browser's log |

### What visitors wait for

A simulated line of 40 ms per round trip and 50 Mbit/s, on the developer's Mac (M3 Max). Nothing has been fetched before, unless it says so.

| | 1.2 billion ship positions: 22 weekly files and a rollup, 7.8 GB | 10 million taxi positions: one file, 58 MB |
|---|---:|---:|
| Chrome, first visit, until the last tile is drawn | 1,031 ms · 2.9 MB | 884 ms · 2.2 MB |
| Chrome, second visit | 201 ms · 0.2 MB | 173 ms · 0.1 MB |
| 24 to 35 tiles with their count, hotspots and histogram, all time | 440 to 568 ms | 308 to 807 ms |
| The same in a window of time, a city | 0.9 to 2.7 s · 3 to 14 MB | 0.7 to 1.5 s · 3 to 7 MB |
| The same, the whole US | 7.5 s · 44 MB | |
| 100 exact counts of a place in a window of time: half within, 95 within, the slowest | 247 · 782 · 2,167 ms | 128 · 901 · 1,496 ms |
| The same with at most six connections, as over HTTP/1.1 | 413 · 952 · 2,560 ms | |
| Export of 10 minutes in a city, with times | 294 rows: 0.9 s | 1,000 rows: 2.5 s |
| Export of a million rows, without and with times | 4.2 s and 20.7 s | 2.5 s and 9.3 s |

#### Exports before and after

Medians of 5 to 15 starts of `gpstiles serve`, with the file in the system's memory and nothing in the program's cache. The rows are the same:

| Export with times, from the program itself | Rows | Before | Now |
|---|---:|---:|---:|
| Ships in one file, New York's harbor, 10 minutes | 294 | 1,006 ms | 11 ms |
| the same, 1 day | 20,000 | 4,796 ms | 36 ms |
| Ships in 22 weekly files, 10 minutes | 294 | 10 ms | 2 ms |
| T-Drive, Beijing, 10 minutes | 1,000 | 147 ms | 13 ms |
| T-Drive, everything | 1,000,000 | 685 ms | 688 ms |

In the browser, over the slow line: T-Drive's 10 minutes 17.8 s before, 2.5 s now; a day of the harbor 6.0 s and 1.2 s; a million rows with times 23.3 s and 9.3 s.

| The plan's goals | Reached? |
|---|---|
| Opening and a first view with at most 3 requests and 1 MiB | 1 MiB: yes for a view of the whole world, 0.25 MB for the 1.2 billion ships. The page itself opens closer, with 35 tiles: 2.9 MB. 3 requests: no, 2 side by side for opening and then 6 side by side for the first tiles. That is two round trips. Joining the six would fetch more and win nothing |
| 95 of 100 counts of a place in a window of time within 1 s, at 40 ms and 50 Mbit/s | yes: 782 ms for the ships, 901 ms for T-Drive |
| 2,000 of 2,000 questions right while the server answers with 200, 412, 416 or broken-off parts | yes: it breaks in 19 ways, and never was there a wrong answer. In the last run 1,999 of the 2,000 were right at once. One question got an error first, because the server had said three times in a row that the file had changed; asked again, it was right, too |
| WebAssembly of at most 400 KiB | yes: 282,534 bytes, 276 KiB |
| Nothing added to the native program | almost. The reader isn't in it, but exports have become faster, which took 0.5 to 0.9 KiB of code: "Decisions" |

## Deploy (after approval)

Not deployed, nothing published or uploaded.

## Who did what

| Agent | Did |
|---|---|
| srir84 with AI coding agents | design, code, tests, measurements, this report |
| GPT 6.2 Astra, GPT 6.3 Astra, Claude Fable 5.2, Claude Opus 5.5, Claude Opus 5.6 | reviews |

## Decisions

- **No ETags, no `If-Match`.** The plan had them for noticing replaced data. But some hosts and most CDNs change or drop them, they can say nothing about damage on the way, and each byte has a CRC-32 anyway. So the page works on hosts that have none, and replaced data are noticed by their content.
- **An own store in the browser** (Cache Storage, 256 MB), neither the browser's HTTP cache nor its file system (OPFS). Chrome's HTTP cache fetched the same part two or three times when several were asked for at once.
- **The page's timeline shows all points** for data on a web host. The histogram of each new view would be a lot to fetch. A box that somebody draws has its own, exact one.
- **At most 64 MB for one question.** Then the page says so instead of loading for minutes. Weekly or monthly files with a rollup stay far below that.
- **"Export CSV" downloads what the browser itself computes.** So the link names the tab whose data it means, and works in any folder.
- **Exports read less, in the program too.** Over a slow line it showed that an export read every row's time to the last bit even if the rows show no times, and that it began with 65,536 points for 20 rows. Now times are read as far as the window needs them, and an export begins with as many points as rows are wanted. [The numbers](#exports-before-and-after).
- **"The last seven days" have no end to look for.** No point is later than the last one, so such a window has one border, not two. That saves the browser reader a quarter to a third of its requests; in the program there is nothing to measure, as it has these pieces in memory.
- **Earlier faults, found here:** since step 36 the browser reader ran without the cache that the program has: it had never been switched on. It has 64 MiB now, for files from the disk as well (an export of a million rows with times takes a third of the time). And since step 42 it refused two of 800 polygon exports that the server gave: without a cache it counted the same blocks again each time it read them. The limit that counts bytes is off there now; the other limits hold as before.
- **The first rows of a whole large dataset *with their times* are slow** from a web server. Each row's time costs one 4 KiB piece for each level of the time index: 20 rows of all the ships take some 3,600 requests. A window of time or a small place makes it quick, and so does leaving the times out. A table of times beside the points would mend it, and would make every file larger.
- **For later:** the page and `site.py` as a package of a release, so that nobody needs Emscripten or Docker.

## Not verified

- No real cloud host. The page was tried on nginx, Caddy and an S3 store (SeaweedFS) on the developer's Mac, not on Amazon S3, Cloudflare R2 or GitHub Pages.
- Safari and Firefox: their engines (WebKit 27.2, Firefox 162) were tried on macOS through Playwright. Not Safari itself, and no phone.
- The speeds are from one Mac, with the server, the simulated line and the browser on the same machine.
- **`tests/validate/step-29.sh` is red.** `gpstiles verify` takes 16 to 17 MB of memory for T-Drive's file, and the script allows 8. This came with step 43 (7 MB before), and nobody noticed, because since step 40 only the script's fuzzing part had been run. What `verify` finds is right; it only needs more memory. The next step corrects it, since any change of the sources needs its own 24 hours of fuzzing. In a copy with that one limit raised, the rest of the script passes.
- Nobody else has read what was changed after the last review: the fixes that the table names under "after round 2". They have tests.
- A sidecar that was made to lie, with right checksums, can't crash the reader (it is fuzzed), but it can lead to wrong answers. Whoever can write the sidecar can write the data, too.
