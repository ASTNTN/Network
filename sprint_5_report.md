# Sprint 5 Report: Link Degradation Testing, Stateful Reconnection & Architecture

**Course:** CS 457 - Computer Networks
**Project:** Fairy Chess over TCP (`server.stanton.edu`)
**Video walkthrough:** `sprint_5_video_walkthrough.mp4` <!-- TODO: or paste a direct streamable link here -->

---

# Part A - Impairment & Stateful Reconnection Testing

## A.1 CML Link Condition Parameters

![CML Link Condition on the R1 Gi0/3 link: latency 250 ms, jitter 20 ms, loss 10 %, enabled](images/cml_link_condition.png)

| Parameter | Value applied |
|:--|:--|
| Link | R1 Gi0/3 <-> AS-SW0 (the Server's link; AS-SW0 <-> AS-Server eth0) |
| Latency | 250 ms |
| Jitter | 20 ms |
| Packet loss | 10% |

(Note: This link goes through an additional unmanaged switch AS-SW0 between R1 Gi0/3 and AS-Server eth0, which was used to provide an external connection to the server. This switch has no additional effect beyond this external access)

## A.2 Wireshark Link Degradation Analysis (`sprint_5_degraded_network.pcap`)

Captured on the impaired link (R1 Gi0/3 <-> AS-SW0) while playing under the impairment above. Game traffic is TCP to port 8080.

| | |
|:--|:--|
| Duration | 120.1 s, 718 frames (698 TCP; the other 20 are CDP, Ethernet loopback and DEC MOP frames from the network devices) |
| Client 1 `ASTNTN` (White) | `192.168.10.2:37466 <-> 192.168.20.100:8080`, frames 7-713, 368 frames |
| Client 2 `XANDER` (Black), first connection | `192.168.11.2:60818 <-> 192.168.20.100:8080`, frames 23-523, 245 frames |
| Client 2 `XANDER` after reconnecting | `192.168.11.2:35824 <-> 192.168.20.100:8080`, frames 541-716, 85 frames |
| Game | 1.e4 e5 2.Nf3 d6 3.d4 Bg4 4.dxe5 Bxf3 5.Qxf3 dxe5 6.Bc4 Nf6; Client 2 dropped and rejoined after 5.Qxf3; Client 1 quit after 6...Nf6, a forfeit: Client 2 received `END` won, 4 material points (frame 711) |

Wireshark's TCP analysis of the capture (*Analyze -> Expert Information*):

| Event | Display filter | Frames |
|:--|:--|--:|
| Retransmission (one of them spurious) | `tcp.analysis.retransmission` | 14 |
| Retransmitted 1-byte segment, labelled "TCP keep-alive" (see below) | `tcp.analysis.keep_alive && tcp.len == 1` | 22 |
| Duplicate ACK | `tcp.analysis.duplicate_ack` | 17 |
| Out-of-order segment | `tcp.analysis.out_of_order` | 8 |
| Previous segment not captured (a packet dropped before the capture point) | `tcp.analysis.lost_segment` | 33 |
| D-SACK (the receiver reports a segment it got twice) | `tcp.options.sack.dsack` | 9 |

The game's `KEEPALIVE` message is a single header byte. Wireshark files a retransmitted 1-byte segment (sequence number one below the next expected byte) as a *TCP keep-alive* instead of a retransmission. For example, frame 83 re-sends the byte at seq 133 that frame 80 sent. So the real number of retransmissions is about 36, not 14. The 33 *previous segment not captured* gaps are the 10 % loss itself: CML drops those packets on the link before they reach the capture point, and they show up only as holes in the sequence numbers.

The game data adds up to a few bytes per second: 1-byte keepalives every second each way, a 6-byte `MOVE` and the 5-11-byte `UPDATE`/`GO` messages each turn. So most segments are 1 byte long, and the sender usually has too little outstanding data to produce the three duplicate ACKs a fast retransmit needs. Most losses are therefore repaired by SACK-driven or timeout retransmissions, which is why the delays below are up to several seconds.

### TCP Retransmissions - `tcp.analysis.retransmission`

![Annotated Wireshark capture: lost UPDATE e7e5 + GO to Client 1, Dup ACK with SACK, and the re-sent segment (frames 219-234)](images/wireshark_retransmission.png)

The clearest case is the reply to Black's 1...e5 (`tcp.stream eq 0`, frames 210-234):

```
No.  Time     Source           Destination      Info / game messages in the payload
210  52.988   192.168.11.2     192.168.20.100   Client 2 -> MOVE e7e5
213  53.224   192.168.20.100   192.168.11.2     UPDATE e7e5 to Client 2 (arrives)
  -  ~53.2    192.168.20.100   192.168.10.2     UPDATE e7e5 + GO 584 s to Client 1: dropped, never captured
219  53.992   192.168.20.100   192.168.10.2     [TCP Previous segment not captured] next segment starts at seq 173, not 163
226  55.271   192.168.20.100   192.168.10.2     KEEPALIVE, KEEPALIVE (seq 173-175, after the hole)
229  55.541   192.168.10.2     192.168.20.100   [TCP Dup ACK] ACK 163, SACK 173-175: "I still need bytes 163-172"
232  55.791   192.168.20.100   192.168.10.2     [TCP Out-Of-Order] seq 163, len 10: KEEPALIVE, UPDATE e7e5, GO 584 s
                                                (payload 00 | 07 04 06 04 04 01 | 05 02 48)
234  56.025   192.168.10.2     192.168.20.100   ACK 175: the hole is filled
```

The lost segment carried Black's move and White's turn signal. Frame 232 is the server re-sending it. Wireshark's GUI labels it *out-of-order* (`tshark` 4.4 labels it a retransmission): the original never passed the capture point, so Wireshark only sees a lower sequence number arriving after higher ones. Client 1's selective ACK told the server exactly which 10 bytes were missing, and the server re-sent them 250 ms later. Client 1 still received `GO` about **2.6 s late**. Its TCP stack already had the keepalives at seq 173-175, but held them back until the hole was filled, so the messages reached the application in order: `UPDATE`, then `GO`, then the keepalives. White's clock starts when the server sends `GO`, so these 2.6 s counted against White's clock. On a link this lossy, the server's clock is the authoritative one, and the client's display lags it by the delivery delay.

Other examples: Client 2's keepalive at seq 28 (frame 87, after a 4.4 s retransmission timeout, see below); the server's keepalive to Client 1 at frame 351 after Dup ACK 348; Client 1's keepalives at frames 139, 372, 620 and 646; and frame 709, the server's FIN to Client 1 re-sent at the end of the game. Frame 294 is a **spurious** retransmission: the server re-sent 2 keepalive bytes that Client 2 had already received, so Client 2 answered with a D-SACK (frame 298).

### Duplicate ACKs & Out-of-Order Segments - `tcp.analysis.duplicate_ack`, `tcp.analysis.out_of_order`

![Annotated Wireshark capture: Client 2's rejoin, its lost STATE_RESUME, Dup ACK and out-of-order re-send (frames 541-566)](images/wireshark_out_of_order.png)

The rejoin in stream 2 shows a duplicate ACK and an out-of-order segment carrying real game state:

```
No.  Time     Source           Destination      Info / game messages in the payload
546  95.762   192.168.11.2     192.168.20.100   CONNECT 'XANDER' + saved session token (ef21...6ae4)
  -  ~97.1    192.168.20.100   192.168.11.2     seq 1, len 24: STATE_RESUME: dropped, never captured
559  97.337   192.168.20.100   192.168.11.2     [TCP Previous segment not captured] seq 25, len 175:
                                                START, UPDATE x9 (e2e4 ... d1f3), GO 573 s, KEEPALIVE
560  97.607   192.168.11.2     192.168.20.100   [TCP Dup ACK #1] ACK 1, SACK 25-200: "I have the replay but not its first 24 bytes"
564  97.849   192.168.20.100   192.168.11.2     [TCP Out-Of-Order] seq 1, len 24: STATE_RESUME
566  97.996   192.168.20.100   192.168.11.2     ACK 200
```

The first segment of the resumed session (`STATE_RESUME`) was lost, and the next one, with the whole replayed game, arrived first. Client 2 ACKed byte 1 again, with a SACK block for bytes 25-200. The server re-sent the 24 bytes, which Wireshark marks *out of order* because a higher sequence number had already been seen. TCP delivered `STATE_RESUME` to the client before the replay, so the client could rebuild the board in the right order.

The other duplicate ACKs follow the same pattern: frame 348 (ACK 202, SACK 203-210: Client 1 missed a server keepalive before `UPDATE d2d4`), frame 389 (Client 2 missing the server's confirmation `UPDATE c8g4` of its own move, which arrives out of order in frame 391, 2.5 s after Black played it in frame 366), and frame 609 (Client 2 missing `UPDATE d6e5`, re-sent out of order in frame 610).

### Timeouts & RTT Delays - `frame.time_delta_displayed`, `tcp.analysis.ack_rtt`

![Annotated Wireshark capture: MOVE -> UPDATE -> GO for 3.Nf3 with ~250 ms ACK RTTs and a 493 ms iRTT (frames 253-262)](images/wireshark_rtt.png)

Wireshark measures the ACK round trip from the capture point to each end and back (`tcp.analysis.ack_rtt`):

| ACKs | Count | Min | Median | 90th percentile | Max |
|:--|--:|--:|--:|--:|--:|
| From the server (capture point -> server -> capture point) | 171 | 231 ms | 256 ms | 308 ms | 5 547 ms |
| From the clients (capture point -> client -> capture point) | 176 | 232 ms | 257 ms | 767 ms | 1 886 ms |

Each leg takes about 250 ms ± 20 ms of jitter, the configured latency, so a request that crosses the impaired link both ways (client -> server -> client) takes about 0.5 s. You can see it in the TCP handshake of stream 0: SYN (frame 7, 23.718 s) -> SYN/ACK (frame 8, +254 ms) -> ACK (frame 9, +238 ms). The long tail is loss: an ACK for a segment that had to be retransmitted is measured from the original send.

A normal turn with no loss, 3.Nf3 (frames 253-262):

```
No.  Time     Delta     Source -> Destination   Game messages
253  58.616             Client 1 -> server      MOVE g1f3
256  58.851   +235 ms   server -> Client 1      UPDATE g1f3 (server validated the move; reply to the mover)
257  58.917   +66 ms    server -> Client 2      UPDATE g1f3
259  59.182   +265 ms   Client 2 -> server      ACK of the UPDATE
262  59.417   +235 ms   server -> Client 2      GO 593 s, KEEPALIVE
```

The server writes `UPDATE` and `GO` back to back, but `GO` (frame 262) leaves only once Client 2's ACK of the `UPDATE` (frame 259) has reached the server. Nagle's algorithm holds a small segment while an earlier one is unacknowledged. So on this link Black's turn starts about 0.8 s after White moves, with no loss at all.

**Timeout with backoff.** Client 2's 1-byte keepalive at seq 28 (sent about 32 s in) was lost. The server sent only one Dup ACK (frame 62, ACK 28, SACK 29-30), and later segments carried data rather than counting as Dup ACKs. Fast retransmit never triggered, so Client 2 had to wait for its retransmission timer. The retransmission Wireshark sees is frame 87 at 37.241 s, 4.4 s after Client 2's last captured segment (frame 59). Earlier retransmissions were probably dropped too, so the timer backed off exponentially. Meanwhile Client 2's next keepalives sat in its send buffer: once the hole was ACKed (frame 92, ACK RTT 5.5 s), they went out together as **five `KEEPALIVE` messages in one 5-byte segment** (frame 94). Nagle's algorithm holds small writes while data is unacknowledged. This stall of about 5 s is well inside the game's 60 s keepalive timeout, so nobody was disconnected.

**Effect on play.** The worst delays in the capture are the 2.6 s before White's turn after 1...e5, and 2.5 s before Black saw the confirmation of 3...Bg4 (frames 366-391). Each delayed only the arrival of a message: no move was lost, duplicated or reordered, and both boards stayed identical.

The application stays correct under loss because TCP gives an ordered, reliable byte stream; the capture shows TCP, not the game, repairing every loss. The framing reader (`shared/net.c`) reassembles messages split across segments. A message only fails if its bytes stop arriving for `MESSAGE_TIMEOUT_MS` (10 s), or the peer goes silent for `KEEPALIVE_TIMEOUT_MS` (60 s). Either way the player is marked temporarily disconnected, not forfeited.

## A.3 Stateful Reconnection Console Logs

These logs come from the CML run captured in `sprint_5_degraded_network.pcap`. The impairment from A.1 was active. The server ran on `AS-Server`, Client 1 (`ASTNTN`, White) on `AS-Client1` and Client 2 (`XANDER`, Black) on `AS-Client2`, and both clients reached the server through `server.stanton.edu`. After 5.Qxf3, with Black to move, Client 2 was stopped with Ctrl-C, run again about 5 s later, and resumed the game.

### Client 2 (`XANDER`): abrupt drop, rejoin, `STATE_RESUME`

Black's board is drawn from Black's side: rank 1 at the top, files `h` to `a`.

```
White (ASTNTN) played d1f3.

  +-----------------+
1 | R . B K . B N R |
2 | P P P . . P P P |
3 | . . Q . . . . . |
4 | . . . P . . . . |
5 | . . . P . . . . |
6 | . . . . p . . . |
7 | p p p . . p p p |
8 | r n b k q . n r |
  +-----------------+
    h g f e d c b a
Material points: you 3, ASTNTN 4

>>> Your turn (9:41 left on your clock)
Your move: ^C
Connection dropped. The server holds the game for 60 seconds: run the client again with player ID 'XANDER' to resume. (Type 'quit' in game to forfeit instead.)
AS-Client2:~/Network# ./client -i server.stanton.edu -p 8080
Enter your player ID (1-15 printable characters): XANDER
Found a saved session for XANDER: asking the server to resume it.
Connected to server.stanton.edu (192.168.20.100) on port 8080.

The server held your game: restoring it...

=== STATE_RESUME: rejoined the game against ASTNTN ===
Restored 9 moves. You play Black. Clocks: you 9:33, ASTNTN 9:26.

  +-----------------+
1 | R . B K . B N R |
2 | P P P . . P P P |
3 | . . Q . . . . . |
4 | . . . P . . . . |
5 | . . . P . . . . |
6 | . . . . p . . . |
7 | p p p . . p p p |
8 | r n b k q . n r |
  +-----------------+
    h g f e d c b a
Material points: you 3, ASTNTN 4

>>> Your turn (9:33 left on your clock)
Your move: d6e5

Black (you) played d6e5.
...
White (ASTNTN) played f1c4.
...
>>> Your turn (9:28 left on your clock)
Your move: g8f6
...
=== Game over: You won! ===
Score summary: Win. Your material points: 4. ASTNTN's material points: 4.
```

### Server (`AS-Server`): disconnection caught, state held, socket re-attached

```
AS-Server:~/Network# ./server -p 8080
[server] Listening on 0.0.0.0:8080
[server] Waiting for players...
[server] ASTNTN joined
[server] XANDER joined
[server] Game started: ASTNTN (white) vs XANDER (black)
[server] ASTNTN plays e2e4
[server] XANDER plays e7e5
[server] ASTNTN plays g1f3
[server] XANDER plays d7d6
[server] ASTNTN plays d2d4
[server] XANDER plays c8g4
[server] ASTNTN plays d4e5
[server] XANDER plays g4f3
[server] ASTNTN plays d1f3
[server] XANDER: connection lost: connection closed by peer (EOF)
[server] XANDER is TEMPORARILY_DISCONNECTED: game state preserved in memory for 60 s (9 moves played, XANDER to move, clocks ASTNTN 566 s / XANDER 579 s)
[server] New connection while a player is away: waiting for its CONNECT
[server] XANDER returned after 5.7 s with a valid session token
[server] XANDER reconnected: socket re-attached, sent STATE_RESUME (9 moves replayed, clocks 573 s / 566 s)
[server] XANDER plays d6e5
[server] ASTNTN plays f1c4
[server] XANDER plays g8f6
[server] ASTNTN: disconnected
[server] Game over: XANDER wins
[server] Waiting for players...
```

The two server lines list the clocks in different orders. The `TEMPORARILY_DISCONNECTED` line names each player (White first). The `reconnected` line gives the returning player's clock first, then the opponent's: XANDER 573 s, ASTNTN 566 s.

### Client 1 (`ASTNTN`): the opponent's absence is reported and play continues

```
>>> Your turn (9:31 left on your clock)
Your move: d1f3

White (you) played d1f3.
...
Material points: you 4, XANDER 3
Waiting for XANDER's move...

[STATUS] XANDER is temporarily disconnected. The server holds the game for up to 59 seconds; if they don't return, you win.

[STATUS] XANDER reconnected. The game continues.

Black (XANDER) played d6e5.

  +-----------------+
8 | r n . q k b n r |
7 | p p p . . p p p |
6 | . . . . . . . . |
5 | . . . . p . . . |
4 | . . . . P . . . |
3 | . . . . . Q . . |
2 | P P P . . P P P |
1 | R N B . K B . R |
  +-----------------+
    a b c d e f g h
Material points: you 4, XANDER 4

>>> Your turn (9:26 left on your clock)
Your move: f1c4
...
>>> Your turn (9:20 left on your clock)
Your move: quit

You left the game. Leaving counts as a forfeit.
```

The status message gives the grace time still left when the message is sent, so it reads 59 s, not 60 s.

### What the logs show

| Requirement | Evidence |
|:--|:--|
| The server survives the drop and keeps the game | `connection lost` is followed by `TEMPORARILY_DISCONNECTED ... preserved in memory for 60 s`. The game is not ended, and the server keeps running (it later returns to `Waiting for players...`). |
| The opponent is told | Client 1 shows `[STATUS] XANDER is temporarily disconnected`, then `XANDER reconnected` |
| The returning player is recognised | The client finds the saved session token for `XANDER`; the server logs `returned after 5.7 s with a valid session token` |
| The board is kept | Black's board before Ctrl-C and the board after `STATE_RESUME` are identical, square for square, with all 9 moves restored |
| The score is kept | `Material points: you 3, ASTNTN 4` before and after the drop |
| The turn is kept | Black was to move at the drop (`XANDER to move`) and is to move after the resume (`>>> Your turn`) |
| The clocks are kept | White's clock is untouched: 9:26 = 566 s at the drop, in `STATE_RESUME` and at White's next turn. Black's clock kept running while Black was away, as the protocol specifies (`sprint_1_protocol.md`, Disconnects & Reconnection): 9:41 (581 s) when `GO` was sent, 579 s at the drop, 9:33 (573 s) on return. |
| Play continues without state loss | 5...dxe5, 6.Bc4 and 6...Nf6 are played after the resume and appear identically on both clients and the server. The material score is updated to 4-4 by the capture. |

**Why the log says `EOF` and not `ECONNRESET`.** The rubric's `ConnectionResetError` / `BrokenPipeError` are Python's names for the `ECONNRESET` and `EPIPE` errors. Ctrl-C makes the client exit, and the kernel closes its socket with a FIN. The server's `recv()` therefore returns 0 (end of file) and no error code, so the log says `connection closed by peer (EOF)`. If a peer resets the connection (`ECONNRESET`) or a write hits a closed socket (`EPIPE`), the same code path handles it (`src/server.c`, `describe_errno`). That path logs, for example, `connection lost: Connection reset by peer (ECONNRESET)` and marks the player `TEMPORARILY_DISCONNECTED` in the same way. `SIGPIPE` is ignored, so a write to a dead socket returns `EPIPE` and does not kill the server. Here the reset did happen, but after the close: the client's RST is pcap frame 523, which arrived after the server had already handled the EOF.

### The same reconnection on the wire (CML capture)

```
No.  Time     Event
499  88.146   server -> Client 2: UPDATE d1f3, GO 581 s (Black to move)
517  90.023   Client 2 -> server: FIN, with no DISCONNECT message: Ctrl-C, not 'quit'
521  90.265   server -> Client 2: FIN (server closes its side; Client 2 is now TEMPORARILY_DISCONNECTED)
522  90.312   server -> Client 1: OPPONENT_STATUS away: "XANDER is temporarily disconnected"
523  90.499   Client 2 -> server: RST (the client process has exited)
             ... 5 s: Client 1's connection stays up, keepalives continue every second ...
541  95.245   Client 2 -> server: SYN from a new port (35824): the client was run again
546  95.762   Client 2 -> server: CONNECT 'XANDER' + the session token saved from the first ACCEPT
552  96.312   server -> Client 1: OPPONENT_STATUS reconnected
559  97.337   server -> Client 2: START, the 9 moves so far as UPDATEs, GO 573 s
564  97.849   server -> Client 2: STATE_RESUME (re-sent after loss; delivered first by TCP)
595 101.365   Client 2 -> server: MOVE d6e5 (5...dxe5): play resumes with nothing lost
```

The rejoin crossed the impaired link, and the first segment of the resumed session was lost and retransmitted (see A.2). TCP still delivered `STATE_RESUME` before the replayed moves, which is why the client printed `=== STATE_RESUME ...` before the restored board.

### Additional test: hijack attempt and a drop during the opponent's turn (`make e2e`)

`tests/reconnect_test.py` runs the real server and clients on localhost. It covers two cases the CML run did not:

- An impostor connects with the alias `Alice` but without her session token, and the server refuses it.
- Alice is killed with `kill -9` while it is Bob's turn. Bob moves while she is away, and the resume includes his move.

```
[server] Alice: connection lost: connection closed by peer (EOF)
[server] Alice is TEMPORARILY_DISCONNECTED: game state preserved in memory for 60 s (4 moves played, Alice to move, clocks Alice 598 s / Bob 598 s)
[server] New connection while a player is away: waiting for its CONNECT
[server] Rejected a rejoin attempt: 'Alice': wrong session token for that player ID
[server] New connection while a player is away: waiting for its CONNECT
[server] Alice returned after 0.1 s with a valid session token
[server] Alice reconnected: socket re-attached, sent STATE_RESUME (4 moves replayed, clocks 598 s / 598 s)
[server] Alice plays f1c4
[server] Alice: connection lost: connection closed by peer (EOF)
[server] Alice is TEMPORARILY_DISCONNECTED: game state preserved in memory for 60 s (5 moves played, Bob to move, clocks Alice 597 s / Bob 598 s)
[server] Bob plays g8f6
[server] New connection while a player is away: waiting for its CONNECT
[server] Alice returned after 0.1 s with a valid session token
[server] Alice reconnected: socket re-attached, sent STATE_RESUME (6 moves replayed, clocks 597 s / 597 s)
```

```
PASS  four moves played
PASS  Ctrl-C holds the game, server preserves state, opponent notified
PASS  same alias without the session token is refused
PASS  re-run client resumes board, turn and clocks; play continues
PASS  opponent moved during the absence; resume includes it
PASS  'quit' is an immediate forfeit and clears the token
All reconnect tests passed
```

---

# Part B - Architectural Choices & Project Retrospective

## B.1 Concurrency Model: Threads vs. Selectors

The server uses **one main thread plus one worker thread per player** (POSIX `pthreads`). Shared game state is owned by exactly one thread at a time through a C11 atomic `owner` token (`sprint_2_concurrency.md`).

I chose to use threads because I'm more familiar with them than the POSIX select() loop. The thread cost is negligible for 3 threads, so a selector no longer has its main advantage of thousands of connections multiplexed on each thread; I don't have to care about maximizing the work performed by each thread.

Each worker blocks in poll, so the idle cost is small; a selector would serialize all I/O and clock checks in one loop. The timed blocking poll works well with timeouts, as the thread will periodically awake for the clock to be checked, whereas a selector would have to split logic for different timeouts on the same select.

I decided not to use any large synchronization; polling plus an atomic is simple enough to protect memory and enforce game ordering, as clients can be rebuffed for going out-of-order by a well-behaved server. Ownership hands off with release/acquire atomics, so memory is published between threads.

This design is implicitly two-player, and would be hard to scale above that without architectural changes (probably inviting selector architecture and mutex-guarded memory).

Each client-handling socket has exactly one writer, so messages never interleave. The main thread only writes sockets that no worker owns.

Clients are single-threaded polling programs, and thus do not have to worry about concurrency.

## B.2 Library Choices & Rationale

| Library / API | Used for | Why |
|:--|:--|:--|
| `<sys/socket.h>`, `<netinet/in.h>` | TCP sockets: `socket`, `bind`, `listen`, `accept`, `connect`, `send`, `recv` | The transport for the protocol; `MSG_NOSIGNAL`/`MSG_DONTWAIT` give non-blocking, SIGPIPE-free I/O |
| `<netdb.h>` (`getaddrinfo`) | Resolving `server.stanton.edu` through R1's DNS | Standard resolver; reports DNS failures cleanly |
| `<arpa/inet.h>` | `inet_ntop` for log output | Shows which IP the hostname resolved to |
| `<poll.h>` | Waiting on sockets and stdin with a timeout | Lets each thread also service timers (keepalives, clocks, grace period) |
| `<pthread.h>` | Worker threads, signal masks | Per-client concurrency (see B.1) |
| `<stdatomic.h>` | Ownership token, liveness, outbox flags, draw state, history length | Lock-free synchronization with explicit memory ordering |
| `<signal.h>` | Ignoring `SIGPIPE`; handling `SIGINT`/`SIGHUP` | Dead sockets return `EPIPE` instead of killing the server; the client drops resumably on Ctrl-C |
| `<sys/random.h>` (`getrandom`) | Session tokens | Unpredictable tokens prevent reconnect hijacking |
| `<time.h>` (`clock_gettime(CLOCK_MONOTONIC)`) | Clocks, timeouts | Immune to wall-clock changes |
| `<errno.h>`, `strerror`, `strerrorname_np` | Reporting `ECONNRESET`, `EPIPE`, EOF | Logs show exactly why a connection dropped |
| `<stdio.h>`, `<string.h>`, `<stdlib.h>`, `<ctype.h>` | Console UI, buffers, parsing | - |

## B.3 Project Retrospective

### What Went Right

This program was much easier with the assistance of an LLM; it would have been much harder to quickly implement the code necessary to iterate and chase down bugs on my own.

Chess has very well-defined rules, so adapting them to my own format was the main challenge. I performed most of the design work was done before any code was written, so a big new requirement (like regaining connections) didn't force a redesign.

I appreciate my compact binary protocol: it's been nice to have a protocol work so well for me that isn't defined by someone else. If anything, it's the part of the project that I spent the most time on, and so far it's reliably carried my messages.

I'm also happy that I used TCP, as it alleviates a lot of the burden of retransmission logic. My unreliable capture has 33 lost segments, about 36 retransmissions, 17 duplicate ACKs and 9 D-SACKs, but no moves were lost, duplicated or reordered, and both boards stayed identical throughout the entire game. I did consider UDP at one point, but avoiding it was wise.

### What Could Be Improved

I never ended up implementing the fairy chess behavior that I wanted to; that behavior could still be added, but was far beyond the time I had for this project.

Deployment onto CML was a nightmare. I kept having issues with pinging the server, as Alpine appears to default to IPv6 instead of IPv4. The server set its own IP address to the wrong value every time it restarted, regardless of how many times I synced.

This program is not scalable at all. I would like to implement something that can handle multiple simultaneous matches in the future, but that would require a substantial rework.

This assignment was completed with a big crunch on the last day, which is an unfortunate side effect of finals week and bad planning. In the future, I would like to avoid having all these issues with CML and recording so late on.