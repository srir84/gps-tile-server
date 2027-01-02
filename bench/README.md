# Benchmarks (`bench/`)

Reproducible, containerized `4 GiB` and `2 GiB` (`swap=0`) head-to-head benchmarks for `gpstiles` against `gpstiles v1.0.0`, ClickHouse (`ORDER BY morton` and `ORDER BY (ts, morton)`), PostGIS, and `datamaps`.

The newest is [many clients at once](#many-clients-at-once-step-52). Before that came [a race against ClickHouse](#a-fair-race-against-clickhouse-step-47), with tables made for its questions. The others are older.

The results lie in [`bench/results/`](results), a folder for each step: the race against ClickHouse in [`step47/`](results/step47), checked by [`tests/validate/step-47.sh`](../tests/validate/step-47.sh); many clients at once in [`step52/`](results/step52), checked by [`step-52.sh`](../tests/validate/step-52.sh); the older race with PostGIS in [`step30/`](results/step30), checked by [`step-30.sh`](../tests/validate/step-30.sh); version 1.0.0 in `results/` itself, checked by [`step-23.sh`](../tests/validate/step-23.sh). These scripts compare the benchmark tables here and in [`README.md`](../README.md) with the results, cell for cell.

## A fair race against ClickHouse (step 47)

*How many points are in this box, in this hour or on this day?* 600 new boxes for each of two datasets, through HTTP, in Docker with 4 GiB of memory and 4 processors.

![Dots and lines on a logarithmic scale of milliseconds, for six kinds of question and two datasets: ClickHouse's best table, gpstiles, and gpstiles with the points in the order of time as well](../docs/images/race.svg)

Step 30 (below) compared with a ClickHouse table that stored a number no question needs, and had no codecs. So this time we looked for ClickHouse's table first, and tried 38 tables and settings on New York's taxis and 14 on the ships: orders, codecs, marks and settings. Those that were best at one kind of question then raced, and so did two sorted by the exact second, whose turns in the search had been disturbed, with questions that neither side was tuned with.

| | |
|---|---|
| **Fastest** | gpstiles with the points in the order of time, too (`build --by-time`), is faster than each of ClickHouse's tables at every kind of question, on both datasets, half of the answers and 95 of 100. Against the best table for each kind: 1.2 to 6.0 times as fast (half of the answers), 1.2 to 5.0 (95 of 100) on New York's taxis, 1.2 to 4.6 times as fast (half of the answers), 1.1 to 4.4 (95 of 100) on the ships. The smallest lead, 5 %, is less than the difference between our own two runs: count it as a draw. With an empty page cache (20 questions of each kind) gpstiles is faster, too, except here: of the questions about *a part of a city within an hour* in New York, 19 of 20 took ClickHouse's `time-tlz4` at most 8.93 ms and gpstiles 18.58 and 9.38 ms in its two runs |
| **What that costs** | Disk. New York's file has 5.94 GB, ClickHouse's tables 3.00 to 4.19 with one order and 5.53 with both. The ships' file has 12.11 GB, against 4.61 to 9.40 with one order and 8.47 to 10.76 with both |
| **The goal** | set before the race: a city within an hour in New York faster than ClickHouse, at the median and at the 95th percentile, and in no more disk space than ClickHouse needs. The time is reached, the space isn't: 7.5 % more. That is why `--by-time` is an option |
| **Without the points by time** | It is slower than ClickHouse on New York's taxis: half of the answers take 1.4 to 8.5 times as long, and at the 95th percentile it is 2.5 to 11.5 times. On the ships it is faster for four of the six kinds of question at the median and for three at the 95th percentile. It needs 3.18 and 5.24 GB; ClickHouse's smallest table that raced has 3.00 and 4.61 |
| **Memory** | 132 to 179 MiB of its own for gpstiles, 804 to 940 for ClickHouse |
| **The machine** | wasn't quiet: other programs used half of its processors and more during the whole race, for both sides. ClickHouse uses up to four processors for one question and gpstiles one, so it may have lost more by that. A hint of how much: on another day step 30's table for New York, sorted by time, answered *a city within an hour* in 2.21 / 2.73 ms, with other boxes and 8.41 GB; the best table here took 2.35 / 2.89 ms. gpstiles with the points by time was faster than step 30's numbers, too, at every kind of question, on both datasets |

<details><summary>The race: every table and file, warm and cold</summary>

A line is one table or file. *No question* is what a request costs without any data. ClickHouse's names are explained [below](#how-it-is-done). Each file of gpstiles raced twice, before and after ClickHouse.

**NYC Taxi 668M · questions of step47 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucket-tlz4-2048-small | 3.00 | 816 | 0.60 / 0.79 | 7.42 / 9.31 | 2.33 / 2.79 | 6.98 / 8.96 | 2.35 / 2.89 | 5.55 / 7.03 | 2.15 / 2.62 |
| bucket-tlz4-2048-small-condition | 3.00 | 818 | 0.53 / 0.75 | 6.85 / 8.25 | 2.34 / 2.92 | 6.55 / 8.05 | 2.41 / 3.03 | 5.04 / 6.08 | 2.25 / 2.64 |
| bucket-tlz4-1024-small | 3.05 | 832 | 0.66 / 0.88 | 10.62 / 13.58 | 2.62 / 3.14 | 9.89 / 12.26 | 2.66 / 3.29 | 6.62 / 8.38 | 2.33 / 2.99 |
| time-tlz4 | 4.08 | 804 | 0.67 / 0.93 | 5.26 / 7.03 | 2.32 / 3.43 | 5.27 / 6.60 | 2.45 / 3.14 | 5.33 / 7.75 | 2.39 / 3.24 |
| time-tlz4-2048-small | 4.19 | 844 | 0.67 / 1.00 | 6.37 / 9.68 | 2.70 / 4.09 | 6.33 / 9.49 | 2.86 / 3.94 | 6.97 / 9.24 | 2.83 / 3.96 |
| bucket+place-tlz4-2048-small-direct | 5.53 | 840 | 0.59 / 0.85 | 7.72 / 14.51 | 2.33 / 5.53 | 7.53 / 15.66 | 2.37 / 4.42 | 5.66 / 9.70 | 2.21 / 6.49 |
| gpstiles, by place (64 MiB cache) | 3.18 | 179 | 0.13 / 0.23 | 7.40 / 17.42 | 8.03 / 21.60 | 21.16 / 32.42 | 19.67 / 32.24 | 10.69 / 19.59 | 10.90 / 20.51 |
| gpstiles, by place (again) (64 MiB cache) | 3.18 | 177 | 0.12 / 0.20 | 7.58 / 17.75 | 8.23 / 22.74 | 21.47 / 33.60 | 20.05 / 33.30 | 11.12 / 20.40 | 11.29 / 20.82 |
| gpstiles, by place and by time (64 MiB cache) | 5.94 | 132 | 0.18 / 0.30 | 2.45 / 4.80 | 0.40 / 0.56 | 4.37 / 5.52 | 0.46 / 0.69 | 2.11 / 3.45 | 0.35 / 0.56 |
| gpstiles, by place and by time (again) (64 MiB cache) | 5.94 | 132 | 0.11 / 0.30 | 2.49 / 4.76 | 0.39 / 0.56 | 4.22 / 5.36 | 0.49 / 0.64 | 2.12 / 3.73 | 0.36 / 0.48 |

**NYC Taxi 668M · questions of step47 · 4 GiB, 4 CPUs · cold: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucket-tlz4-2048-small | 3.00 | 816 | — | 16.07 / 24.71 | 7.86 / 9.60 | 16.29 / 28.56 | 7.47 / 14.54 | 16.83 / 24.86 | 8.09 / 35.82 |
| bucket-tlz4-2048-small-condition | 3.00 | 818 | — | 13.19 / 21.14 | 8.42 / 15.35 | 16.32 / 20.83 | 7.09 / 11.63 | 17.24 / 135.61 | 6.83 / 22.55 |
| bucket-tlz4-1024-small | 3.05 | 832 | — | 19.19 / 25.88 | 9.96 / 24.80 | 17.91 / 24.31 | 7.98 / 14.51 | 22.89 / 72.61 | 8.32 / 19.13 |
| time-tlz4 | 4.08 | 804 | — | 26.29 / 45.47 | 11.86 / 21.74 | 20.27 / 30.18 | 8.21 / 13.20 | 18.13 / 29.64 | 6.76 / 8.93 |
| time-tlz4-2048-small | 4.19 | 844 | — | 42.29 / 143.46 | 25.67 / 36.59 | 28.36 / 41.50 | 10.99 / 23.76 | 27.36 / 43.22 | 12.03 / 18.73 |
| bucket+place-tlz4-2048-small-direct | 5.53 | 840 | — | 14.95 / 21.65 | 7.66 / 10.96 | 15.36 / 20.87 | 7.07 / 10.90 | 16.12 / 25.98 | 7.19 / 27.65 |
| gpstiles, by place (64 MiB cache) | 3.18 | 179 | — | 27.72 / 62.31 | 20.71 / 43.51 | 43.63 / 69.92 | 36.31 / 49.10 | 19.92 / 34.34 | 23.89 / 43.16 |
| gpstiles, by place (again) (64 MiB cache) | 3.18 | 177 | — | 19.45 / 32.90 | 21.95 / 35.81 | 41.49 / 56.73 | 39.40 / 59.06 | 25.74 / 80.54 | 24.19 / 39.40 |
| gpstiles, by place and by time (64 MiB cache) | 5.94 | 132 | — | 6.46 / 17.95 | 2.50 / 6.19 | 7.49 / 13.89 | 2.67 / 4.84 | 4.94 / 15.67 | 2.57 / 18.58 |
| gpstiles, by place and by time (again) (64 MiB cache) | 5.94 | 132 | — | 6.09 / 11.99 | 2.32 / 4.99 | 7.61 / 11.46 | 2.53 / 4.83 | 5.03 / 10.79 | 2.61 / 9.38 |

**NOAA AIS 1.2B · questions of step47 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucketday-tlz4-2048-small | 4.61 | 896 | 0.56 / 0.78 | 13.45 / 34.23 | 7.89 / 17.70 | 5.88 / 9.35 | 4.00 / 7.46 | 3.85 / 5.66 | 3.23 / 4.70 |
| buckethour-tlz4-2048-small | 5.63 | 895 | 0.55 / 0.76 | 21.81 / 41.94 | 4.78 / 6.57 | 14.22 / 24.23 | 3.47 / 4.52 | 13.05 / 17.60 | 3.13 / 4.24 |
| bucket-tlz4-2048-small | 6.90 | 866 | 0.53 / 0.77 | 49.20 / 74.53 | 5.60 / 6.98 | 48.46 / 75.64 | 5.04 / 7.61 | 45.88 / 66.90 | 4.76 / 6.59 |
| time-tlz4 | 9.15 | 819 | 0.48 / 0.72 | 28.24 / 35.81 | 4.08 / 5.16 | 26.95 / 35.61 | 4.31 / 5.66 | 26.44 / 33.44 | 4.25 / 5.30 |
| time-tlz4-2048-small | 9.40 | 940 | 0.70 / 1.06 | 51.01 / 92.70 | 6.42 / 10.99 | 48.09 / 91.50 | 7.24 / 10.96 | 59.35 / 86.97 | 6.05 / 11.86 |
| bucketday+place-tlz4-2048-small-direct | 8.47 | 939 | 0.59 / 0.80 | 14.37 / 35.18 | 8.83 / 20.15 | 6.26 / 9.71 | 4.14 / 7.90 | 4.14 / 6.30 | 3.30 / 5.06 |
| bucket+place-tlz4-2048-small-direct | 10.76 | 895 | 0.68 / 1.08 | 48.51 / 67.25 | 5.43 / 6.86 | 44.88 / 72.28 | 5.28 / 7.37 | 42.10 / 66.00 | 4.93 / 6.91 |
| gpstiles, by place (64 MiB cache) | 5.24 | 162 | 0.11 / 0.18 | 6.83 / 13.33 | 7.61 / 13.95 | 4.37 / 7.42 | 3.89 / 6.52 | 2.48 / 4.12 | 2.39 / 4.29 |
| gpstiles, by place (again) (64 MiB cache) | 5.24 | 164 | 0.20 / 0.38 | 7.12 / 13.59 | 7.70 / 13.66 | 4.41 / 7.13 | 3.97 / 6.59 | 2.55 / 4.82 | 2.51 / 4.55 |
| gpstiles, by place and by time (64 MiB cache) | 12.11 | 169 | 0.13 / 0.21 | 8.03 / 16.07 | 1.11 / 2.17 | 4.80 / 8.20 | 0.74 / 1.38 | 2.78 / 5.38 | 0.69 / 0.94 |
| gpstiles, by place and by time (again) (64 MiB cache) | 12.11 | 160 | 0.22 / 0.38 | 7.66 / 14.53 | 1.08 / 1.91 | 4.59 / 8.13 | 0.75 / 1.51 | 2.58 / 5.05 | 0.66 / 0.96 |

**NOAA AIS 1.2B · questions of step47 · 4 GiB, 4 CPUs · cold: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucketday-tlz4-2048-small | 4.61 | 896 | — | 60.21 / 121.25 | 32.56 / 61.82 | 29.58 / 93.50 | 24.11 / 39.90 | 24.50 / 51.69 | 14.64 / 25.20 |
| buckethour-tlz4-2048-small | 5.63 | 895 | — | 81.09 / 132.54 | 25.64 / 47.97 | 72.63 / 104.68 | 29.83 / 41.33 | 62.16 / 160.27 | 13.69 / 31.12 |
| bucket-tlz4-2048-small | 6.90 | 866 | — | 79.24 / 113.62 | 12.86 / 18.81 | 80.43 / 126.52 | 13.61 / 53.29 | 77.74 / 391.94 | 13.17 / 90.11 |
| time-tlz4 | 9.15 | 819 | — | 49.83 / 117.66 | 12.39 / 23.26 | 57.08 / 147.95 | 13.42 / 19.72 | 58.23 / 97.64 | 10.83 / 19.30 |
| time-tlz4-2048-small | 9.40 | 940 | — | 113.49 / 329.69 | 12.88 / 21.13 | 62.41 / 145.76 | 10.37 / 25.05 | 69.65 / 141.97 | 9.92 / 13.81 |
| bucketday+place-tlz4-2048-small-direct | 8.47 | 939 | — | 52.14 / 87.09 | 35.74 / 74.11 | 24.78 / 40.79 | 11.57 / 25.96 | 28.72 / 133.39 | 29.59 / 106.24 |
| bucket+place-tlz4-2048-small-direct | 10.76 | 895 | — | 67.76 / 131.26 | 11.52 / 17.44 | 80.79 / 160.70 | 16.26 / 29.25 | 95.59 / 105.10 | 15.73 / 24.71 |
| gpstiles, by place (64 MiB cache) | 5.24 | 162 | — | 19.72 / 34.19 | 17.82 / 27.80 | 9.92 / 21.29 | 11.06 / 22.04 | 13.91 / 62.68 | 6.76 / 12.36 |
| gpstiles, by place (again) (64 MiB cache) | 5.24 | 164 | — | 17.04 / 29.22 | 17.64 / 35.77 | 14.68 / 24.45 | 15.11 / 37.15 | 10.41 / 48.00 | 10.51 / 37.55 |
| gpstiles, by place and by time (64 MiB cache) | 12.11 | 169 | — | 15.33 / 28.67 | 3.58 / 7.31 | 10.02 / 15.69 | 3.00 / 7.78 | 7.28 / 11.76 | 2.75 / 6.60 |
| gpstiles, by place and by time (again) (64 MiB cache) | 12.11 | 160 | — | 16.64 / 32.93 | 3.85 / 8.66 | 11.67 / 31.56 | 3.64 / 5.73 | 7.34 / 21.46 | 3.09 / 9.21 |

</details>

<details><summary>How ClickHouse's table was found: 36 tables and settings with New York's taxis, 10 with the ships</summary>

With step 30's boxes, asked twice; the second time counts. The machine did other things, too, more in some stages than in others: compare tables within a stage, and don't make much of small differences. A note says when a result was no good; those tables were tried again.

**NYC Taxi 668M · 1: orders · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| time-dd (the machine was busy with something else: see the final) | 4.14 | 627 | 1.48 / 2.75 | 17.63 / 58.09 | 4.60 / 15.22 | 18.64 / 59.67 | 8.02 / 16.17 | 16.74 / 58.01 | 5.16 / 16.54 |
| hour-dd | 4.67 | 711 | 0.63 / 0.90 | 13.65 / 16.40 | 4.21 / 5.68 | 13.12 / 16.33 | 4.00 / 5.75 | 10.16 / 14.06 | 3.62 / 5.05 |
| day-dd | 4.75 | 768 | 0.58 / 0.88 | 22.77 / 27.99 | 13.14 / 16.43 | 17.54 / 24.22 | 11.08 / 13.76 | 7.38 / 10.64 | 5.36 / 7.96 |
| bucket-dd | 3.08 | 803 | 0.70 / 1.13 | 11.22 / 16.92 | 3.35 / 6.22 | 10.47 / 16.59 | 3.42 / 6.18 | 10.74 / 15.11 | 3.48 / 6.28 |
| code-dd | 2.63 | 820 | 0.60 / 0.76 | 14.45 / 17.35 | 5.82 / 7.32 | 14.05 / 17.57 | 5.40 / 6.95 | 11.50 / 15.69 | 5.16 / 6.53 |
| codehour-dd | 2.73 | 820 | 0.55 / 0.75 | 18.11 / 21.00 | 6.84 / 8.40 | 17.28 / 21.30 | 6.41 / 8.22 | 13.70 / 16.99 | 5.93 / 7.51 |
| codeday-dd | 3.02 | 764 | 0.63 / 0.91 | 26.29 / 31.66 | 14.48 / 18.47 | 20.36 / 29.28 | 12.24 / 17.11 | 9.18 / 12.48 | 6.77 / 10.05 |

**NYC Taxi 668M · 2: marks · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucket-dd-2048-small | 3.26 | 640 | 0.58 / 0.87 | 11.73 / 13.44 | 3.01 / 3.85 | 10.50 / 12.98 | 2.85 / 3.58 | 6.86 / 11.11 | 2.39 / 3.24 |
| bucket-dd-1024-small | 3.44 | 697 | 0.49 / 0.70 | 15.33 / 19.14 | 3.09 / 4.16 | 13.81 / 17.29 | 3.08 / 3.93 | 7.91 / 13.14 | 2.51 / 3.47 |
| bucket-dd-1024 | 3.08 | 748 | 0.50 / 0.69 | 12.59 / 14.50 | 2.91 / 3.55 | 12.38 / 14.64 | 2.92 / 3.65 | 11.68 / 14.32 | 2.66 / 3.35 |
| hour-dd-2048-small | 4.89 | 761 | 0.56 / 0.76 | 17.12 / 19.93 | 3.90 / 5.95 | 14.37 / 19.11 | 3.87 / 5.64 | 9.30 / 14.82 | 3.05 / 4.69 |
| hour-dd-1024-small | 5.10 | 825 | 0.44 / 0.58 | 20.40 / 23.96 | 4.34 / 6.00 | 16.28 / 22.05 | 3.91 / 5.91 | 10.73 / 18.46 | 2.92 / 4.18 |
| code-dd-2048-small | 2.67 | 861 | 0.62 / 0.89 | 16.39 / 23.93 | 6.32 / 8.14 | 15.67 / 22.05 | 5.68 / 7.66 | 10.75 / 16.31 | 5.38 / 7.56 |
| code-dd-1024-small | 2.67 | 867 | 0.57 / 0.89 | 17.05 / 20.46 | 6.02 / 7.52 | 15.98 / 21.53 | 5.52 / 7.25 | 10.58 / 14.74 | 5.06 / 6.57 |

**NYC Taxi 668M · 3: codecs · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucket-lz4-2048-small (the machine was busy with something else: see the next stage) | 5.15 | 679 | 2.08 / 2.91 | 28.54 / 60.71 | 9.45 / 14.18 | 27.65 / 70.62 | 8.87 / 20.77 | 22.29 / 60.24 | 8.58 / 15.94 |
| bucket-dlz4-2048-small (the machine was busy with something else: see the next stage) | 4.53 | 771 | 1.70 / 2.64 | 21.69 / 31.30 | 6.76 / 10.49 | 21.27 / 38.91 | 6.83 / 11.87 | 17.15 / 26.96 | 6.53 / 8.75 |
| bucket-z1-2048-small | 3.97 | 748 | 0.64 / 0.90 | 11.97 / 14.83 | 3.37 / 4.24 | 11.41 / 14.67 | 3.16 / 3.98 | 7.71 / 14.26 | 2.88 / 4.15 |
| bucket-t64-2048-small (the machine was busy with something else: see the next stage) | 2.95 | 753 | 1.44 / 1.99 | 17.24 / 29.54 | 5.64 / 10.29 | 15.83 / 32.02 | 6.04 / 12.67 | 12.48 / 23.20 | 5.16 / 10.72 |
| bucket-delta-2048-small | 3.26 | 746 | 0.62 / 0.96 | 12.45 / 15.14 | 3.18 / 4.00 | 11.46 / 15.27 | 3.12 / 4.02 | 7.82 / 12.57 | 2.75 / 3.56 |
| code-dlz4 | 3.69 | 802 | 0.92 / 1.56 | 12.98 / 16.09 | 6.12 / 7.71 | 13.06 / 17.67 | 5.57 / 7.39 | 11.30 / 14.96 | 5.68 / 7.12 |
| code-z1 | 2.90 | 792 | 0.58 / 0.84 | 13.85 / 16.61 | 5.90 / 7.30 | 13.56 / 17.63 | 5.66 / 7.01 | 11.72 / 15.39 | 5.41 / 6.75 |

**NYC Taxi 668M · 4: settings and a second order · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucket-lz4-2048-small | 5.15 | 682 | 0.56 / 0.77 | 7.94 / 10.42 | 2.65 / 3.36 | 7.82 / 9.67 | 2.52 / 3.32 | 5.93 / 12.15 | 2.27 / 3.46 |
| bucket-dlz4-2048-small | 4.53 | 683 | 0.55 / 0.77 | 8.21 / 10.48 | 2.47 / 3.18 | 7.94 / 10.33 | 2.40 / 3.08 | 5.66 / 9.63 | 2.12 / 3.15 |
| bucket-t64-2048-small | 2.95 | 715 | 0.61 / 0.93 | 7.59 / 10.96 | 2.50 / 3.48 | 7.38 / 9.82 | 2.49 / 3.08 | 5.42 / 7.65 | 2.27 / 2.98 |
| bucket-dd-2048-small | 3.26 | 706 | 0.53 / 0.81 | 11.41 / 13.40 | 2.88 / 3.61 | 10.43 / 12.74 | 2.81 / 3.61 | 6.48 / 8.30 | 2.41 / 2.86 |
| bucket-dd-2048-small-one | 3.26 | 693 | 0.61 / 0.88 | 16.59 / 19.11 | 2.97 / 3.86 | 15.00 / 18.20 | 2.87 / 3.53 | 8.32 / 10.69 | 2.54 / 3.07 |
| bucket-dd-2048-small-cache (its cache of decoded blocks) | 3.26 | 2645 | 0.59 / 0.80 | 17.98 / 23.18 | 3.54 / 4.76 | 16.04 / 22.23 | 3.35 / 4.47 | 9.70 / 16.87 | 2.95 / 4.29 |
| bucket-dd-2048-small-where (a cache that an earlier table's server had filled left little memory: see the next stage) | 3.26 | 2772 | 0.59 / 0.94 | 18.42 / 21.69 | 3.19 / 4.15 | 16.62 / 20.37 | 3.15 / 4.25 | 10.77 / 14.48 | 2.75 / 3.89 |
| bucket-dd-2048-small-condition (a cache that an earlier table's server had filled left little memory: see the next stage) | 3.26 | 2746 | 0.57 / 0.86 | 17.97 / 22.52 | 3.48 / 5.75 | 16.45 / 20.27 | 3.45 / 4.85 | 11.40 / 17.26 | 3.16 / 4.68 |
| bucket+place-dd-2048-small (a cache that an earlier table's server had filled left little memory: see the next stage) | 5.79 | 2734 | 0.56 / 0.79 | 1198.32 / 1833.86 | 1175.95 / 1436.21 | 664.48 / 1054.84 | 761.53 / 1040.49 | 43.98 / 115.21 | 35.04 / 119.78 |
| code+place-dd-2048-small (a cache that an earlier table's server had filled left little memory: see the next stage) | 5.05 | 2851 | 0.59 / 0.82 | 26.49 / 31.57 | 7.75 / 9.99 | 24.52 / 33.88 | 7.67 / 10.53 | 16.24 / 22.46 | 7.36 / 10.02 |

**NYC Taxi 668M · 5: the best ones, each with a new server and an empty page cache · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucket-tlz4-2048-small | 3.00 | 713 | 0.51 / 0.82 | 8.14 / 9.67 | 2.43 / 2.97 | 7.38 / 9.36 | 2.35 / 2.83 | 5.74 / 7.07 | 2.19 / 2.64 |
| bucket-t64-2048-small | 2.95 | 725 | 0.67 / 0.95 | 8.12 / 12.56 | 2.68 / 3.76 | 7.58 / 10.38 | 2.51 / 4.02 | 5.68 / 7.77 | 2.39 / 3.25 |
| bucket-dlz4-2048-small | 4.53 | 793 | 0.54 / 0.74 | 8.08 / 10.13 | 2.46 / 3.06 | 7.82 / 10.06 | 2.39 / 3.12 | 5.55 / 9.80 | 2.21 / 2.99 |
| bucket-lz4-2048-small | 5.15 | 702 | 0.65 / 0.94 | 7.95 / 10.37 | 2.61 / 3.27 | 8.05 / 10.97 | 2.49 / 3.53 | 5.62 / 12.18 | 2.36 / 3.59 |
| bucket-tlz4-1024-small | 3.05 | 717 | 0.52 / 0.69 | 11.38 / 13.80 | 2.42 / 2.93 | 10.08 / 13.50 | 2.37 / 2.79 | 6.38 / 8.44 | 2.06 / 2.52 |
| bucket-tlz4-2048-small-where | 3.00 | 737 | 0.58 / 0.79 | 7.57 / 9.81 | 2.42 / 2.99 | 6.90 / 9.21 | 2.33 / 3.20 | 5.07 / 7.40 | 2.19 / 2.74 |
| bucket-tlz4-2048-small-condition | 3.00 | 780 | 0.52 / 0.80 | 6.93 / 9.18 | 2.40 / 2.99 | 6.65 / 8.24 | 2.25 / 2.82 | 4.97 / 6.49 | 2.14 / 2.67 |
| bucket+place-tlz4-2048-small-direct (the machine was busy with something else: see the final) | 5.53 | 753 | 1.88 / 6.35 | 21.33 / 31.94 | 8.61 / 14.31 | 18.29 / 30.25 | 7.81 / 14.16 | 18.85 / 28.97 | 7.88 / 14.93 |
| bucket+place-tlz4-2048-small | 5.53 | 759 | 0.54 / 0.81 | 1199.22 / 2062.54 | 1182.00 / 2047.04 | 654.66 / 1104.91 | 781.39 / 1398.75 | 44.86 / 123.33 | 41.89 / 97.22 |
| hour-tlz4-2048-small | 4.11 | 787 | 0.51 / 0.77 | 8.63 / 10.99 | 2.88 / 3.80 | 7.99 / 10.67 | 2.77 / 3.70 | 6.72 / 9.94 | 2.68 / 3.75 |

**NYC Taxi 668M · 6: the steps of an hour or a day together · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| buckethour-tlz4-2048-small | 3.04 | 732 | 0.99 / 1.97 | 11.52 / 17.69 | 3.58 / 7.62 | 9.28 / 16.61 | 3.70 / 7.07 | 6.94 / 13.12 | 3.35 / 6.46 |
| bucketday-tlz4-2048-small (the machine was busy with something else: see the last stage) | 3.20 | 737 | 1.75 / 4.28 | 28.38 / 45.57 | 18.57 / 30.78 | 19.35 / 41.45 | 17.42 / 28.11 | 11.77 / 20.29 | 8.61 / 15.87 |

**NYC Taxi 668M · 7: once more, those that something else on the machine disturbed · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucketday-tlz4-2048-small | 3.20 | 768 | 0.98 / 1.59 | 19.62 / 25.67 | 11.59 / 18.19 | 14.06 / 22.18 | 9.95 / 16.42 | 6.10 / 9.12 | 4.55 / 8.36 |
| buckethour-tlz4-2048-small (the machine was busy with something else: see the stage before) | 3.04 | 731 | 1.36 / 2.80 | 14.67 / 21.56 | 5.42 / 8.95 | 12.88 / 19.65 | 4.99 / 9.37 | 9.65 / 16.45 | 4.59 / 7.54 |
| time-dd (the machine was busy with something else: see the final) | 4.14 | 768 | 1.28 / 2.08 | 16.55 / 25.75 | 5.74 / 12.25 | 16.79 / 27.48 | 5.64 / 9.44 | 16.61 / 27.87 | 5.56 / 10.95 |

**NOAA AIS 1.2B · 1: New York's best ones, and the steps of an hour or a day together · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucket-tlz4-2048-small (the machine was busy with something else: see the final) | 6.90 | 667 | 1.20 / 1.83 | 81.59 / 182.10 | 9.66 / 18.79 | 67.91 / 172.48 | 9.13 / 16.70 | 66.32 / 170.81 | 8.13 / 20.93 |
| buckethour-tlz4-2048-small | 5.63 | 731 | 0.64 / 0.99 | 26.27 / 52.83 | 5.29 / 9.03 | 17.96 / 33.97 | 4.43 / 7.20 | 15.47 / 31.62 | 4.02 / 7.12 |
| bucketday-tlz4-2048-small | 4.61 | 935 | 0.57 / 0.86 | 15.03 / 32.24 | 8.85 / 18.94 | 6.27 / 10.55 | 4.64 / 8.04 | 4.24 / 7.02 | 3.27 / 4.66 |
| bucket-tlz4-1024-small | 7.00 | 728 | 0.51 / 0.72 | 62.77 / 117.16 | 6.27 / 15.19 | 57.84 / 172.15 | 5.39 / 12.34 | 51.10 / 87.20 | 5.25 / 10.73 |
| bucket-dd-2048-small (the machine was busy with something else: see the last stage) | 5.69 | 784 | 1.05 / 1.89 | 66.49 / 151.96 | 6.47 / 12.86 | 55.33 / 134.62 | 6.12 / 14.75 | 52.09 / 110.83 | 5.38 / 11.07 |
| codehour-dlz4-2048-small | 6.60 | 804 | 0.52 / 0.69 | 26.58 / 56.09 | 7.33 / 11.90 | 19.00 / 28.86 | 6.60 / 9.65 | 15.64 / 30.40 | 6.14 / 9.64 |

**NOAA AIS 1.2B · 2: the steps of a day together, with other marks and codecs · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucketday-tlz4-1024-small | 4.71 | 788 | 0.82 / 1.63 | 19.82 / 44.32 | 12.12 / 26.62 | 8.85 / 12.51 | 6.05 / 10.55 | 5.31 / 8.15 | 3.98 / 5.88 |
| bucketday-dlz4-2048-small | 5.76 | 956 | 0.53 / 0.85 | 17.73 / 39.95 | 11.51 / 23.96 | 7.24 / 13.40 | 5.50 / 8.90 | 4.82 / 8.79 | 3.77 / 9.40 |
| bucketday-dd-2048-small (the machine was busy with something else: see the last stage) | 3.97 | 722 | 1.97 / 4.11 | 32.59 / 83.77 | 20.52 / 50.61 | 13.84 / 24.91 | 10.02 / 17.59 | 8.55 / 15.16 | 6.30 / 12.63 |
| codeday-dlz4-2048-small (the machine was busy with something else: see the last stage) | 5.30 | 803 | 1.25 / 2.42 | 35.49 / 76.31 | 21.87 / 51.29 | 18.02 / 42.99 | 13.76 / 28.89 | 11.94 / 22.33 | 9.67 / 22.47 |

**NOAA AIS 1.2B · 3: once more, those that something else on the machine disturbed · questions of step30 · 4 GiB, 4 CPUs · warm: p50 / p95 in ms**

| Table or file | Disk (GB) | Memory (MiB) | No question | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bucketday-dd-2048-small (the machine was busy with something else this time, too) | 3.97 | 744 | 1.19 / 2.38 | 31.98 / 69.06 | 19.72 / 40.30 | 13.11 / 22.80 | 9.99 / 16.62 | 8.27 / 16.94 | 5.90 / 11.72 |
| codeday-dlz4-2048-small (the machine was busy with something else this time, too) | 5.30 | 853 | 3.09 / 8.39 | 45.33 / 92.05 | 27.13 / 50.37 | 22.72 / 39.54 | 16.20 / 31.43 | 15.12 / 30.14 | 13.52 / 20.63 |
| bucket-dd-2048-small (the machine was busy with something else this time, too) | 5.69 | 687 | 2.26 / 4.34 | 119.32 / 320.46 | 12.39 / 30.26 | 121.48 / 351.38 | 11.89 / 37.34 | 113.16 / 330.76 | 9.78 / 27.99 |

What it shows:

- **The order first.** *A city within an hour* took 11.08 / 13.76 ms in New York's table sorted by the day and then by place, 4.00 / 5.75 ms by the hour, and 3.42 / 6.18 ms by gpstiles' own steps of half an hour, because then all points of a step lie together by place.
- **Sorted by the exact second** (`time`), as most people would do it: something else on the machine disturbed its turns in the search, so it raced in any case. In New York it is a good table: *a whole region on a day* took 5.26 / 7.03 ms, by steps (`bucket-tlz4-2048-small`) 7.42 / 9.31 ms, and *a city within an hour* 2.45 / 3.14 ms against 2.35 / 2.89 ms. It needs 4.08 GB instead of 3.00. On the ships it is the fastest of ClickHouse's tables for *a whole region in an hour* (4.08 / 5.16 ms), but it needs 9.15 GB, and *a city on a day* takes 26.95 / 35.61 ms, where the table grouped by day has 4.61 GB and takes 5.88 / 9.35 ms. The index's usual marks, every 8,192 rows, are better for this order than closer ones: the index knows nothing of places here.
- **How many steps belong together depends on the data.** New York has 48 steps a day, and there each one alone is best. The ships have 288. Grouped by day and then sorted by place, in the race a city on a day took 5.88 / 9.35 ms instead of 48.46 / 75.64 ms, and the table has 4.61 GB instead of 6.90. Grouped by hour, a region within an hour is faster: 4.78 / 6.57 ms instead of 7.89 / 17.70 ms. At first the ships had raced with the tables that were best for New York. That wasn't fair, so we searched again on the ships' own data, and the better tables raced, too.
- **Shorter stretches between the marks of the index**, 2,048 rows instead of 8,192: *a part of a city on a day* 6.86 / 11.11 ms instead of 10.74 / 15.11 ms. 1,024 gained nothing more.
- **LZ4 on packed bits** (`T64, LZ4`) is unpacked faster than ZSTD and needs less room: *a whole region on a day* 8.14 / 9.67 ms with 3.00 GB, against 11.41 / 13.40 ms with 3.26 GB.
- **Two columns, as a `.gpt2` has them** (`code`: the step and the Morton code, and the box as ranges of codes): the smallest table, 2.63 GB, but *a city within an hour* takes 5.40 / 6.95 ms instead of 3.42 / 6.18 ms.
- **A second order by place** (`+place`, a projection) has to be kept away from these questions. The planner goes through all of its marks first: 781.39 / 1398.75 ms instead of 2.35 / 2.83 ms. With `optimize_use_projections = 0` (`direct`) that is gone, and it only costs disk.
- **A question that uses one processor** (`one`) instead of four: *a whole region on a day* 16.59 / 19.11 ms instead of 11.41 / 13.40 ms; within an hour no difference.
- **What we don't know:** three of the ships' tables (`bucket-dd-2048-small`, `bucketday-dd-2048-small`, `codeday-dlz4-2048-small`) were disturbed in each of their turns. We left it at that, because undisturbed tables with the same order or the same codecs were slower than those that raced, at every kind of question.

</details>

### How it is done

Use Python 3.9+, the timed `.pts` files under `data/build/`, and the local step 30 images (`CLICKHOUSE_IMAGE` in `config.py` and `gpstiles-bench-v2:local`). Nothing is downloaded. Choose `tdrive`, `nyc` or `ais`. `--dry-run` shows the SQL without Docker.

```sh
python3 bench/step47.py selftest
# 1. Choose tables: all rows, step 30's 600 boxes, the second time they are asked. Repeat --variant for more.
python3 bench/step47.py explore --dataset nyc --variant hour-dd-2048 --variant code-dd-2048 --out build/explore.json
# 2. The best of them with the 600 new boxes: 600 warm, 120 cold.
python3 bench/step47.py final --dataset nyc --variant code-dd-2048 --variant code+place-dd-2048 --out build/final.json
# 3. gpstiles with the same boxes. The tiles' pixels, which it is checked against, are made once.
python3 -I -B bench/queries.py --dataset nyc --allow-residual-ambig --seed "gpstiles step 47: boxes that nobody has seen, 2026-12-23" --out build/queries_nyc.json --pixels-out build/pixels_nyc.bin
build/gpstiles build --time-step 1800 --by-time -o build/nyc.gpt2 data/build/nyc-taxi-timed.pts
python3 bench/step47.py gpstiles --dataset nyc --file build/nyc.gpt2 --pixels build/pixels_nyc.bin --out build/own.json
# 4. One table of both.
python3 bench/step47.py table build/final.json build/own.json
```

A table's name is `order[-codec][-spacing][-small][-profile]`:

| Part | Values |
|---|---|
| Order | `time` (UTC DateTime), `time64` (Int64 seconds), `hour`, `day`, `bucket` (UInt16 steps from the first timestamp), `place` (the Morton code). Within the time, always by Morton code |
| | `buckethour`, `bucketday`: the steps of an hour or a day together, by place, then by step |
| | `code`, `codehour`, `codeday`: only two columns, as a `.gpt2` has them, the step and the Morton code. The question names up to 32 ranges of codes that cover the box; ClickHouse uses both in its key |
| | `+place` (`hour+place` …): a projection by place as well, the same two access paths as a `.gpt2` built with `--by-time` |
| Codec | `delta` (default), `t64`, `z1`, `z3`, `dd` (Delta on coordinates, DoubleDelta on time), all with ZSTD; `lz4`, `dlz4` (Delta) and `tlz4` (T64) with LZ4 |
| Spacing of marks | 8192 (default), 2048, 1024. With `small`, each mark has a compressed block of its own |
| Profile | `base`, `one` (one thread), `cache` (decoded blocks), `where` (no automatic PREWHERE), `condition` (cache granule decisions: a question that is asked again skips the granules that had nothing for it), `direct` (no projection is looked for: with one by place the planner goes through all of its marks before each question, up to 1.2 s for New York; the program knows that its windows are short). Whole-result caching stays off |

`explore --every N` keeps about 1/N of the rows and checks answers against the staging table. That is good enough to compare codecs; orders and spacings only compare well on all rows.

**What was done so that neither side has an advantage:**

| | |
|---|---|
| The questions | Both sides were tuned with step 30's boxes: ClickHouse's table is chosen with them, and gpstiles' rule for when to go by time was fitted to them. `final` asks 600 others, drawn in the same way from another seed (`results/step47/queries_*.json`), that nothing was tuned with. The answers come from the raw points |
| The tables that are published | All that ran, in the search and in `final`, not only the best one, and also those that failed. The results are in [`results/step47/`](results/step47) |
| A new server for each table | One table's caches took another one's memory in stage 4 of the search. Since then each table gets a server of its own and an empty page cache |
| A warm question | A new server, and nothing of the data in the page cache. 20 other questions come first, then each of the 600 is asked once. So part of the data still comes from the disk, above all where a table or a file is larger than the 4 GiB. In the search each question was asked twice, and the second time counts |
| The windows | All begin and end on a time step: half an hour for New York, 5 minutes for the ships. gpstiles' files and ClickHouse's `bucket` tables keep only the step of each point; the `time-tlz4` tables keep the exact second |
| A cold question | The server starts anew and is asked another question of the same kind, so that all it loads on first use is there: indexes, marks, and those of the projection. Then the page cache is emptied, and the question is timed. gpstiles reads its directory at the start |
| The plan | `EXPLAIN` of all 600 questions is kept in the results: which key and which projection ClickHouse uses, and how many granules it reads. A run fails if the key isn't used, or if more than one part is left after `OPTIMIZE FINAL` |
| What a request costs without data | 200 × `SELECT 1`, and 200 × a box without points for gpstiles. The table shows both |
| A busy machine | Something else wanted the processors if half of those `SELECT 1` took more than 1 ms, instead of 0.5 to 0.7. Then the run was made again. `--passes N` only asks all questions again, up to N times, until it is quiet; the results name the passes that didn't count (`disturbed`) |
| The query log | Off |
| Loading | Not compared: ClickHouse gets its rows through a pipe, gpstiles reads a file |

One difference is left: a ClickHouse question over 60 s ends the variant. Step 30's code, which runs gpstiles, notes such a question and goes on.

## Many clients at once (step 52)

*How many answers a second do 1, 8, 32, 64 or 200 clients get, and how long does the slowest wait?* The results are in [step 52's report](../docs/steps/step-52.md#how-many-clients). To measure it yourself:

```sh
# Counts for more and more clients, on this machine. Repeat --program for more; name=path gives one a name.
python3 bench/step52.py own --program build/gpstiles --small data/build/tdrive-timed.gpt2 --out build/clients.json
# The same questions to gpstiles and to ClickHouse, each in a container with the same limits.
python3 bench/step52.py race --dataset tdrive --file data/build/tdrive-timed.gpt2 --variant bucket-tlz4-2048-small --cpus 4 --out build/race.json
# The tables of the report
python3 bench/step52.py table build/clients.json build/race.json
```

| | |
|---|---|
| The clients | `bench/clients.c`, one small program for all servers. Each client has a connection of its own and asks the next question as soon as it has its answer |
| Every answer is compared | The 600 counts were made from the raw points (step 47's questions). All other answers must be the same as when nobody else asks |
| What counts | Only right answers, whole ones, that came in the measured time. Refused, wrong and lost ones are told beside them, and so are clients that never got an answer |
| Before the clock starts | Each question has been asked at least once |
| The same limits | Both servers get `--cpus` processors and 4 GiB. ClickHouse runs three times: with one thread for a question, which suits many clients; with one for each processor, which suits few; and with one while it answers only as many questions at a time as there are processors, and the others wait (`CREATE WORKLOAD all SETTINGS max_concurrent_queries`). A container stands still for a while when its threads have used up its share of the processors, and then fewer at a time are better for the slowest answers |
| The clients need a processor, too | One, as they are one program with one thread. The table says how much of it they used: from about 0.7 on, part of the time is theirs. They run on the same machine, outside of the containers' limits |

---

## Methodology & Hardware Disclosure

- **Host:** Apple M3 Max MacBook (`Darwin 27.2.0`, `arm64`, 16 cores, 128 GB RAM) running Docker Desktop `29.2.1` (Linux `6.12` VM).
- **Strict cgroup v2 isolation:** every engine container runs sequentially with `--memory=4g --memory-swap=4g --cpus=4 --pids-limit=4096` (`swap=0`, verified via `/sys/fs/cgroup/memory.max == 4294967296` and `memory.swap.max == 0`). Build/ingest containers are stopped and removed before separate query-only containers are launched over a container-local Linux ext4 volume. HTTP/ClickHouse clients run inside a sibling container on an `--internal` Docker bridge (pure Linux loopback/bridge TCP, no macOS host proxy overhead); PostGIS runs its query client inside the PostGIS container over its local Unix socket (`--network none`), and PostGIS `VmHWM` sums live `postgres` processes (including `shared_buffers` overlap).
- **Uniform pre-warm eviction & provenance:** before launching each measured warm container across **all 5 engines on all 3 datasets**, [`bench/evict_check.c`](evict_check.c) evicts `100%` of staged/ingested/pixel-check file pages (`total_pages > 0`, `resident_pages == 0`, recorded in `pre_warm_total_pages` / `pre_warm_resident_pages`) so NO page cached by an earlier staging, ingest, or pixel-verification container can warm-hit or understate the query container's cgroup `memory.peak`. Every build and query row across all three JSONs was produced under one locked harness fingerprint (`bench_sha = 37ef4c0540408c38`), matching `oracle_sha256`, and recorded `image_digests` (`"dirty": true` in the JSONs reflects uncommitted Step 30 harness/doc files in the working tree when the benchmark ran).
- **VM-cold (guest-cold) caveat:** before every cold trial (`120` distinct trials per dataset per engine), the server container is stopped, `evict_check` invokes `posix_fadvise(POSIX_FADV_DONTNEED)` + `mincore()` and asserts `total_pages > 0` and **`resident_pages == 0`** (`0.0%` Linux-VM resident), and the container is restarted cleanly (`gpstiles` also evicts startup metadata pages before issuing the cold query). On macOS Docker Desktop, host macOS can still cache `Docker.raw`, so cold results are explicitly labeled **VM-cold** rather than bare-metal NVMe physical-cold I/O (bare-metal Linux NVMe benchmarking is scheduled as a separate post-v2.0 run).
- **Pre-declared frozen held-out protocol:** before running any held-out query, [`bench/queries.py`](queries.py) froze a commit-reveal seed (`seed = "gpstiles-step30-v2.0-heldout-20261219"`, `sha256 = 031ec071ee6acf9bbf07b5e5b36ec9cf5cfd8bcc036872f667c8c6c496f8fa96`) using a pure SHA-256 counter-PRNG (identical across Python versions and CPUs). Each dataset has **6 non-tile-aligned spatio-temporal classes** (`{wide, city, local} × {1d, 1h}`) × **100 distinct held-out boxes** (`n = 600` shuffled warm queries after a 20-box disjoint control warm-up; first `20` boxes per class = `n = 120` VM-cold trials) plus **18 companion timed pixel-oracle tiles** (`1,179,648` RGBA pixels per dataset). Every manifest binds both its query geometry (`manifest_sha256`) and every oracle answer, time window, and pixel-grid digest (`oracle_sha256`).
- **Independent raw-data oracles (zero `.pts`/`.gpt2` trust for counts & pixel-count grids):**
  - **T-Drive 10.1M** (`queries_tdrive.json`, sha256 `7c82f80e87bd24d4…`, `10,064,891` pts, `time_step=10s`, 79 boundary nudges → `0` edge ambiguity): standalone zero-shared-code C11 streaming scanner [`bench/raw_oracle.c`](raw_oracle.c) over the 8,911 raw `.txt` files.
  - **NYC Taxi 668M** (`queries_nyc.json`, sha256 `25faeb0196d05fe3…`, `668,475,278` pts, `time_step=1800s`, `2009-01-01` to `2011-05-09` = `859` days, 830 boundary nudges): DuckDB reading the 24 raw TLC Parquet files directly (`SET TimeZone='UTC'`, `asinh(tan(...))` Mercator). On Manhattan's dense coordinate grid, `49,567` points remain within the `±2`-world-unit halo across 209/600 main boxes and 10/10 `ctrl_full` boxes after 3 nudge rounds; all 5 engines still agreed with **`0` count mismatches** and both `gpstiles` engines had **`0` pixel mismatches** against the DuckDB raw oracle.
  - **NOAA AIS 1.2B** (`queries_ais.json`, sha256 `f1a8d21442e9058d…`, `1,216,355,854` pts, `time_step=300s`, 29 boundary nudges → `0` edge ambiguity): standalone [`bench/raw_oracle.c`](raw_oracle.c) streaming the 151 raw daily NOAA `.zip` archives. Anchors are **day-stratified** (`64` reservoir-sampled anchors per daily archive across all 151 days).
  - **RGBA pixel verification scope:** raw per-pixel count grids (`256×256` little-endian `uint64` arrays = `524,288` B/tile, `oracle_sha256`-bound) come strictly from the raw-data oracles and are verified on `gpstiles_v2` and `gpstiles_v100` (ClickHouse and PostGIS are count-only); RGB/alpha palette conversion applies `.gpt2`'s per-zoom `max_pixel[z]` (structurally checked by `gpstiles verify` plus `max(tile_pixels) <= max_pixel[z]`).
- **Pinned baselines & images:**
  - `gpstiles_v2`: Stage 7 `HEAD` (`src_fingerprint = 6cc5db459886+8e5e6d544563df33`; built all 3 datasets with `sha256:35d0329ff778…`, served T-Drive 10.1M with `sha256:35d0329ff778…` and AIS 1.2B & NYC 668M with rebuilt image `sha256:cadb33ba194a…` from the exact same `src_fingerprint`), default `--cache-mib 64` (plus secondary `--cache-mib 512` `DONTNEED` ablation on 668M/1.2B).
  - `gpstiles_v100`: tag `v1.0.0` (`28b5fc056b1c7a2d3c58fdb82ac88a5d25f654ae`, image `sha256:d5bc2823b93c…`) over the exact same `.gpt2` wire format.
  - `clickhouse_morton` & `clickhouse_time`: ClickHouse `26.11.20.21` (`@sha256:666c801aabe5…`), `RowBinary` (`24 B/row`) ingest, `OPTIMIZE TABLE ... FINAL` (`1` active part verified), `max_memory_usage=3GiB`, `max_bytes_before_external_sort/group_by=1.5GiB`, `max_threads=4`, `use_query_cache=0`; `clickhouse_morton` uses up to 32 quadtree covering Morton ranges with `EXPLAIN indexes = 1` pruning verified.
  - `postgis`: native ARM64 PostgreSQL `16.16` + PostGIS `3.7.0` (`sha256:91a77a232981…`), `COPY BINARY` → zero-dead-tuple CTAS, `GiST(geom)` + `btree(ts, x, y)` + `BRIN(ts)`, `VACUUM (FREEZE, ANALYZE)`, `shared_buffers=1GB`, `effective_cache_size=3GB`, `work_mem=64MB`, `maintenance_work_mem=512MB`, `jit=off`, `max_parallel_workers_per_gather=4`.
- **Pre-declared timeouts & failure taxonomy (`schema_version = 2`):** `3600s` ingest, `60s` warm, `180s` cold, 10-timeout per-class censoring (triggers after any 10 timeouts in a class), distinct statuses (`ok`, `oom_killed`, `memory_limit`, `ingest_timeout`, `query_timeout`, `disk_limit`, `censored`, `unsupported_query`, `error`). Every engine across all three datasets completed `600/600` warm and `120/120` cold queries with `0` timeouts, `0` OOM kills, and `0` count/pixel mismatches.

---

## 1. 4 GiB (`swap=0`) Build & `gpstiles verify` Proof

Building and streaming-verifying timed `.gpt2` datasets inside a hard `4 GiB` (`swap=0`, 4 CPU) Docker container with `--mem 1536M` and a `20 Hz` in-container sampler (measuring open unlinked external-sort scratch files via `/proc/<pid>/fd`: `172.8 MiB` on T-Drive, `13.70 GiB` on NYC, `24.92 GiB` on AIS). Cgroup `memory.peak` includes reclaimable Linux page cache written during external merge sort and stayed `<= 4,294,967,296` bytes (`4.00 GiB`) on all three builds; anonymous process memory (`anon` peak / `VmHWM`) stayed at `1.51 GiB / 1.50 GiB` on NYC & AIS (`160.0 MiB / 156.1 MiB` on T-Drive) with `oom_kill = 0` throughout.

| Dataset | `--mem` | `--time-step` | Output Size | Build | `anon` Peak / `VmHWM` | `memory.peak` | `oom_kill` | `verify` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| **T-Drive 10.1M** | `1536M` | 10s | **54.9 MiB** | 2.05s | 160.0 MiB / 156.1 MiB | 486.8 MiB | 0 | 0.72s |
| **NYC Taxi 668M** | `1536M` | 1800s | **2.96 GiB** | 145.81s | 1.51 GiB / 1.50 GiB | 4.00 GiB | 0 | 47.79s |
| **NOAA AIS 1.2B** | `1536M` | 300s | **4.88 GiB** | 226.35s | 1.51 GiB / 1.50 GiB | 4.00 GiB | 0 | 79.80s |

All three outputs passed `gpstiles verify` with `checksums=verified` inside the same `4 GiB` (`swap=0`) cap (`verify` peak `6.5 MiB` on T-Drive, `1.63 GiB` on NYC, `4.00 GiB` on AIS):
- **T-Drive 10.1M:** `points=10064891 runs=1` · `superblocks=2458 pyramid_tiles=71 wm_bits=16 wm_chunks=5632` (`5.72 B/pt`)
- **NYC Taxi 668M:** `points=668475278 runs=7` · `superblocks=163202 pyramid_tiles=4376 wm_bits=16 wm_chunks=373040` (`4.76 B/pt` — 40% smaller than untimed v1 `.gpt`)
- **NOAA AIS 1.2B:** `points=1216355854 runs=13` · `superblocks=296962 pyramid_tiles=14163 wm_bits=16 wm_chunks=678784` (`4.30 B/pt` — 46% smaller than untimed v1 `.gpt`, strictly out-of-RAM at `4 GiB`)

---

## 2. NOAA AIS 1.2B (4.88 GiB — Strictly Out-of-RAM at 4 GiB)

Source artifact: [`bench/results/step30/bench_ais.json`](results/step30/bench_ais.json) · manifest [`queries_ais.json`](results/step30/queries_ais.json) (`f1a8d21442e9058d…`). Scales: `wide` (`~z6`), `city` (`~z9`), `local` (`~z12`) × `{1d, 1h}` across 5 months of global/US vessel positions (`1,216,355,854` points, day-stratified anchors).

### Headline (NOAA AIS 1.2B)

| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `gpstiles_v2 (cache 64 MiB)` | ok | 4.88 GiB | n/a | 164.4 MiB | 1.86 GiB | 5.79 / 17.87 / 27.64 (n=600) | 14.18 / 58.00 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v2 (cache 512 MiB)` | ok | 4.88 GiB | n/a | 626.0 MiB | 1.87 GiB | 7.50 / 27.55 / 41.40 (n=600) | 15.72 / 81.21 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v100 (v1.0.0)` | ok | 4.88 GiB | n/a | 17.8 MiB | 3.12 GiB | 97.91 / 519.53 / 749.06 (n=600) | 395.21 / 2011.72 (n=120) | counts + 18/18 tiles OK |
| `clickhouse_morton` | ok | 6.10 GiB | 303.3 | 1.34 GiB | 4.00 GiB | 142.29 / 2274.40 / 3315.17 (n=600) | 148.30 / 2002.91 (n=120) | counts OK |
| `clickhouse_time` | ok | 17.47 GiB | 255.3 | 1.29 GiB | 4.00 GiB | 6.35 / 46.59 / 48.72 (n=600) | 37.17 / 57.10 (n=120) | counts OK |
| `postgis` | ok | 186.43 GiB | 3035.9 | 1.48 GiB | 4.00 GiB | 545.88 / 5731.02 / 9279.36 (n=600) | 529.45 / 6286.65 (n=120) | counts OK |

### Per-class breakdown (NOAA AIS 1.2B)

Warm `p50 / p95` ms (`n = 100`/class) with VM-cold `p50` ms (`n = 20`/class) in parentheses:

| Class | `gpstiles_v2 (cache 64 MiB)` | `gpstiles_v2 (cache 512 MiB)` | `gpstiles_v100 (v1.0.0)` | `clickhouse_morton` | `clickhouse_time` | `postgis` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `wide_1d` | 12.11 / 21.24 (cold 32.20) | 14.90 / 40.71 (cold 60.20) | 347.38 / 746.49 (cold 1136.39) | 958.03 / 2772.24 (cold 872.42) | 41.63 / 48.72 (cold 52.92) | 3413.85 / 5255.73 (cold 3118.89) |
| `wide_1h` | 10.16 / 25.34 (cold 19.28) | 12.47 / 34.43 (cold 35.66) | 121.31 / 303.49 (cold 347.49) | 848.16 / 2690.21 (cold 728.01) | 4.82 / 5.71 (cold 15.10) | 219.19 / 405.34 (cold 181.76) |
| `city_1d` | 6.25 / 16.35 (cold 12.89) | 8.13 / 22.97 (cold 14.26) | 170.99 / 523.28 (cold 597.15) | 143.61 / 452.01 (cold 123.60) | 41.56 / 47.58 (cold 50.92) | 3396.77 / 7957.91 (cold 3091.74) |
| `city_1h` | 5.20 / 11.86 (cold 12.29) | 6.96 / 17.08 (cold 13.51) | 67.07 / 244.12 (cold 353.93) | 148.64 / 557.57 (cold 148.30) | 4.75 / 5.62 (cold 15.16) | 141.06 / 360.13 (cold 145.50) |
| `local_1d` | 2.88 / 8.56 (cold 8.56) | 4.09 / 13.21 (cold 8.35) | 63.32 / 314.01 (cold 394.13) | 27.76 / 111.77 (cold 48.00) | 39.94 / 46.59 (cold 52.04) | 1508.01 / 8579.47 (cold 1882.68) |
| `local_1h` | 2.64 / 7.08 (cold 6.08) | 3.05 / 11.85 (cold 6.38) | 37.19 / 131.70 (cold 156.29) | 22.39 / 102.31 (cold 65.27) | 4.73 / 5.58 (cold 16.38) | 224.13 / 3166.24 (cold 154.33) |

---

## 3. NYC Taxi 668M (2.96 GiB, 4 GiB Cap)

Source artifact: [`bench/results/step30/bench_nyc.json`](results/step30/bench_nyc.json) · manifest [`queries_nyc.json`](results/step30/queries_nyc.json) (`25faeb0196d05fe3…`). Scales: `wide` (`~z10`), `city` (`~z12`), `local` (`~z15`) × `{1d, 1h}` across an **`859`-day span** (`2009-01-01` to `2011-05-09`) concentrated inside one metro area (`668,475,278` pickups and dropoffs).

### Headline (NYC Taxi 668M)

| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `gpstiles_v2 (cache 64 MiB)` | ok | 2.96 GiB | n/a | 195.3 MiB | 2.39 GiB | 13.95 / 43.36 / 58.99 (n=600) | 47.59 / 96.83 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v2 (cache 512 MiB)` | ok | 2.96 GiB | n/a | 735.0 MiB | 2.54 GiB | 13.14 / 42.08 / 62.57 (n=600) | 59.42 / 191.61 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v100 (v1.0.0)` | ok | 2.96 GiB | n/a | 12.8 MiB | 2.59 GiB | 1077.29 / 3701.17 / 4682.56 (n=600) | 2562.83 / 6822.91 (n=120) | counts + 18/18 tiles OK |
| `clickhouse_morton` | ok | 4.50 GiB | 224.0 | 1.54 GiB | 4.00 GiB | 5118.10 / 10091.91 / 11531.88 (n=600) | 5435.32 / 9384.77 (n=120) | counts OK |
| `clickhouse_time` | ok | 7.83 GiB | 158.8 | 1.23 GiB | 4.00 GiB | 3.32 / 7.46 / 8.67 (n=600) | 11.26 / 16.28 (n=120) | counts OK |
| `postgis` | ok | 103.72 GiB | 1623.8 | 1.47 GiB | 4.00 GiB | 781.93 / 8797.95 / 18969.04 (n=600) | 944.49 / 9299.12 (n=120) | counts OK |

### Per-class breakdown (NYC Taxi 668M)

| Class | `gpstiles_v2 (cache 64 MiB)` | `gpstiles_v2 (cache 512 MiB)` | `gpstiles_v100 (v1.0.0)` | `clickhouse_morton` | `clickhouse_time` | `postgis` |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `wide_1d` | 7.37 / 28.18 (cold 36.22) | 5.08 / 22.16 (cold 37.81) | 890.71 / 3046.69 (cold 2214.08) | 9061.30 / 10991.21 (cold 8568.08) | 6.30 / 7.74 (cold 14.71) | 4348.03 / 18969.04 (cold 5194.86) |
| `wide_1h` | 7.97 / 27.36 (cold 29.99) | 5.12 / 26.29 (cold 30.61) | 353.40 / 1162.54 (cold 1228.25) | 8967.58 / 11160.29 (cold 9019.21) | 2.27 / 2.75 (cold 9.82) | 827.62 / 1418.59 (cold 1022.52) |
| `city_1d` | 23.20 / 57.61 (cold 77.97) | 23.66 / 57.59 (cold 130.94) | 3148.34 / 4831.24 (cold 5271.07) | 5035.58 / 8826.27 (cold 5215.07) | 6.39 / 7.82 (cold 15.37) | 2835.68 / 11102.70 (cold 3511.54) |
| `city_1h` | 24.11 / 46.18 (cold 75.36) | 23.56 / 47.31 (cold 130.30) | 1298.94 / 2186.31 (cold 2976.97) | 5847.66 / 7931.25 (cold 5987.50) | 2.21 / 2.73 (cold 9.95) | 476.91 / 1090.66 (cold 516.61) |
| `local_1d` | 13.22 / 27.75 (cold 40.03) | 13.14 / 31.25 (cold 45.10) | 1477.23 / 2962.58 (cold 2937.37) | 250.20 / 637.64 (cold 632.91) | 6.59 / 8.27 (cold 15.25) | 601.51 / 1314.45 (cold 598.11) |
| `local_1h` | 12.01 / 33.94 (cold 47.59) | 12.26 / 33.27 (cold 47.66) | 672.25 / 1581.53 (cold 1889.37) | 244.41 / 735.54 (cold 621.04) | 2.18 / 2.76 (cold 9.84) | 35.18 / 107.34 (cold 87.65) |

---

## 4. T-Drive 10.1M (54.9 MiB, 4 GiB Cap)

Source artifact: [`bench/results/step30/bench_tdrive.json`](results/step30/bench_tdrive.json) · manifest [`queries_tdrive.json`](results/step30/queries_tdrive.json) (`7c82f80e87bd24d4…`). Scales: `wide` (`~z9`), `city` (`~z12`), `local` (`~z14`) × `{1d, 1h}` across 6.2 days of Beijing taxis (`10,064,891` points).

### Headline (T-Drive 10.1M)

| Engine | Status | Disk Size | Ingest (s) | `VmHWM` | `memory.peak` | Warm p50 / p95 / p99 (ms) | VM-Cold p50 / p95 (ms) | Parity |
|---|---|---:|---:|---:|---:|---:|---:|---|
| `gpstiles_v2 (cache 64 MiB)` | ok | 54.9 MiB | n/a | 59.0 MiB | 113.7 MiB | 0.35 / 1.31 / 3.32 (n=600) | 8.61 / 18.38 (n=120) | counts + 18/18 tiles OK |
| `gpstiles_v100 (v1.0.0)` | ok | 54.9 MiB | n/a | 7.3 MiB | 60.9 MiB | 96.34 / 282.65 / 356.27 (n=600) | 164.46 / 380.70 (n=120) | counts + 18/18 tiles OK |
| `clickhouse_morton` | ok | 74.7 MiB | 3.8 | 1.21 GiB | 920.5 MiB | 12.77 / 127.36 / 140.88 (n=600) | 20.54 / 113.48 (n=120) | counts OK |
| `clickhouse_time` | ok | 119.1 MiB | 4.6 | 1.16 GiB | 801.8 MiB | 7.09 / 13.40 / 14.76 (n=600) | 8.74 / 15.36 (n=120) | counts OK |
| `postgis` | ok | 1.54 GiB | 19.3 | 1.16 GiB | 2.64 GiB | 14.85 / 267.52 / 282.66 (n=600) | 117.10 / 630.24 (n=120) | counts OK |

### Per-class breakdown (T-Drive 10.1M)

| Class | `gpstiles_v2 (cache 64 MiB)` | `gpstiles_v100 (v1.0.0)` | `clickhouse_morton` | `clickhouse_time` | `postgis` |
| --- | ---: | ---: | ---: | ---: | ---: |
| `wide_1d` | 0.52 / 1.74 (cold 14.59) | 138.30 / 326.92 (cold 214.48) | 87.76 / 135.03 (cold 100.14) | 10.59 / 14.54 (cold 13.71) | 254.51 / 282.78 (cold 348.00) |
| `wide_1h` | 0.40 / 1.20 (cold 13.34) | 133.18 / 246.39 (cold 234.43) | 94.92 / 139.04 (cold 106.75) | 2.97 / 4.17 (cold 6.11) | 15.22 / 24.98 (cold 189.70) |
| `city_1d` | 0.38 / 1.35 (cold 11.18) | 120.02 / 322.05 (cold 242.72) | 12.79 / 34.39 (cold 24.78) | 10.63 / 13.97 (cold 13.88) | 77.95 / 232.74 (cold 321.91) |
| `city_1h` | 0.40 / 2.07 (cold 8.40) | 142.42 / 321.60 (cold 152.28) | 15.02 / 37.48 (cold 19.08) | 2.99 / 3.99 (cold 5.83) | 3.51 / 14.85 (cold 30.74) |
| `local_1d` | 0.20 / 0.82 (cold 4.68) | 38.44 / 99.23 (cold 96.50) | 6.77 / 9.80 (cold 9.28) | 9.94 / 13.47 (cold 13.07) | 33.84 / 62.33 (cold 116.10) |
| `local_1h` | 0.18 / 0.61 (cold 5.11) | 36.72 / 87.48 (cold 96.51) | 6.44 / 10.14 (cold 11.64) | 3.03 / 4.03 (cold 5.89) | 2.15 / 11.33 (cold 20.62) |

---

## 5. ClickHouse Morton Granule Pruning (`EXPLAIN indexes = 1`)

Verified directly from ClickHouse's query planner on the representative box of each class for `clickhouse_morton`:

| Dataset | Total Granules | `wide_1d` | `wide_1h` | `city_1d` | `city_1h` | `local_1d` | `local_1h` |
|---|---:|---:|---:|---:|---:|---:|---:|
| **T-Drive 10.1M** | 1,229 | 1,086 | 1,084 | 304 | 108 | 25 | 26 |
| **NYC Taxi 668M** | 81,601 | 80,282 | 80,121 | 23,781 | 14,049 | 3,792 | 2,342 |
| **NOAA AIS 1.2B** | 148,481 | 2,697 | 4,826 | 663 | 1,468 | 115 | 150 |

---

## 6. Mechanistic Takeaways & Cache / VM-Cold Analysis

- **Time-first vs Space-first + Wavelet Matrix (`gpstiles_v2` vs `clickhouse_time`):**
  - On **T-Drive 10.1M** (6.2-day span), `gpstiles_v2` beats every engine on all 6 warm classes (`0.35 ms` vs `7.09 ms` `clickhouse_time`, `20.3×` faster; `275×` faster than `v1.0.0`) AND edges `clickhouse_time` on VM-cold median (`8.61` vs `8.74 ms`) at `7.1×–23.8×` lower cgroup peak RAM (`113.7 MiB` vs `801.8 MiB–2.64 GiB`).
  - On **NOAA AIS 1.2B** (5-month global out-of-RAM, `0.0%` Linux-VM resident before warm container start on every engine), `gpstiles_v2 (cache 64 MiB)` beats `clickhouse_time` across aggregate warm p50/p95 (`5.79 / 17.87 ms` vs `6.35 / 46.59 ms`), VM-cold (`14.18 ms` vs `37.17 ms`, `2.6×` faster), all three `1d` classes (`3.4×–13.9×` faster at 64 MiB; `2.8×–9.8×` faster at 512 MiB), and `local_1h`, while beating `v1.0.0` by `16.9×`, `clickhouse_morton` by `24.6×`, and `postgis` by `94.3×` — using **`3.6×` less disk** (`4.88` vs `17.47 GiB`), **`8.0×` less process `VmHWM`** (`164.4 MiB` vs `1.29 GiB`), and **`2.15×` less cgroup `memory.peak`** (`1.86` vs `4.00 GiB`). Only on AIS `wide_1h` (`4.82` vs `10.16 ms`) and `city_1h` (`4.75` vs `5.20 ms`) does `clickhouse_time` edge out `gpstiles_v2`.
  - On **NYC Taxi 668M** (`859`-day span concentrated inside one city), `gpstiles_v2` beats `v1.0.0` by **`77.2×`**, `clickhouse_morton` by **`366.9×`**, and `postgis` by **`56.1×`** (with `35.0×` less disk: `2.96` vs `103.72 GiB`, and `1.68×` lower cgroup `memory.peak`: `2.39` vs `4.00 GiB`). Against `clickhouse_time` (`3.32 / 7.46 ms` aggregate), `gpstiles_v2 (cache 512 MiB)` wins `wide_1d` (`5.08` vs `6.30 ms`), while `clickhouse_time` wins the other 5 classes (and all 6 against `c64`) because a 1-hour slice of an 859-day single-city table is only `0.0049%` of all rows (~32K contiguous rows in a time-sorted table), whereas dense Manhattan boxes decompose into more Morton boundary intervals. The cost of `ORDER BY (ts, morton)` is `2.6×` disk (`7.83 GiB`), `6.4×` process `VmHWM` (`1.23 GiB` vs `195.3 MiB`), `1.68×` cgroup `memory.peak` (`4.00 GiB`), and full-history map tiles scanning the entire table.
- **`--cache-mib 64` (default) vs `--cache-mib 512` (`DONTNEED` ablation) & VM-cold consistency:**
  - Under uniform pre-warm eviction on **AIS 1.2B** (`4.88 GiB` > `4 GiB`), the default `--cache-mib 64` (no `POSIX_FADV_DONTNEED`) outperformed `--cache-mib 512` on warm (`5.79 / 17.87` vs `7.50 / 27.55 ms`), VM-cold (`14.18 / 58.00` vs `15.72 / 81.21 ms`), and process `VmHWM` (`164.4` vs `626.0 MiB`, `3.8×` leaner) at virtually identical cgroup `memory.peak` (`1.86` vs `1.87 GiB`): keeping the checked-data cache small lets Linux's page cache hold ~1.7 GiB of compressed blocks inside the 4 GiB cgroup without `posix_fadvise()` eviction overhead.
  - On **NYC 668M** (`2.96 GiB` < `4 GiB`), `--cache-mib 512` trims warm p50 slightly (`13.14` vs `13.95 ms`, especially `wide_1d`: `5.08` vs `7.37 ms`) by keeping more decompressed WM chunks hot in RAM, while `--cache-mib 64` wins VM-cold (`47.59 / 96.83` vs `59.42 / 191.61 ms`), `VmHWM` (`195.3` vs `735.0 MiB`), and `memory.peak` (`2.39` vs `2.54 GiB`).
  - Bare-metal Linux NVMe testing is still required for physical-cold I/O comparisons free of macOS host `Docker.raw` caching.

---

## 7. Reproduce

```bash
# 1. Regenerate frozen held-out manifests & raw-data pixel/count oracles (requires raw files in data/raw/):
python3 -I -B bench/queries.py --dataset tdrive \
    --out build/step30/queries_tdrive.json --pixels-out build/step30/pixels_tdrive.bin
python3 -I -B bench/queries.py --dataset nyc --allow-residual-ambig \
    --out build/step30/queries_nyc.json --pixels-out build/step30/pixels_nyc.bin
python3 -I -B bench/queries.py --dataset ais \
    --out build/step30/queries_ais.json --pixels-out build/step30/pixels_ais.bin

# 2. 4 GiB (swap=0) build + gpstiles verify proofs:
python3 -I -B bench/run.py --mode build-4g --caps 4g --cpus 4 --mem 1536M --time-step 300 \
    --dataset "NOAA AIS 1.2B" --pts-glob 'data/build/ais-timed/AIS_2023_*.pts' \
    --out-gpt2 data/build/ais-2023-timed.gpt2 --out build/step30/build4g_ais_doc.json

# 3. 4 GiB (swap=0) 5-engine held-out head-to-head (use --cache-mibs 64 for tdrive; 64,512 for nyc/ais):
python3 -I -B bench/run.py --mode held-out --caps 4g --cpus 4 \
    --manifest build/step30/queries_ais.json --pixels build/step30/pixels_ais.bin \
    --gpt2 data/build/ais-2023-timed.gpt2 --pts-glob 'data/build/ais-timed/AIS_2023_*.pts' \
    --build-json build/step30/build4g_ais_doc.json \
    --engines gpstiles_v2,gpstiles_v100,clickhouse_morton,clickhouse_time,postgis \
    --cache-mibs 64,512 --ckpt-dir build/step30/ckpt/ais \
    --out build/step30/bench_ais.json --md build/step30/bench_ais.md

# 4. Format any committed summary JSON back into deterministic GitHub Markdown:
python3 -I -B bench/format_md.py bench/results/step30/bench_ais.json

# 5. Offline validator (verifies all JSONs, README.md, bench/README.md, charts, and multi-arch release reproducibility):
bash tests/validate/step-30.sh
```

---

## 8. Historical v1.0.0 Baseline Benchmarks (Step 23)

All tables below were generated from [`bench/results/`](results) at `v1.0.0` on the same Apple M3 Max MacBook (`arm64`, Docker Desktop `29.2.1`, Linux `6.12` VM, 4 CPUs per container, `swap=0`, verified `resident_pages == 0` VM-cold) and are verified cell-for-cell by [`tests/validate/step-23.sh`](../tests/validate/step-23.sh). Pinned baselines: `gpstiles_v1` (`2a15d228`, pre-v2), `gpstiles_s21` (`38beeb2e`, pre-Step-22), [`e-n-f/datamaps`](https://github.com/e-n-f/datamaps) (`76e620ad`), ClickHouse `26.11.20.21` (`@sha256:666c801a…`), and native ARM64 PostgreSQL `16.16` + PostGIS `3.7.0`.

### 1. Spatial tiles under `2 GiB` and `4 GiB` RAM caps (`swap=0`)

Multi-zoom tile suites (world to zoom 18 on **OSM 2.68B**, 12 tiles; world to zoom 16 on **NYC 668M** and **T-Drive 10.1M**, 8 tiles).

#### 1a. Persistent HTTP server (`gpstiles serve`, isolated Linux `--internal` network)

| Dataset | Cap | Engine | File Size | `RssAnon` / `VmHWM` | `memory.peak` | VM-Cold p50 / tail (ms) | Warm p50 / tail (ms) | Parity |
|---|---:|---|---:|---:|---:|---:|---:|---|
| **OSM 2.68B** | 2 GiB | `gpstiles_v2` | **8.67 GiB** | 23.9 MiB / **25.9 MiB** | **27.6 MiB** | **3.81 / 9.79** (max, n=12) | **2.51 / 7.97** (p95, n=36) | pixels OK |
| **OSM 2.68B** | 2 GiB | `gpstiles_v1` | 19.94 GiB | 268.0 KiB / 1.91 GiB | 2.00 GiB | 9.65 / 3568.49 (max, n=12) | 8.53 / 3102.47 (p95, n=36) | reference (v1) |
| **OSM 2.68B** | 4 GiB | `gpstiles_v2` | **8.67 GiB** | 23.9 MiB / **25.9 MiB** | **27.7 MiB** | **4.00 / 10.03** (max, n=12) | **2.73 / 8.98** (p95, n=36) | pixels OK |
| **OSM 2.68B** | 4 GiB | `gpstiles_v1` | 19.94 GiB | 268.0 KiB / 3.50 GiB | 4.00 GiB | 9.97 / 2605.72 (max, n=12) | 8.61 / 2640.75 (p95, n=36) | reference (v1) |
| **NYC 668M** | 2 GiB | `gpstiles_v2` | **1.54 GiB** | 13.4 MiB / **15.4 MiB** | **16.8 MiB** | **9.39 / 13.23** (max, n=8) | **8.40 / 10.87** (p95, n=40) | pixels OK |
| **NYC 668M** | 2 GiB | `gpstiles_v1` | 4.98 GiB | 264.0 KiB / 1.87 GiB | 2.00 GiB | 135.99 / 801.23 (max, n=8) | 11.19 / 31.57 (p95, n=40) | reference (v1) |
| **T-Drive 10.1M** | 2 GiB | `gpstiles_v2` | **33.0 MiB** | 9.2 MiB / **11.2 MiB** | **12.5 MiB** | **4.05 / 6.30** (max, n=8) | **3.02 / 4.33** (p95, n=40) | pixels OK |
| **T-Drive 10.1M** | 2 GiB | `gpstiles_v1` | 76.8 MiB | 268.0 KiB / 68.2 MiB | 75.1 MiB | 17.86 / 36.97 (max, n=8) | 3.80 / 8.85 (p95, n=40) | count OK |

#### 1b. CLI tile render (`gpstiles render` vs `datamaps-render`, per-invocation process startup)

| Dataset | Cap | Engine | File Size | CLI `VmHWM` (`ru_maxrss`) | `memory.peak` | VM-Cold p50 / tail (ms) | Warm p50 / tail (ms) | Parity |
|---|---:|---|---:|---:|---:|---:|---:|---|
| **OSM 2.68B** | 2 GiB | `gpstiles_v2` | **8.67 GiB** | **16.0 MiB** | **35.3 MiB** | 22.35 / **28.25** (max, n=12) | 16.40 / **21.18** (p95, n=24) | pixels OK |
| **OSM 2.68B** | 2 GiB | `gpstiles_v1` | 19.94 GiB | 1.90 GiB | 2.00 GiB | **9.49** / 6731.63 (max, n=12) | **8.91** / 2779.99 (p95, n=24) | reference (v1) |
| **OSM 2.68B** | 4 GiB | `gpstiles_v2` | **8.67 GiB** | **16.0 MiB** | **35.2 MiB** | 19.12 / **25.67** (max, n=12) | 16.43 / **21.66** (p95, n=24) | pixels OK |
| **OSM 2.68B** | 4 GiB | `gpstiles_v1` | 19.94 GiB | 3.26 GiB | 4.00 GiB | **9.64** / 2619.46 (max, n=12) | **8.30** / 2531.86 (p95, n=24) | reference (v1) |
| **NYC 668M** | 2 GiB | `gpstiles_v2` | **1.54 GiB** | **9.6 MiB** | **15.4 MiB** | **14.89 / 17.45** (max, n=8) | **12.22 / 14.87** (p95, n=24) | pixels OK |
| **NYC 668M** | 2 GiB | `gpstiles_v1` | 4.98 GiB | 1.09 GiB | 2.00 GiB | 175.20 / 2489.77 (max, n=8) | 20.82 / 271.20 (p95, n=24) | reference (v1) |
| **T-Drive 10.1M** | 2 GiB | `gpstiles_v2` | **33.0 MiB** | **9.6 MiB** | **8.8 MiB** | **5.02 / 8.43** (max, n=8) | **4.72 / 6.39** (p95, n=24) | pixels OK |
| **T-Drive 10.1M** | 2 GiB | `gpstiles_v1` | 76.8 MiB | 60.8 MiB | 80.7 MiB | 17.39 / 52.49 (max, n=8) | 5.61 / 10.39 (p95, n=24) | count OK |
| **T-Drive 10.1M** | 2 GiB | `datamaps` | 76.8 MiB | 78.7 MiB | 85.2 MiB | 37.72 / 132.55 (max, n=8) | 14.12 / 41.44 (p95, n=24) | count OK (pixel N/A) |

### 2. Spatial + Time filtering head-to-head at `v1.0.0` (`4 GiB` cap, `swap=0`, before Stage 7)

**Footprint (`10,064,891` timed points, `4 GiB` cap, max across all 9 queries):**

| Engine | Disk Size | Max `VmHWM` | Max `memory.peak` (incl. page cache) | Ingest (s) | RSS Scope |
|---|---:|---:|---:|---:|---|
| `gpstiles_v2` | **54.9 MiB** | **28.6 MiB** | **57.3 MiB** | n/a | `gpstiles serve` PID 1 `/proc/1/status` |
| `clickhouse_morton` | 74.7 MiB | 1.02 GiB | 646.5 MiB | 3.0 | all `clickhouse` processes (query-only container) |
| `clickhouse_time` | 119.1 MiB | 1003.1 MiB | 582.6 MiB | 3.1 | all `clickhouse` processes (query-only container) |
| `postgis` | 1.54 GiB (`28.8×`) | 755.2 MiB | 1.38 GiB (`24.7×`) | 20.9 | sum of 6 live `postgres` processes (postmaster + bg + backend; includes `shared_buffers` overlap) |

| Query (3 spatial scales × 3 time windows) | `gpstiles_v2` `/count` warm (tile / VM-cold) ms | `clickhouse_morton` warm (VM-cold) ms | `clickhouse_time` warm (VM-cold) ms | `postgis` warm (VM-cold) ms | Exact Count |
|---|---:|---:|---:|---:|---:|
| World · Full span | **0.14** (tile 0.38 / cold 1.38, n=20) | 45.23 (cold 52.77, n=20) | 21.60 (cold 27.05, n=20) | 320.17 (cold 414.86, n=20) | 10,064,891 |
| World · 1 Day | **2.12** (tile 5.82 / cold 23.00, n=20) | 46.38 (cold 57.28, n=20) | 5.14 (cold 9.37, n=20) | 293.99 (cold 397.34, n=20) | 1,603,706 |
| World · 1 Hour | 2.24 (tile **1.94** / cold 47.18, n=20) | 44.95 (cold 53.37, n=20) | **1.95** (cold 5.30, n=20) | 15.04 (cold 350.39, n=20) | 89,843 |
| Beijing Ring · Full span | **2.40** (tile 3.41 / cold 11.65, n=20) | 86.98 (cold 108.00, n=20) | 37.79 (cold 46.64, n=20) | 305.10 (cold 398.10, n=20) | 7,388,907 |
| Beijing Ring · 1 Day | 256.02 (tile 27.44 / cold 374.73, n=20) | 86.68 (cold 105.69, n=20) | **7.47** (cold 13.34, n=20) | 282.32 (cold 377.90, n=20) | 1,132,149 |
| Beijing Ring · 1 Hour | 217.06 (tile 20.19 / cold 301.89, n=20) | 86.84 (cold 108.00, n=20) | **2.33** (cold 5.66, n=20) | 14.52 (cold 263.26, n=20) | 78,253 |
| Central Grid · Full span | **2.66** (tile 3.76 / cold 11.46, n=20) | 22.18 (cold 31.49, n=20) | 38.18 (cold 51.49, n=20) | 147.72 (cold 1163.44, n=20) | 1,529,625 |
| Central Grid · 1 Day | 609.61 (tile 18.31 / cold 614.89, n=20) | 21.68 (cold 31.14, n=20) | **7.53** (cold 14.19, n=20) | 116.56 (cold 957.42, n=20) | 221,696 |
| Central Grid · 1 Hour | 492.15 (tile 12.26 / cold 674.60, n=20) | 21.22 (cold 31.97, n=20) | **2.39** (cold 6.18, n=20) | 5.46 (cold 513.72, n=20) | 16,861 |

### 3. HTTP/1.1 server, indexed PNG, `304`, and export concurrency (`2 GiB` cap)

Real **T-Drive 10.1M** central Beijing tile `11/1686/776` (`1,849,140` pts, `33,090` lit pixels from [Step 22](../docs/steps/step-22.md)), measured over a Linux `--internal` Docker network from a sibling client container (`n=200` sequential, `n=200` `304`, `64` tiles 8 in flight idle & under 4 pinned exports). Note: Step 27 subsequently moved strong `304` checks inline onto the reactor (`≤ 0.1 ms` p50, 0 `pread`s, `> 20K QPS`).

| Engine | PNG Bytes | Sequential p50 / p99 (ms, n=200) | Seq QPS | `If-None-Match` → `304` p50 / p99 (QPS, n=200) | 64 Tiles (8 in Flight) Idle p50 / p95 (QPS, n=64) | 64 Tiles (8 in Flight) Under 4 Exports p50 / p95 (QPS, n=64) | Isolation Ratio |
|---|---:|---:|---:|---:|---:|---:|---:|
| **`gpstiles_v2` (keep-alive)** | **34,118 B** (`-35.0%`) | **3.10 / 3.56** | **319** | **3.07 / 3.36 ms (324 QPS)** (`0 B`) | **3.85 / 6.70 ms (1634 QPS)** | **5.64 / 12.26 ms (1146 QPS)** | **1.83×** |
| `gpstiles_s21` (`38beeb2e`, close) | 52,467 B | 6.84 / 7.58 | 145 | unsupported | 8.15 / 13.62 ms (841 QPS) | 7.87 / 38.03 ms (597 QPS) | 2.79× |
| `gpstiles_v1` (`2a15d228`, close) | 52,467 B | 8.17 / 9.27 | 122 | unsupported | 9.34 / 45.12 ms (508 QPS) | 9.40 / 37.34 ms (544 QPS) | 0.83× |
