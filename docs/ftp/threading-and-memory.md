# Real-Time Scheduling, Memory Map & Hardware Constraints

Nintendont's kernel executes inside **Starlet**, the Wii's single-core **ARM926EJ-S** co-processor (~243 MHz, 16 KB I-cache, 16 KB D-cache), under IOS's strict fixed-priority preemptive thread scheduler. Because Starlet simultaneously emulates GameCube hardware registers (`EXI`, `SI`, `DI`, `HID`, audio streaming) while running the hybrid USB + FTP replay pipeline, thread priorities, cache footprint, stack discipline, and cache-coherency barriers are first-order correctness requirements.

---

## Starlet Thread Priority Hierarchy

IOS schedules runnable threads strictly by priority (higher numeric value preempts lower):

| Priority | Thread | Stack (`kernel/kernel.ld`) | Role & Preemption Relationship |
|---|---|---|---|
| **`0x78`** | `DIReadThread` | `4 KB` (`0x1000`) | Services GameCube DVD/ISO reads from the main drive (`sd:` or `usb:`). Highest priority so Melee asset loads never stall. |
| **`0x78`** | `SlippiNetworkHandlerThread` | `8 KB` (`0x2000`) | Direct console-to-Dolphin TCP relay (`port 51441`) and between-game idle Wi-Fi reconnect manager (`ensureNetworkReady`). Sleeps in `poll(..., 1000)` when no local relay client is attached. |
| **`0x50`** | `_main` (Kernel Loop) | `8 KB` (`0x2000`) | Polls Broadway IPC/DMA, fires `SI` controller interrupts (~240 Hz), `DI`/`EXI` interrupts (~120 Hz), consumes Slippi EXI Slot A/B DMA into `SlipMem`, and polls `USBStorage_UpdateRegisters_MainThread()`. |
| **`0x50`** | `NetFailsafeThread` | `4 KB` (`0x1000`) | Pre-boot only (shut down before `STORAGE_INIT` once loader signals `0x0DEA`). |
| **`0x40`** | **`SlippiHandlerThread`** | **`8 KB` (`0x2000`)** | **Hybrid USB + FTP writer (`SlippiFileWriter.c`)**: `SlippiMemoryRead()`, `.slpz` compression, FatFs secondary-drive writes, and all `SlippiFTP` socket operations. |

> [!WARNING]
> **`SlippiHandlerThread` MUST stay strictly below `_main` (`0x40 < 0x50`):**
> Running `SlippiHandlerThread` at `0x78` caused `slpz_write()` (`~12–13 ms` pure ARM926 CPU time per `10 KB` chunk) to block `_main` from servicing `SI`/`EXI`/`DI` interrupts for `>12 ms` consecutively, producing severe gameplay hitches (`dt_us` up to `34.7 ms`, `41` frames `>25 ms` in a 20-second 4-Ice-Climbers doubles match). At **`0x40`**, `_main` (`0x50`) and `DIReadThread` (`0x78`) freely time-slice `slpz_write()` every few hundred microseconds—keeping `_main` loop gaps `< 0.85 ms` (`22×` reduction) with **zero** gameplay frame drops even under `74 KB/s` 8-character doubles load and `284 KB` catch-up backlogs. See [`../LAG_REPRO_RESULTS.md`](../LAG_REPRO_RESULTS.md) for the full A/B hardware dataset.

---

## Adaptive Loop Pacing (`cycle_delay_ms`)

`SlippiHandlerThread` adjusts its `mdelay(cycle_delay_ms)` dynamically at the end of every iteration based on operating mode and unread `SlipMem` backlog:

| State | `cycle_delay_ms` | Effective Drain Rate Ceiling | Purpose |
|---|---|---|---|
| **Normal Steady State** (in-game or idle) | **`100 ms`** (`THREAD_CYCLE_TIME_MS`) | `~100 KB/s` (`10,000 B` / `100 ms`) | Comfortably exceeds singles (`~28–47 KB/s`) and 4-ICs doubles (`~74 KB/s`) while yielding 90%+ of wall time. |
| **Disk Backlog Catch-Up** (`(hasFile \|\| hasSpoolFile) && remaining_backlog >= 16 KB`) | **`1 ms`** (`FTP_CATCHUP_CYCLE_TIME_MS`) | CPU/USB-bound at prio `0x40` | Rapidly drains multi-KB `SlipMem` accumulation into sector-aligned `16 KB` `.slp` + `8 KB` `.slpz` buffers while `_main` (`0x50`) and `DIReadThread` (`0x78`) freely preempt it. |
| **Between-Game `.ftpq` Drain** (`backlogActive`) | **`10 ms`** | `~1,000 KB/s` compressed | Drains queued `.slpz` matches rapidly during short CSS/stage-select windows between tournament games. |
| **Direct-Stream FTP Catch-Up** (`ftp_streaming && !hasFile && !hasSpoolFile && remaining_backlog >= 10 KB`) | **`1 ms`** (`FTP_CATCHUP_CYCLE_TIME_MS`) | CPU/network-bound at prio `0x40` | Drains post-handshake game-start backlog in FTP-only mode while remaining preemptible by `_main` (`0x50`). |

---

## MEM2 Memory Map & Static BSS Discipline

Because the Triforce arcade DIMM feature is disabled in Slippi Nintendont, its `3 MB` MEM2 carve-out (`0x12B80000–0x12E80000`) is repurposed as the `SlipMem` replay ring buffer, while upper MEM2 regions hold cross-processor configuration, controller metadata, and optional lag telemetry:

| ARM Physical Address (PPC Cached `+0x80000000`) | Size | Region / Symbol | Owner & Cache Coherency |
|---|---|---|---|
| `0x12B80000 – 0x12E7FFFF` | `3.0 MB` (`0x300000`) | `SlipMem` circular replay buffer (`SlippiMemory.c`) | Written by `_main` (`EXI.c` → `SlippiMemoryWrite`); read by `SlippiHandlerThread` & `SlippiNetworkHandlerThread`. Holds **~65 s** of singles or **~41 s** of 4-ICs doubles. |
| `0x12F00000 – 0x12F4FFFF` | `320 KB` (`0x50000`) | Kernel `.init` + `.text` | Starlet code (`kernel/kernel.ld`). |
| `0x12F50000 – 0x12FDFFFF` | `576 KB` (`0x90000`) | Kernel `.rodata` + `.data` + `.bss` | Holds all static `FIL`, `DIR`, `readBuf`, `.slpz` `window`/`head`, aligned USB write buffers, and FTP buffers. |
| `0x12FE0000 – 0x12FEFFFF` | `64 KB` (`0x10000`) | Thread stacks | `__slippi_stack_size = 0x2000` (`8 KB`). |
| `0x13003500 – 0x130035FF` | `256 B` | `slippi_settings` (`slippi_console.dat`) | Loaded & `DCFlushRange`/`DCStoreRange`d by PPC loader; read by ARM (`kernel/Config.h`). |
| `0x13004000 – 0x13004FFF` | `4 KB` | `ncfg` (`NIN_CFG`) | Loaded by PPC loader; `sync_before_read` on ARM (`ConfigSyncBeforeRead`). |
| `0x13080020 – 0x13080ADF` | `2,752 B` (`4 × 0x2B0`) | `SFW_EXTRA_DATA_ADDR` (SI `CMD 0xA0xx` controller metadata) | Written on PPC by CSS SI hook (`SIGetTypeControllerMetadata.S`); invalidated on ARM via `sync_before_read` before every port read (`SlippiReadControllerMetadata`). |
| `0x13082000 – 0x130FFFFF` | `504 KB` | `SLIPPI_LAG_FIL_ADDR` (`8 KB`) + `SLIPPI_LAG_BUF_ADDR` (`496 KB`) | Opt-in `SLIPPI_LAG_MODE != 0` recorder (`31,744` frames ≈ `8.8 min` per match). |

### Strict `8 KB` Stack & `16 KB` D-Cache Rules

1. **Never place FatFs or multi-hundred-byte buffers on `SlippiHandlerThread`'s stack:**
   With `_MAX_SS = 4096` (4 KB sector support in FatFs), a single `FIL` struct exceeds `4.1 KB`, and `FILINFO` / `DIR` / `SlippiFtpQueueRecord` / `footer[2048]` / `jsonPayload[2100]` / `payload[2048]` would immediately overflow the **`8 KB` (`0x2000`)** stack into `SlippiNetworkHandlerThread`'s adjacent stack. All such buffers are declared `static` in `.bss`—safe because `SlippiHandlerThread` is single-instance and non-reentrant.
2. **32-Byte IOS IPC Alignment:**
   Every pointer passed to `IOS_Ioctl` / `IOS_Ioctlv` (`net.c`, `SlippiFTP.c`, `usbstorage.c`) must be 32-byte cache-line aligned via `STACK_ALIGN(...)`, `ALIGNED(32)`, or `heap_alloc_aligned(0, size, 32)`.
3. **`dbgprintf` Stack Limit (`256 B`):**
   `dbgprintf()` formats into a 256-byte stack buffer; never pass multi-hundred-byte JSON payloads (`.meta.json`, `.diag.json`) as `%s` arguments to `dbgprintf()`.
4. **ARM926 `16 KB` D-Cache Budget in `.slpz`:**
   `SlippiCompress.c` keeps `window[8192]` (`8 KB`) + `head[2048]` (`4 KB`) = **`12 KB`** total hot state so LZ77 hashing and sliding avoid thrashing MEM2 across the AHB bus.

---

## Persistent EXI DMA Framing & Split-DMA Safety

Melee's injected Slippi Gecko codeset streams replay data to Nintendont over emulated EXI DMA (`kernel/EXI.c` → `SlippiMemoryWrite()`), **not** one Slippi message per DMA transfer: a single EXI DMA write can batch multiple messages or split a single message across two writes.

Two complementary mechanisms in `kernel/SlippiMemory.c` protect the hybrid pipeline against unaligned DMA chunks:

1. **Write-Side Persistent Byte Framer (`memFraming` in `SlippiMemoryWrite`):**
   Parses the `0x35` (`RECEIVE_COMMANDS`) payload-size table byte-by-byte across arbitrary DMA boundaries:
   - Latches `gameState.inGame = true` and `gameState.baseCursor` cleanly whenever `0x35` begins—even mid-DMA.
   - Consumes the full **6-byte payload** of `0x39` (`RECEIVE_GAME_END`) before clearing `gameState.inGame = false` and incrementing `gameState.matchID`.
   - Accurate `gameState.inGame` transitions are critical: a stuck `inGame == true` would permanently block between-game `.ftpq` backlog draining, post-game `.diag.json` uploads, `SHUT_WR` socket drains, and idle Wi-Fi reconnects.
2. **Read-Side Split-DMA Guards (`SlippiMemoryRead`):**
   Before parsing `0x35` or copying any event payload into `readBuf`, `SlippiMemoryRead()` verifies `avail >= (u64)length + 1` and `avail >= bytesToRead` (where `avail = writeCursor - readPos`). If an EXI DMA transfer split a message partway through, `SlippiMemoryRead()` breaks cleanly and waits for the remainder on the next cycle instead of advancing `readPos` past `SlipMemCursor` into a false `SLP_READ_OVERFLOW`.

---

## FatFs & USB Bus Isolation

- **Non-Reentrant UTF-8 Wrapper (`fatfs/ff_utf8.c`):** `f_open_char()`, `f_mkdir_char()`, and `f_opendir_char()` convert ASCII/UTF-8 paths into UTF-16 inside a single shared `static union tmpwchar` (`2 KB`). Once the kernel enters `KERNEL_RUNNING`, main-drive ISO accesses use raw sector `DIReadThread` I/O (`ISO.c` / `FST.c`) rather than `ff_utf8.c`, while `SlippiHandlerThread` owns secondary-drive `ff_utf8.c` operations. Any main-drive CSV write in diagnostic builds (`SlippiLagWriteCsvMainDrive` in `kernel/main.c`) runs exclusively on `_main` after a `2 s` post-game delay with `DIFinishAsync()` quiescent.
- **Split-Thread USB Hotplug (`kernel/usbstorage.c`):**
  - `_main` (`0x50`) owns the asynchronous `/dev/usb/ven` `USBV5_IOCTL_GETDEVICECHANGE` and `USBV5_IOCTL_ATTACHFINISH` ioctls (`USBStorage_UpdateRegisters_MainThread()`), ensuring IOS device-change notifications stay armed without blocking `_main`.
  - `SlippiHandlerThread` (`0x40`) performs the heavier synchronous USB descriptor enumeration, SCSI `INQUIRY`, `READ_CAPACITY(10)`, and FatFs `f_mount` / unmount inside `USBStorage_IsInserted_SlippiThread()`, explicitly skipping the Wii USB LAN adapter (`VID 0x0b95, PID 0x7720`) so Ethernet adapters are never mistaken for mass-storage devices.

---

## Hardware Validation Summary

The priority, non-blocking socket, and `.slpz` optimizations powering this architecture were validated on Wii hardware (`002147A8C923`) across deterministic fault-injection scenarios (`ftp_fault_proxy.py`: 4 s `PASS` delay, `PASS` blackhole, `PASS` `RST`, mid-game data blackhole) and 4-Ice-Climbers Dreamland doubles stress tests (`~74 KB/s` raw):

| Metric | Legacy `0x78` + Blocking FTP (`1cb712a`) | Current `0x40` + Non-Blocking FTP (`c4a753e`) |
|---|---|---|
| **4s `PASS` Delay (`135 KB` catch-up): `_main` `max_loop`** | `12.91 ms` (`10` stalls `>10 ms`) | **`0.58 ms`** (`0` stalls `>5 ms`) |
| **4s `PASS` Delay: Frame intervals `>20 ms`** | `10` (ex. manual pause) | **`0`** (`max_dt = 18.4 ms`) |
| **`PASS` Silent Blackhole Recovery** | Wedged indefinitely in `recvfrom()` | **Clean `10 s` timeout & socket recovery** |
| **4-ICs Doubles (`~1,290` frames): `>20 ms` / `>25 ms` hitches** | `108` / `41` (`max_dt = 34.71 ms`, `max_loop = 13.35 ms`) | **`0` / `0`** (`max_dt = 18.7–19.1 ms`, `max_loop = 0.79–0.85 ms`) |

Full per-match CSV breakdowns are documented in [`../LAG_REPRO_RESULTS.md`](../LAG_REPRO_RESULTS.md).
