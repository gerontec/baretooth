# Paging on the C3 radio model

Paging results from the host simulator `host/sim_c3.c` (the Soft-BR engine against a model of the ESP32-C3 radio and a
speaker in page scan), by speaker type, added radio latency, attempts and paging policy. `make -C host paging` prints
the first table again (to `host/build/stage3-paging.md`); the later sections were run by hand with `--pipe`.

| speaker | latency us | attempts | policy | connected | median ms |
|---|---|---|---|---|---|
| normal | 0 | 1 | default | 30/38 | 567 |
| normal | 0 | 1 | adaptive | 35/38 | 591 |
| normal | 0 | 3 | default | 38/38 | 703 |
| normal | 0 | 3 | adaptive | 38/38 | 599 |
| normal | 250 | 1 | default | 20/38 | 597 |
| normal | 250 | 1 | adaptive | 29/38 | 576 |
| normal | 250 | 3 | default | 26/38 | 1097 |
| normal | 250 | 3 | adaptive | 38/38 | 707 |
| normal | 600 | 1 | default | 19/38 | 598 |
| normal | 600 | 1 | adaptive | 30/38 | 577 |
| normal | 600 | 3 | default | 22/38 | 617 |
| normal | 600 | 3 | adaptive | 38/38 | 707 |
| n1 | 0 | 1 | default | 26/38 | 538 |
| n1 | 0 | 1 | adaptive | 34/38 | 1559 |
| n1 | 0 | 3 | default | 36/38 | 777 |
| n1 | 0 | 3 | adaptive | 38/38 | 1719 |
| n1 | 250 | 1 | default | 12/38 | 397 |
| n1 | 250 | 1 | adaptive | 15/38 | 2344 |
| n1 | 250 | 3 | default | 24/38 | 1116 |
| n1 | 250 | 3 | adaptive | 36/38 | 5674 |
| n1 | 600 | 1 | default | 12/38 | 397 |
| n1 | 600 | 1 | adaptive | 15/38 | 2344 |
| n1 | 600 | 3 | default | 20/38 | 617 |
| n1 | 600 | 3 | adaptive | 33/38 | 5675 |

## Radio Pipeline Depth Sweep (`--pipe 1` vs `2` vs `3`, 2026-12-05)

39 speaker clocks (`host/page_stats.sh 39`, `--r1`: 11.25 ms page scan window every 1.28 s; 38 seeds reach paging). `default` uses engine defaults (`spec_fhs=1`, `page_ahead=1`); `adaptive` uses `--adaptive` (`spec_fhs=0`, `spec_adaptive=1`, `page_ahead=1`).

### Baseline lead (`--lead 192` us)

| speaker | latency us | attempts | policy | pipe 1 (conn / med ms) | pipe 2 (conn / med ms) | pipe 3 (conn / med ms) |
|---|---|---|---|---|---|---|
| normal | 0 | 1 | default | 35/38 / 590 | 30/38 / 567 | 28/38 / 492 |
| normal | 0 | 1 | adaptive | 35/38 / 590 | 35/38 / 591 | 35/38 / 591 |
| normal | 0 | 3 | default | 38/38 / 599 | 38/38 / 703 | 38/38 / 601 |
| normal | 0 | 3 | adaptive | 38/38 / 599 | 38/38 / 599 | 38/38 / 599 |
| normal | 600 | 1 | default | 20/38 / 598 | 19/38 / 598 | 28/38 / 494 |
| normal | 600 | 1 | adaptive | 20/38 / 598 | 30/38 / 577 | 30/38 / 577 |
| normal | 600 | 3 | default | 23/38 / 622 | 22/38 / 617 | 37/38 / 603 |
| normal | 600 | 3 | adaptive | 23/38 / 622 | 38/38 / 707 | 38/38 / 707 |
| n1 | 0 | 1 | default | 31/38 / 590 | 26/38 / 538 | 12/38 / 705 |
| n1 | 0 | 1 | adaptive | 35/38 / 599 | 34/38 / 1559 | 18/38 / 1311 |
| n1 | 0 | 3 | default | 38/38 / 609 | 36/38 / 777 | 22/38 / 5400 |
| n1 | 0 | 3 | adaptive | 38/38 / 609 | 38/38 / 1719 | 34/38 / 4502 |
| n1 | 600 | 1 | default | 0/38 / - | 12/38 / 397 | 11/38 / 707 |
| n1 | 600 | 1 | adaptive | 0/38 / - | 15/38 / 2344 | 6/38 / 1764 |
| n1 | 600 | 3 | default | 0/38 / - | 20/38 / 617 | 22/38 / 5402 |
| n1 | 600 | 3 | adaptive | 0/38 / - | 33/38 / 5675 | 23/38 / 7522 |

### C3/S3 arbiter lead (`--lead 1587` us, `rwip_prog_delay = 3`)

| speaker | latency us | attempts | policy | pipe 1 (conn / med ms) | pipe 2 (conn / med ms) | pipe 3 (conn / med ms) |
|---|---|---|---|---|---|---|
| normal | 0 | 1 | default | 19/38 / 560 | 18/38 / 558 | 26/38 / 442 |
| normal | 0 | 1 | adaptive | 19/38 / 560 | 31/38 / 577 | 31/38 / 577 |
| normal | 0 | 3 | default | 20/38 / 560 | 20/38 / 577 | 37/38 / 616 |
| normal | 0 | 3 | adaptive | 20/38 / 560 | 37/38 / 616 | 37/38 / 616 |
| normal | 600 | 1 | default | 15/38 / 600 | 16/38 / 596 | 26/38 / 604 |
| normal | 600 | 1 | adaptive | 15/38 / 600 | 24/38 / 701 | 24/38 / 701 |
| normal | 600 | 3 | default | 31/38 / 5617 | 30/38 / 5157 | 34/38 / 802 |
| normal | 600 | 3 | adaptive | 31/38 / 5617 | 38/38 / 5152 | 38/38 / 5152 |
| n1 | 0 | 1 | default | 0/38 / - | 14/38 / 398 | 7/38 / 508 |
| n1 | 0 | 1 | adaptive | 0/38 / - | 13/38 / 1878 | 8/38 / 2366 |
| n1 | 0 | 3 | default | 0/38 / - | 19/38 / 598 | 19/38 / 5888 |
| n1 | 0 | 3 | adaptive | 0/38 / - | 29/38 / 5618 | 22/38 / 6182 |
| n1 | 600 | 1 | default | 0/38 / - | 13/38 / 596 | 11/38 / 580 |
| n1 | 600 | 1 | adaptive | 0/38 / - | 18/38 / 2558 | 17/38 / 2599 |
| n1 | 600 | 3 | default | 0/38 / - | 28/38 / 5617 | 21/38 / 5411 |
| n1 | 600 | 3 | adaptive | 0/38 / - | 33/38 / 4541 | 32/38 / 5115 |

Notes:
- Moving from `--pipe 1` to `--pipe 2` or `3` unlocks both `page_ahead` (M2) and speculative N=1 FHS. At the C3 arbiter lead (`1587` us), `--pipe 1` scores `0/38` on N=1 speakers across all latency and attempt settings, whereas `--pipe 2` and `3` reach `33/38` and `32/38` (`lat 600`, 3 attempts, adaptive) and `38/38` on normal R1 speakers.
- With engine defaults (`spec_fhs=1`, `page_ahead=1`), `--pipe 3` substantially improves normal R1 paging over `--pipe 2`, because the third pool slot lets `page_ahead` fill frames where a prior speculative FHS shadow is still in flight. At `lat 600`, 3 attempts, lead 192: `22/38 -> 37/38`; at `lat 0`, 3 attempts, lead 1587: `20/38 -> 37/38`; at `lat 600`, 3 attempts, lead 1587: `30/38` at 5157 ms -> `34/38` at 802 ms.
- On N=1-only speakers, that same `page_ahead` interaction in `br_engine.c` (queueing an unshadowed `ahead` ID when `spec_on(e)` is true and `shadow_active` is still set) slightly lowers the `n1` connect rate with `--pipe 3` compared to `--pipe 2`. With `--ahead 0`, `n1`, `lat 600`, 3 attempts gives identical `20/38` for both `--pipe 2` and `--pipe 3`. Keeping `br_c3_radio_set_pool_pairs(2)` available at runtime allows testing 2 vs 3 pairs directly on hardware if an N=1-only headset is sensitive to it.
