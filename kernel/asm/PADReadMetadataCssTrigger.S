#include <asm.h>

#  Hooked inside PADRead epilogue at 0x0034DD94 via PatchBL.
#  Replaces "mr r3, r20" right after OSRestoreInterrupts(level) at 0x0034DD90.
#
#  Entry assumptions from PADRead (NTSC v1.02 at 0x8034DD94):
#    r20 = PADRead return value (motor rumble flags); must preserve and copy to r3.
#    r31 = &status[4] (original PADStatus *status + 48, 12 bytes/channel).
#    All volatile registers (r0, r3-r12, CR, CTR) are free to clobber;
#    non-volatile registers (r14-r31) must be preserved.
#
#  Purpose:
#    When a port was plugged/re-origined outside CSS (or deferred by the global
#    1-per-frame cap), SIGetTypeControllerMetadata marked its bit in
#    GOFF_PENDING_MASK. On CSS (VS major=0x02 minor=0x00, or Training major=0x1C
#    minor=0x00), when PAD is idle and >= 1 frame (~16.67 ms) has elapsed since
#    the last global SI metadata probe, trigger PADReset() for at most ONE stale,
#    connected, error-free controller whose sticks are near neutral (so analog
#    origin calibration cannot be corrupted).

.set EXTRA_DATA_BASE,      0xD3080000
.set MELEE_CURRENT_SCENE,  0x80479D30
.set MELEE_FRAME_CTR,      0x804D7420
.set PAD_RESET_ADDR,       0x8034D5E8

.set GOFF_LAST_FRAME,      0x00
.set GOFF_LAST_TB_HI,      0x04
.set GOFF_LAST_TB_LO,      0x08
.set GOFF_PENDING_MASK,    0x0C
.set GOFF_HAVE_PROBED_ANY, 0x10

.set SCENE_VS_MODE,        0x02
.set SCENE_TRAINING_MODE,  0x1C

# ~16.67 ms (1 frame) at the Wii's 60.75 MHz timebase.
.set FRAME_COOLDOWN_TICKS, 0x000F7324

# Signed PADStatus struct offsets (12 bytes per channel)
.set PAD_STATUS_SIZE,      12
.set PAD_OFF_STICK_X,      2
.set PAD_OFF_STICK_Y,      3
.set PAD_OFF_SUBSTICK_X,   4
.set PAD_OFF_SUBSTICK_Y,   5
.set PAD_OFF_ERR,          10

# Melee NTSC v1.02 SDA (r13) offsets for PAD globals
.set SDA_RESETTING_CHAN,   -0x5A68
.set SDA_ENABLED_BITS,     -0x42AC
.set SDA_RESETTING_BITS,   -0x42A8

PADReadMetadataCssTrigger:
    # Fast path 1: CSS only (VS CSS: major=0x02 minor=0x00, or Training CSS: major=0x1C minor=0x00)
    lis     r3, MELEE_CURRENT_SCENE@h
    ori     r3, r3, MELEE_CURRENT_SCENE@l
    lbz     r4, 3(r3)               # minor_scene
    cmpwi   r4, 0
    bne     .Ldone
    lbz     r4, 0(r3)               # major_scene
    cmpwi   r4, SCENE_VS_MODE
    beq     .Lscene_ok
    cmpwi   r4, SCENE_TRAINING_MODE
    bne     .Ldone

.Lscene_ok:
    # Fast path 2: anything pending?
    lis     r4, EXTRA_DATA_BASE@h
    lwz     r5, GOFF_PENDING_MASK(r4)
    cmpwi   r5, 0
    beq     .Ldone

    # Fast path 3: PAD SDK must not already be resetting a channel
    lwz     r6, SDA_RESETTING_CHAN(r13)
    cmpwi   r6, 32
    bne     .Ldone
    lwz     r6, SDA_RESETTING_BITS(r13)
    cmpwi   r6, 0
    bne     .Ldone

    # Fast path 4: enforce global 1-per-frame cooldown before issuing PADReset
    lwz     r6, GOFF_HAVE_PROBED_ANY(r4)
    cmpwi   r6, 0
    beq     .Lcooldown_ok

    lis     r6, MELEE_FRAME_CTR@h
    ori     r6, r6, MELEE_FRAME_CTR@l
    lwz     r6, 0(r6)
    cmpwi   r6, 0
    beq     .Lcheck_tb
    lwz     r7, GOFF_LAST_FRAME(r4)
    cmpw    r6, r7
    beq     .Ldone

.Lcheck_tb:
    mftbu   r7
    mftb    r8
    mftbu   r9
    cmpw    r7, r9
    bne     .Lcheck_tb

    lwz     r9, GOFF_LAST_TB_HI(r4)
    lwz     r10, GOFF_LAST_TB_LO(r4)
    subf    r9, r9, r7              # d_hi = tb_hi - last_tb_hi
    subf    r11, r10, r8            # d_lo = tb_lo - last_tb_lo (mod 2^32)
    cmpwi   r9, 0
    beq     .Lcmp_tb
    cmpwi   r9, 1
    bne     .Lcooldown_ok
    cmplw   r8, r10
    bge     .Lcooldown_ok
.Lcmp_tb:
    lis     r9, FRAME_COOLDOWN_TICKS@h
    ori     r9, r9, FRAME_COOLDOWN_TICKS@l
    cmplw   r11, r9
    blt     .Ldone

.Lcooldown_ok:
    # Scan channels 0..3 for the first pending port ready to re-origin
    li      r6, 0                   # ch = 0

.Lchan_loop:
    li      r7, 1
    slw     r7, r7, r6              # r7 = (1 << ch)
    and.    r0, r5, r7
    beq     .Lnext_chan

    # PAD channel bit in EnabledBits / PADReset arg is (0x80000000 >> ch)
    lis     r8, 0x8000
    srw     r8, r8, r6
    lwz     r9, SDA_ENABLED_BITS(r13)
    and.    r0, r9, r8
    bne     .Lchan_connected

    # Port is disconnected while PAD is idle: clear its stale pending bit
    mfmsr   r10
    rlwinm  r11, r10, 0, 17, 15
    mtmsr   r11                     # disable EE around GOFF_PENDING_MASK RMW
    lwz     r5, GOFF_PENDING_MASK(r4)
    andc    r5, r5, r7
    stw     r5, GOFF_PENDING_MASK(r4)
    mtmsr   r10
    b       .Lnext_chan

.Lchan_connected:
    # status[ch] = (r31 - 48) + ch * 12
    addi    r9, r31, -48
    mulli   r10, r6, PAD_STATUS_SIZE
    add     r9, r9, r10

    # Require PAD_ERR_NONE (0)
    lbz     r10, PAD_OFF_ERR(r9)
    extsb   r10, r10
    cmpwi   r10, 0
    bne     .Lnext_chan

    # Require main stick & C-stick axes within [-32, +32] so PADReset origin
    # calibration cannot capture a held stick as neutral.
    lbz     r10, PAD_OFF_STICK_X(r9)
    extsb   r10, r10
    addi    r10, r10, 32
    cmplwi  r10, 64
    bgt     .Lnext_chan

    lbz     r10, PAD_OFF_STICK_Y(r9)
    extsb   r10, r10
    addi    r10, r10, 32
    cmplwi  r10, 64
    bgt     .Lnext_chan

    lbz     r10, PAD_OFF_SUBSTICK_X(r9)
    extsb   r10, r10
    addi    r10, r10, 32
    cmplwi  r10, 64
    bgt     .Lnext_chan

    lbz     r10, PAD_OFF_SUBSTICK_Y(r9)
    extsb   r10, r10
    addi    r10, r10, 32
    cmplwi  r10, 64
    bgt     .Lnext_chan

    # Port ch is connected, clean, and neutral: claim pending bit and reset once.
    mfmsr   r10
    rlwinm  r11, r10, 0, 17, 15
    mtmsr   r11                     # disable EE around GOFF_PENDING_MASK RMW
    lwz     r5, GOFF_PENDING_MASK(r4)
    andc    r5, r5, r7
    stw     r5, GOFF_PENDING_MASK(r4)
    mtmsr   r10

    # Save LR inside our own 16-byte stack frame (NOT 20(r1), which belongs to
    # PADRead's frame). PADReset will store its LR at 4(r1) in our frame.
    stwu    r1, -16(r1)
    mflr    r0
    stw     r0, 12(r1)

    lis     r12, PAD_RESET_ADDR@h
    ori     r12, r12, PAD_RESET_ADDR@l
    mtctr   r12
    mr      r3, r8                  # PADReset(0x80000000 >> ch)
    bctrl

    lwz     r0, 12(r1)
    mtlr    r0
    addi    r1, r1, 16
    b       .Ldone                  # At most 1 channel reset per frame

.Lnext_chan:
    addi    r6, r6, 1
    cmpwi   r6, 4
    blt     .Lchan_loop

.Ldone:
    mr      r3, r20                 # original instruction at 0x0034DD94
    blr
