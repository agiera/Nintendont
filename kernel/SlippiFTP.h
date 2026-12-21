/*
Slippi FTP Client for Nintendont
Simplified FTP client for uploading replay files
Based on ftpii FTP implementation
*/

#ifndef _SLIPPI_FTP_H_
#define _SLIPPI_FTP_H_

#include "../common/include/Slippi.h"
#include "ff_utf8.h"
#include "global.h"
#include "SlippiLag.h"

// FTP client return codes
#define SLIPPI_FTP_SUCCESS		0
#define SLIPPI_FTP_ERROR		-1
#define SLIPPI_FTP_CONNECT_FAIL	-2
#define SLIPPI_FTP_AUTH_FAIL	-3
#define SLIPPI_FTP_UPLOAD_FAIL	-4

// FTP client state
typedef struct {
    int socket;
    int connected;
    int authenticated;
    char response_buffer[512];
} slippi_ftp_client_t;

// Explicit disconnect / abort reason codes for .diag.json and lag CSV
#define SLIPPI_FTP_ABORT_NONE            0
#define SLIPPI_FTP_ABORT_STALL_TIMEOUT   1
#define SLIPPI_FTP_ABORT_PEER_CLOSED     2
#define SLIPPI_FTP_ABORT_SOCKET_ERR      3
#define SLIPPI_FTP_ABORT_DEADLINE_GAME   4
#define SLIPPI_FTP_ABORT_DEADLINE_BUDGET 5
#define SLIPPI_FTP_ABORT_DEADLINE_MEM    6
#define SLIPPI_FTP_ABORT_FREAD_ERR       7
#define SLIPPI_FTP_ABORT_RING_OVERFLOW   8

// Streaming upload state
typedef struct {
    int active;
    int data_socket;
    char remote_filename[256];
    char local_filepath[256];
    u32 bytes_uploaded;
    u32 resume_offset;
    u32 last_progress_ticks;
    u8 spooled;
    slippi_ftp_client_t* client;
} slippi_ftp_stream_t;

// Public function prototypes
int slippi_ftp_init(void);
void slippi_ftp_cleanup(void);
bool slippi_ftp_is_busy(void);

// Streaming upload functions
int slippi_ftp_start_stream_upload(const char* local_path, const char* remote_path);
int slippi_ftp_start_spooled_upload(const char* local_path, const char* remote_path, bool send_metadata, u32 max_resume_offset);
int slippi_ftp_stream_data(const void* data, u32 size);
int slippi_ftp_stream_encoded_data(const void* data, u32 size);
int slippi_ftp_try_send_spooled(const void* data, u32 size, u32* out_sent);
int slippi_ftp_finish_stream_upload(void);
void slippi_ftp_cancel_stream_upload(void);
int slippi_ftp_is_stream_active(void);
u32 slippi_ftp_get_resume_offset(void);
void slippi_ftp_set_spooled_deadline(u32 budget_ms, u64 mem_read_pos, bool abort_on_game_start);
void slippi_ftp_clear_spooled_deadline(void);

// Upload a finalized replay file in one shot (preserves patched raw_len header).
int slippi_ftp_upload_replay_file(const char* local_path, const char* remote_path);

typedef struct {
    u32 mss_start;
    u32 mss_min;
    u32 raises;
    int raise_result;
    u32 mss_after_raise;
} slippi_ftp_tcp_diagnostics_t;

typedef struct {
    u32 bytes_sent;
    u32 stalls;
    u32 max_stall_ms;
    u32 max_backlog;
    int last_socket_error;
    int start_result;
    int cancel_reason;
    int footer_result;
    int finish_result;
    int fallback_result;
    int local_available;
    u32 game_end_seen;
    slippi_ftp_tcp_diagnostics_t tcp;
    int first_stall_err;
    int net_ip_at_timeout;
    int diag_stage;
    int diag_result;
    int diag_connect_err;
    u32 usb_max_write_ms;
    u32 pending_ftpq_count;
    u32 eagain_yields;
    u8 usb_ready;
    u8 slp_ok;
    u8 spool_ok;
    u8 rtc_epoch_suspect;
    u8 abort_reason;
} slippi_ftp_diagnostics_t;

void slippi_ftp_reset_diagnostics(void);
slippi_ftp_diagnostics_t* slippi_ftp_get_diagnostics(void);
int slippi_ftp_build_diagnostics_json(const SlippiLagSummary* lag_override, const char** out_payload);
int slippi_ftp_upload_diagnostics(const char* remote_path);
int slippi_ftp_upload_diagnostics_with_lag(const char* remote_path, const SlippiLagSummary* lag_override);

#endif /* _SLIPPI_FTP_H_ */