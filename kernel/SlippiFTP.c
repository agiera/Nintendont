/*
Slippi FTP Client for Nintendont
Full FTP client for uploading replay files
Based on ftpii FTP implementation
*/

#include "SlippiFTP.h"
#include "SlippiCompress.h"
#include "SlippiLag.h"
#include "SlippiFileWriter.h"
#include "Config.h"
#include "SlippiMemory.h"
#include "common.h"
#include "string.h"
#include "syscalls.h"
#include "vsprintf.h"
#include "net.h"
#include "debug.h"
#include "alloc.h"
#include "ff_utf8.h"

extern struct recordingState gameState;

#define FTP_BUFFER_SIZE 1024
#define FTP_CONNECT_TIMEOUT_MS 5000
#define FTP_RESPONSE_TIMEOUT_MS 10000
#define CRLF "\r\n"
#define CRLF_LENGTH 2

#define FTP_METADATA_PLAYER_BUF 1024
// The .meta.json body is {"ubjson_hex":"<hex>"}. We hex-encode the controller
// UBJSON on the fly directly into this single buffer (no separate ubjson/hex
// buffers), keeping the static footprint small (~3.4KB total incl. playerBuf +
// remoteMetaPath) instead of the old ~12.9KB.
#define FTP_METADATA_JSON_BUF 2100

// Per-game controller-metadata .meta.json sidecar. Set to 0 to fully disable.
#define SLIPPI_FTP_ENABLE_METADATA_SIDECAR 1

// Simple implementations for missing string functions
static char* strrchr_impl(const char* str, int c) {
	char* last = NULL;
	while (*str) {
		if (*str == c) {
			last = (char*)str;
		}
		str++;
	}
	return last;
}

static char* strcat_impl(char* dest, const char* src) {
	char* d = dest;
	while (*d) d++; // Find end of dest
	while ((*d++ = *src++)); // Copy src to end of dest
	return dest;
}

// Global state
static int ftp_initialized = 0;

// Streaming upload state
static slippi_ftp_stream_t stream_upload;
static slippi_ftp_diagnostics_t diagnostics;
static bool diagnostic_upload = false;
static u32 diagnostic_timer;
static bool spooled_deadline_active = false;
static u32 spooled_deadline_start = 0;
static u32 spooled_deadline_budget_ms = 0;
static u64 spooled_deadline_mem_pos = 0;
static bool spooled_deadline_check_mem = false;
static bool spooled_deadline_abort_on_game = false;
static vu32 ftp_busy = 0;

static void ftp_check_link_on_error(s32 err) {
	if (err == -39 || !NetCheckHostIp()) {
		NetRequestReconnect();
	}
}

// TimerDiffMs reports a wrapped timer as UINT_MAX; u32 subtraction is exact across the wrap.
static u32 elapsed_ms(u32 start) {
	return TicksToMs(read32(HW_TIMER) - start);
}

static bool diagnostic_expired(void) {
	// Login + PASV + STOR is ~8 round trips; venue Wi-Fi RTT reaches 250-400 ms.
	return diagnostic_upload && (elapsed_ms(diagnostic_timer) >= 5000 || gameState.inGame);
}

void slippi_ftp_set_spooled_deadline(u32 budget_ms, u64 mem_read_pos, bool abort_on_game_start) {
	spooled_deadline_start = read32(HW_TIMER);
	spooled_deadline_budget_ms = budget_ms;
	spooled_deadline_mem_pos = mem_read_pos;
	spooled_deadline_check_mem = !abort_on_game_start;
	spooled_deadline_abort_on_game = abort_on_game_start;
	spooled_deadline_active = true;
}

void slippi_ftp_clear_spooled_deadline(void) {
	spooled_deadline_active = false;
}

static bool spooled_pass_expired(void) {
	if (!spooled_deadline_active)
		return false;
	if (spooled_deadline_abort_on_game && gameState.inGame) {
		if (!diagnostic_upload && !diagnostics.abort_reason)
			diagnostics.abort_reason = SLIPPI_FTP_ABORT_DEADLINE_GAME;
		return true;
	}
	if (spooled_deadline_budget_ms > 0 &&
	    elapsed_ms(spooled_deadline_start) >= spooled_deadline_budget_ms) {
		if (!diagnostic_upload && !diagnostics.abort_reason)
			diagnostics.abort_reason = SLIPPI_FTP_ABORT_DEADLINE_BUDGET;
		return true;
	}
	if (spooled_deadline_check_mem &&
	    (SlippiRestoreReadPos() - spooled_deadline_mem_pos) >= (SLIPMEM_SIZE / 2)) {
		if (!diagnostic_upload && !diagnostics.abort_reason)
			diagnostics.abort_reason = SLIPPI_FTP_ABORT_DEADLINE_MEM;
		return true;
	}
	return false;
}

static u32 mss_check_timer;

static u32 tcp_read_mss(int socket) {
	extern s32 top_fd;
	u32 mss = 0, len = sizeof(mss);
	if (getsockopt(top_fd, socket, IPPROTO_TCP, TCP_MAXSEG, &mss, &len) < 0)
		return 0;
	if (!diagnostics.tcp.mss_min || mss < diagnostics.tcp.mss_min)
		diagnostics.tcp.mss_min = mss;
	return mss;
}

// IOS drops to a 536 B MSS after consecutive RTOs and never restores it on its own.
static void tcp_restore_mss(int socket) {
	extern s32 top_fd;
	if (diagnostics.tcp.mss_start < 536 || diagnostics.tcp.mss_start > 1460 ||
	    diagnostics.tcp.raise_result < 0 || elapsed_ms(mss_check_timer) < 1000)
		return;
	mss_check_timer = read32(HW_TIMER);
	u32 mss = tcp_read_mss(socket);
	if (!mss || mss >= diagnostics.tcp.mss_start)
		return;
	u32 target = diagnostics.tcp.mss_start;
	diagnostics.tcp.raises++;
	diagnostics.tcp.raise_result = setsockopt(top_fd, socket, IPPROTO_TCP, TCP_MAXSEG, &target, sizeof(target));
	diagnostics.tcp.mss_after_raise = tcp_read_mss(socket);
}

static int ftp_set_nonblocking(s32 descriptor) {
	extern s32 top_fd;
	STACK_ALIGN(u32, params, 3, 32);
	params[0] = descriptor;
	params[1] = 4;
	params[2] = 4;
	return IOS_Ioctl(top_fd, IOCTL_SO_FCNTL, params, 12, NULL, 0);
}

#define FTP_POLL_SLICE_MS 200

// Sleep inside IOS /dev/net/ip/top until the socket becomes ready rather than
// hammering IOCTLV_SO_SENDTO/RECVFROM every 10 ms. Bounded to FTP_POLL_SLICE_MS
// so callers keep checking deadlines and game-start preemption.
static void ftp_wait_socket(s32 sock, u32 events, u32 max_wait_ms, bool *fast_wake) {
	extern s32 top_fd;
	struct pollsd pfd;
	u32 wait_ms = max_wait_ms > FTP_POLL_SLICE_MS ? FTP_POLL_SLICE_MS : max_wait_ms;
	if (wait_ms == 0)
		return;
	pfd.socket = sock;
	pfd.events = events;
	pfd.revents = 0;
	u32 start = read32(HW_TIMER);
	s32 res = poll(top_fd, &pfd, 1, (s32)wait_ms);
	if (res < 0) {
		if (fast_wake)
			*fast_wake = false;
		mdelay(wait_ms < 50 ? (int)wait_ms : 50);
		return;
	}
	if (res > 0 && elapsed_ms(start) < 5) {
		// Guard against a tight spin if IOS reports POLLOUT with < remaining space
		// in SO_SNDBUF or POLLERR/POLLHUP while the next call still returns -6.
		if (fast_wake && *fast_wake)
			mdelay(50);
		if (fast_wake)
			*fast_wake = true;
	} else if (fast_wake) {
		*fast_wake = false;
	}
}

static s32 ftp_connect_socket(s32 descriptor, struct sockaddr* address) {
	extern s32 top_fd;
	s32 rc = ftp_set_nonblocking(descriptor);
	if (rc < 0) {
		if (diagnostic_upload)
			diagnostics.diag_connect_err = rc;
		return rc;
	}
	u32 start = read32(HW_TIMER);
	s32 last_err = -1;
	bool fast_wake = false;
	while (elapsed_ms(start) < FTP_CONNECT_TIMEOUT_MS) {
		if (diagnostic_expired() || spooled_pass_expired())
			break;
		s32 result = connect(top_fd, descriptor, address);
		if (result == 0 || result == -30) // -30 is IOS EISCONN: connect already completed.
			return 0;
		last_err = result;
		if (result != -26 && result != -7 && result != -6)
			break;
		u32 elapsed = elapsed_ms(start);
		if (elapsed < FTP_CONNECT_TIMEOUT_MS)
			ftp_wait_socket(descriptor, POLLOUT, FTP_CONNECT_TIMEOUT_MS - elapsed, &fast_wake);
	}
	if (diagnostic_upload)
		diagnostics.diag_connect_err = last_err;
	return last_err < 0 ? last_err : -1;
}

// IOS RSTs a non-blocking socket closed with unacked data, and the server then drops the upload.
static void ftp_finish_nonblocking_socket(s32 data_socket, u32 timeout_ms, bool abort_on_game_start) {
	extern s32 top_fd;
	STACK_ALIGN(u32, params, 2, 32);
	STACK_ALIGN(u8, scratch, 32, 32);
	u32 start = read32(HW_TIMER);
	bool fast_wake = false;
	params[0] = data_socket;
	params[1] = 1; // SHUT_WR
	if (IOS_Ioctl(top_fd, IOCTL_SO_SHUTDOWN, params, 8, NULL, 0) < 0)
		return;
	while (elapsed_ms(start) < timeout_ms) {
		if (spooled_pass_expired())
			return;
		if (diagnostic_upload ? diagnostic_expired() : (abort_on_game_start && gameState.inGame))
			return;
		s32 result = recvfrom(top_fd, data_socket, scratch, 32, 0);
		if (result == 0 || (result < 0 && result != -6)) // -6 is IOS EAGAIN.
			return;
		if (result < 0) {
			u32 elapsed = elapsed_ms(start);
			if (elapsed < timeout_ms)
				ftp_wait_socket(data_socket, POLLIN, timeout_ms - elapsed, &fast_wake);
		} else {
			fast_wake = false;
		}
	}
}
static slippi_ftp_client_t stream_client;

bool slippi_ftp_is_busy(void) {
	return ftp_busy != 0 || stream_upload.active != 0 ||
	       stream_upload.data_socket >= 0 || stream_client.socket >= 0;
}

// Function prototypes for internal functions
static int slippi_ftp_connect(slippi_ftp_client_t* client, const char* server, unsigned short port);
static int slippi_ftp_authenticate(slippi_ftp_client_t* client, const char* username, const char* password);
static int slippi_ftp_upload_file(slippi_ftp_client_t* client, const char* local_path, const u8* mem_buf, u32 mem_len, const char* remote_path);
static int slippi_ftp_read_response(slippi_ftp_client_t* client);
static int slippi_ftp_send_command(slippi_ftp_client_t* client, const char* command);
static void slippi_ftp_disconnect(slippi_ftp_client_t* client);
static int transfer_exact(int socket, char *buf, int length, int is_send);
static int send_from_file(int data_socket, const char* filepath, u32 start_offset);
static int send_from_buffer(int data_socket, const u8* buf, u32 len);
static int slippi_ftp_upload_stream_metadata_sidecar(slippi_ftp_client_t* client, const char* remote_replay_path);
static int build_stream_metadata_json(char* out, u16 outCap);
static void slippi_ftp_cancel_stream_upload_impl(void);
static int slippi_ftp_start_stream_upload_impl(const char* local_path, const char* remote_path, int resume_spool, bool send_metadata, u32 max_resume_offset);
static int slippi_ftp_stream_encoded_data_impl(const void* data, u32 size);
static int ftp_query_and_seek_resume(slippi_ftp_client_t* client, const char* transfer_path, u32* out_offset, u32 max_resume_offset);

static int stream_sink(const u8* data, u32 len) {
	SlippiLagSendBegin();
	int res = transfer_exact(stream_upload.data_socket, (char*)data, len, 1) < 0 ? -1 : 0;
	SlippiLagSendEnd();
	return res;
}

// Initialize FTP client system
int slippi_ftp_init(void) {
	dbgprintf("FTP: Starting initialization...\r\n");
	
	if (ftp_initialized) {
		dbgprintf("FTP: Already initialized\r\n");
		return SLIPPI_FTP_SUCCESS;
	}
	
	dbgprintf("FTP: Clearing streaming state...\r\n");
	
	// Clear streaming state
	memset(&stream_upload, 0, sizeof(stream_upload));
	stream_upload.data_socket = -1;
	memset(&stream_client, 0, sizeof(stream_client));
	stream_client.socket = -1;
	
	ftp_initialized = 1;
	
	dbgprintf("FTP: Initialization complete\r\n");
	return SLIPPI_FTP_SUCCESS;
}

// Cleanup FTP client system
void slippi_ftp_cleanup(void) {
	if (!ftp_initialized) {
		return;
	}
	
	// Cancel any active streaming upload
	slippi_ftp_cancel_stream_upload();
	
	ftp_initialized = 0;
}

// Connect to FTP server
static int slippi_ftp_connect(slippi_ftp_client_t* client, const char* server, unsigned short port) {
	extern s32 top_fd;
	
	if (!client || !server) {
		dbgprintf("FTP: Invalid client or server parameter\r\n");
		return SLIPPI_FTP_ERROR;
	}
	
	// Check network status before attempting socket creation
	dbgprintf("FTP: Checking network status, top_fd = %d\r\n", top_fd);
	if (!NetIsReady()) {
		dbgprintf("FTP: Network not ready (top_fd = %d)\r\n", top_fd);
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	
	// Create socket
	dbgprintf("FTP: Creating socket with top_fd = %d\r\n", top_fd);
	client->socket = socket(top_fd, AF_INET, SOCK_STREAM, IPPROTO_IP);
	dbgprintf("FTP: Socket creation returned %d\r\n", client->socket);
	
	if (client->socket < 0) {
		dbgprintf("FTP: Failed to create socket (error %d)\r\n", client->socket);
		ftp_check_link_on_error(client->socket);
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	
	// Set up server address
	struct sockaddr_in server_addr;
	memset(&server_addr, 0, sizeof(server_addr));
	server_addr.sin_len = 8;
	server_addr.sin_family = AF_INET;
	server_addr.sin_port = port;
	
	// Parse IP address manually
	u32 ip_addr = 0;
	int h1 = 0, h2 = 0, h3 = 0, h4 = 0;
	const char* p = server;
	
	// Parse first octet
	while (*p >= '0' && *p <= '9') h1 = h1 * 10 + (*p++ - '0');
	if (*p++ != '.') goto ip_error;
	
	// Parse second octet
	while (*p >= '0' && *p <= '9') h2 = h2 * 10 + (*p++ - '0');
	if (*p++ != '.') goto ip_error;
	
	// Parse third octet
	while (*p >= '0' && *p <= '9') h3 = h3 * 10 + (*p++ - '0');
	if (*p++ != '.') goto ip_error;
	
	// Parse fourth octet
	while (*p >= '0' && *p <= '9') h4 = h4 * 10 + (*p++ - '0');
	if (*p != '\0') goto ip_error;
	
	// Validate ranges
	if (h1 > 255 || h2 > 255 || h3 > 255 || h4 > 255) goto ip_error;
	
	ip_addr = (h1 << 24) | (h2 << 16) | (h3 << 8) | h4;
	dbgprintf("FTP: Parsed IP: %d.%d.%d.%d, port: %d\r\n", h1, h2, h3, h4, port);
	memcpy(&server_addr.sin_addr, &ip_addr, sizeof(ip_addr));
	goto ip_success;
	
ip_error:
	dbgprintf("FTP: Invalid IP address format\r\n");
	close(top_fd, client->socket);
	client->socket = -1;
	return SLIPPI_FTP_CONNECT_FAIL;
	
ip_success:
	
	// Connect to server
	dbgprintf("FTP: Attempting TCP connect to %d.%d.%d.%d:%d\r\n", h1, h2, h3, h4, port);
	s32 connect_result = ftp_connect_socket(client->socket, (struct sockaddr*)&server_addr);
	dbgprintf("FTP: Connect result: %d\r\n", connect_result);
	if (connect_result < 0) {
		dbgprintf("FTP: Failed to connect to server (error %d)\r\n", connect_result);
		ftp_check_link_on_error(connect_result);
		close(top_fd, client->socket);
		client->socket = -1;
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	dbgprintf("FTP: TCP connection established\r\n");
	
	client->connected = 1;
	
	// Read welcome message (220)
	dbgprintf("FTP: Reading welcome message...\r\n");
	int response_code = slippi_ftp_read_response(client);
	dbgprintf("FTP: Welcome message response code: %d\r\n", response_code);
	if (response_code != 220) {
		dbgprintf("FTP: Invalid welcome message: %d\r\n", response_code);
		slippi_ftp_disconnect(client);
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	
	dbgprintf("FTP: Connection successful!\r\n");
	return SLIPPI_FTP_SUCCESS;
}

// Send file data over socket - based on ftpii's send_from_file
static int send_from_file(int data_socket, const char* filepath, u32 start_offset) {
	static FIL file;
	static char buffer[1024]; // Similar to ftpii's FREAD_BUFFER_SIZE
	FRESULT result = f_open_secondary_drive(&file, filepath, FA_READ);
	if (result != FR_OK) {
		dbgprintf("FTP: Failed to open file for upload: %s\r\n", filepath);
		return -1;
	}
	
	// Get file size for progress reporting
	FSIZE_t file_size = f_size(&file);
	dbgprintf("FTP: Starting upload of %s (%d bytes)\r\n", filepath, (int)file_size);
	if (start_offset > file_size || f_lseek(&file, start_offset) != FR_OK) {
		f_close(&file);
		return -1;
	}
	
	UINT bytes_read;
	int total_sent = 0;
	int send_result = 0;
	int chunks_sent = 0;
	int progress_report_interval = 10; // Report every 10 chunks (10KB)
	
	while (f_read(&file, buffer, sizeof(buffer), &bytes_read) == FR_OK && bytes_read > 0) {
		if (gameState.inGame) {
			dbgprintf("FTP: New game started during file upload, aborting\r\n");
			send_result = -1;
			break;
		}
		send_result = transfer_exact(data_socket, buffer, bytes_read, 1);
		if (send_result < 0) {
			dbgprintf("FTP: Failed to send file data at byte %d\r\n", total_sent);
			break;
		}
		total_sent += bytes_read;
		chunks_sent++;
		
		// Report progress every so often
		if (chunks_sent % progress_report_interval == 0) {
			int percent = file_size > 0 ? (total_sent * 100) / file_size : 0;
			dbgprintf("FTP: Upload progress: %d/%d bytes (%d%%)\r\n", total_sent, (int)file_size, percent);
		}
		
		// Check if we read less than buffer size (end of file)
		if (bytes_read < sizeof(buffer)) {
			send_result = 0; // Success
			break;
		}
	}
	
	f_close(&file);
	
	if (send_result >= 0) {
		dbgprintf("FTP: Successfully sent %d bytes (100%%)\r\n", total_sent);
		return 0;
	} else {
		return send_result;
	}
}

// Send an in-memory buffer over the data socket (no local file staging needed)
static int send_from_buffer(int data_socket, const u8* buf, u32 len) {
	if (!buf)
		return -1;

	u32 total_sent = 0;
	while (total_sent < len) {
		u32 chunk = len - total_sent;
		if (chunk > 1024)
			chunk = 1024;
		int send_result = transfer_exact(data_socket, (char*)(buf + total_sent), chunk, 1);
		if (send_result < 0) {
			dbgprintf("FTP: Failed to send buffer data at byte %d\r\n", total_sent);
			return send_result;
		}
		total_sent += chunk;
	}

	dbgprintf("FTP: Successfully sent %d buffer bytes (100%%)\r\n", total_sent);
	return 0;
}

/* Build the full .meta.json body {"ubjson_hex":"<hex>"} directly into `out`,
 * hex-encoding the controller-metadata UBJSON on the fly. This avoids the large
 * intermediate UBJSON/hex/JSON buffers (~12.9KB) that previously lived in this
 * call graph; only `out` (FTP_METADATA_JSON_BUF) plus a 1KB reassembly scratch
 * are needed. If the payload would exceed `outCap`, whole channels are dropped
 * at a boundary so the emitted UBJSON stays well-formed.
 * Returns the JSON length, or 0 if no controller metadata is available. */
static int build_stream_metadata_json(char* out, u16 outCap)
{
	static const char hexdigits[] = "0123456789abcdef";
	static u8 playerBuf[FTP_METADATA_PLAYER_BUF];
	const char* pfx = "{\"ubjson_hex\":\"";
	u16 pos = 0;
	int ch;
	int haveAny = 0;

	if (!out || outCap < 32)
		return 0;

	while (*pfx)
		out[pos++] = *pfx++;

#define SFW_APPEND_HEX_BYTE(b) do { \
		out[pos++] = hexdigits[((b) >> 4) & 0x0F]; \
		out[pos++] = hexdigits[(b) & 0x0F]; \
	} while (0)

	/* UBJSON object opens with '{'. */
	SFW_APPEND_HEX_BYTE('{');

	for (ch = 0; ch < 4; ch++)
	{
		u16 validLen, needed, i;

		/* Shared parse: sync + call/tag guards + reassemble + validate.
		 * Single source of truth with the local .slp footer writer. */
		validLen = SlippiReadControllerMetadata(ch, playerBuf, sizeof(playerBuf));
		if (validLen == 0)
			continue;

		/* Hex for this channel = (3 marker bytes + validLen) * 2. Reserve room
		 * for the closing '}' hex (2) + suffix "\"}" (2) + NUL (1). */
		needed = (u16)((3 + validLen) * 2);
		if ((u32)pos + needed + 5 >= outCap)
			break;

		SFW_APPEND_HEX_BYTE('U');
		SFW_APPEND_HEX_BYTE(1);
		SFW_APPEND_HEX_BYTE('0' + ch);
		for (i = 0; i < validLen; i++)
			SFW_APPEND_HEX_BYTE(playerBuf[i]);
		haveAny = 1;
	}

	/* UBJSON object closes with '}'. */
	SFW_APPEND_HEX_BYTE('}');

#undef SFW_APPEND_HEX_BYTE

	out[pos++] = '"';
	out[pos++] = '}';
	out[pos] = '\0';

	if (!haveAny)
		return 0;

	return (int)pos;
}

static int parse_ipv4_literal(const char* server, u32* out_ip)
{
	if (!server || !out_ip)
		return 0;

	int h1 = 0, h2 = 0, h3 = 0, h4 = 0;
	const char* p = server;

	while (*p >= '0' && *p <= '9') h1 = h1 * 10 + (*p++ - '0');
	if (*p++ != '.') return 0;
	while (*p >= '0' && *p <= '9') h2 = h2 * 10 + (*p++ - '0');
	if (*p++ != '.') return 0;
	while (*p >= '0' && *p <= '9') h3 = h3 * 10 + (*p++ - '0');
	if (*p++ != '.') return 0;
	while (*p >= '0' && *p <= '9') h4 = h4 * 10 + (*p++ - '0');
	if (*p != '\0') return 0;

	if (h1 > 255 || h2 > 255 || h3 > 255 || h4 > 255)
		return 0;

	*out_ip = (h1 << 24) | (h2 << 16) | (h3 << 8) | h4;
	return 1;
}

static s32 ftp_open_data_socket(u32 data_ip, u16 data_port)
{
	extern s32 top_fd;
	struct sockaddr_in data_addr;
	memset(&data_addr, 0, sizeof(data_addr));
	data_addr.sin_len = 8;
	data_addr.sin_family = AF_INET;
	data_addr.sin_port = data_port;
	memcpy(&data_addr.sin_addr, &data_ip, sizeof(data_ip));

	s32 sock = socket(top_fd, AF_INET, SOCK_STREAM, IPPROTO_IP);
	if (sock < 0)
		return sock;

	s32 res = ftp_connect_socket(sock, (struct sockaddr*)&data_addr);
	if (res == 0)
		return sock;

	close(top_fd, sock);

	u32 fallback_ip = 0;
	if (!parse_ipv4_literal(slippi_settings->ftp_server, &fallback_ip) || fallback_ip == data_ip)
		return res;

	sock = socket(top_fd, AF_INET, SOCK_STREAM, IPPROTO_IP);
	if (sock < 0)
		return sock;

	memcpy(&data_addr.sin_addr, &fallback_ip, sizeof(fallback_ip));
	res = ftp_connect_socket(sock, (struct sockaddr*)&data_addr);
	if (res == 0)
		return sock;

	close(top_fd, sock);
	return res;
}

static int ftp_query_and_seek_resume(slippi_ftp_client_t* client, const char* transfer_path, u32* out_offset, u32 max_resume_offset)
{
	static char size_cmd[320];
	char rest_cmd[32];
	u32 offset = 0;

	if (!client || !transfer_path || !out_offset)
		return SLIPPI_FTP_UPLOAD_FAIL;

	*out_offset = 0;
	if (strlen(transfer_path) + 6 >= sizeof(size_cmd))
		return SLIPPI_FTP_UPLOAD_FAIL;
	_sprintf(size_cmd, "SIZE %s", transfer_path);

	int send_result = slippi_ftp_send_command(client, size_cmd);
	if (send_result != SLIPPI_FTP_SUCCESS)
		return send_result == SLIPPI_FTP_CONNECT_FAIL ? send_result : SLIPPI_FTP_UPLOAD_FAIL;

	int response_code = slippi_ftp_read_response(client);
	if (response_code == 213) {
		const char* size_text = client->response_buffer + 4;
		while (*size_text == ' ' || *size_text == '\t')
			size_text++;
		while (*size_text >= '0' && *size_text <= '9') {
			u32 digit = (u32)(*size_text++ - '0');
			if (offset > (0xFFFFFFFFu - digit) / 10)
				return SLIPPI_FTP_UPLOAD_FAIL;
			offset = offset * 10 + digit;
		}
		if (offset > 0 && max_resume_offset != 0xFFFFFFFFu && offset > max_resume_offset) {
			dbgprintf("FTP: Server SIZE (%u) > local size (%u), restarting from 0\r\n", offset, max_resume_offset);
			offset = 0;
		}
	} else if (response_code != 550) {
		return response_code == SLIPPI_FTP_CONNECT_FAIL
			? response_code
			: SLIPPI_FTP_UPLOAD_FAIL;
	}

	if (offset > 0) {
		_sprintf(rest_cmd, "REST %u", offset);
		send_result = slippi_ftp_send_command(client, rest_cmd);
		if (send_result != SLIPPI_FTP_SUCCESS)
			return send_result == SLIPPI_FTP_CONNECT_FAIL ? send_result : SLIPPI_FTP_UPLOAD_FAIL;
		response_code = slippi_ftp_read_response(client);
		if (response_code != 350)
			return response_code == SLIPPI_FTP_CONNECT_FAIL
				? response_code
				: SLIPPI_FTP_UPLOAD_FAIL;
	}

	*out_offset = offset;
	return SLIPPI_FTP_SUCCESS;
}

static int slippi_ftp_upload_stream_metadata_sidecar(slippi_ftp_client_t* client, const char* remote_replay_path)
{
	if (!client || !client->connected || !client->authenticated || !remote_replay_path)
		return SLIPPI_FTP_ERROR;
#if SLIPPI_FTP_ENABLE_METADATA_SIDECAR
	/*
	 * Static (BSS) storage, not stack: the SlippiHandlerThread stack is only
	 * 0x2000 (8KB) per kernel.ld. jsonPayload + remoteMetaPath plus the 1KB
	 * reassembly scratch inside build_stream_metadata_json total ~3.4KB. This
	 * function only runs on SlippiHandlerThread and is not reentrant, so static
	 * storage is safe.
	 */
	static char jsonPayload[FTP_METADATA_JSON_BUF];
	static char remoteMetaPath[320];

	int jsonLen = build_stream_metadata_json(jsonPayload, sizeof(jsonPayload));
	if (jsonLen <= 0)
	{
		dbgprintf("FTP: No controller metadata available for metadata sidecar\r\n");
		return SLIPPI_FTP_SUCCESS;
	}

	if (strlen(remote_replay_path) + strlen(".meta.json") + 1 >= sizeof(remoteMetaPath))
	{
		dbgprintf("FTP: Remote metadata path too long, skipping metadata sidecar\r\n");
		return SLIPPI_FTP_SUCCESS;
	}
	_sprintf(remoteMetaPath, "%s.meta.json", remote_replay_path);

	int uploadResult = slippi_ftp_upload_file(client, NULL, (const u8*)jsonPayload, (u32)jsonLen, remoteMetaPath);
	if (uploadResult != SLIPPI_FTP_SUCCESS)
	{
		dbgprintf("FTP: Failed to upload metadata sidecar (%d)\r\n", uploadResult);
		if (uploadResult == SLIPPI_FTP_CONNECT_FAIL)
			return uploadResult;
		return SLIPPI_FTP_SUCCESS;
	}

	dbgprintf("FTP: Uploaded metadata sidecar to %s\r\n", remoteMetaPath);
	return SLIPPI_FTP_SUCCESS;
#else
	(void)remote_replay_path;
	return SLIPPI_FTP_SUCCESS;
#endif
}
// Authenticate with FTP server
static int slippi_ftp_authenticate(slippi_ftp_client_t* client, const char* username, const char* password) {
	dbgprintf("FTP: Starting authentication...\r\n");
	
	if (!client->connected) {
		dbgprintf("FTP: Authentication failed - not connected\r\n");
		return SLIPPI_FTP_ERROR;
	}
	
	// Send USER command
	char user_cmd[128];
	_sprintf(user_cmd, "USER %s", username);
	
	dbgprintf("FTP: Sending USER command...\r\n");
	int send_result = slippi_ftp_send_command(client, user_cmd);
	if (send_result != SLIPPI_FTP_SUCCESS) {
		dbgprintf("FTP: Failed to send USER command\r\n");
		if (send_result == SLIPPI_FTP_CONNECT_FAIL) {
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		return SLIPPI_FTP_AUTH_FAIL;
	}
	
	// Read response to USER command (expect 331 "User name okay, need password" or 230 "User logged in")
	dbgprintf("FTP: Reading USER response...\r\n");
	int response_code = slippi_ftp_read_response(client);
	dbgprintf("FTP: USER response code: %d\r\n", response_code);
	
	if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
		dbgprintf("FTP: Lost connection during USER command\r\n");
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	
	if (response_code == 230) {
		// Anonymous user is already logged in, no password needed
		dbgprintf("FTP: Anonymous user already logged in\r\n");
		client->authenticated = 1;
		return SLIPPI_FTP_SUCCESS;
	} else if (response_code != 331) {
		dbgprintf("FTP: USER command failed with code %d\r\n", response_code);
		return SLIPPI_FTP_AUTH_FAIL;
	}
	
	// Send PASS command
	char pass_cmd[128];
	_sprintf(pass_cmd, "PASS %s", password);
	
	dbgprintf("FTP: Sending PASS command...\r\n");
	send_result = slippi_ftp_send_command(client, pass_cmd);
	if (send_result != SLIPPI_FTP_SUCCESS) {
		dbgprintf("FTP: Failed to send PASS command\r\n");
		if (send_result == SLIPPI_FTP_CONNECT_FAIL) {
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		return SLIPPI_FTP_AUTH_FAIL;
	}
	
	// Read response to PASS command (expect 230 "User logged in, proceed")
	dbgprintf("FTP: Reading PASS response...\r\n");
	response_code = slippi_ftp_read_response(client);
	dbgprintf("FTP: PASS response code: %d\r\n", response_code);
	
	if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
		dbgprintf("FTP: Lost connection during PASS command\r\n");
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	
	if (response_code != 230) {
		dbgprintf("FTP: PASS command failed with code %d\r\n", response_code);
		return SLIPPI_FTP_AUTH_FAIL;
	}
	
	client->authenticated = 1;
	dbgprintf("FTP: Authentication successful\r\n");
	return SLIPPI_FTP_SUCCESS;
}

// Upload a file via FTP - based on ftpii's STOR implementation.
// If local_path is NULL, mem_buf/mem_len are STORed directly from memory instead.
static int slippi_ftp_upload_file(slippi_ftp_client_t* client, const char* local_path, const u8* mem_buf, u32 mem_len, const char* remote_path) {
	extern s32 top_fd;
	static char transfer_path[288];
	u32 resume_offset = 0;
	bool resume_compressed_file = false;

	if (strlen(remote_path) >= sizeof(transfer_path))
		return SLIPPI_FTP_UPLOAD_FAIL;
	strncpy(transfer_path, remote_path, sizeof(transfer_path) - 1);
	transfer_path[sizeof(transfer_path) - 1] = '\0';
	if (local_path) {
		u32 local_len = strlen(local_path);
		if (local_len >= 5 && strcmp(local_path + local_len - 5, ".slpz") == 0) {
			u32 remote_len = strlen(transfer_path);
			if (remote_len < 5 || strcmp(transfer_path + remote_len - 5, ".slpz") != 0) {
				if (remote_len + 1 >= sizeof(transfer_path))
					return SLIPPI_FTP_UPLOAD_FAIL;
				transfer_path[remote_len] = 'z';
				transfer_path[remote_len + 1] = '\0';
			}
			resume_compressed_file = true;
		}
	}
	
	if (!client->connected || !client->authenticated) {
		dbgprintf("FTP: Upload failed - not connected or authenticated\r\n");
		return SLIPPI_FTP_ERROR;
	}
	
	dbgprintf("FTP: Starting upload process for %s\r\n", local_path ? local_path : "<memory>");
	
	// Set binary mode (TYPE I)
	dbgprintf("FTP: Sending TYPE I command\r\n");
	int send_result = slippi_ftp_send_command(client, "TYPE I");
	if (send_result != SLIPPI_FTP_SUCCESS) {
		dbgprintf("FTP: Failed to send TYPE command\r\n");
		if (send_result == SLIPPI_FTP_CONNECT_FAIL) {
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	dbgprintf("FTP: Reading TYPE response\r\n");
	int response_code = slippi_ftp_read_response(client);
	dbgprintf("FTP: TYPE response code: %d\r\n", response_code);
	if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
		dbgprintf("FTP: Lost connection during TYPE command\r\n");
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	if (response_code != 200) {
		dbgprintf("FTP: TYPE command failed with code %d\r\n", response_code);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}

	if (resume_compressed_file) {
		int resume_status = ftp_query_and_seek_resume(client, transfer_path, &resume_offset, 0xFFFFFFFFu);
		if (resume_status != SLIPPI_FTP_SUCCESS)
			return resume_status;
	}
	
	// Enter passive mode (PASV)
	dbgprintf("FTP: Sending PASV command\r\n");
	send_result = slippi_ftp_send_command(client, "PASV");
	if (send_result != SLIPPI_FTP_SUCCESS) {
		dbgprintf("FTP: Failed to send PASV command\r\n");
		if (send_result == SLIPPI_FTP_CONNECT_FAIL) {
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	dbgprintf("FTP: Reading PASV response\r\n");
	response_code = slippi_ftp_read_response(client);
	dbgprintf("FTP: PASV response code: %d\r\n", response_code);
	if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
		dbgprintf("FTP: Lost connection during PASV command\r\n");
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	if (response_code != 227) {
		dbgprintf("FTP: PASV command failed with code %d\r\n", response_code);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	dbgprintf("FTP: PASV response: %s\r\n", client->response_buffer);
	
	// Parse PASV response "227 Entering Passive Mode (h1,h2,h3,h4,p1,p2)"
	dbgprintf("FTP: Parsing PASV response for data connection info\r\n");
	char* pasv_start = strstr(client->response_buffer, "(");
	if (!pasv_start) {
		dbgprintf("FTP: Invalid PASV response format\r\n");
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	// Parse PASV values manually
	int h1 = 0, h2 = 0, h3 = 0, h4 = 0, p1 = 0, p2 = 0;
	const char* p = pasv_start + 1;
	
	// Parse h1
	while (*p >= '0' && *p <= '9') h1 = h1 * 10 + (*p++ - '0');
	if (*p++ != ',') goto pasv_error;
	
	// Parse h2
	while (*p >= '0' && *p <= '9') h2 = h2 * 10 + (*p++ - '0');
	if (*p++ != ',') goto pasv_error;
	
	// Parse h3
	while (*p >= '0' && *p <= '9') h3 = h3 * 10 + (*p++ - '0');
	if (*p++ != ',') goto pasv_error;
	
	// Parse h4
	while (*p >= '0' && *p <= '9') h4 = h4 * 10 + (*p++ - '0');
	if (*p++ != ',') goto pasv_error;
	
	// Parse p1
	while (*p >= '0' && *p <= '9') p1 = p1 * 10 + (*p++ - '0');
	if (*p++ != ',') goto pasv_error;
	
	// Parse p2
	while (*p >= '0' && *p <= '9') p2 = p2 * 10 + (*p++ - '0');
	if (*p != ')') goto pasv_error;
	
	// Validate ranges
	if (h1 > 255 || h2 > 255 || h3 > 255 || h4 > 255 || p1 > 255 || p2 > 255) goto pasv_error;
	
	int data_port = (p1 << 8) | p2;
	dbgprintf("FTP: Parsed PASV data connection: %d.%d.%d.%d:%d\r\n", h1, h2, h3, h4, data_port);
	goto pasv_success;
	
pasv_error:
	dbgprintf("FTP: Failed to parse PASV response\r\n");
	return SLIPPI_FTP_UPLOAD_FAIL;
	
pasv_success: ;
	
	// Open and connect data socket (with server IP fallback)
	u32 data_ip = (h1 << 24) | (h2 << 16) | (h3 << 8) | h4;
	dbgprintf("FTP: Connecting to data port %d.%d.%d.%d:%d\r\n", h1, h2, h3, h4, data_port);
	s32 data_socket = ftp_open_data_socket(data_ip, (u16)data_port);
	if (data_socket < 0) {
		dbgprintf("FTP: Failed to connect to data port (error %d)\r\n", data_socket);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	dbgprintf("FTP: Data connection established (%d)\r\n", data_socket);
	{
		u32 nodelay = 1;
		setsockopt(top_fd, data_socket, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
	}
	
	// Send STOR command
	char stor_cmd[256];
	_sprintf(stor_cmd, "STOR %s", transfer_path);
	
	dbgprintf("FTP: Sending STOR command: %s\r\n", stor_cmd);
	send_result = slippi_ftp_send_command(client, stor_cmd);
	if (send_result != SLIPPI_FTP_SUCCESS) {
		dbgprintf("FTP: Failed to send STOR command\r\n");
		close(top_fd, data_socket);
		if (send_result == SLIPPI_FTP_CONNECT_FAIL) {
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	// Read initial response (150 or 125 are both valid preliminary replies)
	dbgprintf("FTP: Reading STOR response\r\n");
	response_code = slippi_ftp_read_response(client);
	dbgprintf("FTP: STOR response code: %d\r\n", response_code);
	if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
		dbgprintf("FTP: Lost connection during STOR command\r\n");
		close(top_fd, data_socket);
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	if (response_code != 150 && response_code != 125) {
		dbgprintf("FTP: STOR command failed with code %d\r\n", response_code);
		close(top_fd, data_socket);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	// Transfer data
	dbgprintf("FTP: Starting file data transfer\r\n");
	int file_result = local_path ? send_from_file(data_socket, local_path, resume_offset)
	                             : send_from_buffer(data_socket, mem_buf, mem_len);
	dbgprintf("FTP: File transfer result: %d\r\n", file_result);
	
	// Close data connection
	dbgprintf("FTP: Closing data connection\r\n");
	if (file_result >= 0)
		ftp_finish_nonblocking_socket(data_socket, 5000, diagnostic_upload || local_path != NULL);
	close(top_fd, data_socket);
	
	if (file_result < 0) {
		dbgprintf("FTP: File transfer failed\r\n");
		// Read any pending response to clear the connection
		slippi_ftp_read_response(client);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	// Read final response (should be 226 "Transfer complete")
	dbgprintf("FTP: Reading final transfer response\r\n");
	response_code = slippi_ftp_read_response(client);
	dbgprintf("FTP: Final transfer response code: %d\r\n", response_code);
	if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
		dbgprintf("FTP: Lost connection during final transfer response\r\n");
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	if (response_code != 226) {
		dbgprintf("FTP: Transfer completion failed with code %d\r\n", response_code);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	dbgprintf("FTP: Successfully uploaded %s\r\n", remote_path);
	return SLIPPI_FTP_SUCCESS;
}

// Read response from FTP server - properly handle multi-line responses
static int slippi_ftp_read_response(slippi_ftp_client_t* client) {
	extern s32 top_fd;
	
	if (!client || client->socket < 0) {
		return SLIPPI_FTP_ERROR;
	}
	
	// Check if we're still connected
	if (!client->connected) {
		dbgprintf("FTP: Client not connected, aborting response read\r\n");
		return SLIPPI_FTP_ERROR;
	}
	
	// Read response with proper multi-line handling
	int total_read = 0;
	int response_code = -1;
	char line_buffer[256];
	int line_pos = 0;
	bool is_multi_line = false;
	int lines_read = 0;
	int consecutive_failures = 0;
	const int max_consecutive_failures = 10;
	u32 start_timer = read32(HW_TIMER);
	bool fast_wake = false;
	STACK_ALIGN(char, ch_buf, 32, 32);
	
	dbgprintf("FTP: Starting to read response...\r\n");
	
	while (total_read < sizeof(client->response_buffer) - 1 && lines_read < 20) { // Allow more lines
		if (diagnostic_expired() || spooled_pass_expired() || elapsed_ms(start_timer) >= FTP_RESPONSE_TIMEOUT_MS) {
			if (!diagnostic_expired() && !spooled_pass_expired())
				ftp_check_link_on_error(-6);
			client->connected = 0;
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		s32 bytes_read = recvfrom(top_fd, client->socket, ch_buf, 1, 0);
		
		if (bytes_read <= 0) {
			if (bytes_read == 0) {
				// Connection closed by server
				dbgprintf("FTP: Server closed connection during response read\r\n");
				client->connected = 0;
				return SLIPPI_FTP_CONNECT_FAIL;
			} else if (bytes_read == -6) { // -6 is IOS EAGAIN.
				u32 elapsed = elapsed_ms(start_timer);
				if (elapsed < FTP_RESPONSE_TIMEOUT_MS)
					ftp_wait_socket(client->socket, POLLIN, FTP_RESPONSE_TIMEOUT_MS - elapsed, &fast_wake);
				continue;
			} else {
				consecutive_failures++;
				if (bytes_read == -39 || consecutive_failures >= max_consecutive_failures) {
					dbgprintf("FTP: Network error during response read (%d, count=%d)\r\n", bytes_read, consecutive_failures);
					ftp_check_link_on_error(bytes_read);
					client->connected = 0;
					return SLIPPI_FTP_CONNECT_FAIL;
				}
				fast_wake = false;
				mdelay(10);
				continue;
			}
		}
		consecutive_failures = 0; // Reset on successful read
		fast_wake = false;
		char ch = ch_buf[0];
		
		if (ch == '\n') {
			// End of line
			line_buffer[line_pos] = '\0';
			lines_read++;
			
			dbgprintf("FTP: Read line %d: %s\r\n", lines_read, line_buffer);
			
			// Copy line to response buffer
			if (total_read + line_pos < sizeof(client->response_buffer) - 1) {
				memcpy(&client->response_buffer[total_read], line_buffer, line_pos);
				client->response_buffer[total_read + line_pos] = '\n';
				total_read += line_pos + 1;
			}
			
			// Parse response code from first line
			if (response_code == -1 && line_pos >= 3) {
				response_code = (line_buffer[0] - '0') * 100 + 
								(line_buffer[1] - '0') * 10 + 
								(line_buffer[2] - '0');
				dbgprintf("FTP: Parsed response code: %d\r\n", response_code);
				
				// Check if this is a multi-line response
				if (line_pos >= 4 && line_buffer[3] == '-') {
					is_multi_line = true;
					dbgprintf("FTP: Multi-line response detected\r\n");
				}
			}
			
			// Check if we're done with the response
			if (!is_multi_line) {
				// Single line response, we're done
				dbgprintf("FTP: Single-line response complete\r\n");
				break;
			} else {
				// Multi-line response - check if this is the final line
				if (line_pos >= 3 && line_buffer[3] == ' ') {
					// Final line of multi-line response (has space after code)
					dbgprintf("FTP: Multi-line response complete\r\n");
					break;
				}
			}
			
			line_pos = 0;
		} else if (ch != '\r') {
			// Add character to line buffer
			if (line_pos < sizeof(line_buffer) - 1) {
				line_buffer[line_pos++] = ch;
			}
		}
	}
	
	client->response_buffer[total_read] = '\0';
	
	dbgprintf("FTP: Final response code: %d\r\n", response_code);
	return response_code;
}

// Transfer exact amount of data - based on ftpii's transfer_exact
static int transfer_exact(int socket, char *buf, int length, int is_send) {
	extern s32 top_fd;

	int result = 0;
	int remaining = length;
	int bytes_transferred;
	u32 progress_timer = read32(HW_TIMER);
	// Dual-mode disk spooling must keep advancing even when FTP stalls. Give
	// blocking/idle sends a 30 s window; in-game spooled sends use non-blocking
	// slippi_ftp_try_send_spooled() instead.
	const int retry_delay_ms = 50;
	const u32 retry_timeout_ms = 30000;
	bool fast_wake = false;

	while (remaining > 0) {
		if (diagnostic_expired() || spooled_pass_expired())
			return -1;
		if (is_send) {
			bytes_transferred = sendto(top_fd, socket, buf, remaining, 0);
		} else {
			bytes_transferred = recvfrom(top_fd, socket, buf, remaining, 0);
		}

		if (bytes_transferred > 0) {
			fast_wake = false;
			if (!diagnostic_upload && socket == stream_upload.data_socket) {
				diagnostics.bytes_sent += bytes_transferred;
				u32 stalled_ms = elapsed_ms(progress_timer);
				if (stalled_ms > diagnostics.max_stall_ms)
					diagnostics.max_stall_ms = stalled_ms;
				stream_upload.last_progress_ticks = read32(HW_TIMER);
				tcp_restore_mss(socket);
			}
			remaining -= bytes_transferred;
			buf += bytes_transferred;
			progress_timer = read32(HW_TIMER);
		} else if (bytes_transferred == 0) {
			if (!diagnostic_upload && socket == stream_upload.data_socket) {
				diagnostics.last_socket_error = 0;
				diagnostics.cancel_reason = 2;
				diagnostics.abort_reason = SLIPPI_FTP_ABORT_PEER_CLOSED;
			}
			// Connection closed by peer; nothing more can be sent on this socket.
			dbgprintf("FTP: Connection closed by peer during transfer\r\n");
			result = -1;
			break;
		} else {
			if (!diagnostic_upload && socket == stream_upload.data_socket) {
				diagnostics.stalls++;
				if (!diagnostics.first_stall_err)
					diagnostics.first_stall_err = bytes_transferred;
				diagnostics.last_socket_error = bytes_transferred;
			}
			// Network error - could be temporary, try again with timeout
			if (elapsed_ms(progress_timer) >= retry_timeout_ms) {
				if (!diagnostic_upload && socket == stream_upload.data_socket) {
					diagnostics.cancel_reason = 1;
					diagnostics.abort_reason = (bytes_transferred == -6)
						? SLIPPI_FTP_ABORT_STALL_TIMEOUT
						: SLIPPI_FTP_ABORT_SOCKET_ERR;
					diagnostics.max_stall_ms = elapsed_ms(progress_timer);
					diagnostics.net_ip_at_timeout = NetCheckHostIp() ? 1 : 0;
				}
				dbgprintf("FTP: Transfer timeout after %u ms without progress\r\n",
					elapsed_ms(progress_timer));
				ftp_check_link_on_error(bytes_transferred);
				result = -1;
				break;
			}
			if (bytes_transferred == -6) {
				u32 elapsed = elapsed_ms(progress_timer);
				if (elapsed < retry_timeout_ms)
					ftp_wait_socket(socket, is_send ? POLLOUT : POLLIN, retry_timeout_ms - elapsed, &fast_wake);
			} else {
				fast_wake = false;
				mdelay(retry_delay_ms);
			}
		}
	}

	return result < 0 ? result : length;
}
static int slippi_ftp_send_command(slippi_ftp_client_t* client, const char* command) {
	extern s32 top_fd;
	
	if (!client || !command || client->socket < 0) {
		return SLIPPI_FTP_ERROR;
	}
	
	// Check if we're still connected before sending
	if (!client->connected) {
		dbgprintf("FTP: Client not connected, cannot send command: %s\r\n", command);
		return SLIPPI_FTP_ERROR;
	}
	
	// Construct command with CRLF
	int cmd_len = strlen(command);
	char cmd_buffer[256];
	if (cmd_len > sizeof(cmd_buffer) - CRLF_LENGTH - 1) {
		return SLIPPI_FTP_ERROR;
	}

	strcpy(cmd_buffer, command);
	strcat_impl(cmd_buffer, CRLF);

	// Send command using transfer_exact approach from ftpii
	int total_len = cmd_len + CRLF_LENGTH;
	int result = transfer_exact(client->socket, cmd_buffer, total_len, 1);
	if (result < 0) {
		dbgprintf("FTP: Failed to send command: %s (connection may be lost)\r\n", command);
		// Mark connection as lost
		client->connected = 0;
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	
	dbgprintf("FTP: Sent command: %s\r\n", command);
	return SLIPPI_FTP_SUCCESS;
}

// Disconnect from FTP server - based on ftpii's cleanup approach
static void slippi_ftp_disconnect(slippi_ftp_client_t* client) {
	extern s32 top_fd;
	
	if (!client) {
		return;
	}
	
	if (client->socket >= 0) {
		// Send QUIT command if still connected, but don't fail if it doesn't work
		if (client->connected && !diagnostic_upload) {
			dbgprintf("FTP: Sending QUIT command before disconnect\r\n");
			// Don't check result - connection might already be lost
			slippi_ftp_send_command(client, "QUIT");
			// Try to read response but ignore errors
			slippi_ftp_read_response(client);
		}
		
		// Close socket
		dbgprintf("FTP: Closing socket %d\r\n", client->socket);
		close(top_fd, client->socket);
		client->socket = -1;
	}
	
	// Reset client state
	client->connected = 0;
	client->authenticated = 0;
	memset(client->response_buffer, 0, sizeof(client->response_buffer));
	dbgprintf("FTP: Disconnect complete\r\n");
}

// Streaming upload functions

// Start a streaming upload
static int slippi_ftp_start_stream_upload_impl(const char* local_path, const char* remote_path, int resume_spool, bool send_metadata, u32 max_resume_offset) {
	extern s32 top_fd;
	static char transfer_path[288];
	u32 resume_offset = 0;
	
	if (!ftp_initialized || !slippi_settings || !slippi_settings->ftp_enabled) {
		dbgprintf("FTP Stream: Not initialized or FTP disabled\r\n");
		return SLIPPI_FTP_ERROR;
	}
	
	if (stream_upload.active || stream_upload.data_socket >= 0 || stream_client.socket >= 0) {
		dbgprintf("FTP Stream: Cancelling stale upload before starting new stream\r\n");
		slippi_ftp_cancel_stream_upload_impl();
	}
	
	// Check network status
	if (!NetIsReady()) {
		dbgprintf("FTP Stream: Network not available\r\n");
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	
	dbgprintf("FTP Stream: Starting upload for %s -> %s\r\n", local_path, remote_path);
	
	// Connect to FTP server
	if (slippi_ftp_connect(&stream_client, slippi_settings->ftp_server, slippi_settings->ftp_port) != SLIPPI_FTP_SUCCESS) {
		dbgprintf("FTP Stream: Connection failed\r\n");
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	
	// Authenticate
	if (slippi_ftp_authenticate(&stream_client, slippi_settings->ftp_username, slippi_settings->ftp_password) != SLIPPI_FTP_SUCCESS) {
		slippi_ftp_disconnect(&stream_client);
		return SLIPPI_FTP_AUTH_FAIL;
	}

	// Upload the controller-metadata .meta.json sidecar on this same control
	// connection before the main .slp STOR. Non-fatal: a missing or failed
	// sidecar must not abort the replay upload, so we only bail on a lost
	// connection (which would sink the main upload anyway).
	if (send_metadata) {
		int meta_result = slippi_ftp_upload_stream_metadata_sidecar(&stream_client, remote_path);
		if (meta_result == SLIPPI_FTP_CONNECT_FAIL) {
			slippi_ftp_disconnect(&stream_client);
			return SLIPPI_FTP_CONNECT_FAIL;
		}
	}

	// Determine target remote path (.slpz for compressed or spooled uploads).
	{
#if SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_UNCOMPRESSED
		const bool append_z = (resume_spool != 0);
#else
		const bool append_z = true;
#endif
		u32 rlen = strlen(remote_path);
		if (append_z) {
			if (rlen >= 5 && strcmp(remote_path + rlen - 5, ".slpz") == 0) {
				if (rlen >= sizeof(transfer_path)) {
					slippi_ftp_disconnect(&stream_client);
					return SLIPPI_FTP_UPLOAD_FAIL;
				}
				_sprintf(transfer_path, "%s", remote_path);
			} else {
				if (rlen + 1 >= sizeof(transfer_path)) {
					slippi_ftp_disconnect(&stream_client);
					return SLIPPI_FTP_UPLOAD_FAIL;
				}
				_sprintf(transfer_path, "%sz", remote_path);
			}
		} else {
			if (rlen >= sizeof(transfer_path)) {
				slippi_ftp_disconnect(&stream_client);
				return SLIPPI_FTP_UPLOAD_FAIL;
			}
			_sprintf(transfer_path, "%s", remote_path);
		}
	}

	// Set binary mode
	int send_result = slippi_ftp_send_command(&stream_client, "TYPE I");
	if (send_result != SLIPPI_FTP_SUCCESS) {
		slippi_ftp_disconnect(&stream_client);
		if (send_result == SLIPPI_FTP_CONNECT_FAIL) {
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	int response_code = slippi_ftp_read_response(&stream_client);
	if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
		slippi_ftp_disconnect(&stream_client);
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	if (response_code != 200) {
		slippi_ftp_disconnect(&stream_client);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}

	if (resume_spool) {
		int resume_status = ftp_query_and_seek_resume(&stream_client, transfer_path, &resume_offset, max_resume_offset);
		if (resume_status != SLIPPI_FTP_SUCCESS) {
			slippi_ftp_disconnect(&stream_client);
			return resume_status;
		}
	}
	
	// Enter passive mode
	send_result = slippi_ftp_send_command(&stream_client, "PASV");
	if (send_result != SLIPPI_FTP_SUCCESS) {
		slippi_ftp_disconnect(&stream_client);
		if (send_result == SLIPPI_FTP_CONNECT_FAIL) {
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	response_code = slippi_ftp_read_response(&stream_client);
	if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
		slippi_ftp_disconnect(&stream_client);
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	if (response_code != 227) {
		slippi_ftp_disconnect(&stream_client);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	// Parse PASV response
	char* pasv_start = strstr(stream_client.response_buffer, "(");
	if (!pasv_start) {
		slippi_ftp_disconnect(&stream_client);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	int h1 = 0, h2 = 0, h3 = 0, h4 = 0, p1 = 0, p2 = 0;
	const char* p = pasv_start + 1;
	
	// Parse PASV values
	while (*p >= '0' && *p <= '9') h1 = h1 * 10 + (*p++ - '0');
	if (*p++ != ',') goto stream_pasv_error;
	while (*p >= '0' && *p <= '9') h2 = h2 * 10 + (*p++ - '0');
	if (*p++ != ',') goto stream_pasv_error;
	while (*p >= '0' && *p <= '9') h3 = h3 * 10 + (*p++ - '0');
	if (*p++ != ',') goto stream_pasv_error;
	while (*p >= '0' && *p <= '9') h4 = h4 * 10 + (*p++ - '0');
	if (*p++ != ',') goto stream_pasv_error;
	while (*p >= '0' && *p <= '9') p1 = p1 * 10 + (*p++ - '0');
	if (*p++ != ',') goto stream_pasv_error;
	while (*p >= '0' && *p <= '9') p2 = p2 * 10 + (*p++ - '0');
	if (*p != ')') goto stream_pasv_error;
	
	if (h1 > 255 || h2 > 255 || h3 > 255 || h4 > 255 || p1 > 255 || p2 > 255) goto stream_pasv_error;
	
	goto stream_pasv_success;
	
stream_pasv_error:
	slippi_ftp_disconnect(&stream_client);
	return SLIPPI_FTP_UPLOAD_FAIL;
	
stream_pasv_success: ;
	
	// Open and connect data connection (with server IP fallback)
	u32 data_ip = (h1 << 24) | (h2 << 16) | (h3 << 8) | h4;
	u16 data_port = (u16)((p1 << 8) | p2);
	stream_upload.data_socket = ftp_open_data_socket(data_ip, data_port);
	if (stream_upload.data_socket < 0) {
		stream_upload.data_socket = -1;
		slippi_ftp_disconnect(&stream_client);
		return SLIPPI_FTP_UPLOAD_FAIL;
	}

	{
		u32 nodelay = 1;
		setsockopt(top_fd, stream_upload.data_socket, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
		diagnostics.tcp.mss_start = tcp_read_mss(stream_upload.data_socket);
		mss_check_timer = read32(HW_TIMER);

		// Send STOR command; compressed/spooled streams use .slpz, uncompressed use raw .slp.
		static char stor_cmd[300];
		_sprintf(stor_cmd, "STOR %s", transfer_path);
		
		send_result = slippi_ftp_send_command(&stream_client, stor_cmd);
		if (send_result != SLIPPI_FTP_SUCCESS) {
			close(top_fd, stream_upload.data_socket);
			stream_upload.data_socket = -1;
			slippi_ftp_disconnect(&stream_client);
			if (send_result == SLIPPI_FTP_CONNECT_FAIL) {
				return SLIPPI_FTP_CONNECT_FAIL;
			}
			return SLIPPI_FTP_UPLOAD_FAIL;
		}
		
		// Read initial response (150 or 125 are both valid preliminary replies)
		response_code = slippi_ftp_read_response(&stream_client);
		if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
			close(top_fd, stream_upload.data_socket);
			stream_upload.data_socket = -1;
			slippi_ftp_disconnect(&stream_client);
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		if (response_code != 150 && response_code != 125) {
			close(top_fd, stream_upload.data_socket);
			stream_upload.data_socket = -1;
			slippi_ftp_disconnect(&stream_client);
			return SLIPPI_FTP_UPLOAD_FAIL;
		}
	}
	
	// Initialize stream state
#if SLIPPI_LAG_MODE != SLIPPI_LAG_MODE_UNCOMPRESSED
	if (!resume_spool)
		slpz_reset();
#endif
	stream_upload.active = 1;
	stream_upload.bytes_uploaded = resume_offset;
	stream_upload.resume_offset = resume_offset;
	stream_upload.last_progress_ticks = read32(HW_TIMER);
	stream_upload.spooled = resume_spool ? 1 : 0;
	stream_upload.client = &stream_client;
	strncpy(stream_upload.remote_filename, remote_path, sizeof(stream_upload.remote_filename) - 1);
	strncpy(stream_upload.local_filepath, local_path, sizeof(stream_upload.local_filepath) - 1);
	
	dbgprintf("FTP Stream: Upload started successfully\r\n");
	return SLIPPI_FTP_SUCCESS;
}

// Stream data to the FTP server
static int slippi_ftp_stream_data_impl(const void* data, u32 size) {
	if (!stream_upload.active || stream_upload.data_socket < 0 || !data || size == 0) {
		return SLIPPI_FTP_ERROR;
	}
	
#if SLIPPI_LAG_MODE == SLIPPI_LAG_MODE_UNCOMPRESSED
	SlippiLagSendBegin();
	int result = transfer_exact(stream_upload.data_socket, (char*)data, size, 1);
	SlippiLagSendEnd();
#else
	SlippiLagCompBegin();
	int result = slpz_write((const u8*)data, size, stream_sink);
	SlippiLagCompEnd();
#endif
	if (result < 0) {
		dbgprintf("FTP Stream: Failed to send data chunk (%d bytes), marking stream as inactive\r\n", size);
		// Mark stream as inactive but don't clean up yet - let finish/cancel handle cleanup
		stream_upload.active = 0;
		return SLIPPI_FTP_UPLOAD_FAIL;
	}
	
	stream_upload.bytes_uploaded += size;
	return SLIPPI_FTP_SUCCESS;
}

static int slippi_ftp_stream_encoded_data_impl(const void* data, u32 size) {
	if (!stream_upload.active || !stream_upload.spooled ||
	    stream_upload.data_socket < 0 || !data || size == 0) {
		return SLIPPI_FTP_ERROR;
	}

	SlippiLagSendBegin();
	int res = transfer_exact(stream_upload.data_socket, (char*)data, size, 1);
	SlippiLagSendEnd();
	if (res < 0) {
		dbgprintf("FTP Stream: Failed to send spooled bytes (%d bytes)\r\n", size);
		stream_upload.active = 0;
		return SLIPPI_FTP_UPLOAD_FAIL;
	}

	stream_upload.bytes_uploaded += size;
	return SLIPPI_FTP_SUCCESS;
}

static int slippi_ftp_try_send_spooled_impl(const void* data, u32 size, u32* out_sent) {
	extern s32 top_fd;
	if (out_sent)
		*out_sent = 0;
	if (!stream_upload.active || !stream_upload.spooled ||
	    stream_upload.data_socket < 0 || !data || size == 0) {
		return SLIPPI_FTP_ERROR;
	}

	SlippiLagSendBegin();
	s32 sent = sendto(top_fd, stream_upload.data_socket, (void*)data, (s32)size, 0);
	SlippiLagSendEnd();

	if (sent > 0) {
		u32 stalled_ms = elapsed_ms(stream_upload.last_progress_ticks);
		if (stalled_ms > diagnostics.max_stall_ms)
			diagnostics.max_stall_ms = stalled_ms;
		stream_upload.last_progress_ticks = read32(HW_TIMER);
		diagnostics.bytes_sent += (u32)sent;
		stream_upload.bytes_uploaded += (u32)sent;
		tcp_restore_mss(stream_upload.data_socket);
		if (out_sent)
			*out_sent = (u32)sent;
		return SLIPPI_FTP_SUCCESS;
	}
	if (sent == -6) {
		u32 stalled_ms = elapsed_ms(stream_upload.last_progress_ticks);
		diagnostics.stalls++;
		diagnostics.eagain_yields++;
		if (!diagnostics.first_stall_err)
			diagnostics.first_stall_err = -6;
		diagnostics.last_socket_error = -6;
		if (stalled_ms >= 30000) {
			diagnostics.cancel_reason = 1;
			diagnostics.abort_reason = SLIPPI_FTP_ABORT_STALL_TIMEOUT;
			if (stalled_ms > diagnostics.max_stall_ms)
				diagnostics.max_stall_ms = stalled_ms;
			diagnostics.net_ip_at_timeout = NetCheckHostIp() ? 1 : 0;
			dbgprintf("FTP Stream: Non-blocking spooled stall timeout after %u ms\r\n", stalled_ms);
			ftp_check_link_on_error(-6);
			stream_upload.active = 0;
			return SLIPPI_FTP_UPLOAD_FAIL;
		}
		return SLIPPI_FTP_SUCCESS;
	}
	if (sent == 0) {
		diagnostics.last_socket_error = 0;
		diagnostics.cancel_reason = 2;
		diagnostics.abort_reason = SLIPPI_FTP_ABORT_PEER_CLOSED;
		dbgprintf("FTP Stream: Connection closed by peer during non-blocking send\r\n");
		stream_upload.active = 0;
		return SLIPPI_FTP_UPLOAD_FAIL;
	}

	diagnostics.stalls++;
	if (!diagnostics.first_stall_err)
		diagnostics.first_stall_err = sent;
	diagnostics.last_socket_error = sent;
	diagnostics.cancel_reason = 1;
	diagnostics.abort_reason = SLIPPI_FTP_ABORT_SOCKET_ERR;
	dbgprintf("FTP Stream: Socket error during non-blocking send (%d)\r\n", sent);
	ftp_check_link_on_error(sent);
	stream_upload.active = 0;
	return SLIPPI_FTP_UPLOAD_FAIL;
}

// Finish the streaming upload
static int slippi_ftp_finish_stream_upload_impl(void) {
	extern s32 top_fd;
	
	if (!stream_upload.active && stream_upload.data_socket < 0) {
		// Already finished or never started
		return SLIPPI_FTP_ERROR;
	}
	
	dbgprintf("FTP Stream: Finishing upload (%d bytes uploaded)\r\n", stream_upload.bytes_uploaded);
	
	// Close data connection
	if (stream_upload.data_socket >= 0) {
		int finish_ok = 1;
#if SLIPPI_LAG_MODE != SLIPPI_LAG_MODE_UNCOMPRESSED
		// Every write was sync-flushed, so a failure here loses no replay data.
		if (stream_upload.active && !stream_upload.spooled)
			finish_ok = (slpz_finish(stream_sink) == 0);
#endif
		if (stream_upload.active && finish_ok)
			ftp_finish_nonblocking_socket(stream_upload.data_socket, 5000, true);
		close(top_fd, stream_upload.data_socket);
		stream_upload.data_socket = -1;
	}
	
	// Only try to read response if we still think we're connected
	if (stream_client.connected) {
		// Read final response
		int response_code = slippi_ftp_read_response(&stream_client);
		if (response_code == SLIPPI_FTP_ERROR || response_code == SLIPPI_FTP_CONNECT_FAIL) {
			dbgprintf("FTP Stream: Lost connection while finishing upload\r\n");
			slippi_ftp_disconnect(&stream_client);
			stream_upload.active = 0;
			stream_upload.spooled = 0;
			stream_upload.resume_offset = 0;
			return SLIPPI_FTP_CONNECT_FAIL;
		}
		if (response_code != 226) {
			dbgprintf("FTP Stream: Transfer completion failed with code %d\r\n", response_code);
			slippi_ftp_disconnect(&stream_client);
			stream_upload.active = 0;
			stream_upload.spooled = 0;
			stream_upload.resume_offset = 0;
			return SLIPPI_FTP_UPLOAD_FAIL;
		}
	} else {
		dbgprintf("FTP Stream: Connection already lost, skipping final response read\r\n");
	}
	
	// Disconnect from FTP server
	slippi_ftp_disconnect(&stream_client);
	stream_upload.active = 0;
	stream_upload.spooled = 0;
	stream_upload.resume_offset = 0;
	
	dbgprintf("FTP Stream: Upload completed successfully\r\n");
	return SLIPPI_FTP_SUCCESS;
}

// Cancel the streaming upload
static void slippi_ftp_cancel_stream_upload_impl(void) {
	extern s32 top_fd;
	
	// A failed send already cleared `active`; still tear the sockets down so
	// the server does not sit on a half-open transfer until its data timeout.
	if (!stream_upload.active && stream_upload.data_socket < 0 && stream_client.socket < 0) {
		return;
	}

	dbgprintf("FTP Stream: Cancelling active upload\r\n");

	// Drop the control connection first, without QUIT. A data-socket close on
	// its own is the FTP "transfer complete" signal and would make the server
	// ingest the truncated file; losing the control channel mid-transfer makes
	// it discard the partial upload instead.
	bool had_both = (stream_client.socket >= 0 && stream_upload.data_socket >= 0 && top_fd >= 0);

	if (stream_client.socket >= 0) {
		if (top_fd >= 0)
			close(top_fd, stream_client.socket);
		stream_client.socket = -1;
	}
	stream_client.connected = 0;
	stream_client.authenticated = 0;

	if (had_both)
		mdelay(250);

	if (stream_upload.data_socket >= 0) {
		if (top_fd >= 0)
			close(top_fd, stream_upload.data_socket);
		stream_upload.data_socket = -1;
	}

	stream_upload.active = 0;
	stream_upload.spooled = 0;
	stream_upload.resume_offset = 0;
}

// Check if streaming upload is active
int slippi_ftp_is_stream_active(void) {
	return stream_upload.active;
}

u32 slippi_ftp_get_resume_offset(void) {
	return stream_upload.resume_offset;
}

static int slippi_ftp_upload_replay_file_impl(const char* local_path, const char* remote_path) {
	if (!ftp_initialized || !slippi_settings || !slippi_settings->ftp_enabled) {
		return SLIPPI_FTP_ERROR;
	}
	if (!local_path || !remote_path || !*local_path || !*remote_path) {
		return SLIPPI_FTP_ERROR;
	}

	// Ensure any stale stream state is cleared before one-shot upload.
	if (stream_upload.active) {
		slippi_ftp_cancel_stream_upload_impl();
	}

	slippi_ftp_client_t client;
	memset(&client, 0, sizeof(client));
	client.socket = -1;

	int result = slippi_ftp_connect(&client, slippi_settings->ftp_server, slippi_settings->ftp_port);
	if (result != SLIPPI_FTP_SUCCESS) {
		return result;
	}

	result = slippi_ftp_authenticate(&client, slippi_settings->ftp_username, slippi_settings->ftp_password);
	if (result != SLIPPI_FTP_SUCCESS) {
		slippi_ftp_disconnect(&client);
		return result;
	}

	result = slippi_ftp_upload_stream_metadata_sidecar(&client, remote_path);
	if (result == SLIPPI_FTP_SUCCESS) {
		result = slippi_ftp_upload_file(&client, local_path, NULL, 0, remote_path);
	}

	slippi_ftp_disconnect(&client);
	return result;
}

void slippi_ftp_reset_diagnostics(void) {
	memset(&diagnostics, 0, sizeof(diagnostics));
	diagnostics.start_result = 1;
	diagnostics.footer_result = 1;
	diagnostics.finish_result = 1;
	diagnostics.fallback_result = 1;
	diagnostics.tcp.raise_result = 1;
	diagnostics.net_ip_at_timeout = -1;
	diagnostics.diag_result = 1;
	diagnostics.diag_stage = 0;
	diagnostics.diag_connect_err = 0;
	diagnostics.first_stall_err = 0;
}

slippi_ftp_diagnostics_t* slippi_ftp_get_diagnostics(void) {
	return &diagnostics;
}

int slippi_ftp_build_diagnostics_json(const SlippiLagSummary* lag_override, const char** out_payload) {
	// Worst case is ~1.5 KB (base fields + tcp + lag + 4 controller ports); server caps at 2048.
	static char diag_payload[2048] ALIGNED(32);
	SlippiControllerProbeState probe;
	int len, ch;
	if (!out_payload)
		return -1;
	sync_before_read((void*)0x13003000, 0x20);
	u32 ios_raw = read32(0x13003000);
	u32 ios_ver = (ios_raw >> 16) & 0xFFFFu;
	u32 ios_rev = ios_raw & 0xFFFFu;
	len = _sprintf(diag_payload,
		"{\"version\":3,\"bytes_sent\":%u,\"stalls\":%u,\"max_stall_ms\":%u,"
		"\"max_backlog\":%u,\"last_socket_error\":%d,\"start_result\":%d,"
		"\"cancel_reason\":%d,\"abort_reason\":%u,\"eagain_yields\":%u,\"footer_result\":%d,\"finish_result\":%d,"
		"\"fallback_result\":%d,\"local_available\":%d,\"game_end_seen\":%u,"
		"\"tcp\":{\"mss_start\":%u,\"mss_min\":%u,\"raises\":%u,"
		"\"raise_result\":%d,\"mss_after_raise\":%u},"
		"\"storage\":{\"usb_ready\":%u,\"slp_ok\":%u,\"spool_ok\":%u,"
		"\"usb_max_write_ms\":%u,\"pending_ftpq_count\":%u},"
		"\"ios_ver\":%u,\"ios_rev\":%u,\"rtc_epoch_suspect\":%u,",
		diagnostics.bytes_sent, diagnostics.stalls, diagnostics.max_stall_ms,
		diagnostics.max_backlog, diagnostics.last_socket_error, diagnostics.start_result,
		diagnostics.cancel_reason, diagnostics.abort_reason, diagnostics.eagain_yields, diagnostics.footer_result, diagnostics.finish_result,
		diagnostics.fallback_result, diagnostics.local_available, diagnostics.game_end_seen,
		diagnostics.tcp.mss_start, diagnostics.tcp.mss_min, diagnostics.tcp.raises,
		diagnostics.tcp.raise_result, diagnostics.tcp.mss_after_raise,
		diagnostics.usb_ready, diagnostics.slp_ok, diagnostics.spool_ok,
		diagnostics.usb_max_write_ms, diagnostics.pending_ftpq_count,
		ios_ver, ios_rev, diagnostics.rtc_epoch_suspect);
#if SLIPPI_LAG_MODE != SLIPPI_LAG_MODE_OFF
	{
		const SlippiLagSummary *ls = lag_override ? lag_override : SlippiLagGetSummary();
		if (ls) {
			len += _sprintf(diag_payload + len,
				"\"lag\":{\"mode\":\"%s\",\"frames\":%u,\"over_20ms\":%u,\"over_25ms\":%u,"
				"\"over_50ms\":%u,\"max_dt_us\":%u,\"drift_ms\":%d,\"max_loop_us\":%u,"
				"\"loop_over_5ms\":%u,\"loop_over_10ms\":%u,\"comp_calls\":%u,"
				"\"max_comp_us\":%u,\"comp_total_ms\":%u,\"max_send_us\":%u,\"csv\":%u},",
				SlippiLagModeName(), ls->frames, ls->over_20ms, ls->over_25ms,
				ls->over_50ms, ls->max_dt_us, ls->drift_ms, ls->max_loop_us,
				ls->loop_over_5ms, ls->loop_over_10ms, ls->comp_calls,
				ls->max_comp_us, ls->comp_total_ms, ls->max_send_us, ls->csv_status);
		}
	}
#else
	(void)lag_override;
#endif
	len += _sprintf(diag_payload + len, "\"controller_ports\":[");
	for (ch = 0; ch < 4; ch++) {
		SlippiGetControllerProbeState(ch, &probe);
		len += _sprintf(diag_payload + len,
			"%s{\"tag\":\"%08x\",\"calls\":%u,\"attempts\":%u,\"rearms\":%u,\"runs\":%u,"
			"\"n_chunks\":%u,\"comcsr\":\"%08x\",\"iobuf0\":\"%08x\",\"cmd_idx\":%d,"
			"\"valid_len\":%u}",
			ch ? "," : "", probe.tag, probe.calls, probe.attempts, probe.rearms, probe.runs,
			probe.n_chunks, probe.comcsr, probe.iobuf0, probe.cmd_idx, probe.valid_len);
	}
	diag_payload[len++] = ']';
	diag_payload[len++] = '}';
	diag_payload[len] = '\0';
	*out_payload = diag_payload;
	return len;
}

static int slippi_ftp_upload_diagnostics_impl(const char* remote_path, const SlippiLagSummary* lag_override) {
	extern s32 top_fd;
	static char filename[256];
	static slippi_ftp_client_t client;
	const char* payload_ptr = NULL;
	int len;
	if (!ftp_initialized || !slippi_settings || !remote_path || !*remote_path || gameState.inGame) {
		diagnostics.diag_stage = gameState.inGame ? 20 : 2;
		diagnostics.diag_result = SLIPPI_FTP_ERROR;
		return SLIPPI_FTP_ERROR;
	}
	if (strlen(remote_path) + sizeof(".diag.json") > sizeof(filename))
		return SLIPPI_FTP_ERROR;
	_sprintf(filename, "%s.diag.json", remote_path);
	len = slippi_ftp_build_diagnostics_json(lag_override, &payload_ptr);
	if (len <= 0 || !payload_ptr) {
		diagnostics.diag_stage = 2;
		diagnostics.diag_result = SLIPPI_FTP_ERROR;
		return SLIPPI_FTP_ERROR;
	}
	// dbgprintf renders into a 256-byte stack buffer, so never pass it the payload.
	dbgprintf("FTP Diagnostics: %d bytes\r\n", len);
	memset(&client, 0, sizeof(client));
	client.socket = -1;
	diagnostic_timer = read32(HW_TIMER);
	diagnostic_upload = true;
	diagnostics.diag_stage = 3;
	int result = slippi_ftp_connect(&client, slippi_settings->ftp_server, slippi_settings->ftp_port);
	if (result == SLIPPI_FTP_SUCCESS) {
		diagnostics.diag_stage = 4;
		result = slippi_ftp_authenticate(&client, slippi_settings->ftp_username, slippi_settings->ftp_password);
	}
	if (result == SLIPPI_FTP_SUCCESS) {
		diagnostics.diag_stage = 5;
		result = slippi_ftp_upload_file(&client, NULL, (const u8*)payload_ptr, (u32)len, filename);
	}
	if (result == SLIPPI_FTP_SUCCESS)
		diagnostics.diag_stage = 6;
	diagnostics.diag_result = result;
	if (client.socket >= 0)
		close(top_fd, client.socket);
	diagnostic_upload = false;
	dbgprintf("FTP Diagnostics: delivery result=%d elapsed_ms=%u\r\n", result, elapsed_ms(diagnostic_timer));
	return result;
}

int slippi_ftp_start_stream_upload(const char* local_path, const char* remote_path) {
	int res;
	ftp_busy = 1;
	if (!NetIsReady()) {
		ftp_busy = 0;
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	res = slippi_ftp_start_stream_upload_impl(local_path, remote_path, 0, true, 0xFFFFFFFFu);
	ftp_busy = 0;
	return res;
}

int slippi_ftp_start_spooled_upload(const char* local_path, const char* remote_path, bool send_metadata, u32 max_resume_offset) {
	int res;
	ftp_busy = 1;
	if (!NetIsReady()) {
		ftp_busy = 0;
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	res = slippi_ftp_start_stream_upload_impl(local_path, remote_path, 1, send_metadata, max_resume_offset);
	ftp_busy = 0;
	return res;
}

int slippi_ftp_stream_data(const void* data, u32 size) {
	int res;
	ftp_busy = 1;
	res = slippi_ftp_stream_data_impl(data, size);
	ftp_busy = 0;
	return res;
}

int slippi_ftp_stream_encoded_data(const void* data, u32 size) {
	int res;
	ftp_busy = 1;
	res = slippi_ftp_stream_encoded_data_impl(data, size);
	ftp_busy = 0;
	return res;
}

int slippi_ftp_try_send_spooled(const void* data, u32 size, u32* out_sent) {
	int res;
	ftp_busy = 1;
	res = slippi_ftp_try_send_spooled_impl(data, size, out_sent);
	ftp_busy = 0;
	return res;
}

int slippi_ftp_finish_stream_upload(void) {
	int res;
	ftp_busy = 1;
	res = slippi_ftp_finish_stream_upload_impl();
	ftp_busy = 0;
	return res;
}

void slippi_ftp_cancel_stream_upload(void) {
	ftp_busy = 1;
	slippi_ftp_cancel_stream_upload_impl();
	ftp_busy = 0;
}

int slippi_ftp_upload_replay_file(const char* local_path, const char* remote_path) {
	int res;
	ftp_busy = 1;
	if (!NetIsReady()) {
		ftp_busy = 0;
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	res = slippi_ftp_upload_replay_file_impl(local_path, remote_path);
	ftp_busy = 0;
	return res;
}

int slippi_ftp_upload_diagnostics_with_lag(const char* remote_path, const SlippiLagSummary* lag_override) {
	int res;
	ftp_busy = 1;
	if (!NetIsReady()) {
		diagnostics.diag_stage = 1;
		diagnostics.diag_result = SLIPPI_FTP_CONNECT_FAIL;
		ftp_busy = 0;
		return SLIPPI_FTP_CONNECT_FAIL;
	}
	res = slippi_ftp_upload_diagnostics_impl(remote_path, lag_override);
	ftp_busy = 0;
	return res;
}

int slippi_ftp_upload_diagnostics(const char* remote_path) {
	return slippi_ftp_upload_diagnostics_with_lag(remote_path, NULL);
}
