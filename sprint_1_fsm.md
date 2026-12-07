# Game State Machine (FSM) Design

## 2.3 Game Finite State Machine (FSM) Design

### Error Handling

Every `ERROR` carries a code from the families defined in `sprint_1_protocol.md` (Error Codes). "Other message" transitions send `ERR_UNEXPECTED_MESSAGE`, a `MOVE` from the inactive player gets `ERR_NOT_YOUR_TURN`, and an invalid move gets the matching Move-family code (`ERR_MOVE_*`).

`DRAW` may be sent at any time, so it is never an "other message": states that don't act on it ignore it.

A peer must never respond to an `ERROR` with an `ERROR`. A received `ERROR` is reported to the user (client) or ignored (server), and never triggers an "other message" response. This prevents two peers from exchanging `ERROR` messages indefinitely. The one exception on the server is a Configuration-family `ERROR` during `TURN`, which ties the game.

Some errors are fatal (see `sprint_1_protocol.md`, Fatal Errors). The peer that detects one sends `ERROR`, then `DISCONNECT`, and closes the connection:
- `ERR_UNKNOWN_TYPE`, by either side, in any state
- a Configuration-family code, by a client that receives an invalid `START`
- `ERR_UPDATE_BAD_STATE`, by a client whose engine rejects an `UPDATE`

### Server-Side

The server FSM describes the server's behavior as a whole. `sprint_2_concurrency.md` describes which thread performs each step. In particular, each client's worker thread sends all messages to its client, including keepalives, and detects that client's disconnects and timeouts.

A connection that has been accepted but hasn't yet joined with a valid `CONNECT` is *unassigned*. It has its own keepalive timer, which any message from it resets.

"Tick" is every `KEEPALIVE_INTERVAL_MS` (one second), and a "keepalive timeout" is `KEEPALIVE_TIMEOUT_MS` (one minute) without any message from that peer. Both are defined in `shared/timing.h`.

Ctrl-C (`SIGINT`) sets `EXIT`. In `WAIT_P1` and `WAIT_P2` no game is in progress, so the server sends `DISCONNECT` to `C1` if set and exits at once. From `INIT` on, `EXIT` takes effect only at `CLEANUP`, after the current game completes.

During a game, a client whose connection drops without `DISCONNECT` is *away* (`TEMPORARILY_DISCONNECTED`). The server stays in `TURN` and holds the game for `RECONNECT_GRACE_MS` (one minute), waiting for the player to rejoin (see `sprint_1_protocol.md`, Disconnects & Reconnection).

<details><summary>Text</summary>

In every state:
- on a new connection while both player slots are taken and neither player is away:
	- send `ERROR` (`ERR_SERVER_FULL`) and `DISCONNECT` to it, and close it
	- beyond three simultaneous connections, the server may instead drop it without a message
- on a message with an unknown type from any connection `U`:
	- send `ERROR` (`ERR_UNKNOWN_TYPE`) and `DISCONNECT` to `U`, and close it
	- handle it as a disconnect from `U` (below)
- on keepalive timeout, `EOF` or TCP error from an unassigned connection:
	- close it

`WAIT_P1`:
- on `CONNECT` with a valid ID:
	- assign client to `C1`
	- respond `ACCEPT`
	- go to `WAIT_P2`
- on `CONNECT` with an invalid ID (empty, no NUL terminator, or a byte outside printable ASCII `0x20`–`0x7E` before it):
	- send `ERROR` (`ERR_BAD_PLAYER_ID`)
	- keep the connection open, so the client can retry
- on `KEEPALIVE` from an unassigned connection:
	- reset its keepalive timer
- on `ERROR` OR
- on `DRAW`:
	- ignore
- on other message:
	- send `ERROR` (`ERR_UNEXPECTED_MESSAGE`)
- on `EXIT` (Ctrl-C):
	- exit

`WAIT_P2`:
- on tick:
	- send `KEEPALIVE` to `C1`
- on `CONNECT` from not `C1` with a valid ID that differs from `C1`'s:
	- assign client to `C2`
	- respond `ACCEPT`
	- go to `INIT`
- on `CONNECT` from not `C1` with an invalid ID:
	- send `ERROR` (`ERR_BAD_PLAYER_ID`)
	- keep the connection open, so the client can retry
- on `CONNECT` from not `C1` with `C1`'s ID:
	- send `ERROR` (`ERR_DUPLICATE_PLAYER_ID`)
	- keep the connection open, so the client can retry
- on `KEEPALIVE` from `C1` or an unassigned connection:
	- reset its keepalive timer
- on `ERROR` OR
- on `DRAW`:
	- ignore
- on other message:
	- send `ERROR` (`ERR_UNEXPECTED_MESSAGE`)
- on `DISCONNECT` from `C1` OR
- on keepalive timeout from `C1` OR
- on `EOF` from `C1` OR
- on TCP error from `C1`:
	- clear `C1`
	- go to `WAIT_P1`
- on `EXIT` (Ctrl-C):
	- send `DISCONNECT` to `C1`
	- exit

`INIT`:
- initialize game state with the standard layout
- set both clocks to `CLOCK_DEFAULT_SECONDS` (ten minutes)
- set the turn number to 0, with no draw offers
- assign `ACTIVE` to `C1` or `C2` at random; `ACTIVE` plays white and the other player black
- send `START` to `C1` and `C2`, each with its opponent's ID, its own colour, and the layout
- send `GO` to `ACTIVE` with its remaining time, and start its clock
- go to `TURN`

`TURN`:
- on tick:
	- send `KEEPALIVE` to `C1` and `C2`
- on `MOVE` from `ACTIVE`:
	- go to `CLASSIFY`
- on `MOVE` from not `ACTIVE`:
	- send `ERROR` (`ERR_NOT_YOUR_TURN`)
- on `KEEPALIVE` from `C1` or `C2`:
	- reset that client's keepalive timer
- on `DRAW` for any turn but the current one:
	- ignore
- on `DRAW` for the current turn from `C1` or `C2` as `X`, if the opponent of `X` has offered on this turn:
	- classify game as tied
	- go to `FINISH`
- on `DRAW` for the current turn from `C1` or `C2` as `X`, if neither has offered on this turn:
	- record `X`'s offer
	- send `DRAW` (same turn) to the opponent of `X`
- on `DRAW` for the current turn from a client that has already offered on it:
	- ignore
- on `ACTIVE`'s clock running out:
	- classify opponent of `ACTIVE` as winner
	- go to `FINISH`
- on `ERROR` with a Configuration-family code from `C1` or `C2`:
	- classify game as tied (this takes precedence over the `DISCONNECT` that follows)
	- go to `FINISH`
- on any other `ERROR`:
	- ignore
- on other message:
	- send `ERROR` (`ERR_UNEXPECTED_MESSAGE`)
- on `DISCONNECT` from `C1` or `C2` as `D`:
	- classify opponent of `D` as winner
	- clear `D`
	- go to `FINISH`
- on keepalive timeout from `C1` or `C2` as `D` OR
- on `EOF` from `C1` or `C2` as `D` OR
- on TCP error from `C1` or `C2` as `D`:
	- mark `D` away (`TEMPORARILY_DISCONNECTED`) and start its grace timer
	- keep the board, scores, move history, clocks and `ACTIVE` (`D`'s clock keeps running if it is `ACTIVE`)
	- drop any draw offers
	- send `OPPONENT_STATUS` (`OPP_AWAY`, grace seconds left) to the opponent of `D`
	- go to `TURN`
- on a new connection while a player is away:
	- hold it (at most one at a time) and wait up to `MESSAGE_TIMEOUT_MS` for its `CONNECT`
- on `CONNECT` from the held connection with the away player's ID and session token:
	- attach the connection to that player's seat and mark it present
	- send `STATE_RESUME` (opponent ID, colour, both clocks, move count), the original `START`, and every accepted move as `UPDATE`
	- if that player is `ACTIVE`, send `GO` with its remaining time
	- send `OPPONENT_STATUS` (`OPP_RECONNECTED`) to its opponent
	- go to `TURN`
- on `CONNECT` from the held connection with the away player's ID and a wrong token:
	- send `ERROR` (`ERR_BAD_SESSION_TOKEN`) and `DISCONNECT`, and close it
- on `CONNECT` from the held connection with any other ID, on any other message, or on no `CONNECT` in time:
	- send `ERROR` (`ERR_NO_SESSION` if it carried a token, otherwise `ERR_SERVER_FULL`; `ERR_UNEXPECTED_MESSAGE` for another message) and `DISCONNECT`, and close it
- on an away player's grace timer expiring, while its opponent is connected:
	- classify the opponent of the away player as winner
	- clear the away player
	- go to `FINISH`
- on an away player's grace timer expiring, while its opponent is also away:
	- classify game as tied
	- clear both players
	- go to `FINISH`

`CLASSIFY`:
- if invalid:
	- send `ERROR` to `ACTIVE` with the matching `ERR_MOVE_*` code
	- send `GO` to `ACTIVE` with its remaining time (its clock keeps running)
	- go to `TURN`
- if victory:
	- send `UPDATE` to `C1` and `C2`
	- classify `ACTIVE` as winner
	- go to `FINISH`
- if draw:
	- send `UPDATE` to `C1` and `C2`
	- classify game as tied
	- go to `FINISH`
- otherwise:
	- charge `ACTIVE`'s clock for the turn: the whole seconds elapsed since its `GO`, and at least one second
	- send `UPDATE` to `C1` and `C2`
	- advance the turn number, dropping any draw offers
	- swap `ACTIVE`
	- if `ACTIVE`'s clock is zero:
		- classify opponent of `ACTIVE` as winner
		- go to `FINISH`
	- otherwise:
		- send `GO` to `ACTIVE` with its remaining time, and start its clock
		- go to `TURN`

`FINISH`:
- send `END` to `C1` and `C2` if set, with `victory` from each receiver's perspective:
	- winner receives won (`1`), loser receives lost (`-1`)
	- on a tie, both receive tied (`0`)
- and with each receiver's material points
- go to `CLEANUP`

`CLEANUP`:
- send `DISCONNECT` to `C1` and `C2` if set
- if `EXIT` (Ctrl-C was pressed):
	- exit
- otherwise:
	- go to `WAIT_P1`

</details>

```mermaid
stateDiagram-v2
	direction TB

	[*] --> WAIT_P1

	state "Waiting for Player 1" as WAIT_P1
	state "Waiting for Player 2" as WAIT_P2
	state "Initialize Match" as INIT
	state "Process Turns" as TURN
	state "Classify Move" as CLASSIFY
	state "Finish Match" as FINISH
	state "Cleanup" as CLEANUP

	%% Every state also: extra connection when full and nobody away -> send ERROR (ERR_SERVER_FULL), DISCONNECT, close;
	%% unknown type from U -> send ERROR (ERR_UNKNOWN_TYPE), DISCONNECT, close, then handle as a disconnect from U

	%% WAIT_P1
	WAIT_P1 --> WAIT_P2 : CONNECT, valid ID -> assign C1, send ACCEPT
	WAIT_P1 --> WAIT_P1 : CONNECT, invalid ID -> send ERROR (ERR_BAD_PLAYER_ID), keep connection
	WAIT_P1 --> WAIT_P1 : KEEPALIVE -> reset that connection's keepalive timer
	WAIT_P1 --> WAIT_P1 : ERROR / DRAW -> ignore
	WAIT_P1 --> WAIT_P1 : Other message -> send ERROR (ERR_UNEXPECTED_MESSAGE)
	WAIT_P1 --> [*] : EXIT (Ctrl-C) -> exit

	%% WAIT_P2
	WAIT_P2 --> INIT : CONNECT from not C1, valid new ID -> assign C2, send ACCEPT
	WAIT_P2 --> WAIT_P2 : CONNECT, invalid ID -> send ERROR (ERR_BAD_PLAYER_ID), keep connection
	WAIT_P2 --> WAIT_P2 : CONNECT, C1's ID -> send ERROR (ERR_DUPLICATE_PLAYER_ID), keep connection
	WAIT_P2 --> WAIT_P2 : tick -> send KEEPALIVE to C1
	WAIT_P2 --> WAIT_P2 : KEEPALIVE -> reset that connection's keepalive timer
	WAIT_P2 --> WAIT_P2 : ERROR / DRAW -> ignore
	WAIT_P2 --> WAIT_P2 : Other message -> send ERROR (ERR_UNEXPECTED_MESSAGE)
	WAIT_P2 --> WAIT_P1 : DISCONNECT / timeout / EOF / TCP error from C1 -> clear C1
	WAIT_P2 --> [*] : EXIT (Ctrl-C) -> send DISCONNECT to C1, exit

	%% INIT
	INIT --> TURN : Initialize state (standard layout), set clocks, turn 0, assign ACTIVE randomly (white), send START (with colour), send GO (time) to ACTIVE

	%% TURN
	TURN --> CLASSIFY : MOVE from ACTIVE -> classify move
	TURN --> TURN : MOVE from not ACTIVE -> send ERROR (ERR_NOT_YOUR_TURN)
	TURN --> TURN : tick -> send KEEPALIVE to C1, C2
	TURN --> TURN : KEEPALIVE from C1 or C2 -> reset that client's keepalive timer
	TURN --> TURN : DRAW for another turn, or repeated -> ignore
	TURN --> TURN : DRAW for this turn from X, no offer yet -> record offer, send DRAW to opponent
	TURN --> FINISH : DRAW for this turn from X, opponent has offered -> classify game as tied
	TURN --> FINISH : ACTIVE's clock runs out -> classify opponent of ACTIVE as winner
	TURN --> FINISH : Configuration-family ERROR -> classify game as tied
	TURN --> TURN : Other ERROR -> ignore
	TURN --> TURN : Other message -> send ERROR (ERR_UNEXPECTED_MESSAGE)
	TURN --> FINISH : DISCONNECT from C1 or C2 as D -> classify opponent of D as winner, clear D
	TURN --> TURN : timeout / EOF / TCP error from D -> mark D away, hold state, start grace timer, send OPPONENT_STATUS (away) to opponent
	TURN --> TURN : new connection while D away -> hold it, wait for CONNECT
	TURN --> TURN : CONNECT with D's ID and token -> re-attach socket, send STATE_RESUME, START, all UPDATEs, GO if ACTIVE; OPPONENT_STATUS (back) to opponent
	TURN --> TURN : CONNECT with D's ID, wrong token / other ID -> send ERROR (ERR_BAD_SESSION_TOKEN / ERR_NO_SESSION / ERR_SERVER_FULL), DISCONNECT, close
	TURN --> FINISH : D's grace timer expires, opponent connected -> classify opponent of D as winner, clear D
	TURN --> FINISH : D's grace timer expires, opponent also away -> classify game as tied, clear both

	%% CLASSIFY
	CLASSIFY --> FINISH : Victory -> send UPDATE, classify ACTIVE as winner
	CLASSIFY --> FINISH : Draw -> send UPDATE, classify game as tied
	CLASSIFY --> TURN : Invalid MOVE -> send ERROR (ERR_MOVE_*) to ACTIVE, send GO (time) to ACTIVE
	CLASSIFY --> TURN : Valid non-terminal MOVE -> charge clock (min 1 s), send UPDATE, advance turn, swap ACTIVE, send GO (time) to ACTIVE
	CLASSIFY --> FINISH : Valid non-terminal MOVE, new ACTIVE's clock is zero -> charge clock, send UPDATE, advance turn, swap ACTIVE, classify opponent of ACTIVE as winner

	%% FINISH
	FINISH --> CLEANUP : Send END to C1 and C2 if set (won 1 / lost -1 / tied 0, with points)

	%% CLEANUP
	CLEANUP --> WAIT_P1 : Send DISCONNECT to C1 and C2 if set
	CLEANUP --> [*] : EXIT (Ctrl-C during the game) -> send DISCONNECT to C1 and C2 if set, exit
```

### Client-Side

<details><summary>Text</summary>

In every state but `ENTER` and `FINISH`:
- on a message with an unknown type:
	- send `ERROR` (`ERR_UNKNOWN_TYPE`) and `DISCONNECT` to server
	- exit
- on user `quit`:
	- send `DISCONNECT` to server (a forfeit during a game)
	- forget the session token
	- exit
- on Ctrl-C (`SIGINT`), a closed terminal (`SIGHUP`) or `SIGTERM`:
	- in `PAIR` or `WAIT`: as `quit`
	- in `RESUME` or `TURN`: close the connection without `DISCONNECT`, keep the session token, tell the user how to rejoin, and exit (the server holds the game)

`ENTER`:
- resolve the server's hostname; on failure, print the DNS error message and exit with status 1
- connect to the server; on failure, print an error message and exit with status 1
- load the session token saved for this player ID, if any
- send `CONNECT` to server (with the token, or all zero)
- go to `PAIR`

`PAIR`:
- on tick:
	- send `KEEPALIVE` to server
- on `ACCEPT`:
	- save its session token
	- initialize game state
	- go to `WAIT`
- on `STATE_RESUME`:
	- record the opponent, own colour, clocks and number of moves to replay
	- go to `RESUME`
- on `ERROR` (`ERR_BAD_SESSION_TOKEN` or `ERR_NO_SESSION`) from server:
	- warn user and forget the session token (the server's `DISCONNECT` follows)
- on `ERROR` (`ERR_BAD_PLAYER_ID` or `ERR_DUPLICATE_PLAYER_ID`) from server:
	- warn user and ask for another ID
	- send `CONNECT` to server with the new ID
	- go to `PAIR`
- on `KEEPALIVE` from server:
	- reset keepalive timer
- on any other `ERROR` from server:
	- warn user
- on `DRAW` from server:
	- ignore
- on other message:
	- send `ERROR` (`ERR_UNEXPECTED_MESSAGE`)
- on `DISCONNECT` from server OR
- on keepalive timeout from server OR
- on `EOF` from server OR
- on TCP error from server:
	- exit

`RESUME`:
- on tick:
	- send `KEEPALIVE` to server
- on `START` from server:
	- set up game state from the layout (an invalid layout is handled as in `WAIT`)
	- if no moves are to be replayed: show the board and clocks, go to `TURN`
- on `UPDATE` from server:
	- apply it silently; if the local engine rejects it, send `ERROR` (`ERR_UPDATE_BAD_STATE`) and `DISCONNECT`, and exit
	- after the last move to replay: show the board and clocks, go to `TURN`
- on `END` from server:
	- go to `FINISH`
- otherwise as `TURN`

`WAIT`:
- on tick:
	- send `KEEPALIVE` to server
- on `START` from server with a valid layout:
	- set up game state from the layout, at turn 0, and record its own colour
	- go to `TURN`
- on `START` from server with an invalid layout:
	- send `ERROR` to server (the matching `ERR_CONFIG_*` code)
	- send `DISCONNECT` to server
	- exit
- on `END` from server:
	- go to `FINISH`
- on `KEEPALIVE` from server:
	- reset keepalive timer
- on `ERROR` from server:
	- warn user
- on `DRAW` from server:
	- ignore
- on other message:
	- send `ERROR` to server (`ERR_UNEXPECTED_MESSAGE`)
- on `DISCONNECT` from server OR
- on keepalive timeout from server OR
- on `EOF` from server OR
- on TCP error from server:
	- exit

`TURN`:
- on tick:
	- send `KEEPALIVE` to server
- on `GO` from server with nonzero time:
	- show the remaining time from `GO`
	- prompt user for move
	- send `MOVE` to server
	- go to `TURN`
- on `GO` from server with zero time:
	- send `ERROR` to server (`ERR_ZERO_TIME`)
	- go to `TURN`
- on `DRAW` for the current turn from server:
	- tell the user the opponent offers a draw
	- go to `TURN`
- on `DRAW` for any other turn from server:
	- ignore
- on user draw request:
	- send `DRAW` to server with the current turn number (this doesn't use up the user's turn)
	- go to `TURN`
- on `ERROR` from server:
	- warn user
	- go to `TURN`
- on `UPDATE` that the local engine accepts:
	- update game state and advance the turn number
	- go to `TURN`
- on `UPDATE` that the local engine rejects:
	- send `ERROR` to server (`ERR_UPDATE_BAD_STATE`)
	- send `DISCONNECT` to server
	- exit
- on `OPPONENT_STATUS` from server:
	- tell the user the opponent is temporarily disconnected (with the grace time left) or has reconnected
	- go to `TURN`
- on `END`:
	- go to `FINISH`
- on `KEEPALIVE` from server:
	- reset keepalive timer
- on other message:
	- send `ERROR` to server (`ERR_UNEXPECTED_MESSAGE`)
- on `DISCONNECT` from server:
	- exit
- on keepalive timeout from server OR
- on `EOF` from server OR
- on TCP error from server:
	- tell the user to run the client again to resume (the session token is kept)
	- exit

`FINISH`:
- display result from `END` (won, lost, or tied) and the score summary (its material points)
- send `DISCONNECT` to server if set
- forget the session token
- exit

</details>

```mermaid
stateDiagram-v2
	direction TB

	[*] --> ENTER

	state "Enter / Connect" as ENTER
	state "Pairing" as PAIR
	state "Waiting for Match" as WAIT
	state "Resuming Match" as RESUME
	state "Process Turns" as TURN
	state "Finish Match" as FINISH

	%% PAIR, WAIT and TURN also: unknown type -> send ERROR (ERR_UNKNOWN_TYPE), DISCONNECT, exit
	%% PAIR, WAIT, RESUME and TURN also: quit -> send DISCONNECT, forget token, exit (forfeit during a game)
	%% PAIR and WAIT also: Ctrl-C / SIGHUP -> as quit
	%% RESUME and TURN also: Ctrl-C / SIGHUP -> close without DISCONNECT, keep token, exit (server holds the game)

	%% ENTER
	ENTER --> PAIR : Resolve hostname, connect, load saved token, send CONNECT (ID, token)
	ENTER --> [*] : DNS or connection failure -> print error, exit (status 1)

	%% PAIR
	PAIR --> PAIR : tick -> send KEEPALIVE
	PAIR --> WAIT : ACCEPT -> save session token, initialize game state
	PAIR --> RESUME : STATE_RESUME -> record opponent, colour, clocks, move count
	PAIR --> PAIR : ERROR (ERR_BAD_SESSION_TOKEN / ERR_NO_SESSION) -> warn user, forget token
	PAIR --> PAIR : ERROR (ERR_BAD_PLAYER_ID / ERR_DUPLICATE_PLAYER_ID) -> ask for another ID, send CONNECT
	PAIR --> PAIR : KEEPALIVE -> reset keepalive timer
	PAIR --> PAIR : Other ERROR -> warn user
	PAIR --> PAIR : DRAW -> ignore
	PAIR --> PAIR : Other message -> send ERROR (ERR_UNEXPECTED_MESSAGE)
	PAIR --> [*] : DISCONNECT / keepalive timeout / EOF / TCP error -> exit

	%% WAIT
	WAIT --> WAIT : tick -> send KEEPALIVE
	WAIT --> TURN : START (valid layout) -> set up game state, turn 0, record colour
	WAIT --> [*] : START (invalid layout) -> send ERROR (ERR_CONFIG_*), send DISCONNECT, exit
	WAIT --> FINISH : END
	WAIT --> WAIT : KEEPALIVE -> reset keepalive timer
	WAIT --> WAIT : ERROR -> warn user
	WAIT --> WAIT : DRAW -> ignore
	WAIT --> WAIT : Other message -> send ERROR (ERR_UNEXPECTED_MESSAGE)
	WAIT --> [*] : DISCONNECT / keepalive timeout / EOF / TCP error -> exit

	%% RESUME
	RESUME --> RESUME : START -> set up layout
	RESUME --> RESUME : UPDATE (not the last) -> replay silently
	RESUME --> TURN : last UPDATE (or START with no moves) -> show board and clocks
	RESUME --> [*] : UPDATE (rejected) -> send ERROR (ERR_UPDATE_BAD_STATE), send DISCONNECT, exit
	RESUME --> FINISH : END

	%% TURN
	TURN --> TURN : OPPONENT_STATUS -> tell user opponent is away / back
	TURN --> TURN : tick -> send KEEPALIVE
	TURN --> TURN : GO (time > 0) -> show remaining time, prompt user, send MOVE
	TURN --> TURN : GO (time 0) -> send ERROR (ERR_ZERO_TIME)
	TURN --> TURN : DRAW for this turn -> show opponent's draw offer
	TURN --> TURN : DRAW for another turn -> ignore
	TURN --> TURN : user draw request -> send DRAW (current turn)
	TURN --> TURN : ERROR -> warn user
	TURN --> TURN : UPDATE (accepted) -> update game state, advance turn
	TURN --> [*] : UPDATE (rejected) -> send ERROR (ERR_UPDATE_BAD_STATE), send DISCONNECT, exit
	TURN --> TURN : KEEPALIVE -> reset keepalive timer
	TURN --> FINISH : END
	TURN --> TURN : Other message -> send ERROR (ERR_UNEXPECTED_MESSAGE)
	TURN --> [*] : DISCONNECT -> exit
	TURN --> [*] : keepalive timeout / EOF / TCP error -> tell user to rerun to resume, keep token, exit

	%% FINISH
	FINISH --> [*] : Display result (won / lost / tied) and points, send DISCONNECT if set, forget token, exit
```

### Disconnects

C exposes TCP exceptions through negative returns plus `errno`.

Graceful disconnects (`DISCONNECT` messages) and abrupt terminations (timeouts, `EOF`, and TCP errors such as `ECONNRESET` and `EPIPE`, the C counterparts of Python's `ConnectionResetError` and `BrokenPipeError`) are handled differently during a game. The server process ignores `SIGPIPE`, so a write to a dead socket returns `EPIPE` instead of killing the server.

- While waiting for players, any disconnect clears the slot.
- During a game, a graceful disconnect is a forfeit. An abrupt one marks the player away and holds the game for `RECONNECT_GRACE_MS`. The player resumes by running the client again with the same ID, and forfeits only if it doesn't return in time.
- On the client, losing the server mid-game keeps the session token so the user can rejoin. Otherwise it is treated as a program failure.

To handle exceptions and disconnects through `recv`, the read-loop must handle negative and zero lengths as connection terminations.