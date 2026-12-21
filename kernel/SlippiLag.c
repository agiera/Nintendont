#include "SlippiLag.h"

#if SLIPPI_LAG_MODE != SLIPPI_LAG_MODE_OFF

#include "SlippiMemory.h"
#include "common.h"
#include "string.h"

#if SLIPPI_LAG_CSV
#include "SlippiFTP.h"
#include "SlippiFileWriter.h"
#include "debug.h"
#include "ff_utf8.h"
#include "net.h"
#include "vsprintf.h"

/* Unused MEM2 region between controller metadata (0x13080020..0x13080AE0)
 * and IPL FontBuf (0x13100000):
 *   0x13082000..0x13083FFF (8 KB)   : FIL object for post-game CSV output
 *   0x13084000..0x130FFFFF (496 KB) : 31,744 per-frame lag records (~8.8 min)
 */
#define SLIPPI_LAG_FIL_ADDR   0x13082000
#define SLIPPI_LAG_BUF_ADDR   0x13084000
#define SLIPPI_LAG_MAX_FRAMES 31744
#define SLIPPI_LAG_DIR        "/lag"

/* 2 seconds in HW_TIMER ticks (~1,898,437.5 Hz) before touching main drive. */
#define SLIPPI_LAG_MAIN_WRITE_DELAY_TICKS (2u * 1898438u)

struct tm {
	int tm_sec;
	int tm_min;
	int tm_hour;
	int tm_mday;
	int tm_mon;
	int tm_year;
};

extern struct tm *gmtime(u32 *time);
extern u8 wifi_mac_address[6];
extern struct recordingState gameState;

typedef struct {
	s32 frame;
	u32 dt_us;
	u32 loop_and_flags;
	u16 comp_us_10;
	u16 send_us_10;
} SlippiLagFrame;
#endif

static struct {
	SlippiLagSummary summary;

	u32 record_count;
	u32 in_match;
	u32 has_prev_frame;
	s32 first_frame;
	s32 last_frame;
	u32 game_start_ticks;
	u32 prev_frame_ticks;
	u32 game_end_ticks;
	u32 match_start_wall_time;

	u32 loop_prev_ticks;
	u32 cur_frame_max_loop_ticks;
	u32 cur_frame_flags;

	u32 prev_comp_ticks;
	u32 prev_send_ticks;
	u32 prev_comp_seq;
	u32 prev_send_seq;
	u32 prev_usb_seq;

	u32 comp_start_ticks;
	u32 comp_sink_ticks;
	u32 comp_total_us_accum;
	u32 send_start_ticks;

	volatile u32 comp_in_progress;
	volatile u32 send_in_progress;
	volatile u32 usb_in_progress;
	volatile u32 comp_seq;
	volatile u32 send_seq;
	volatile u32 usb_seq;
	volatile u32 comp_ticks_total;
	volatile u32 send_ticks_total;

	volatile u32 csv_pending_main;
	volatile u32 flushing;
} lag;

/* Exact fixed-point tick->us conversion: 128 / 243 MHz = 0.526748971 us/tick.
 * 0.526748971 * 2^32 = 2262369963. */
static inline u32 lag_ticks_to_us(u32 ticks)
{
	return (u32)(((u64)ticks * 2262369963ULL) >> 32);
}

/* Exact fixed-point tick->ms conversion (avoids 64-bit division in libgcc). */
static inline u32 lag_ticks_to_ms(u32 ticks)
{
	return (u32)(((u64)ticks * 2262370ULL) >> 32);
}

#if SLIPPI_LAG_CSV
static inline u16 encode_us_10(u32 us)
{
	if (us == 0)
		return 0;
	u32 v = us / 10;
	if (v == 0)
		v = 1;
	if (v > 65535)
		v = 65535;
	return (u16)v;
}
#endif

const char* SlippiLagModeName(void)
{
#if SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_COMPRESSED
	return "compressed";
#elif SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_UNCOMPRESSED
	return "uncompressed";
#elif SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_CONTROL
	return "control";
#else
	return "off";
#endif
}

#if SLIPPI_LAG_CSV
static const char* lag_mode_prefix(void)
{
#if SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_COMPRESSED
	return "cmp";
#elif SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_UNCOMPRESSED
	return "raw";
#elif SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_CONTROL
	return "ctl";
#else
	return "off";
#endif
}
#endif

void SlippiLagInit(void)
{
	memset(&lag, 0, sizeof(lag));
	lag.loop_prev_ticks = read32(HW_TIMER);
}

void SlippiLagTrackMainLoop(bool di_active)
{
	u32 now = read32(HW_TIMER);
	u32 gap = now - lag.loop_prev_ticks;
	lag.loop_prev_ticks = now;

	if (!lag.in_match)
		return;

	if (gap > lag.cur_frame_max_loop_ticks)
		lag.cur_frame_max_loop_ticks = gap;
	if (di_active)
		lag.cur_frame_flags |= SLIPPI_LAG_FLAG_DI;
}

void SlippiLagCompBegin(void)
{
	lag.comp_in_progress = 1;
	lag.comp_seq++;
	lag.comp_sink_ticks = 0;
	lag.comp_start_ticks = read32(HW_TIMER);
}

void SlippiLagCompEnd(void)
{
	u32 now = read32(HW_TIMER);
	u32 total = now - lag.comp_start_ticks;
	u32 pure = (total > lag.comp_sink_ticks) ? (total - lag.comp_sink_ticks) : 0;
	u32 pure_us = lag_ticks_to_us(pure);

	lag.comp_ticks_total += pure;
	if (lag.in_match)
	{
		lag.summary.comp_calls++;
		if (pure_us > lag.summary.max_comp_us)
			lag.summary.max_comp_us = pure_us;
		lag.comp_total_us_accum += pure_us;
		lag.summary.comp_total_ms += lag.comp_total_us_accum / 1000u;
		lag.comp_total_us_accum %= 1000u;
	}
	lag.comp_in_progress = 0;
}

void SlippiLagSendBegin(void)
{
	lag.send_in_progress = 1;
	lag.send_seq++;
	lag.send_start_ticks = read32(HW_TIMER);
}

void SlippiLagSendEnd(void)
{
	u32 now = read32(HW_TIMER);
	u32 dt = now - lag.send_start_ticks;
	u32 dt_us = lag_ticks_to_us(dt);

	lag.send_ticks_total += dt;
	if (lag.comp_in_progress)
		lag.comp_sink_ticks += dt;
	if (lag.in_match && dt_us > lag.summary.max_send_us)
		lag.summary.max_send_us = dt_us;
	lag.send_in_progress = 0;
}

void SlippiLagUsbBegin(void)
{
	lag.usb_in_progress = 1;
	lag.usb_seq++;
}

void SlippiLagUsbEnd(void)
{
	lag.usb_in_progress = 0;
}

/* ------------------------------------------------------------------ *
 * Streaming message framer.
 *
 * The game's EXI DMA writes are NOT guaranteed to start at slp message
 * boundaries: one write can carry several messages and one message can
 * be split across writes. The old per-write buf[0] check therefore
 * missed POST_FRAME messages embedded mid-write (observed on hardware:
 * frames stayed 0 for entire matches even though the ring was full of
 * them). Framing is now tracked persistently across writes - the same
 * approach the .slpz delta encoder uses - driven by the payload size
 * table announced by the 0x35 (COMMANDS) message at match start.
 * ------------------------------------------------------------------ */
enum
{
	LAG_F_EXPECT_CMD = 0,
	LAG_F_TABLE_LEN,
	LAG_F_TABLE_BODY,
	LAG_F_PAYLOAD,
};

static struct {
	u8 state;
	u8 cmd;         /* command byte of the message currently in payload */
	u16 remaining;  /* payload bytes left to consume */
	u16 index;      /* payload bytes consumed so far */
	u16 table_left; /* 0x35 table body bytes left to consume */
	u8 triplet[3];
	u8 triplet_len;
	u32 frame_acc;  /* accumulates the 4-byte BE frame counter */
	u16 sizes[256]; /* payload size per command byte; 0 = not announced */
} framing;

static void lag_match_reset(void)
{
	lag.csv_pending_main = 0;
	if (lag.flushing)
	{
		lag.in_match = 0;
		return;
	}
	memset(&lag.summary, 0, sizeof(lag.summary));
	lag.record_count = 0;
	lag.has_prev_frame = 0;
	lag.first_frame = 0;
	lag.last_frame = 0;
	lag.cur_frame_max_loop_ticks = 0;
	lag.cur_frame_flags = 0;
	lag.comp_total_us_accum = 0;
	lag.prev_comp_ticks = lag.comp_ticks_total;
	lag.prev_send_ticks = lag.send_ticks_total;
	lag.prev_comp_seq = lag.comp_seq;
	lag.prev_send_seq = lag.send_seq;
	lag.prev_usb_seq = lag.usb_seq;
#if SLIPPI_LAG_CSV
	lag.match_start_wall_time = GetCurrentTime();
#endif
	lag.in_match = 1;
}

static void lag_match_end(u32 now)
{
	if (!lag.in_match)
		return;

	if (lag.has_prev_frame && lag.last_frame >= lag.first_frame)
	{
		u32 elapsed_ms = lag_ticks_to_ms(now - lag.game_start_ticks);
		u32 expected_frames = (u32)(lag.last_frame - lag.first_frame);
		u32 expected_ms = (u32)((((u64)expected_frames * 71654234043ULL) + (1ULL << 31)) >> 32);
		lag.summary.drift_ms = (s32)elapsed_ms - (s32)expected_ms;
	}
	lag.in_match = 0;
	lag.game_end_ticks = now;
#if SLIPPI_LAG_CSV
	lag.csv_pending_main = (lag.record_count > 0) ? 1 : 0;
#else
	lag.csv_pending_main = 0;
#endif
}

/* Records one completed POST_FRAME (payload bytes 0..3 = BE frame counter;
 * two players emit the same frame number twice, duplicates are skipped). */
static void lag_record_post_frame(s32 frame, u32 now)
{
	if (!lag.in_match || lag.flushing)
		return;

	if (!lag.has_prev_frame)
	{
		lag.game_start_ticks = now;
		lag.prev_frame_ticks = now;
		lag.first_frame = frame;
		lag.last_frame = frame;
		lag.has_prev_frame = 1;

#if SLIPPI_LAG_CSV
		SlippiLagFrame *entries = (SlippiLagFrame *)SLIPPI_LAG_BUF_ADDR;
		entries[0].frame = frame;
		entries[0].dt_us = 0;
		entries[0].loop_and_flags = 0;
		entries[0].comp_us_10 = 0;
		entries[0].send_us_10 = 0;
		lag.record_count = 1;
#endif

		lag.cur_frame_max_loop_ticks = 0;
		lag.cur_frame_flags = 0;
		lag.prev_comp_ticks = lag.comp_ticks_total;
		lag.prev_send_ticks = lag.send_ticks_total;
		lag.prev_comp_seq = lag.comp_seq;
		lag.prev_send_seq = lag.send_seq;
		lag.prev_usb_seq = lag.usb_seq;
		return;
	}

	if (frame == lag.last_frame)
		return;

	lag.last_frame = frame;

	u32 dt_us = lag_ticks_to_us(now - lag.prev_frame_ticks);
	lag.prev_frame_ticks = now;

	u32 loop_us = lag_ticks_to_us(lag.cur_frame_max_loop_ticks);
	lag.cur_frame_max_loop_ticks = 0;

#if SLIPPI_LAG_CSV
	u32 flags = lag.cur_frame_flags;
#endif
	lag.cur_frame_flags = 0;

#if SLIPPI_LAG_CSV
	u32 comp_seq_now = lag.comp_seq;
	u32 send_seq_now = lag.send_seq;
	u32 usb_seq_now = lag.usb_seq;
	u32 comp_ticks_now = lag.comp_ticks_total;
	u32 send_ticks_now = lag.send_ticks_total;

	if (lag.comp_in_progress || comp_seq_now != lag.prev_comp_seq)
		flags |= SLIPPI_LAG_FLAG_COMP;
	if (lag.send_in_progress || send_seq_now != lag.prev_send_seq)
		flags |= SLIPPI_LAG_FLAG_SEND;
	if (lag.usb_in_progress || usb_seq_now != lag.prev_usb_seq)
		flags |= SLIPPI_LAG_FLAG_USB;

	u32 comp_us = lag_ticks_to_us(comp_ticks_now - lag.prev_comp_ticks);
	u32 send_us = lag_ticks_to_us(send_ticks_now - lag.prev_send_ticks);

	lag.prev_comp_ticks = comp_ticks_now;
	lag.prev_send_ticks = send_ticks_now;
	lag.prev_comp_seq = comp_seq_now;
	lag.prev_send_seq = send_seq_now;
	lag.prev_usb_seq = usb_seq_now;
#endif

	lag.summary.frames++;
	if (dt_us >= 20000u)
		lag.summary.over_20ms++;
	if (dt_us >= 25000u)
		lag.summary.over_25ms++;
	if (dt_us >= 50000u)
		lag.summary.over_50ms++;
	if (dt_us > lag.summary.max_dt_us)
		lag.summary.max_dt_us = dt_us;

	if (loop_us > lag.summary.max_loop_us)
		lag.summary.max_loop_us = loop_us;
	if (loop_us >= 5000u)
		lag.summary.loop_over_5ms++;
	if (loop_us >= 10000u)
		lag.summary.loop_over_10ms++;

#if SLIPPI_LAG_CSV
	if (lag.record_count < SLIPPI_LAG_MAX_FRAMES)
	{
		SlippiLagFrame *entry = &((SlippiLagFrame *)SLIPPI_LAG_BUF_ADDR)[lag.record_count++];
		u32 clamped_loop = (loop_us > 0x0FFFFFFFu) ? 0x0FFFFFFFu : loop_us;
		entry->frame = frame;
		entry->dt_us = dt_us;
		entry->loop_and_flags = ((flags & 0xFu) << 28) | clamped_loop;
		entry->comp_us_10 = encode_us_10(comp_us);
		entry->send_us_10 = encode_us_10(send_us);
	}
	else
	{
		lag.summary.truncated = 1;
	}
#endif
}

void SlippiLagOnExiWrite(const u8 *buf, u32 len)
{
	u32 i;

	if (!buf || len == 0)
		return;

	for (i = 0; i < len; i++)
	{
		u8 byte = buf[i];

		switch (framing.state)
		{
		case LAG_F_EXPECT_CMD:
			if (byte == SLP_CMD_RECEIVE_COMMANDS)
			{
				lag_match_reset();
				memset(framing.sizes, 0, sizeof(framing.sizes));
				framing.triplet_len = 0;
				framing.state = LAG_F_TABLE_LEN;
				framing.table_left = 0;
			}
			else if (byte == SLP_CMD_RECEIVE_GAME_END)
			{
				/* GAME_END normally has an empty payload; if the size
				 * table announced one, consume it before ending. */
				u16 size = framing.sizes[SLP_CMD_RECEIVE_GAME_END];
				if (size == 0)
				{
					lag_match_end(read32(HW_TIMER));
				}
				else
				{
					framing.cmd = byte;
					framing.remaining = size;
					framing.index = 0;
					framing.state = LAG_F_PAYLOAD;
				}
			}
			else
			{
				framing.cmd = byte;
				u16 size = framing.sizes[byte];
				if (size == 0)
				{
					/* Unknown or unannounced command: cannot frame it.
					 * Resync on the next byte. */
					framing.state = LAG_F_EXPECT_CMD;
				}
				else
				{
					framing.remaining = size;
					framing.index = 0;
					framing.state = LAG_F_PAYLOAD;
				}
			}
			break;

		case LAG_F_TABLE_LEN:
			/* The 0x35 payload starts with a single length byte; the
			 * table body that follows is (len - 1) bytes of 3-byte
			 * entries. Same layout the .slpz delta encoder parses. */
			if (byte)
			{
				framing.table_left = (u16)(byte - 1);
				framing.state = LAG_F_TABLE_BODY;
			}
			else
			{
				framing.state = LAG_F_EXPECT_CMD;
			}
			break;

		case LAG_F_TABLE_BODY:
			/* Entry: command byte, u16 payload size (big endian). */
			framing.triplet[framing.triplet_len++] = byte;
			if (framing.triplet_len == 3)
			{
				framing.sizes[framing.triplet[0]] =
					((u16)framing.triplet[1] << 8) | framing.triplet[2];
				framing.triplet_len = 0;
			}
			if (--framing.table_left == 0)
				framing.state = LAG_F_EXPECT_CMD;
			break;

		case LAG_F_PAYLOAD:
			if (framing.cmd == SLP_CMD_RECEIVE_POST_FRAME_UPDATE)
			{
				if (framing.index == 0)
					framing.frame_acc = 0;
				if (framing.index < 4)
					framing.frame_acc = (framing.frame_acc << 8) | byte;
			}

			framing.index++;
			framing.remaining--;

			if (framing.remaining == 0)
			{
				if (framing.cmd == SLP_CMD_RECEIVE_POST_FRAME_UPDATE &&
				    framing.index >= 5)
					lag_record_post_frame((s32)framing.frame_acc, read32(HW_TIMER));
				else if (framing.cmd == SLP_CMD_RECEIVE_GAME_END)
					lag_match_end(read32(HW_TIMER));
				framing.state = LAG_F_EXPECT_CMD;
			}
			break;

		default:
			framing.state = LAG_F_EXPECT_CMD;
			break;
		}
	}
}

const SlippiLagSummary* SlippiLagGetSummary(void)
{
	return &lag.summary;
}

#if SLIPPI_LAG_CSV

static int flush_csv_buf(FIL *fp, char *buf, u32 *pos)
{
	if (*pos == 0)
		return 0;
	UINT wrote = 0;
	FRESULT res = f_write(fp, buf, *pos, &wrote);
	if (res != FR_OK || wrote != *pos)
	{
		*pos = 0;
		return -1;
	}
	*pos = 0;
	return 0;
}

static int write_csv_to_drive(bool secondary)
{
	/* Match on the framer's state, not gameState.inGame (see
	 * SlippiLagNeedsMainDriveWrite): the per-write flag can get stuck
	 * true on unaligned DMA writes and would block the CSV forever. */
	if (lag.in_match || lag.record_count == 0 || lag.flushing)
		return -1;

	lag.flushing = 1;
	/* Keep csv_pending_main set if the secondary (USB) write fails: the
	 * main-loop fallback in main.c (SlippiLagNeedsMainDriveWrite) must
	 * still get a chance to write the CSV to the SD card. It is cleared
	 * on success, or when the main-drive attempt itself fails. */
	if (!secondary)
		lag.csv_pending_main = 0;

	if (secondary)
		f_mkdir_secondary_drive(SLIPPI_LAG_DIR);
	else
		f_mkdir_main_drive(SLIPPI_LAG_DIR);

	char pathStr[64];
	struct tm *tmp = gmtime(&lag.match_start_wall_time);
	_sprintf(pathStr,
		SLIPPI_LAG_DIR "/lag_%s_%02X%02X%02X%02X%02X%02X_%04d%02d%02dT%02d%02d%02d.csv",
		lag_mode_prefix(),
		wifi_mac_address[0], wifi_mac_address[1], wifi_mac_address[2],
		wifi_mac_address[3], wifi_mac_address[4], wifi_mac_address[5],
		tmp->tm_year + 1900, tmp->tm_mon + 1, tmp->tm_mday,
		tmp->tm_hour, tmp->tm_min, tmp->tm_sec);

	FIL *fp = (FIL *)SLIPPI_LAG_FIL_ADDR;
	memset(fp, 0, sizeof(*fp));

	FRESULT openRes = secondary
		? f_open_secondary_drive(fp, pathStr, FA_CREATE_ALWAYS | FA_WRITE)
		: f_open_main_drive(fp, pathStr, FA_CREATE_ALWAYS | FA_WRITE);
	if (openRes != FR_OK)
	{
		dbgprintf("SlippiLag: failed to open %s (%d)\r\n", pathStr, openRes);
		lag.summary.csv_status = 3;
		lag.flushing = 0;
		return -1;
	}

	char outbuf[512];
	u32 pos = 0;
	int err = 0;
	const SlippiLagSummary *s = &lag.summary;

	pos += (u32)_sprintf(outbuf + pos,
		"# mode=%s,version=%s,frames=%u,over_20ms=%u,over_25ms=%u,over_50ms=%u,"
		"max_dt_us=%u,drift_ms=%d,max_loop_us=%u,loop_over_5ms=%u,loop_over_10ms=%u,"
		"comp_calls=%u,max_comp_us=%u,comp_total_ms=%u,max_send_us=%u,truncated=%u\r\n",
		SlippiLagModeName(), NIN_GIT_VERSION, s->frames, s->over_20ms, s->over_25ms, s->over_50ms,
		s->max_dt_us, s->drift_ms, s->max_loop_us, s->loop_over_5ms, s->loop_over_10ms,
		s->comp_calls, s->max_comp_us, s->comp_total_ms, s->max_send_us, s->truncated);
	if (flush_csv_buf(fp, outbuf, &pos) < 0)
		err = -1;

	if (!err)
	{
		const slippi_ftp_diagnostics_t *d = slippi_ftp_get_diagnostics();
		pos += (u32)_sprintf(outbuf + pos,
			"# ftp_bytes=%u,ftp_stalls=%u,ftp_max_stall_ms=%u,ftp_max_backlog=%u,"
			"ftp_first_err=%d,ftp_last_err=%d,ftp_start=%d,ftp_cancel=%d,"
			"ftp_abort=%u,ftp_yields=%u,"
			"ftp_footer=%d,ftp_finish=%d,ftp_end=%u,tcp_mss=%u/%u/%u,"
			"tcp_raises=%u,tcp_raise_res=%d,ip_to=%d,diag_stage=%d,"
			"diag_res=%d,diag_conn_err=%d,net_rdy=%u,net_ip=%08x,"
			"net_rec=%u,net_gen=%u,in_game=%u\r\n",
			d->bytes_sent, d->stalls, d->max_stall_ms, d->max_backlog,
			d->first_stall_err, d->last_socket_error, d->start_result, d->cancel_reason,
			d->abort_reason, d->eagain_yields,
			d->footer_result, d->finish_result, d->game_end_seen,
			d->tcp.mss_start, d->tcp.mss_min, d->tcp.mss_after_raise,
			d->tcp.raises, d->tcp.raise_result, d->net_ip_at_timeout,
			d->diag_stage, d->diag_result, d->diag_connect_err,
			NetIsReady() ? 1u : 0u, NetGetHostIp(),
			NetReconnectRequested() ? 1u : 0u, NetGetGeneration(),
			gameState.inGame ? 1u : 0u);
		if (flush_csv_buf(fp, outbuf, &pos) < 0)
			err = -1;
	}

	if (!err)
	{
		const SlippiWriterDiag *w = SlippiFileWriterGetDiag();
		pos += (u32)_sprintf(outbuf + pos,
			"# writer_stage=%u,writer_loops=%u,writer_tid=%u,storage_en=%u,"
			"use_usb=%u,usb_ins=%u,usb_mnt=%u,usb_fs=%u,"
			"fail_mnt=%u,mnt_err=%u,open_err=%u\r\n",
			w->stage, w->loops, w->thread_id, w->storage_en,
			w->use_usb, w->usb_inserted, w->usb_mounted, w->usb_fs_type,
			w->failed_mount, w->last_mount_err, w->last_open_err);
		if (flush_csv_buf(fp, outbuf, &pos) < 0)
			err = -1;
	}

	if (!err)
	{
		pos += (u32)_sprintf(outbuf + pos, "frame,dt_us,max_loop_us,comp_us,send_us,flags\r\n");
		if (sizeof(outbuf) - pos < 96 && flush_csv_buf(fp, outbuf, &pos) < 0)
			err = -1;
	}

	SlippiLagFrame *entries = (SlippiLagFrame *)SLIPPI_LAG_BUF_ADDR;
	u32 i;
	for (i = 0; i < lag.record_count && !err; i++)
	{
		if (lag.in_match)
		{
			err = -1;
			break;
		}
		if (sizeof(outbuf) - pos < 96 && flush_csv_buf(fp, outbuf, &pos) < 0)
		{
			err = -1;
			break;
		}
		u32 loop_us = entries[i].loop_and_flags & 0x0FFFFFFFu;
		u32 flags = (entries[i].loop_and_flags >> 28) & 0xFu;
		u32 comp_us = (u32)entries[i].comp_us_10 * 10u;
		u32 send_us = (u32)entries[i].send_us_10 * 10u;
		pos += (u32)_sprintf(outbuf + pos, "%d,%u,%u,%u,%u,0x%x\r\n",
			entries[i].frame, entries[i].dt_us, loop_us, comp_us, send_us, flags);
	}

	if (!err && flush_csv_buf(fp, outbuf, &pos) < 0)
		err = -1;

	if (!err)
		f_sync(fp);
	f_close(fp);

	if (err)
	{
		lag.summary.csv_status = 3;
		dbgprintf("SlippiLag: failed writing %s\r\n", pathStr);
	}
	else
	{
		lag.summary.csv_status = secondary ? 1 : 2;
		lag.csv_pending_main = 0;
		dbgprintf("SlippiLag: wrote %s (%u rows)\r\n", pathStr, lag.record_count);
	}

	lag.flushing = 0;
	return err;
}

int SlippiLagWriteCsvSecondary(void)
{
	return write_csv_to_drive(true);
}

bool SlippiLagNeedsMainDriveWrite(void)
{
	/* Use the framer's own match state, not gameState.inGame: the latter
	 * is toggled by a per-write buf[0] check that misses unaligned DMA
	 * writes and can get stuck true, blocking the fallback forever. */
	if (!lag.csv_pending_main || lag.in_match || lag.flushing || lag.record_count == 0)
		return false;
	return (read32(HW_TIMER) - lag.game_end_ticks) >= SLIPPI_LAG_MAIN_WRITE_DELAY_TICKS;
}

void SlippiLagWriteCsvMainDrive(void)
{
	write_csv_to_drive(false);
}

#else

int SlippiLagWriteCsvSecondary(void)
{
	return 0;
}

bool SlippiLagNeedsMainDriveWrite(void)
{
	return false;
}

void SlippiLagWriteCsvMainDrive(void)
{
}

#endif

#endif
