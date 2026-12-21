#ifndef __SLIPPI_LAG_H__
#define __SLIPPI_LAG_H__

#include "global.h"

#ifndef SLIPPI_LAG_MODE
#define SLIPPI_LAG_MODE 0
#endif

#ifndef SLIPPI_LAG_CSV
#define SLIPPI_LAG_CSV 0
#endif

#define SLIPPI_LAG_MODE_OFF          0
#define SLIPPI_LAG_MODE_COMPRESSED   1
#define SLIPPI_LAG_MODE_UNCOMPRESSED 2
#define SLIPPI_LAG_MODE_CONTROL      3

#define SLIPPI_LAG_FLAG_COMP (1u << 0)
#define SLIPPI_LAG_FLAG_SEND (1u << 1)
#define SLIPPI_LAG_FLAG_USB  (1u << 2)
#define SLIPPI_LAG_FLAG_DI   (1u << 3)

typedef struct {
	u32 frames;
	u32 over_20ms;
	u32 over_25ms;
	u32 over_50ms;
	u32 max_dt_us;
	s32 drift_ms;
	u32 max_loop_us;
	u32 loop_over_5ms;
	u32 loop_over_10ms;
	u32 comp_calls;
	u32 max_comp_us;
	u32 comp_total_ms;
	u32 max_send_us;
	u32 truncated;
	u32 csv_status;
} SlippiLagSummary;

#if SLIPPI_LAG_MODE != SLIPPI_LAG_MODE_OFF

void SlippiLagInit(void);
void SlippiLagTrackMainLoop(bool di_active);
void SlippiLagOnExiWrite(const u8 *buf, u32 len);
void SlippiLagCompBegin(void);
void SlippiLagCompEnd(void);
void SlippiLagSendBegin(void);
void SlippiLagSendEnd(void);
void SlippiLagUsbBegin(void);
void SlippiLagUsbEnd(void);
const SlippiLagSummary* SlippiLagGetSummary(void);
const char* SlippiLagModeName(void);
int SlippiLagWriteCsvSecondary(void);
bool SlippiLagNeedsMainDriveWrite(void);
void SlippiLagWriteCsvMainDrive(void);

#else

static inline void SlippiLagInit(void) {}
static inline void SlippiLagTrackMainLoop(bool di_active) { (void)di_active; }
static inline void SlippiLagOnExiWrite(const u8 *buf, u32 len) { (void)buf; (void)len; }
static inline void SlippiLagCompBegin(void) {}
static inline void SlippiLagCompEnd(void) {}
static inline void SlippiLagSendBegin(void) {}
static inline void SlippiLagSendEnd(void) {}
static inline void SlippiLagUsbBegin(void) {}
static inline void SlippiLagUsbEnd(void) {}
static inline const SlippiLagSummary* SlippiLagGetSummary(void) { return NULL; }
static inline const char* SlippiLagModeName(void) { return "off"; }
static inline int SlippiLagWriteCsvSecondary(void) { return 0; }
static inline bool SlippiLagNeedsMainDriveWrite(void) { return false; }
static inline void SlippiLagWriteCsvMainDrive(void) {}

#endif

#endif
