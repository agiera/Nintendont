# Hybrid FTP & USB Replay System

Slippi Nintendont implements a **hybrid local-storage and network-streaming replay pipeline** that simultaneously records standard `.slp` replays to a secondary storage device (typically USB) while durability-spooling and streaming compressed `.slpz` replays over FTP.

The system is designed for tournament and venue environments where Wii 2.4 GHz Wi-Fi or USB Ethernet links experience packet loss, multi-second stalls, NAT traversal quirks, or complete drops—while guaranteeing **zero gameplay frame hitches** on the single-core ARM926 Starlet co-processor and **zero lost replays** as long as secondary storage remains attached.

---

## Design Goals

1. **Zero Gameplay Impact (`60.00 Hz` NTSC Melee)**
   Compression (`slpz_write`), FAT filesystem writes, and TCP socket operations must never starve Nintendont's `_main` hardware emulation loop (`EXI`, `SI` controller polling, `DI` interrupts) or GameCube disc reads (`DIReadThread`).
2. **Immediate Local `.slp` Usability**
   Players and TOs unplugging a USB drive after a set receive standard, finalized `/Slippi/Game_<MAC>_<TIMESTAMP>.slp` files—complete with patched `raw` byte lengths and UBJSON metadata footers—requiring no post-hoc decompression.
3. **Resumable Network Durability**
   Every FTP transfer in hybrid mode is backed by an append-only compressed spool (`/slpz/*.slpz`) and a compact binary queue marker (`/slpz/*.ftpq`). Interrupted uploads resume from the server's exact persisted byte offset via FTP `SIZE` + `REST` during the match, at match end, or between games (newest match first).
4. **Graceful Degradation Across Hardware States**
   Storage and FTP operate independently or together. Unplugging USB mid-session degrades cleanly to direct RAM-to-FTP live streaming; losing Wi-Fi degrades cleanly to local `.slp` + `.slpz` recording with automatic background catch-up when connectivity returns.
5. **Flash Endurance & Low Write Amplification**
   FAT `f_sync()` calls on active files are coalesced to a `2000 ms` cadence (`USB_SYNC_INTERVAL_MS`), and `.ftpq` queue markers are written only at state transitions (create, failure checkpoint, game-end completion) rather than on every 10 KB send chunk.

---

## High-Level Architecture

```mermaid
flowchart LR
    subgraph PPC["Broadway (PowerPC) - Melee"]
        Gecko["Slippi Recording Codeset (EXI Slot A/B DMA)"]
        SIProbe["CSS SI CMD 0xA0xx Controller Metadata Probe"]
    end

    subgraph MEM2["Shared MEM2 Regions"]
        SlipMem["SlipMem Ring Buffer (3 MB @ 0x12B80000)"]
        XData["SI Metadata Region (4 x 0x2B0 B @ 0x13080020)"]
    end

    subgraph ARM["Starlet (ARM926) - SlippiHandlerThread (prio 0x40)"]
        Reader["SlippiMemoryRead() Message-Aligned Reader"]
        Footer["buildSlpFooter() Shared UBJSON Builder"]
        SLPZ["slpz_write() / slpz_finish() (XOR Delta + DEFLATE)"]
        FTP["SlippiFTP Client (Non-Blocking IOS Sockets)"]
    end

    subgraph Disk["Secondary Drive (USB or SD)"]
        RawSLP["/Slippi/Game_*.slp (Uncompressed Replay)"]
        SpoolSLPZ["/slpz/Game_*.slpz (Sync-Flushed Spool)"]
        QueueFTPQ["/slpz/Game_*.ftpq (332 B Queue Marker)"]
    end

    subgraph Server["Remote FTP Replay Server"]
        MetaSidecar["Game_*.slp.meta.json"]
        RemoteSLPZ["Game_*.slpz (SIZE / REST / STOR)"]
        DiagSidecar["Game_*.slp.diag.json"]
    end

    Gecko -->|"EXI DMA + Persistent Byte Framer"| SlipMem
    SIProbe --> XData
    SlipMem --> Reader
    XData --> Footer
    XData --> FTP

    Reader -->|"1. Write raw chunks"| RawSLP
    Footer -->|"Patch raw_len @ +11 + footer"| RawSLP

    Reader -->|"2. Encode raw chunks"| SLPZ
    Footer -->|"Encode identical footer"| SLPZ
    SLPZ -->|"spoolFileSink"| SpoolSLPZ
    Reader -.->|"Create / checkpoint / unlink"| QueueFTPQ

    SpoolSLPZ -->|"3. Read @ spoolSentOffset (SlipMem < 1.5 MB)"| FTP
    QueueFTPQ -.->|"4. Between-game drain (newest complete=1)"| FTP

    FTP --> MetaSidecar
    FTP --> RemoteSLPZ
    FTP --> DiagSidecar
```

*(When secondary storage is disabled or unplugged, step 1–2 bypass disk and `Reader` streams directly through `SLPZ` into `FTP` over `stream_sink`.)*

---

## Operating Modes Matrix

At each match start (`isNewGame`), `SlippiHandlerThread` in `kernel/SlippiFileWriter.c` evaluates runtime configuration and hotplug state to select the active pipeline for that match:

| Mode | Condition | Local `/Slippi/*.slp` | Local `/slpz/*.slpz` + `/ftpq/*.ftpq` | Network Upload Path | Failure Recovery |
|---|---|---|---|---|---|
| **Disabled** | `!NIN_CFG_SLIPPI_REPLAYS` and `!(NIN_CFG_SLIPPI_FTP && NIN_CFG_NETWORK)` | None | None | None (`SlippiHandlerThread` is not spawned) | N/A |
| **Storage-Only** | `storage_enabled && usb_ready && !ftp_enabled` | Written & finalized | None | None | Periodic `2 s` `f_sync`; skips partial game on mid-game USB hot-insert |
| **FTP-Only (Direct Stream)** | `ftp_enabled && !(storage_enabled && usb_ready)` | None | None | Live RAM → `slpz_write` → TCP `STOR *.slpz` (`30 s` stall window) | `.diag.json` still uploaded at game end; no local file fallback |
| **Hybrid Dual-Spool** *(Primary)* | `storage_enabled && ftp_enabled && usb_ready` *(and `SLIPPI_LAG_MODE != 2`)* | Written & finalized | Written, finalized & queued | Disk-first spool → `SIZE`/`REST`/`STOR *.slpz` when `SlipMem < 50%` (`5 s` start budget, `1.5 s` soft yield / `3 s` hard send abort, `1.5 MB` high-water abort) | Mid-game `SIZE`/`REST` retry (`5 s` cooldown) → `.slp` finalized first at game end → `inGame`-preemptible `.ftpq` backlog drain (`(lowest attempts, newest)` order) |
| **Uncompressed Diag (`LAG-RAW`)** | `SLIPPI_LAG_MODE == 2` with Storage + FTP | Written & finalized | Disabled (`dual_spool_this_game = false`) | Live RAM → raw TCP `STOR *.slp` (`30 s` stall window) | Falls back to one-shot `STOR *.slp` from `/Slippi/*.slp` at game end if stream fails |

---

## Configuration & Storage Drive Mapping

### Three-Gate FTP Enablement

For FTP uploads to initialize and transmit, **all three** configuration gates must be active:

1. **`NIN_CFG_NETWORK`** (`bit 13` in `NIN_CFG.Config`, toggled via *Slippi Settings → Slippi Networking*): Initializes IOS `/dev/net/kd/request` (`NWC24`), `/dev/net/ip/top`, Wi-Fi MAC (`wifi_mac_address`), and idle Wi-Fi reconnect monitoring in `kernel/net.c`.
2. **`NIN_CFG_SLIPPI_FTP`** (`bit 16` in `NIN_CFG.Config`, toggled via *Slippi Settings → Slippi FTP Upload*): Enables `slippi_ftp_init()` and FTP scheduling inside `SlippiFileWriter.c`.
3. **`slippi_settings->ftp_enabled`** (loaded by the PPC loader from `/slippi_console.dat` into MEM2 at `0x93003500` / ARM `0x13003500`; see `common/include/Slippi.h`): Supplies credentials and server endpoint:
   - `ftp_enabled` (`u32`, `1` = enabled)
   - `ftp_server` (`char[64]`, **must be a dotted-quad IPv4 literal** e.g. `"192.168.1.50"`; the ARM kernel parses octets directly and performs no DNS resolution)
   - `ftp_port` (`u16`, defaults to `21` if `0`)
   - `ftp_username` (`char[32]`) / `ftp_password` (`char[32]`)
   - `ftp_directory` (`char[64]`, defaults to `"/"`; prepended to remote filenames when non-root)

### Main Drive vs. Secondary Drive Semantics

Nintendont separates the **game ISO drive** (*main drive*) from the **replay storage drive** (*secondary drive*) via `NIN_CFG.UseUSB` (`kernel/common.c`):

| `NIN_CFG.UseUSB` | Game ISO (*Main Drive*) | Replay & Spool (*Secondary Drive*) | `use_usb` in `SlippiFileWriter.c` | Hotplug Support |
|---|---|---|---|---|
| `0` *(Typical Wii setup)* | `sd:` (SD card) | `usb:` (USB flash drive) | `true` (`ConfigGetUseUSB() != 1`) | Full live USB hotplug (`USBStorage_IsInserted_SlippiThread`) |
| `1` | `usb:` (USB drive) | `sd:` (SD card) | `false` | Assumed mounted at boot (`STORAGE_MOUNT`) |

> [!IMPORTANT]
> Replay `.slp` files, `.slpz` spools, and `.ftpq` markers **always** target the secondary drive (`f_open_secondary_drive` / `f_mkdir_secondary_drive`). Keeping replay writes off the main drive avoids I/O bus contention with synchronous GameCube disc reads (`DIReadThread`) and prevents concurrent thread entry into Nintendont's non-reentrant FatFs UTF-8 path conversion buffer (`tmpwchar` in `fatfs/ff_utf8.c`).

---

## Codebase Map

| File | Responsibility |
|---|---|
| `kernel/SlippiFileWriter.c` / `.h` | `SlippiHandlerThread` (`0x40`), dual `.slp` + `.slpz` writer, `.ftpq` persistence, between-game backlog drain, UBJSON footer & SI controller metadata validation |
| `kernel/SlippiFTP.c` / `.h` | Non-blocking FTP client, `PASV` + NAT fallback, `SIZE`/`REST` resume, `SHUT_WR` socket drain, control-first cancel, TCP MSS restoration, `.meta.json` & `.diag.json` sidecars |
| `kernel/SlippiCompress.c` / `.h` | Streaming `.slpz` encoder (16-slot per-player XOR delta filter + 1-probe LZ77 fixed-Huffman DEFLATE with `Z_SYNC_FLUSH` boundaries) |
| `kernel/SlippiMemory.c` / `.h` | `3 MB` `SlipMem` circular buffer (`0x12B80000`), persistent EXI DMA byte framer (`memFraming`), split-DMA-safe `SlippiMemoryRead` |
| `kernel/net.c` / `.h` & `SlippiNetwork.c` | ARM IOS `/dev/net/ip/top` socket wrappers, boot DHCP wait (`8 s`), idle link health checks, and `ftp_busy`-safe Wi-Fi reconnects |
| `kernel/usbstorage.c` / `.h` | Bulk-only USB mass storage driver and split main-thread / Slippi-thread hotplug state machine (filtering out USB LAN `0b95:7720`) |
| `kernel/SlippiLag.c` / `.h` | Opt-in (`SLIPPI_LAG_MODE=1..3`) per-frame timing & Starlet main-loop stall profiler in upper MEM2 (`0x13082000..0x130FFFFF`) |

---

## Design Documents in `./docs/ftp/`

- **[Dual-Spool Pipeline, State Machine & Backlog Drain](./dual-spool-and-backlog.md)** — On-disk layout (`/Slippi/*.slp`, `/slpz/*.slpz`, `/ftpq/*.ftpq`, `/lag/lag_*.csv`), per-cycle execution order, `1.5 MB` `SlipMem` backpressure shedding, match-end finalization, newest-first idle drain, and USB hotplug / fault transitions.
- **[FTP Wire Protocol, `.slpz` Format & Server Contract](./protocol-and-compression.md)** — Non-blocking IOS socket timeouts, `SIZE`/`REST`/`STOR` wire sequences, control-first abort semantics, IOS `536 B` TCP MSS recovery, `.slpz` delta-DEFLATE specification, `.meta.json` / `.diag.json` schemas, and server requirements.
- **[Real-Time Scheduling, Memory Map & Hardware Constraints](./threading-and-memory.md)** — Starlet thread priority hierarchy (`0x40` vs. `0x50` vs. `0x78`), adaptive loop pacing, MEM2 address map, `8 KB` stack & `16 KB` D-cache budgets, EXI DMA framing, and hardware fault-injection benchmark summary.
