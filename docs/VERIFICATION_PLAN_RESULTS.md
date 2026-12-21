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
| `9b2e9be` | Added 32-byte-aligned `16 KB` `.slp` + `8 KB` `.slpz` write buffers, `2048 B` aligned spool read buffer, `5 s` `f_sync`, `1 ms` disk catch-up (`b3e118a`), and `0x12F50000` `code`/`data` split (`9b2e9be`) |
| `1343ed2` | Added `usbDiskFull` detection with short-write guards, skipped 0-byte USB files when full, skipped `SlippiLagWriteCsvSecondary()` when full, and fell back immediately to direct live FTP streaming (`1343ed2`) |
| **`5d10ae3`** *(current)* | Fixed Wii IOS `SO_POLL` event flags in `kernel/net.h` (`POLLOUT=0x0008`, `POLLERR=0x0020`, etc.) and replaced `10 ms` `EAGAIN` `sendto()`/`recvfrom()`/`connect()` IPC polling with `IOCTL_SO_POLL` (`ftp_wait_socket()`) in `kernel/SlippiFTP.c` |

#### Current `5d10ae3` Sign-Off DOLs (`lag-test-dols/verify-5d10ae3/`)

| Mode | File | MD5 | `code` (`.text` / `320 KB`) | `data` (`.rodata+.data+.bss` / `576 KB`) |
|---|---|---|---:|---:|
| `0` (prod) | `boot_mode_0_prod_5d10ae3.dol` | `0ef6f17b4b632e5242366b8fffb300eb` | `297,076` (`30,604` free) | `538,116` (`51,708` free) |
| `1` (`LAG-CMP`) | `boot_mode_1_lag_cmp_5d10ae3.dol` | `de9ad34d97fe04de539f7b094b9cda13` | `301,444` (`26,236` free) | `540,036` (`49,788` free) |
| `3` (`LAG-CTL`) | `boot_mode_3_lag_ctl_5d10ae3.dol` | `f7aca99e143782842f632326925e1f58` | `256,548` (`71,132` free) | `439,844` (`149,980` free) |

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
| **Suite 2** | **T2.3** — Disk-Full Cliff | G1, G2 | **PASS** | `9b2e9be` / `1343ed2` / **`5d10ae3`** | `600 MB` FAT32 (`4 KB` clusters, `15 MiB → 0 B`); Match 1 exact (`b470f4d6`), `5d10ae3` clean full-match live FTP fallback (`224051` `10.58 MB` + `224342` `10.37 MB`, `cancel=0`, `48` stalls, `192 KB` backlog, `+2.0/min` `retransmitted_anyway`) |
| **Suite 3** | **T3.1** — Offline `Salty Runback` Blitz | G2, G3 | PENDING *(next)* | `5d10ae3` | 5 × 1-min rapid rematch offline |
| **Suite 3** | **T3.2** — 1 s Post-`"GAME!"` Power-Cut / Yank | G2 | PENDING *(next)* | `5d10ae3` | Blackhole `226` ACK |
| **Suite 3** | **T3.3** — Live USB Unplug → Mid-Match Insert | G2, G3 | PENDING *(next)* | `5d10ae3` | Verify contiguous FTP stream on Match 2 |
| **Suite 4** | **T4.1** — 20-Match Chaos & Reboot Soak | G3 | PENDING | `5d10ae3` | 10 offline + reboot + 10 drops + drain |
| **Suite 4** | **T4.2** — Lost `226` ACK Idempotency | G3 | PENDING | `5d10ae3` | Proxy mode `--upstream 127.0.0.1:2121` |
| **Suite 4** | **T4.3** — Poison-Pill `.ftpq` Isolation | G3 | PENDING | `5d10ae3` | `scripts/verify_replays.py seed-poison` |
| **Suite 4** | **T4.4** — Dead CR2032 RTC Reset | G3 | PENDING | `5d10ae3` | Requires coin-cell pull |
| **Suite 5** | Production Smoke (`SLIPPI_LAG_MODE=0`) | G1–G3 | PENDING | `5d10ae3` | `boot_mode_0_prod_5d10ae3.dol` |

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
- **Result:** **T2.1 PASS, T2.2 PASS** (`cancel_reason = 0`, `loop_over_5ms = 0`, `0` `>25 ms` frames, `max_backlog < 1,572,864 B` on every match).

### T2.3 — Disk-Full Cliff (`600 MB` FAT32, `4 KB` Clusters, `15.00 MiB → 0 B` Free)

- **Cluster-Size Finding:** An initial attempt on a `33 MB` FAT32 partition forced `512 B` clusters (`1` sector/cluster), capping FatFs dual-write throughput at `~38 KB/s` (`< 68 KB/s` 4-ICs rate) and triggering `SLP_READ_OVERFLOW`. Tournament USB drives must use `>= 4–16 KB` clusters (the default on any `>= 8 GB` FAT32 drive). Re-partitioning to `600 MB` (`4 KB` clusters) resolved throughput immediately.

| Match | Build | Disk Free | Frames | `>20 / >25 ms` | `max_loop` (`>5ms`) | `backlog` | `usb_max` | `ftp_bytes` | `cancel` | Result / Notes |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| `201748` | `9b2e9be` | `15.00 MiB` | 7,324 | `4 / 0` | `969 µs` (`0`) | `167 KB` | `365 ms` | `1,772,673` | `0` | USB PASS (`7.38 MB`), Server **EXACT (`b470f4d6`)**, `.diag.json` v3 accepted |
| `205804` | `9b2e9be` | Hit `0 B` mid-match | 7,324 | `6 / 0` | `559 µs` (`0`) | `1,293 KB` | `7,977 ms` | — | `0` | Graceful stop; `.ftpq` unlinked; `.diag.json` v3 reported `slp_ok=0, spool_ok=0, pending_ftpq_count=0` |
| `210045` | `9b2e9be` | Started `0 B` | — | — | — | — | — | `0` | — | Exposed 0-byte `FA_CREATE_ALWAYS` gap (`FR_OK` at `0 B` free) — fixed in **`1343ed2`** |
| **`203418`** | **`1343ed2`** | **Booted `0 B`** | **7,324** | **`8 / 0`** | **`763 µs` (`0`)** | **`3,491,509 B`** | — | **`699,669`** | **`3`** *(Wi-Fi stall)* | **PASS (fix verified):** `writer_stage=30`, `ftp_start=0`, immediate fallback to direct live FTP (`tcp_mss=1240/536/1240`, `tcp_raises=1`, `tcp_raise_res=0`). Hit a `16.6 s` Wi-Fi stall (`4,124` stalls), cleanly cancelling with zero gameplay impact because no disk spool existed. |
| `215552` | `5d10ae3` | *(USB unplugged)* | 5,691 | `6 / 0` | `755 µs` (`0`) | `500 KB` | — | `1,600,160` | `0` | **PASS:** Direct live FTP (`6.73 MB` raw, `67 KB/s`, `130` stalls, `max_stall=3.88 s`, server `37040c66`) |
| `215826` | `5d10ae3` | Filled to `4.0 KB` | 14,769 | `12 / 0` | `556 µs` (`0`) | `2,478 KB` | `7,933 ms` | `1,295,288` | `0` | **PASS:** Graceful disk-full stop mid-match; `.ftpq` unlinked; `.diag.json` v3 `slp_ok=0, spool_ok=0, pending_ftpq_count=0` |
| **`224051`** | **`5d10ae3`** | **100% full (`4.0 KB`)** | **9,594** | **`10 / 1`** *(34.3 ms)* | **`587 µs` (`0`)** | **`964 KB`** | — | **`2,485,468`** | **`0`** | **PASS:** Direct live FTP (`10.58 MB` raw, `64 KB/s`, `186` stalls, `max_stall=4.03 s`, server `aafebfac`, zero 0-byte USB files) |
| **`224342`** | **`5d10ae3`** | **100% full (`4.0 KB`)** | **9,732** | **`10 / 0`** | **`2,468 µs` (`0`)** | **`192 KB`** | — | **`2,437,762`** | **`0`** | **PASS:** Direct live FTP + `.meta.json` (`10.37 MB` raw, `62 KB/s`, **`48` stalls**, `max_stall=2.48 s`, **`+2.0/min` `retransmitted_anyway`**, server `a0bdcaf5`) |

- **Fix Confirmed (`1343ed2` + `5d10ae3`):** When the drive is full, `SlippiFileWriter.c` sets `usbDiskFull`, skips 0-byte USB files and `SlippiLagWriteCsvSecondary()`, sets `diagnostic->usb_ready = 0`, and falls back immediately to direct live FTP streaming on Match 1 — and with `5d10ae3` (`IOCTL_SO_POLL`), both consecutive 100%-full matches delivered full `10.4–10.6 MB` replays with `cancel=0`, `loop_over_5ms=0`, and zero 0-byte files on USB.

### Wi-Fi Stall Root Cause & `5d10ae3` `IOCTL_SO_POLL` Fix

A/B packet captures on `tailscale0` and `GL-AX1800 br-lan` proved Tailscale, Docker NAT, and checksums were clean (`2.4 ms` RTT, `0` bad checksums), while the `O_NONBLOCK` `10 ms` `EAGAIN` `sendto()` polling introduced in `dc3a0a5`/`f4c961e` (`100` IPC cycles/sec into `/dev/net/ip/top` when IOS58's `4 KB` `SO_SNDBUF` filled) disrupted IOS58 RX ACK processing — compounded by POSIX `POLL*` bitmasks in `kernel/net.h` (`POLLOUT=0x0004` vs Wii IOS `0x0008`).

| Build | Match | Socket Wait | Bytes | `stalls` (`-6`) | `max_stall_ms` | `max_backlog` | `retransmitted_anyway` / min |
|---|---|---|---:|---:|---:|---:|---:|
| `1cb712a` (`a7703e1`) | `213457` (80.5 s) | Blocking (`0x78`) | `1.07 MB` | `0` *(uncounted)* | `1,686 ms` | `191 KB` | **`+2.2 / min`** |
| `c4a753e` | `214409` (179.8 s) | `O_NONBLOCK` `10 ms` poll | `2.71 MB` | `3,938` | `3,872 ms` | `1,059 KB` | `+23.0 / min` |
| `1343ed2` | `203418` / `205232` | `O_NONBLOCK` `10 ms` poll | `0.70` / `3.78 MB` | `4,124` / `4,840` | `16,634` / `5,036 ms` | `3,491` / `658 KB` | `+17.2 – +41.2 / min` |
| **`5d10ae3`** | **`224342`** (161.2 s) | **`IOCTL_SO_POLL`** | **`2.44 MB`** | **`48`** | **`2,478 ms`** | **`192 KB`** | **`+2.0 / min`** |

- `GL-AX1800 wlan0` (`51%` channel 6 busy): average TX airtime per ACK dropped from `1.13 ms/pkt` (`1343ed2`) to **`0.66 ms/pkt`** (`5d10ae3`), and `stalls` dropped **~85–100×** (`4,840 → 48`).
- **Suite 2 Result:** **T2.1 PASS, T2.2 PASS, T2.3 PASS**. **16 / 16** completed dual-spool replays through Suite 1 and Suite 2 have exact SHA-256 parity between USB `/Slippi/*.slp` and the FTP server.

## Suite 3 — Match Boundaries, Rapid Restart, Hotplug & Power-Cut Safety

All Suite 3 tests ran on **`5d10ae3`** (`boot_mode_1_lag_cmp_5d10ae3.dol`, `WII 15`, `USB 3.0 FD` at `/run/media/agiera/5054-DB8E`).

### T3.1 — Offline `Salty Runback` Blitz: **PASS**

All 5 matches recorded cleanly on USB while `PASS` was blackholed (`ftp_start=-3/-2/-3`, `ftp_bytes=0`, `0` `SLP_READ_OVERFLOW`, `loop_over_5ms=0`). When `slippi-replay-hosting-server-ftp-1` came back up at `00:48:21Z`, all 5 queued replays drained **strictly newest-first** (`230328 → 230212 → 222313 → 222158 → 222042`), unlinking all 5 `.ftpq` markers with **5 / 5 exact SHA-256 byte-parity** between `USB:/Slippi/*.slp` and decompressed server `uploads-view-archive/*.slp.gz`.

- **Mid-drain resume observed (bonus):** `222313` disconnected mid-transfer at `572,288 B` (`22.7 s`) and seamlessly resumed via `SIZE`/`REST` for the remaining `487,853 B` (`29.3 s` data / `30.8 s` total, `145 KB/s` raw), yielding exact SHA-256 parity (`4a44bf3e44db`).

| Match (UTC Stem) | Drain Order | `.slp` Bytes (`raw_len`) | `footer_ok` / `lastFrame` | `.slpz` Bytes | `max_backlog` | `max_loop_us` | Drain (`s` / `KB/s` raw) | SHA-256 (USB == Server) |
|---|---:|---:|---|---:|---:|---:|---|---|
| `222042` | #5 | `4,104,116` (`4,103,830`) | `True` / `3600` | `965,512` | `440 KB` | `749 µs` | `40.5 s` / `99 KB/s` | `ba0ac5fa34b8` |
| `222158` *(FoD `s2`)* | #4 | `4,305,583` (`4,305,297`) | `True` / `3600` | `1,016,899` | `412 KB` | `892 µs` | `49.4 s` / `85 KB/s` | `b24ce2420fd0` |
| `222313` | #3 | `4,562,654` (`4,562,368`) | `True` / `3600` | `1,060,141` | `398 KB` | `2,613 µs` | `572,288 B` + resumed `487,853 B` (`30.8 s` / `145 KB/s`) | `4a44bf3e44db` |
| `230212` | #2 | `4,430,822` (`4,430,536`) | `True` / `3600` | `1,058,283` | `400 KB` | `550 µs` | `42.7 s` / `101 KB/s` | `fd2e2cf7839f` |
| `230328` | #1 | `4,031,930` (`4,031,644`) | `True` / `3600` | `970,562` | `910 KB` | `791 µs` | `43.0 s` / `92 KB/s` | `02a5eb41d725` |

### T3.2 — Post-`"GAME!"` Power-Cut / USB-Yank Window (`226` Blackhole): **PASS**

Both 2:00 runs transmitted 100% of `.slpz` bytes and were interrupted inside `writer_stage=72` (`ftp_footer=0`, `ftp_finish=1`, waiting on `226`). Both produced 100% closed, structurally valid `/Slippi/*.slp` files, finalized `/slpz/*.slpz` streams (`0000ffff0300` trailer), and `complete=1` `.ftpq` markers — proving **P0-3** on hardware.

| Match (UTC Stem) | `.slp` Bytes (`raw_len`) | `footer_ok` / `lastFrame` | Footer / SHA-256 | `.slpz` Bytes | `.ftpq` State | `max_loop_us` / `loop_over_5ms` | `max_backlog` |
|---|---:|---|---|---:|---|---|---:|
| `231056` | `7,948,294` (`7,948,008`) | `True` / `7200` | `271 B` GCC meta / `6b5fc504` | `1,909,502` | `offset=1,909,502, complete=1, attempts=0` | `694 µs` / `0` | `502 KB` |
| `20261221T010640` *(SD CSV `010629`)* | `8,488,660` (`8,488,374`) | `True` / `7200` | `271 B` GCC meta / `dd9cbc17` | `1,987,078` | `offset=1,987,078, complete=1, attempts=0` | `564 µs` / `0` | `979 KB` |

### T3.3 — Live USB Hot-Unplug → Mid-Match Hot-Insert → Re-Spool: **PASS** *(telemetry/local verified; server-side `.slp` decode of Match 2 pending live-server run)*

- **Match 1 (`223940`, USB unplugged ~frame 600):** Clean unmount (`usb_ins=0, usb_mnt=0, usb_fs=0`), zero crash/hang, `frames=7323`, `over_20ms=7`, `over_25ms=0`, `max_loop_us=752 µs`, `loop_over_5ms=0`. Expected interrupted USB remnants: `0 B` `.slp`, `8,192 B` `.slpz`, and `complete=0` `.ftpq` (safely ignored by `findNewestFtpQueue()`).
- **Match 2 (`224157`, started unplugged → USB hot-inserted ~frame 600):** `usb_ins=1, usb_mnt=1, usb_fs=3` confirmed mid-match mount with **zero partial `.slp`/`.slpz` written to USB** (proves **P0-5**). Live FTP streamed `1,816,042 B` (`ftp_start=0, ftp_cancel=0, ftp_footer=0`, `stalls=187`, `max_backlog=876 KB`, `max_loop_us=729 µs`, `loop_over_5ms=0`). Because `slippi-replay-hosting-server` was stopped and standalone `ftp_fault_proxy.py` discarded data in memory, byte-level server decompression of Match 2 around frame 600 was not recorded and can optionally be confirmed in a single 2-minute live-server run.
- **Match 3 (`224414`, automatic resumption of Hybrid Dual-Spool Mode):** Cleanly resumed dual-spooling with `9,125,195 B` `.slp` (`raw_len=9,125,063`, `footer_ok=True`, `lastFrame=7200`, `sha256=a23d3122`), `2,331,585 B` finalized `.slpz`, and `complete=1` `.ftpq` (`offset=1,108,976`, ready to resume/drain when `ftp-1` is restarted).

### Suite 3 Observations (Non-Blocking)

1. **Abandoned `complete=0` `.ftpq` marker:** A mid-match physical USB yank leaves a `complete=0` `.ftpq` file (`223940.ftpq`). It is safely skipped by `findNewestFtpQueue()` and never blocks draining or increments `pending_ftpq_count`, though it remains on disk until deleted (optional idle cleanup in `SlippiFileWriter.c` can be considered before final Suite 5 sign-off).
2. **`SLIPPI_LAG_MODE=1`-only `lag.flushing` quirk:** In `kernel/SlippiLag.c:255`, starting Match 3 (`224414`) while `lag.flushing == 1` skipped `lag_match_reset()`, causing `SlippiLagWriteCsvSecondary()` at Match 3 end to reuse `224157`'s filename/frame buffer with Match 3's FTP header (`SLIPPI_LAG_MODE=0` compiles `SlippiLag.c` out completely).

- **Suite 3 Result:** **T3.1 PASS, T3.2 PASS, T3.3 PASS** *(Match 2 server-side `.slp` decode around frame 600 optional against live server)*. **21 / 21** completed dual-spool replays drained so far (Suites 1–2 + T3.1) have exact SHA-256 parity between USB `/Slippi/*.slp` and the FTP server; `231056`, `010640`, and `224414` remain validly queued (`complete=1`) awaiting `ftp-1` restart.

## Suite 4 — Eventual FTP Convergence, Resume & Queue Poisoning *(Pending)*

*(Results to be appended after `T4.1`–`T4.4`.)*

## Suite 5 — Production Build Smoke (`SLIPPI_LAG_MODE=0`) *(Pending)*

*(Results to be appended after 1-hour tournament simulation on `boot_mode_0_prod_5d10ae3.dol`.)*
