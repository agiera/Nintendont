# FTP Wire Protocol, `.slpz` Format & Server Contract

`kernel/SlippiFTP.c` and `kernel/SlippiCompress.c` implement a specialized, zero-dynamic-heap (aside from 32-byte-aligned IOS IPC bounce buffers in `sendto`/`poll`) FTP client and streaming `.slpz` compressor tailored to the quirks of Wii IOS `/dev/net/ip/top` sockets and lossy venue Wi-Fi.

---

## Remote File Naming Convention

For a match starting at `gameStartTime` on console MAC `00:21:47:A8:C9:23` with console nickname `"hay hay"` and `ftp_directory = "station-3"`:

| Artifact | Path Sent in FTP `STOR` / `SIZE` | When Uploaded | Purpose |
|---|---|---|---|
| **Logical Replay Stem** (`ftp_remote_path`) | `station-3/Game_002147A8C923_20261219T153106.hay hay.slp` | *(Used directly only in `SLIPPI_LAG_MODE=2` uncompressed builds)* | Base stem stored in `.ftpq` `remote_path` |
| **Controller Metadata Sidecar** | `station-3/Game_002147A8C923_20261219T153106.hay hay.slp.meta.json` | Before `STOR` on initial stream attempt (`send_metadata == true`) and one-shot fallback | Delivers CSS SI controller metadata (`{"ubjson_hex":"..."}`) before game end for live overlays; server merges or cross-checks at ingest |
| **Compressed Replay Stream / Spool** | `station-3/Game_002147A8C923_20261219T153106.hay hay.slpz` | Live stream, `SIZE`/`REST` catch-up, post-game fallback, and between-game `.ftpq` drain | Sync-flushed delta-DEFLATE `.slp` payload |
| **Diagnostics Sidecar** | `station-3/Game_002147A8C923_20261219T153106.hay hay.slp.diag.json` | Once after `isGameEnd` (or post-game `SLP_READ_OVERFLOW`) when `!gameState.inGame` | Version 3 JSON telemetry (socket stalls, ring backlog, TCP MSS raises, storage/USB health, pending `.ftpq` count, IOS rev, RTC check, lag summary, SI probe counters) |

*(If `nickname` is empty, the `.<nick>` segment is omitted; if `ftp_directory` is `""` or `"/"`, no directory prefix is added.)*

---

## Resumable `SIZE` / `REST` / `STOR` Wire Sequence

In Hybrid Dual-Spool Mode (and during post-game `.slpz` one-shot uploads and between-game `.ftpq` backlog drains), **the FTP server is the source of truth** for how many bytes of `<remote>.slpz` were durably received prior to an interruption.

```mermaid
sequenceDiagram
    participant W as Wii (SlippiFTP.c)
    participant S as FTP Server

    Note over W,S: 1. Initial Spooled Stream Attempt (spoolSentOffset == 0)
    W->>S: TCP Connect (5s non-blocking timeout)
    S-->>W: 220 Welcome
    W->>S: USER <username> / PASS <password>
    S-->>W: 230 Logged in
    opt Controller metadata present on ports 0..3
        W->>S: TYPE I -> PASV -> STOR <stem>.slp.meta.json
        W-->>S: {"ubjson_hex":"..."} + SHUT_WR drain
        S-->>W: 226 Transfer complete
    end
    W->>S: TYPE I
    S-->>W: 200 Type set to I
    W->>S: SIZE <stem>.slpz
    S-->>W: 550 File not found (resume_offset = 0)
    W->>S: PASV
    S-->>W: 227 Entering Passive Mode (h1,h2,h3,h4,p1,p2)
    W->>S: Data TCP Connect (PASV IP, fallback to ftp_server IP) + TCP_NODELAY
    W->>S: STOR <stem>.slpz
    S-->>W: 150 Opening binary data connection
    loop Every low-backlog cycle (<= 10,000 B compressed per pass)
        W-->>S: Sync-flushed .slpz bytes (5s stall timeout)
    end

    Note over W,S: 2. Mid-Game Wi-Fi Blackhole (> 5s zero progress)
    W-xS: Close CONTROL socket FIRST (no QUIT), wait 250ms, close DATA socket
    Note right of S: Control lost mid-transfer: retain partial <stem>.slpz (N bytes), do not finalize match

    Note over W,S: 3. Mid-Game Resume (5s cooldown) OR Between-Game .ftpq Drain
    W->>S: TCP Connect -> USER/PASS -> TYPE I (skip .meta.json when offset > 0 or backlog)
    W->>S: SIZE <stem>.slpz
    S-->>W: 213 <N>
    W->>S: REST <N>
    S-->>W: 350 Restarting at <N>
    W->>S: PASV -> Data Connect -> STOR <stem>.slpz
    S-->>W: 150 Opening binary data connection
    Note over W: f_lseek(spoolFile, N)
    W-->>S: Remaining .slpz bytes [N..EOF] + SHUT_WR drain + close
    S-->>W: 226 Transfer complete
    W->>S: QUIT
    Note over W: f_unlink(<stem>.ftpq)
```

---

## IOS Socket Engine & Network Resilience (`SlippiFTP.c`)

Wii's ARM-side IOS socket driver (`/dev/net/ip/top`) exhibits several non-POSIX behaviors that previously caused permanent thread hangs, truncated uploads ingested as complete, or severe post-stall throughput collapse. `SlippiFTP.c` addresses each explicitly:

### 1. Non-Blocking Sockets & Bounded Timeouts

Every control and data socket is immediately switched to non-blocking mode via `IOCTL_SO_FCNTL` (`F_SETFL = 4, O_NONBLOCK = 4`). All waits sleep cooperatively with `mdelay(10)` (or `mdelay(50)` on non-`EAGAIN` send errors) so lower-priority work never busy-spins:

| Operation | Timeout | Constant / Location | Rationale |
|---|---|---|---|
| TCP `connect()` (control & data) | **`5,000 ms`** | `FTP_CONNECT_TIMEOUT_MS` (`ftp_connect_socket`) | Polls `connect()` until `0` or `-30` (`EISCONN`); fails fast on hard errors (anything other than `-26 EINPROGRESS`, `-7 EALREADY`, `-6 EAGAIN`). |
| Control reply `recvfrom()` | **`10,000 ms`** | `FTP_RESPONSE_TIMEOUT_MS` (`slippi_ftp_read_response`) | Prevents indefinite hang if a server/proxy accepts TCP and blackholes `PASS`, `PASV`, or `226`. |
| `transfer_exact()` — **Spooled data** | **`5,000 ms`** | `retry_timeout_ms` (`stream_upload.spooled`) | Keeps `SlippiHandlerThread` cycling disk writes (`currentFile` + `spoolFile`) during Wi-Fi blackholes; failed streams retry `SIZE`/`REST` 5 s later. |
| Per-pass spooled deadline — **In-game** | **`5,000 ms` start / `1,500 ms` yield / `3,000 ms` send abort** | `slippi_ftp_set_spooled_deadline()` (`spooled_pass_expired`) | Caps slow-loris handshakes (incl. `.meta.json`) and `536 B` sub-timeout trickle links; also aborts immediately if `SlipMem` reaches `>= 1.5 MB` (`SLIPMEM_SIZE / 2`). Does **not** trigger a spurious Wi-Fi reconnect on budget expiry. |
| Per-pass spooled deadline — **Post-game / backlog** | **Abort on `gameState.inGame`** | `spooled_deadline_abort_on_game` / `send_from_file()` | Cancels backlog/tail drain (and synchronous non-queued `send_from_file()`) immediately when Match `N+1` starts. |
| `transfer_exact()` — **Direct / Control** | **`30,000 ms`** | `retry_timeout_ms` (non-spooled) | Direct RAM-to-FTP streaming cannot resume via `REST` without a local spool, so it rides out up to 30 s of Wi-Fi outage using the `3 MB` `SlipMem` ring. |
| `SHUT_WR` data-socket drain | **`5,000 ms`** | `ftp_finish_nonblocking_socket` | Waits for peer EOF/ACK before `close()`; aborts early if a new game starts (`abort_on_game_start && gameState.inGame`, disabled for game-start `.meta.json`). |
| Post-game `.diag.json` total budget | **`5,000 ms`** | `diagnostic_expired()` | Hard wall-clock cap across connect + login + `PASV` + `STOR`; aborts immediately if `gameState.inGame` latches true. |

*(Wrap-safe elapsed time: all timeouts use unsigned subtraction `TicksToMs(read32(HW_TIMER) - start)` rather than `TimerDiffMs`, avoiding premature `UINT_MAX` expiration when the 32-bit `1.898 MHz` Starlet `HW_TIMER` wraps every `~37.7 minutes`.)*

### 2. `PASV` NAT / Container IP Fallback (`ftp_open_data_socket`)

FTP servers running inside Docker containers, behind NAT, or across Tailscale/VPN tunnels frequently return an unreachable internal IP in `227 Entering Passive Mode (h1,h2,h3,h4,p1,p2)`.
If `ftp_connect_socket()` to the advertised `PASV` IP fails or times out:
1. The timed-out `SYN_SENT` socket is **closed** (IOS cannot re-`connect()` a failed socket descriptor).
2. A **fresh socket** is allocated and connected to `slippi_settings->ftp_server` on `data_port`.

### 3. `SHUT_WR` Drain vs. IOS Non-Blocking `close()` `RST` Bug

Calling `close()` on a non-blocking IOS TCP socket while unacknowledged bytes remain in the IOS send buffer causes IOS to emit a **TCP `RST`**, causing the FTP server to treat a 100%-transmitted file as aborted/incomplete.
On every clean data-channel completion, `ftp_finish_nonblocking_socket()` issues `IOCTL_SO_SHUTDOWN` with `SHUT_WR (1)` (queuing a proper TCP `FIN` after buffered data) and polls `recvfrom()` until the server closes its half (`0`) or up to `5,000 ms` before calling `close()`.

### 4. Control-First Abort Protocol (`slippi_ftp_cancel_stream_upload_impl`)

In FTP (`STOR`), the data connection carries raw bytes with no framing length; **closing the data socket is the normal EOF signal**. Previously, closing the data socket first during an error teardown raced the server into replying `226 Transfer complete` and ingesting a truncated match.

To prevent false completion on cancel:
1. **Close the control socket first without sending `QUIT`**.
2. If both control and data sockets were open, wait **`250 ms`** (`mdelay(250)`) so the control-channel `FIN`/`RST` arrives and is processed by the server's event loop first.
3. Close the data socket.

### 5. IOS `536 B` TCP MSS Collapse Recovery (`tcp_restore_mss`)

After consecutive TCP retransmission timeouts (RTOs) on noisy 2.4 GHz Wi-Fi, Wii's IOS TCP stack shrinks `TCP_MAXSEG` (MSS) down to the RFC 879 minimum of **`536 bytes`** and never raises it on its own, slashing throughput for the remainder of the match.
- At data-socket open, `SlippiFTP` enables `TCP_NODELAY (0x2001)` and snapshots `diagnostics.tcp.mss_start` via `getsockopt(..., TCP_MAXSEG)` (typically `1240–1460 B`).
- Once per second during active `transfer_exact()` progress, `tcp_restore_mss()` reads `TCP_MAXSEG`; if it has dropped below `mss_start`, it restores `TCP_MAXSEG` to `mss_start` via `setsockopt(..., TCP_MAXSEG)` and increments `diagnostics.tcp.raises`.

### 6. Idle Wi-Fi Reconnect Coordination (`ftp_busy`)

If an IOS socket call fails with `-39` (`ENETDOWN`) or `NetCheckHostIp()` (`IOCTL_SO_GETHOSTID`) loses its IPv4 lease, `ftp_check_link_on_error()` calls `NetRequestReconnect()`.
`SlippiNetworkHandlerThread` (`ensureNetworkReady()` in `kernel/SlippiNetwork.c`) only tears down `/dev/net/ip/top` (`NetDisconnect()`) and re-runs `NetTryConnect()` (`8.0 s` max DHCP poll: `40 × 200 ms`) when:
- `!gameState.inGame` (between matches), **and**
- `!slippi_ftp_is_busy() && !SlippiNetworkBroadcastIsBusy()` (protected by the `ftp_busy` guard around every public `slippi_ftp_*` entry point so `top_fd` is never closed underneath an active FTP ioctl).

---

## `.slpz` Streaming Compression Format (`SlippiCompress.c`)

`.slpz` is a **raw RFC 1951 DEFLATE stream** (no zlib/gzip header or trailer) applied to a **stateful Slippi frame-event XOR delta stream**. It typically compresses Melee replays by **4.5×–6.5×** (reducing `~74 KB/s` 4-ICs doubles to `~12–16 KB/s` over Wi-Fi).

### Stage 1: Slippi Event-Aware XOR Delta Filter

The filter parses the `.slp` byte stream byte-by-byte without dynamic buffering:

1. **15-Byte Raw Header (`D_HEADER`):** Passed through verbatim (`{U\x03raw[$U#l\x00\x00\x00\x00`).
2. **Command Size Table (`0x35`, `D_SIZES_LEN` / `D_SIZES`):** Passed through verbatim while populating `delta.sizes[cmd]` from the `(u8 cmd, u16 be_size)` triplets. If the first event is not `0x35`, or an unknown command (`sizes[cmd] == 0`) is encountered later (such as the UBJSON `metadata` footer starting with `'U' = 0x55`), the filter transitions to **`D_PASS`** and passes all remaining bytes through unchanged (compressing the UBJSON footer cleanly via LZ77/DEFLATE).
3. **Frame Events (`0x37` `PRE_FRAME` and `0x38` `POST_FRAME`, `D_IN_EVENT`):**
   - **Payload bytes `0..3` (big-endian `s32` frame number):** XORed against the previous 4 frame-number bytes seen for that **command type** (`delta.frame[cmd - 0x37][0..3]`). Consecutive frames differ by `0x00 0x00 0x00 0x01` (or `0x00 0x00 0x00 0x00` across multiple ports on the same frame).
   - **Payload byte `4` (`player` index `0..3`) & byte `5` (`is_follower` `0..1`):** Passed through verbatim and used to select a slot `0..15`:
     $$\text{slot} = (\text{cmd} - \text{0x37}) \times 8 + \text{player} \times 2 + \text{is\_follower}$$
     *(Active only when `player < 4`, `is_follower < 2`, and `sizes[cmd] <= 128`.)*
   - **Payload bytes `6..size-1`:** Once `delta.have` indicates a prior frame exists for `slot`, each byte is XORed with `delta.prev[slot][index]` and `delta.prev[slot][index]` is updated to the un-XORed original byte. Unchanged floats, bitflags, animation IDs, and stocks collapse into long runs of `0x00`.
4. **All Other Known Commands (`0x36`, `0x39`, `0x3A..0x3D`, `0x10`):** Consumed according to `delta.sizes[cmd]` and passed through unmodified so event alignment stays exact.

### Stage 2: Cache-Resident LZ77 + Fixed-Huffman DEFLATE with `Z_SYNC_FLUSH`

- **Working Set (`12 KB`):** Uses an `8 KB` sliding buffer (`2 × WSIZE`, `WSIZE = 4096`) and a direct 1-probe `2048`-entry hash table (`head[2048]` of `u16`, `4 KB`), fitting comfortably inside Starlet's **`16 KB` L1 data cache**.
- **Block Structure per `slpz_write()` Call:**
  1. Opens a non-final fixed-Huffman block (`BFINAL=0, BTYPE=01`).
  2. Greedily emits 3..258-byte matches (`MIN_MATCH=3, MAX_MATCH=258`) or literals, ending with end-of-block symbol `256`.
  3. Appends an empty stored block (`BFINAL=0, BTYPE=00`, byte-align padding bits, `LEN = 0x0000`, `NLEN = 0xFFFF`)—standard **`Z_SYNC_FLUSH`**.
- **Finalization (`slpz_finish()`):** Emits an empty final fixed-Huffman block (`BFINAL=1, BTYPE=01`, symbol `256`, byte-align padding).

> [!TIP]
> **Why `SIZE` + `REST` Byte-Offset Resume Works Without Re-Encoding:**
> Because `spoolFile` on USB is written **append-only** from a single continuous `slpz` encoder state across the entire match, and every `slpz_write()` chunk ends on a byte-aligned `00 00 FF FF` sync-flush marker, **any byte prefix `[0..N)` stored on the FTP server is a valid prefix of the exact bytes in `spoolFile`**. Seeking `spoolFile` to `N` (`SIZE`) and sending `[N..EOF)` via `REST N` + `STOR` produces a bit-for-bit identical `.slpz` stream on the server regardless of whether `N` landed on a sync-flush boundary or mid-packet during a TCP drop!

---

## Sidecar Schemas

### 1. `<remote_path>.meta.json` (Game-Start Controller Metadata)

Uploaded from static BSS (`FTP_METADATA_JSON_BUF = 2100 B`) when at least one SI channel (`0..3`) has valid `CMD 0xA0xx` controller metadata (`tag == 0xCA110000`, `calls > 0`, and `validateUbjsonStringDict()` passes printable-ASCII flat string-dict validation):

```json
{"ubjson_hex":"7b5501307b55046e616d6553550550686f62327d7d"}
```

`ubjson_hex` encodes `{ "0": { ... }, "1": { ... } }`—the exact UBJSON `players` dictionary body that `buildSlpFooter()` later writes into the `.slp` / `.slpz` footer at game end.

### 2. `<remote_path>.diag.json` (Post-Game Transfer & Timing Telemetry)

Uploaded on a dedicated short-lived connection (`<= 5 s` budget) after `isGameEnd`:

```json
{
  "version": 3,
  "bytes_sent": 370305,
  "stalls": 16,
  "max_stall_ms": 210,
  "max_backlog": 283875,
  "last_socket_error": -6,
  "start_result": 0,
  "cancel_reason": 0,
  "footer_result": 0,
  "finish_result": 0,
  "fallback_result": 1,
  "local_available": 1,
  "game_end_seen": 1,
  "tcp": {
    "mss_start": 1240,
    "mss_min": 1240,
    "raises": 0,
    "raise_result": 1,
    "mss_after_raise": 0
  },
  "storage": {
    "usb_ready": 1,
    "slp_ok": 1,
    "spool_ok": 1,
    "usb_max_write_ms": 18,
    "pending_ftpq_count": 0
  },
  "ios_ver": 58,
  "ios_rev": 6176,
  "rtc_epoch_suspect": 0,
  "lag": { "...": "included when built with SLIPPI_LAG_MODE != 0" },
  "controller_ports": [
    {
      "tag": "ca110000", "calls": 1, "attempts": 1, "rearms": 0, "runs": 1,
      "n_chunks": 2, "comcsr": "00000000", "iobuf0": "0200...", "cmd_idx": 2, "valid_len": 94
    }
  ]
}
```

- `storage.usb_max_write_ms`: worst single blocking FatFs `f_write()` or `f_sync()` call across `currentFile` and `spoolFile` during the match (always populated, even when `SLIPPI_LAG_MODE == 0`).
- `ios_ver` / `ios_rev`: unpacked from `0x13003000` (`ios_raw >> 16` / `ios_raw & 0xFFFF`, written by `loader/source/Patches.c`).
- `rtc_epoch_suspect`: `1` when `gameStartTime < 1577836800` (`2020-01-01T00:00:00Z`), flagging a dead CR2032 coin-cell battery.

- Sentinel `1` on `*_result` fields indicates "stage not reached / not needed" (e.g., `fallback_result: 1` when live streaming succeeded with `finish_result: 0`).
- `cancel_reason`: `0` = none, `1` = `transfer_exact` stall timeout, `2` = peer closed data socket (`0` bytes), `3` = `SLP_READ_OVERFLOW`.

---

## FTP Server Contract Summary

Any FTP server hosting Slippi Nintendont hybrid uploads must satisfy five invariants:

1. **Preserve Partial `.slpz` Staging Files on Aborted Transfers:** When a client drops the control socket mid-`STOR` (or hits the server's data-stall watchdog), retain the partial `.slpz` bytes on disk so a subsequent `SIZE <path>.slpz` returns `213 <bytes>` (or `550` if no partial exists).
2. **Support Binary `REST <offset>` + `STOR <path>.slpz` (and Overwrite on `SIZE > local_size`):** Must reply `350` to `REST <offset>` after `TYPE I` and seek/append at `<offset>` rather than truncating to `0` on `STOR`; if the server's `SIZE` exceeds the client's local file size, `ftp_query_and_seek_resume()` skips `REST` and sends `STOR` to overwrite from byte `0`.
3. **Distinguish Clean EOF from Control-Drop / Truncation:** Only treat a `STOR` as finished when the data socket closes cleanly (`FIN`) while the control session remains alive (`226`), **and** verify `.slpz` / `.slp` structural completeness (`0x39` `GAME_END` / UBJSON footer) at ingest—quarantining or keeping staging state if truncated.
4. **Reconstruct `.slp` `raw` Length on `.slpz` Decode:** Streamed and spooled `.slpz` files leave bytes `11..14` of the 15-byte `{U\x03raw[$U#l\x00\x00\x00\x00` header as `0`; the server's `.slpz` decoder patches the big-endian `u32` byte count between byte `15` and the `'U'` (`0x55`) `metadata` footer opener.
5. **Treat `.meta.json` and `.diag.json` as Auxiliary Sidecars:** Must not ingest sidecars as replay files; `.meta.json` provides early controller metadata for live streams and may be omitted on resumed/backlog `.slpz` uploads (whose UBJSON footer already embeds the metadata).
