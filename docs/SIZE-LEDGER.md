# Binary-Size Ledger (`gpstiles` `<= 512 KiB` Stripped Budget)

Hard invariant: the stripped `gpstiles` release binary must remain **`<= 524,288 B` (`512 KiB`)** on all three shipping platforms (`macos-arm64`, `linux-x86_64`, `linux-arm64`), enforced in CI by [`tools/size-gate.sh`](../tools/size-gate.sh) and [`tools/release.sh`](../tools/release.sh).

## Pinned Linux Release Containers (`manylinux_2_28`, `GLIBC <= 2.28`)

| Target | Digest-pinned container | Toolchain / glibc |
|---|---|---|
| `linux-x86_64` | `quay.io/pypa/manylinux_2_28_x86_64@sha256:70ef1f19865cfe172f19bc340a8937d119f29a00822803ae3f1880a6e5ae4de7` | GCC 14.2.1, GNU ld 2.41, glibc 2.28 |
| `linux-arm64` | `quay.io/pypa/manylinux_2_28_aarch64@sha256:1f465d74b21124b939ef162897c89b92d97d287e3e82480618edd5a9ae5126a6` | GCC 14.2.1, GNU ld 2.41, glibc 2.28 |
| `macos-arm64` | GitHub `macos-15` / Apple Clang (`-mmacosx-version-min=13.0`) | Apple Clang, `libSystem` + `libz` only |

## Measured Ledger

| Milestone | `linux-x86_64` | `linux-arm64` | `macos-arm64` | ARM64 64 KiB `ceiling_gap` | Notes |
|---|---:|---:|---:|---:|---|
| `v2.3.0` (`88bd7e0`, Ubuntu 24.04) | `473,384 B` | `460,864 B` | `447,176 B` | `27,772 B` | Historical pre-`manylinux_2_28` baseline (`GLIBC <= 2.39`) |
| **Step 31 (`manylinux_2_28` + HTML zlib + Linux PIE/RELRO)** | **`432,720 B`** (`+91,568 B` free) | **`395,856 B`** (`+128,432 B` free) | **`447,240 B`** (`+77,048 B` free) | **`74,008 B`** (`next_step=8,472 B`, 2 `LOAD`s `Align=0x10000`) | Compresses `www/index.html` (`12,155 B -> 3,761 B`), hardens Linux release binaries (`-fPIE -pie -Wl,-z,relro,-z,now`), strips unused C++ `.eh_frame` unwind tables from stripped C11 release builds, matches Ubuntu 24.04's 2-`LOAD` `0x10000` layout on `arm64` (`-Wl,-z,noseparate-code`), and enforces `GLIBC <= 2.28` + no post-2.35 `DT_RELR` |
| **Step 32 (`FORMAT.md` + `import --raw 16\|24`)** | **`436,816 B`** (`+87,472 B` free) | **`395,856 B`** (`+128,432 B` free) | **`447,304 B`** (`+76,984 B` free) | **`72,008 B`** (`next_step=6,472 B`, 2 `LOAD`s `Align=0x10000`) | Adds `import --raw 16\|24` (64 KiB output-batched stream = **5.0× faster** than CSV on 1M timed rows) + regular-file premature-EOF guard + frozen `docs/FORMAT.md` + 41 golden vectors (`tools/format_ref.py` Python 3.9+ & C). Real code/rodata growth `~2.0 KiB` (crossed one 4 KiB x86_64 page boundary; `+0 B` arm64 file size; `+64 B` macOS) |
| **Step 33 (`.counts` `GPSCNT1` + TileJSON + `--allow-frame-origin`)** | **`440,912 B`** (`+83,376 B` free) | **`461,392 B`** (`+62,896 B` free) | **`447,672 B`** (`+76,616 B` free) | **`62,896 B`** (`next_step=64,584 B`, 2 `LOAD`s `Align=0x10000`) | Adds `GPSCNT1` `.counts` encoder (`counts_wire_decode` dead-stripped `0 B`), TileJSON 3.0.0 (`/api/datasets/{id}/tilejson.json`), opt-in `--allow-frame-origin` CSP embedding, and `server.c` reactor/CSP deduplication. x86_64 delta **`+4,096 B`** (`<= +6,144 B` cap, `+2,048 B` under step ceiling); arm64 stepped one 64 KiB page (`~792 B` past the 395,856 B boundary) leaving `62,896 B` (`61.4 KiB`) headroom |
| **Step 34 (`pip install gpstiles` wheel + MapLibre/deck.gl `examples/`)** | **`440,912 B`** (`+83,376 B` free) | **`461,392 B`** (`+62,896 B` free) | **`447,672 B`** (`+76,616 B` free) | **`62,896 B`** (`next_step=64,584 B`, 2 `LOAD`s `Align=0x10000`) | **`0 B` C growth** (`git diff src/ www/` empty). Platform-tagged wheels (`macosx_13_0_arm64`, `manylinux_2_28_{x86_64,aarch64}`), NumPy/PyArrow/GeoParquet/DuckDB streaming bridge, Jupyter `show()`, MapLibre GL JS 4.7.1 & deck.gl 9.0.34 examples |
| **Step 35 (Monthly-NYC proof + Sans-I/O `ReadBatch`)** | **`445,008 B`** (`+79,280 B` free) | **`461,392 B`** (`+62,896 B` free) | **`464,200 B`** (`+60,088 B` free) | **`61,848 B`** (`next_step=61,848 B`, 2 `LOAD`s `Align=0x10000`) | Adds header-only `src/read_batch.h` (`RB_MAX=8`), WM multi-span `ReadBatch` + epoch-tagged `lvl_pin` + admission guards + opt-in `-DGPSTILES_ENABLE_WILLNEED`, GPT2 sparse span validation, and wasm32 `SIZE_MAX` guards. x86_64 delta **`+4,096 B`** (`<= +5,120 B` cap, `39,992 B` under `v2.4.0` `485,000 B` ceiling); arm64 **`+0 B`**; macOS Mach-O stepped one 16 KiB `__TEXT` page on R1 fixes (`464,200 B`) |
| **Step 36 (Browser-local WASM reader `make wasm`)** | **`445,008 B`** (`+79,280 B` free) | **`461,392 B`** (`+62,896 B` free) | **`464,200 B`** (`+60,088 B` free) | **`61,848 B`** (`next_step=61,848 B`, 2 `LOAD`s `Align=0x10000`) | **`0 B` net native growth across all 3 platforms** (native `build/gpstiles` SHA-256 byte-identical before/after `make wasm`; `wasm/` excluded from default `make` and `tools/embed.sh`). Separate WASM artifact `wasm/dist/gpstiles.wasm` = **`231,040 B`** (`225.6 KiB <= 400 KiB` target, `gpstiles.js` = `9.4 KiB`). Tightened CI `manylinux_2_28-x86_64` cap to exact `445,008 B` |
| **Step 37 (`v3.0.0` exact single-polygon `GET ?poly=`)** | **`461,392 B`** (`+62,896 B` free) | **`461,392 B`** (`+62,896 B` free) | **`464,408 B`** (`+59,880 B` free) | **`46,984 B`** (`next_step=46,984 B`, 2 `LOAD`s `Align=0x10000`) | Exact C11 integer polygon engine (`<= 64` vertices, `ST_Covers` semantics, 9 hard work budgets + HTTP `422`, `0 B` added to `.gpt2`), `conn::poly_buf` side buffer, generation-stamped ctime header verification, and direct open-fd pre-header/post-flush rechecks. x86_64 delta **`+16,384 B`** (exact Step 37 `461,392 B` ceiling, `+62,896 B` under `524,288 B`); arm64 **`+0 B`** file delta (`46,984 B` 64 KiB `ceiling_gap >= 8,192 B`); macOS arm64 **`+208 B`** (`464,408 B`) |
| **Step 38 (`v3.0.0` opt-in disjoint epoch segments + `.gpsm` + `merge`)** | **`477,888 B`** (`+46,400 B` free) | **`461,512 B`** (`+62,776 B` free) | **`517,976 B`** (`+6,312 B` free) | **`14,888 B`** (`next_step=14,888 B`, 2 `LOAD`s `Align=0x10000`) | Opt-in `GPT2_FLAG_EPOCH_SLOT` (`--grid`/`--slot`), `.gpsm` manifest (`GPSMAN1\0`, `K <= 64`, `fcntl(F_SETLKW)` dir lock, stage-then-verify, cross-manifest `gc`), zero-sort M-way `merge --compact` / `merge -o`, live refcounted `dsview` hot-reload (off-reactor retire, `reload_reserved_fds`, `K=64` inline-304 `0.085 ms`), and WASM multi-file `.gpsm` drop (`wasm/dist/gpstiles.wasm` = **`249,826 B`** `<= 400 KiB`). Cold CLI/planner/framing objects (`main`, `server`, `manifest`, `verify`, `tilefile`, `build`, `import`, `area`, `countswire`, `demo`) compiled with `-Os` while all 7 core data-plane kernels (`wm`, `gpt2`, `for64`, `radix`, `render`, `cache`, `geo`) stay at `-O2`. x86_64 delta **`+16,496 B`** (`+3,984 B` under `481,872 B` cap); arm64 `ceiling_gap = 14,888 B >= 8,192 B`; all 3 platforms `<= 524,288 B` (`GLIBC <= 2.28`) |
| **Step 40 (room to grow)** | **`473,592 B`** (`+50,696 B` free) | **`440,832 B`** (`+83,456 B` free) | **`471,320 B`** (`+52,968 B` free) | **`83,292 B`** (no padding in the file) | One context per thread instead of static thread state, shrunk page files, hidden symbols, `-Oz` / `-Os` for rarely used files, and an arm64 layout whose alignment is in memory only, so the file no longer grows in 64 KiB steps. **Room for more code and constants: `46,556 B` (`macos-arm64`), `83,292 B` (`linux-arm64`), `45,542 B` (`linux-x86_64`).** WASM is a separate artifact with its own 400 KiB limit |
| **Step 41 (segments repaired)** | **`481,768 B`** (`+42,520 B` free) | **`449,920 B`** (`+74,368 B` free) | **`471,288 B`** (`+53,000 B` free) | **`74,204 B`** (no padding in the file) | Local start of a segment's time index, statistics from notes in the manifest, optional rollup, faster `verify`, several threads for adding and merging. **Room left: `36,950 B` (`macos-arm64`), `74,204 B` (`linux-arm64`), `37,894 B` (`linux-x86_64`).** On macOS that is `9,606 B` less than after step 40, `1,414 B` over the step's budget; the plan for the later steps still fits |
| **Step 42 (the same features everywhere)** | **`485,872 B`** (`+38,416 B` free) | **`454,168 B`** (`+70,120 B` free) | **`487,864 B`** (`+36,424 B` free) | **`69,956 B`** (no padding in the file) | Polygons in the command and drawn on the page, `snapshot=`, `--basemap`. **Room left: `32,815 B` (`macos-arm64`), `69,956 B` (`linux-arm64`), `33,510 B` (`linux-x86_64`).** That is `4,135 B` to `4,384 B` less than after step 41, within the step's budget. The macOS file grew by a whole 16 KiB page, and `16,133 B` of it are free for the next steps |
| **Step 43 (libgpstiles)** | **`485,872 B`** (`+38,416 B` free) | **`455,176 B`** (`+69,112 B` free) | **`487,864 B`** (`+36,424 B` free) | **`68,948 B`** (no padding in the file) | The engine as a C library, exact quantiles of time, many rows' times at once. The library is a file of its own and not in this table. **Room left: `32,649 B` (`macos-arm64`), `68,948 B` (`linux-arm64`), `33,222 B` (`linux-x86_64`).** That is `166 B` to `1,008 B` less than after step 42, within the step's budget of 2,048 B |
| **Step 44 (Arrow, Python, DuckDB)** | **`485,872 B`** (`+38,416 B` free) | **`455,176 B`** (`+69,112 B` free) | **`487,864 B`** (`+36,424 B` free) | **`68,948 B`** (no padding in the file) | Nothing was added to the program: the room left is the same as after step 43. New files of their own, on `macos-arm64`: the shared library `218,880 B`, the DuckDB extension `218,398 B` |
| **Step 45 (maps from object storage)** | **`485,872 B`** (`+38,416 B` free) | **`455,704 B`** (`+68,584 B` free) | **`487,864 B`** (`+36,424 B` free) | **`68,420 B`** (no padding in the file) | The reader for files on a web server is part of the browser's WebAssembly file and not in this table. The program itself got faster exports. **Room left: `31,791 B` (`macos-arm64`), `68,420 B` (`linux-arm64`), `32,406 B` (`linux-x86_64`).** That is `528 B` to `858 B` less than after step 44, more than the step's budget of 0 B; the plan for the later steps still fits |

## Step Budgets (v2.4.0 & v3.0.0)

| Step | Feature | Allowed Delta Cap |
|---|---|---:|
| **31** | `manylinux_2_28` baseline, `tools/size-gate.sh`, `index.html` compression, README accuracy | Re-baseline (`-40,656 B` x86_64, `-65,000 B` arm64) |
| **32** | Frozen `docs/FORMAT.md` + `import --raw 16\|24` | `<= +1,536 B` |
| **33** | `.counts` tiles (`GPSCNT1`) + TileJSON + `--allow-frame-origin` | `<= +6,144 B` |
| **34** | `pip install gpstiles` wheel (`python/`) + MapLibre/deck.gl `examples/` | `0 B` |
| **35** | Monthly-NYC ABBA proof + `ReadBatch` (`POSIX_FADV_WILLNEED`) | `<= +5,120 B` |
| **36** | Browser-local WASM reader (`make wasm`, separate artifact) | `0 B` net native |
| **37** | **v3.0:** Exact single-polygon `GET ?poly=` | `<= +16,384 B` |
| **38** | **v3.0:** Disjoint epoch segments + `.gpsm` manifest + `merge` (gated on Step 35) | `<= +20,480 B` |
| **39** | Bare-metal Linux NVMe + EBS gp3 + DuckDB/ClickHouse/PostGIS/Polygon benchmarks | `0 B` |

Sum of all future feature caps (Steps 32–38): **`49,664 B` (`48.5 KiB`)**, comfortably inside all three platforms' measured headroom (`89.4 KiB` x86_64, `72.3 KiB` ARM64 64 KiB cliff `ceiling_gap`, `75.2 KiB` macOS arm64). Note: because ARM64 ELF and macOS Mach-O binaries step in `64 KiB` / `16 KiB` alignment quanta, per-step delta caps are tracked primarily on `linux-x86_64` (`4 KiB` alignment) and `size -A` `.text + .rodata + .data.rel.ro` sums, while `<= 524,288 B` and ARM64 `ceiling_gap` are enforced unconditionally on every platform.

## Step budgets of stage 10 (steps 40–51)

Free bytes are not room: parts of the file start on a new page, so one more byte can cost 16 KiB on macOS. Since step 40 the gate ([`tools/size-gate.sh`](../tools/size-gate.sh) `--min-gap plan`) measures **room**: how much code and constants can still be added, wherever they go, before the file passes 524,288 B. Its plan is what the steps still to come may add; each step lowers the plan by its own budget.

| Step | Feature | May add |
|---|---|---:|
| **40** | Room to grow | re-baseline |
| **41** | `.gpsm` repair: local time base, statistics from notes, optional rollup | `<= +8,192 B` |
| **42** | `poly` and `?snapshot=` on every surface, `--basemap` | `<= +6,144 B` |
| **43** | `libgpstiles` (separate artifact), which alone has the exact time quantiles | `<= +2,048 B` |
| **44** | Arrow and DuckDB (separate artifacts) | `0 B` |
| **45** | Reading from object storage (WASM and a packer) | `0 B` |
| **46** | WebGL map page, compressed inside the program | `<= +2,048 B` |
| **47** | Time-first copy (`.gpti`), only if it wins its race | `<= +4,096 B` |
| **48** | Zones: `.gpzone` and `/zonal` | `<= +6,144 B` |
| **49** | Seconds below the time step | `<= +3,072 B` |
| **50** | Columns and measures | `<= +6,144 B` |
| **51** | Entities and tracks | `<= +3,072 B` |
| | **Together** | **`40,960 B`** |

The plan after step 40 was therefore `40,960 B` on `macos-arm64` and `linux-x86_64`; after step 41 it is `32,768 B`, after step 42 `26,624 B`, after step 43 `24,576 B`. On `linux-arm64` it stays `65,536 B`: the packed layout has to keep a whole 64 KiB step free, so that a build by an ordinary linker (Ubuntu's, a distribution's) still fits.
