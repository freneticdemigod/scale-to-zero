# Results

kernel 7.0.0-44-generic, 256 MiB server, 15 trials per cell, page-cluster 3, measured 2027-01-01.

## First request: tiny

| mode | median ms | min | max | resident MiB before | swap MiB before | prefetch ms (median) |
|---|---|---|---|---|---|---|
| warm | 0.2 | 0.2 | 0.4 | 258 | 0 | - |
| freeze | 0.3 | 0.2 | 0.5 | 258 | 0 | - |
| cold | 18.3 | 1.4 | 368.6 | 1 | 257 | - |
| before | 563.7 | 490.0 | 635.8 | 1 | 257 | 563 |
| during | 2.3 | 1.5 | 67.8 | 1 | 257 | 550 |

## First request: 10% random

| mode | median ms | min | max | resident MiB before | swap MiB before | prefetch ms (median) |
|---|---|---|---|---|---|---|
| warm | 0.5 | 0.3 | 0.6 | 258 | 0 | - |
| freeze | 0.5 | 0.3 | 0.7 | 258 | 0 | - |
| cold | 528.5 | 478.2 | 625.1 | 1 | 257 | - |
| before | 572.1 | 483.6 | 740.5 | 1 | 257 | 571 |
| during | 82.3 | 46.0 | 244.2 | 1 | 257 | 536 |

## First request: 100% sequential

| mode | median ms | min | max | resident MiB before | swap MiB before | prefetch ms (median) |
|---|---|---|---|---|---|---|
| warm | 0.8 | 0.6 | 1.6 | 258 | 0 | - |
| freeze | 0.9 | 0.6 | 1.3 | 258 | 0 | - |
| cold | 804.0 | 522.8 | 933.9 | 1 | 257 | - |
| before | 573.6 | 468.5 | 949.4 | 1 | 257 | 572 |
| during | 580.0 | 477.1 | 934.5 | 1 | 257 | 580 |
