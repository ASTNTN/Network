/*
 * Timing parameters shared by client and server, kept together for tuning.
 * All values are in milliseconds.
 */
#ifndef TIMING_H
#define TIMING_H

// How often each peer sends KEEPALIVE.
#define KEEPALIVE_INTERVAL_MS 1000

// A peer that has sent nothing for this long is considered dead.
#define KEEPALIVE_TIMEOUT_MS  60000

// How long the server holds a game for a player whose connection dropped
// mid-game (TEMPORARILY_DISCONNECTED) before counting it as a forfeit.
#define RECONNECT_GRACE_MS    60000

// Once a message's first byte arrives, the rest must arrive within this
// time, or the connection is considered dead.
#define MESSAGE_TIMEOUT_MS    10000

// After sending its last message (END, DISCONNECT, a refusal), a peer
// waits up to this long for the other side to close before closing itself,
// so the last message isn't lost to a TCP reset (see close_gracefully()).
#define CLOSE_LINGER_MS       5000

// The same for the server's main thread when it refuses a connection; kept
// short because the main thread also runs the grace timers.
#define REFUSE_LINGER_MS      200

// Longest wait in poll() before a thread checks its other duties
// (outbox flags, ownership, clocks, keepalives).
#define POLL_MS               50

#endif
