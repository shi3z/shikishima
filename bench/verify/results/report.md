## Single-GPU evidence (engine process, every configuration)

| run | process-visible GPUs (Level Zero) | engine queue device (PCI / UUID) | queues | /dev/dri opened | xe fdinfo pdev | process VRAM MiB | process ccs busy % | CPU % of one core | threads |
|---|---|---|---|---|---|---|---|---|---|
| orig_old | n/a (no DEVINFO) | n/a | n/a | /dev/dri/renderD128 | 0000:03:00.0 | 18653 | 94.8 | 95 | 3 |
| old31 | 1 | 0000:03:00.0 / 868011e2000000000300000000000000 | main 1, side 0 | /dev/dri/renderD128 | 0000:03:00.0 | 18653 | 94.9 | 95 | 3 |
| old63 | 1 | 0000:03:00.0 / 868011e2000000000300000000000000 | main 1, side 0 | /dev/dri/renderD128 | 0000:03:00.0 | 18653 | 95.2 | 95 | 3 |
| new31 | 1 | 0000:03:00.0 / 868011e2000000000300000000000000 | main 1, side 0 | /dev/dri/renderD128 | 0000:03:00.0 | 18653 | 94.2 | 94 | 3 |
| new63 | 1 | 0000:03:00.0 / 868011e2000000000300000000000000 | main 1, side 0 | /dev/dri/renderD128 | 0000:03:00.0 | 18653 | 92.6 | 93 | 3 |
| new63_nodiag | n/a (no DEVINFO) | n/a | n/a | /dev/dri/renderD128 | 0000:03:00.0 | 18653 | 94.1 | 94 | 3 |
| x_old31 | n/a (no DEVINFO) | n/a | n/a | /dev/dri/renderD128 | 0000:03:00.0 | 18895 | 80.1 | 98 | 3 |
| x_old63 | n/a (no DEVINFO) | n/a | n/a | /dev/dri/renderD128 | 0000:03:00.0 | 18793 | 80.8 | 98 | 3 |
| x_new31 | n/a (no DEVINFO) | n/a | n/a | /dev/dri/renderD128 | 0000:03:00.0 | 18839 | 79.4 | 98 | 3 |
| x_new63 | n/a (no DEVINFO) | n/a | n/a | /dev/dri/renderD128 | 0000:03:00.0 | 18737 | 78.1 | 99 | 3 |

## Both GPUs during each run (gpustat: Sysman VRAM, GT busy = 1 - C6 residency, card power from hwmon energy; 250 ms samples)

| run | GPU | VRAM max MiB | GT busy % (mean) | power W mean / max | max MHz | samples |
|---|---|---|---|---|---|---|
| orig_old | 0000:03:00.0 | 18760 | 95.4 | 113.0 / 126.9 | 2400 | 48 |
| orig_old | 0000:08:00.0 | 40 | 0.1 | 31.0 / 31.4 | 0 | 48 |
| old31 | 0000:03:00.0 | 18760 | 94.7 | 112.6 / 126.5 | 2400 | 48 |
| old31 | 0000:08:00.0 | 40 | 0.1 | 31.0 / 31.3 | 0 | 48 |
| old63 | 0000:03:00.0 | 18760 | 93.9 | 110.9 / 126.3 | 2400 | 51 |
| old63 | 0000:08:00.0 | 40 | 0.1 | 31.1 / 31.5 | 0 | 51 |
| new31 | 0000:03:00.0 | 18760 | 94.3 | 111.6 / 127.3 | 2400 | 43 |
| new31 | 0000:08:00.0 | 40 | 0.1 | 31.1 / 31.3 | 0 | 43 |
| new63 | 0000:03:00.0 | 18760 | 92.1 | 109.1 / 125.5 | 2400 | 44 |
| new63 | 0000:08:00.0 | 40 | 0.1 | 31.0 / 31.4 | 0 | 44 |
| new63_nodiag | 0000:03:00.0 | 18760 | 94.1 | 110.8 / 125.6 | 2400 | 43 |
| new63_nodiag | 0000:08:00.0 | 40 | 0.1 | 31.1 / 31.4 | 0 | 43 |
| x_old31 | 0000:03:00.0 | 18919 | 95.8 | 101.1 / 124.8 | 2400 | 74 |
| x_old31 | 0000:08:00.0 | 40 | 0.1 | 31.0 / 31.3 | 0 | 74 |
| x_old63 | 0000:03:00.0 | 18876 | 95.3 | 101.1 / 124.6 | 2400 | 74 |
| x_old63 | 0000:08:00.0 | 40 | 0.1 | 31.0 / 31.5 | 0 | 74 |
| x_new31 | 0000:03:00.0 | 18948 | 95.0 | 99.4 / 124.6 | 2400 | 70 |
| x_new31 | 0000:08:00.0 | 40 | 0.1 | 31.0 / 31.5 | 0 | 70 |
| x_new63 | 0000:03:00.0 | 18883 | 95.5 | 99.4 / 125.7 | 2400 | 68 |
| x_new63 | 0000:08:00.0 | 40 | 0.1 | 31.0 / 31.4 | 0 | 68 |
| x_new63_lib0 | 0000:03:00.0 | 18991 | 94.6 | 98.6 / 125.6 | 2400 | 69 |
| x_new63_lib0 | 0000:08:00.0 | 40 | 0.1 | 31.0 / 31.4 | 0 | 69 |

## llamaperf-bench 1.1.0 standard-1 (genTps per measured request; median; one line per repeat of the serve stage)

| configuration | runs | median | median of medians |
|---|---|---|---|
| orig_old | 182.0 317.8 188.2 318.1 182.6 / 179.1 180.5 181.9 183.7 316.9 / 185.7 186.8 318.7 194.1 183.0 | 188.20, 181.88, 186.77 | 186.77 |
| old31 | 316.2 183.0 316.2 187.4 185.4 / 185.9 194.9 179.7 205.1 191.5 / 191.0 317.6 192.7 193.3 181.7 | 187.41, 191.47, 192.73 | 191.47 |
| old63 | 317.1 182.9 188.0 185.8 187.9 / 186.8 177.6 182.6 188.4 185.7 / 318.2 192.4 188.5 317.6 197.0 | 187.89, 185.69, 196.97 | 187.89 |
| new31 | 228.7 227.7 381.9 227.7 381.5 / 381.5 226.6 226.7 228.7 225.3 / 224.8 381.2 228.7 225.5 229.6 | 228.75, 226.70, 228.69 | 228.69 |
| new63 | 448.5 243.5 242.6 251.9 241.9 / 247.4 247.2 247.6 245.3 246.6 / 246.0 244.5 244.5 244.7 244.4 | 243.51, 247.17, 244.47 | 244.47 |
| new63_nodiag | 242.5 244.5 246.7 245.7 243.7 / 241.9 243.2 241.9 242.8 245.3 / 242.6 248.1 246.2 245.1 245.0 | 244.53, 242.81, 245.14 | 244.53 |

## xi-run, std prompt (fixed), 256 tokens, decode-only median of 5 (+1 warm-up), same library / binary / GPU

| configuration | tok/s | output == plain |
|---|---|---|
| plain | 99.1 | (reference) |
| new31 | 231.6 | yes |
| new63 | 249.2 | yes |
| new63_lib0 | 249.2 | yes |
| new63_noctx | 231.4 | yes |
| new63_nodspark | 253.8 | yes |
| new63_nomargin | 249.4 | yes |
| new63_notrim | 241.3 | yes |
| old31 | 198.0 | yes |
| old31_nodspark | 217.8 | yes |
| old63 | 199.2 | yes |

## Old vs new scheduler: per-request round statistics (llamaperf requests through xi-serve, warm-up dropped; and xi-run std runs)

| metric | old31 | old63 | new31 | new63 | x_old31 | x_new63 |
|---|---|---|---|---|---|---|
| requests averaged | 1 | 1 | 1 | 1 | 1 | 1 |
| plain rounds | 49.0 | 52.0 | 1.0 | 52.0 | 50.0 | 53.0 |
| copy rounds | 9.0 | 9.0 | 11.0 | 8.0 | 8.0 | 5.0 |
| DSpark rounds (K>0) | 10.0 | 9.0 | 2.0 | 3.0 | 10.0 | 4.0 |
| DSpark drafted, K trimmed to 0 (run as plain) | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 | 0.0 |
| verify passes (T>1) | 19.0 | 18.0 | 13.0 | 11.0 | 18.0 | 9.0 |
| rejections (acc < K) | 11.0 | 11.0 | 2.0 | 6.0 | 11.0 | 4.0 |
| candidate tokens verified | 286.0 | 275.0 | 251.0 | 210.0 | 251.0 | 207.0 |
| accepted copy tokens | 163.0 | 169.0 | 238.0 | 190.0 | 169.0 | 190.0 |
| accepted DSpark tokens | 24.0 | 16.0 | 3.0 | 2.0 | 18.0 | 3.0 |
| committed tokens | 255.0 | 255.0 | 255.0 | 255.0 | 255.0 | 255.0 |
| target passes (plain + verify + K=0) | 68.0 | 70.0 | 14.0 | 63.0 | 68.0 | 62.0 |
| drafts (DSpark rounds incl. K=0) | 10.0 | 9.0 | 2.0 | 3.0 | 10.0 | 4.0 |
| mean accepted run per verify | 9.84 | 10.28 | 18.54 | 17.45 | 10.39 | 21.44 |
| ms verify/forward | 1300.5 | 1292.3 | 651.0 | 1022.5 | 1225.2 | 1000.4 |
| ms draft | 61.6 | 49.2 | 12.3 | 19.8 | 61.6 | 23.2 |
| ms ingest | 1.0 | 1.5 | 0.4 | 0.4 | 1.0 | 0.6 |
| ms commit | 3.5 | 3.4 | 2.5 | 2.3 | 3.5 | 1.9 |
| ms decision | 0.3 | 0.6 | 0.1 | 0.2 | 0.3 | 0.2 |
| ms in plain rounds | 504.6 | 536.0 | 10.1 | 535.1 | 513.2 | 546.1 |
| ms in copy rounds | 535.9 | 534.3 | 608.6 | 441.3 | 462.4 | 389.7 |
| ms in DSpark rounds | 326.4 | 276.8 | 47.5 | 68.8 | 315.9 | 90.5 |
| ms total (host wall incl. sync) | 1366.9 | 1347.1 | 666.2 | 1045.2 | 1291.5 | 1026.2 |
| tok/s from round times | 186.6 | 189.3 | 382.8 | 244.0 | 197.4 | 248.5 |

Round logs (XI_ROUND_LOG) are rewritten per request: columns hold the last request of the run (xi-run: the 6 runs of the fixed prompt give the same tokens).

### Every llamaperf request (xi-serve per-request counters, warm-up request dropped; prompts carry a random nonce)

| configuration | requests | plain rounds | copy rounds | DSpark rounds | proposed tokens | accepted copy | accepted DSpark | accepted / proposed |
|---|---|---|---|---|---|---|---|---|
| orig_old | 15 | 34.4 | 10.0 | 9.1 | 296.5 | 182.1 | 22.7 | 0.69 |
| old31 | 15 | 39.7 | 9.2 | 9.0 | 277.1 | 178.5 | 20.7 | 0.72 |
| old63 | 15 | 39.5 | 9.4 | 9.1 | 284.9 | 177.8 | 21.8 | 0.70 |
| new31 | 15 | 36.8 | 10.3 | 3.7 | 219.7 | 200.7 | 3.5 | 0.93 |
| new63 | 15 | 48.5 | 5.9 | 3.7 | 211.5 | 193.3 | 3.6 | 0.93 |
| new63_nodiag | 15 | 51.7 | 6.1 | 3.9 | 209.5 | 190.1 | 3.1 | 0.92 |

### Time saved against plain decoding, by round kind (xi-run std, measured round times; plain step = mean plain-round time of the run)

| run | kind | rounds | committed tokens | ms | ms the same tokens cost as plain steps | saved ms |
|---|---|---|---|---|---|---|
| x_old31 | plain | 50 | 50 | 513.2 | 513.2 | +0.0 |
| x_old31 | copy | 8 | 177 | 462.4 | 1816.8 | +1354.4 |
| x_old31 | dspark | 10 | 28 | 315.9 | 287.4 | -28.5 |
| x_old31 | all (plain step 10.26 ms) | 68 | 255 | 1291.5 | | +1325.9 |
| x_old63 | plain | 50 | 50 | 513.5 | 513.5 | +0.0 |
| x_old63 | copy | 8 | 177 | 462.6 | 1817.8 | +1355.2 |
| x_old63 | dspark | 10 | 28 | 309.0 | 287.6 | -21.4 |
| x_old63 | all (plain step 10.27 ms) | 68 | 255 | 1285.1 | | +1333.8 |
| x_new31 | plain | 53 | 53 | 546.7 | 546.7 | +0.0 |
| x_new31 | copy | 8 | 195 | 464.5 | 2011.4 | +1546.9 |
| x_new31 | dspark | 4 | 7 | 92.1 | 72.2 | -19.9 |
| x_new31 | all (plain step 10.31 ms) | 65 | 255 | 1103.2 | | +1527.0 |
| x_new63 | plain | 53 | 53 | 546.1 | 546.1 | +0.0 |
| x_new63 | copy | 5 | 195 | 389.7 | 2009.1 | +1619.4 |
| x_new63 | dspark | 4 | 7 | 90.5 | 72.1 | -18.4 |
| x_new63 | all (plain step 10.30 ms) | 62 | 255 | 1026.2 | | +1601.0 |

Accepted run length per verify pass (consecutive accepted proposal tokens; histogram over all measured requests):

- old31: 0: 2, 1: 5, 3: 1, 4: 1, 5: 2, 7: 2, <=16: 2, <=32: 4
- old63: 0: 3, 1: 3, 2: 1, 3: 1, 4: 2, 7: 1, <=16: 3, <=32: 4
- new31: 0: 1, 2: 1, 3: 1, 7: 1, <=16: 2, <=32: 7
- new63: 0: 4, 1: 2, 2: 1, 7: 1, <=63: 3
- x_old31: 0: 3, 1: 1, 2: 3, 3: 1, 4: 2, 7: 1, <=16: 3, <=32: 4
- x_new63: 0: 2, 1: 1, 2: 2, 7: 1, <=63: 3

## XIK_BYTES_EST (model-based estimate of weight / KV bytes the passes must read; NOT a DRAM hardware counter), std prompt, measured run

Sizes: per-expert bytes layer0 3234824 layer23 8211456, dense weights (all 24 layers) 408.6 MB (attention 372.0 MB), head 260.5 MB, drafter 739.1 MB

| per committed token (MB) | plain | old31 | old63 | new31 | new63 |
|---|---|---|---|---|---|
| expert weights | 1401.4 | 753.5 | 753.5 | 605.2 | 513.0 |
| attention weights | 751.2 | 200.3 | 200.3 | 191.5 | 182.6 |
| other dense (controllers, router, norms, conv) | 94.3 | 25.2 | 25.2 | 24.0 | 22.9 |
| K/V cache | 221.8 | 64.2 | 64.2 | 62.3 | 59.7 |
| LM head | 260.5 | 69.5 | 69.5 | 66.4 | 63.3 |
| DSpark drafter (draft + ingest) | 0.0 | 33.5 | 33.5 | 12.5 | 12.4 |
| total | 2729.2 | 1146.2 | 1146.2 | 961.9 | 854.0 |
| of which: experts needed only by rejected verify rows | 0.0 | 108.5 | 108.5 | 21.1 | 18.1 |
| of which: drafts with nothing accepted | 0.0 | 11.6 | 11.6 | 5.8 | 5.8 |
| target passes / drafts / ingest calls (per 256 tokens) | 255 / 0 / 0 | 68 / 11 / 15 | 68 / 11 / 15 | 65 / 4 / 8 | 62 / 4 / 7 |
| rows processed by the target | 255 | 326 | 326 | 269 | 269 |
| distinct experts per MoE call | 8.00 | 16.16 | 16.16 | 13.57 | 12.05 |
| total GB per 256 tokens | 696.0 | 292.3 | 292.3 | 245.3 | 217.8 |

old31 output == plain: yes

old63 output == plain: yes

new31 output == plain: yes

new63 output == plain: yes
