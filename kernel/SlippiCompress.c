// .slpz encoder: per-player XOR delta of frame events, then greedy LZ77 with
// fixed-Huffman DEFLATE blocks. Must match backend/app/services/slpz.py in
// slippi-replay-hosting-server.
#include "SlippiCompress.h"

#define WSIZE 4096
#define HBITS 11
#define HSIZE (1 << HBITS)
#define MIN_MATCH 3
#define MAX_MATCH 258
#define OUT_SIZE 2048

#define HEADER_LEN 15
#define DELTA_MAX_PAYLOAD 128
#define DELTA_FIRST_BYTE 6
#define CMD_EVENT_PAYLOADS 0x35
#define CMD_PRE_FRAME 0x37
#define CMD_POST_FRAME 0x38
#define NO_SLOT 0xFF

enum { D_HEADER, D_EXPECT_CMD, D_SIZES_LEN, D_SIZES, D_IN_EVENT, D_PASS };

static struct {
	u8 state;
	u8 cmd;
	u8 player;
	u8 slot;
	u8 triplet[3];
	u8 triplet_len;
	u8 sizes_known;
	u16 pos;
	u16 index;
	u16 remaining;
	u16 have;
	u16 sizes[256];
	u8 frame[2][4];
	u8 prev[16][DELTA_MAX_PAYLOAD];
} delta;

// Window positions are stored +1 so 0 means "none".
// Direct 1-probe hash table (12 KB total with window) fits in ARM926 16 KB D-cache.
static u8 window[2 * WSIZE];
static u16 head[HSIZE];
static u32 strstart;

static u8 out[OUT_SIZE];
static u32 out_len;
static u32 bitbuf;
static u32 bitcnt;
static int sink_error;

static const u8 rev8[256] = {
	0x00, 0x80, 0x40, 0xC0, 0x20, 0xA0, 0x60, 0xE0, 0x10, 0x90, 0x50, 0xD0, 0x30, 0xB0, 0x70, 0xF0,
	0x08, 0x88, 0x48, 0xC8, 0x28, 0xA8, 0x68, 0xE8, 0x18, 0x98, 0x58, 0xD8, 0x38, 0xB8, 0x78, 0xF8,
	0x04, 0x84, 0x44, 0xC4, 0x24, 0xA4, 0x64, 0xE4, 0x14, 0x94, 0x54, 0xD4, 0x34, 0xB4, 0x74, 0xF4,
	0x0C, 0x8C, 0x4C, 0xCC, 0x2C, 0xAC, 0x6C, 0xEC, 0x1C, 0x9C, 0x5C, 0xDC, 0x3C, 0xBC, 0x7C, 0xFC,
	0x02, 0x82, 0x42, 0xC2, 0x22, 0xA2, 0x62, 0xE2, 0x12, 0x92, 0x52, 0xD2, 0x32, 0xB2, 0x72, 0xF2,
	0x0A, 0x8A, 0x4A, 0xCA, 0x2A, 0xAA, 0x6A, 0xEA, 0x1A, 0x9A, 0x5A, 0xDA, 0x3A, 0xBA, 0x7A, 0xFA,
	0x06, 0x86, 0x46, 0xC6, 0x26, 0xA6, 0x66, 0xE6, 0x16, 0x96, 0x56, 0xD6, 0x36, 0xB6, 0x76, 0xF6,
	0x0E, 0x8E, 0x4E, 0xCE, 0x2E, 0xAE, 0x6E, 0xEE, 0x1E, 0x9E, 0x5E, 0xDE, 0x3E, 0xBE, 0x7E, 0xFE,
	0x01, 0x81, 0x41, 0xC1, 0x21, 0xA1, 0x61, 0xE1, 0x11, 0x91, 0x51, 0xD1, 0x31, 0xB1, 0x71, 0xF1,
	0x09, 0x89, 0x49, 0xC9, 0x29, 0xA9, 0x69, 0xE9, 0x19, 0x99, 0x59, 0xD9, 0x39, 0xB9, 0x79, 0xF9,
	0x05, 0x85, 0x45, 0xC5, 0x25, 0xA5, 0x65, 0xE5, 0x15, 0x95, 0x55, 0xD5, 0x35, 0xB5, 0x75, 0xF5,
	0x0D, 0x8D, 0x4D, 0xCD, 0x2D, 0xAD, 0x6D, 0xED, 0x1D, 0x9D, 0x5D, 0xDD, 0x3D, 0xBD, 0x7D, 0xFD,
	0x03, 0x83, 0x43, 0xC3, 0x23, 0xA3, 0x63, 0xE3, 0x13, 0x93, 0x53, 0xD3, 0x33, 0xB3, 0x73, 0xF3,
	0x0B, 0x8B, 0x4B, 0xCB, 0x2B, 0xAB, 0x6B, 0xEB, 0x1B, 0x9B, 0x5B, 0xDB, 0x3B, 0xBB, 0x7B, 0xFB,
	0x07, 0x87, 0x47, 0xC7, 0x27, 0xA7, 0x67, 0xE7, 0x17, 0x97, 0x57, 0xD7, 0x37, 0xB7, 0x77, 0xF7,
	0x0F, 0x8F, 0x4F, 0xCF, 0x2F, 0xAF, 0x6F, 0xEF, 0x1F, 0x9F, 0x5F, 0xDF, 0x3F, 0xBF, 0x7F, 0xFF,
};

static const u16 len_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
	35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const u8 len_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
	3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const u16 dist_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
	257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const u8 dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
	7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static void flush_out(slpz_sink_t sink)
{
	if (out_len && !sink_error && sink(out, out_len) < 0)
		sink_error = 1;
	out_len = 0;
}

static void put_bits(u32 value, u32 nbits, slpz_sink_t sink)
{
	bitbuf |= value << bitcnt;
	bitcnt += nbits;
	while (bitcnt >= 8) {
		out[out_len++] = (u8)bitbuf;
		bitbuf >>= 8;
		bitcnt -= 8;
		if (out_len == OUT_SIZE)
			flush_out(sink);
	}
}

// Huffman codes are packed most-significant bit first.
static void put_symbol(u32 sym, slpz_sink_t sink)
{
	if (sym < 144)
		put_bits(rev8[0x30 + sym], 8, sink);
	else if (sym < 256)
		put_bits(((u32)rev8[(0x190 + sym - 144) & 0xFF] << 1) | 1u, 9, sink);
	else if (sym < 280)
		put_bits(rev8[sym - 256] >> 1, 7, sink);
	else
		put_bits(rev8[0xC0 + sym - 280], 8, sink);
}

static void put_match(u32 length, u32 dist, slpz_sink_t sink)
{
	u32 i = 28, j = 29;
	while (len_base[i] > length)
		i--;
	put_symbol(257 + i, sink);
	if (len_extra[i])
		put_bits(length - len_base[i], len_extra[i], sink);
	while (dist_base[j] > dist)
		j--;
	put_bits(rev8[j] >> 3, 5, sink);
	if (dist_extra[j])
		put_bits(dist - dist_base[j], dist_extra[j], sink);
}

static inline u32 hash_at(u32 p)
{
	u32 h = ((u32)window[p] << 16) | ((u32)window[p + 1] << 8) | window[p + 2];
	return (h * 2654435761u) >> (32 - HBITS);
}

static void slide(void)
{
	u32 i;
	memcpy(window, window + WSIZE, WSIZE);
	for (i = 0; i < HSIZE; i++)
		head[i] = head[i] > WSIZE ? head[i] - WSIZE : 0;
	strstart -= WSIZE;
}

static u8 delta_start_event(u8 byte)
{
	u16 size;
	if (!delta.sizes_known) {
		delta.state = byte == CMD_EVENT_PAYLOADS ? D_SIZES_LEN : D_PASS;
		return byte;
	}
	size = delta.sizes[byte];
	if (!size) {
		delta.state = D_PASS;
		return byte;
	}
	delta.cmd = byte;
	delta.remaining = size;
	delta.index = 0;
	delta.slot = NO_SLOT;
	delta.state = D_IN_EVENT;
	return byte;
}

static u8 delta_event_byte(u8 byte)
{
	u16 index = delta.index;
	u8 slot = delta.slot;
	if (delta.cmd == CMD_PRE_FRAME || delta.cmd == CMD_POST_FRAME) {
		if (index < 4) {
			u8 original = byte;
			byte ^= delta.frame[delta.cmd - CMD_PRE_FRAME][index];
			delta.frame[delta.cmd - CMD_PRE_FRAME][index] = original;
		} else if (index == 4) {
			delta.player = byte;
		} else if (index == 5) {
			if (delta.player < 4 && byte < 2 && delta.sizes[delta.cmd] <= DELTA_MAX_PAYLOAD)
				delta.slot = (u8)((delta.cmd - CMD_PRE_FRAME) * 8 + delta.player * 2 + byte);
		} else if (index >= DELTA_FIRST_BYTE && slot != NO_SLOT) {
			u8 original = byte;
			if (delta.have & (1u << slot))
				byte ^= delta.prev[slot][index];
			delta.prev[slot][index] = original;
		}
	}
	delta.index++;
	if (--delta.remaining == 0) {
		if (delta.slot != NO_SLOT)
			delta.have |= (u16)(1u << delta.slot);
		delta.state = D_EXPECT_CMD;
	}
	return byte;
}

static u8 delta_byte(u8 byte)
{
	switch (delta.state) {
	case D_HEADER:
		if (++delta.pos == HEADER_LEN)
			delta.state = D_EXPECT_CMD;
		return byte;
	case D_EXPECT_CMD:
		return delta_start_event(byte);
	case D_SIZES_LEN:
		delta.sizes[CMD_EVENT_PAYLOADS] = byte;
		delta.remaining = byte ? byte - 1 : 0;
		delta.triplet_len = 0;
		delta.sizes_known = 1;
		delta.state = delta.remaining ? D_SIZES : D_EXPECT_CMD;
		return byte;
	case D_SIZES:
		delta.triplet[delta.triplet_len++] = byte;
		if (delta.triplet_len == 3) {
			delta.sizes[delta.triplet[0]] = (u16)((delta.triplet[1] << 8) | delta.triplet[2]);
			delta.triplet_len = 0;
		}
		if (--delta.remaining == 0)
			delta.state = D_EXPECT_CMD;
		return byte;
	case D_IN_EVENT:
		return delta_event_byte(byte);
	default:
		return byte;
	}
}

static void compress_range(u32 start, u32 end, slpz_sink_t sink)
{
	u32 p = start;
	while (p < end) {
		u32 best = 0, best_pos = 0;
		if (p + MIN_MATCH <= end) {
			u32 h = hash_at(p);
			u32 cand = head[h];
			head[h] = (u16)(p + 1);
			if (cand && p - (cand - 1) < WSIZE) {
				const u8* a = window + cand - 1;
				const u8* b = window + p;
				if (a[0] == b[0] && a[1] == b[1] && a[2] == b[2]) {
					u32 limit = end - p > MAX_MATCH ? MAX_MATCH : end - p;
					u32 n = 3;
					while (n < limit && a[n] == b[n])
						n++;
					best = n;
					best_pos = cand - 1;
				}
			}
		}
		if (best >= MIN_MATCH) {
			put_match(best, p - best_pos, sink);
			p += best;
			if (p >= 2 && p + MIN_MATCH <= end)
				head[hash_at(p - 2)] = (u16)(p - 1);
		} else {
			put_symbol(window[p], sink);
			p++;
		}
	}
}

void slpz_reset(void)
{
	memset(&delta, 0, sizeof(delta));
	memset(head, 0, sizeof(head));
	strstart = 0;
	out_len = 0;
	bitbuf = 0;
	bitcnt = 0;
	sink_error = 0;
}

int slpz_write(const u8* data, u32 len, slpz_sink_t sink)
{
	put_bits(1 << 1, 3, sink);  // BFINAL=0, BTYPE=01 (fixed Huffman)
	while (len) {
		u32 n, i;
		if (strstart == 2 * WSIZE)
			slide();
		n = 2 * WSIZE - strstart;
		if (n > len)
			n = len;
		for (i = 0; i < n; i++)
			window[strstart + i] = delta_byte(data[i]);
		compress_range(strstart, strstart + n, sink);
		strstart += n;
		data += n;
		len -= n;
	}
	put_symbol(256, sink);
	// Sync flush: an empty stored block ends on a byte boundary.
	put_bits(0, 3, sink);
	if (bitcnt)
		put_bits(0, 8 - bitcnt, sink);
	put_bits(0x0000, 16, sink);
	put_bits(0xFFFF, 16, sink);
	flush_out(sink);
	return sink_error ? -1 : 0;
}

int slpz_finish(slpz_sink_t sink)
{
	put_bits(1 | (1 << 1), 3, sink);  // BFINAL=1, BTYPE=01
	put_symbol(256, sink);
	if (bitcnt)
		put_bits(0, 8 - bitcnt, sink);
	flush_out(sink);
	return sink_error ? -1 : 0;
}
