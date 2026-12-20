# Hybrid FTP & USB System — Verification Plan Results

Live results ledger tracking hardware execution of [VERIFICATION_PLAN.md](./VERIFICATION_PLAN.md) on the Hybrid FTP + USB replay pipeline.

---

## Test Environment & Current Sign-Off Candidate

| Item | Value |
|---|---|
| **Console** | `WII 15` (MAC `002147A8C923`, nickname `hay hay`, `IOS58 rev 6176`, `rtc_epoch_suspect=0`) |
| **Network Path** | Wii 2.4 GHz Wi-Fi → GL-AX1800 → Tailscale → `100.85.18.62:2121` (`slippi-replay-hosting-server-ftp-1`) |
| **Storage Config** | `UseUSB = 0` (`sd:` Melee NTSC 1.02 ISO, `usb:` replays/spools/queue/lag logs) |
| **Directory Layout** | `/Slippi/*.slp`, `/slpz/*.slpz`, `/ftpq/*.ftpq`, `/lag/lag_*.csv` |
| **Retired Faulty Media** | PNY USB 2.0 FD `PMAP` (`154b:00ee`, `14.45 GiB`) — exhibited LBA-0 and Cluster-2 (`8 KB` NAND page) high-entropy corruption and `1.15 s` stalls; confirmed hardware-specific after swapping drives |
| **Healthy Test Media** | USB 3.0 FD (`28.9 GiB`, FAT32, `/run/media/agiera/4315-1EF0`) |
| **Server Schema** | `slippi-replay-hosting-server` updated for `.diag.json` v3 (`StorageDiagnostics`, `ios_ver`, `ios_rev`, `rtc_epoch_suspect`; `test_ftp_server.py`: `51 passed`) |

### Firmware Builds Tested

| Commit | Notes |
|---|---|
| `d59c9ee` | Initial P0-1..P0-5 hardening + `.diag.json` v3 (exposed PNY USB failure and missing writer breadcrumbs) |
| `05d38ee` | Added `devices[1]->fs_type != 0` mount check (`d72731f`), `SlippiWriterDiag` CSV breadcrumbs, and `lag.flushing` race guard (`05d38ee`) |
| `38ce037` | Split `.ftpq` → `/ftpq` (`261bee5`) and lag CSVs → `/lag` (`108b29d`); exposed FatFs `_FS_TINY` sector thrashing on unbuffered dual writes |
| **`9b2e9be`** *(current)* | Added 32-byte-aligned `16 KB` `.slp` + `8 KB` `.slpz` write buffers, `2048 B` aligned spool read buffer, `5 s` `f_sync`, `1 ms` disk catch-up (`b3e118a`), and `0x12F50000` `code`/`data` split (`9b2e9be`) |

#### Current `9b2e9be` Sign-Off DOLs (`lag-test-dols/verify-9b2e9be/`)

| Mode | File | MD5 | `code` (`.text` / `320 KB`) | `data` (`.rodata+.data+.bss` / `576 KB`) |
|---|---|---|---:|---:|
| `0` (prod) | `boot_mode_0_prod_9b2e9be.dol` | `7588c30ab842cf70bc82c6b9ba1426d1` | `295,140` (`32,540` free) | `538,020` (`51,804` free) |
| `1` (`LAG-CMP`) | `boot_mode_1_lag_cmp_9b2e9be.dol` | `f6d658cbe9f5f9eb77fdf03e2825ffd8` | `299,508` (`28,172` free) | `539,940` (`49,884` free) |
| `3` (`LAG-CTL`) | `boot_mode_3_lag_ctl_9b2e9be.dol` | `1c84bf06738efedd0eeb98b16ee2d050` | `256,868` (`70,812` free) | `439,844` (`149,980` free) |

---

## Overall Verification Status

| Suite | Test | Goal | Status | Build | Notes |
|---|---|---|---|---|---|
| **Suite 1** | **T1.1** — 4-ICs Dreamland Ceiling | G1 | **PASS** | `38ce037` / `9b2e9be` | `0` `>25 ms` frames, `0` `_main` stalls `>5 ms`; `9b2e9be` cut `max_backlog` to `482 KB` |
| **Suite 1** | **T1.2** — 4-ICs FoD A/B Equivalence | G1 | **PASS** | `38ce037` / `9b2e9be` | `n=5` `LAG-CMP` vs `n=6` `LAG-CTL`; `p=0.715` (`over_20ms`), `p=0.584` (`p99_dt_us`), `loop_over_5ms=0` |
| **Suite 1** | **T1.3** — Shared EHCI + USB LAN + Port `51441` | G1, G2 | PENDING | — | Requires ASIX `0b95:7720` USB Ethernet |
| **Suite 1** | **T1.4** — Reverse Drive Mapping (`UseUSB=1`) | G1, G2 | PENDING | — | `usb:` ISO, `sd:` replays, 5-min match |
| **Suite 2** | **T2.1** — Slow-Loris + `.meta.json` Blackhole | G1, G2 | **PASS** | `9b2e9be` | `T2.1a` (`185220`, `403 KB` backlog) & `T2.1b` (`201355`, `1,045 KB` backlog), `cancel=0`, `loop_over_5ms=0`, valid `.slp` on USB |
| **Suite 2** | **T2.2** — Sub-Timeout Trickle Torture | G1, G2 | **PASS** | `9b2e9be` | `201754` (`1,563 KB` < `1,573 KB` 50% gate across `5,071` stalls), `cancel=0`, `loop_over_5ms=0`, exact SHA-256 (`06a290b6`) |
| **Suite 2** | **T2.3** — Disk-Full Cliff | G1, G2 | PENDING *(next)* | `9b2e9be` | Filler file leaving limited free space |
| **Suite 3** | **T3.1** — Offline `Salty Runback` Blitz | G2, G3 | PENDING | `9b2e9be` | 5 × 1-min rapid rematch offline |
| **Suite 3** | **T3.2** — 1 s Post-`"GAME!"` Power-Cut / Yank | G2 | PENDING | `9b2e9be` | Blackhole `226` ACK |
| **Suite 3** | **T3.3** — Live USB Unplug → Mid-Match Insert | G2, G3 | PENDING | `9b2e9be` | Verify contiguous FTP stream on Match 2 |
| **Suite 4** | **T4.1** — 20-Match Chaos & Reboot Soak | G3 | PENDING | `9b2e9be` | 10 offline + reboot + 10 drops + drain |
| **Suite 4** | **T4.2** — Lost `226` ACK Idempotency | G3 | PENDING | `9b2e9be` | Proxy mode `--upstream 127.0.0.1:2121` |
| **Suite 4** | **T4.3** — Poison-Pill `.ftpq` Isolation | G3 | PENDING | `9b2e9be` | `scripts/verify_replays.py seed-poison` |
| **Suite 4** | **T4.4** — Dead CR2032 RTC Reset | G3 | PENDING | `9b2e9be` | Requires coin-cell pull |
| **Suite 5** | Production Smoke (`SLIPPI_LAG_MODE=0`) | G1–G3 | PENDING | `9b2e9be` | `boot_mode_0_prod_9b2e9be.dol` |

---

## Suite 1 — Detailed Results (2026-12-20)

### Issues Discovered & Fixed During Suite 1

1. **Unmounted-USB false `usb_ready` & missing diagnostics (`d72731f`, `05d38ee`):**
   - `SlippiFileWriter.c` treated an inserted-but-unmounted drive (`devices[1]->fs_type == 0`) as `mounted = true`. Fixed to require a mounted FAT volume, added `SlippiWriterDiag` breadcrumbs (`# writer_stage=...` in lag CSV header), and added `lag.flushing` guard in `SlippiLag.c` to prevent SD-fallback clobbering of `SLIPPI_LAG_FIL_ADDR`.
   - Breadcrumbs + kernel logs proved the PNY `PMAP` (`154b:00ee`) stick was corrupting Cluster 2 (`FR_NO_PATH=5` on `/Slippi`); swapping to the healthy USB 3.0 FD immediately resolved all corruption.
2. **Directory separation (`261bee5`, `108b29d`, `38ce037`):**
   - Separated `.ftpq` queue markers into `/ftpq/` (`O(1)` backlog scans regardless of `/slpz` size) and lag CSV logs into `/lag/`. `/Slippi/` now contains only `.slp` files and `/slpz/` only `.slpz` files.
3. **FatFs `_FS_TINY` sector-thrashing bottleneck (`b3e118a`, `9b2e9be`):**
   - On `38ce037`, alternating unaligned `10,000 B` `.slp` + `2,048 B` `.slpz` writes and `2 s` `f_sync()` thrashed FatFs's shared 512 B `fs->win` cache (`usb_max_write_ms` up to `3,621 ms`, `max_backlog` `1.65–2.25 MB`). On `Game_002147A8C923_20261220T213214.slp`, powering off ~15–20 s after `"TIME!"` interrupted the remaining ~24 s `SlipMem` drain, leaving `raw_len == 0` and `/ftpq/Game_...213214.ftpq` at `complete=0`.
   - Adding 32-byte-aligned `16 KB` `.slp` + `8 KB` `.slpz` buffers (with buffered headers), `2048 B` aligned spool reads, `5 s` `f_sync`, `1 ms` disk catch-up, and shifting `kernel.ld`'s `code`/`data` split to `0x12F50000` resolved the bottleneck completely.
4. **Server `.diag.json` v3 validation:**
   - Updated `slippi-replay-hosting-server` `FirmwareDiagnostics` Pydantic schema to accept `version: 3` (`storage`, `ios_ver`, `ios_rev`, `rtc_epoch_suspect`); verified with `51/51` passing tests in `tests/test_ftp_server.py`.

### Buffering Optimization Impact (`38ce037` → `9b2e9be`, Healthy USB 3.0 FD)

| Metric (4-ICs matches) | Before (`38ce037`, unbuffered) | After (`9b2e9be`, 16 KB / 8 KB aligned) | Improvement |
|---|---:|---:|---|
| **`usb_max_write_ms`** | `531 – 3,621 ms` | **`61 – 571 ms`** | **6× – 59× faster** |
| **`max_comp_us`** | `435 – 3,680 ms` | **`93 – 113 ms`** | **4× – 34× lower** |
| **`comp_total_ms` (4-min Dreamland)** | `99.1 – 105.3 s` | **`55.9 s`** | **~45% faster** |
| **`comp_total_ms` (3-min FoD)** | `71.9 – 81.8 s` | **`39.6 – 45.7 s`** | **~45% faster** |
| **`max_backlog` (4-min Dreamland)** | `1.67 – 2.25 MB` | **`482 KB`** (`15%` of `SlipMem`) | **~4× lower** |
| **`max_backlog` (3-min FoD, low-stall)** | `1.65 – 1.91 MB` | **`308 KB`** (`9.8%` of `SlipMem`) | **~5.5× lower** |

### T1.1 — 4-ICs Dreamland Ceiling (`LAG-CMP`, 4-Min Matches)

| Match | Build | Frames | `>20 / >25 ms` | `max_dt` | `max_loop` (`>5ms`) | `backlog` | `usb_max` | `ftp_bytes` | `cancel` | USB `.slp` | Server SHA-256 | `.diag.json` v3 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|---|---|
| `134202` | `38ce037` | 14,524 | `11 / 0` | `21.79 ms` | `983 µs` (`0`) | `1,760 KB` | `3,615 ms` | `3,563,444` | `0` | PASS (`16.37 MB`) | EXACT (`32e40a9a`) | *(pre-schema)* |
| `155710` | `38ce037` | 14,524 | `15 / 0` | `23.00 ms` | `559 µs` (`0`) | `1,775 KB` | `587 ms` | `1,654,748` | `1` | PASS (`16.33 MB`) | EXACT (`3f611251`) | *(pre-schema)* |
| `194700` | `38ce037` | 14,524 | `12 / 0` | `21.87 ms` | `559 µs` (`0`) | `1,974 KB` | `3,620 ms` | `1,507,142` | `0` | PASS (`16.87 MB`) | EXACT (`d598aae2`) | *(pre-schema)* |
| **`182516`** | **`9b2e9be`** | **14,524** | **`13 / 0`** | **`22.73 ms`** | **`754 µs` (`0`)** | **`482 KB`** | **`571 ms`** | **`3,509,832`** | **`0`** | **PASS (`14.74 MB`)** | **EXACT (`26dbf125`)** | **Accepted (`v3`)** |

*Note: Zero `>25 ms` frames across all 58,096 Dreamland frames; the 11–15 frames in `20.0–23.0 ms` match the `LAG-CTL` Dreamland baseline (11–26 frames).*

### T1.2 — 4-ICs Fountain of Dreams A/B Equivalence (`n=5` `LAG-CMP` vs `n=6` `LAG-CTL`)

**`LAG-CMP` Runs:** `152114`, `160248`, `180019` (`38ce037`), `183007`, `183515` (`9b2e9be`).
**`LAG-CTL` Runs:** `154953`, `155905`, `164322`, `182414`, `183840`, `184356` (`38ce037`).

| Metric | `LAG-CMP` Mean | `LAG-CMP` Median | `LAG-CTL` Mean | `LAG-CTL` Median | Rel Diff (Mean) | MW-U | Z | p-value |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `over_20ms` | `1,224.80` | `935.00` | `1,539.50` | `1,439.50` | `-20.44%` | `13.0` | `-0.365` | `0.7150` |
| `over_25ms` | `1,213.60` | `927.00` | `1,527.33` | `1,427.00` | `-20.54%` | `13.0` | `-0.365` | `0.7150` |
| `p99_dt_us` | `28,998.35` | `29,267.77` | `29,448.15` | `29,479.41` | `-1.53%` | `12.0` | `-0.548` | `0.5839` |
| `max_loop_us` | `769.20` | `745.00` | `618.00` | `558.50` | `+24.47%` | `6.0` | `-1.643` | `0.1003` |

- **Result:** **PASS** — `loop_over_5ms = 0` and `max_loop_us < 1,000 µs` across all 11 matches; frame timing is statistically indistinguishable from FTP-off control.
- **High-water gate observed in the wild (`183007`):** During `1,203` Wi-Fi stalls (`max_stall = 2,237 ms`), `SlipMem` peaked at `1,607 KB` (`> 1.5 MB`), cleanly shed FTP, drained, resumed, and uploaded all `2,906,147 B` live during the match (`cancel_reason = 0`, `slp_ok = 1`, `spool_ok = 1`, exact SHA-256 `010e20ed`).
- **Newest-first backlog drain verified (`180022` → `160309` → `152114`):** After `180022` ended with `pending_ftpq_count = 2`, the idle drainer uploaded `160309` (`17:57:10 UTC`) before `152114` (`17:58:04 UTC`).
- **USB ↔ Server Parity:** **11 / 11** completed `LAG-CMP` matches (`134146`, `134202`, `134650`, `152114`, `155710`, `160309`, `180022`, `194700`, `182516`, `183007`, `183515`) matched **100% SHA-256** between USB `/Slippi/*.slp` and the FTP server.

---

## Suite 2 — `SlipMem` & USB Survival Under Network Torture (2026-12-20, `9b2e9be`)

| Test / Match | Fault Profile | Frames | `>20 / >25 ms` | `max_dt` | `max_loop` (`>5ms`) | `backlog` | `stalls` | `cancel` | USB `.slp` | Server SHA-256 / Status |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|---|
| **T2.1a** (`185220`) | `4.5 s` `PASS` delay | 18,221 | `12 / 0` | `22.13 ms` | `975 µs` (`0`) | **`403 KB`** | `0` | `0` | PASS (`19.37 MB`) | **EXACT** (`d3c2f3c0`, completed via cross-reboot `SIZE`/`REST`) |
| **T2.1b** (`201355`) | `STOR_DATA` `.meta.json` blackhole | 7,324 | `6 / 0` | `22.18 ms` | `565 µs` (`0`) | **`1,045 KB`** | `2,567` | `0` | PASS (`8.07 MB`) | **EXACT** (`7558dced`) |
| *(false start)* (`201710`) | Yoshi's instead of Dreamland | 154 | `0 / 0` | `19.37 ms` | `970 µs` (`0`) | **`202 KB`** | `3` | `0` | PASS (`212 KB`) | **EXACT** (`a3c81c91`) |
| **T2.2** (`201754` / CSV `201741`) | `4.0 s/KB` trickle (`slow-data`) | 15,300 | `15 / 0` | `21.67 ms` | `567 µs` (`0`) | **`1,563 KB`** (`49.7%`) | `5,071` | `0` | PASS (`15.65 MB`) | **EXACT** (`06a290b6`) |

- **Newest-First Drain & Cross-Reboot `SIZE`/`REST` Resume Verified:** After `slippi-replay-hosting-server-ftp-1` restarted, the Wii drained **`201754` → `201710` → `201355`** newest-first to exact SHA-256 completion and unlinked each `.ftpq` marker. It then monotonically resumed the `4.60 MB` `185220.slpz` across 5 Wi-Fi stalls (`0 → 418,192 B → 2,372,288 B → 3,520,480 B → 3,747,864 B → 4,091,960 B`, `attempts=0` preserved across network disconnects), and automatically finished the remaining `508,548 B` on the next boot (`21:43 UTC`), unlinked `.ftpq`, and matched USB `.slp` SHA-256 **`d3c2f3c0`**. **15 / 15** completed replays now verified bit-for-bit identical between USB and FTP server.
- **Result:** **T2.1 PASS, T2.2 PASS** (`cancel_reason = 0`, `loop_over_5ms = 0`, `0` `>25 ms` frames, `max_backlog < 1,572,864 B` on every match). **T2.3** (Disk-Full Cliff) remains **PENDING**.

## Suite 3 — Match Boundaries, Rapid Restart, Hotplug & Power-Cut Safety *(Pending)*

*(Results to be appended after `T3.1`, `T3.2`, and `T3.3`.)*

## Suite 4 — Eventual FTP Convergence, Resume & Queue Poisoning *(Pending)*

*(Results to be appended after `T4.1`–`T4.4`.)*

## Suite 5 — Production Build Smoke (`SLIPPI_LAG_MODE=0`) *(Pending)*

*(Results to be appended after 1-hour tournament simulation on `boot_mode_0_prod_9b2e9be.dol`.)*
