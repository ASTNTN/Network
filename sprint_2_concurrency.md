# Concurrency Design

## Server Concurrency Model

### Threads

A dedicated worker thread is spawned for each connected client connection socket.

The main thread will reject additional connections after both players have joined, so at most two client-handling threads and one main thread will ever be active at the same time.

The main thread accepts connections and drives the match lifecycle (`WAIT_P1`, `WAIT_P2`, `INIT`, `FINISH`, `CLEANUP`). It also refuses connections when both slots are taken (see Refused Connections), reads the `CONNECT` of a player returning to a held game, and runs out the grace period of an absent player (see Reconnection). Each worker thread performs all socket I/O for its own client: it reads and frames incoming messages, sends outgoing messages, and handles keepalives.

### Shared State

Each thread will contain its own thread-local response mechanism for forbidding unaccepted actions by the clients.

The game can be in three states:

| Atomic state | Exclusive owner |                            Permitted operations                            |
|:------------:|:---------------:|:--------------------------------------------------------------------------:|
|    `MAIN`    |   Main thread   | Initialize, admit connections, handle lifecycle transitions, finalize game |
|  `CLIENT_1`  | Client 1 worker |             Validate and apply client 1's accepted game action             |
|  `CLIENT_2`  | Client 2 worker |             Validate and apply client 2's accepted game action             |

Each thread will keep a thread-local copy of its own value and compare the owning state to its own state before performing any operation on shared state.

Each thread will only be allowed to read from or write to any other shared game state when the owning state is set to that thread's owning value. Each thread is only allowed to change the owning state from its own owning value to another thread's owning value.

A worker hands ownership to the opponent's worker after a valid, non-terminal move. It hands ownership to `MAIN` after a winning or drawing move, when both players have offered a draw on the same turn, when either client has rejected the `START` layout, when its own client's clock runs out, or when either client has disconnected for good (`SLOT_DEAD`). A client that is only temporarily disconnected (`SLOT_AWAY`) doesn't end the game.

The ownership state is a C11 atomic (`_Atomic u8`, from `<stdatomic.h>`). It is always written with `atomic_store_explicit(&owner, value, memory_order_release)` and always read with `atomic_load_explicit(&owner, memory_order_acquire)`. A release store makes every write the old owner made to shared state visible to whichever thread later reads the new value with an acquire load. As a result, a thread that sees itself as the owner also sees the previous owner's changes to the shared game state.

This establishes an essential invariant for our program: only one thread (specified by the atomic ownership state) may access and modify the shared game state at a time. All threads may access the atomic ownership state at any time, but only the active thread may modify it.

If a client attempts to modify game state while not in control, the server will respond with an `ERROR` (`ERR_NOT_YOUR_TURN`).

Some state sits outside the ownership scheme, and each piece has its own rule about which threads may write it: each client's liveness state, each client's outbox (pending outgoing messages), the draw offers, the layout-rejection flag, and the join lock. All are described below.

```c
#include <stdatomic.h>

enum { MAIN, CLIENT_1, CLIENT_2 }; // Ownership values

enum { // Client liveness
	SLOT_EMPTY,     // No client assigned
	SLOT_CONNECTED, // TCP connection accepted, waiting for CONNECT
	SLOT_JOINED,    // CONNECT accepted, client is a player
	SLOT_AWAY,      // TEMPORARILY_DISCONNECTED: connection dropped mid-game, game held
	SLOT_DEAD       // Client disconnected, failed, or didn't return in time
};

enum { // Pending outgoing messages, as bit flags, sent in this order
	PEND_START      = 1 << 0,
	PEND_UPDATE     = 1 << 1,
	PEND_GO         = 1 << 2,
	PEND_DRAW       = 1 << 3,
	PEND_END        = 1 << 4,
	PEND_DISCONNECT = 1 << 5,
	PEND_RESUME     = 1 << 6, // Adopt rejoin_fd and replay the game (sent first)
	PEND_STATUS     = 1 << 7  // OPPONENT_STATUS: the opponent is away or back
};

struct Outbox { // Payloads for pending messages
	struct Start start;   // Per client: its opponent's ID and its own colour. Only the first start_payload_size(count) bytes are sent
	struct End end;
};

struct Slot { // One per client
	int sock;              // Written by main before the worker starts, then used only by the worker
	u8 id[ID_MAX_SIZE];    // Written by the worker before it stores SLOT_JOINED
	_Atomic u8 liveness;   // SLOT_*
	_Atomic u8 pending;    // PEND_* flags
	struct Outbox outbox;
	u8 token[TOKEN_SIZE];  // Session token, written by the worker before it stores SLOT_JOINED
	_Atomic long long away_since; // When the slot became SLOT_AWAY
	_Atomic int rejoin_fd; // A returning client's socket, handed from main to the worker; -1 if none
};

_Atomic u8 owner;     // MAIN, CLIENT_1, or CLIENT_2
struct Slot slots[2];
_Atomic u32 draw_state; // Turn number << 2 | bit i set once client i has offered on that turn
_Atomic u8 config_tie;  // Set when a client rejects the START layout
_Atomic u8 abandon_tie; // Set when both players are away as a grace period ends
atomic_flag join_lock;  // Serializes the duplicate-ID check with joining and rejoining

// Move history: append-only, written only by the owner, readable by any worker
struct Update history[HISTORY_MAX];
_Atomic unsigned history_len;

// Shared game state, accessed only by the owner
struct Game game;
_Atomic unsigned clock[2];   // Remaining seconds per client (atomic so a resuming worker can read it)
_Atomic long long turn_start; // CLOCK_MONOTONIC ms when the ACTIVE client's GO was sent
```

### Client Liveness

Each client slot has an atomic liveness state, so any thread can check whether a client is still connected without owning the game state.

| Transition                     | Written by    | When |
|:-------------------------------|:-------------:|:-----|
| `SLOT_EMPTY` -> `SLOT_CONNECTED` | Main thread   | After accepting a TCP connection, before starting the worker |
| `SLOT_CONNECTED` -> `SLOT_JOINED` | Worker        | After receiving a valid `CONNECT` and sending `ACCEPT` |
| `SLOT_JOINED` -> `SLOT_AWAY`     | Worker        | During a game, on keepalive timeout, `EOF`, TCP error, failed send, or partial-message timeout |
| `SLOT_AWAY` -> `SLOT_JOINED`     | Main thread (CAS) | A returning client presented the slot's ID and token |
| `SLOT_AWAY` -> `SLOT_DEAD`       | Main thread (CAS) | `RECONNECT_GRACE_MS` passed without the client returning |
| any other -> `SLOT_DEAD`         | Worker        | On `DISCONNECT` or a fatal error (unknown message type) from its client, or on any connection loss outside a game |
| `SLOT_DEAD` -> `SLOT_EMPTY`      | Main thread   | After the worker has exited and been joined with `pthread_join` |

While its worker is running, only that worker writes a slot's liveness, except for the two transitions out of `SLOT_AWAY`. The main thread makes those with a compare-and-swap from `SLOT_AWAY`, and the worker never writes the slot while it is `SLOT_AWAY` (it has no socket), so the two never conflict; the CAS also decides a rejoin that arrives just as the grace period ends. Otherwise the main thread writes liveness only before the worker starts and after the worker has been joined. Liveness is stored with `memory_order_release` and loaded with `memory_order_acquire`. As a result, a thread that sees `SLOT_JOINED` also sees the player ID that the worker wrote before it.

A `SLOT_CONNECTED` worker validates each `CONNECT` itself. An ID that fails `player_id_valid()` (empty, no NUL terminator, or not printable ASCII) gets `ERR_BAD_PLAYER_ID`. Otherwise the worker takes `join_lock` (a spin on `atomic_flag_test_and_set_explicit`, released with `atomic_flag_clear_explicit`) and compares the ID with the other slot's, if that slot is `SLOT_JOINED`. A match gets `ERR_DUPLICATE_PLAYER_ID`. Otherwise the worker writes the ID, stores `SLOT_JOINED`, and releases the lock before sending `ACCEPT`. The lock ensures that two clients sending the same ID at the same moment can't both join. After either error the slot stays `SLOT_CONNECTED`, so the client can retry until its keepalive timeout marks it dead.

The main thread admits a new connection into the first `SLOT_EMPTY` slot. When neither slot is empty, it refuses the connection (see Refused Connections). It goes from waiting to `INIT` only once both slots are `SLOT_JOINED`. If a slot becomes `SLOT_DEAD` while waiting, the main thread tells that worker to exit (`PEND_DISCONNECT`), joins it, and resets the slot to `SLOT_EMPTY`.

### Single-Writer Rule

**Each client socket is written only by that client's worker thread.** No other thread ever calls `send()` on it. The one socket without a worker, a refused connection, is written only by the main thread. As a result, outgoing messages can never interleave on the wire, even when `send()` writes only part of a message and has to be called again.

Other threads deliver messages to a client through that client's outbox:

1. The sending thread writes the message payload into `slots[i].outbox`.
2. It sets the message's flag with `atomic_fetch_or_explicit(&slots[i].pending, PEND_*, memory_order_release)`.
3. The worker takes all pending flags at once with `atomic_exchange_explicit(&slots[i].pending, 0, memory_order_acquire)`. It then sends the flagged messages in a fixed order: `START`, `UPDATE`, `GO`, `DRAW`, `END`, `DISCONNECT`.

The release/acquire pair guarantees that the worker sees the payload written in step 1. `PEND_DRAW` has no outbox payload: when the worker sends it, it reads `draw_state` and sends `DRAW` with that turn only if the opponent's offer bit is still set. Otherwise the offer lapsed while queued, and the worker drops it. A sender writes an outbox field only when the matching flag is clear. Strict turn alternation guarantees this: a worker's previous `UPDATE` has always been sent before its client receives the `GO` that allows the next move.

| Message      | Sent to client `i` by | Delivered |
|:-------------|:----------------------|:----------|
| `KEEPALIVE`  | Worker `i`            | Directly, on its own timer |
| `ACCEPT`     | Worker `i`            | Directly, after a valid `CONNECT` |
| `ERROR`      | Worker `i`            | Directly (including `ERR_BAD_PLAYER_ID`, `ERR_DUPLICATE_PLAYER_ID` and the fatal `ERR_UNKNOWN_TYPE`) |
| `UPDATE` (own move)  | Worker `i`    | Directly, from the move history, after its client's move is accepted |
| `GO` (retry) | Worker `i`            | Directly, after an invalid move |
| `START`      | Main thread           | Through the outbox (`PEND_START`) |
| `UPDATE` (opponent's move) | Opponent's worker | Through the outbox (`PEND_UPDATE`); worker `i` sends every history entry it hasn't sent yet |
| `STATE_RESUME`, replayed `START` and `UPDATE`s | Main thread | Through the outbox (`PEND_RESUME`); worker `i` adopts the new socket and sends them |
| `OPPONENT_STATUS` | Opponent's worker | Through the outbox (`PEND_STATUS`); worker `i` reads the opponent's liveness when it sends it |
| `GO` (new turn) | Main thread or opponent's worker | Through the outbox (`PEND_GO`); worker `i` fills in the time when it sends it |
| `DRAW` (offer) | Opponent's worker  | Through the outbox (`PEND_DRAW`) |
| `END`        | Main thread           | Through the outbox (`PEND_END`) |
| `DISCONNECT` | Main thread           | Through the outbox (`PEND_DISCONNECT`); the worker then closes the socket and exits |
| `DISCONNECT` (after `ERR_UNKNOWN_TYPE`) | Worker `i` | Directly; the worker then closes the socket and marks the slot dead |

### Signals

The server process ignores `SIGPIPE`, so writing to a closed socket returns an error (`EPIPE`) instead of killing the process. Every worker thread blocks `SIGINT` with `pthread_sigmask` before it starts, so only the main thread receives it. The main thread's `SIGINT` handler only sets a flag (`volatile sig_atomic_t exit_requested`). While waiting for players (`WAIT_P1`/`WAIT_P2`) the main thread checks the flag on every pass of its poll loop; if it is set, it stops any worker (which sends `DISCONNECT` to its waiting client) and exits. Once a game has started, nothing else happens until `CLEANUP`, where the main thread exits if the flag is set. Ctrl-C therefore never interrupts a game. Any other way of stopping the server is left to the clients' keepalive timeouts.

### Refused Connections

When both slots are taken, the main thread accepts the extra connection, sends `ERROR` (`ERR_SERVER_FULL`) and `DISCONNECT` with non-blocking sends, and closes the socket. It handles one refused connection at a time, so at most three sockets are open: two players and the one being refused. Beyond that, the server may close further connections without sending anything, or leave them in the listen backlog. If a send would block, the main thread closes the socket anyway rather than wait.

### Reconnection

A worker whose client's connection drops during a game (between sending `START` and `END`), without `DISCONNECT`, closes the socket, clears both draw offer bits, records `away_since`, stores `SLOT_AWAY`, logs the preserved state, and queues `PEND_STATUS` for the opponent. It keeps its game role:

- It keeps running its loop without socket I/O, as a dead worker does.
- If it owns the game state, it keeps ownership. Its clock check still runs, so the absent player can lose on time.
- If ownership is handed to it while it is away (the opponent moved), it starts the turn as usual: `turn_start` is set and the clock runs, but the `GO` is not sent until the client returns.
- The opponent's worker treats `SLOT_AWAY` like a connected opponent. It does not end the game.

**Move history.** Each accepted move is appended to `history` by the owner (write the entry, then store `history_len` with release). Each worker keeps a thread-local count of the entries it has sent. `PEND_UPDATE`, and the worker's own accepted move, mean "send the entries from that count up to `history_len`". Because entries are never changed after they are published, any worker can replay `history[0..history_len)` after an acquire load without owning the game state. A move made while a resume is being sent is either inside the replayed range or sent afterwards by `PEND_UPDATE`, never both.

**Rejoining (main thread).** While a slot is `SLOT_AWAY`, the main thread holds one extra connection, instead of refusing it, and polls it alongside the listener for up to `MESSAGE_TIMEOUT_MS`. Reading it is safe because no worker owns that socket. On its `CONNECT`, the main thread takes `join_lock` and looks for a `SLOT_AWAY` slot with the same ID:

- The token doesn't match: `ERR_BAD_SESSION_TOKEN`.
- No such slot: `ERR_NO_SESSION` (token sent) or `ERR_SERVER_FULL` (no token).
- A match: CAS the slot from `SLOT_AWAY` to `SLOT_JOINED` (if the grace timer won, `ERR_NO_SESSION`), store the socket in `rejoin_fd` (release), and set `PEND_RESUME`.

Rejected connections get `ERROR` and `DISCONNECT` with non-blocking sends and are closed, as in Refused Connections.

**Resuming (worker).** `PEND_RESUME` is handled before every other flag. The worker takes `rejoin_fd`, resets its reader and keepalive timers, and sends, in order:

1. `STATE_RESUME`, with both clocks (`time_left()` subtracts the running turn from whichever client owns the game).
2. The original `START`.
3. `history[0..history_len)`.
4. If it owns the game state and its turn has started, `GO` with the time left.

Then it sets `PEND_STATUS` on the opponent.

**Grace timer (main thread).** During `TURN`, on every wake-up the main thread checks both slots. If one has been `SLOT_AWAY` for `RECONNECT_GRACE_MS`:

- **Its opponent is connected:** the main thread CASes the slot to `SLOT_DEAD`, and the forfeit follows the usual path (see Disconnects & Forfeits).
- **Its opponent is also away:** nobody is left to win, so the game ends tied. The main thread first stores `abandon_tie` (release), then marks both slots `SLOT_DEAD`. `abandon_tie` works like `config_tie` (see Layout Rejection): it is set before any slot is marked dead, so a worker that sees `SLOT_DEAD` also sees the flag and records a tie. The workers check the two flags together as a *forced tie*.

Rejoins are also handled on the main thread, so a rejoin and a grace expiry can never race; the CAS from `SLOT_AWAY` only guards the invariant.

### Draw Offers

A draw offer can arrive from either client at any time, including from the inactive player, whose worker doesn't own the game state. An offer stands only for the turn it names. The current turn number and both offers are therefore kept outside the ownership scheme, packed into one atomic word, `draw_state` = turn << 2 | offer bits (bit `i` for client `i`), so that a turn and its offers always change together:

- The main thread stores turn 0 with no offers in `INIT`, before handing ownership to the first `ACTIVE` worker.
- A worker handles `DRAW` only between sending its client `START` and sending `END`. It tracks this with a thread-local flag, since each match has its own workers. Outside that window it ignores `DRAW`.
- On `DRAW` for turn `t`, worker `i` updates `draw_state` with a compare-and-swap loop (`atomic_compare_exchange_weak_explicit`, `memory_order_acq_rel`):
	- If the word's turn isn't `t` (modulo 65,536), the offer is for another turn, and the worker drops it.
	- If bit `i` is already set, the offer already stands, and the worker does nothing more.
	- Otherwise it sets bit `i`. If the opponent's bit wasn't set, it forwards the offer by setting `PEND_DRAW` on the opponent's slot.
	- If the opponent's bit was set, both players have now offered. The worker doesn't forward anything. If it owns the game state, it records a tie and hands ownership to `MAIN`. Otherwise the owning worker sees both bits at its next wake-up (step 2 of the worker loop) and does so.
- After a valid, non-terminal move, the owning worker stores the next turn with no offers, before handing ownership on. A `DRAW` for the old turn now fails the turn check. An acceptance that completes a pair while the move is being handled is overwritten: the move wins.

### Layout Rejection

A client that rejects the `START` layout sends a Configuration-family `ERROR` and then `DISCONNECT`, and the game must end tied rather than as a forfeit. Its worker may not own the game state, so it sets `config_tie` (release) before handling the `DISCONNECT` that follows, and therefore before storing `SLOT_DEAD`. If it owns the game state, it records the tie and hands ownership to `MAIN` itself. Otherwise the owning worker sees the flag at step 2 of its loop. Because the flag is set before the slot is marked dead, a worker that sees `SLOT_DEAD` with an acquire load also sees the flag, and records a tie instead of a win. A worker handles a Configuration `ERROR` only in the same window as `DRAW`. Any other `ERROR` is ignored.

### Clocks

The clocks are part of the game state, so only the owner reads or writes them. The `ACTIVE` client's worker owns the game state for its whole turn, from before its `GO` is queued until it hands ownership on, so that worker runs its own client's clock:

- **Starting the turn:** when the worker sends a new-turn `GO` (`PEND_GO`), it first checks its client's clock. If the clock is zero, it records the opponent as the winner and hands ownership to `MAIN` without sending `GO`, so a `GO` never carries zero. Otherwise it sends `GO` with `clock[i]` and stores the current `CLOCK_MONOTONIC` time in `turn_start`.
- **During the turn:** at every wake-up (step 2 of the worker loop), if the time elapsed since `turn_start` has reached `clock[i]`, the client has run out of time. The worker records the opponent as the winner and hands ownership to `MAIN`.
- **Retry `GO`:** after an invalid move, the clock keeps running. The retry `GO` carries `clock[i]` minus the whole seconds elapsed so far, which is always at least 1, because the client would already have timed out otherwise.
- **Ending the turn:** after a valid move, the worker subtracts the whole seconds elapsed since `turn_start`, or 1 if less than a second has passed, before handing ownership on.

### Worker Loop

Each worker waits on its socket with `poll()` and a short timeout (`POLL_MS`, 50 ms). The worker must also notice outbox flags and ownership changes, which `poll()` can't wake it for, so the timeout is kept short. On every wake-up it does the following, in order:

1. **Flush the outbox.** It takes the pending flags and sends the flagged messages in order: `STATE_RESUME` (and the replay), `START`, `UPDATE`, `GO`, `DRAW`, `OPPONENT_STATUS`, `END`, `DISCONNECT`. If `PEND_DISCONNECT` was set, it sends `DISCONNECT` (unless its client is dead), closes the socket, and exits the thread.
2. **Check for the end of the game.** If the worker owns the game state, it checks, in order:
	- a forced tie: if `config_tie` (layout rejection) or `abandon_tie` (both players away) is set, it records a tie and hands ownership to `MAIN`;
	- the opponent's liveness: if the slot is `SLOT_DEAD` (not `SLOT_AWAY`), it reads both tie flags again, then records a tie if it's set, or its own client as the winner otherwise, and hands ownership to `MAIN`;
	- the draw offers: if both bits of `draw_state` are set, it records a tie and hands ownership to `MAIN`;
	- its own client's clock: if it has run out, it records the opponent as the winner and hands ownership to `MAIN`.

	These checks come before reading messages, so if a move arrives at the same moment as a layout rejection, the opponent's disconnect, a draw acceptance, or the end of the clock, the move is not applied.
3. **Read messages.** It reads and handles any complete messages according to the server FSM:
	- A `KEEPALIVE` resets the client's keepalive timer.
	- A `MOVE` is classified only if the worker owns the game state; otherwise it gets an `ERROR` (`ERR_NOT_YOUR_TURN`). An invalid move gets the matching Move-family code.
	- A `CONNECT` is validated as described under Client Liveness.
	- A `DRAW` is handled as described under Draw Offers.
	- A Configuration-family `ERROR` is handled as described under Layout Rejection. Any other `ERROR` is ignored.
	- A message with an unknown type gets `ERROR` (`ERR_UNKNOWN_TYPE`) and `DISCONNECT`; the worker then closes the socket and marks the client dead.
	- A `DISCONNECT` marks the client dead (see below). An `EOF` or TCP error marks it away during a game (see Reconnection), and dead otherwise.
4. **Handle keepalives.** If `KEEPALIVE_INTERVAL_MS` has passed since it last sent one, it sends a `KEEPALIVE`. If nothing has arrived from the client for `KEEPALIVE_TIMEOUT_MS`, or a partial message hasn't completed within `MESSAGE_TIMEOUT_MS` of its first byte, it marks the client away during a game, and dead otherwise.

All five intervals are defined in `shared/timing.h`:

| Constant | Value |
|:---------|:-----:|
| `KEEPALIVE_INTERVAL_MS` | 1,000 ms |
| `KEEPALIVE_TIMEOUT_MS` | 60,000 ms |
| `MESSAGE_TIMEOUT_MS` | 10,000 ms |
| `POLL_MS` | 50 ms |
| `RECONNECT_GRACE_MS` | 60,000 ms |

When a worker handles a valid, non-terminal move, it:

1. applies the move to the game state, charges its client's clock (see Clocks), and stores the next turn with no offers into `draw_state`,
2. appends the move to `history` and sends it to its own client as `UPDATE`,
3. sets `ACTIVE` to the opponent,
4. stores the opponent's value into `owner`, and
5. sets `PEND_UPDATE | PEND_GO` on the opponent's slot.

Ownership is handed over before `GO` is queued. Once the opponent's client receives `GO` and replies with `MOVE`, its worker is therefore guaranteed to already own the game state.

For a winning or drawing move, the worker sends `UPDATE` to its own client, queues `PEND_UPDATE` for the opponent, records the result, and hands ownership to `MAIN`. The main thread then queues `PEND_END` for both clients, and the opponent's worker sends `UPDATE` before `END` because of the fixed send order.

### Disconnects & Forfeits

When a worker's client sends `DISCONNECT` or fails fatally, when its connection drops outside a game, or when the main thread ends an absent client's grace period, the slot becomes `SLOT_DEAD` and the worker does no more socket I/O. (A drop during a game first goes through `SLOT_AWAY`; see Reconnection.) Then:

- **If it owns the game state**, it records the opponent as the winner and hands ownership to `MAIN` itself, at step 2 of its loop.
- **If it does not own the game state**, it changes nothing else. The owning worker sees `SLOT_DEAD` within one `POLL_MS`, at step 2 of its loop, and hands ownership to `MAIN` with itself as the winner. Because clients send keepalives on every tick, the owning worker never waits long for the next wake-up.

A dead worker does not exit on its own. It keeps running its loop without socket I/O until the main thread sets `PEND_DISCONNECT`. If ownership is handed to it while its client is dead (for example, the opponent made a move just as this client dropped), it immediately records the opponent as the winner (or a tie, if `config_tie` or `abandon_tie` is set) and hands ownership to `MAIN`. This guarantees that ownership is never handed to a thread that has exited, which would leave no thread able to continue the game.

While the main thread owns the game state (`WAIT_P2`, `INIT`, `FINISH`, `CLEANUP`), it checks both slots' liveness itself. In `FINISH`, it queues `END` only for clients that are not `SLOT_DEAD` (an away client's `END` is dropped). Before `FINISH` it rejects any connection still being held for a rejoin with `ERR_NO_SESSION`. In `CLEANUP`, it queues `PEND_DISCONNECT` for both workers, joins them, closes any `rejoin_fd` that was never adopted, and resets both slots to `SLOT_EMPTY`.

### Client State & Turn Synchronization Scheme

Message flow when Player 1 makes a valid, non-terminal move:

```mermaid
sequenceDiagram
    autonumber
    actor Client1 as Client 1 (ACTIVE)
    participant W1 as Worker 1
    participant W2 as Worker 2
    actor Client2 as Client 2

    Note over W1: owner == CLIENT_1
    Client1->>W1: MOVE (start_x, start_y, end_x, end_y, piece)
    Note over W1: Check slot 2 liveness, draw offers, clock[1]<br>Validate and apply move, charge clock[1]
    alt Valid, non-terminal move
        W1-->>Client1: UPDATE (start_x, start_y, end_x, end_y, piece)
        Note over W1: Append move to history (release history_len)<br>ACTIVE = Client 2<br>store owner = CLIENT_2 (release)<br>slot 2 pending |= UPDATE, GO (release)
        Note over W2: Next wake-up:<br>take pending flags (acquire)<br>send history entries not yet sent
        W2-->>Client2: UPDATE (start_x, start_y, end_x, end_y, piece)
        Note over W2: Check clock[2] > 0<br>turn_start = now
        W2-->>Client2: GO (time = clock[2])
    else Invalid move
        W1-->>Client1: ERROR (ERR_MOVE_* code)
        W1-->>Client1: GO (time remaining)
    end
```

### Board Synchronization

Each client keeps a full local copy of the board. The server sends the whole board only once, as the starting layout in `START` (and again to a player who rejoins a held game, followed by every move so far, so its engine rebuilds the exact position including castling rights, en passant and material). After that, every accepted move is sent as an `UPDATE` to both clients, in the order the server accepted them, so both local boards stay identical to the server's. At the end of the game, `END` tells each client whether it won (`1`), lost (`-1`), or tied (`0`), and its material points from the server's game state.
