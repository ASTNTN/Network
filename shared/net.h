/*
 * Message framing and socket helpers shared by client and server.
 *
 * Reading follows the framing rule in sprint_1_protocol.md: the
 * header byte gives the message type, PAYLOAD_SIZE[] the fixed payload,
 * and payload_extra() the bytes that follow START's prefix.
 */
#ifndef NET_H
#define NET_H

#include <stddef.h>
#include "protocol.h"

// Milliseconds from a monotonic clock.
long long now_ms(void);

// Send one whole message (header + payload). Blocks until it is sent.
// Returns 0, or -1 if the connection failed.
int send_msg(int fd, u8 type, const void *payload, size_t len);

// As send_msg(), but never blocks: returns -1 if it can't send at once.
int send_msg_nowait(int fd, u8 type, const void *payload, size_t len);

// Close a connection after sending our last message without losing it.
// close() with unread bytes in the receive buffer (e.g. a keepalive) makes
// TCP send a reset and discard anything still queued to send, such as an END
// held back by Nagle's algorithm on a slow link. Instead: send FIN after the
// data (shutdown), read and discard until the peer closes or `timeout_ms`
// passes, then close.
void close_gracefully(int fd, int timeout_ms);

// One complete message.
struct Msg {
	u8 type;
	size_t len;                  // Payload bytes
	u8 payload[START_MAX_SIZE];
};

// Accumulates bytes from a stream socket and splits them into messages.
struct Reader {
	u8 data[4096];
	size_t len;
	long long first_byte_ms; // When the oldest unread byte arrived
};

enum ReadStatus {
	READ_NONE,       // No complete message buffered
	READ_MSG,        // A message was written to *out
	READ_BAD_TYPE,   // The next header byte is >= MSG_COUNT (fatal)
	READ_BAD_LENGTH  // A START prefix announced more than START_MAX_PIECES placements (fatal);
	                 // out->type and the prefix in out->payload are filled in
};

void reader_init(struct Reader *r);

// Read whatever the socket has without blocking. Returns the number of
// bytes read (0 if none were waiting), or -1 on EOF (errno set to 0) or
// a socket error (errno set, e.g. ECONNRESET).
int reader_fill(struct Reader *r, int fd);

// Take the next complete message from the buffer.
enum ReadStatus reader_next(struct Reader *r, struct Msg *out);

// Whether a partially received message has waited longer than
// MESSAGE_TIMEOUT_MS since its first byte.
int reader_expired(const struct Reader *r, long long now);

// Short human-readable name of a message type.
const char *msg_name(u8 type);

// Human-readable description of an ERROR code.
const char *error_str(u8 code);

// One-line summary of a message for verbose logs: its name and the
// fields that matter (e.g. "MOVE e2e4", "GO 598 s"). Tokens are not shown.
void msg_describe(u8 type, const u8 *payload, size_t len, char *buf, size_t cap);

#endif
