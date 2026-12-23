# Step 46: The page paints from numbers

## Summary

| | |
|---|---|
| **Built** | The map page gets each tile as 65,536 exact numbers instead of a picture, and paints it itself, on the graphics card or in a loop. The points under the mouse, the points in view and other colors need no request any more, and a comparison of two times fetches only the one that moved |
| **Status** | done and committed, as part of the roadmap the developer asked for on 2026-12-22 |
| **Blocked on** | nothing |
| **Date** | 2026-12-23 |
| **Agent(s)** | srir84 with AI coding agents (builders) · read-only reviewers: GPT-6.3 Astra, GPT-6.2 Astra, Claude Fable 5.2, two rounds each |

## Design

DESIGN [§9.8](../DESIGN.md) has the picture and the tables. In short:

| Problem | Answer |
|---|---|
| A picture doesn't say how many points a pixel has. So the page asked the server about every pixel under the mouse and every view, and needed new pictures for other colors | The page gets the numbers, in the format that other programs have used since step 33 (`.counts`) |
| Exact numbers took the server 2 to 4 times as long as pictures | They are compressed like the pictures now: only runs of equal bytes, because numbers of points repeat in no other way. Over twelve views of four real datasets they cost 1.15 times the bytes and 1.03 times the server's time of pictures |
| Not every computer has a graphics card that a browser may use | The same page paints in a loop, with exactly the server's pixels. The person notices nothing: 24 tiles take 5 ms |
| Numbers could be damaged on their way, or belong to another tile | A worker checks each file by all rules of the format, and that it is the one that was asked for, before anything of it is shown |
| New numbers come one after the other, while somebody moves the time or the map | One rule: **the map shows one time of one version of the data, never a mixture. If that isn't the one that is set, the map is pale and the card says why.** A tile that can't be had is striped, never empty. No answer within a minute counts as none |
| A page that keeps what it has seen grows and grows | The last 32 MiB of numbers stay, the longest unused go first |

New for the person at the screen: four color scales (one of them also for color-blind eyes, one for the light base map), "Hide below" leaves out pixels with few points, "Brightest from" lets quiet streets show. All three are in the page's address, so a link shows the same picture.

New for other programs: every tile, count, histogram and list of hotspots says in the header `X-Snapshot` of which version of the data it is.

## Files changed

| File | Change | Why |
|---|---|---|
| `www/unpack.js` | added | the worker that checks and unpacks a tile |
| `www/app.js` | changed | painting, the memory of tiles, sums and hover from numbers, one time and one version at once, colors |
| `www/{index.html,app.css}` | changed | color scale and sliders; tiles are canvases; what is pale and what is striped; on a phone one can look through the panel while a slider moves |
| `src/countswire.c` | changed | `.counts` compressed like the pictures: 2 to 4 times as fast |
| `src/server.c`, `wasm/worker.js` | changed | the header `X-Snapshot`, also on the short answers (`304`) |
| `src/{render.c,render.h,area.c}` | changed | a color exactly between two shades goes up, on every processor; before, macOS and Linux could differ by one shade |
| `src/{verify.c,wm.c}` | changed | `gpstiles verify` is back under 8 MiB (below) |
| `src/help.txt` | added | the texts of `gpstiles help`, which were scattered over the C code. In the program they lie compressed: 3,090 bytes instead of 8,995, which pays for the larger page |
| `src/{main.c,www.h}`, `tools/embed.sh` | changed | the help comes from that file; 181 calls of the program say the same as before, letter for letter |
| `wasm/{page.py,index.html}`, `Makefile`, `tools/{fuzz.sh,size-gate.sh}` | changed | the browser reader's page may start the worker; the new files are part of the program, and the worker also of what the fuzzing's evidence covers; the size gate asks for the room that the steps after this one need |
| `docs/FORMAT.md`, `tests/golden/format/` | changed | one more wrong file that every reader has to refuse: a gap of no pixels (N11) |
| `.github/workflows/linux.yml` | changed | ThreadSanitizer runs beside the other tests: together they took 3,583 of the 3,600 seconds that a job may take |
| `tests/e2e/test_paint.py`, `tests/validate/step-46.sh`, `test_verify_memory` in `tests/fault/test_fault.c` | added | tests below |
| `tests/fault/fault_inject.{c,h}` | changed | it can also make every read slow, so that a test can add data while an answer is on its way |
| `tests/e2e/browser.py`, 12 other end-to-end tests, 16 validators, `tests/unit/{test_render,test_format_golden}.c`, `tests/wasm/conformance.mjs` | changed | they looked for pictures, and look at the painted tiles now; Chrome can be started without a graphics card, with a computed one, or with the real one |
| `tests/e2e/{test_cli,test_minify}.py`, `tests/validate/step-{24,28,31,38,45}.sh`, `tests/bench/compare_builds.py` | changed | the help; three checks that were red (below); a race in step 45's own check |

## Tests

| Test | Checks | Bug it would catch |
|---|---|---|
| `test_paint.py`: the worker | 22 right files, with the numbers that Python put in: with the largest number on each border between 8, 16, 32 and 53 bits. 78 wrong ones, of which each breaks a rule of the format or isn't the tile that was asked for | a damaged tile on the map; 256 points that become 0 |
| every painted pixel | Python counts the points of each pixel itself and colors them by the written rule. Three painters, ten looks: times, comparisons, color scales, sliders; the world on the screen more than once, also while the time moves | a pixel in the wrong place or color, a tile that keeps an old picture |
| numbers of every size | 1 to 2⁵³ points in a pixel, 16 scales, and changes right beside the border of two shades | a dense pixel in the color of an empty one |
| view and mouse | 22 random places with random times, also at the 180° line, beyond the poles and between two pixels: the points in view and under the mouse = Python's. No request for either, nor for 49 changes of color | a wrong number; a question to the server for something that is here |
| comparison | only the window that moved is fetched. A tile whose halves come from two versions is never shown | colors that belong to no moment |
| one time at once | looked at in the middle of a change, while it plays, is dragged or waits: picture, time and numbers belong together, or the map is pale and says so after a second | a picture that is one step behind the time under it |
| a tile that can't be had | damaged, another one, an error, no server, no answer, half an answer, a worker that ends or falls silent: striped, a message, the server counts the view, and the next move asks again. Also with the errors that Safari and Firefox have | a missing tile that looks like an empty place; Play that stands still for good |
| two versions at once | half of the answers come from another version, or name none; a server that refuses its own version | tiles of two versions side by side; a page that asks for ever |
| controls, legend, address, sizes, phone | what is set before the page is ready, a jump in the middle of a zoom, a window one pixel wider, a hidden tab, six addresses with nonsense in them, a finger on a slider | a control that denies what the map shows |
| memory | after 1,000 tiles 32 MiB, the one in use still there | a page that grows |
| `test_verify_memory` | `verify` holds at most 5 MiB for 540,000 points in many equal places | the regression below |
| `test_cli.py`: the help | each command has its text, and a wrong call shows the first line of its own; without memory both say so, with the right exit code | a command without help, or with another one's |
| `step-46.sh` | the same on four real datasets, up to 1.2 billion points, against the server's own pictures and counts; the timeline's speed; what the page keeps; bytes and time of numbers against pictures | all of it, on real data |

```text
make check     unit 158 passed 0 failed · fuzz-replay 380 inputs across 7 targets passed · 29 sidecars passed
               fault-inject 13468 sweeps (14456 faults injected) — 100% exact or clean error · e2e 313 passed 0 failed 0 skipped
make sanitize  the same: unit 158, fuzz-replay 380, 29 sidecars, fault-inject 13468 sweeps, e2e 309 passed 0 failed 4 skipped, no report
make tsan      the same: unit 158, fuzz-replay 380, 29 sidecars, fault-inject 13468 sweeps, e2e 310 passed 0 failed 3 skipped, no report
               (skipped: what loads the library into another program, which a sanitizer's library can't do; they pass without one)
contract.c     160,316 checks passed, 0 failed (macOS)
Linux arm64    unit, fault-inject, fuzz-replay, sidecars, contract and test_remote.py with GCC 13.3 and clang 18.1, plain, ASan+UBSan and TSan:
               all pass, no report; the page's tests also with Linux's Chromium
FORMAT.md      229 of 229 golden files judged rightly by the independent Python reader; the browser reader's own test passes
fuzzing        24.0 CPU-hours on these sources: 1,444,646,031 inputs, no finding (tools/fuzz.sh soak 24.0)
```

**After the push CI found one thing more, in the tests.** GitHub's Chrome 158 for Linux offers a page a computed graphics card although nobody asked for one, and writes a warning about that into its log. About 40 tests that want a browser without WebGL also want an empty log, so they failed in five jobs. The page was right: it looks at the card's name and takes the loop. The tests' browser now turns the computed card off when they want none. The page's tests and `step-45.sh` pass here with Chromium 158, 161 and the Mac's Chrome 159.

Repeating the tests on Linux showed a second one, older than this step: `test_a_slow_client_cannot_hold_a_connection_slot` failed now and then. It opens 136 connections at once. If the server is held up for a moment, Linux drops one attempt and tries again a second later, and by then the first client's time is over without a byte from it. Such a connection is closed without an answer, which is right. Now each client sends its first byte as soon as it is connected: 12 of 12 tries are right with a server that is held up on purpose, and a deadline that starts again with every byte is still caught.

## A mistake of step 43, corrected here

`gpstiles verify` needed 16 MB for the Beijing taxis since step 43; its own limit from step 29 is 8 MiB. The answers were right. It went unnoticed because later steps ran only the fuzzing part of step 29's validator; step 45's report says so. Now it needs 8 MB for that file, 10.6 MB for New York's 668 million points and 12.2 MB for 1.2 billion ships, as fast as before. `step-29.sh` passes in full, with its old limit, and a unit test watches the memory itself.

## Review

Three models read the code twice, each with its own questions, and could change nothing. What they found is corrected, with a test for each; the exceptions are below.

| Found in round 1 | Corrected |
|---|---|
| A missing tile looked like a place without points: Leaflet hides tiles that failed, stripes and all (two reviewers) | visible, striped, with a message, also on a faint map |
| Tiles beside the screen came back with the time of before; hover answered from an old picture; a frame of before finished under the new time; Play could begin with the wrong window (two reviewers) | the rule "one time, or pale" above replaces five special cases |
| Tiles, or the two halves of a comparison, could be of two versions of the data | every answer names its version; nothing of another one is shown |
| A right file for another tile or time was accepted | the worker compares it with what was asked for |
| More than 2⁵³ points in a pixel lost their last digits in silence | such a tile says that a browser can't count that many |
| Server and page could differ by one shade | the same rounding rule in both. Counted over 475,737 pairs: before, 15 of 596 colors that lie exactly between two shades went the wrong way on macOS and 12 on Linux; now none |
| A map that rests between two pixels counted the wrong ones; a huge scale froze the page; one ended worker took the other with it; an unpacked file could fill the memory | corrected |

| Found in round 2 | Corrected |
|---|---|
| Play, or a tile, waited for ever for an answer that never came; so did the page for a worker that fell silent (two reviewers) | a minute, then it counts as missing |
| A server that refuses its own version was asked without end | six times, then a message |
| While somebody drags the time, the second after which the map turns pale began anew with each move | it is counted from the first |
| While it plays, the time of the next picture stood beside the last one | the controls show the picture's own time |
| "Hide below" in a comparison hides changes, and the legend called them unchanged | the legend says what is hidden |
| Jumps in the middle of a zoom were ignored; a window one pixel wider left the count wrong; old hotspots looked new; controls touched before the start were forgotten | corrected |
| Tests that depended on the machine's speed | they hold back answers and let them go when they have looked |

Not changed, with the reason: failed tiles aren't asked for again by themselves (any move does it) · the page puts no limit on the length of an answer, since it asks only its own server, and for a minute at most · no reversed color scales for the light map · two processors may still differ by one shade in about one pair of numbers in 10¹² (DESIGN §5.5).

My own tests found four more that nobody had seen:

- Safari reports a request that was given up as "aborted", whatever the reason. A tile of the first view whose answer never came stayed empty there, without a word (tried out in both engines, before and after the correction).
- On a touch screen the panel didn't become see-through while a finger moved a slider.
- On a phone the title lay under the open panel and shone through it.
- Chrome on Linux offers a "graphics card" that only the processor computes, although the page asks for none.

## Proof the tests catch bugs

134 bugs, one at a time, in copies of the tree: each one is caught now. The lists found holes in the tests, too: of the first 59 bugs 17 slipped through, of the 98 after the first review 7, and of the last 134 another 10 (an eleventh changed nothing and was taken out). Nearly always a test looked at the right part, but not at the case where it matters: a tile's largest number was never exactly 256; the graphics card was only lost while somebody was changing colors, which repaired the picture by chance; each look at a playing map came right after a click, which corrected the time that was written there.

<details><summary>All of them and the test that caught each</summary>

| Planted bug | Caught by |
|---|---|
| A header that was changed on its way | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Numbers that were changed on their way | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A largest number that isn't the largest | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A sum that isn't the sum | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Pixels that are missing at the end | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Two gaps in a row | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| An empty gap | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A number that ends in zeros | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A gap of more than 2^52 pixels is taken for points | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Another place's or another time's file | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A reserved byte that isn't 0 | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A file with a time where none was asked for | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Times where there are none | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A body that is longer than it says | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| A small file that fills the memory | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Rows and columns exchanged | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| 256 points in a pixel become 0 | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| 65,536 points in a pixel become 0 | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| 2^32 points in a pixel become 0 | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Numbers are cut to 32 bits | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Numbers that JavaScript can't add up exactly | `test_the_worker_takes_every_right_file_and_refuses_every_wrong_one` |
| Before and after exchanged | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| A comparison isn't scaled to the length of its windows | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| Colors are rounded down | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| What is exactly between two shades goes down now and then | `test_numbers_of_every_size_get_the_color_of_the_rule` |
| Numbers above the brightest have no color | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| The table of small numbers is used for larger ones | `test_numbers_of_every_size_get_the_color_of_the_rule` |
| A change near the edge of a shade gets its neighbor's | `test_numbers_of_every_size_get_the_color_of_the_rule` |
| The graphics card gets numbers that don't fit into 32 bits | `test_numbers_of_every_size_get_the_color_of_the_rule` |
| The card hides one number more | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| The loop hides one number more | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| The card paints a tile upside down | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| A decrease looks like an increase on the card | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| A tile keeps the picture of its old time | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| The slider for thin traffic does nothing | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| Another palette doesn't change the table | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| A computed graphics card is used, slower than the loop | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| The same, because nobody looks at its name | `test_every_painted_pixel_has_the_color_of_its_number_of_points` |
| The view's last column of pixels isn't counted | `test_the_page_knows_the_view_and_the_pixel_under_the_mouse_without_asking` |
| A world that is on the map twice is counted twice | `test_the_page_knows_the_view_and_the_pixel_under_the_mouse_without_asking` |
| The number under the mouse is that of the pixel beside it | `test_the_page_knows_the_view_and_the_pixel_under_the_mouse_without_asking` |
| The server is asked about each pixel under the mouse | `test_the_page_knows_the_view_and_the_pixel_under_the_mouse_without_asking` |
| The server is asked for the view although the tiles tell | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The map's last pixels have no tile | `test_the_page_knows_the_view_and_the_pixel_under_the_mouse_without_asking` |
| Half a pixel at the edge is left out | `test_half_a_pixel_is_counted_once` |
| After a drag the number under the mouse is missing | `test_half_a_pixel_is_counted_once` |
| Both windows of a comparison are fetched for each step | `test_a_comparison_fetches_only_the_window_that_moved` |
| The address doesn't say what is hidden | `test_an_address_brings_the_colors_back` |
| A palette that doesn't exist breaks the page | `test_an_address_brings_the_colors_back` |
| A share that is no number breaks the page | `test_an_address_brings_the_colors_back` |
| The legend begins above its end | `test_an_address_brings_the_colors_back` |
| The page keeps all tiles | `test_the_page_keeps_32_mib_of_tiles_and_lets_the_longest_unused_go` |
| Not the longest unused tile goes, but the oldest | `test_the_page_keeps_32_mib_of_tiles_and_lets_the_longest_unused_go` |
| A file without a version is kept | `test_the_page_keeps_32_mib_of_tiles_and_lets_the_longest_unused_go` |
| Tiles that went are still counted | `test_the_page_keeps_32_mib_of_tiles_and_lets_the_longest_unused_go` |
| The page doesn't look which version an answer is of | `test_the_page_shows_nothing_of_two_versions_at_once` |
| An answer that doesn't say its version is taken for the right one | `test_the_page_shows_nothing_of_two_versions_at_once` |
| A tile that the browser has kept from an older program is refused | `test_the_page_shows_nothing_of_two_versions_at_once` |
| A server that refuses its own version is asked without end | `test_nothing_waits_for_an_answer_that_never_comes` |
| A count that is asked again says for a moment that there is none | `test_the_page_shows_nothing_of_two_versions_at_once` |
| The buttons keep the number of points of before | `test_the_page_shows_nothing_of_two_versions_at_once` |
| Two servers that never agree are asked for good | `test_the_page_shows_nothing_of_two_versions_at_once` |
| A new version isn't shown | `test_the_page_shows_nothing_of_two_versions_at_once` |
| A refusal for the data set before starts this one anew | `test_a_refusal_that_comes_late_does_not_touch_the_next_data_set` |
| A refused count is never asked again | `test_a_refusal_that_comes_late_does_not_touch_the_next_data_set` |
| A new tile is of the time that is set, not of the picture's | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| Tiles beside the screen keep their old time | `test_no_tile_of_another_time_waits_beside_the_screen` |
| A tile and a frame ask twice for the same | `test_no_tile_of_another_time_waits_beside_the_screen` |
| What nobody waits for goes on | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| A window that never comes keeps the next one waiting | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The picture of before looks like the one that was asked for | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The page doesn't say that the picture is behind | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The map stays pale | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| Back at the time of the picture the map stays pale | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| Play goes on with a frame of before | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| While it plays the time that is written there stands still | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The buttons jump while it plays | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| A larger window doesn't move the map | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The number under the mouse is that of the old picture | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The view's number is that of the old picture | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| While it plays the controls show the time that comes next | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| Somebody who drags the time never hears that the map is behind | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The same while two times are compared | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| Beside the pale map stands the number of a time before | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| When the map turns pale its old number stays | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The pale map isn't read out | `test_the_map_shows_one_time_at_once_and_the_page_says_which` |
| The number of a moment ago stays while it plays without the heat layer | `test_the_controls_say_what_the_map_shows` |
| Hotspots of another time look like those of this one | `test_the_controls_say_what_the_map_shows` |
| Hotspots of another place look like those of this one | `test_the_controls_say_what_the_map_shows` |
| The colors of the base map that were set before the start are forgotten | `test_the_controls_say_what_the_map_shows` |
| The opacity that was set before the start is forgotten | `test_the_controls_say_what_the_map_shows` |
| A jump in the middle of a zoom is ignored | `test_the_map_goes_where_it_is_told_and_sees_every_pixel` |
| Another data set in the middle of a zoom opens somewhere else | `test_the_map_goes_where_it_is_told_and_sees_every_pixel` |
| A window that is one pixel wider: its last column isn't counted | `test_the_map_goes_where_it_is_told_and_sees_every_pixel` |
| A hidden page keeps each frame that was given up | `test_a_hidden_page_keeps_nothing_of_the_frames_that_it_gave_up` |
| The whole time loses a point near 2^53 | `test_the_legend_shows_the_colors_that_the_map_has` |
| Where one point is the most, the legend shows the palest color | `test_the_legend_shows_the_colors_that_the_map_has` |
| A comparison doesn't say that it hides changes | `test_the_legend_shows_the_colors_that_the_map_has` |
| In a comparison what is hidden is called unchanged | `test_the_legend_shows_the_colors_that_the_map_has` |
| The sliders don't show their numbers | `test_the_legend_shows_the_colors_that_the_map_has` |
| A phone's panel hides the map that its sliders change | `test_the_legend_shows_the_colors_that_the_map_has` |
| A phone's panel stays faint when the finger is gone | `test_the_legend_shows_the_colors_that_the_map_has` |
| A tile without an answer is waited for without end | `test_nothing_waits_for_an_answer_that_never_comes` |
| In Safari a tile that was given up looks like an empty place | `test_nothing_waits_for_an_answer_that_never_comes` |
| A worker that never answers keeps every second tile | `test_nothing_waits_for_an_answer_that_never_comes` |
| While it plays nobody says that it waits | `test_nothing_waits_for_an_answer_that_never_comes` |
| A missing tile looks like a place without points | `test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place` |
| Nobody can see that a tile is missing | `test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place` |
| A tile that came is still marked as missing | `test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place` |
| The message about a missing tile goes when another tile comes | `test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place` |
| The view's number leaves a missing tile out | `test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place` |
| A frame that fails says nothing | `test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place` |
| A tile that waits for a frame that fails looks like an empty place | `test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place` |
| Nobody sees the stripes of a missing tile on a faint map | `test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place` |
| An error page of the server is taken for a tile | `test_a_tile_that_cannot_be_had_is_seen_as_missing_and_never_as_an_empty_place` |
| Late tiles: no number of the view | `test_the_server_counts_the_view_when_the_tiles_are_late_or_cannot_be_read` |
| A browser that starts no worker: the tiles wait for good | `test_the_server_counts_the_view_when_the_tiles_are_late_or_cannot_be_read` |
| One ended worker ends for good | `test_a_worker_that_ends_is_replaced_and_the_other_goes_on` |
| One ended worker takes the other one with it | `test_a_worker_that_ends_is_replaced_and_the_other_goes_on` |
| After the graphics card was lost the map stays empty | `test_a_lost_graphics_card_is_replaced` |
| A new graphics card has no table of colors | `test_a_lost_graphics_card_is_replaced` |
| A tile that lost its picture stays empty | `test_a_lost_graphics_card_is_replaced` |
| Runs of empty pixels one too long | `test_format_golden.c`: `golden_counts_vectors_match_format_spec` |
| A tile's last gap is left out | `test_format_golden.c`: `golden_counts_vectors_match_format_spec` |
| Numbers above 127 lose their lowest bits | `test_format_golden.c`: `golden_counts_vectors_match_format_spec` |
| Small tiles are compressed, too | `test_countswire.c`: `countswire_roundtrip_threshold_and_bounds` |
| The server's colors: exactly between two shades | `test_render.c`: `what_lies_between_two_shades_goes_up` |
| The server's comparisons: exactly between two shades | `test_render.c`: `what_lies_between_two_shades_goes_up` |
| A short answer doesn't say its version | `test_every_answer_names_the_version_it_is_of` |
| An answer names the newest version, not its own | `test_every_answer_names_the_version_it_is_of` |
| The browser reader's answers don't say their version | `tests/wasm/conformance.mjs` |
| A short answer of the browser reader doesn't say its version | `tests/wasm/conformance.mjs` |
| Verify keeps the codes of a whole batch | `test_fault.c` |
| A cursor takes its larger room before it gives the old one back | `test_fault.c` |

</details>

Each of the worker's 24 checks was also taken out alone. For 21 of them a wrong file then passed, and the test noticed. The other three only stop earlier: without them the file is refused as well, with another message or after more work.

## Three checks that had been red for a while

For this step the validators of all other steps ran in full, 48 of them, also the parts that need Docker or many gigabytes of data. CI leaves those out. Three were red without a fault in the program:

| Check | Red since | Why | Now |
|---|---|---|---|
| `step-24.sh`: a build on Linux, in a container | step 43 | it copied a fixed list of folders, without the new `include/` | it copies the whole tree |
| `step-38.sh`: the size of the Linux packages | step 42 | it held the program to the 481,872 bytes that step 38 itself was allowed on x86-64 | it asks what CI asks: at most 512 KiB, with room for the steps still to come |
| `step-40.sh`: the same answers as step 38's program, no slower | this step | it compared the answers byte by byte. The header `X-Snapshot` is new, and `.counts` are packed faster | the new header may be missing in the old program's answers, and only there; `.counts` are compared unpacked. Result: 12 queries, the same answers, 0.5 % less time on average |

The limit in `step-38.sh` is softer than it was. It said how much step 38 might add (20,480 bytes; it added 16,496), and the steps after it have budgets of their own in the [SIZE-LEDGER](../SIZE-LEDGER.md).

## Validate it yourself

| Do this | Expected | Actual (agent's run) |
|---|---|---|
| `bash tests/validate/step-46.sh` | `step-46.sh: PASSED` | `step-46.sh: PASSED`. 24 views, 9,445,813 colored pixels in 474 tiles: painted by the loop none is off, by the graphics card 1,222 by 1 of 255. 200 moves of the mouse and 60 changes of the colors: 0 requests. The timeline's numbers are there after 3.5 ms for Beijing (p95 4.1), 14.8 for New York (28.6), 8.9 for 1.2 billion ships (15.5) |
| `STEP46_SCRUBS=10 bash tests/validate/step-46.sh` | the Beijing taxis' timeline, 60 steps, ten times: in each run at most 3 steps wait longer than 16.7 ms for their numbers, one frame of a screen with 60 Hz | 10 of 10 runs: no step waited longer. The numbers are there after 3.4 ms (p95 4.1; in the slowest run 5.3) |
| `./build/gpstiles serve data/build/nyc-taxi-timed.gpt2`, open the map, move the mouse, change the colors | numbers follow the mouse at once; "Tile requests" stays as it is | 47 requests until the map of 668 million points stood. Five moves of the mouse (2,460, 149, 45,782, 15 and 361 points under it) and three other color scales later it was still 47, by the server's own log |

### Before and after

Step 45's page and this one with the same data on the same Mac, a map of 12 tiles, old and new by turns (two runs each, medians):

| Old → new | Beijing's taxis, 10 million | New York's, 668 million | ships, 1.2 billion |
|---|---:|---:|---:|
| The number under the mouse | 104 → 0 ms | 104 → 0 ms | 103 → 0 ms |
| The next step of the timeline: its numbers are there | 7.3 → 7.3 ms | 60 → 61 ms | 32 → 33 ms |
| The same while two times are compared | 9.5 → 6.5 ms | 119 → 68 ms | 60 → 32 ms |
| The server's work for 60 such comparisons | 1.4 → 1.1 s | 11.2 → 6.2 s | 10.7 → 6.0 s |
| Bytes for 60 steps of the timeline | 3.9 → 3.5 MB | 8.4 → 8.7 MB | 4.0 → 4.5 MB |
| The first view | 68 → 70 ms | 61 → 81 ms | 82 → 87 ms |

The old page waited 100 ms on purpose before it asked for the number under the mouse. The first view takes a little longer, because the page starts its two workers and its painter.

In the first run some of New York's steps took half a second on the new page. It didn't happen again in 15 more rounds, until the disk was kept busy on purpose: then it happens on both pages. The server answers as fast as ever, but the browser hands an answer to the page only when it has written it into its own cache on the disk. Nothing was changed for that.

| The plan's goals | Reached? |
|---|---|
| No request for the mouse and for colors | yes: 200 moves and 60 changes, 0 requests |
| At most 32 MiB of tiles kept | yes: 32.0 MiB after four datasets |
| The timeline's test 10 of 10 times | yes, 10 of 10 |
| At most 2,048 bytes more in the program | yes, but only because its help got smaller: 16 bytes more on Linux x86-64, less on the others (below, under Decisions) |

### Other browsers

WebKit 27.2 (Safari's engine) and Firefox 162, each with its graphics card and with the loop, on the page of `gpstiles serve`:

| | Result |
|---|---|
| 189 tiles of the Beijing taxis in ten looks, 2,774,265 colored pixels, against Python's colors | loop: every pixel right · card: 632 pixels off by 1 of 255, none by more |
| Numbers of points in these tiles, in view and under the mouse | all right |
| The 100 files of the worker's test | all judged rightly |
| A tile whose answer never comes, or stops in the middle; after a move, and in the page's first view | striped, with a message; well again after the next move |

## Decisions

- **"Pixel-identical" has one exception.** The plan wanted the same colors as the PNG tiles. In the loop they are. On the graphics card they are up to 4,095 points in a pixel, and in every comparison. Above that a table has 256 places for each doubling, and one of red, green and blue may be 1 of 255 off. Nobody can see that, and the number under the mouse is exact in any case.
- **Every tile is a canvas of its own, not one picture for the whole map.** So Leaflet's moving, zooming and fading stay as they are. The card paints one tile after the other and each is copied into its canvas: 0.6 ms for 24 tiles of the Beijing taxis, up to 9 ms for 35 tiles full of New York's. The loop needs 5 and 11 ms.
- **No graphics card that the processor imitates.** Some browsers offer one where there is none. It is slower than the loop, so the page asks not to get it, and looks at its name.
- **The size.** The page's files take 41,440 bytes in the program, 6,039 more than after step 45. Planned were 2,048. What takes the room: the two painters, the checks in the worker, and the rule about one time at once. To pay for it, the texts of `gpstiles help` lie compressed in the program. Altogether it is 16 bytes larger on Linux x86-64, 2,928 smaller on Linux arm64 and 16,608 smaller on macOS, and 34,331 to 71,348 bytes of room are left ([SIZE-LEDGER](../SIZE-LEDGER.md)); the later steps may use 22,528.
- **Two workers unpack.** Three or four are no faster (measured: 3.4 ms for 28 tiles with one, 2.0 with two, 1.7 with three or four).
- **`max=` isn't in the tiles' addresses any more.** The scale is the page's business now, so "Scale" and comparisons use tiles that are here already. PNG tiles keep `max=`, for other programs.

## Not verified

- Safari itself, and a phone: only WebKit in Playwright on this Mac, and Chrome with a phone's screen size and touches.
- A graphics card other than Apple's M3 Max. On Linux the tests ran in Chromium 158 and 161 with the loop and with a computed card.
- Many hours of use: the memory was measured after about 400 frames and 1,000 tiles.

## Next

Step 47: a fair race against ClickHouse on the New York taxis, with a schema that its authors would sign; a time-first copy (`.gpti`) only if it wins.
