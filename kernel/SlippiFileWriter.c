#include "SlippiFileWriter.h"
#include "SlippiMemory.h"
#include "SlippiFTP.h"
#include "SlippiLag.h"
#include "SlippiCompress.h"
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
#define FTP_SPOOL_SEND_LIMIT 16384
#define FTP_IDLE_SPOOL_SEND_LIMIT 65536
#define FTP_SPOOL_READ_BUF_SIZE 8192
#define FTP_SPOOL_SEND_SLICE 1240
#define FTP_INGAME_START_BUDGET_MS 10000
#define FTP_INGAME_SEND_YIELD_MS   1500
#define FTP_INGAME_SEND_ABORT_MS   8000
#define FTP_INGAME_START_MAX_PENDING (SLIPMEM_SIZE / 8)
#define FTP_INGAME_FEED_MAX_PENDING  (SLIPMEM_SIZE / 4)
#define FTP_INGAME_EAGAIN_BACKOFF_MS 50
#define SLIPPI_SLPZ_DIR "/slpz"
#define SLIPPI_FTPQ_DIR "/ftpq"
#define SLIPPI_DIAG_DIR "/diag"
#define USB_SYNC_INTERVAL_MS 5000
#define SLP_WRITE_BUF_SIZE   16384
#define SPOOL_WRITE_BUF_SIZE 8192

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
extern struct recordingState gameState;

// Thread stuff
static u32 Slippi_Thread;
extern char __slippi_stack_addr, __slippi_stack_size;

// File writing stuff
extern u8 wifi_mac_address[6]; // Used to identify replays

// File object
FIL currentFile;
static FIL spoolFile;
static u8 slpWriteBuf[SLP_WRITE_BUF_SIZE] ALIGNED(32);
static u32 slpWriteLen = 0;
static u8 spoolWriteBuf[SPOOL_WRITE_BUF_SIZE] ALIGNED(32);
static u32 spoolWriteLen = 0;
static bool usbDiskFull = false;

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

/* SlippiWriterDiag stage breadcrumbs:
 *   1: SlippiFileWriterInit start (before slippi_ftp_init)
 *   2: SlippiFileWriterInit after thread_continue
 *  10: SlippiHandlerThread start (before initial USB insert check)
 *  11: SlippiHandlerThread after initial mount check
 *  20: while(1) top after mdelay
 *  21: before USBStorage_IsInserted_SlippiThread in loop
 *  22: before f_mount_char(NULL, "usb:", 1) on unplug
 *  23: before f_mount_char(devices[1], "usb:", 1) on mount attempt
 *  30: before SlippiMemoryRead
 *  31: inside SLP_READ_OVERFLOW
 *  40: isNewGame start
 *  41: before f_open_secondary_drive(&currentFile)
 *  42: before f_open_secondary_drive(&spoolFile)
 *  43: before slippi_ftp_start_stream_upload (!dual_spool_this_game)
 *  50: bytesRead==0 before findNewestFtpQueue
 *  51: bytesRead==0 before backlog load/open/start
 *  52: bytesRead==0 before backlog send/finish
 *  60: before f_write(&currentFile)
 *  61: before writeSlpzToSpool
 *  62: before in-game FTP send / dual_spool FTP start+send
 *  70: isGameEnd before finalizing currentFile
 *  71: isGameEnd before finalizing spoolFile & .ftpq
 *  72: isGameEnd before draining/finishing FTP stream
 *  73: isGameEnd before verify / CSV / diag / fallback upload
 */
static SlippiWriterDiag writerDiag;

const SlippiWriterDiag *SlippiFileWriterGetDiag(void)
{
	return &writerDiag;
}

static inline void writerDiagUpdateUsb(bool inserted, bool mounted, bool failedToMount)
{
	writerDiag.usb_inserted = inserted ? 1u : 0u;
	writerDiag.usb_mounted = mounted ? 1u : 0u;
	writerDiag.usb_fs_type = devices[1] ? (u32)devices[1]->fs_type : 0u;
	writerDiag.failed_mount = failedToMount ? 1u : 0u;
}

void SlippiFileWriterInit(bool led)
{
	writerDiag.stage = 1;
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
	writerDiag.thread_id = Slippi_Thread;
	writerDiag.stage = 2;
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

static void generateSlpzFileName(const char *slpPath, char *slpzPath, u32 pathLen)
{
	u32 len = strlen(slpPath);
	u32 dirLen = strlen(SLIPPI_SLPZ_DIR);
	u32 prefixLen = dirLen + 1;
	u32 stemLen;
	if (len <= 12 || strncmp(slpPath, "/Slippi/", 8) != 0 ||
		strcmp(slpPath + len - 4, ".slp") != 0)
	{
		slpzPath[0] = '\0';
		return;
	}

	stemLen = len - 12;
	if (prefixLen + stemLen + 6 > pathLen)
	{
		slpzPath[0] = '\0';
		return;
	}

	memcpy(slpzPath, SLIPPI_SLPZ_DIR, dirLen);
	slpzPath[dirLen] = '/';
	memcpy(slpzPath + prefixLen, slpPath + 8, stemLen);
	memcpy(slpzPath + prefixLen + stemLen, ".slpz", 6);
}

static void generateDiagFileName(const char *slpPath, char *diagPath, u32 pathLen)
{
	u32 len = strlen(slpPath);
	u32 dirLen = strlen(SLIPPI_DIAG_DIR);
	u32 prefixLen = dirLen + 1;
	u32 stemLen;
	if (len <= 12 || strncmp(slpPath, "/Slippi/", 8) != 0 ||
		strcmp(slpPath + len - 4, ".slp") != 0)
	{
		diagPath[0] = '\0';
		return;
	}

	stemLen = len - 12;
	if (prefixLen + stemLen + 11 > pathLen)
	{
		diagPath[0] = '\0';
		return;
	}

	memcpy(diagPath, SLIPPI_DIAG_DIR, dirLen);
	diagPath[dirLen] = '/';
	memcpy(diagPath + prefixLen, slpPath + 8, stemLen);
	memcpy(diagPath + prefixLen + stemLen, ".diag.json", 11);
}

static int writeDiagnosticsToSecondaryDrive(const char *slpPath, const SlippiLagSummary *lagSummary)
{
	static FIL diagFile;
	char diagPath[64];
	const char *jsonBuf = NULL;
	int len;
	UINT written = 0;

	generateDiagFileName(slpPath, diagPath, sizeof(diagPath));
	if (diagPath[0] == '\0')
		return -1;
	len = slippi_ftp_build_diagnostics_json(lagSummary, &jsonBuf);
	if (len <= 0 || !jsonBuf)
		return -1;

	FRESULT result = f_open_secondary_drive(
		&diagFile, diagPath, FA_CREATE_ALWAYS | FA_WRITE);
	if (result == FR_NO_PATH)
	{
		f_mkdir_secondary_drive(SLIPPI_DIAG_DIR);
		result = f_open_secondary_drive(
			&diagFile, diagPath, FA_CREATE_ALWAYS | FA_WRITE);
	}
	if (result != FR_OK)
		return -1;

	result = f_write(&diagFile, jsonBuf, (UINT)len, &written);
	if (result == FR_OK && written < (UINT)len)
		usbDiskFull = true;
	if (result == FR_OK && written == (UINT)len)
		result = f_sync(&diagFile);
	FRESULT closeResult = f_close(&diagFile);
	return result == FR_OK && written == (UINT)len && closeResult == FR_OK ? 0 : -1;
}

static void recordUsbWriteDuration(u32 startTicks)
{
	u32 ms = TicksToMs(read32(HW_TIMER) - startTicks);
	slippi_ftp_diagnostics_t *diag = slippi_ftp_get_diagnostics();
	if (ms > diag->usb_max_write_ms)
		diag->usb_max_write_ms = ms;
}

static int writeSlpRaw(FIL *file, const u8 *data, u32 len)
{
	UINT wrote = 0;
	u32 writeStart = read32(HW_TIMER);
	SlippiLagUsbBegin();
	FRESULT res = f_write(file, data, len, &wrote);
	SlippiLagUsbEnd();
	recordUsbWriteDuration(writeStart);
	if (replaysLED && res == FR_OK && wrote > 0)
		flashLED();
	if (res != FR_OK || wrote != len)
	{
		if (res == FR_OK && wrote < len)
			usbDiskFull = true;
		return -1;
	}
	return 0;
}

static int flushSlpBuffer(FIL *file)
{
	if (slpWriteLen == 0)
		return 0;
	if (writeSlpRaw(file, slpWriteBuf, slpWriteLen) < 0)
		return -1;
	slpWriteLen = 0;
	return 0;
}

static int writeSlpBuffered(FIL *file, const u8 *data, u32 len, u32 *consumed)
{
	u32 done = 0;
	while (done < len)
	{
		if (slpWriteLen == SLP_WRITE_BUF_SIZE)
		{
			if (flushSlpBuffer(file) < 0)
			{
				if (consumed)
					*consumed = done;
				return -1;
			}
		}
		u32 space = SLP_WRITE_BUF_SIZE - slpWriteLen;
		u32 rem = len - done;
		u32 take = rem < space ? rem : space;
		memcpy(slpWriteBuf + slpWriteLen, data + done, take);
		slpWriteLen += take;
		done += take;
		if (slpWriteLen == SLP_WRITE_BUF_SIZE)
		{
			if (flushSlpBuffer(file) < 0)
			{
				if (consumed)
					*consumed = done;
				return -1;
			}
		}
	}
	if (consumed)
		*consumed = done;
	return 0;
}

static int flushSpoolBuffer(void)
{
	if (spoolWriteLen == 0)
		return 0;
	UINT wrote = 0;
	u32 writeStart = read32(HW_TIMER);
	SlippiLagUsbBegin();
	FRESULT res = f_write(&spoolFile, spoolWriteBuf, spoolWriteLen, &wrote);
	SlippiLagUsbEnd();
	recordUsbWriteDuration(writeStart);
	if (res != FR_OK || wrote != spoolWriteLen)
	{
		if (res == FR_OK && wrote < spoolWriteLen)
			usbDiskFull = true;
		return -1;
	}
	spoolWriteLen = 0;
	return 0;
}

static int spoolFileSink(const u8 *data, u32 len)
{
	while (len > 0)
	{
		if (spoolWriteLen == SPOOL_WRITE_BUF_SIZE)
		{
			if (flushSpoolBuffer() < 0)
				return -1;
		}
		u32 space = SPOOL_WRITE_BUF_SIZE - spoolWriteLen;
		u32 take = len < space ? len : space;
		memcpy(spoolWriteBuf + spoolWriteLen, data, take);
		spoolWriteLen += take;
		data += take;
		len -= take;
		if (spoolWriteLen == SPOOL_WRITE_BUF_SIZE)
		{
			if (flushSpoolBuffer() < 0)
				return -1;
		}
	}
	return 0;
}

static int writeSlpzToSpool(const u8 *data, u32 len, bool syncFile)
{
	SlippiLagCompBegin();
	int compRes = slpz_write(data, len, spoolFileSink);
	SlippiLagCompEnd();
	if (compRes < 0)
		return -1;
	if (!syncFile)
		return 0;
	if (flushSpoolBuffer() < 0)
		return -1;
	u32 syncStart = read32(HW_TIMER);
	SlippiLagUsbBegin();
	FRESULT syncRes = f_sync(&spoolFile);
	SlippiLagUsbEnd();
	recordUsbWriteDuration(syncStart);
	return syncRes == FR_OK ? 0 : -1;
}

static int copyString(char *destination, u32 capacity, const char *source)
{
	u32 length = strlen(source);
	if (length >= capacity)
		return -1;
	memcpy(destination, source, length + 1);
	return 0;
}

static int sendSlpzFileAvailable(FIL *file, u32 *sentOffset, u32 byteLimit, u32 yieldBudgetMs, bool abortOnGameStart, bool *outWouldBlock)
{
	static u8 buffer[FTP_SPOOL_READ_BUF_SIZE] ALIGNED(32);
	FSIZE_t restorePos = f_tell(file);
	FSIZE_t fileSize = f_size(file);
	UINT readBytes = 0;
	int sendFailed = 0;
	bool yielded = false;
	u32 bytesSent = 0;
	u32 passStart = read32(HW_TIMER);

	if (outWouldBlock)
		*outWouldBlock = false;
	if (*sentOffset > fileSize)
	{
		slippi_ftp_diagnostics_t *diag = slippi_ftp_get_diagnostics();
		if (!diag->abort_reason)
			diag->abort_reason = SLIPPI_FTP_ABORT_FREAD_ERR;
		return -1;
	}
	if (f_lseek(file, *sentOffset) != FR_OK)
	{
		slippi_ftp_diagnostics_t *diag = slippi_ftp_get_diagnostics();
		if (!diag->abort_reason)
			diag->abort_reason = SLIPPI_FTP_ABORT_FREAD_ERR;
		return -1;
	}

	while (*sentOffset < fileSize && bytesSent < byteLimit && !sendFailed && !yielded)
	{
		if (abortOnGameStart && gameState.inGame)
		{
			slippi_ftp_diagnostics_t *diag = slippi_ftp_get_diagnostics();
			if (!diag->abort_reason)
				diag->abort_reason = SLIPPI_FTP_ABORT_DEADLINE_GAME;
			sendFailed = 1;
			break;
		}
		if (yieldBudgetMs > 0 && bytesSent > 0 &&
		    TicksToMs(read32(HW_TIMER) - passStart) >= yieldBudgetMs)
		{
			yielded = true;
			break;
		}
		u32 remaining = fileSize - *sentOffset;
		u32 allowance = byteLimit - bytesSent;
		UINT request = remaining > sizeof(buffer) ? sizeof(buffer) : (UINT)remaining;
		if (request > allowance)
			request = allowance;
		if (f_read(file, buffer, request, &readBytes) != FR_OK || readBytes == 0)
		{
			slippi_ftp_diagnostics_t *diag = slippi_ftp_get_diagnostics();
			if (!diag->abort_reason)
				diag->abort_reason = SLIPPI_FTP_ABORT_FREAD_ERR;
			sendFailed = 1;
			break;
		}
		u32 pos = 0;
		while (pos < readBytes)
		{
			if (abortOnGameStart && gameState.inGame)
			{
				slippi_ftp_diagnostics_t *diag = slippi_ftp_get_diagnostics();
				if (!diag->abort_reason)
					diag->abort_reason = SLIPPI_FTP_ABORT_DEADLINE_GAME;
				sendFailed = 1;
				break;
			}
			if (yieldBudgetMs > 0 && bytesSent > 0 &&
			    TicksToMs(read32(HW_TIMER) - passStart) >= yieldBudgetMs)
			{
				yielded = true;
				break;
			}
			u32 slice = readBytes - pos;
			if (slice > FTP_SPOOL_SEND_SLICE)
				slice = FTP_SPOOL_SEND_SLICE;
			if (yieldBudgetMs > 0)
			{
				u32 actualSent = 0;
				if (slippi_ftp_try_send_spooled(buffer + pos, slice, &actualSent) != SLIPPI_FTP_SUCCESS)
				{
					sendFailed = 1;
					break;
				}
				pos += actualSent;
				*sentOffset += actualSent;
				bytesSent += actualSent;
				if (actualSent < slice)
				{
					yielded = true;
					if (outWouldBlock)
						*outWouldBlock = true;
					break;
				}
			}
			else
			{
				if (slippi_ftp_stream_encoded_data(buffer + pos, slice) != SLIPPI_FTP_SUCCESS)
				{
					sendFailed = 1;
					break;
				}
				pos += slice;
				*sentOffset += slice;
				bytesSent += slice;
			}
		}
	}

	FRESULT restoreResult = f_lseek(file, restorePos);
	if (restoreResult != FR_OK)
	{
		slippi_ftp_diagnostics_t *diag = slippi_ftp_get_diagnostics();
		if (!diag->abort_reason)
			diag->abort_reason = SLIPPI_FTP_ABORT_FREAD_ERR;
	}
	return restoreResult == FR_OK && !sendFailed ? 0 : -1;
}

#define FTP_QUEUE_PATH_MAX 64

typedef struct
{
	char local_path[FTP_QUEUE_PATH_MAX];
	char remote_path[256];
	u32 offset;
	u32 complete;
	u32 attempts;
} SlippiFtpQueueRecord;

static int buildFtpQueuePath(const char *slpzPath, char *queuePath, u32 pathLen)
{
	u32 len = strlen(slpzPath);
	u32 slpzPrefixLen = sizeof(SLIPPI_SLPZ_DIR "/") - 1;
	u32 ftpqPrefixLen = sizeof(SLIPPI_FTPQ_DIR "/") - 1;
	u32 stemLen;
	if (len <= slpzPrefixLen + 5 ||
		strncmp(slpzPath, SLIPPI_SLPZ_DIR "/", slpzPrefixLen) != 0 ||
		strcmp(slpzPath + len - 5, ".slpz") != 0)
		return -1;
	stemLen = len - slpzPrefixLen - 5;
	if (ftpqPrefixLen + stemLen + 6 > pathLen)
		return -1;
	memcpy(queuePath, SLIPPI_FTPQ_DIR "/", ftpqPrefixLen);
	memcpy(queuePath + ftpqPrefixLen, slpzPath + slpzPrefixLen, stemLen);
	memcpy(queuePath + ftpqPrefixLen + stemLen, ".ftpq", 6);
	return 0;
}

static int saveFtpQueueRecord(const char *queuePath, const SlippiFtpQueueRecord *record)
{
	static FIL queueFile;
	UINT written = 0;
	FRESULT result = f_open_secondary_drive(
		&queueFile, queuePath, FA_CREATE_ALWAYS | FA_WRITE);
	if (result == FR_NO_PATH)
	{
		f_mkdir_secondary_drive(SLIPPI_FTPQ_DIR);
		result = f_open_secondary_drive(
			&queueFile, queuePath, FA_CREATE_ALWAYS | FA_WRITE);
	}
	if (result != FR_OK)
		return -1;
	result = f_write(&queueFile, record, sizeof(*record), &written);
	if (result == FR_OK && written < sizeof(*record))
		usbDiskFull = true;
	if (result == FR_OK && written == sizeof(*record))
		result = f_sync(&queueFile);
	FRESULT closeResult = f_close(&queueFile);
	return result == FR_OK && written == sizeof(*record) && closeResult == FR_OK ? 0 : -1;
}

static int loadFtpQueueRecord(const char *queuePath, SlippiFtpQueueRecord *record)
{
	static FIL queueFile;
	UINT read = 0;
	memset(record, 0, sizeof(*record));
	FRESULT result = f_open_secondary_drive(&queueFile, queuePath, FA_READ);
	if (result != FR_OK)
		return -1;
	result = f_read(&queueFile, record, sizeof(*record), &read);
	FRESULT closeResult = f_close(&queueFile);
	if (result != FR_OK || closeResult != FR_OK ||
		(read != sizeof(*record) && read != sizeof(*record) - sizeof(u32)) ||
		record->local_path[sizeof(record->local_path) - 1] != '\0' ||
		record->remote_path[sizeof(record->remote_path) - 1] != '\0' ||
		strncmp(record->local_path, SLIPPI_SLPZ_DIR "/", sizeof(SLIPPI_SLPZ_DIR "/") - 1) != 0 ||
		record->remote_path[0] == '\0' || record->complete > 1)
		return -1;
	return 0;
}

static int removeFtpQueueRecord(const char *queuePath)
{
	WCHAR widePath[FTP_QUEUE_PATH_MAX];
	u32 i;
	u32 len = strlen(queuePath);
	const char *drivePrefix = ConfigGetUseUSB() ? "sd:" : "usb:";
	u32 prefixLen = strlen(drivePrefix);
	if (prefixLen + len >= sizeof(widePath) / sizeof(widePath[0]))
		return -1;
	for (i = 0; i < prefixLen; i++)
		widePath[i] = (WCHAR)drivePrefix[i];
	for (i = 0; i <= len; i++)
		widePath[prefixLen + i] = (WCHAR)queuePath[i];
	return f_unlink(widePath) == FR_OK ? 0 : -1;
}

static int findNewestFtpQueue(char *queuePath, u32 pathLen, u32 *outCount)
{
	static DIR directory;
	static FILINFO info;
	static SlippiFtpQueueRecord record;
	char newest[FTP_QUEUE_PATH_MAX];
	char candidate[FTP_QUEUE_PATH_MAX];
	u32 bestAttempts = 0xFFFFFFFFu;
	u32 count = 0;
	const char *directoryPath = ConfigGetUseUSB() ? "sd:" SLIPPI_FTPQ_DIR : "usb:" SLIPPI_FTPQ_DIR;
	if (outCount)
		*outCount = 0;
	newest[0] = '\0';
	if (f_opendir_char(&directory, directoryPath) != FR_OK)
		return 0;

	while (f_readdir(&directory, &info) == FR_OK && info.fname[0])
	{
		char filename[FTP_QUEUE_PATH_MAX];
		u32 len = 0;
		while (info.fname[len] && len < sizeof(filename) - 1)
		{
			if (info.fname[len] > 0x7F)
			{
				len = 0;
				break;
			}
			filename[len] = (char)info.fname[len];
			len++;
		}
		if (!len || info.fname[len] != 0)
			continue;
		filename[len] = '\0';
		if (len <= 5 || strcmp(filename + len - 5, ".ftpq") != 0)
			continue;
		if (sizeof(SLIPPI_FTPQ_DIR "/") - 1 + len >= sizeof(candidate))
			continue;
		_sprintf(candidate, SLIPPI_FTPQ_DIR "/%s", filename);
		if (loadFtpQueueRecord(candidate, &record) < 0 || !record.complete)
			continue;
		count++;
		if (queuePath && (newest[0] == '\0' || record.attempts < bestAttempts ||
		    (record.attempts == bestAttempts && strcmp(filename, newest) > 0)))
		{
			bestAttempts = record.attempts;
			memcpy(newest, filename, len + 1);
		}
	}
	f_closedir(&directory);

	if (outCount)
		*outCount = count;
	if (!queuePath || newest[0] == '\0' ||
	    sizeof(SLIPPI_FTPQ_DIR "/") - 1 + strlen(newest) >= pathLen)
		return 0;
	_sprintf(queuePath, SLIPPI_FTPQ_DIR "/%s", newest);
	return 1;
}

void writeHeader(FIL *file)
{
	u8 header[] = {'{', 'U', 3, 'r', 'a', 'w', '[', '$', 'U', '#', 'l', 0, 0, 0, 0};

	slpWriteLen = 0;
	writeSlpBuffered(file, header, sizeof(header), NULL);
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

static bool completeFileWithFooter(FIL *file, const u8 *footer, u32 writePos, u32 writtenByteCount)
{
	UINT wrote = 0;
	if (writeSlpBuffered(file, footer, writePos, NULL) < 0)
		return false;
	if (flushSlpBuffer(file) < 0)
		return false;
	if (f_lseek(file, 11) != FR_OK)
		return false;
	wrote = 0;
	if (f_write(file, &writtenByteCount, 4, &wrote) != FR_OK || wrote != 4)
		return false;
	return f_sync(file) == FR_OK;
}

static u32 SlippiHandlerThread(void *arg)
{
	dbgprintf("Slippi Thread ID: %d\r\n", thread_get_id());

	static SlpGameReader reader;
	static u8 readBuf[READ_BUF_SIZE];
	static u64 memReadPos = 0;

	u32 writtenByteCount = 0;
	bool ftp_streaming_this_game = false;
	bool dual_spool_this_game = false;
	char ftp_remote_path[256];
	char spoolFileName[64];
	char ftpQueuePath[FTP_QUEUE_PATH_MAX];
	u32 spoolSentOffset = 0;
	u32 ftpStartAttemptTimer = 0;
	u32 ftpSendBackoffTimer = 0;
	u32 backlogRetryTimer = 0;
	u32 lastSlpSyncTimer = read32(HW_TIMER);
	u32 lastSpoolSyncTimer = lastSlpSyncTimer;
	bool spoolSyncArmed = false;
	bool spoolFinalized = false;
	bool spoolHealthy = false;
	static SlippiFtpQueueRecord currentQueueRecord;
	bool currentQueueAvailable = false;
	static FIL backlogFile;
	static SlippiFtpQueueRecord backlogRecord;
	char backlogQueuePath[FTP_QUEUE_PATH_MAX];
	u32 backlogSentOffset = 0;
	bool backlogActive = false;
	ftp_remote_path[0] = '\0';
	spoolFileName[0] = '\0';
	ftpQueuePath[0] = '\0';
	backlogQueuePath[0] = '\0';
	driveTimer = read32(HW_TIMER);
	driveTimerSet = false;

	bool hasFile = false;
	bool hasSpoolFile = false;
	bool storage_enabled = ConfigGetConfig(NIN_CFG_SLIPPI_REPLAYS) != 0;
	const bool use_usb = ConfigGetUseUSB() != 1;
#if SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_CONTROL
	bool ftp_enabled = false;
#else
	bool ftp_enabled = (slippi_settings && ConfigGetConfig(NIN_CFG_SLIPPI_FTP) && ConfigGetConfig(NIN_CFG_NETWORK));
#endif
	writerDiag.storage_en = storage_enabled ? 1u : 0u;
	writerDiag.use_usb = use_usb ? 1u : 0u;
	writerDiag.stage = 10;
	bool usb_inserted_init = (storage_enabled && use_usb) ? USBStorage_IsInserted_SlippiThread() : false;
	bool mounted = storage_enabled && (use_usb ? (usb_inserted_init && devices[1] != NULL && devices[1]->fs_type != 0) : true);
	bool failedToMount = storage_enabled && use_usb && usb_inserted_init && !mounted;
	bool backlogMayExist = mounted;
	usbDiskFull = false;
	writerDiagUpdateUsb(usb_inserted_init, mounted, failedToMount);
	writerDiag.stage = 11;
	u32 cycle_delay_ms = THREAD_CYCLE_TIME_MS;

	while (1)
	{
		// Cycle time, look at const definition for more info. FTP catch-up uses 1 ms;
		// heavy USB backlogs use 10 ms to drain faster without starving disc reads.
		mdelay(cycle_delay_ms);
		cycle_delay_ms = THREAD_CYCLE_TIME_MS;
		writerDiag.loops++;
		writerDiag.stage = 20;

		if (gameState.inGame && backlogActive)
		{
			slippi_ftp_cancel_stream_upload();
			f_close(&backlogFile);
			backlogRecord.offset = backlogSentOffset;
			saveFtpQueueRecord(backlogQueuePath, &backlogRecord);
			backlogActive = false;
			backlogMayExist = true;
		}

		bool usb_ready = storage_enabled;
		if (storage_enabled && use_usb)
		{
			writerDiag.stage = 21;
			bool usb_inserted = USBStorage_IsInserted_SlippiThread();
			if (!usb_inserted)
			{
				if (backlogActive)
				{
					slippi_ftp_cancel_stream_upload();
					f_close(&backlogFile);
					backlogActive = false;
				}
				if (dual_spool_this_game && ftp_streaming_this_game)
				{
					slippi_ftp_cancel_stream_upload();
					ftp_streaming_this_game = false;
				}
				dual_spool_this_game = false;
				spoolHealthy = false;
				spoolFinalized = false;
				currentQueueAvailable = false;
				ftpSendBackoffTimer = 0;

				if (mounted)
				{
					writerDiag.stage = 22;
					f_mount_char(NULL, "usb:", 1);
				}

				failedToMount = false;
				hasFile = false;
				hasSpoolFile = false;
				slpWriteLen = 0;
				spoolWriteLen = 0;
				usbDiskFull = false;
				mounted = false;
				usb_ready = false;
				backlogMayExist = false;
			}
			else if (!mounted && !failedToMount)
			{
				writerDiag.stage = 23;
				FRESULT mountRes = (devices[1] != NULL)
					? f_mount_char(devices[1], "usb:", 1)
					: FR_INVALID_OBJECT;
				writerDiag.last_mount_err = (u32)mountRes;
				if (mountRes == FR_OK && devices[1]->fs_type != 0)
				{
					// Ignore pre-mount buffer bytes only when no live FTP stream is active.
					if (!ftp_streaming_this_game)
						memReadPos = SlippiRestoreReadPos();

					mounted = true;
					backlogMayExist = true;
					usbDiskFull = false;
				}
				else
				{
					failedToMount = true;
				}
				usb_ready = mounted;
			}
			else
			{
				if (mounted && (devices[1] == NULL || devices[1]->fs_type == 0))
					mounted = false;
				usb_ready = mounted;
			}
			writerDiagUpdateUsb(usb_inserted, mounted, failedToMount);
		}
		else if (!use_usb)
		{
			writerDiag.usb_mounted = mounted ? 1u : 0u;
		}

		// Read from memory and write to file or FTP
		u64 backlog = SlippiRestoreReadPos() - memReadPos;
		slippi_ftp_diagnostics_t* diagnostic = slippi_ftp_get_diagnostics();
		if (backlog > diagnostic->max_backlog)
			diagnostic->max_backlog = backlog > 0xFFFFFFFF ? 0xFFFFFFFF : (u32)backlog;
		writerDiag.stage = 30;
		SlpMemError err = SlippiMemoryRead(&reader, readBuf, READ_BUF_SIZE, memReadPos);
		if (err)
		{
			if (err == SLP_READ_OVERFLOW)
			{
				writerDiag.stage = 31;
				diagnostic->cancel_reason = 3;
				diagnostic->abort_reason = SLIPPI_FTP_ABORT_RING_OVERFLOW;
				memReadPos = SlippiRestoreReadPos();

				// Game data was lost, so the stream can never be a valid replay.
				// Other read errors still return the bytes read so far and are
				// recoverable; cancelling on them would truncate a good stream.
				if (slippi_ftp_is_stream_active()) {
					dbgprintf("SlippiFileWriter: Memory read overflow, cancelling FTP stream upload\r\n");
					slippi_ftp_cancel_stream_upload();
					ftp_streaming_this_game = false;
				}
				if (!gameState.inGame && (hasFile || hasSpoolFile || ftp_remote_path[0] != '\0')) {
					if (hasFile) {
						f_close(&currentFile);
						hasFile = false;
						slpWriteLen = 0;
					}
					if (hasSpoolFile) {
						f_close(&spoolFile);
						hasSpoolFile = false;
						spoolWriteLen = 0;
					}
					if (storage_enabled && (!use_usb || mounted)) {
						if (!usbDiskFull) {
							SlippiLagWriteCsvSecondary();
							if (gameStartTime != 0)
								writeDiagnosticsToSecondaryDrive(generateFileName(false), NULL);
						}
					}
					if (ftp_enabled && ftp_remote_path[0] != '\0')
						slippi_ftp_upload_diagnostics(ftp_remote_path);
					ftp_remote_path[0] = '\0';
					dual_spool_this_game = false;
					spoolFinalized = false;
					spoolHealthy = false;
					currentQueueAvailable = false;
					ftpQueuePath[0] = '\0';
				}
			}

			mdelay(LED_FLASH_TIME_MS + 1000); // we always want LED visibly off if this happens

			// For specific errors, bytes will still be read. Not continueing to deal with those
		}

		if (reader.lastReadResult.isNewGame)
		{
			writerDiag.stage = 40;
			if (backlogActive)
			{
				slippi_ftp_cancel_stream_upload();
				f_close(&backlogFile);
				backlogRecord.offset = backlogSentOffset;
				saveFtpQueueRecord(backlogQueuePath, &backlogRecord);
				backlogActive = false;
			}
			if (hasFile)
			{
				f_close(&currentFile);
				hasFile = false;
			}
			if (hasSpoolFile)
			{
				f_close(&spoolFile);
				hasSpoolFile = false;
			}
			slippi_ftp_reset_diagnostics();
			gameStartTime = GetCurrentTime();
			bool storage_writable = storage_enabled && usb_ready && !usbDiskFull;
			diagnostic->usb_ready = storage_writable ? 1 : 0;
			diagnostic->rtc_epoch_suspect = (gameStartTime < 1577836800u) ? 1 : 0;
			char *fileName = generateFileName(true);
#if SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_UNCOMPRESSED
			dual_spool_this_game = false;
#else
			dual_spool_this_game = storage_writable && ftp_enabled;
#endif
			spoolFileName[0] = '\0';
			hasFile = false;
			hasSpoolFile = false;
			slpWriteLen = 0;
			spoolWriteLen = 0;
			writtenByteCount = 0;
			ftp_streaming_this_game = false;
			spoolSentOffset = 0;
			ftpStartAttemptTimer = 0;
			ftpSendBackoffTimer = 0;
			spoolFinalized = false;
			spoolHealthy = false;
			ftp_remote_path[0] = '\0';
			ftpQueuePath[0] = '\0';
			currentQueueAvailable = false;

			if (storage_writable)
			{
				// Create folder if it doesn't exist yet
				f_mkdir_secondary_drive("/Slippi");

				dbgprintf("Creating File...\r\n");
				// Maybe can remove FA_READ since network thread doesn't share &currentFile
				writerDiag.stage = 41;
				FRESULT fileOpenResult = f_open_secondary_drive(&currentFile, fileName, FA_CREATE_ALWAYS | FA_WRITE | FA_READ);
				if (fileOpenResult != FR_OK)
				{
					writerDiag.last_open_err = (u32)fileOpenResult;
					dbgprintf("Slippi: failed to open file: %s, errno: %d\r\n", fileName, fileOpenResult);
				}
				else
				{
					if (replaysLED)
						flashLED();

					hasFile = true;
					writeHeader(&currentFile);
				}

				if (dual_spool_this_game)
				{
					generateSlpzFileName(fileName, spoolFileName, sizeof(spoolFileName));
					if (spoolFileName[0] == '\0')
					{
						dbgprintf("Slippi: failed to build spool path for: %s\r\n", fileName);
						dual_spool_this_game = false;
						hasSpoolFile = false;
						spoolHealthy = false;
					}
					else
					{
						f_mkdir_secondary_drive(SLIPPI_SLPZ_DIR);
						writerDiag.stage = 42;
						FRESULT spoolOpenResult = f_open_secondary_drive(&spoolFile, spoolFileName, FA_CREATE_ALWAYS | FA_WRITE | FA_READ);
						if (spoolOpenResult != FR_OK)
						{
							writerDiag.last_open_err = (u32)spoolOpenResult;
							dbgprintf("Slippi: failed to open spool file: %s, errno: %d\r\n", spoolFileName, spoolOpenResult);
							dual_spool_this_game = false;
							hasSpoolFile = false;
							spoolHealthy = false;
						}
						else
						{
							if (replaysLED)
								flashLED();
							hasSpoolFile = true;
							spoolHealthy = true;
							spoolWriteLen = 0;
							slpz_reset();
							u8 header[] = {'{', 'U', 3, 'r', 'a', 'w', '[', '$', 'U', '#', 'l', 0, 0, 0, 0};
							if (writeSlpzToSpool(header, sizeof(header), false) < 0)
							{
								dbgprintf("SlippiFileWriter: Failed to spool compressed replay header\r\n");
								spoolHealthy = false;
							}
						}
					}
				}
				lastSlpSyncTimer = read32(HW_TIMER);
				lastSpoolSyncTimer = lastSlpSyncTimer;
				spoolSyncArmed = false;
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

				if (dual_spool_this_game && hasSpoolFile && spoolHealthy &&
					buildFtpQueuePath(spoolFileName, ftpQueuePath, sizeof(ftpQueuePath)) == 0)
				{
					memset(&currentQueueRecord, 0, sizeof(currentQueueRecord));
					if (copyString(currentQueueRecord.local_path,
							sizeof(currentQueueRecord.local_path), spoolFileName) == 0 &&
						copyString(currentQueueRecord.remote_path,
							sizeof(currentQueueRecord.remote_path), ftp_remote_path) == 0)
						currentQueueAvailable = saveFtpQueueRecord(
							ftpQueuePath, &currentQueueRecord) == 0;
					if (!currentQueueAvailable)
						dbgprintf("SlippiFileWriter: Failed to create FTP backlog marker\r\n");
				}

				if (usbDiskFull)
				{
					dbgprintf("SlippiFileWriter: Secondary drive full at match start; falling back to direct FTP stream\r\n");
					if (hasFile) {
						f_close(&currentFile);
						hasFile = false;
						slpWriteLen = 0;
					}
					if (hasSpoolFile) {
						f_close(&spoolFile);
						hasSpoolFile = false;
						spoolWriteLen = 0;
					}
					if (ftpQueuePath[0] != '\0')
						removeFtpQueueRecord(ftpQueuePath);
					dual_spool_this_game = false;
					spoolHealthy = false;
					currentQueueAvailable = false;
					diagnostic->usb_ready = 0;
				}

				// In dual mode, finish the disk write before doing network setup.
				// FTP catches up from the durable spool below when the RAM ring is
				// below its half-full threshold.
				if (!dual_spool_this_game)
				{
					writerDiag.stage = 43;
					int stream_result = slippi_ftp_start_stream_upload(fileName, remote_path);
					diagnostic->start_result = stream_result;
					if (stream_result == SLIPPI_FTP_SUCCESS)
					{
						ftp_streaming_this_game = true;
						dbgprintf("SlippiFileWriter: FTP stream upload started successfully\r\n");
						// Stream the header that would have been written to file.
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
		}

		if (reader.lastReadResult.bytesRead == 0)
		{
			u32 retryCooldownMs = (backlogRecord.attempts >= 3) ? 30000 : 5000;
			if (storage_enabled && usb_ready && !gameState.inGame && !dual_spool_this_game &&
				!ftp_streaming_this_game && ftp_enabled && !backlogActive &&
				backlogMayExist && NetIsReady() &&
				(!backlogRetryTimer || TicksToMs(read32(HW_TIMER) - backlogRetryTimer) >= retryCooldownMs))
			{
				writerDiag.stage = 50;
				if (!findNewestFtpQueue(backlogQueuePath, sizeof(backlogQueuePath), NULL))
				{
					backlogMayExist = false;
					backlogRetryTimer = 0;
					backlogRecord.attempts = 0;
				}
				else
				{
					writerDiag.stage = 51;
					if (loadFtpQueueRecord(backlogQueuePath, &backlogRecord) == 0)
					{
						FRESULT openResult = f_open_secondary_drive(
							&backlogFile, backlogRecord.local_path, FA_READ);
						if (openResult == FR_OK)
						{
							slippi_ftp_set_spooled_deadline(0, 0, true);
							int startResult = slippi_ftp_start_spooled_upload(
								backlogRecord.local_path, backlogRecord.remote_path, false,
								(u32)f_size(&backlogFile));
							slippi_ftp_clear_spooled_deadline();
							if (startResult == SLIPPI_FTP_SUCCESS)
							{
								backlogSentOffset = slippi_ftp_get_resume_offset();
								if (backlogSentOffset <= f_size(&backlogFile))
									backlogActive = true;
								else
								{
									slippi_ftp_cancel_stream_upload();
									backlogRecord.attempts++;
									saveFtpQueueRecord(backlogQueuePath, &backlogRecord);
									backlogRetryTimer = read32(HW_TIMER);
								}
							}
							else
							{
								if (startResult != SLIPPI_FTP_CONNECT_FAIL &&
								    startResult != SLIPPI_FTP_AUTH_FAIL)
								{
									backlogRecord.attempts++;
									saveFtpQueueRecord(backlogQueuePath, &backlogRecord);
								}
								backlogRetryTimer = read32(HW_TIMER);
							}
							if (!backlogActive)
								f_close(&backlogFile);
						}
						else if (openResult == FR_NO_FILE || openResult == FR_NO_PATH)
						{
							dbgprintf("SlippiFileWriter: Removing orphaned FTP queue marker %s (%d)\r\n",
								backlogQueuePath, openResult);
							removeFtpQueueRecord(backlogQueuePath);
							backlogRecord.attempts = 0;
							backlogRetryTimer = 0;
						}
						else
						{
							backlogRecord.attempts++;
							saveFtpQueueRecord(backlogQueuePath, &backlogRecord);
							backlogRetryTimer = read32(HW_TIMER);
						}
					}
				}
			}

			if (backlogActive)
			{
				writerDiag.stage = 52;
				slippi_ftp_set_spooled_deadline(0, 0, true);
				int sendResult = sendSlpzFileAvailable(
					&backlogFile, &backlogSentOffset, FTP_IDLE_SPOOL_SEND_LIMIT, 0, true, NULL);
				slippi_ftp_clear_spooled_deadline();
				if (sendResult < 0)
				{
					slippi_ftp_cancel_stream_upload();
					f_close(&backlogFile);
					backlogRecord.offset = backlogSentOffset;
					saveFtpQueueRecord(backlogQueuePath, &backlogRecord);
					backlogActive = false;
					backlogMayExist = true;
					backlogRetryTimer = read32(HW_TIMER);
				}
				else if (backlogSentOffset == f_size(&backlogFile))
				{
					int finishResult = slippi_ftp_finish_stream_upload();
					f_close(&backlogFile);
					if (finishResult == SLIPPI_FTP_SUCCESS)
					{
						removeFtpQueueRecord(backlogQueuePath);
						backlogRecord.attempts = 0;
						backlogRetryTimer = 0;
					}
					else
					{
						if (finishResult != SLIPPI_FTP_CONNECT_FAIL)
							backlogRecord.attempts++;
						backlogRecord.offset = backlogSentOffset;
						saveFtpQueueRecord(backlogQueuePath, &backlogRecord);
						backlogMayExist = true;
						backlogRetryTimer = read32(HW_TIMER);
					}
					backlogActive = false;
				}
				else
				{
					cycle_delay_ms = 10;
				}
			}
			if (replaysLED)
				flashLED();
			continue;
		}

		// dbgprintf("Bytes read: %d\r\n", reader.lastReadResult.bytesRead);

		UINT wrote = reader.lastReadResult.bytesRead;
		if (storage_enabled && (!use_usb || mounted))
		{
			if (!hasFile && !hasSpoolFile && !ftp_streaming_this_game)
			{
				// we can reach this state if the user inserts a usb device during a game.
				// skip over and don't write anything until we see the start of a new game
				if (replaysLED)
					flashLED();
				memReadPos += wrote;
				continue;
			}

			bool doSlpSync = false;
			bool doSpoolSync = false;
			u32 nowTicks = read32(HW_TIMER);
			if (hasFile && TicksToMs(nowTicks - lastSlpSyncTimer) >= USB_SYNC_INTERVAL_MS)
				doSlpSync = true;
			else if (hasSpoolFile && dual_spool_this_game && spoolHealthy &&
			         TicksToMs(nowTicks - lastSpoolSyncTimer) >= (spoolSyncArmed ? (USB_SYNC_INTERVAL_MS / 2) : USB_SYNC_INTERVAL_MS))
				doSpoolSync = true;

			if (hasFile)
			{
				writerDiag.stage = 60;
				u32 slpConsumed = 0;
				if (writeSlpBuffered(&currentFile, readBuf, wrote, &slpConsumed) < 0)
				{
					if (!dual_spool_this_game && !ftp_streaming_this_game)
					{
						wrote = slpConsumed;
						if (wrote == 0)
							continue;
					}
					else
					{
						dbgprintf("SlippiFileWriter: Failed to write uncompressed replay (%u/%u)\r\n",
							slpConsumed, wrote);
						f_close(&currentFile);
						hasFile = false;
						slpWriteLen = 0;
					}
				}
				else if (doSlpSync)
				{
					u32 syncStart = read32(HW_TIMER);
					SlippiLagUsbBegin();
					f_sync(&currentFile);
					SlippiLagUsbEnd();
					recordUsbWriteDuration(syncStart);
					lastSlpSyncTimer = read32(HW_TIMER);
					if (!spoolSyncArmed)
					{
						spoolSyncArmed = true;
						lastSpoolSyncTimer = lastSlpSyncTimer;
					}
				}
			}

			if (hasSpoolFile && dual_spool_this_game && spoolHealthy)
			{
				writerDiag.stage = 61;
				if (writeSlpzToSpool(readBuf, wrote, doSpoolSync) < 0)
				{
					dbgprintf("SlippiFileWriter: Failed to write compressed replay spool\r\n");
					spoolHealthy = false;
					if (slippi_ftp_is_stream_active())
						slippi_ftp_cancel_stream_upload();
					ftp_streaming_this_game = false;
					ftpSendBackoffTimer = 0;
				}
				else if (doSpoolSync)
				{
					spoolSyncArmed = false;
					lastSpoolSyncTimer = read32(HW_TIMER);
				}
			}

			if (wrote == 0)
				continue;
		}

		// Stream data to FTP if upload is active
		if (!dual_spool_this_game && ftp_streaming_this_game && slippi_ftp_is_stream_active() && wrote > 0) {
			writerDiag.stage = 62;
			int stream_result = slippi_ftp_stream_data(readBuf, wrote);
			if (stream_result != SLIPPI_FTP_SUCCESS) {
				dbgprintf("SlippiFileWriter: FTP stream data failed, cancelling upload; will retry as full-file upload at game end\r\n");
				slippi_ftp_cancel_stream_upload();
				// Clearing this re-arms the post-game slippi_ftp_upload_replay_file
				// fallback so a truncated stream is replaced by the complete file.
				ftp_streaming_this_game = false;
			}
		}

		if (dual_spool_this_game && hasSpoolFile && spoolHealthy && ftp_enabled && wrote > 0)
		{
			u64 pending = SlippiRestoreReadPos() - (memReadPos + wrote);
			if (!ftp_streaming_this_game &&
			    pending < FTP_INGAME_START_MAX_PENDING &&
			    (!ftpStartAttemptTimer ||
			     TicksToMs(read32(HW_TIMER) - ftpStartAttemptTimer) >= 5000))
			{
				writerDiag.stage = 62;
				slippi_ftp_set_spooled_deadline(FTP_INGAME_START_BUDGET_MS, memReadPos + wrote, false);
				int stream_result = slippi_ftp_start_spooled_upload(
					spoolFileName, ftp_remote_path, spoolSentOffset == 0,
					(u32)f_size(&spoolFile));
				slippi_ftp_clear_spooled_deadline();
				if (diagnostic->start_result == 1)
					diagnostic->start_result = stream_result;
				if (stream_result == SLIPPI_FTP_SUCCESS)
				{
					ftp_streaming_this_game = true;
					spoolSentOffset = slippi_ftp_get_resume_offset();
					ftpStartAttemptTimer = 0;
					ftpSendBackoffTimer = 0;
				}
				else
					ftpStartAttemptTimer = read32(HW_TIMER);
			}

			if (ftp_streaming_this_game &&
			    pending < FTP_INGAME_FEED_MAX_PENDING &&
			    pending < READ_BUF_SIZE &&
			    (!ftpSendBackoffTimer ||
			     TicksToMs(read32(HW_TIMER) - ftpSendBackoffTimer) >= FTP_INGAME_EAGAIN_BACKOFF_MS))
			{
				bool wouldBlock = false;
				writerDiag.stage = 62;
				int sendResult = sendSlpzFileAvailable(&spoolFile, &spoolSentOffset,
					FTP_SPOOL_SEND_LIMIT, FTP_INGAME_SEND_YIELD_MS, false, &wouldBlock);
				if (sendResult < 0)
				{
					slippi_ftp_cancel_stream_upload();
					ftp_streaming_this_game = false;
					ftpStartAttemptTimer = read32(HW_TIMER);
					ftpSendBackoffTimer = 0;
					if (currentQueueAvailable)
					{
						currentQueueRecord.offset = spoolSentOffset;
						if (saveFtpQueueRecord(ftpQueuePath, &currentQueueRecord) < 0)
							dbgprintf("SlippiFileWriter: Failed to update FTP backlog offset\r\n");
					}
				}
				else
				{
					ftpSendBackoffTimer = wouldBlock ? read32(HW_TIMER) : 0;
				}
			}
		}

		// Only increment mem read position when the data is correctly written
		memReadPos += wrote;
		writtenByteCount += wrote;

		u64 remaining_backlog = SlippiRestoreReadPos() - memReadPos;
		if (ftp_streaming_this_game && !hasFile && !hasSpoolFile && remaining_backlog >= READ_BUF_SIZE)
			cycle_delay_ms = FTP_CATCHUP_CYCLE_TIME_MS;
		else if ((hasFile || hasSpoolFile) && remaining_backlog >= READ_BUF_SIZE)
			cycle_delay_ms = FTP_CATCHUP_CYCLE_TIME_MS;
		else if (dual_spool_this_game && hasSpoolFile && spoolHealthy && ftp_streaming_this_game &&
		         !ftpSendBackoffTimer && f_size(&spoolFile) > spoolSentOffset &&
		         (f_size(&spoolFile) - spoolSentOffset) >= FTP_SPOOL_SEND_LIMIT)
			cycle_delay_ms = 10;

		if (reader.lastReadResult.isGameEnd) 
		{
			SlippiLagSummary lagSnapshot;
			bool haveLagSnapshot = false;
			const SlippiLagSummary *liveLag = SlippiLagGetSummary();
			if (liveLag)
			{
				lagSnapshot = *liveLag;
				haveLagSnapshot = true;
			}
			const SlippiLagSummary *diagLag = haveLagSnapshot ? &lagSnapshot : NULL;
			bool diagnostics_uploaded = false;
			bool slpFinalized = false;
			diagnostic->game_end_seen = 1;
			diagnostic->local_available = hasFile || hasSpoolFile;
			dbgprintf("SlippiHandlerThread: Game end detected!\r\n");
			if (writtenByteCount > 0) {
				dbgprintf("SlippiHandlerThread: Completing file with %d bytes written\r\n", writtenByteCount);
				
				// Build the footer once so the local .slp and compressed .slpz spool
				// emit byte-identical metadata blocks.
				static u8 footer[FOOTER_BUFFER_LENGTH];
				u32 writePos = buildSlpFooter(&footer[0], &reader);

				// Finalize and close the local .slp before any spool finish or FTP
				// drain/SHUT_WR wait so a quick power-off or USB pull cannot leave it unclosed.
				if (hasFile && storage_enabled && (!use_usb || mounted))
				{
					writerDiag.stage = 70;
					bool footerOk = completeFileWithFooter(&currentFile, footer, writePos, writtenByteCount);
					dbgprintf("SlippiHandlerThread: File synced (%d), about to close\r\n", footerOk ? 1 : 0);

					FRESULT closeResult = f_close(&currentFile);
					hasFile = false;
					slpFinalized = footerOk && (closeResult == FR_OK);
					dbgprintf("SlippiHandlerThread: File close result: %d\r\n", closeResult);
				}

				if (dual_spool_this_game && hasSpoolFile && spoolHealthy)
				{
					writerDiag.stage = 71;
					if (writeSlpzToSpool(footer, writePos, false) < 0 ||
						slpz_finish(spoolFileSink) < 0 ||
						flushSpoolBuffer() < 0 ||
						f_sync(&spoolFile) != FR_OK)
					{
						dbgprintf("SlippiFileWriter: Failed to finalize compressed replay spool\r\n");
						spoolHealthy = false;
					}
					else
					{
						spoolFinalized = true;
						if (currentQueueAvailable)
						{
							currentQueueRecord.complete = 1;
							currentQueueRecord.offset = spoolSentOffset;
							if (saveFtpQueueRecord(ftpQueuePath, &currentQueueRecord) < 0)
								dbgprintf("SlippiFileWriter: Failed to finalize FTP backlog marker\r\n");
						}
					}
				}
				if (dual_spool_this_game && hasSpoolFile && !spoolHealthy && ftp_streaming_this_game)
				{
					slippi_ftp_cancel_stream_upload();
					ftp_streaming_this_game = false;
				}
				if (dual_spool_this_game && hasSpoolFile && !spoolHealthy && currentQueueAvailable)
				{
					removeFtpQueueRecord(ftpQueuePath);
					currentQueueAvailable = false;
				}

				// Stream footer to FTP if upload is active
				if (ftp_streaming_this_game && slippi_ftp_is_stream_active()) {
					writerDiag.stage = 72;
					int footer_result = SLIPPI_FTP_SUCCESS;
					if (dual_spool_this_game)
					{
						if (!spoolFinalized)
							footer_result = SLIPPI_FTP_UPLOAD_FAIL;
						else
						{
							slippi_ftp_set_spooled_deadline(0, 0, true);
							int drain_res = sendSlpzFileAvailable(&spoolFile, &spoolSentOffset,
								0xFFFFFFFFu, 0, true, NULL);
							slippi_ftp_clear_spooled_deadline();
							if (drain_res < 0)
								footer_result = SLIPPI_FTP_UPLOAD_FAIL;
						}
					}
					else
					{
						dbgprintf("SlippiFileWriter: Streaming footer to FTP (%d bytes)\r\n", writePos);
						footer_result = slippi_ftp_stream_data(footer, writePos);
					}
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
						if (currentQueueAvailable)
							removeFtpQueueRecord(ftpQueuePath);
					} else {
						dbgprintf("SlippiFileWriter: FTP stream upload failed to complete (%d); falling back to full-file upload\r\n", stream_result);
						ftp_streaming_this_game = false;
					}
					diagnostic->finish_result = stream_result;
				}
				if (hasSpoolFile && storage_enabled && (!use_usb || mounted))
				{
					f_sync(&spoolFile);
					FRESULT spoolCloseResult = f_close(&spoolFile);
					hasSpoolFile = false;
					dbgprintf("SlippiHandlerThread: Spool file close result: %d\r\n", spoolCloseResult);
				}
				if (storage_enabled && (!use_usb || mounted))
				{
					writerDiag.stage = 73;
					char *fileName = generateFileName(false);
					static FIL testFile;
					if (slpFinalized)
					{
						dbgprintf("SlippiHandlerThread: Verifying file: %s\r\n", fileName);
						FRESULT testResult = f_open_secondary_drive(&testFile, fileName, FA_READ);
						if (testResult == FR_OK) {
							f_close(&testFile);
							dbgprintf("SlippiHandlerThread: File verification successful\r\n");
						} else {
							dbgprintf("SlippiHandlerThread: File verification failed (%d)\r\n", testResult);
						}
					}
					if (spoolFinalized)
					{
						dbgprintf("SlippiHandlerThread: Verifying spool file: %s\r\n", spoolFileName);
						FRESULT testResult = f_open_secondary_drive(&testFile, spoolFileName, FA_READ);
						if (testResult == FR_OK) {
							f_close(&testFile);
							dbgprintf("SlippiHandlerThread: Spool file verification successful\r\n");
						} else {
							dbgprintf("SlippiHandlerThread: Spool file verification failed (%d)\r\n", testResult);
						}
					}

					if (!usbDiskFull)
						SlippiLagWriteCsvSecondary();
					if (haveLagSnapshot && !gameState.inGame && liveLag)
						lagSnapshot.csv_status = liveLag->csv_status;

					diagnostic->slp_ok = slpFinalized ? 1 : 0;
					diagnostic->spool_ok = spoolFinalized ? 1 : 0;
					if (backlogMayExist || (dual_spool_this_game && spoolFinalized &&
						currentQueueAvailable && !ftp_streaming_this_game))
					{
						u32 pendingCount = 0;
						findNewestFtpQueue(NULL, 0, &pendingCount);
						diagnostic->pending_ftpq_count = pendingCount;
					}
					else
					{
						diagnostic->pending_ftpq_count = 0;
					}

					if (!usbDiskFull)
					{
						if (writeDiagnosticsToSecondaryDrive(fileName, diagLag) < 0)
							dbgprintf("SlippiFileWriter: Failed to write local diagnostics %s\r\n", fileName);
					}

					if (ftp_enabled && ftp_remote_path[0] != '\0') {
						slippi_ftp_upload_diagnostics_with_lag(ftp_remote_path, diagLag);
						diagnostics_uploaded = true;
					}

					if (ftp_enabled && !ftp_streaming_this_game && ftp_remote_path[0] != '\0') {
						if (dual_spool_this_game && spoolFinalized && currentQueueAvailable) {
							// Leave the completed .ftpq marker for the inGame-preemptible
							// idle drainer so a slow upload cannot block the next match.
							backlogMayExist = true;
							backlogRetryTimer = 0;
							cycle_delay_ms = 10;
							dbgprintf("SlippiHandlerThread: Deferring completed spool upload to backlog drainer (%s)\r\n", ftp_remote_path);
						} else {
							const char *uploadPath = NULL;
							if (dual_spool_this_game && spoolFinalized)
								uploadPath = spoolFileName;
							else if (!dual_spool_this_game && slpFinalized)
								uploadPath = fileName;
							if (uploadPath) {
								int upload_result = slippi_ftp_upload_replay_file(uploadPath, ftp_remote_path);
								diagnostic->fallback_result = upload_result;
								if (upload_result == SLIPPI_FTP_SUCCESS) {
									dbgprintf("SlippiHandlerThread: Finalized replay uploaded via FTP (%s)\r\n", ftp_remote_path);
								} else {
									dbgprintf("SlippiHandlerThread: Finalized FTP upload failed (%d) for %s\r\n", upload_result, ftp_remote_path);
								}
							}
						}
					}
				}
				if (ftp_enabled && !diagnostics_uploaded && ftp_remote_path[0] != '\0')
				{
					diagnostic->slp_ok = slpFinalized ? 1 : 0;
					diagnostic->spool_ok = spoolFinalized ? 1 : 0;
					diagnostic->pending_ftpq_count = 0;
					slippi_ftp_upload_diagnostics_with_lag(ftp_remote_path, diagLag);
				}
				writtenByteCount = 0;
				hasFile = false;
				hasSpoolFile = false;
				slpWriteLen = 0;
				spoolWriteLen = 0;
				ftp_streaming_this_game = false;
				dual_spool_this_game = false;
				spoolFinalized = false;
				spoolHealthy = false;
				currentQueueAvailable = false;
				ftpQueuePath[0] = '\0';
				
				// Flash LED to indicate completion
				if (replaysLED) {
					flashLED();
				}
			}
		}
	}

	return 0;
}