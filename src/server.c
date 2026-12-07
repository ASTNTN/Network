/*
 * Fairy Chess server.
 *
 * Implements the server FSM (sprint_1_fsm.md) with the threading
 * design in sprint_2_concurrency.md: the main thread runs the match
 * lifecycle (WAIT_P1, WAIT_P2, INIT, FINISH, CLEANUP) and refuses extra
 * connections; one worker per client does all of that client's socket I/O
 * and plays TURN/CLASSIFY while it owns the game state.
 *
 * A client whose connection drops mid-game (EOF, TCP error, keepalive
 * timeout) is TEMPORARILY_DISCONNECTED (SLOT_AWAY): the game is held for
 * RECONNECT_GRACE_MS. The main thread reads the CONNECT of a returning
 * client, checks its ID and session token, and hands the socket to the
 * absent slot's worker, which replays the game (STATE_RESUME).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "cli.h"
#include "engine.h"
#include "net.h"
#include "timing.h"

/* ---- Shared state (sprint_2_concurrency.md, Shared State) ---- */

enum { MAIN, CLIENT_1, CLIENT_2 }; // Ownership values

enum { // Client liveness
	SLOT_EMPTY,
	SLOT_CONNECTED,
	SLOT_JOINED,
	SLOT_AWAY,  // TEMPORARILY_DISCONNECTED: mid-game drop, held for RECONNECT_GRACE_MS
	SLOT_DEAD
};

enum { // Pending outgoing messages, sent in this order
	PEND_START      = 1 << 0,
	PEND_UPDATE     = 1 << 1,
	PEND_GO         = 1 << 2,
	PEND_DRAW       = 1 << 3,
	PEND_END        = 1 << 4,
	PEND_DISCONNECT = 1 << 5,
	PEND_RESUME     = 1 << 6, // Adopt rejoin_fd and replay the game (handled first)
	PEND_STATUS     = 1 << 7  // Tell this client whether its opponent is away or back
};

struct Outbox {
	struct Start start;
	struct End end;
};

struct Slot {
	int sock;            // Written by main before the worker starts, then used only by the worker
	u8 id[ID_MAX_SIZE];  // Written by the worker before it stores SLOT_JOINED
	_Atomic u8 liveness;
	_Atomic u8 pending;
	struct Outbox outbox;
	u8 token[TOKEN_SIZE];          // Session token sent in ACCEPT; written before SLOT_JOINED
	_Atomic long long away_since;  // When the slot became SLOT_AWAY
	_Atomic int rejoin_fd;         // Socket of a returning client, for PEND_RESUME; -1 if none
	pthread_t thread;    // Main thread only
	int running;         // Main thread only: whether `thread` must be joined
};

#define TIE (-1)

static _Atomic u8 owner;
static struct Slot slots[2];
static _Atomic uint32_t draw_state; // Turn << 2 | offer bit per slot
static _Atomic u8 config_tie;
static _Atomic u8 abandon_tie; // Both players were away when a grace period ran out
static atomic_flag join_lock = ATOMIC_FLAG_INIT;

// Every accepted move, in order. Append-only during a game: the owning
// worker writes history[history_len] and then stores history_len (release),
// so any worker can replay history[0..history_len) after an acquire load.
#define HISTORY_MAX 65535 // Moves are counted in two bytes; the clocks end a game long before this
static struct Update history[HISTORY_MAX];
static _Atomic unsigned history_len;

// Owned game state: accessed only by the thread whose value is in `owner`.
static struct Game game;
static u8 color_of[2];          // Each slot's colour (written by main before the game)
static _Atomic unsigned clock_left[2];  // Remaining seconds per slot; read by a resuming worker
static _Atomic long long turn_start;    // When the ACTIVE slot's GO was sent
static int winner;              // Slot index, or TIE

static volatile sig_atomic_t exit_requested;
static int exit_noted; // Main thread only

static void on_sigint(int sig)
{
	(void)sig;
	exit_requested = 1;
}

/* ---- Logging ---- */

static int verbose;        // -v: also log protocol events (set before any thread starts)
static long long start_ms; // For the elapsed time on verbose lines

// How often a silent peer is reported in verbose mode.
#define SILENCE_REPORT_MS 5000

static pthread_mutex_t log_lock = PTHREAD_MUTEX_INITIALIZER;

static void log_line(int detail, const char *fmt, va_list ap)
{
	pthread_mutex_lock(&log_lock);
	if (detail) {
		long long t = now_ms() - start_ms;
		printf("[server +%lld.%03lld] ", t / 1000, t % 1000);
	} else {
		fputs("[server] ", stdout);
	}
	vprintf(fmt, ap);
	fputc('\n', stdout);
	fflush(stdout);
	pthread_mutex_unlock(&log_lock);
}

static void log_msg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void log_msg(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	log_line(0, fmt, ap);
	va_end(ap);
}

// Verbose-mode event: printed only with -v, with the time since startup.
static void vlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vlog(const char *fmt, ...)
{
	if (!verbose)
		return;
	va_list ap;
	va_start(ap, fmt);
	log_line(1, fmt, ap);
	va_end(ap);
}

// "ip:port" of a socket's peer, for logs.
static void peer_name(int fd, char *buf, size_t cap)
{
	struct sockaddr_in a;
	socklen_t len = sizeof a;
	char ip[INET_ADDRSTRLEN] = "?";
	if (getpeername(fd, (struct sockaddr *)&a, &len) == 0 && a.sin_family == AF_INET) {
		inet_ntop(AF_INET, &a.sin_addr, ip, sizeof ip);
		snprintf(buf, cap, "%s:%u", ip, ntohs(a.sin_port));
	} else {
		snprintf(buf, cap, "unknown peer");
	}
}

// Verbose trace of one message; keepalives are left out (one per second each way).
static void trace_msg(const char *who, const char *dir, u8 type, const void *payload, size_t len)
{
	if (!verbose || type == MSG_KEEPALIVE)
		return;
	char text[160];
	msg_describe(type, payload, len, text, sizeof text);
	vlog("%s %s %s", who, dir, text);
}

static const char *slot_name(int i)
{
	return slots[i].id[0] ? (const char *)slots[i].id : (i == 0 ? "slot 1" : "slot 2");
}

static void queue(int i, u8 flags)
{
	atomic_fetch_or_explicit(&slots[i].pending, flags, memory_order_release);
}

static int owns(u8 me)
{
	return atomic_load_explicit(&owner, memory_order_acquire) == me;
}

static uint32_t draw_turn(void)
{
	return (uint32_t)(game.ply & 0xFFFF);
}

static u8 liveness(int i)
{
	return atomic_load_explicit(&slots[i].liveness, memory_order_acquire);
}

// Seconds slot `i` has left, counting the running turn if it is that slot's (at least 1).
static unsigned time_left(int i)
{
	long long left = clock_left[i];
	if (atomic_load_explicit(&owner, memory_order_acquire) == CLIENT_1 + i)
		left -= (now_ms() - turn_start) / 1000;
	return left < 1 ? 1 : (unsigned)left;
}

// Symbolic name of an errno value. Portable stand-in for glibc's
// strerrorname_np (absent from musl, e.g. Alpine): covers the errors a
// socket read/write/poll can report, NULL otherwise.
static const char *errno_name(int e)
{
	switch (e) {
#define E(x) case x: return #x;
	E(EAGAIN) E(EBADF) E(ECONNABORTED) E(ECONNREFUSED) E(ECONNRESET)
	E(EFAULT) E(EHOSTDOWN) E(EHOSTUNREACH) E(EINTR) E(EINVAL) E(EIO)
	E(EMFILE) E(EMSGSIZE) E(ENETDOWN) E(ENETRESET) E(ENETUNREACH)
	E(ENFILE) E(ENOBUFS) E(ENOMEM) E(ENOTCONN) E(ENOTSOCK) E(EPIPE)
	E(EPROTO) E(ETIMEDOUT)
#if EWOULDBLOCK != EAGAIN
	E(EWOULDBLOCK)
#endif
#undef E
	default: return NULL;
	}
}

// Describe the last socket failure: errno is 0 after an orderly close (EOF).
static void describe_errno(char *buf, size_t cap, const char *what)
{
	int e = errno;
	if (e == 0) {
		snprintf(buf, cap, "%s: connection closed by peer (EOF)", what);
	} else {
		const char *name = errno_name(e);
		if (name)
			snprintf(buf, cap, "%s: %s (%s)", what, strerror(e), name);
		else
			snprintf(buf, cap, "%s: %s (errno %d)", what, strerror(e), e);
	}
}

/* ---- Worker ---- */

struct Worker {
	int i, opp;
	u8 me;               // CLIENT_1 or CLIENT_2
	int sock;
	int alive;           // Socket I/O still allowed
	int in_game;         // Between sending START and END: DRAW and Configuration ERRORs count
	int clock_running;   // This client's turn has started (GO sent, or due while away)
	unsigned sent_moves; // History entries already sent to this client as UPDATE
	long long last_rx, last_keepalive;
	long long next_silence_report; // Verbose: when to next report that nothing has arrived
	struct Reader rd;
};

// Whether the game must end tied regardless of who disconnected. Each flag is
// set (release) before any slot it concerns is marked SLOT_DEAD.
static int forced_tie(void)
{
	return atomic_load_explicit(&config_tie, memory_order_acquire)
	       || atomic_load_explicit(&abandon_tie, memory_order_acquire);
}

// Record the result and hand ownership to MAIN. Caller must own the game state.
static void end_game(struct Worker *w, int result)
{
	winner = result;
	w->clock_running = 0;
	vlog("%s: game decided (%s); state handed to the main thread for FINISH", slot_name(w->i),
	     result == TIE ? "tie" : slot_name(result));
	atomic_store_explicit(&owner, MAIN, memory_order_release);
}

/*
 * The client's connection is gone. A `resumable` loss (EOF, TCP error,
 * timeout) during a game holds the game: SLOT_AWAY, and the opponent is
 * told. Anything else (DISCONNECT, fatal error, not in a game) is SLOT_DEAD.
 */
static void client_lost(struct Worker *w, const char *why, int resumable)
{
	if (!w->alive)
		return;
	if (w->sock >= 0)
		close(w->sock);
	w->alive = 0;
	if (resumable && w->in_game) {
		atomic_fetch_and_explicit(&draw_state, ~3u, memory_order_acq_rel); // Offers lapse
		atomic_store_explicit(&slots[w->i].away_since, now_ms(), memory_order_relaxed);
		atomic_store_explicit(&slots[w->i].liveness, SLOT_AWAY, memory_order_release);
		log_msg("%s: %s", slot_name(w->i), why);
		log_msg("%s is TEMPORARILY_DISCONNECTED: game state preserved in memory for %d s "
		        "(%u moves played, %s to move, clocks %s %u s / %s %u s)",
		        slot_name(w->i), RECONNECT_GRACE_MS / 1000,
		        atomic_load_explicit(&history_len, memory_order_acquire),
		        atomic_load_explicit(&owner, memory_order_acquire) == w->me ? slot_name(w->i) : slot_name(w->opp),
		        slot_name(0), time_left(0), slot_name(1), time_left(1));
		queue(w->opp, PEND_STATUS);
	} else {
		log_msg("%s: %s", slot_name(w->i), why);
		atomic_store_explicit(&slots[w->i].liveness, SLOT_DEAD, memory_order_release);
	}
}

static void client_dead(struct Worker *w, const char *why)
{
	client_lost(w, why, 0);
}

static void send_or_die(struct Worker *w, u8 type, const void *payload, size_t len)
{
	if (!w->alive)
		return;
	trace_msg(slot_name(w->i), "<-", type, payload, len);
	long long t = now_ms();
	if (send_msg(w->sock, type, payload, len) < 0) {
		char why[128];
		describe_errno(why, sizeof why, "send failed");
		client_lost(w, why, 1);
		return;
	}
	if (now_ms() - t >= 1000) // The socket's send buffer was full: the peer isn't acknowledging
		vlog("%s: sending %s blocked for %lld ms", slot_name(w->i), msg_name(type), now_ms() - t);
}

// Send every move this client hasn't seen yet.
static void send_history(struct Worker *w)
{
	unsigned len = atomic_load_explicit(&history_len, memory_order_acquire);
	while (w->sent_moves < len)
		send_or_die(w, MSG_UPDATE, &history[w->sent_moves++], sizeof(struct Update));
}

static void send_error(struct Worker *w, u8 code)
{
	struct Error e = {code};
	send_or_die(w, MSG_ERROR, &e, sizeof e);
}

// Fatal error: ERROR, then DISCONNECT, then close (sprint_1_protocol.md, Fatal Errors).
static void fatal_error(struct Worker *w, u8 code, const char *why)
{
	send_error(w, code);
	send_or_die(w, MSG_DISCONNECT, NULL, 0);
	if (w->alive) {
		close_gracefully(w->sock, CLOSE_LINGER_MS);
		w->sock = -1;
	}
	client_dead(w, why);
}

static void send_go(struct Worker *w, unsigned seconds)
{
	struct Go go;
	be16_set(go.time, seconds);
	send_or_die(w, MSG_GO, &go, sizeof go);
}

// New-turn GO from the outbox. The worker owns the game state here.
// While the client is away the clock still starts; the GO is sent on resume.
static void begin_turn(struct Worker *w)
{
	if (!owns(w->me))
		return;
	if (clock_left[w->i] == 0) { // Charged to zero by the one-second minimum
		log_msg("%s has no time left", slot_name(w->i));
		end_game(w, w->opp);
		return;
	}
	send_go(w, clock_left[w->i]);
	turn_start = now_ms();
	w->clock_running = 1;
}

// PEND_RESUME: adopt the returning client's socket and replay the game to it.
static void resume(struct Worker *w)
{
	int fd = atomic_exchange_explicit(&slots[w->i].rejoin_fd, -1, memory_order_acq_rel);
	if (fd < 0)
		return;
	w->sock = fd;
	w->alive = 1;
	w->in_game = 1;
	w->last_rx = w->last_keepalive = now_ms();
	w->next_silence_report = w->last_rx + SILENCE_REPORT_MS;
	reader_init(&w->rd);

	unsigned len = atomic_load_explicit(&history_len, memory_order_acquire);
	struct StateResume r = {0};
	memcpy(r.id, slots[w->opp].id, ID_MAX_SIZE);
	r.color = color_of[w->i];
	be16_set(r.my_clock, time_left(w->i));
	be16_set(r.opp_clock, time_left(w->opp));
	be16_set(r.moves, len);
	send_or_die(w, MSG_STATE_RESUME, &r, sizeof r);
	struct Start *s = &slots[w->i].outbox.start;
	send_or_die(w, MSG_START, s, start_payload_size(s->count));
	w->sent_moves = 0;
	send_history(w);
	log_msg("%s reconnected: socket re-attached, sent STATE_RESUME (%u moves replayed, clocks %u s / %u s)",
	        slot_name(w->i), len, time_left(w->i), time_left(w->opp));
	if (owns(w->me) && w->clock_running)
		send_go(w, time_left(w->i));
	queue(w->opp, PEND_STATUS);
}

static void send_status(struct Worker *w)
{
	struct OpponentStatus st = {0};
	u8 l = liveness(w->opp);
	if (!w->in_game || l == SLOT_DEAD)
		return; // END follows instead
	if (l == SLOT_AWAY) {
		long long left = RECONNECT_GRACE_MS
		                 - (now_ms() - atomic_load_explicit(&slots[w->opp].away_since, memory_order_relaxed));
		st.status = OPP_AWAY;
		be16_set(st.grace, left < 0 ? 0 : (unsigned)(left / 1000));
	} else {
		st.status = OPP_RECONNECTED;
	}
	send_or_die(w, MSG_OPPONENT_STATUS, &st, sizeof st);
}

static void flush_outbox(struct Worker *w)
{
	u8 p = atomic_exchange_explicit(&slots[w->i].pending, 0, memory_order_acquire);
	struct Outbox *o = &slots[w->i].outbox;

	if (p & PEND_RESUME)
		resume(w);
	if ((p & PEND_START) && w->alive) {
		send_or_die(w, MSG_START, &o->start, start_payload_size(o->start.count));
		w->in_game = 1;
	}
	if (p & PEND_UPDATE)
		send_history(w);
	if (p & PEND_GO)
		begin_turn(w);
	if (p & PEND_DRAW) {
		// Forward the opponent's offer only if it still stands
		uint32_t st = atomic_load_explicit(&draw_state, memory_order_acquire);
		if (st & (1u << w->opp)) {
			struct Draw d;
			be16_set(d.turn, st >> 2);
			send_or_die(w, MSG_DRAW, &d, sizeof d);
		}
	}
	if ((p & PEND_STATUS) && w->alive)
		send_status(w);
	if (p & PEND_END) {
		send_or_die(w, MSG_END, &o->end, sizeof o->end);
		w->in_game = 0;
	}
	if (p & PEND_DISCONNECT) {
		vlog("%s: worker stopping (CLEANUP)", slot_name(w->i));
		if (w->alive) {
			trace_msg(slot_name(w->i), "<-", MSG_DISCONNECT, NULL, 0);
			send_msg(w->sock, MSG_DISCONNECT, NULL, 0);
			close_gracefully(w->sock, CLOSE_LINGER_MS); // END must not be lost to a reset
			w->alive = 0;
		}
		pthread_exit(NULL);
	}
}

// Worker loop step 2 (and the dead-worker rule in Disconnects & Forfeits).
static void check_game_end(struct Worker *w)
{
	if (!owns(w->me))
		return;
	if (forced_tie()) {
		end_game(w, TIE);
	} else if (liveness(w->opp) == SLOT_DEAD) { // Not SLOT_AWAY: that game is held
		// The flag is set before the slot is marked dead, so re-reading it is enough
		end_game(w, forced_tie() ? TIE : w->i);
	} else if ((atomic_load_explicit(&draw_state, memory_order_acquire) & 3u) == 3u) {
		log_msg("Draw agreed");
		end_game(w, TIE);
	} else if (!w->alive && liveness(w->i) == SLOT_DEAD) {
		end_game(w, forced_tie() ? TIE : w->opp);
	} else if (w->clock_running && now_ms() - turn_start >= (long long)clock_left[w->i] * 1000) {
		log_msg("%s ran out of time", slot_name(w->i));
		end_game(w, w->opp);
	}
}

static void handle_connect(struct Worker *w, const struct Msg *m)
{
	struct Connect c;
	memcpy(&c, m->payload, sizeof c);

	if (!player_id_valid(c.id)) {
		send_error(w, ERR_BAD_PLAYER_ID);
		return;
	}
	u8 id[ID_MAX_SIZE] = {0};
	strcpy((char *)id, (const char *)c.id); // Valid IDs are NUL-terminated

	while (atomic_flag_test_and_set_explicit(&join_lock, memory_order_acquire))
		; // Held only for a comparison and two stores
	int dup = atomic_load_explicit(&slots[w->opp].liveness, memory_order_acquire) == SLOT_JOINED
	          && strcmp((const char *)slots[w->opp].id, (const char *)id) == 0;
	if (!dup) {
		// A token in this CONNECT is ignored: no game is in progress, so it joins as new
		memcpy(slots[w->i].id, id, sizeof id);
		if (getrandom(slots[w->i].token, TOKEN_SIZE, 0) != TOKEN_SIZE)
			for (int k = 0; k < TOKEN_SIZE; k++)
				slots[w->i].token[k] = (u8)rand();
		slots[w->i].token[0] |= 1; // Never all zero, which would mean a new player
		atomic_store_explicit(&slots[w->i].liveness, SLOT_JOINED, memory_order_release);
	}
	atomic_flag_clear_explicit(&join_lock, memory_order_release);

	if (dup) {
		send_error(w, ERR_DUPLICATE_PLAYER_ID);
		return;
	}
	struct Accept a;
	memcpy(a.token, slots[w->i].token, TOKEN_SIZE);
	send_or_die(w, MSG_ACCEPT, &a, sizeof a);
	log_msg("%s joined", (const char *)id);
}

// CLASSIFY (sprint_1_fsm.md), run by the ACTIVE client's worker.
static void handle_move(struct Worker *w, const struct Msg *m)
{
	if (!w->in_game) {
		send_error(w, ERR_UNEXPECTED_MESSAGE);
		return;
	}
	if (!owns(w->me) || !w->clock_running) {
		send_error(w, ERR_NOT_YOUR_TURN);
		return;
	}

	if (now_ms() - turn_start >= (long long)clock_left[w->i] * 1000) {
		log_msg("%s ran out of time", slot_name(w->i)); // Before the move arrived
		end_game(w, w->opp);
		return;
	}

	struct Move mv;
	memcpy(&mv, m->payload, sizeof mv);
	char text[MOVE_TEXT_MAX];
	move_format(&game, &mv, text);
	enum MoveResult r = game_move(&game, &mv);
	long long elapsed = (now_ms() - turn_start) / 1000; // Whole seconds

	if (MOVE_IS_INVALID(r)) {
		log_msg("%s: invalid move %s (%s)", slot_name(w->i), text, move_result_str(r));
		send_error(w, move_error_code(r));
		// The clock keeps running; the retry GO carries what is left (at least 1 s)
		send_go(w, clock_left[w->i] - (unsigned)elapsed);
		return;
	}

	log_msg("%s plays %s", slot_name(w->i), text);
	unsigned len = atomic_load_explicit(&history_len, memory_order_relaxed); // Only the owner appends
	memcpy(&history[len], &mv, sizeof history[len]);
	atomic_store_explicit(&history_len, len + 1, memory_order_release);
	send_history(w);
	if (len + 1 >= HISTORY_MAX && r == MOVE_CONTINUE)
		r = MOVE_DRAW; // Out of room to replay the game: unreachable with the default clock

	if (r == MOVE_VICTORY || r == MOVE_DRAW) {
		queue(w->opp, PEND_UPDATE);
		log_msg(r == MOVE_VICTORY ? "Checkmate" : "Drawn position");
		end_game(w, r == MOVE_VICTORY ? w->i : TIE);
		return;
	}

	unsigned charge = elapsed < 1 ? 1 : (unsigned)elapsed;
	clock_left[w->i] -= charge < clock_left[w->i] ? charge : clock_left[w->i];
	atomic_store_explicit(&draw_state, draw_turn() << 2, memory_order_release); // Offers lapse
	w->clock_running = 0;
	turn_start = now_ms(); // Reset again at GO; keeps time_left() honest in between
	vlog("Turn %u passes to %s (%s charged %u s, %u s left)", len + 1, slot_name(w->opp),
	     slot_name(w->i), charge, clock_left[w->i]);
	atomic_store_explicit(&owner, (u8)(CLIENT_1 + w->opp), memory_order_release);
	queue(w->opp, PEND_UPDATE | PEND_GO);
}

static void handle_draw(struct Worker *w, const struct Msg *m)
{
	if (!w->in_game)
		return;
	struct Draw d;
	memcpy(&d, m->payload, sizeof d);
	uint32_t turn = be16_get(d.turn), mine = 1u << w->i, theirs = 1u << w->opp;

	uint32_t cur = atomic_load_explicit(&draw_state, memory_order_acquire);
	for (;;) {
		if ((cur >> 2) != turn || (cur & mine))
			return; // Another turn's offer, or a repeat
		if (atomic_compare_exchange_weak_explicit(&draw_state, &cur, cur | mine,
		                                          memory_order_acq_rel, memory_order_acquire))
			break;
	}
	if (!(cur & theirs)) {
		log_msg("%s offers a draw", slot_name(w->i));
		queue(w->opp, PEND_DRAW);
	} else if (owns(w->me)) {
		log_msg("Draw agreed");
		end_game(w, TIE);
	} // Otherwise the owning worker sees both bits at its next wake-up
}

static void handle_error(struct Worker *w, const struct Msg *m)
{
	u8 code = m->payload[0];
	log_msg("%s reports error 0x%02x (%s)", slot_name(w->i), code, error_str(code));
	if (!w->in_game || ERR_FAMILY(code) != ERR_FAMILY_CONFIG)
		return;
	atomic_store_explicit(&config_tie, 1, memory_order_release);
	if (owns(w->me))
		end_game(w, TIE);
}

static void handle_message(struct Worker *w, const struct Msg *m)
{
	int joined = atomic_load_explicit(&slots[w->i].liveness, memory_order_relaxed) == SLOT_JOINED;

	switch (m->type) {
	case MSG_KEEPALIVE:
		break; // Any message resets the keepalive timer
	case MSG_CONNECT:
		if (joined)
			send_error(w, ERR_UNEXPECTED_MESSAGE);
		else
			handle_connect(w, m);
		break;
	case MSG_MOVE:
		handle_move(w, m);
		break;
	case MSG_DRAW:
		handle_draw(w, m);
		break;
	case MSG_ERROR:
		handle_error(w, m);
		break;
	case MSG_DISCONNECT:
		client_dead(w, "disconnected");
		break;
	default:
		send_error(w, ERR_UNEXPECTED_MESSAGE);
	}
}

static void read_messages(struct Worker *w)
{
	if (reader_fill(&w->rd, w->sock) < 0) {
		char why[128];
		describe_errno(why, sizeof why, "connection lost");
		client_lost(w, why, 1);
		return;
	}
	struct Msg m;
	for (;;) {
		enum ReadStatus st = reader_next(&w->rd, &m);
		if (st == READ_NONE)
			return;
		if (st == READ_BAD_TYPE) {
			fatal_error(w, ERR_UNKNOWN_TYPE, "sent an unknown message type");
			return;
		}
		if (st == READ_BAD_LENGTH) { // Unframeable START from a client
			fatal_error(w, ERR_UNEXPECTED_MESSAGE, "sent an unframeable message");
			return;
		}
		w->last_rx = now_ms();
		w->next_silence_report = w->last_rx + SILENCE_REPORT_MS;
		trace_msg(slot_name(w->i), "->", m.type, m.payload, m.len);
		handle_message(w, &m);
		if (!w->alive)
			return;
	}
}

static void *worker_main(void *arg)
{
	struct Worker w = {0};
	w.i = (int)(intptr_t)arg;
	w.opp = 1 - w.i;
	w.me = (u8)(CLIENT_1 + w.i);
	w.sock = slots[w.i].sock;
	w.alive = 1;
	w.last_rx = w.last_keepalive = now_ms();
	w.next_silence_report = w.last_rx + SILENCE_REPORT_MS;
	reader_init(&w.rd);
	vlog("slot %d: worker started", w.i + 1);

	for (;;) {
		struct pollfd pfd = {w.sock, POLLIN, 0};
		int ready = poll(&pfd, w.alive ? 1 : 0, POLL_MS);

		flush_outbox(&w);                       // 1. Flush the outbox
		check_game_end(&w);                     // 2. Check for the end of the game
		if (w.alive && ready > 0 && pfd.revents) // 3. Read messages
			read_messages(&w);
		if (!w.alive) {
			check_game_end(&w);
			continue;
		}

		long long now = now_ms();               // 4. Handle keepalives
		if (atomic_load_explicit(&slots[w.i].liveness, memory_order_relaxed) == SLOT_JOINED
		    && now - w.last_keepalive >= KEEPALIVE_INTERVAL_MS) {
			send_or_die(&w, MSG_KEEPALIVE, NULL, 0);
			w.last_keepalive = now;
		}
		if (verbose && now >= w.next_silence_report && now - w.last_rx < KEEPALIVE_TIMEOUT_MS) {
			vlog("%s: nothing received for %lld s (keepalive timeout in %lld s)", slot_name(w.i),
			     (now - w.last_rx) / 1000, (KEEPALIVE_TIMEOUT_MS - (now - w.last_rx)) / 1000);
			w.next_silence_report += SILENCE_REPORT_MS;
		}
		if (now - w.last_rx >= KEEPALIVE_TIMEOUT_MS)
			client_lost(&w, "keepalive timeout", 1);
		else if (reader_expired(&w.rd, now))
			client_lost(&w, "partial message timeout", 1);
	}
	return NULL;
}

/* ---- Main thread ---- */

static void start_worker(int i, int sock)
{
	slots[i].sock = sock;
	memset(slots[i].id, 0, sizeof slots[i].id);
	atomic_store_explicit(&slots[i].pending, 0, memory_order_relaxed);
	atomic_store_explicit(&slots[i].rejoin_fd, -1, memory_order_relaxed);
	atomic_store_explicit(&slots[i].liveness, SLOT_CONNECTED, memory_order_release);

	// Workers never receive SIGINT; only the main thread handles it
	sigset_t block, old;
	sigemptyset(&block);
	sigaddset(&block, SIGINT);
	pthread_sigmask(SIG_BLOCK, &block, &old);
	if (pthread_create(&slots[i].thread, NULL, worker_main, (void *)(intptr_t)i) != 0) {
		perror("pthread_create");
		close(sock);
		atomic_store_explicit(&slots[i].liveness, SLOT_EMPTY, memory_order_relaxed);
	} else {
		slots[i].running = 1;
	}
	pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static void stop_worker(int i)
{
	if (slots[i].running || liveness(i) != SLOT_EMPTY)
		vlog("%s: clearing slot %d", slot_name(i), i + 1);
	if (slots[i].running) {
		queue(i, PEND_DISCONNECT);
		pthread_join(slots[i].thread, NULL);
		slots[i].running = 0;
	}
	int fd = atomic_exchange_explicit(&slots[i].rejoin_fd, -1, memory_order_relaxed);
	if (fd >= 0) // A rejoin that arrived as the game ended
		close(fd);
	slots[i].id[0] = 0;
	atomic_store_explicit(&slots[i].pending, 0, memory_order_relaxed);
	atomic_store_explicit(&slots[i].liveness, SLOT_EMPTY, memory_order_release);
}

// Refused Connections: no worker owns this socket, so the main thread writes it.
static void reject(int sock, u8 code)
{
	char peer[48];
	peer_name(sock, peer, sizeof peer);
	vlog("%s <- ERROR 0x%02x (%s), DISCONNECT, close", peer, code, error_str(code));
	struct Error e = {code};
	if (send_msg_nowait(sock, MSG_ERROR, &e, sizeof e) == 0)
		send_msg_nowait(sock, MSG_DISCONNECT, NULL, 0);
	close_gracefully(sock, REFUSE_LINGER_MS); // The unread CONNECT would otherwise cause a reset
}

static void refuse(int sock)
{
	reject(sock, ERR_SERVER_FULL);
	log_msg("Refused a connection: server full");
}

// A connection that may be a returning player: the main thread reads its CONNECT.
static struct {
	int fd; // -1 if none
	struct Reader rd;
	long long deadline;
} candidate = {.fd = -1};

static int any_away(void)
{
	return liveness(0) == SLOT_AWAY || liveness(1) == SLOT_AWAY;
}

static void drop_candidate(u8 code, const char *why)
{
	if (candidate.fd < 0)
		return;
	reject(candidate.fd, code);
	candidate.fd = -1;
	log_msg("Rejected a rejoin attempt: %s", why);
}

// Accept one pending connection into an empty slot, hold it as a possible
// returning player, or refuse it.
static void accept_one(int listener)
{
	int sock = accept(listener, NULL, NULL);
	if (sock < 0) {
		vlog("accept failed: %s", strerror(errno));
		return;
	}
	char peer[48];
	peer_name(sock, peer, sizeof peer);
	for (int i = 0; i < 2; i++) {
		if (liveness(i) == SLOT_EMPTY) {
			vlog("Connection from %s: assigned to slot %d, waiting for its CONNECT", peer, i + 1);
			start_worker(i, sock);
			return;
		}
	}
	if (candidate.fd < 0 && any_away()) {
		candidate.fd = sock;
		reader_init(&candidate.rd);
		candidate.deadline = now_ms() + MESSAGE_TIMEOUT_MS;
		log_msg("New connection while a player is away: waiting for its CONNECT");
		vlog("Rejoin candidate is %s", peer);
		return;
	}
	vlog("Connection from %s: both slots taken (slot 1 %s, slot 2 %s)", peer, slot_name(0), slot_name(1));
	refuse(sock);
}

// Match a returning player's CONNECT against the absent seats.
static void try_rejoin(const struct Msg *m)
{
	struct Connect c;
	memcpy(&c, m->payload, sizeof c);
	if (!player_id_valid(c.id)) {
		drop_candidate(ERR_BAD_PLAYER_ID, "invalid player ID");
		return;
	}
	static const u8 zero[TOKEN_SIZE];
	int seat = -1;
	u8 code = 0;

	while (atomic_flag_test_and_set_explicit(&join_lock, memory_order_acquire))
		;
	for (int i = 0; i < 2; i++)
		if (liveness(i) == SLOT_AWAY && strcmp((const char *)slots[i].id, (const char *)c.id) == 0)
			seat = i;
	if (seat < 0) {
		code = memcmp(c.token, zero, TOKEN_SIZE) ? ERR_NO_SESSION : ERR_SERVER_FULL;
	} else if (memcmp(c.token, slots[seat].token, TOKEN_SIZE) != 0) {
		code = ERR_BAD_SESSION_TOKEN; // Same alias, wrong token: not the player who left
	} else {
		u8 expect = SLOT_AWAY; // Loses to the grace timer if it expires at this moment
		if (!atomic_compare_exchange_strong_explicit(&slots[seat].liveness, &expect, SLOT_JOINED,
		                                             memory_order_acq_rel, memory_order_acquire))
			code = ERR_NO_SESSION;
	}
	atomic_flag_clear_explicit(&join_lock, memory_order_release);

	if (code) {
		char why[96];
		snprintf(why, sizeof why, "'%s': %s", (const char *)c.id, error_str(code));
		drop_candidate(code, why);
		return;
	}
	long long gone = now_ms() - atomic_load_explicit(&slots[seat].away_since, memory_order_relaxed);
	log_msg("%s returned after %lld.%lld s with a valid session token", slot_name(seat), gone / 1000,
	        gone % 1000 / 100);
	atomic_store_explicit(&slots[seat].rejoin_fd, candidate.fd, memory_order_release);
	candidate.fd = -1;
	queue(seat, PEND_RESUME);
}

static void read_candidate(void)
{
	if (reader_fill(&candidate.rd, candidate.fd) < 0) {
		vlog("Rejoin candidate closed its connection before CONNECT");
		close(candidate.fd);
		candidate.fd = -1;
		return;
	}
	struct Msg m;
	for (;;) {
		enum ReadStatus st = reader_next(&candidate.rd, &m);
		if (st == READ_NONE)
			return;
		if (st == READ_BAD_TYPE) {
			drop_candidate(ERR_UNKNOWN_TYPE, "unknown message type");
			return;
		}
		if (st == READ_MSG)
			trace_msg("rejoin candidate", "->", m.type, m.payload, m.len);
		if (st == READ_MSG && m.type == MSG_KEEPALIVE)
			continue;
		if (st == READ_MSG && m.type == MSG_CONNECT)
			try_rejoin(&m);
		else
			drop_candidate(ERR_UNEXPECTED_MESSAGE, "expected CONNECT");
		return;
	}
}

// SLOT_AWAY -> SLOT_DEAD. Workers never write an away slot, and rejoins are
// handled on this (main) thread too, so the CAS only guards the invariant.
static void mark_dead(int i)
{
	u8 expect = SLOT_AWAY;
	atomic_compare_exchange_strong_explicit(&slots[i].liveness, &expect, SLOT_DEAD,
	                                        memory_order_acq_rel, memory_order_acquire);
}

/*
 * Grace period over. If only this player is away, it forfeits through the
 * normal SLOT_DEAD path. If its opponent is away too, nobody is left to
 * win: the game ends tied (the flag is set before either slot is dead).
 */
static void expire_absent(void)
{
	static long long next_report[2];
	for (int i = 0; i < 2; i++) {
		if (verbose && liveness(i) == SLOT_AWAY) {
			long long away = now_ms() - atomic_load_explicit(&slots[i].away_since, memory_order_relaxed);
			if (away < SILENCE_REPORT_MS)
				next_report[i] = SILENCE_REPORT_MS;
			else if (away >= next_report[i] && away < RECONNECT_GRACE_MS) {
				vlog("%s away for %lld s: %lld s of grace left", slot_name(i), away / 1000,
				     (RECONNECT_GRACE_MS - away) / 1000);
				next_report[i] += SILENCE_REPORT_MS;
			}
		}
		if (liveness(i) != SLOT_AWAY
		    || now_ms() - atomic_load_explicit(&slots[i].away_since, memory_order_relaxed) < RECONNECT_GRACE_MS)
			continue;
		if (liveness(1 - i) == SLOT_AWAY) {
			atomic_store_explicit(&abandon_tie, 1, memory_order_release);
			log_msg("%s did not reconnect within %d s and %s is also away: tie", slot_name(i),
			        RECONNECT_GRACE_MS / 1000, slot_name(1 - i));
			mark_dead(1 - i);
		} else {
			log_msg("%s did not reconnect within %d s: forfeit", slot_name(i), RECONNECT_GRACE_MS / 1000);
		}
		mark_dead(i);
	}
	if (candidate.fd >= 0 && now_ms() >= candidate.deadline)
		drop_candidate(ERR_UNEXPECTED_MESSAGE, "no CONNECT in time");
}

// During a game: Ctrl-C takes effect at CLEANUP, once the game completes.
static void note_exit_request(void)
{
	if (exit_requested && !exit_noted) {
		log_msg("Ctrl-C received: the server will exit when the game completes");
		exit_noted = 1;
	}
}

// Wait up to POLL_MS for a new connection or a returning player's CONNECT.
static void serve_listener(int listener)
{
	struct pollfd pfd[2] = {{listener, POLLIN, 0}, {candidate.fd, POLLIN, 0}};
	int n = poll(pfd, candidate.fd >= 0 ? 2 : 1, POLL_MS);
	if (n > 0 && candidate.fd >= 0 && pfd[1].revents)
		read_candidate();
	if (n > 0 && (pfd[0].revents & POLLIN))
		accept_one(listener);
}

// WAIT_P1 / WAIT_P2: admit connections until both slots have joined.
// Returns -1 if Ctrl-C was pressed: no game is in progress, so exit now.
static int wait_for_players(int listener)
{
	log_msg("Waiting for players...");
	int shown = -1; // Verbose: the WAIT state last reported
	for (;;) {
		int joined = (liveness(0) == SLOT_JOINED) + (liveness(1) == SLOT_JOINED);
		if (joined != shown) {
			vlog("State %s (slot 1 %s, slot 2 %s)", joined ? "WAIT_P2" : "WAIT_P1",
			     liveness(0) == SLOT_EMPTY ? "empty" : slot_name(0),
			     liveness(1) == SLOT_EMPTY ? "empty" : slot_name(1));
			shown = joined;
		}
		if (exit_requested)
			return -1;
		serve_listener(listener);
		for (int i = 0; i < 2; i++) {
			if (liveness(i) == SLOT_DEAD) {
				stop_worker(i);
				log_msg("A waiting client left");
			}
		}
		if (liveness(0) == SLOT_JOINED && liveness(1) == SLOT_JOINED)
			return 0;
	}
}

static void init_game(void)
{
	vlog("State INIT");
	game_load_fen(&game, STANDARD_FEN);
	int active = rand() % 2;
	color_of[active] = WHITE;
	color_of[!active] = BLACK;
	clock_left[0] = clock_left[1] = CLOCK_DEFAULT_SECONDS;
	winner = TIE;
	atomic_store_explicit(&history_len, 0, memory_order_relaxed);
	atomic_store_explicit(&draw_state, 0, memory_order_relaxed);
	atomic_store_explicit(&config_tie, 0, memory_order_relaxed);
	atomic_store_explicit(&abandon_tie, 0, memory_order_relaxed);

	for (int i = 0; i < 2; i++) {
		struct Start *s = &slots[i].outbox.start;
		memset(s, 0, sizeof *s);
		memcpy(s->id, slots[!i].id, ID_MAX_SIZE);
		s->color = color_of[i];
		game_to_start(&game, s);
	}
	log_msg("Game started: %s (white) vs %s (black)", slot_name(active), slot_name(!active));

	turn_start = now_ms();
	vlog("State TURN: %s moves first", slot_name(active));
	// Ownership is handed over before GO is queued
	atomic_store_explicit(&owner, (u8)(CLIENT_1 + active), memory_order_release);
	queue(!active, PEND_START);
	queue(active, PEND_START | PEND_GO);
}

static void finish_game(void)
{
	for (int i = 0; i < 2; i++) {
		struct End *e = &slots[i].outbox.end;
		e->victory = winner == TIE ? END_TIED : winner == i ? END_WON : END_LOST;
		be16_set(e->points, game.points[color_of[i]]);
		if (liveness(i) != SLOT_DEAD)
			queue(i, PEND_END);
	}
	if (winner == TIE)
		log_msg("Game over: draw");
	else
		log_msg("Game over: %s wins", slot_name(winner));
}

static int open_listener(int port)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		perror("socket");
		return -1;
	}
	int on = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
	struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port),
	                           .sin_addr.s_addr = htonl(INADDR_ANY)};
	if (bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
		fprintf(stderr, "[ERROR] Unable to bind port %d: %s\n", port, strerror(errno));
		close(fd);
		return -1;
	}
	if (listen(fd, 8) < 0) {
		perror("listen");
		close(fd);
		return -1;
	}
	return fd;
}

static void usage(FILE *f)
{
	fprintf(f, "Usage: server -p PORT [-v]\n"
	           "  -p PORT  TCP port to listen on (1-65535), on all interfaces (0.0.0.0)\n"
	           "  -v       Verbose: log connections, messages (except keepalives), state changes\n"
	           "           and silent peers, with the time since startup\n"
	           "  -h       Show this help\n");
}

int main(int argc, char **argv)
{
	struct CliArgs args;
	switch (cli_parse(argc, argv, "p", &args)) {
	case CLI_HELP:
		usage(stdout);
		return 0;
	case CLI_ERROR:
		usage(stderr);
		return 1;
	case CLI_OK:
		break;
	}

	verbose = args.verbose;
	start_ms = now_ms();
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = {0};
	sa.sa_handler = on_sigint;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	srand((unsigned)time(NULL) ^ (unsigned)getpid());

	for (int i = 0; i < 2; i++)
		atomic_store_explicit(&slots[i].rejoin_fd, -1, memory_order_relaxed);
	int listener = open_listener(args.port);
	if (listener < 0)
		return 1;
	log_msg("Listening on 0.0.0.0:%d", args.port);
	vlog("Verbose mode: keepalive every %d ms, timeout %d s, grace %d s, message timeout %d s",
	     KEEPALIVE_INTERVAL_MS, KEEPALIVE_TIMEOUT_MS / 1000, RECONNECT_GRACE_MS / 1000,
	     MESSAGE_TIMEOUT_MS / 1000);

	for (;;) {
		atomic_store_explicit(&owner, MAIN, memory_order_release);
		if (wait_for_players(listener) < 0) {
			log_msg("Ctrl-C received with no game in progress: exiting");
			for (int i = 0; i < 2; i++) // Send DISCONNECT to any waiting client
				stop_worker(i);
			close(listener);
			return 0;
		}
		init_game();

		// TURN / CLASSIFY run in the workers; refuse extra connections, admit
		// returning players, and run out the grace period of absent ones
		while (atomic_load_explicit(&owner, memory_order_acquire) != MAIN) {
			note_exit_request();
			serve_listener(listener);
			expire_absent();
		}

		drop_candidate(ERR_NO_SESSION, "the game is over");
		vlog("State FINISH");
		finish_game();                   // FINISH
		vlog("State CLEANUP");
		for (int i = 0; i < 2; i++)      // CLEANUP
			stop_worker(i);
		if (exit_requested) {
			log_msg("Exiting");
			close(listener);
			return 0;
		}
	}
}
