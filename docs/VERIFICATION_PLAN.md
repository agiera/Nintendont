# Hybrid FTP & USB System — Verification Plan

This document specifies the hardware testbed, fault-injection suites, pass/fail invariants, and production telemetry checks required to prove that Slippi Nintendont's [Hybrid FTP & USB Replay System](./ftp/README.md) meets all three release goals across every retail Wii revision and venue failure mode.

---

## 1. Release Goals & Mathematical Invariants

Every test in this plan maps directly to one or more of three non-negotiable system invariants:

| ID | Goal | Measurable Invariant |
|---|---|---|
| **G1** | **Zero Extra Gameplay Lag on Any Wii** | Across all stages, character matchups, and Wii board revisions, frame intervals (`dt_us`) and Starlet `_main` loop latencies (`max_loop_us`) under Hybrid USB+FTP (`SLIPPI_LAG_MODE=1`) are statistically indistinguishable from stock Nintendont / FTP-off control (`SLIPPI_LAG_MODE=3`): **`0` extra `>20 ms` frames**, **`0` `_main` iterations `>5 ms`**, and identical behavior even on 4-Ice-Climbers Fountain of Dreams (the sole Broadway-bound scenario that lags on vanilla Nintendont). |
| **G2** | **100% Local USB Replay Capture** | Every match reaching `0x39` (`GAME_END`) while a healthy USB drive with free space is inserted produces a closed, structurally valid `/Slippi/Game_<MAC>_<TIMESTAMP>.slp` with patched `raw_len > 0` at byte offset `11`, intact `0x35..0x39` event stream, and valid UBJSON `metadata` footer—regardless of Wi-Fi blackholes, trickle links, rapid `Salty Runback` restarts, or power-off `>= 1 s` after `"GAME!"`. |
| **G3** | **100% Eventual FTP Convergence** | Given eventual network connectivity while idle on menus/CSS, **every** completed match on secondary storage is delivered to the FTP server (`count(/slpz/*.ftpq) == 0`), decodes from `.slpz` to a byte-identical copy of `/Slippi/*.slp`, creates zero duplicate server records, and never stalls behind a poisoned `.ftpq` entry. |

---

## 2. Pre-Verification Hardening Gates (P0 Prerequisites)

Before running full sign-off (Suites 2–5), the following five edge cases identified during design review of `kernel/SlippiFileWriter.c` and `kernel/SlippiFTP.c` must either be patched (recommended) or explicitly tracked as expected failures in baseline runs:

- [x] **P0-1 — Asynchronous Between-Game Fallback in Dual-Spool Mode:** Skip synchronous `slippi_ftp_upload_replay_file()` inside `isGameEnd` when `dual_spool_this_game && currentQueueAvailable` (`SlippiFileWriter.c`), delegating catch-up to the `gameState.inGame`-preemptible idle `.ftpq` drainer so a slow post-game upload never blocks Match `N+1` into `SLP_READ_OVERFLOW`.
- [x] **P0-2 — Bounded Per-Pass In-Game FTP Budget:** Cap wall-clock time spent inside any single in-match `slippi_ftp_start_spooled_upload()` (`5,000 ms`) or `sendSlpzFileAvailable()` pass (`1,500 ms` soft yield / `3,000 ms` hard send abort, plus immediate abort when `SlippiRestoreReadPos() - memReadPos >= SLIPMEM_SIZE / 2`) so slow-loris handshakes and `536 B` `<5 s` trickle links cannot starve USB writes.
- [x] **P0-3 — Immediate `.slp` Finalization Before Network Drain:** Execute `completeFileWithFooter(&currentFile, ...)` and `f_close(&currentFile)` **before** spool finalization and `sendSlpzFileAvailable()` / `slippi_ftp_finish_stream_upload()` at `isGameEnd`, shrinking the post-`"GAME!"` power-off / USB-yank `.slp` corruption window from `~15 s` to `<100 ms`.
- [x] **P0-4 — Poison-Pill `.ftpq` Isolation & Idempotent Re-Upload:** Unlink `.ftpq` on `FR_NO_FILE`/`FR_NO_PATH`, reset from offset `0` (without `REST`) when `server SIZE > f_size(&backlogFile)`, track `attempts` with `(lowest attempts, newest timestamp)` selection and `30 s` backoff after `>= 3` failures in `SlippiFtpQueueRecord` so `findNewestFtpQueue()` never permanently starves older `.ftpq` files behind one failing record *(server-side idempotency on re-upload after a dropped `226` ACK remains verified in **T4.2**)*.
- [x] **P0-5 — Mid-Match Hot-Insert Guard & Idle Directory-Scan Gating:** Do not advance `memReadPos = SlippiRestoreReadPos()` on mid-game USB mount when `ftp_streaming_this_game` is active, and gate `findNewestFtpQueue()` with an in-memory `backlogMayExist` flag so idle CSS does not scan `usb:/slpz` at `10 Hz` when empty.

---

## 3. Hardware, Media & Firmware Testbed Matrix

Because Broadway (`729 MHz`) and Starlet (`243 MHz`) use fixed crystal-locked clocks with no DVFS, CPU binning, or thermal clock throttling across all retail Wiis, **compute performance is hardware-invariant**—whereas **RF thermal stability, RTC battery retention, USB 5V rail/EHCI bus sharing, and flash FTL tail latency** vary dramatically across 15–20-year-old consoles.

### 3.1 Console Hardware Configurations

| Console ID | Hardware Configuration | Variance / Aging Axis Exercised |
|---|---|---|
| **`W-90nm`** | Early 6-layer `RVL-CPU-01..20` (*Hollywood* 90nm MCM, ~19W) over internal 2.4 GHz Wi-Fi (`DWM-W004` / `BCM4318`), tested **after a 2-hour warm-up soak** | Worst-case internal chassis heat, aged Wi-Fi RF/solder joints, frequent RTOs and `536 B` IOS TCP MSS collapse |
| **`W-65nm`** | Later 4-layer `RVL-CPU-40..60` (*Bollywood* 65nm single-die, ~10W) over internal 2.4 GHz Wi-Fi | Baseline cool-running tournament Wii |
| **`W-USBLAN`** | Any `RVL-001` with **ASIX `AX88772` USB 2.0 Ethernet (`0b95:7720`)** in USB Port 1 + **USB flash drive** in USB Port 0 + 4 GCCs (`rumble ON`) | Shared single Starlet **EHCI USB 2.0 host controller** + shared 5V USB rail current draw under simultaneous bulk storage + Ethernet TX |
| **`W-DeadRTC`** | Wii with CR2032 coin cell removed (AC power pull resets RTC to `2000-01-01T00:00:00`) | Timestamp collision resistance & lexicographical `.ftpq` drain behavior across clock resets |

*(Prerequisite on all consoles: verify Nintendont boots under **`IOS58`** so USB runs on high-speed EHCI `480 Mbps` rather than OHCI USB 1.1.)*

### 3.2 Storage Media Configurations

| Media ID | Setup | Stress Axis |
|---|---|---|
| **`U-Clean`** | Healthy USB 3.0/2.0 flash drive (tested once formatted **exFAT**, once **FAT32**), `UseUSB=0` (`sd:` ISO, `usb:` replays) | Nominal tournament configuration |
| **`U-Aged`** | Entry-level/aged QLC USB 2.0 stick filled to **90% capacity** and pre-seeded with **3,500 files** in `/Slippi/` and **3,500 files** in `/slpz/` (FAT32) | Worst-case FAT32 `O(N)` linear directory lookup latency and multi-second NAND FTL garbage-collection write/sync stalls |
| **`SD-Secondary`** | `UseUSB=1` (`usb:` hosts Melee NTSC 1.02 ISO; `sd:` receives `/Slippi/` & `/slpz/`) | Validates reverse drive mapping and `_main`'s `150 s` anti-spindown USB read (`kernel/main.c:713`) |

### 3.3 Firmware Build Matrix

Build all variants in the reproducible devkitPro container (never `make forced -j`):

```bash
for MODE in 0 1 2 3; do
  docker run --rm --volume="$PWD:/work" --workdir=/work \
    nikhilnarayana/devkitpro-slippi:latest bash -c \
    "git config --global --add safe.directory /work && make clean && make SLIPPI_LAG_MODE=${MODE} -j7"
  cp loader/loader.dol "lag-test-dols/boot_mode_${MODE}.dol"
done
```

- `SLIPPI_LAG_MODE=0`: **Production candidate** (all `SlippiLag*` hooks compiled out).
- `SLIPPI_LAG_MODE=1` (`LAG-CMP`): **Instrumented Hybrid USB + `.slpz` FTP** (writes `/Slippi/lag_cmp_*.csv` + `.diag.json` `lag` object).
- `SLIPPI_LAG_MODE=3` (`LAG-CTL`): **Instrumented Control** (FTP & network reconnect disabled; isolates stock gameplay + local storage baseline).

---

## 4. Verification Test Suites

### Suite 1 — Gameplay Lag & Starlet Scheduling Equivalence (Proves G1)

All Suite 1 runs record per-frame CSVs (`SLIPPI_LAG_MODE=1` vs. `SLIPPI_LAG_MODE=3`) with pause events excluded or disabled.

| Test ID | Setup & Scenario | Procedure | Quantitative Pass Criteria |
|---|---|---|---|
| **T1.1** | **Non-FoD 8-Character Ceiling** (`W-90nm` post-2hr-soak & `W-65nm`, `U-Aged`, `LAG-CMP` vs. `LAG-CTL`) | Play 3 × 4-minute **4 Ice Climbers on Dreamland** matches (`~1,238 B/frame ≈ 74.3 KB/s` raw) with live Wi-Fi FTP upload active, plus 1 match behind `ftp_fault_proxy.py --fault delay --at PASS --duration 4.0` (forces `~300 KB` catch-up storm). | `over_20ms == 0`, `over_25ms == 0`, `max_dt_us < 19,800 µs`, **`loop_over_5ms == 0`**, `max_loop_us < 3,000 µs`, `\|drift_ms\| <= 20 ms`, `truncated == 0`. |
| **T1.2** | **4-ICs on Fountain of Dreams A/B Equivalence** (`W-90nm` post-2hr-soak, `U-Aged`, `LAG-CMP` vs. `LAG-CTL` vs. Replays+FTP OFF) | Run `N = 5` deterministic 3-minute **4 Lv9 CPU Ice Climbers on Fountain of Dreams** matches per build (`15` matches total) while injecting intermittent 3 s Wi-Fi stalls on `LAG-CMP`. | 1. Starlet never starves: **`loop_over_5ms == 0`** (`max_loop_us < 3,000 µs`) on `LAG-CMP` across all 5 runs.<br/>2. Frame-time parity: Mann–Whitney U / two-sample KS test on per-match `over_20ms`, `over_25ms`, and `p99(dt_us)` shows **no statistically significant increase** (`LAG-CMP` mean within `±5%` of `LAG-CTL`; Broadway GPU/CPU FoD slowdown is identical). |
| **T1.3** | **Shared EHCI Bus + Port `51441` Relay Contention** (`W-USBLAN`, `U-Aged`, `LAG-CMP`) | Connect ASIX USB Ethernet + `U-Aged` USB drive + 4 rumble GCCs **and** attach a live Slippi Desktop console-mirror client (`TCP :51441`, `SlippiNetworkHandlerThread` at `0x78`) during 2 × 4-minute 4-ICs Dreamland matches. | `over_20ms == 0`, `loop_over_5ms == 0`, `max_loop_us < 3,500 µs`, zero USB disconnects or port `51441` drops, `100%` `.slp` + `.slpz` delivery. |
| **T1.4** | **Reverse Drive Mapping (`UseUSB=1`)** (`W-65nm`, `SD-Secondary`, `LAG-CMP`) | Boot Melee ISO from `usb:`, write replays/spools to `sd:`, and play one continuous **5-minute** 4-ICs match (crossing at least two `150 s` `USBReadTimer` anti-spindown reads). | `over_20ms == 0` (excluding pause), `loop_over_5ms == 0`, no PPC audio/disc hitch at `t = 150 s` or `300 s`, valid `.slp` on SD & `.slpz` on FTP. |

---

### Suite 2 — `SlipMem` Buffer & USB Write Survival Under Network Torture (Proves G1 & G2)

Validates that priority `0x40` and single-thread sharing between USB and FTP can **never** overflow the `3 MB` (`3,145,728 B`) `SlipMem` ring buffer.

| Test ID | Fault Profile (`ftp_fault_proxy.py`) | Procedure | Quantitative Pass Criteria |
|---|---|---|---|
| **T2.1** | **Slow-Loris Handshake + `.meta.json` Blackhole** | Delay every control reply (`220`, `331`, `230`, `200`, `213`, `227`, `150`) by `4.5 s` and blackhole the `.meta.json` data socket during an **8-minute 4-ICs Dreamland** match (`~35 MB` raw total, `>11×` ring capacity) on `U-Aged`. | `max_backlog < 1,572,864 B` (`< 50%` `SlipMem`), `cancel_reason != 3` (zero `SLP_READ_OVERFLOW`), `loop_over_5ms == 0`, `/Slippi/*.slp` 100% intact (`~28,800` frames). |
| **T2.2** | **`536 B` Sub-Timeout Trickle Torture** | Accept `STOR *.slpz`, shrink TCP receive window / pace reads to **`536 B` every `4.2 s`** (just under the `5.0 s` zero-progress timer) throughout a 6-minute 4-ICs match, then lift fault on CSS. | In-match FTP pass yields/aborts before `SlipMem` reaches `1.5 MB`; `cancel_reason != 3`; local `.slp` & `.slpz` 100% intact; remaining `.slpz` tail finishes cleanly via `SIZE`/`REST` once fault lifts. |
| **T2.3** | **3,500-File FAT32 Directory + Disk-Full Cliff** | Start with `U-Aged` (`3,500` files in `/Slippi` & `/slpz`) having exactly **`5.0 MB` free space**; play three 4-minute matches (`~2.5 MB` `.slp` + `~0.5 MB` `.slpz` each) so disk fills mid-Match 2. | Match 1 completes on USB & FTP. When disk fills in Match 2, no crash/hang or `_main` stall (`loop_over_5ms == 0`); Match 3 falls back cleanly or fails `f_open` gracefully while **live FTP streaming continues** delivering Match 3 to the server. |

---

### Suite 3 — Match Boundaries, Rapid Restart, Hotplug & Power-Cut Safety (Proves G2)

| Test ID | Scenario | Procedure | Quantitative Pass Criteria |
|---|---|---|---|
| **T3.1** | **Offline `Salty Runback` Blitz** | Configure `ftp_fault_proxy.py --fault blackhole --at PASS`. Play 5 consecutive 1-minute 4-ICs matches, holding `L+R+A+Start` / immediate rematch (`< 2.0 s` between Match `N` end and Match `N+1` start). Restore proxy after Match 5. | All 5 `/Slippi/*.slp` and `/slpz/*.slpz` files exist, non-truncated, with `raw_len > 0` and valid UBJSON footers; `0` `SLP_READ_OVERFLOW`; all 5 `.ftpq` records subsequently drain to FTP newest-first. |
| **T3.2** | **Post-`"GAME!"` Power-Cut / USB-Yank Window** | Blackhole only the final `226` control response after `STOR` data EOF. Play a 2-minute match; **1.0 second** after the `"GAME!"` banner appears (while `SlippiFTP` is waiting on `SHUT_WR` / `226`), pull the USB stick (Run A) and hard-power-off the Wii (Run B). | On both Run A and Run B, `/Slippi/Game_*.slp` on the USB drive is **already closed and valid**: header bytes `11..14` equal exact big-endian `raw` byte length, UBJSON `metadata` footer parses cleanly, `lastFrame` matches match duration. |
| **T3.3** | **Live USB Hot-Unplug → Mid-Match Hot-Insert → Re-Spool** | 1. Start Match 1 with USB inserted; unplug USB at `frame 600`.<br/>2. Start Match 2 with USB unplugged (runs in FTP-only direct stream); **hot-insert USB at `frame 600` of Match 2**.<br/>3. Play Match 3 to completion. | - Match 1: No crash/hang; clean unmount.<br/>- **Match 2**: Live FTP `.slpz` stream completes (`226`) and decodes to a **100% valid, contiguous replay** with zero missing frames around `frame 600` (no partial file written to USB).<br/>- Match 3: Automatically resumes Hybrid Dual-Spool Mode (`/Slippi/*.slp` + `/slpz/*.slpz` + FTP `226`). |

---

### Suite 4 — Eventual FTP Convergence, Resume & Queue Poisoning (Proves G3)

| Test ID | Scenario | Procedure | Quantitative Pass Criteria |
|---|---|---|---|
| **T4.1** | **20-Match Chaos & Reboot Soak** | 1. Disable Wi-Fi AP; play **10 matches** (varying 1v1, doubles, `L+R+A+Start`, full games; include CSS controller port swaps to vary SI `0xA0xx` metadata).<br/>2. **Power-cycle Wii** back into Melee CSS (still offline).<br/>3. Enable `ftp_fault_proxy.py` with random mid-`STOR` drops (`16 KB..200 KB`, alternating `RST` and silent blackhole so server `StallWatchdogDTPHandler` reaps in `~75–90 s`); play **10 more matches**.<br/>4. Switch proxy to clean pass-through and leave Wii idle on CSS. | 1. While draining on CSS, **newest matches appear on server first**.<br/>2. Within `< 5 minutes` of clean pass-through, `count(usb:/slpz/*.ftpq) == 0`.<br/>3. All **20/20** server replays pass decompression and **SHA-256 match** their corresponding local `usb:/Slippi/Game_*.slp` files (including per-match controller metadata in the UBJSON `players` footer). |
| **T4.2** | **Lost `226` ACK Idempotency** | Use `ftp_fault_proxy.py` to forward 100% of `STOR <stem>.slpz` data + `FIN` to the server, wait for server `226`, and **RST the client control socket before forwarding `226` to the Wii**. Leave Wii on CSS for 30 s. | Client retains `.ftpq` on missed `226`, retries on next `5 s` window, server accepts idempotent retry (`226`), `.ftpq` is unlinked, and server DB contains **exactly 1** completed match row (zero duplicates, zero `5xx` loop). |
| **T4.3** | **Poison-Pill `.ftpq` Isolation** | With Wi-Fi off, play 3 valid matches (`M1, M2, M3`). Then inject 3 newer synthetic `.ftpq` records (`M4, M5, M6` with newer timestamps):<br/>- `M6`: `.ftpq` pointing to non-existent `/slpz/Game_...M6.slpz` (`FR_NO_FILE`)<br/>- `M5`: server pre-seeded with a partial `Game_...M5.slpz` larger than local `f_size()`<br/>- `M4`: proxy configured to return permanent `553 Permission denied` only for `*M4.slpz`<br/>Restore Wi-Fi on CSS for 2 minutes. | - `M6.ftpq` is unlinked automatically.<br/>- `M5` recovers (overwrites from offset `0`) and completes.<br/>- `M4` backs off without head-of-line blocking **`M3, M2, M1`**, all three of which upload (`226`) and unlink their `.ftpq` markers within `< 60 s`. |
| **T4.4** | **Dead CR2032 RTC Reset (`W-DeadRTC`)** | Play 3 matches offline with normal clock (`2026-...`). Pull AC power on `W-DeadRTC` so clock resets to `2000-01-01T00:00:00`, boot Melee, play 3 more matches offline (`2000-01-01T...`), then restore Wi-Fi on CSS. | Zero filename overwrites; all **6/6** `.ftpq` items drain to `0` (`2026` and `2000` timestamps alike) and ingest cleanly on the server. |

---

### Suite 5 — Production Build Smoke & End-to-End Reconciliation (`SLIPPI_LAG_MODE=0`)

Because `SLIPPI_LAG_MODE=1` links `kernel/SlippiLag.c` and touches `0x13082000..0x130FFFFF`, final release sign-off must run on the exact uninstrumented **`SLIPPI_LAG_MODE=0`** binary:

1. Deploy `boot_mode_0.dol` (`SLIPPI_LAG_MODE=0`) to `W-90nm` and `W-USBLAN` with `Network Failsafe = On`, `Slippi Networking = Yes`, `Slippi Replays = Yes`, `Slippi FTP Upload = Yes`.
2. Verify **Network Failsafe** pre-boot gate: boot with AP off → confirm wait screen → press `B` → verify clean return to Settings; turn AP on → boot into Melee.
3. Run a **1-hour continuous tournament simulation** (12+ games mixing singles, 4-ICs doubles on FoD & Dreamland, port plug/unplug on CSS for Phob/OEM controller metadata, 1 mid-set AP reboot, and 1 post-set console reboot) observed by two competitive players for subjective input feel.
4. Execute the automated reconciliation script below against the USB drive and FTP server storage.

---

## 5. Automated Verification & Reconciliation Checks

Run these checks after every test suite (and after collecting USB drives from any live tournament trial):

```python
#!/usr/bin/env python3
"""Verify 100% local .slp integrity, .ftpq drain, and byte-parity with server replays."""
import hashlib
import pathlib
import struct
import sys

def check_slp_file(path: pathlib.Path) -> tuple[int, bytes]:
    data = path.read_bytes()
    assert len(data) > 32, f"{path.name}: file too small ({len(data)} B)"
    assert data[:11] == b"{U\x03raw[$U#l", f"{path.name}: bad UBJSON header"
    raw_len = struct.unpack(">I", data[11:15])[0]
    assert raw_len > 0, f"{path.name}: unpatched raw_len == 0 (unclosed file!)"
    assert 15 + raw_len < len(data), f"{path.name}: truncated before footer ({len(data)} vs {15 + raw_len})"
    assert data[15] == 0x35, f"{path.name}: raw stream does not start with 0x35 COMMANDS"
    footer = data[15 + raw_len:]
    assert footer.startswith(b"U\x08metadata{") and footer.endswith(b"}}"), (
        f"{path.name}: malformed UBJSON metadata footer"
    )
    return raw_len, hashlib.sha256(data).digest()

def reconcile(usb_root: pathlib.Path, server_slp_dir: pathlib.Path) -> None:
    ftpq_left = list((usb_root / "slpz").glob("*.ftpq"))
    assert not ftpq_left, f"Undrained .ftpq markers remain: {[p.name for p in ftpq_left]}"

    usb_slps = sorted((usb_root / "Slippi").glob("Game_*.slp"))
    assert usb_slps, "No Game_*.slp files found on USB"

    server_hashes = {
        hashlib.sha256(p.read_bytes()).digest(): p.name
        for p in server_slp_dir.rglob("Game_*.slp")
    }

    for slp in usb_slps:
        raw_len, digest = check_slp_file(slp)
        assert digest in server_hashes, (
            f"Parity failure: {slp.name} (raw_len={raw_len}) missing or byte-different on server!"
        )
    print(f"PASS: {len(usb_slps)} replays verified structurally & byte-identical on USB and FTP server.")

if __name__ == "__main__":
    reconcile(pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]))
```

---

## 6. Production Telemetry & Early-Warning Thresholds

Once deployed to tournament setups, the hosting server should automatically evaluate every incoming `<remote>.slp.diag.json` payload (and quarantine log) against these production health alerts:

| Signal / Condition | Threshold | Root Cause Indicated & Action |
|---|---|---|
| **Ring Buffer Overflow** | `cancel_reason == 3` | **Critical (`P0`):** `SlipMem` (`3 MB`) overflowed; immediately inspect USB stick FTL latency and FTP blocking timers on that station. |
| **Missing Local File** | `local_available == 0` *(on a USB-equipped station)* | USB flash drive unplugged, unmounted, failed `f_open`, or 5V port brownout on that Wii. |
| **High `SlipMem` Watermark** | `max_backlog > 1,000,000` (`> 32%` of `3 MB`) | Early warning of severe USB `f_sync` FTL stalls or multi-second FTP pass blocking before actual data loss occurs. |
| **Dying Wii Wi-Fi / RF Overheat** | `tcp.mss_min == 536` **and** `stalls > 50` across `>= 3` consecutive matches | Aging/overheating `BCM4318` Wi-Fi module on a hot 90nm Wii or severe 2.4 GHz venue interference; move station to USB Ethernet or swap console. |
| **Truncated Quarantine Event** | File lands in `uploads/truncated/<station>/` without matching complete ingest within `10 min` | Station powered off mid-drain or stuck `.ftpq`; inspect station USB `/slpz/*.ftpq` at set end. |
| **`.diag.json` v3 Storage, IOS & RTC Health** | `storage.usb_max_write_ms > 1000`, `storage.pending_ftpq_count > 3`, `storage.slp_ok == 0`, `storage.spool_ok == 0`, `ios_ver != 58`, `rtc_epoch_suspect == 1` | Implemented in `.diag.json` v3: directly surfaces failing QLC thumb drives, write/finalization failures, growing offline queues, non-IOS58 OHCI fallback, and dead CR2032 RTC batteries in live venue dashboards. |
