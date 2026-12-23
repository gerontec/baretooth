# Radio settings swept on the C3 radio model

Paging and streaming results from the host simulator `host/sim_c3.c` for a range of radio settings (scheduling lead,
pairs in flight, latency) and speaker types. `make -C host sweep` prints the first table again (to
`host/build/stage3-sweep.md`).

| C3 radio (from paging on) | speaker | result | page->conn ms | kbps | refused late/full |
|---|---|---|---|---|---|
| C6-like: lead 192, 2 pairs, lat 0 | normal | pass | 28 | 289.9 | 0/0 |
| C6-like: lead 192, 2 pairs, lat 0 | --n1 | pass | 347 | 299.6 | 0/0 |
| completion latency 100 us | normal | pass | 28 | 290.0 | 0/0 |
| completion latency 100 us | --n1 | pass | 347 | 299.6 | 0/0 |
| completion latency 200 us | normal | pass | 28 | 290.1 | 0/0 |
| completion latency 200 us | --n1 | pass | 347 | 299.6 | 0/0 |
| completion latency 250 us | normal | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| completion latency 250 us | --n1 | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| completion latency 300 us | normal | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| completion latency 300 us | --n1 | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| completion latency 400 us | normal | FAIL: ACL Connection established over the air | 5500 | - | 0/0 |
| completion latency 400 us | --n1 | FAIL: ACL Connection established over the air | 5500 | - | 0/0 |
| completion latency 600 us | normal | FAIL: ACL Connection established over the air | 5500 | - | 0/0 |
| completion latency 600 us | --n1 | FAIL: ACL Connection established over the air | 5500 | - | 0/0 |
| completion latency 1000 us | normal | FAIL: ACL Connection established over the air | 5500 | - | 0/0 |
| completion latency 1000 us | --n1 | FAIL: ACL Connection established over the air | 5500 | - | 0/0 |
| latency 200 us, 1 pair | normal | pass | 22 | 297.8 | 0/13 |
| latency 200 us, 1 pair | --n1 | pass | 180 | 304.5 | 0/133 |
| latency 300 us, 1 pair | normal | FAIL: ACL Connection established over the air | 5502 | - | 0/2201 |
| latency 300 us, 1 pair | --n1 | FAIL: ACL Connection established over the air | 5502 | - | 0/2201 |
| lead 300 us | normal | pass | 28 | 289.9 | 0/0 |
| lead 300 us | --n1 | pass | 347 | 299.6 | 0/0 |
| lead 400 us | normal | pass | 28 | 289.9 | 0/0 |
| lead 400 us | --n1 | pass | 347 | 299.6 | 0/0 |
| lead 450 us | normal | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| lead 450 us | --n1 | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| lead 500 us | normal | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| lead 500 us | --n1 | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| lead 625 us | normal | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| lead 625 us | --n1 | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| lead 1000 us | normal | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| lead 1000 us | --n1 | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| grid 5 us (peer tolerates 10) | normal | pass | 28 | 289.9 | 0/0 |
| grid 5 us (peer tolerates 10) | --n1 | pass | 347 | 299.6 | 0/0 |
| grid 20 us (peer tolerates 10) | normal | pass | 28 | 289.9 | 0/0 |
| grid 20 us (peer tolerates 10) | --n1 | pass | 347 | 299.6 | 0/0 |
| grid 50 us (peer tolerates 10) | normal | pass | 28 | 289.9 | 0/0 |
| grid 50 us (peer tolerates 10) | --n1 | pass | 347 | 299.6 | 0/0 |
| grid 100 us (peer tolerates 10) | normal | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| grid 100 us (peer tolerates 10) | --n1 | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| even MHz only | normal | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |
| even MHz only | --n1 | FAIL: ACL Connection established over the air | 5502 | - | 0/0 |

| streaming only (after encryption) | result | kbps |
|---|---|---|
| --lat 0 | PASS | 289.9 |
| --lat 300 | PASS | 273.7 |
| --lat 600 | PASS | 273.9 |
| --lat 1000 | PASS | 274.2 |
| --lat 1500 | FAIL | 207.2 |
| --lead 500 | PASS | 273.5 |
| --lead 1000 | PASS | 273.5 |

| paging at completion latency 400 us | result | page->conn ms |
|---|---|---|
| speaker page scan window 18 slots | FAIL | 5500 |
| speaker page scan window 36 slots | PASS | 37 |
| speaker page scan window 64 slots | PASS | 37 |
| speaker page scan window 128 slots | PASS | 37 |

| speaker that answers an FHS as if it were an ID (--alias) | result | page->conn ms |
|---|---|---|
| --alias | PASS | 28 |
| --alias --n1 | FAIL | 5502 |
| --alias --n1 --spec 0 | PASS | 180 |
