#include "SlippiFileWriter.h"
#include "SlippiMemory.h"
#include "SlippiFTP.h"
#include "SlippiLag.h"
#include "alloc.h"
#include "debug.h"
#include "string.h"
#include "ff_utf8.h"
#include "net.h"
#include "common.h"

#include "Config.h"
#include "usbstorage.h"

// strrchr is used to extract filename from full path but is not available in embedded string.h
extern char *strrchr(const char *s, int c);

// Game can transfer at most 784 bytes / frame
// That means 4704 bytes every 100 ms. Let's aim to handle
// double that, making our read buffer 10000 bytes
#define READ_BUF_SIZE 10000
#define THREAD_CYCLE_TIME_MS 100
#define FTP_CATCHUP_CYCLE_TIME_MS 1
#define THREAD_ERROR_TIME_MS 2000
#define LED_FLASH_TIME_MS 1000

#define FOOTER_BUFFER_LENGTH 2048

// Shared memory for CMD 0xA0xx controller metadata (ARM physical)
#define SFW_EXTRA_DATA_ADDR  0x13080020
#define SFW_XDATA_STRIDE     0x02B0
#define SFW_XOFF_NCHUNKS     0x08
#define SFW_XOFF_DBG_COMCSR  0x0C
#define SFW_XOFF_CHUNKS      0x10
#define SFW_XOFF_DBG_IOBUF0  0x290
#define SFW_XOFF_DBG_CMDIDX  0x294
#define SFW_XOFF_ATTEMPTS    0x298
#define SFW_XOFF_REARMS      0x2A4
#define SFW_XOFF_RUNS        0x2A8
#define SFW_CHUNK_SIZE       80
// INLNGTH=80 minus 2-byte header per chunk
#define SFW_CHUNK_DATA        78

static u32 SlippiHandlerThread(void *arg);

// Thread stuff
static u32 Slippi_Thread;
extern char __slippi_stack_addr, __slippi_stack_size;

// File writing stuff
extern u8 wifi_mac_address[6]; // Used to identify replays

// File object
FIL currentFile;

// vars for metadata generation
u32 gameStartTime;

// timer for drive led
u32 driveTimer;

// flag for drive led timer
bool driveTimerSet;

// replays LED setting
bool replaysLED;

extern FATFS *devices[2];
extern struct recordingState gameState;

void SlippiFileWriterInit(bool led)
{
	replaysLED = led;

	// Only initialize FTP system if both network and FTP are enabled
#if SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_CONTROL
	dbgprintf("SlippiFileWriter: FTP disabled in control build\r\n");
#else
	if (slippi_settings && ConfigGetConfig(NIN_CFG_SLIPPI_FTP) && ConfigGetConfig(NIN_CFG_NETWORK)) {
		dbgprintf("SlippiFileWriter: Initializing FTP system\r\n");
		if (slippi_ftp_init() == SLIPPI_FTP_SUCCESS) {
			dbgprintf("SlippiFileWriter: FTP init successful\r\n");
		} else {
			dbgprintf("SlippiFileWriter: FTP init failed\r\n");
		}
	} else {
		if (!slippi_settings) {
			dbgprintf("SlippiFileWriter: No slippi_settings available\r\n");
		} else if (!ConfigGetConfig(NIN_CFG_SLIPPI_FTP)) {
			dbgprintf("SlippiFileWriter: FTP disabled in settings\r\n");
		} else if (!ConfigGetConfig(NIN_CFG_NETWORK)) {
			dbgprintf("SlippiFileWriter: Network not enabled, skipping FTP init\r\n");
		}
	}
#endif

	dbgprintf("SlippiFileWriter: About to create Slippi thread...\r\n");
	Slippi_Thread = do_thread_create(
		SlippiHandlerThread,
		((u32 *)&__slippi_stack_addr),
		((u32)(&__slippi_stack_size)),
		0x40);
	dbgprintf("SlippiFileWriter: Thread created with ID %d\r\n", Slippi_Thread);
	thread_continue(Slippi_Thread);
	dbgprintf("SlippiFileWriter: Thread started, init complete\r\n");
}

void SlippiFileWriterUpdateRegisters()
{
	if (driveTimerSet && TimerDiffMs(driveTimer) >= LED_FLASH_TIME_MS)
	{
		clear32(HW_GPIO_OUT, GPIO_SLOT_LED);
		driveTimerSet = false;
	}
}

void SlippiFileWriterShutdown()
{
	// Cancel any active FTP streaming upload
	if (slippi_ftp_is_stream_active()) {
		dbgprintf("SlippiFileWriter: Cancelling active FTP stream upload\r\n");
		slippi_ftp_cancel_stream_upload();
	}
	
	thread_cancel(Slippi_Thread, 0);
}

void flashLED()
{
	driveTimer = read32(HW_TIMER);
	if (!driveTimerSet)
	{
		set32(HW_GPIO_OUT, GPIO_SLOT_LED);
		driveTimerSet = true;
	}
}

//we cant include time.h so hardcode what we need
struct tm
{
	int tm_sec;
	int tm_min;
	int tm_hour;
	int tm_mday;
	int tm_mon;
	int tm_year;
};
extern struct tm *gmtime(u32 *time);

char *generateFileName(bool isNewFile)
{
	// // Add game start time
	// u8 dateTimeStrLength = sizeof "20171015T095717";
	// char *dateTimeBuf = (char *)malloc(dateTimeStrLength);
	// strftime(&dateTimeBuf[0], dateTimeStrLength, "%Y%m%dT%H%M%S", localtime(&gameStartTime));

	// std::string str(&dateTimeBuf[0]);
	// return StringFromFormat("Slippi/Game_%s.slp", str.c_str());

	static char pathStr[50];
	struct tm *tmp = gmtime(&gameStartTime);

	_sprintf(
		&pathStr[0], "/Slippi/Game_%02X%02X%02X%02X%02X%02X_%04d%02d%02dT%02d%02d%02d.slp",
		wifi_mac_address[0], wifi_mac_address[1], wifi_mac_address[2], wifi_mac_address[3],
		wifi_mac_address[4], wifi_mac_address[5], tmp->tm_year + 1900, tmp->tm_mon + 1,
		tmp->tm_mday, tmp->tm_hour, tmp->tm_min, tmp->tm_sec);

	return pathStr;
}

void writeHeader(FIL *file)
{
	u8 header[] = {'{', 'U', 3, 'r', 'a', 'w', '[', '$', 'U', '#', 'l', 0, 0, 0, 0};

	u32 wrote;
	f_write(file, header, sizeof(header), &wrote);
	f_sync(file);
}

/* Validate that buf[0..len) is a UBJSON object containing only string
 * values with uint8-length keys and values, all printable ASCII.
 * Required format per field: key is "U <len> <bytes>", value is
 * "S U <len> <bytes>". Returns validated byte count including { and }.
 */
static u16 validateUbjsonStringDict(const u8 *buf, u16 len)
{
	if (len < 2 || buf[0] != '{')
		return 0;

	u16 pos = 1;
	while (pos < len && buf[pos] != '}')
	{
		u16 i;
		/* Key: U <keyLen> <keyBytes> */
		if (pos + 2 > len || buf[pos] != 'U')
			return 0;
		u8 keyLen = buf[pos + 1];
		pos += 2;
		if (keyLen == 0 || pos + keyLen > len)
			return 0;
		for (i = 0; i < keyLen; i++)
			if (buf[pos + i] < 0x20 || buf[pos + i] > 0x7E)
				return 0;
		pos += keyLen;

		/* Value: S U <valLen> <valBytes> */
		if (pos + 3 > len || buf[pos] != 'S' || buf[pos + 1] != 'U')
			return 0;
		u8 valLen = buf[pos + 2];
		pos += 3;
		if (pos + valLen > len)
			return 0;
		for (i = 0; i < valLen; i++)
			if (buf[pos + i] < 0x20 || buf[pos + i] > 0x7E)
				return 0;
		pos += valLen;
	}

	if (pos >= len || buf[pos] != '}')
		return 0;

	return pos + 1;
}

/* Reassemble data from raw 80-byte SI chunks into a contiguous buffer.
 * Every chunk has a 2-byte header (total, current); data is bytes 2..79.
 * Returns number of bytes written to dest. */
static u16 reassembleControllerMetadata(u32 chanBase, u8 *dest, u16 maxLen)
{
	u32 nChunks  = read32(chanBase + SFW_XOFF_NCHUNKS);

	if (nChunks == 0 || nChunks > 8)
		return 0;

	u16 written = 0;
	u32 i;
	for (i = 0; i < nChunks && written < maxLen; i++)
	{
		u8 *chunkN = (u8*)(chanBase + SFW_XOFF_CHUNKS + i * SFW_CHUNK_SIZE);
		u16 copyLen = SFW_CHUNK_DATA;
		if (written + copyLen > maxLen)
			copyLen = maxLen - written;
		memcpy(dest + written, chunkN + 2, copyLen);
		written += copyLen;
	}

	return written;
}

// Shared controller-metadata parse used by BOTH the local .slp footer writer and
// the streamed FTP .meta.json sidecar, so the two never drift. Reads SI channel
// `ch` (0..3) from the CMD 0xA0xx shared-memory region, verifies the call/tag
// guards, reassembles the chunked payload into `dest`, and validates it as a flat
// UBJSON string dict. Returns the validated byte count (including the enclosing
// { and }), or 0 when the channel has no valid controller metadata.
u16 SlippiReadControllerMetadata(int ch, u8 *dest, u16 maxLen)
{
	u32 addr;
	u16 dataLen;

	if (ch < 0 || ch > 3 || !dest)
		return 0;

	addr = SFW_EXTRA_DATA_ADDR + ch * SFW_XDATA_STRIDE;
	sync_before_read((void*)addr, SFW_XDATA_STRIDE);

	if (read32(addr + 0x04) == 0)          /* calls */
		return 0;
	if (read32(addr + 0x00) != 0xCA110000) /* tag */
		return 0;

	dataLen = reassembleControllerMetadata(addr, dest, maxLen);
	return validateUbjsonStringDict(dest, dataLen);
}

void SlippiGetControllerProbeState(int ch, SlippiControllerProbeState *out)
{
	static u8 scratch[1024];
	u32 addr;

	if (!out)
		return;
	memset(out, 0, sizeof(*out));
	if (ch < 0 || ch > 3)
		return;

	addr = SFW_EXTRA_DATA_ADDR + ch * SFW_XDATA_STRIDE;
	sync_before_read((void*)addr, SFW_XDATA_STRIDE);
	out->tag       = read32(addr + 0x00);
	out->calls     = read32(addr + 0x04);
	out->n_chunks  = read32(addr + SFW_XOFF_NCHUNKS);
	out->comcsr    = read32(addr + SFW_XOFF_DBG_COMCSR);
	out->iobuf0    = read32(addr + SFW_XOFF_DBG_IOBUF0);
	out->cmd_idx   = (s32)read32(addr + SFW_XOFF_DBG_CMDIDX);
	out->attempts  = read32(addr + SFW_XOFF_ATTEMPTS);
	out->rearms    = read32(addr + SFW_XOFF_REARMS);
	out->runs      = read32(addr + SFW_XOFF_RUNS);
	out->valid_len = SlippiReadControllerMetadata(ch, scratch, sizeof(scratch));
}

// Build the complete Slippi footer (metadata block) into `footer`, including the
// per-port controller metadata read from shared memory. Single source of truth so
// the local (USB/SD) write and the streamed FTP upload emit identical footers.
static u32 buildSlpFooter(u8 *footer, SlpGameReader *reader)
{
	u32 writePos = 0;

	// Write opener
	u8 footerOpener[] = {'U', 8, 'm', 'e', 't', 'a', 'd', 'a', 't', 'a', '{'};
	u8 writeLen = sizeof(footerOpener);
	memcpy(&footer[writePos], footerOpener, writeLen);
	writePos += writeLen;

	// Write startAt
	// TODO: Figure out how to specify time zone
	char timeStr[] = "2011-10-08T07:07:09";
	int timeStrLen = strlen(timeStr);
	struct tm *tmp = gmtime(&gameStartTime);
	_sprintf(
		&timeStr[0], "%04d-%02d-%02dT%02d:%02d:%02d", tmp->tm_year + 1900,
		tmp->tm_mon + 1, tmp->tm_mday, tmp->tm_hour, tmp->tm_min, tmp->tm_sec);
	u8 startAtOpener[] = {'U', 7, 's', 't', 'a', 'r', 't', 'A', 't', 'S', 'U', (u8)timeStrLen};
	writeLen = sizeof(startAtOpener);
	memcpy(&footer[writePos], startAtOpener, writeLen);
	writePos += writeLen;
	writeLen = timeStrLen;
	memcpy(&footer[writePos], timeStr, writeLen);
	writePos += writeLen;

	// Write lastFrame
	u8 lastFrameOpener[] = {'U', 9, 'l', 'a', 's', 't', 'F', 'r', 'a', 'm', 'e', 'l'};
	writeLen = sizeof(lastFrameOpener);
	memcpy(&footer[writePos], lastFrameOpener, writeLen);
	writePos += writeLen;
	memcpy(&footer[writePos], &reader->metadata.lastFrame, 4);
	writePos += 4;

	// Write console nickname
	u8 nickLen = strlen(SlippiGetConsoleNick());
	if (nickLen > 32) nickLen = 32;
	u8 consoleNickOpener[] = { 'U', 11, 'c', 'o', 'n', 's', 'o', 'l', 'e', 'N', 'i', 'c', 'k', 'S', 'U', nickLen };
	writeLen = sizeof(consoleNickOpener);
	memcpy(&footer[writePos], consoleNickOpener, writeLen);
	writePos += writeLen;
	memcpy(&footer[writePos], SlippiGetConsoleNick(), nickLen);
	writePos += nickLen;

	// Write players with initial poll data
	u8 playersOpener[] = {'U', 7, 'p', 'l', 'a', 'y', 'e', 'r', 's', '{'};
	writeLen = sizeof(playersOpener);
	memcpy(&footer[writePos], playersOpener, writeLen);
	writePos += writeLen;

	// read controller metadata from shared memory
	static u8 dataBuf[1024];
	int ch;
	for (ch = 0; ch < 4; ch++)
	{
		/* Shared parse: sync + call/tag guards + reassemble + validate.
		 * Single source of truth with the FTP .meta.json sidecar. */
		u16 validLen = SlippiReadControllerMetadata(ch, dataBuf, sizeof(dataBuf));
		if (validLen == 0)
			continue;

		/* Overhead: key(3) + validLen + closing(26) must fit */
		if (writePos + 3 + validLen + 26 > FOOTER_BUFFER_LENGTH)
			break;

		/* Key: port index as single char "0"-"3" */
		footer[writePos++] = 'U';
		footer[writePos++] = 1;
		footer[writePos++] = '0' + ch;

		/* Embed validated UBJSON object directly (already includes { and }) */
		memcpy(&footer[writePos], dataBuf, validLen);
		writePos += validLen;
	}
	footer[writePos++] = '}';  /* close players */

	// Write closing (playedOn + close metadata + close root)
	u8 closing[] = {
		'U', 8, 'p', 'l', 'a', 'y', 'e', 'd', 'O', 'n', 'S', 'U',
		10, 'n', 'i', 'n', 't', 'e', 'n', 'd', 'o', 'n', 't',
		'}', '}'};
	writeLen = sizeof(closing);
	memcpy(&footer[writePos], closing, writeLen);
	writePos += writeLen;

	return writePos;
}

void completeFile(FIL *file, SlpGameReader *reader, u32 writtenByteCount)
{
	static u8 footer[FOOTER_BUFFER_LENGTH];
	u32 writePos = buildSlpFooter(footer, reader);

	// Write footer
	u32 wrote;
	f_write(file, footer, writePos, &wrote);
	f_sync(file);

	f_lseek(file, 11);
	f_write(file, &writtenByteCount, 4, &wrote);
	f_sync(file);
}

static u32 SlippiHandlerThread(void *arg)
{
	dbgprintf("Slippi Thread ID: %d\r\n", thread_get_id());

	static SlpGameReader reader;
	static u8 readBuf[READ_BUF_SIZE];
	static u64 memReadPos = 0;

	u32 writtenByteCount = 0;
	bool ftp_streaming_this_game = false;
	char ftp_remote_path[256];
	ftp_remote_path[0] = '\0';
	driveTimer = read32(HW_TIMER);
	driveTimerSet = false;

	bool failedToMount = false;
	bool hasFile = false;
	const bool use_usb = ConfigGetUseUSB() != 1;
#if SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_CONTROL
	bool ftp_enabled = false;
#else
	bool ftp_enabled = (slippi_settings && ConfigGetConfig(NIN_CFG_SLIPPI_FTP) && ConfigGetConfig(NIN_CFG_NETWORK));
#endif
	bool mounted = use_usb ? USBStorage_IsInserted_SlippiThread() : true;
	u32 cycle_delay_ms = THREAD_CYCLE_TIME_MS;

	while (1)
	{
		// Cycle time, look at const definition for more info. FTP catch-up uses 1 ms;
		// heavy USB backlogs use 10 ms to drain faster without starving disc reads.
		mdelay(cycle_delay_ms);
		cycle_delay_ms = THREAD_CYCLE_TIME_MS;

		bool usb_ready = true;
		if (use_usb)
		{
			if (!USBStorage_IsInserted_SlippiThread())
			{
				if (mounted)
					f_mount_char(NULL, "usb:", 1);

				failedToMount = false;
				hasFile = false;
				mounted = false;
				usb_ready = false;
			}
			else if (!mounted && !failedToMount)
			{
				if (f_mount_char(devices[1], "usb:", 1) == FR_OK)
				{
					// ignore anything already in the buffer. users should not expect to record a
					// game if the usb device is inserted after game start.
					memReadPos = SlippiRestoreReadPos();

					mounted = true;
				}
				else
				{
					failedToMount = true;
				}
				usb_ready = mounted;
			}
			else
			{
				usb_ready = mounted;
			}
		}

		// Read from memory and write to file or FTP
		u64 backlog = SlippiRestoreReadPos() - memReadPos;
		slippi_ftp_diagnostics_t* diagnostic = slippi_ftp_get_diagnostics();
		if (backlog > diagnostic->max_backlog)
			diagnostic->max_backlog = backlog > 0xFFFFFFFF ? 0xFFFFFFFF : (u32)backlog;
		SlpMemError err = SlippiMemoryRead(&reader, readBuf, READ_BUF_SIZE, memReadPos);
		if (err)
		{
			if (err == SLP_READ_OVERFLOW)
			{
				diagnostic->cancel_reason = 3;
				memReadPos = SlippiRestoreReadPos();

				// Game data was lost, so the stream can never be a valid replay.
				// Other read errors still return the bytes read so far and are
				// recoverable; cancelling on them would truncate a good stream.
				if (slippi_ftp_is_stream_active()) {
					dbgprintf("SlippiFileWriter: Memory read overflow, cancelling FTP stream upload\r\n");
					slippi_ftp_cancel_stream_upload();
					ftp_streaming_this_game = false;
				}
				if (!gameState.inGame && ftp_remote_path[0] != '\0') {
					if (hasFile) {
						f_close(&currentFile);
						hasFile = false;
					}
					if (!use_usb || mounted)
						SlippiLagWriteCsvSecondary();
					if (ftp_enabled)
						slippi_ftp_upload_diagnostics(ftp_remote_path);
					ftp_remote_path[0] = '\0';
				}
			}

			mdelay(LED_FLASH_TIME_MS + 1000); // we always want LED visibly off if this happens

			// For specific errors, bytes will still be read. Not continueing to deal with those
		}

		if (reader.lastReadResult.isNewGame)
		{
			slippi_ftp_reset_diagnostics();
			gameStartTime = GetCurrentTime();
			char *fileName = generateFileName(true);
			hasFile = false;
			writtenByteCount = 0;
			ftp_streaming_this_game = false;
			ftp_remote_path[0] = '\0';

			if (ConfigGetConfig(NIN_CFG_SLIPPI_REPLAYS) && usb_ready)
			{
				// Create folder if it doesn't exist yet
				f_mkdir_secondary_drive("/Slippi");

				dbgprintf("Creating File...\r\n");
				// Maybe can remove FA_READ since network thread doesn't share &currentFile
				FRESULT fileOpenResult = f_open_secondary_drive(&currentFile, fileName, FA_CREATE_ALWAYS | FA_WRITE | FA_READ);
				if (fileOpenResult != FR_OK)
				{
					dbgprintf("Slippi: failed to open file: %s, errno: %d\r\n", fileName, fileOpenResult);
					mdelay(LED_FLASH_TIME_MS - THREAD_CYCLE_TIME_MS - 100); // short enough so we can recover with running out of LED time.
					continue;
				}
				if (replaysLED)
					flashLED();

				hasFile = true;
				writeHeader(&currentFile);
			}

			// FTP streaming is always attempted if enabled, regardless of USB
			if (ftp_enabled)
			{
				// Construct remote path
				char remote_path[256];
				const char* filename_only = strrchr(fileName, '/');
				if (!filename_only)
				{
					filename_only = fileName;
				} else
				{
					filename_only++; // Skip the '/'
				}

				// Insert console nickname before .slp extension
				const char* ext = strrchr(filename_only, '.');
				char nick[33];
				strncpy(nick, SlippiGetConsoleNick(), 32);
				nick[32] = 0;
				if (ext && strlen(nick) > 0) {
					int baseLen = ext - filename_only;
					_sprintf(remote_path, "%.*s.%s%s", baseLen, filename_only, nick, ext);
				} else {
					// fallback if no extension or no nick
					strncpy(remote_path, filename_only, sizeof(remote_path) - 1);
					remote_path[sizeof(remote_path) - 1] = '\0';
				}

				// Prepend FTP directory if needed
				if (strlen(slippi_settings->ftp_directory) > 0 && strcmp(slippi_settings->ftp_directory, "/") != 0)
				{
					char tmp_path[256];
					_sprintf(tmp_path, "%s/%s", slippi_settings->ftp_directory, remote_path);
					strncpy(remote_path, tmp_path, sizeof(remote_path) - 1);
					remote_path[sizeof(remote_path) - 1] = '\0';
				}
				
				strncpy(ftp_remote_path, remote_path, sizeof(ftp_remote_path) - 1);
				ftp_remote_path[sizeof(ftp_remote_path) - 1] = '\0';

				// Always live-stream when FTP is on, even with a USB present. The
				// server patches raw_len itself, and the post-game full-file
				// upload remains as the fallback if the stream fails.
				int stream_result = slippi_ftp_start_stream_upload(fileName, remote_path);
				diagnostic->start_result = stream_result;
				if (stream_result == SLIPPI_FTP_SUCCESS)
				{
					ftp_streaming_this_game = true;
					dbgprintf("SlippiFileWriter: FTP stream upload started successfully\r\n");

					// Stream the header that would have been written to file
					u8 header[] = {'{', 'U', 3, 'r', 'a', 'w', '[', '$', 'U', '#', 'l', 0, 0, 0, 0};
					if (slippi_ftp_stream_data(header, sizeof(header)) != SLIPPI_FTP_SUCCESS) {
						slippi_ftp_cancel_stream_upload();
						ftp_streaming_this_game = false;
					}
				}
				else
				{
					dbgprintf("SlippiFileWriter: Failed to start FTP stream upload (%d); will upload finalized file at game end if written locally\r\n", stream_result);
				}
			}
		}

		if (reader.lastReadResult.bytesRead == 0)
		{
			if (replaysLED)
				flashLED();
			continue;
		}

		// dbgprintf("Bytes read: %d\r\n", reader.lastReadResult.bytesRead);

		UINT wrote = reader.lastReadResult.bytesRead;
		if (ConfigGetConfig(NIN_CFG_SLIPPI_REPLAYS) && (!use_usb || mounted))
		{
			if (!hasFile)
			{
				// we can reach this state if the user inserts a usb device during a game.
				// skip over and don't write anything until we see the start of a new game
				if (replaysLED)
					flashLED();
				memReadPos += wrote;
				continue;
			}

			SlippiLagUsbBegin();
			FRESULT writeResult = f_write(&currentFile, readBuf, wrote, &wrote);
			if (replaysLED && writeResult == FR_OK && wrote > 0)
				flashLED();
			f_sync(&currentFile);
			SlippiLagUsbEnd();

			if (wrote == 0)
				continue;
		}

		// Stream data to FTP if upload is active
		if (ftp_streaming_this_game && slippi_ftp_is_stream_active() && wrote > 0) {
			int stream_result = slippi_ftp_stream_data(readBuf, wrote);
			if (stream_result != SLIPPI_FTP_SUCCESS) {
				dbgprintf("SlippiFileWriter: FTP stream data failed, cancelling upload; will retry as full-file upload at game end\r\n");
				slippi_ftp_cancel_stream_upload();
				// Clearing this re-arms the post-game slippi_ftp_upload_replay_file
				// fallback so a truncated stream is replaced by the complete file.
				ftp_streaming_this_game = false;
			}
		}

		// Only increment mem read position when the data is correctly written
		memReadPos += wrote;
		writtenByteCount += wrote;

		u64 remaining_backlog = SlippiRestoreReadPos() - memReadPos;
		if (ftp_streaming_this_game && !hasFile && remaining_backlog >= READ_BUF_SIZE)
			cycle_delay_ms = FTP_CATCHUP_CYCLE_TIME_MS;
		else if (hasFile && remaining_backlog >= 65536)
			cycle_delay_ms = 10;

		if (reader.lastReadResult.isGameEnd) 
		{
			bool diagnostics_uploaded = false;
			diagnostic->game_end_seen = 1;
			diagnostic->local_available = hasFile;
			dbgprintf("SlippiHandlerThread: Game end detected!\r\n");
			if (writtenByteCount > 0) {
				dbgprintf("SlippiHandlerThread: Completing file with %d bytes written\r\n", writtenByteCount);
				
				// Complete the file footer using the same builder as completeFile
				// (USB/local write) so the streamed upload includes controller metadata.
				u8 footer[FOOTER_BUFFER_LENGTH];
				u32 writePos = buildSlpFooter(&footer[0], &reader);

				// Stream footer to FTP if upload is active
				if (ftp_streaming_this_game && slippi_ftp_is_stream_active()) {
					dbgprintf("SlippiFileWriter: Streaming footer to FTP (%d bytes)\r\n", writePos);
					int footer_result = slippi_ftp_stream_data(footer, writePos);
					diagnostic->footer_result = footer_result;
					int stream_result = SLIPPI_FTP_UPLOAD_FAIL;
					if (footer_result == SLIPPI_FTP_SUCCESS) {
						// Finish the streaming upload
						stream_result = slippi_ftp_finish_stream_upload();
					} else {
						dbgprintf("SlippiFileWriter: FTP footer send failed (%d)\r\n", footer_result);
						slippi_ftp_cancel_stream_upload();
					}
					if (stream_result == SLIPPI_FTP_SUCCESS) {
						dbgprintf("SlippiFileWriter: FTP stream upload completed successfully\r\n");
					} else {
						dbgprintf("SlippiFileWriter: FTP stream upload failed to complete (%d); falling back to full-file upload\r\n", stream_result);
						ftp_streaming_this_game = false;
					}
					diagnostic->finish_result = stream_result;
				}
				if (ConfigGetConfig(NIN_CFG_SLIPPI_REPLAYS) && (!use_usb || mounted))
				{
					completeFile(&currentFile, &reader, writtenByteCount);
					
					// Ensure file is fully synced before closing
					f_sync(&currentFile);
					dbgprintf("SlippiHandlerThread: File synced, about to close\r\n");
					
					FRESULT closeResult = f_close(&currentFile);
					hasFile = false;
					dbgprintf("SlippiHandlerThread: File close result: %d\r\n", closeResult);
					
					// Since we're already uploading via streaming, we don't need the post-completion upload
					// Just verify file accessibility for potential future use
					dbgprintf("SlippiHandlerThread: Starting file verification process\r\n");
					char *fileName = generateFileName(false);
					dbgprintf("SlippiHandlerThread: Verifying file: %s\r\n", fileName);
					FIL testFile;
					FRESULT testResult = f_open_secondary_drive(&testFile, fileName, FA_READ);
					if (testResult == FR_OK) {
						f_close(&testFile);
						dbgprintf("SlippiHandlerThread: File verification successful\r\n");
					} else {
						dbgprintf("SlippiHandlerThread: File verification failed (%d)\r\n", testResult);
					}

					if (!use_usb || mounted)
						SlippiLagWriteCsvSecondary();

					if (ftp_enabled && ftp_remote_path[0] != '\0') {
						slippi_ftp_upload_diagnostics(ftp_remote_path);
						diagnostics_uploaded = true;
					}

					if (ftp_enabled && !ftp_streaming_this_game && ftp_remote_path[0] != '\0') {
						int upload_result = slippi_ftp_upload_replay_file(fileName, ftp_remote_path);
						diagnostic->fallback_result = upload_result;
						if (upload_result == SLIPPI_FTP_SUCCESS) {
							dbgprintf("SlippiHandlerThread: Finalized replay uploaded via FTP (%s)\r\n", ftp_remote_path);
						} else {
							dbgprintf("SlippiHandlerThread: Finalized FTP upload failed (%d) for %s\r\n", upload_result, ftp_remote_path);
						}
					}
				}
				if (ftp_enabled && !diagnostics_uploaded && ftp_remote_path[0] != '\0')
					slippi_ftp_upload_diagnostics(ftp_remote_path);
				writtenByteCount = 0;
				
				// Flash LED to indicate completion
				if (replaysLED) {
					flashLED();
				}
			}
		}
	}

	return 0;
}