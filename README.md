# Fairy Chess over TCP — CS 457 Networking Project

A two-player, terminal chess game played over a custom binary application protocol on TCP. An authoritative, multi-threaded server validates every move with a shared rules engine. Clients keep a local copy of the board, synchronized by `UPDATE` messages. Each player has a chess clock. Draw offers, keepalives and **stateful disconnect/reconnect** are part of the protocol.

The game runs on a CML 1-router, 3-subnet topology. Router R1 is the default gateway, the DHCP server for the client subnets, and the authoritative DNS server for `server.stanton.edu`.

> **Language note.** The project is written in C (C11 + pthreads), as recorded in the approved Statement of Work (`sprint_0_sow.md`, §1, "Implementation Language: C"). The deliverables table names `client.py` and `server.py`. In this repository they correspond to the `client` and `server` binaries built from `src/client.c` and `src/server.c`.

## Requirements

- Linux (glibc ≥ 2.32), `gcc`, `make`
- Python 3 (only for the end-to-end test, `tests/reconnect_test.py`)

## Build & Test

```sh
make            # builds ./server, ./client and build/test_engine
make test       # rules-engine and wire-format unit tests
make e2e        # end-to-end disconnect/reconnect test on localhost (about 5 s)
make e2e-grace  # the same, plus the 60-second grace-period forfeit
make example    # scripted example game: Morphy's "Opera Game" (1858), ending in checkmate
```

`tests/example_game.py` plays a complete, historically accurate game through the real server and two clients. It includes captures, checks, queenside castling (`e1c1`) and checkmate, plus a move typed out of turn and an illegal move that the server refuses. Useful options: `--delay 1.5 --echo` (slow, showing both clients' screens), `--reconnect` (White is dropped with Ctrl-C after move 10 and resumes), `--server-verbose` / `--client-verbose`, and `--host server.stanton.edu --port 8080 --no-server` to play against a server that is already running.

## Running

```sh
./server -p 8080                            # on the Server node, listens on 0.0.0.0:8080
./client -i server.stanton.edu -p 8080      # on each Client node
```

| Program | Flag | Meaning |
|:--|:--|:--|
| `server` | `-p PORT` | TCP port to listen on (1–65535), on all interfaces (`0.0.0.0`) |
| `client` | `-i HOSTNAME` | Server DNS hostname (or IPv4 address), resolved with `getaddrinfo()` |
| `client` | `-p PORT` | Server TCP port |
| both | `-v` | Verbose: log events with the time since startup (see below) |
| both | `-h` | Show help |

**Verbose mode (`-v`).** The server adds timestamped lines (`[server +12.345]`) to its log. They show each accepted or refused connection with the peer's address, every message except keepalives (`Alice <- GO` was sent to Alice, `Alice -> MOVE` came from her), FSM state changes, turn hand-offs and slots being cleared. A client that has sent nothing is reported every 5 seconds, with the time left before its keepalive timeout. So is the grace time left for an away player. The client writes the same kind of trace to **stderr** (`[debug +1.234]`), so it doesn't mix with the board: DNS resolution, `connect()` timing, the session token file, messages, state changes and a silent server. Use `./client -v -i server.stanton.edu -p 8080 2>client.log` and `tail -f client.log` in another terminal.

The client asks for a player ID (1–15 printable characters), waits for a second player, and then plays. These commands are available in game:

- a move such as `e2e4`, `e7e8q` (promotion) or `e1g1` (castling)
- `draw` — offer a draw, or accept the opponent's offer
- `help`
- `quit` — leave; **during a game this is a forfeit**

Ctrl-C stops the server at once if no game is in progress (a waiting client is disconnected). During a game, the server finishes the game first, then exits.

## Stateful Disconnect & Reconnect

If a client's connection drops mid-game (Ctrl-C, closed terminal, `kill`, network loss), the server does **not** end the game:

1. **State preservation.** The server sees `EOF`, `ECONNRESET`/`EPIPE` (C's `ConnectionResetError`/`BrokenPipeError`), or a keepalive timeout. It marks the player `TEMPORARILY_DISCONNECTED` and keeps the board, move history, scores, clocks and turn in memory for **60 seconds**. The opponent receives `OPPONENT_STATUS` (away). The absent player's clock keeps running if it is their turn. The opponent can still make their own move.
2. **Re-connection handshake.** Run the client again with the **same player ID**:
   ```sh
   ./client -i server.stanton.edu -p 8080
   ```
   The client sends the session token it saved from `ACCEPT` (in `~/.fairychess/`). The server re-attaches the new socket only if the ID *and* token match the absent seat. Anyone else using that alias gets `ERR_BAD_SESSION_TOKEN`.
3. **Resumption.** The server sends `STATE_RESUME` (opponent, colour, both clocks, move count). It then replays the original `START` and every move as `UPDATE`, and sends `GO` if it is your turn. The opponent receives `OPPONENT_STATUS` (reconnected). Play continues with no state lost.

If the player doesn't return within 60 seconds, the game is a forfeit. Only `quit` forfeits immediately.

## Repository Layout

```
src/server.c             Server: main thread (lifecycle, rejoin handshake, grace timer) + one worker thread per client
src/client.c             Client: single-threaded poll() loop over the socket and the keyboard
src/cli.c, cli.h         -i / -p / -h argument parsing
shared/protocol.h        Wire format: message structs, error codes, payload sizes
shared/net.c, net.h      Framing (Reader), send helpers, message/error names
shared/engine.c, .h      Chess rules engine shared by client and server
shared/timing.h          Keepalive, message, poll and reconnect-grace timings
tests/test_engine.c      Unit tests (engine, wire format)
tests/reconnect_test.py  End-to-end reconnect test (real server + clients)
tests/example_game.py    Scripted example game (the Opera Game) through the real server and clients

sprint_0_sow.md          Statement of Work
sprint_1_protocol.md     Application protocol blueprint
sprint_1_fsm.md          Client and server finite state machines
sprint_2_concurrency.md  Server concurrency design
sprint_4_topology.yaml   CML topology export
sprint_4_*.pcap/.pdf     Sprint 4 DNS capture and network report
sprint_5_report.md       Sprint 5 impairment, reconnection and architecture report
docs/ai_prompts.md       How AI assistance was constrained
docs/open_issues.md      Specification gaps and interim decisions
```
