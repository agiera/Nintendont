# Dual-Spool Pipeline, State Machine & Backlog Drain

When both local replay storage (`NIN_CFG_SLIPPI_REPLAYS`) and FTP uploads (`NIN_CFG_SLIPPI_FTP && NIN_CFG_NETWORK`) are enabled and the secondary storage device is mounted (`usb_ready`), `SlippiHandlerThread` runs in **Hybrid Dual-Spool Mode** (`dual_spool_this_game = true`).

Rather than streaming directly from volatile RAM to TCP—where a mid-match Wi-Fi drop either blocks the writer or loses the stream—hybrid mode writes **two decoupled files** to the secondary drive first and uses the compressed spool file as a durable, randomly seekable source for live FTP catch-up and between-game retries.

---

## On-Disk Artifact Layout

All files reside on the **secondary drive** (`usb:` when `UseUSB == 0`, `sd:` when `UseUSB == 1`):

```text
<secondary_drive>:/
├── Slippi/
│   └── Game_002147A8C923_20261219T153106.slp       # Standard uncompressed UBJSON replay
└── slpz/
    ├── Game_002147A8C923_20261219T153106.slpz      # Retained sync-flushed compressed spool
    └── Game_002147A8C923_20261219T153106.ftpq      # 332-byte binary queue marker (unlinked on 226)
```

### 1. Standard Replay (`/Slippi/Game_<MAC>_<YYYYMMDD>T<HHMMSS>.slp`)

- Opened via `currentFile` (`FA_CREATE_ALWAYS | FA_WRITE | FA_READ`).
- Starts with the 15-byte UBJSON `raw` array header (`{U\x03raw[$U#l\x00\x00\x00\x00`), where bytes `11..14` hold a 4-byte placeholder for `raw` payload byte length.
- Receives raw Slippi event payloads (`0x35`, `0x36`, `0x37`, `0x38`, `0x39`, etc.) every write cycle.
- At `isGameEnd`, `completeFileWithFooter()` appends the UBJSON `metadata` footer, seeks to byte `11` (`f_lseek(file, 11)`), patches the big-endian `u32 writtenByteCount`, and calls `f_sync()` + `f_close()`.
- Immediately playable in Slippi Desktop App and standard `.slp` parsers without post-processing.

### 2. Compressed Spool (`/slpz/Game_<MAC>_<YYYYMMDD>T<HHMMSS>.slpz`)

- Path derived from `/Slippi/Game_*.slp` by `generateSlpzFileName()` (`SLIPPI_SLPZ_DIR = "/slpz"`).
- Opened via static `spoolFile` (`FA_CREATE_ALWAYS | FA_WRITE | FA_READ`).
- Encodes the **exact same logical byte stream** as `currentFile`—the 15-byte header (with `0, 0, 0, 0` length, which the server reconstructs on decode), every raw event chunk, and the byte-identical UBJSON `metadata` footer from `buildSlpFooter()`—through `slpz_write(..., spoolFileSink)`, followed by `slpz_finish(spoolFileSink)` at game end.
- **Retained on disk** in `/slpz/` after upload completion (only the `.ftpq` marker is unlinked).

### 3. Binary Queue Marker (`/ftpq/Game_<MAC>_<YYYYMMDD>T<HHMMSS>.ftpq`)

Defined by `SlippiFtpQueueRecord` in `kernel/SlippiFileWriter.c` (**332 bytes**, big-endian ARM layout; loader accepts legacy 328-byte v1 records with `attempts = 0`):

| Offset | Type | Field | Description |
|---|---|---|---|
| `0x000` | `char[64]` | `local_path` | NUL-terminated secondary-drive spool path, e.g. `"/slpz/Game_002147A8C923_20261219T153106.slpz"`. Validated on load to start with `"/slpz/"`. |
| `0x040` | `char[256]` | `remote_path` | NUL-terminated logical remote `.slp` path including console nickname and `ftp_directory`, e.g. `"wii-15/Game_002147A8C923_20261219T153106.hay hay.slp"`. (`SlippiFTP` derives `.slpz`, `.slp.meta.json`, and `.slp.diag.json` from this stem.) |
| `0x140` | `u32` | `offset` | Last client-observed compressed byte offset (`spoolSentOffset` / `backlogSentOffset`). Recorded for diagnostics/checkpointing; actual resume queries the server's authoritative `SIZE`. |
| `0x144` | `u32` | `complete` | `0` while match is still in progress; set to `1` once `slpz_finish()` and `f_sync(&spoolFile)` succeed at `isGameEnd`. Validated `<= 1` on load. |
| `0x148` | `u32` | `attempts` | Count of file-specific failures (`FR_*` other than missing file, `SLIPPI_FTP_UPLOAD_FAIL` / `ERROR` on start or finish). Used to prioritize `(lowest attempts, newest timestamp)` and apply `30 s` backoff after `>= 3` failures. |

> [!NOTE]
> **Dedicated Queue Directory & Write-Amplification Avoidance:** Queue markers live in `/ftpq/` (`SLIPPI_FTPQ_DIR = "/ftpq"`) instead of `/slpz/`, keeping `/slpz/` strictly `.slpz`-only and ensuring `findNewestFtpQueue()` scans stay `O(1)` even with thousands of archived `.slpz` files. `.ftpq` is **not** rewritten after every `10 KB` FTP send pass. It is written at most **3 times during a healthy or stalled match**: (1) created with `{offset=0, complete=0}` at match start (creating `/ftpq` lazily on `FR_NO_PATH`), (2) updated on a mid-game send failure or at match end `{offset=spoolSentOffset, complete=1}`, and (3) deleted via `removeFtpQueueRecord()` (`f_unlink`) as soon as FTP confirms `226 Transfer complete`.

---

## Match Lifecycle & State Machine

```mermaid
stateDiagram-v2
    [*] --> IdleBetweenGames

    state IdleBetweenGames {
        [*] --> CheckBacklog
        CheckBacklog --> DrainChunk : bytesRead==0, !inGame, backlogMayExist, NetIsReady, best .ftpq
        DrainChunk --> DrainChunk : 10 KB per 10ms via SIZE / REST / STOR
        DrainChunk --> UnlinkFTPQ : offset == f_size and 226 OK
        DrainChunk --> Cooldown : network stall or error (save .ftpq; 5s / 30s backoff)
        Cooldown --> CheckBacklog : cooldown elapsed
        UnlinkFTPQ --> CheckBacklog
    }

    IdleBetweenGames --> MatchStart : isNewGame (preempts and checkpoints active backlog)

    state InMatch {
        MatchStart : Open .slp and .slpz, write 15B headers, create .ftpq (defer FTP connect)
        DiskWrite : Write raw .slp (16 KB aligned buf) + encoded .slpz (8 KB aligned buf); coalesced f_sync every 5000 ms
        BackpressureCheck : Check SlipMem pending bytes (SlipMemCursor - nextReadPos)
        FtpCatchup : Start or pump spooled FTP (SIZE/REST, <= 10 KB, 5s stall window)

        MatchStart --> DiskWrite
        DiskWrite --> BackpressureCheck
        BackpressureCheck --> FtpCatchup : pending < 1.5 MB (SLIPMEM_SIZE / 2)
        BackpressureCheck --> AdvanceCursor : pending >= 1.5 MB (shed FTP, drain RAM to USB)
        FtpCatchup --> AdvanceCursor
        AdvanceCursor --> DiskWrite : next cycle (100 ms normal, 1 ms if >= 16 KB backlog)
    }

    InMatch --> GameEnd : isGameEnd (0x39)

    state GameEnd {
        FinalizeDisk : Build shared footer, finalize & close .slp FIRST, finalize .slpz + .ftpq (complete=1), drain active stream (inGame-abortable), upload .diag.json v3
        DeferToDrainer : Queue completed .ftpq for preemptible idle drainer (backlogMayExist=true, 10 ms cadence)

        FinalizeDisk --> DeferToDrainer : dual-spool stream inactive/failed with .ftpq
        FinalizeDisk --> Done : active stream finished with 226 (.ftpq removed)
        DeferToDrainer --> Done
    }

    GameEnd --> IdleBetweenGames
```

---

## Key Mechanisms in `SlippiFileWriter.c`

### 1. Deferred Network Handshake at Match Start

In direct-stream mode (`!dual_spool_this_game`), `SlippiHandlerThread` must open the FTP control socket, authenticate, upload `.meta.json`, negotiate `PASV`, and issue `STOR` during `isNewGame` before streaming the 15-byte header. Over congested venue Wi-Fi, that multi-RTT handshake can take `1–4 seconds`, allowing tens of kilobytes to accumulate in `SlipMem`.

In **Hybrid Dual-Spool Mode**, `isNewGame` performs **zero network I/O**:
1. Opens `currentFile` (`/Slippi/*.slp`) and buffers the 15-byte header in `slpWriteBuf[0..14]` (avoiding an unaligned 15-byte `f_write` / `f_sync`).
2. Opens `spoolFile` (`/slpz/*.slpz`), resets the `.slpz` encoder (`slpz_reset()`), and buffers the compressed 15-byte header in `spoolWriteBuf` (no immediate `f_sync`).
3. Constructs `ftp_remote_path` (inserting `.<nickname>` before `.slp` and prepending `ftp_directory`) and writes the initial `.ftpq` record (`complete = 0`).
4. Immediately proceeds to drain the first `readBuf` (`<= 10,000 B`) to both local buffers before attempting `slippi_ftp_start_spooled_upload()`.

### 2. Disk-First Execution, Sector-Aligned Buffering & Coalesced `5000 ms` `f_sync`

Every loop iteration with `bytesRead > 0` executes local disk writes **before** touching the network:
1. `writeSlpBuffered(&currentFile, readBuf, wrote, &slpConsumed)` (flushes in 32-byte-aligned **`16 KB`** / 32-sector chunks from `slpWriteBuf`)
2. `writeSlpzToSpool(readBuf, wrote, doPeriodicSync)` (buffers `slpz_write()` output inside `spoolFileSink` and flushes in 32-byte-aligned **`8 KB`** / 16-sector chunks from `spoolWriteBuf`)

Buffering both headers keeps `currentFile.fptr` and `spoolFile.fptr` on exact 512-byte sector boundaries for the entire match, hitting FatFs's direct multi-sector `disk_write()` path with zero `_FS_TINY` `fs->win` read-modify-write thrashing and zero `transferbuffer` bounce copies in `usbstorage.c`. Because FAT32/exFAT `f_sync()` updates directory entries and FAT tables (requiring multiple USB bulk-only SCSI `WRITE(10)` transactions), `doPeriodicSync` triggers once every **`USB_SYNC_INTERVAL_MS` (`5000 ms`)**, keeping per-cycle USB latency minimal while flushing all remaining buffered bytes cleanly at `isGameEnd`.

### 3. `SlipMem` 50% Backpressure Gate (`1.5 MB` Threshold)

After writing `wrote` bytes to disk, `SlippiHandlerThread` computes the remaining unread bytes in the `3 MB` `SlipMem` circular buffer:

```c
u64 pending = SlippiRestoreReadPos() - (memReadPos + wrote);
if (pending < SLIPMEM_SIZE / 2) {
    /* Start or pump FTP from spoolFile */
}
```

- **Below `1.5 MB` (`0x180000` bytes):** `SlippiHandlerThread` connects/resumes FTP if needed (subject to a `5000 ms` `ftpStartAttemptTimer` cooldown after any failed attempt) and sends up to **`FTP_SPOOL_SEND_LIMIT` (`10,000` compressed bytes)** from `spoolFile` via `sendSlpzFileAvailable()`.
  - **Bounded per-pass in-game deadlines:** `slippi_ftp_set_spooled_deadline()` wraps every in-game spooled call so neither slow-loris handshakes (including `.meta.json`) nor `536 B` sub-timeout trickle links can starve USB writes:
    - Start/connect handshake (`slippi_ftp_start_spooled_upload`): **`5,000 ms`** hard wall-clock budget (`FTP_INGAME_START_BUDGET_MS`).
    - Data send pass (`sendSlpzFileAvailable`): **`1,500 ms`** soft chunk yield (`FTP_INGAME_SEND_YIELD_MS`, returns `0` without tearing down a healthy slow TCP connection) and **`3,000 ms`** hard socket abort (`FTP_INGAME_SEND_ABORT_MS`).
    - **`SlipMem` high-water abort:** Any active in-game FTP wait loop aborts immediately if `SlippiRestoreReadPos() - (memReadPos + wrote) >= SLIPMEM_SIZE / 2` (`1.5 MB`), yielding the thread back to USB draining.
  - Because `.slpz` achieves roughly **4×–6× compression** on Melee frame data, `10,000` compressed bytes correspond to `~40–60 KB` of raw replay data (~0.8–1.2 seconds of gameplay), allowing FTP to catch up rapidly after a Wi-Fi stall while capping per-cycle socket work.
  - `sendSlpzFileAvailable()` saves `restorePos = f_tell(&spoolFile)`, seeks to `*sentOffset`, reads 32-byte-aligned `2048 B` chunks, transmits them via `slippi_ftp_stream_encoded_data()`, and restores `f_lseek(&spoolFile, restorePos)` so subsequent `spoolFileSink` appends always land at EOF.
- **At or above `1.5 MB`:** All FTP operations are **completely skipped** for that cycle, and `cycle_delay_ms` drops from `100 ms` to **`1 ms`** (triggered whenever `remaining_backlog >= 16 KB`). `SlippiHandlerThread` dedicates 100% of its I/O budget to draining `SlipMem` onto USB until the ring buffer drops back below 50%, preventing `SLP_READ_OVERFLOW` (`~20–32 seconds` of remaining ring buffer headroom even at 4-Ice-Climbers doubles peak data rates).

### 4. Decoupled Fault Isolation Between `.slp` and `.slpz`

The two local files fail independently so a glitch in one format does not destroy the other:

| Fault Scenario | Effect on `/Slippi/*.slp` (`currentFile`) | Effect on `/slpz/*.slpz` (`spoolFile`) & FTP |
|---|---|---|
| **Network stall / TCP drop mid-game** | Unaffected (`f_write` continues uninterrupted) | `transfer_exact` times out after **`5 s`** (`stream_upload.spooled`); control socket aborted first; `.ftpq` checkpoints `spoolSentOffset`; retries `SIZE`/`REST` every `5 s` while `spoolFile` keeps recording |
| **`currentFile` write error (`slpWrote != wrote`) in dual mode** | `currentFile` closed (`hasFile = false`) | `spoolFile` and live FTP upload **continue** normally |
| **`spoolFile` write/compress error (`writeSlpzToSpool < 0`)** | `currentFile` **continues** recording and finalizes at game end | `spoolHealthy = false`; active FTP stream cancelled; `.ftpq` deleted at game end so a corrupt spool is never queued |
| **USB unplugged mid-game** (`!USBStorage_IsInserted_SlippiThread()`) | `hasFile = false`, `usb:` unmounted | Active spooled/backlog FTP stream cancelled; state reset; **next match** automatically runs in direct RAM-to-FTP live streaming mode |
| **USB hot-inserted mid-game** | Mounts `usb:`, sets `backlogMayExist = true`; skips partial current game (`memReadPos = SlippiRestoreReadPos()`) **only when `!ftp_streaming_this_game`** so active live FTP streams stay contiguous | **Next match** automatically upgrades back to Hybrid Dual-Spool Mode |
| **`SLP_READ_OVERFLOW`** (`SlipMem` wrapped `>= 3 MB` behind `memReadPos`) | Advances `memReadPos`; closes open files if `!inGame` (`cancel_reason = 3`) | Cancels active FTP stream (cannot produce a valid replay once ring bytes are overwritten); uploads `.diag.json` if `!inGame` |

### 5. Game-End Finalization & Single-Source-Of-Truth Footer

When `SlippiMemoryRead()` encounters `SLP_CMD_RECEIVE_GAME_END` (`0x39`), `isGameEnd` triggers deterministic finalization:

1. **Shared Footer Construction:** `buildSlpFooter(footer, &reader)` runs **once** into a `2048 B` static buffer, assembling `startAt`, `lastFrame`, `consoleNick`, validated per-port SI controller metadata (`SlippiReadControllerMetadata(0..3)`), and `playedOn: "nintendont"`. Both `.slp` and `.slpz` receive these exact bytes.
2. **Immediate `.slp` Finalization & Close:** `completeFileWithFooter(&currentFile, footer, writePos, writtenByteCount)` checks every `f_write`/`f_lseek`/`f_sync` result and `f_close(&currentFile)` runs **before** any spool finalization or `5–15 s` FTP `SHUT_WR`/`226` wait, shrinking the post-`"GAME!"` power-off / USB-yank `.slp` corruption window to `<100 ms`.
3. **Spool Completion & Queue Promotion:** `writeSlpzToSpool(footer, writePos, false)` + `slpz_finish(spoolFileSink)` + `flushSpoolBuffer()` + `f_sync(&spoolFile)` emit the final `BFINAL=1` DEFLATE block and flush any trailing partial buffer. `.ftpq` is saved with **`complete = 1`** and `offset = spoolSentOffset`—making the replay crash-safe for future backlog drain even if power or Wi-Fi drops immediately afterward.
4. **Active Stream Drain (Preemptible):** If `ftp_streaming_this_game` is active, `sendSlpzFileAvailable(&spoolFile, &spoolSentOffset, 0xFFFFFFFFu, 0, true)` runs under `slippi_ftp_set_spooled_deadline(0, 0, true)` (aborting promptly if `gameState.inGame` latches true for a quick rematch), followed by `slippi_ftp_finish_stream_upload()` (`SHUT_WR` drain + `226`). On `226`, `.ftpq` is immediately unlinked. If draining or finishing fails, `ftp_streaming_this_game` is cleared to arm step 7.
5. **Close & Verify Local Files:** `spoolFile` is synced and closed; finalized `.slp` and `.slpz` files are verified via `f_open_secondary_drive(..., FA_READ)`.
6. **Diagnostics Sidecar (`.diag.json` v3):** `slippi_ftp_upload_diagnostics(ftp_remote_path)` uploads `<remote_path>.diag.json` immediately after file verification (recording `storage.slp_ok`, `storage.spool_ok`, `storage.usb_max_write_ms`, and `storage.pending_ftpq_count`).
7. **Post-Game Catch-Up (Non-Blocking in Dual-Spool Mode):** If `!ftp_streaming_this_game`:
   - **Dual-spool with `.ftpq` (`dual_spool_this_game && spoolFinalized && currentQueueAvailable`):** Does **not** call synchronous `slippi_ftp_upload_replay_file()`. Sets `backlogMayExist = true`, clears `backlogRetryTimer = 0`, and sets `cycle_delay_ms = 10` so the `gameState.inGame`-preemptible idle drainer picks it up ~10 ms later without risking `SlipMem` overflow if Match `N+1` starts immediately.
   - **Non-queued fallback** (`!dual_spool_this_game` or `.ftpq` creation failed): Calls `slippi_ftp_upload_replay_file()` (whose `send_from_file()` loop also aborts immediately if `gameState.inGame` turns `true`).

---

## Between-Game Backlog Drain (Anti-Poison-Pill, Newest-First)

Whenever Melee is idle on menus or Character Select (`reader.lastReadResult.bytesRead == 0 && !gameState.inGame && backlogMayExist && NetIsReady()`):

1. **Idle Scan Gating (`backlogMayExist`):**
   An in-memory `backlogMayExist` flag prevents idle `10 Hz` USB directory scans when the queue is empty. It is initialized `true` on boot, set `true` on USB hot-insert or whenever a match leaves an undrained `.ftpq`, and cleared to `false` as soon as `findNewestFtpQueue()` finds zero completed `.ftpq` entries (also resetting `backlogRetryTimer` and `backlogRecord.attempts`).
2. **Discovery (`findNewestFtpQueue` — Lowest Attempts, Then Newest):**
   Scans `usb:/ftpq` (or `sd:/ftpq`) for `*.ftpq` files whose `loadFtpQueueRecord()` succeeds with `record.complete == 1`. Selection chooses `(lowest record.attempts, lexicographically newest filename)`: unattempted replays (`attempts == 0`) still drain **newest-first** (`Game_<MAC>_<YYYYMMDD>T<HHMMSS>.ftpq`), while any file-specific failure (`attempts++`) immediately lets older queued matches jump ahead instead of head-of-line blocking the queue.
3. **Orphan Cleanup & Resumable Start:**
   - If opening `record.local_path` fails with `FR_NO_FILE` or `FR_NO_PATH`, the orphaned `.ftpq` marker is immediately unlinked without arming a retry timer. Other `f_open` errors increment `attempts` and back off.
   - Calls `slippi_ftp_start_spooled_upload(record.local_path, record.remote_path, /*send_metadata=*/false, /*max_resume_offset=*/(u32)f_size(&backlogFile))` under `slippi_ftp_set_spooled_deadline(0, 0, true)`.
   - Controller metadata sidecar upload is **skipped** (`send_metadata = false`) because live `0x13080020` shared memory may already reflect a later game's CSS controller probes, and the completed `.slpz` already contains that match's exact controller metadata embedded in its UBJSON footer.
   - `backlogSentOffset` is initialized from `slippi_ftp_get_resume_offset()` (the server's `SIZE` response). If the server reports `SIZE > f_size(&backlogFile)`, `ftp_query_and_seek_resume()` resets `offset = 0` and skips `REST` so `STOR` cleanly overwrites the bogus server partial from byte 0.
4. **High-Cadence Non-Starving Pump (`1000 KB/s` ceiling):**
   While `backlogActive` is true, each iteration sends up to `10,000 B` (`FTP_SPOOL_SEND_LIMIT`) under `slippi_ftp_set_spooled_deadline(0, 0, true)` and sets `cycle_delay_ms = 10` (`10 ms` sleep between chunks at thread priority `0x40`). Upon reaching `backlogSentOffset == f_size(&backlogFile)`, `slippi_ftp_finish_stream_upload()` closes the data channel, verifies `226`, unlinks the `.ftpq` file, and clears `backlogRecord.attempts` / `backlogRetryTimer`.
5. **Backoff & Instant Game-Start Preemption:**
   - Network disconnects (`SLIPPI_FTP_CONNECT_FAIL` / `SLIPPI_FTP_AUTH_FAIL`) and mid-transfer `inGame` preemptions preserve `attempts` so healthy replays stay newest-first; file-specific `UPLOAD_FAIL` / `ERROR` responses increment `attempts` and persist `.ftpq`.
   - Retry cooldown is **`5,000 ms`** while `attempts < 3`, escalating to **`30,000 ms`** once `attempts >= 3` to avoid hammering the server on a permanently rejected file.
   - The moment `gameState.inGame` latches `true` (checked at the **top** of the `while (1)` loop and inside every FTP wait loop via `spooled_pass_expired()`), `SlippiHandlerThread` immediately cancels the backlog FTP sockets, closes `backlogFile`, checkpoints `backlogRecord.offset` to `.ftpq`, sets `backlogMayExist = true`, and yields 100% of disk and network resources to the new live match.
