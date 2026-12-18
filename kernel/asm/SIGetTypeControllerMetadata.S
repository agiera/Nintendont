#include <asm.h>
.include "constants.inc"

#  Hooked inside PADOriginCallback at 0x0034CF4C via PatchBL.
#  Replaces "lwz r31, -0x5A68(r13)" (load ResettingChan).
#
#  Hardened probe behavior:
#    1. Scene gate: ONLY executes SI metadata reads on VS CSS (major=0x02, minor=0x00)
#       or Training CSS (major=0x1C, minor=0x00). On any other scene, marks the port
#       TAG_STALE, clears n_chunks/attempts, and sets bit (1 << ch) in
#       GOFF_PENDING_MASK so PADReadMetadataCssTrigger re-triggers it on CSS.
#    2. Global 1-per-frame cap: across all 4 channels and retries, refuses to run SI
#       work more than once per Melee frame (MELEE_FRAME_CTR) and more often than
#       once per ~16.67 ms (FRAME_COOLDOWN_TICKS). Excess channels are marked TAG_STALE
#       and added to GOFF_PENDING_MASK to be triggered on subsequent CSS frames.
#    3. Replug re-arm & MAX_ATTEMPTS=2 cap on CSS.
#
#  Sends CMD 0xA000, reads response. Every response has:
#    byte 0: total number of SI transfers (1-8)
#    byte 1: which transfer this is (0-based, 0-7)
#  If total > 8 or current >= total, treat as normal controller (abort).
#  Then sends 0xA001 .. 0xA0(total-1) to collect remaining chunks.
#  Each chunk is 80 bytes; data starts at byte 2 (78 data bytes/chunk).
#  Max total data = 8 * 78 = 624 bytes.
#
#  Global shared header layout (EXTRA_DATA_BASE +0x00..+0x1F):
#    +0x000  last_frame      u32  (MELEE_FRAME_CTR of last global SI-work run)
#    +0x004  last_tb_hi      u32  (timebase hi of last global SI-work run)
#    +0x008  last_tb_lo      u32  (timebase lo of last global SI-work run)
#    +0x00C  pending_mask    u32  (bit (1 << ch) set when ch needs probing on CSS)
#    +0x010  have_probed_any u32  (0 before first global probe, 1 after)
#
#  Per-channel shared memory layout (base +0x20, stride 0x2B0):
#    +0x000  tag        u32   (TAG_OK / TAG_NODATA / TAG_IN_PROGRESS / TAG_STALE / error tags)
#    +0x004  calls      u32   (monotonic "callback entered" counter)
#    +0x008  n_chunks   u32   (number of 80-byte chunks, 1-8)
#    +0x00C  dbg_comcsr u32   (raw COMCSR value on error/completion)
#    +0x010  chunk[0]   80 bytes  (raw CMD 0xA000 response)
#    +0x060  chunk[1]   80 bytes  (raw CMD 0xA001 response)
#    ...
#    +0x230  chunk[7]   80 bytes  (raw CMD 0xA007 response)
#    +0x290  dbg_iobuf0 u32
#    +0x294  dbg_cmdidx u32
#    +0x298  attempts   u32   (SI-work runs since last (re)plug; hook fast-exits when >= 2)
#    +0x29C  last_tb_hi u32   (timebase of the previous callback on this channel)
#    +0x2A0  last_tb_lo u32
#    +0x2A4  rearms     u32   (times attempts was reset by a replug)
#    +0x2A8  runs       u32   (monotonic SI-work runs since boot)
#    +0x2AC  reserved   u32
#
#  Chan N base = EXTRA_DATA_BASE + 0x20 + (N * 0x2B0)

.set SI_HW_COMCSR,        0xCD806434
.set SI_HW_SR,            0xCD806438
.set SI_HW_IO_BUF,        0xCD806480
.set EXTRA_DATA_BASE,     0xD3080000
.set MELEE_CURRENT_SCENE, 0x80479D30
.set MELEE_FRAME_CTR,     0x804D7420

.set GOFF_LAST_FRAME,     0x00
.set GOFF_LAST_TB_HI,     0x04
.set GOFF_LAST_TB_LO,     0x08
.set GOFF_PENDING_MASK,   0x0C
.set GOFF_HAVE_PROBED_ANY,0x10

.set SCENE_VS_MODE,       0x02
.set SCENE_TRAINING_MODE, 0x1C

.set CHAN_BASE_OFF,       0x20
.set CHAN_STRIDE,         0x02B0   # 688 bytes per channel
.set XOFF_TAG,            0x00
.set XOFF_CALLS,          0x04
.set XOFF_NCHUNKS,        0x08
.set XOFF_DBG_COMCSR,     0x0C
.set XOFF_CHUNKS,         0x10     # 8 chunks × 80 bytes = 640 (0x280)
.set XOFF_DBG_IOBUF0,     0x290
.set XOFF_DBG_CMDIDX,     0x294
.set XOFF_ATTEMPTS,       0x298    # number of SI-work runs; hook fast-exits when >= MAX_ATTEMPTS
.set XOFF_LAST_TB_HI,     0x29C
.set XOFF_LAST_TB_LO,     0x2A0
.set XOFF_REARMS,         0x2A4
.set XOFF_RUNS,           0x2A8
.set CHUNK_SIZE,          80
.set MAX_CHUNKS,          8
.set MAX_ATTEMPTS,        2
# ~0.5 s at the Wii's 60.75 MHz timebase (~0.75 s at GC 40.5 MHz).
.set REARM_GAP_TICKS,     0x01CF7C58
# ~16.67 ms (1 frame) at the Wii's 60.75 MHz timebase.
.set FRAME_COOLDOWN_TICKS,0x000F7324

.set TAG_OK,              0xCA110000
.set TAG_NODATA,          0xCA110001
.set TAG_IN_PROGRESS,     0xCA110002
.set TAG_STALE,           0xCA110003

SIGetTypeControllerMetadata:
    lwz     r31, -0x5A68(r13)

    stwu    r1, -48(r1)
    stw     r5, 8(r1)
    mfcr    r5
    stw     r5, 40(r1)          # save CR before any compare

    cmplwi  r31, 3
    bgt     .Learly_restore     # channels outside 0..3: restore CR/r5 and return

    stw     r6, 12(r1)
    stw     r7, 16(r1)
    stw     r8, 20(r1)
    stw     r9, 24(r1)
    stw     r10, 28(r1)
    stw     r11, 32(r1)
    stw     r12, 36(r1)

    # r5 = per-channel shared memory base
    lis     r5, EXTRA_DATA_BASE@h
    mulli   r6, r31, CHAN_STRIDE     # chan * 688 = chan * 0x2B0
    addi    r6, r6, CHAN_BASE_OFF
    add     r5, r5, r6

    # Scene gate: ONLY probe on VS CSS (major=0x02, minor=0x00) or
    # Training CSS (major=0x1C, minor=0x00). Any plug/origin event outside CSS
    # invalidates stale metadata and queues this port in GOFF_PENDING_MASK.
    lis     r6, MELEE_CURRENT_SCENE@h
    ori     r6, r6, MELEE_CURRENT_SCENE@l
    lbz     r9, 0(r6)               # major_scene
    lbz     r10, 3(r6)              # minor_scene
    cmpwi   r10, 0
    bne     .Lmark_stale
    cmpwi   r9, SCENE_VS_MODE
    beq     .Lscene_ok
    cmpwi   r9, SCENE_TRAINING_MODE
    beq     .Lscene_ok

.Lmark_stale:
    lis     r9, TAG_STALE@h
    ori     r9, r9, TAG_STALE@l
    stw     r9, XOFF_TAG(r5)
    li      r9, 0
    stw     r9, XOFF_NCHUNKS(r5)
    stw     r9, XOFF_ATTEMPTS(r5)
    lis     r6, EXTRA_DATA_BASE@h
    li      r9, 1
    slw     r9, r9, r31
    lwz     r10, GOFF_PENDING_MASK(r6)
    or      r10, r10, r9
    stw     r10, GOFF_PENDING_MASK(r6)
    b       .Lcap_exit

.Lscene_ok:
    # Re-arm the attempt cap on a replug. The SDK retry storm fires this
    # callback on consecutive frames, while an unplugged channel never reaches
    # PADOriginCallback, so a quiet gap since the previous callback means a
    # (re)plugged controller. Uses subf (not subfc) so XER[CA] is untouched.
.Ltb_read:
    mftbu   r7
    mftb    r8
    mftbu   r9
    cmpw    r7, r9
    bne     .Ltb_read

    lwz     r10, XOFF_LAST_TB_HI(r5)
    lwz     r11, XOFF_LAST_TB_LO(r5)
    stw     r7, XOFF_LAST_TB_HI(r5)
    stw     r8, XOFF_LAST_TB_LO(r5)

    subf    r9, r10, r7             # d_hi = hi_now - hi_last
    subf    r12, r11, r8            # d_lo = lo_now - lo_last (mod 2^32)
    cmpwi   r9, 0
    beq     .Lcmp_gap
    cmpwi   r9, 1
    bne     .Lrearm                 # >= 2^32 ticks apart (or timebase went back)
    cmplw   r8, r11
    bge     .Lrearm                 # one high word apart and lo_now >= lo_last
.Lcmp_gap:
    lis     r10, REARM_GAP_TICKS@h
    ori     r10, r10, REARM_GAP_TICKS@l
    cmplw   r12, r10
    blt     .Lcheck_cap
.Lrearm:
    lwz     r9, XOFF_ATTEMPTS(r5)
    cmpwi   r9, 0
    beq     .Lcheck_cap
    li      r9, 0
    stw     r9, XOFF_ATTEMPTS(r5)
    lwz     r9, XOFF_REARMS(r5)
    addi    r9, r9, 1
    stw     r9, XOFF_REARMS(r5)

.Lcheck_cap:
    # Fast-exit if we've already done MAX_ATTEMPTS SI runs on this channel.
    # After two tries the SDK's retry loop will keep firing this callback as
    # the controller cycles err=-1/0, but there's no point repeatedly
    # disturbing the SI bus — a real RP2040 will have answered by now.
    lwz     r9, XOFF_ATTEMPTS(r5)
    cmpwi   r9, MAX_ATTEMPTS
    bge     .Lcap_exit

    # Global 1-per-frame guard across all 4 ports and retries:
    # If another channel (or an earlier probe) already ran SI metadata work in
    # the same Melee frame or within FRAME_COOLDOWN_TICKS (~16.67 ms), defer
    # this channel via GOFF_PENDING_MASK without touching SI or bumping attempts.
    lis     r6, EXTRA_DATA_BASE@h
    lis     r9, MELEE_FRAME_CTR@h
    ori     r9, r9, MELEE_FRAME_CTR@l
    lwz     r12, 0(r9)              # cur_frame

    lwz     r9, GOFF_HAVE_PROBED_ANY(r6)
    cmpwi   r9, 0
    beq     .Lglobal_ok

    cmpwi   r12, 0
    beq     .Lcheck_global_tb
    lwz     r9, GOFF_LAST_FRAME(r6)
    cmpw    r12, r9
    beq     .Ldefer_frame

.Lcheck_global_tb:
    lwz     r9, GOFF_LAST_TB_HI(r6)
    lwz     r10, GOFF_LAST_TB_LO(r6)
    subf    r9, r9, r7              # d_hi = tb_hi - last_tb_hi
    subf    r11, r10, r8            # d_lo = tb_lo - last_tb_lo (mod 2^32)
    cmpwi   r9, 0
    beq     .Lcmp_global_tb
    cmpwi   r9, 1
    bne     .Lglobal_ok             # >= 2^32 ticks apart (or wrapped)
    cmplw   r8, r10
    bge     .Lglobal_ok
.Lcmp_global_tb:
    lis     r9, FRAME_COOLDOWN_TICKS@h
    ori     r9, r9, FRAME_COOLDOWN_TICKS@l
    cmplw   r11, r9
    blt     .Ldefer_frame
    b       .Lglobal_ok

.Ldefer_frame:
    lis     r9, TAG_STALE@h
    ori     r9, r9, TAG_STALE@l
    stw     r9, XOFF_TAG(r5)
    li      r9, 0
    stw     r9, XOFF_NCHUNKS(r5)
    li      r9, 1
    slw     r9, r9, r31
    lwz     r10, GOFF_PENDING_MASK(r6)
    or      r10, r10, r9
    stw     r10, GOFF_PENDING_MASK(r6)
    b       .Lcap_exit

.Lglobal_ok:
    stw     r12, GOFF_LAST_FRAME(r6)
    stw     r7, GOFF_LAST_TB_HI(r6)
    stw     r8, GOFF_LAST_TB_LO(r6)
    li      r9, 1
    stw     r9, GOFF_HAVE_PROBED_ANY(r6)
    slw     r9, r9, r31
    lwz     r10, GOFF_PENDING_MASK(r6)
    andc    r10, r10, r9
    stw     r10, GOFF_PENDING_MASK(r6)

    # Starting an actual probe sequence: mark state as in-progress so
    # readers never treat previous successful data as current.
    lis     r9, TAG_IN_PROGRESS@h
    ori     r9, r9, TAG_IN_PROGRESS@l
    stw     r9, XOFF_TAG(r5)
    li      r9, 0
    stw     r9, XOFF_NCHUNKS(r5)

    # r6 = COMCSR address (constant)
    lis     r6, SI_HW_COMCSR@h
    ori     r6, r6, SI_HW_COMCSR@l

    # Save entry COMCSR interrupt masks (TCINTMSK=0x40000000, RDSTINTMSK=0x08000000)
    # in unused stack slot 44(r1) so .Lrestore preserves them intact.
    lwz     r7, 0(r6)
    eieio
    andis.  r9, r7, 0x4800
    stw     r9, 44(r1)

    # === Drain any in-flight transfer ===
    li      r10, 0
.Ldrain_loop:
    lwz     r7, 0(r6)
    eieio
    andi.   r9, r7, 1
    beq     .Ldrain_done
    addi    r10, r10, 1
    cmpwi   r10, 20000
    blt     .Ldrain_loop

    stw     r7, XOFF_DBG_COMCSR(r5)
    li      r9, -1
    stw     r9, XOFF_DBG_CMDIDX(r5)
    lis     r9, 0xDEAD
    ori     r9, r9, 0x0004
    stw     r9, XOFF_TAG(r5)
    b       .Lrestore

.Ldrain_done:
    andis.  r9, r7, 0x8000
    beq     .Lsetup
    lis     r9, 0x8000
    stw     r9, 0(r6)
    eieio

.Lsetup:
    # r8 = IO_BUF address (constant)
    lis     r8, SI_HW_IO_BUF@h
    ori     r8, r8, SI_HW_IO_BUF@l
    li      r12, 0                  # cmd_idx = 0
    li      r11, 0                  # expected_total (set after first response)
    li      r9, 0
    stw     r9, XOFF_DBG_COMCSR(r5) # init: 0 = no COMERR

    # NOTE: No CMD 0x00 identity probe — issuing an extra SI transaction
    # inside the PADOriginCallback ISR perturbs the bus for normal GC
    # controllers and delays the SDK's subsequent SIEnablePolling. The first
    # CMD 0xA0xx below is itself the probe: a real GC controller will reply
    # with COMERR which is caught in .Lcomerr_as_nodata.

    # ========== Command loop ==========
.Lcmd_loop:
    # Write CMD 0xA0xx to IO_BUF word 0 (xx = cmd_idx)
    lis     r9, 0xA000              # 0xA0000000
    slwi    r10, r12, 16            # cmd_idx << 16
    or      r9, r9, r10
    stw     r9, 0(r8)
    eieio

    # COMCSR: TCINT_clear | OUTLNGTH=2 | INLNGTH=80 | chan | TSTART
    # INLNGTH field: 7 bits (14-8). Max reliable value.
    lis     r9, 0x8002
    ori     r9, r9, 0x5001
    slwi    r7, r31, 1
    or      r9, r9, r7
    stw     r9, 0(r6)
    eieio

    # Poll for TCINT
    li      r10, 0
.Lpoll:
    lwz     r7, 0(r6)
    eieio
    andis.  r9, r7, 0x8000
    bne     .Lxfer_done
    addi    r10, r10, 1
    cmpwi   r10, 20000
    blt     .Lpoll

    # Timeout — store debug info
    stw     r7, XOFF_DBG_COMCSR(r5)
    lwz     r9, 0(r8)
    stw     r9, XOFF_DBG_IOBUF0(r5)
    stw     r12, XOFF_DBG_CMDIDX(r5)
    lis     r9, 0x8000
    stw     r9, 0(r6)
    eieio
    lis     r9, 0xDEAD
    ori     r9, r9, 0x0001
    stw     r9, XOFF_TAG(r5)
    b       .Lrestore

.Lxfer_done:
    # Check COMERR
    andis.  r9, r7, 0x2000
    beq     .Lno_comerr

    # COMERR on first probe (cmd_idx==0) → normal GC controller, treat as NODATA
    cmpwi   r12, 0
    beq     .Lcomerr_as_nodata
    b       .Lstore_comerr

.Lcomerr_as_nodata:
    # Store COMCSR (has COMERR bit) so ARM side can see it was COMERR
    stw     r7, XOFF_DBG_COMCSR(r5)
    # Clear TCINT
    lis     r9, 0x8000
    stw     r9, 0(r6)
    eieio
    b       .Lnodata

.Lno_comerr:

    # Clear TCINT
    lis     r9, 0x8000
    stw     r9, 0(r6)
    eieio

    # Validate header bytes from IO_BUF word 0 (still valid after copy)
    lwz     r9, 0(r8)
    eieio
    # r10 = byte 0 (total), r7 = byte 1 (current)
    srwi    r10, r9, 24            # total = byte 0
    rlwinm  r7, r9, 16, 24, 31    # current = byte 1

    # If total < 1 or total > 8 → not an RP2040, abort with NODATA
    cmpwi   r10, 1
    blt     .Lnodata
    cmpwi   r10, MAX_CHUNKS
    bgt     .Lnodata

    # If current != cmd_idx → protocol mismatch, abort with NODATA
    cmpw    r7, r12
    bne     .Lnodata

    # First response: save expected total in r11
    cmpwi   r12, 0
    bne     .Lskip_save_total
    mr      r11, r10
.Lskip_save_total:

    # Verify total matches what first response said
    cmpw    r10, r11
    bne     .Lnodata

    # Copy 80 bytes (20 words) from IO_BUF to chunk[cmd_idx]
    mulli   r7, r12, CHUNK_SIZE     # cmd_idx * 80
    addi    r7, r7, XOFF_CHUNKS
    add     r7, r5, r7              # dest ptr
    li      r10, 0
.Lcopy:
    lwzx    r9, r8, r10
    stwx    r9, r7, r10
    addi    r10, r10, 4
    cmpwi   r10, CHUNK_SIZE
    blt     .Lcopy

    # Check if more chunks needed
    addi    r12, r12, 1
    cmpw    r12, r11
    blt     .Lcmd_loop

    # All chunks received — store success
    stw     r11, XOFF_NCHUNKS(r5)
    lis     r9, TAG_OK@h
    ori     r9, r9, TAG_OK@l
    stw     r9, XOFF_TAG(r5)
    b       .Lrestore

.Lnodata:
    # Normal controller or protocol mismatch — store IO_BUF[0] for debug
    lwz     r9, 0(r8)
    stw     r9, XOFF_DBG_IOBUF0(r5)
    stw     r12, XOFF_DBG_CMDIDX(r5)
    lis     r9, TAG_NODATA@h
    ori     r9, r9, TAG_NODATA@l
    stw     r9, XOFF_TAG(r5)
    li      r9, 0
    stw     r9, XOFF_NCHUNKS(r5)
    b       .Lrestore

.Lstore_comerr:
    # Store debug: COMCSR, IO_BUF[0], cmd_idx
    stw     r7, XOFF_DBG_COMCSR(r5)
    lwz     r9, 0(r8)
    eieio
    stw     r9, XOFF_DBG_IOBUF0(r5)
    stw     r12, XOFF_DBG_CMDIDX(r5)
    # Clear TCINT
    lis     r9, 0x8000
    stw     r9, 0(r6)
    eieio
    lis     r9, 0xDEAD
    ori     r9, r9, 0x0003
    stw     r9, XOFF_TAG(r5)

.Lrestore:
    # Clear only this channel's W1C error nibble in SI_SR (0xCD806438 = 4(r6))
    # so the read-only COMERR summary bit in COMCSR clears cleanly without
    # touching other channels or setting bit 31 (WR).
    lis     r9, 0x0F00
    slwi    r10, r31, 3             # shift = ch * 8
    srw     r9, r9, r10             # 0x0F000000 >> (ch * 8)
    stw     r9, 4(r6)               # SI_HW_SR
    eieio

    # Clear TCINT (W1C) while restoring entry TCINTMSK | RDSTINTMSK from 44(r1),
    # leaving RDSTINT (bit 28, W1C) = 0 so pending read-status IRQs survive.
    lwz     r9, 44(r1)
    oris    r9, r9, 0x8000          # TCINT W1C | saved masks
    stw     r9, 0(r6)               # SI_HW_COMCSR
    eieio

    # Bump attempt counter (only on paths that actually did SI work).
    lwz     r9, XOFF_ATTEMPTS(r5)
    addi    r9, r9, 1
    stw     r9, XOFF_ATTEMPTS(r5)
    lwz     r9, XOFF_RUNS(r5)
    addi    r9, r9, 1
    stw     r9, XOFF_RUNS(r5)

.Lcap_exit:
    lwz     r9, XOFF_CALLS(r5)
    addi    r9, r9, 1
    stw     r9, XOFF_CALLS(r5)

    lwz     r6, 12(r1)
    lwz     r7, 16(r1)
    lwz     r8, 20(r1)
    lwz     r9, 24(r1)
    lwz     r10, 28(r1)
    lwz     r11, 32(r1)
    lwz     r12, 36(r1)
.Learly_restore:
    lwz     r5, 40(r1)          # restore CR
    mtcr    r5
    lwz     r5, 8(r1)
    addi    r1, r1, 48
    blr
