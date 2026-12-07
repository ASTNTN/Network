/*
 * Fairy Chess client.
 *
 * Implements the client FSM (sprint_1_fsm.md): ENTER, PAIR,
 * WAIT, TURN, FINISH. A single thread polls the server socket and the
 * keyboard, so keepalives and server messages keep flowing while the user
 * is typing.
 *
 * The session token from ACCEPT is kept in ~/.fairychess/ so that, if the
 * connection drops mid-game (Ctrl-C, closed terminal, network loss),
 * re-running the client with the same player ID resumes the game: the
 * server answers with STATE_RESUME and replays the moves so far (RESUME).
 * Only the 'quit' command forfeits.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cli.h"
#include "engine.h"
#include "net.h"
#include "timing.h"

enum State { PAIR, RESUME, WAIT, TURN };

struct Client {
	int fd;
	enum State st;
	struct Reader rd;
	long long last_rx, last_keepalive;
	long long next_silence_report; // Verbose: when to next report that nothing has arrived

	u8 id[ID_MAX_SIZE];
	u8 token[TOKEN_SIZE]; // Session token: all zero for a new player
	int awaiting_id;   // PAIR: the server rejected our ID; the next line is a new one

	struct StateResume resume; // RESUME: the game being restored
	int resume_start_seen;     // RESUME: the original START has been applied
	unsigned resume_left;      // RESUME: UPDATEs still to replay

	struct Game g;
	u8 color;
	char opponent[ID_MAX_SIZE];
	int awaiting_move; // A GO arrived and no MOVE has been sent yet
	int offer_pending; // The opponent's draw offer for the current turn
};

static volatile sig_atomic_t interrupted;
static struct Client *client; // For exit paths that don't take a client

/* ---- Verbose logging (-v): to stderr, so it can be redirected away from the game ---- */

static int verbose;
static long long start_ms;

// How often a silent server is reported in verbose mode.
#define SILENCE_REPORT_MS 5000

static void vlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vlog(const char *fmt, ...)
{
	if (!verbose)
		return;
	long long t = now_ms() - start_ms;
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "[debug +%lld.%03lld] ", t / 1000, t % 1000);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
}

// Trace one message; keepalives are left out (one per second each way).
static void trace_msg(const char *dir, u8 type, const void *payload, size_t len)
{
	if (!verbose || type == MSG_KEEPALIVE)
		return;
	char text[160];
	msg_describe(type, payload, len, text, sizeof text);
	vlog("%s %s", dir, text);
}

static const char *state_name(enum State st)
{
	switch (st) {
	case PAIR:   return "PAIR";
	case RESUME: return "RESUME";
	case WAIT:   return "WAIT";
	case TURN:   return "TURN";
	}
	return "?";
}

static void set_state(struct Client *c, enum State st)
{
	if (c->st != st)
		vlog("State %s -> %s", state_name(c->st), state_name(st));
	c->st = st;
}

// Send and trace one message. Returns send_msg()'s result.
static int client_send(struct Client *c, u8 type, const void *payload, size_t len)
{
	trace_msg("sent", type, payload, len);
	long long t = now_ms();
	int rc = send_msg(c->fd, type, payload, len);
	if (rc < 0)
		vlog("Sending %s failed: %s", msg_name(type), strerror(errno));
	else if (now_ms() - t >= 1000) // The send buffer was full: the server isn't acknowledging
		vlog("Sending %s blocked for %lld ms", msg_name(type), now_ms() - t);
	return rc;
}

static void on_sigint(int sig)
{
	(void)sig;
	interrupted = 1;
}

/* ---- Session token file: ~/.fairychess/<hex of the player ID>.token ---- */

static int token_path(const u8 id[ID_MAX_SIZE], char *out, size_t cap, int make_dir)
{
	const char *home = getenv("HOME");
	if (!home || !*home)
		return -1;
	int n = snprintf(out, cap, "%s/.fairychess", home);
	if (n < 0 || (size_t)n >= cap)
		return -1;
	if (make_dir)
		mkdir(out, 0700);
	for (int i = 0; i < ID_MAX_SIZE && id[i]; i++) { // Hex: IDs may hold '/' or spaces
		int k = snprintf(out + n, cap - (size_t)n, "%s%02x", i ? "" : "/", id[i]);
		if (k < 0 || (size_t)(n += k) >= cap)
			return -1;
	}
	if ((size_t)n + 7 >= cap)
		return -1;
	strcpy(out + n, ".token");
	return 0;
}

static void token_load(struct Client *c)
{
	char path[512];
	memset(c->token, 0, TOKEN_SIZE);
	if (token_path(c->id, path, sizeof path, 0) < 0)
		return;
	FILE *f = fopen(path, "rb");
	if (!f) {
		vlog("No saved session token at %s", path);
		return;
	}
	if (fread(c->token, 1, TOKEN_SIZE, f) != TOKEN_SIZE) {
		vlog("Ignoring a short session token file at %s", path);
		memset(c->token, 0, TOKEN_SIZE);
	} else {
		vlog("Loaded the session token from %s", path);
	}
	fclose(f);
}

static void token_save(const struct Client *c)
{
	char path[512];
	if (token_path(c->id, path, sizeof path, 1) < 0)
		return;
	mode_t old = umask(077);
	FILE *f = fopen(path, "wb");
	umask(old);
	if (!f) {
		vlog("Could not save the session token to %s: %s", path, strerror(errno));
		return;
	}
	fwrite(c->token, 1, TOKEN_SIZE, f);
	fclose(f);
	vlog("Saved the session token to %s", path);
}

// The session is over (game ended, forfeited, or refused): forget the token.
static void token_forget(struct Client *c)
{
	char path[512];
	memset(c->token, 0, TOKEN_SIZE);
	if (token_path(c->id, path, sizeof path, 0) == 0 && unlink(path) == 0)
		vlog("Removed the session token %s", path);
}

static int has_token(const struct Client *c)
{
	for (int i = 0; i < TOKEN_SIZE; i++)
		if (c->token[i])
			return 1;
	return 0;
}

static int in_game(const struct Client *c)
{
	return c->st == TURN || c->st == RESUME;
}

/* ---- Keyboard input, read a line at a time without blocking ---- */

static char inbuf[256];
static size_t inlen;

// Read what stdin has. Returns -1 at end of input.
static int fill_stdin(void)
{
	ssize_t n = read(STDIN_FILENO, inbuf + inlen, sizeof inbuf - 1 - inlen);
	if (n < 0)
		return errno == EINTR || errno == EAGAIN ? 0 : -1;
	if (n == 0)
		return -1;
	inlen += (size_t)n;
	return 0;
}

// Take the next complete line, without its newline and surrounding spaces.
static int next_line(char *out, size_t cap)
{
	char *nl = memchr(inbuf, '\n', inlen);
	size_t take = nl ? (size_t)(nl - inbuf) + 1 : inlen;
	if (!nl && inlen < sizeof inbuf - 1)
		return 0; // Incomplete line (an overlong one is taken as it is)

	size_t len = nl ? take - 1 : take;
	char *start = inbuf;
	while (len && isspace((unsigned char)*start)) {
		start++;
		len--;
	}
	while (len && isspace((unsigned char)start[len - 1]))
		len--;
	if (len >= cap)
		len = cap - 1;
	memcpy(out, start, len);
	out[len] = '\0';

	memmove(inbuf, inbuf + take, inlen - take);
	inlen -= take;
	return 1;
}

static void prompt(const char *text)
{
	fputs(text, stdout);
	fflush(stdout);
}

/* ---- Sending ---- */

static void lost_server(const char *why)
{
	printf("\n[ERROR] %s\n", why);
	if (client && in_game(client))
		printf("The server holds the game for %d seconds: run the client again with the same "
		       "player ID to resume.\n", RECONNECT_GRACE_MS / 1000);
	else if (client)
		token_forget(client);
	exit(1);
}

static void send_or_exit(struct Client *c, u8 type, const void *payload, size_t len)
{
	if (client_send(c, type, payload, len) < 0)
		lost_server("Lost the connection to the server.");
}

static void send_error(struct Client *c, u8 code)
{
	struct Error e = {code};
	send_or_exit(c, MSG_ERROR, &e, sizeof e);
}

// Fatal error: ERROR, then DISCONNECT, then exit.
static void fatal(struct Client *c, u8 code, const char *why)
{
	printf("\n[ERROR] %s (%s). Disconnecting.\n", why, error_str(code));
	struct Error e = {code};
	client_send(c, MSG_ERROR, &e, sizeof e);
	client_send(c, MSG_DISCONNECT, NULL, 0);
	close_gracefully(c->fd, CLOSE_LINGER_MS); // So the server gets DISCONNECT, not a reset
	token_forget(c);
	exit(1);
}

// 'quit' is always a forfeit during a game.
static void quit(struct Client *c)
{
	client_send(c, MSG_DISCONNECT, NULL, 0);
	close_gracefully(c->fd, CLOSE_LINGER_MS); // So the server gets DISCONNECT, not a reset
	token_forget(c);
	if (in_game(c))
		printf("\nYou left the game. Leaving counts as a forfeit.\n");
	else
		printf("\nDisconnected.\n");
	exit(0);
}

/*
 * Ctrl-C or a closed terminal mid-game: drop the connection without
 * DISCONNECT, so the server holds the game, and keep the token to resume.
 */
static void drop(struct Client *c)
{
	close(c->fd);
	printf("\nConnection dropped. The server holds the game for %d seconds: run the client "
	       "again with player ID '%s' to resume. (Type 'quit' in game to forfeit instead.)\n",
	       RECONNECT_GRACE_MS / 1000, (const char *)c->id);
	exit(130);
}

static void send_connect(struct Client *c)
{
	struct Connect m;
	memcpy(m.id, c->id, sizeof m.id);
	memcpy(m.token, c->token, sizeof m.token);
	send_or_exit(c, MSG_CONNECT, &m, sizeof m);
}

/* ---- Display ---- */

static const char *color_name(u8 color)
{
	return color == WHITE ? "White" : "Black";
}

static void show_board(const struct Client *c)
{
	putchar('\n');
	game_print(&c->g, stdout, c->color);
	printf("Material points: you %u, %s %u\n", c->g.points[c->color], c->opponent,
	       c->g.points[!c->color]);
}

static void show_help(void)
{
	printf("Commands: a move such as e2e4 (e7e8q to promote, e1g1 to castle), "
	       "'draw' to offer or accept a draw, 'quit' to leave (a forfeit).\n");
}

/* ---- Server messages ---- */

static void handle_start(struct Client *c, const struct Msg *m)
{
	struct Start s = {0};
	memcpy(&s, m->payload, m->len);
	u8 code = game_from_start(&c->g, &s);
	if (code)
		fatal(c, code, "The server sent an invalid board layout");
	if (c->st == RESUME) { // The original layout; the moves so far follow
		c->resume_start_seen = 1;
		return;
	}

	c->color = s.color;
	memcpy(c->opponent, s.id, ID_MAX_SIZE);
	c->opponent[ID_MAX_SIZE - 1] = '\0';
	set_state(c, TURN);
	printf("\nThe game has started against %s. You play %s.\n", c->opponent, color_name(c->color));
	show_board(c);
	if (c->color != WHITE)
		printf("Waiting for %s's move...\n", c->opponent);
	fflush(stdout);
}

static void handle_go(struct Client *c, const struct Msg *m)
{
	struct Go go;
	memcpy(&go, m->payload, sizeof go);
	unsigned t = be16_get(go.time);
	if (t == 0) {
		printf("[WARNING] The server started your turn with no time left.\n");
		send_error(c, ERR_ZERO_TIME);
		return;
	}
	c->awaiting_move = 1;
	printf("\n>>> Your turn (%u:%02u left on your clock)\n", t / 60, t % 60);
	if (c->offer_pending)
		printf("%s has offered a draw; type 'draw' to accept.\n", c->opponent);
	prompt("Your move: ");
}

// RESUME is complete: the board matches the server's again.
static void finish_resume(struct Client *c)
{
	struct StateResume *r = &c->resume;
	set_state(c, TURN);
	unsigned mine = be16_get(r->my_clock), theirs = be16_get(r->opp_clock);
	printf("\n=== STATE_RESUME: rejoined the game against %s ===\n", c->opponent);
	printf("Restored %u moves. You play %s. Clocks: you %u:%02u, %s %u:%02u.\n",
	       be16_get(r->moves), color_name(c->color), mine / 60, mine % 60, c->opponent,
	       theirs / 60, theirs % 60);
	show_board(c);
	if (c->g.turn != c->color)
		printf("Waiting for %s's move...\n", c->opponent);
	fflush(stdout);
}

static void handle_state_resume(struct Client *c, const struct Msg *m)
{
	memcpy(&c->resume, m->payload, sizeof c->resume);
	memcpy(c->opponent, c->resume.id, ID_MAX_SIZE);
	c->opponent[ID_MAX_SIZE - 1] = '\0';
	c->color = c->resume.color;
	c->resume_start_seen = 0;
	c->resume_left = be16_get(c->resume.moves);
	set_state(c, RESUME);
	printf("\nThe server held your game: restoring it...\n");
}

static void handle_opponent_status(struct Client *c, const struct Msg *m)
{
	struct OpponentStatus st;
	memcpy(&st, m->payload, sizeof st);
	if (st.status == OPP_AWAY)
		printf("\n[STATUS] %s is temporarily disconnected. The server holds the game for up to "
		       "%u seconds; if they don't return, you win.\n", c->opponent, be16_get(st.grace));
	else
		printf("\n[STATUS] %s reconnected. The game continues.\n", c->opponent);
	if (c->awaiting_move)
		prompt("Your move: ");
	fflush(stdout);
}

static void handle_update(struct Client *c, const struct Msg *m)
{
	struct Update up;
	memcpy(&up, m->payload, sizeof up);
	struct Move mv;
	memcpy(&mv, &up, sizeof mv);

	if (c->st == RESUME) { // Replay silently
		if (MOVE_IS_INVALID(game_move(&c->g, &mv)))
			fatal(c, ERR_UPDATE_BAD_STATE, "Could not replay the game's moves");
		if (--c->resume_left == 0)
			finish_resume(c);
		return;
	}

	char text[MOVE_TEXT_MAX];
	move_format(&c->g, &mv, text);
	u8 mover = c->g.turn;
	enum MoveResult r = game_move(&c->g, &mv);
	if (MOVE_IS_INVALID(r))
		fatal(c, ERR_UPDATE_BAD_STATE, "Could not apply the server's update");

	c->offer_pending = 0; // Offers lapse when the turn ends
	printf("\n%s (%s) played %s.\n", color_name(mover),
	       mover == c->color ? "you" : c->opponent, text);
	show_board(c);
	if (r == MOVE_VICTORY)
		printf("Checkmate!\n");
	else if (r == MOVE_DRAW)
		printf("The position is drawn.\n");
	else if (mover == c->color)
		printf("Waiting for %s's move...\n", c->opponent);
	fflush(stdout);
}

static void handle_draw(struct Client *c, const struct Msg *m)
{
	struct Draw d;
	memcpy(&d, m->payload, sizeof d);
	if (be16_get(d.turn) != (c->g.ply & 0xFFFF))
		return; // An offer for another turn
	c->offer_pending = 1;
	printf("\n%s offers a draw. Type 'draw' to accept, or play on.\n", c->opponent);
	if (c->awaiting_move)
		prompt("Your move: ");
}

static void handle_error(struct Client *c, const struct Msg *m)
{
	u8 code = m->payload[0];
	printf("\n[SERVER ERROR] %s\n", error_str(code));
	if (code == ERR_BAD_SESSION_TOKEN || code == ERR_NO_SESSION) {
		token_forget(c);
		printf("Your saved session can't be resumed; run the client again to join as a new player.\n");
	}
	if (c->st == PAIR && (code == ERR_BAD_PLAYER_ID || code == ERR_DUPLICATE_PLAYER_ID)) {
		c->awaiting_id = 1;
		prompt("Enter a different player ID: ");
	}
	fflush(stdout);
}

// FINISH: show the result and score summary, then leave.
static void handle_end(struct Client *c, const struct Msg *m)
{
	struct End e;
	memcpy(&e, m->payload, sizeof e);
	const char *result = e.victory == END_WON ? "You won!"
	                   : e.victory == END_LOST ? "You lost." : "The game is a draw.";
	printf("\n=== Game over: %s ===\n", result);
	printf("Score summary: %s Your material points: %u.",
	       e.victory == END_WON ? "Win." : e.victory == END_LOST ? "Loss." : "Draw.",
	       be16_get(e.points));
	if (c->st == TURN)
		printf(" %s's material points: %u.", c->opponent, c->g.points[!c->color]);
	printf("\n");
	client_send(c, MSG_DISCONNECT, NULL, 0);
	close_gracefully(c->fd, CLOSE_LINGER_MS); // So the server gets DISCONNECT, not a reset
	token_forget(c);
	exit(0);
}

static void handle_message(struct Client *c, const struct Msg *m)
{
	switch (m->type) {
	case MSG_KEEPALIVE:
		return;
	case MSG_ERROR:
		handle_error(c, m);
		return;
	case MSG_DISCONNECT:
		lost_server("The server closed the connection.");
		return;
	case MSG_DRAW:
		if (c->st == TURN)
			handle_draw(c, m);
		return; // Ignored in PAIR and WAIT
	case MSG_END:
		if (c->st == RESUME)
			set_state(c, TURN); // The game ended while we were away
		if (c->st != PAIR) {
			handle_end(c, m);
			return;
		}
		break;
	case MSG_ACCEPT:
		if (c->st == PAIR) {
			if (has_token(c))
				printf("\nNo game was being held for you; joining as a new player.\n");
			memcpy(c->token, m->payload, TOKEN_SIZE);
			token_save(c);
			set_state(c, WAIT);
			printf("\nConnected as %s. Waiting for Player 2...\n", (const char *)c->id);
			fflush(stdout);
			return;
		}
		break;
	case MSG_START:
		if (c->st == WAIT || (c->st == RESUME && !c->resume_start_seen)) {
			handle_start(c, m);
			if (c->st == RESUME && c->resume_left == 0)
				finish_resume(c);
			return;
		}
		break;
	case MSG_STATE_RESUME:
		if (c->st == PAIR) {
			handle_state_resume(c, m);
			return;
		}
		break;
	case MSG_OPPONENT_STATUS:
		if (in_game(c)) {
			handle_opponent_status(c, m);
			return;
		}
		break;
	case MSG_GO:
		if (c->st == TURN) {
			handle_go(c, m);
			return;
		}
		break;
	case MSG_UPDATE:
		if (c->st == TURN || (c->st == RESUME && c->resume_start_seen && c->resume_left)) {
			handle_update(c, m);
			return;
		}
		break;
	}
	send_error(c, ERR_UNEXPECTED_MESSAGE);
}

static void read_server(struct Client *c)
{
	if (reader_fill(&c->rd, c->fd) < 0) {
		vlog("Receive failed: %s", errno ? strerror(errno) : "connection closed by server (EOF)");
		lost_server("The connection to the server was closed.");
	}
	struct Msg m;
	for (;;) {
		switch (reader_next(&c->rd, &m)) {
		case READ_NONE:
			return;
		case READ_BAD_TYPE:
			fatal(c, ERR_UNKNOWN_TYPE, "The server sent an unknown message type");
			return;
		case READ_BAD_LENGTH:
			if (c->st == WAIT)
				fatal(c, ERR_CONFIG_COUNT, "The server sent an invalid board layout");
			fatal(c, ERR_UNEXPECTED_MESSAGE, "The server sent an unreadable message");
			return;
		case READ_MSG:
			c->last_rx = now_ms();
			c->next_silence_report = c->last_rx + SILENCE_REPORT_MS;
			trace_msg("received", m.type, m.payload, m.len);
			handle_message(c, &m);
		}
	}
}

/* ---- User commands ---- */

static void handle_line(struct Client *c, char *line)
{
	if (line[0] == '\0')
		return;
	if (strcmp(line, "quit") == 0)
		quit(c);

	if (c->awaiting_id) {
		u8 id[ID_MAX_SIZE] = {0};
		if (strlen(line) > ID_MAX_LENGTH || (strncpy((char *)id, line, ID_MAX_LENGTH), !player_id_valid(id))) {
			prompt("IDs must be 1-15 printable ASCII characters. Enter a different player ID: ");
			return;
		}
		memcpy(c->id, id, sizeof id);
		token_load(c);
		c->awaiting_id = 0;
		send_connect(c);
		return;
	}

	if (strcmp(line, "help") == 0) {
		show_help();
	} else if (strcmp(line, "draw") == 0) {
		if (c->st != TURN) {
			printf("No game is in progress.\n");
			return;
		}
		struct Draw d;
		be16_set(d.turn, c->g.ply & 0xFFFF);
		send_or_exit(c, MSG_DRAW, &d, sizeof d);
		printf(c->offer_pending ? "You accepted the draw offer.\n"
		                        : "Draw offered for this turn.\n");
	} else if (c->st != TURN) {
		printf("The game hasn't started yet. (Type 'quit' to leave.)\n");
	} else if (!c->awaiting_move) {
		printf("It's not your turn yet.\n");
	} else {
		struct Move mv;
		if (move_parse(line, &mv) < 0) {
			printf("Couldn't read '%s'. ", line);
			show_help();
			prompt("Your move: ");
			return;
		}
		game_fill_piece(&c->g, &mv);
		send_or_exit(c, MSG_MOVE, &mv, sizeof mv);
		c->awaiting_move = 0;
	}
	fflush(stdout);
}

/* ---- ENTER ---- */

// Read the player ID before connecting, blocking on the keyboard.
static void ask_id(u8 id[ID_MAX_SIZE])
{
	char line[128];
	prompt("Enter your player ID (1-15 printable characters): ");
	for (;;) {
		while (!next_line(line, sizeof line)) {
			struct pollfd pfd = {STDIN_FILENO, POLLIN, 0};
			if (poll(&pfd, 1, -1) < 0 && errno != EINTR)
				exit(1);
			if (interrupted)
				exit(0);
			if (pfd.revents && fill_stdin() < 0) {
				printf("\n");
				exit(0);
			}
		}
		memset(id, 0, ID_MAX_SIZE);
		if (strlen(line) <= ID_MAX_LENGTH) {
			strcpy((char *)id, line);
			if (player_id_valid(id))
				return;
		}
		prompt("IDs must be 1-15 printable ASCII characters. Enter your player ID: ");
	}
}

// Resolve the server's hostname (Requirement.md §2.2): exit cleanly with status 1 on failure.
static struct sockaddr_in resolve_server(const char *host, int port)
{
	struct addrinfo hints = {0}, *res;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_STREAM;
	vlog("Resolving '%s'...", host);
	long long t = now_ms();
	int rc = getaddrinfo(host, NULL, &hints, &res);
	vlog("Resolution finished in %lld ms: %s", now_ms() - t, rc ? gai_strerror(rc) : "ok");
	if (rc != 0) {
		fprintf(stderr, "[ERROR] Unable to resolve DNS hostname '%s': %s.\n", host,
		        rc == EAI_SYSTEM ? strerror(errno) : gai_strerror(rc));
		fprintf(stderr, "Please check your Cisco router DNS configuration ('ip dns server' / "
		                "'ip host') or verify domain spelling.\n");
		exit(1);
	}
	struct sockaddr_in addr;
	memcpy(&addr, res->ai_addr, sizeof addr);
	for (struct addrinfo *a = res; verbose && a; a = a->ai_next) {
		char ip[INET_ADDRSTRLEN] = "?";
		inet_ntop(AF_INET, &((struct sockaddr_in *)a->ai_addr)->sin_addr, ip, sizeof ip);
		vlog("  %s address %s", a == res ? "using" : "also", ip);
	}
	freeaddrinfo(res);
	addr.sin_port = htons((uint16_t)port);
	return addr;
}

static int connect_server(const char *host, const struct sockaddr_in *addr)
{
	char ip[INET_ADDRSTRLEN] = "?";
	inet_ntop(AF_INET, &addr->sin_addr, ip, sizeof ip);
	int port = ntohs(addr->sin_port);

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		fprintf(stderr, "[ERROR] Unable to create a socket: %s.\n", strerror(errno));
		exit(1);
	}
	vlog("Connecting to %s:%d...", ip, port);
	long long t = now_ms();
	int rc = connect(fd, (const struct sockaddr *)addr, sizeof *addr);
	vlog("connect() returned after %lld ms", now_ms() - t);
	if (rc < 0) {
		fprintf(stderr, "[ERROR] Unable to connect to %s (%s) on port %d: %s.\n", host, ip, port,
		        strerror(errno));
		exit(1);
	}
	printf("Connected to %s (%s) on port %d.\n", host, ip, port);
	struct sockaddr_in local;
	socklen_t llen = sizeof local;
	if (verbose && getsockname(fd, (struct sockaddr *)&local, &llen) == 0)
		vlog("Local endpoint port %u", ntohs(local.sin_port));
	return fd;
}

static void usage(FILE *f)
{
	fprintf(f, "Usage: client -i HOSTNAME -p PORT [-v]\n"
	           "  -i HOSTNAME  Server DNS hostname (or IPv4 address)\n"
	           "  -p PORT      Server TCP port (1-65535)\n"
	           "  -v           Verbose: log DNS, connection, messages (except keepalives), state\n"
	           "               changes and a silent server to stderr, with the time since startup\n"
	           "  -h           Show this help\n");
}

int main(int argc, char **argv)
{
	struct CliArgs args;
	switch (cli_parse(argc, argv, "ip", &args)) {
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
	setvbuf(stdout, NULL, _IOLBF, 0); // Show every line at once, even through a pipe
	signal(SIGPIPE, SIG_IGN);
	struct sigaction sa = {0};
	sa.sa_handler = on_sigint;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL); // Terminal closed
	sigaction(SIGTERM, &sa, NULL);

	// ENTER: resolve first, so a DNS failure is reported before anything else
	static struct Client c;
	client = &c;
	struct sockaddr_in addr = resolve_server(args.host, args.port);
	ask_id(c.id);
	token_load(&c);
	if (has_token(&c))
		printf("Found a saved session for %s: asking the server to resume it.\n", (const char *)c.id);
	c.fd = connect_server(args.host, &addr);
	c.st = PAIR;
	vlog("State PAIR");
	reader_init(&c.rd);
	c.last_rx = c.last_keepalive = now_ms();
	c.next_silence_report = c.last_rx + SILENCE_REPORT_MS;
	send_connect(&c);

	for (;;) {
		if (interrupted) {
			if (in_game(&c))
				drop(&c); // Resumable, unlike 'quit'
			quit(&c);
		}

		struct pollfd pfd[2] = {{c.fd, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
		int n = poll(pfd, 2, POLL_MS);
		if (n < 0 && errno != EINTR)
			lost_server("poll failed.");

		if (n > 0 && pfd[0].revents)
			read_server(&c);
		if (n > 0 && pfd[1].revents) {
			if (fill_stdin() < 0)
				quit(&c); // End of input: the user has left
			char line[128];
			while (next_line(line, sizeof line))
				handle_line(&c, line);
		}

		long long now = now_ms();
		if (now - c.last_keepalive >= KEEPALIVE_INTERVAL_MS) {
			send_or_exit(&c, MSG_KEEPALIVE, NULL, 0);
			c.last_keepalive = now;
		}
		if (verbose && now >= c.next_silence_report && now - c.last_rx < KEEPALIVE_TIMEOUT_MS) {
			vlog("Nothing received from the server for %lld s (keepalive timeout in %lld s)",
			     (now - c.last_rx) / 1000, (KEEPALIVE_TIMEOUT_MS - (now - c.last_rx)) / 1000);
			c.next_silence_report += SILENCE_REPORT_MS;
		}
		if (now - c.last_rx >= KEEPALIVE_TIMEOUT_MS)
			lost_server("Lost contact with the server (keepalive timeout).");
		if (reader_expired(&c.rd, now))
			lost_server("The server sent an incomplete message (timeout).");
	}
}
