# Sprint 5 Report: Link Degradation Testing, Stateful Reconnection & Architecture

**Course:** CS 457 — Computer Networks
**Project:** Fairy Chess over TCP (`server.stanton.edu`)
**Video walkthrough:** `sprint_5_video_walkthrough.mp4` <!-- TODO: or paste a direct streamable link here -->

---

# Part A — Impairment & Stateful Reconnection Testing

## A.1 CML Link Condition Parameters

<!-- TODO: screenshot of the Link Condition tab on R1 Gi0/3 <-> Server eth0 (or Client 1 <-> R1 Gi0/1) -->

| Parameter | Value applied |
|:--|:--|
| Link | <!-- TODO: R1 Gi0/3 <-> AS-Server eth0 --> |
| Latency | <!-- TODO: 100–250 ms --> |
| Jitter | 20 ms |
| Packet loss | <!-- TODO: 5–10 % --> |

## A.2 Wireshark Link Degradation Analysis (`sprint_5_degraded_network.pcap`)

Captured on <!-- TODO: link --> while playing under the impairment above. Game traffic is TCP to port <!-- TODO -->.

### TCP Retransmissions — `tcp.analysis.retransmission`

<!-- TODO: annotated screenshot. Point out which game message (MOVE / UPDATE / GO / KEEPALIVE) was lost and re-sent, and the time between the original and the retransmission (RTO). -->

### Duplicate ACKs & Out-of-Order Segments — `tcp.analysis.duplicate_ack`, `tcp.analysis.out_of_order`

<!-- TODO: annotated screenshot. Show the gap in sequence numbers, the receiver's repeated ACK, and the fast retransmit that fills it. -->

### Timeouts & RTT Delays — `frame.time_delta_displayed`, `tcp.analysis.ack_rtt`

<!-- TODO: annotated screenshot of delta times around a MOVE -> UPDATE -> GO exchange showing 100 ms+ round trips. -->

The application stays correct under loss because TCP gives an ordered, reliable byte stream. The framing reader (`shared/net.c`) reassembles messages split across segments. A message only fails if its bytes stop arriving for `MESSAGE_TIMEOUT_MS` (10 s), or the peer goes silent for `KEEPALIVE_TIMEOUT_MS` (60 s). Either way the player is marked temporarily disconnected, not forfeited.

## A.3 Stateful Reconnection Console Logs

Server log from the end-to-end test (`make e2e`). Client 1 (Alice) is dropped with Ctrl-C on her turn, an impostor with the same alias is refused, and Alice resumes. She is then killed with `kill -9` while Bob moves, and resumes again.

```
[server] Game started: Alice (white) vs Bob (black)
[server] Alice plays e2e4
[server] Bob plays e7e5
[server] Alice plays g1f3
[server] Bob plays b8c6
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

<!-- TODO: replace with / add the logs from your CML run. Include the client 1 output (Ctrl-C message, then "=== STATE_RESUME: rejoined ..." with the restored board), client 2's "[STATUS] ... temporarily disconnected" / "reconnected" lines, and, if you capture one, a server line showing "Connection reset by peer (ECONNRESET)". -->

---

# Part B — Architectural Choices & Project Retrospective

## B.1 Concurrency Model: Threads vs. Selectors

The server uses **one main thread plus one worker thread per player** (POSIX `pthreads`). Shared game state is owned by exactly one thread at a time through a C11 atomic `owner` token (`sprint_2_concurrency.md`).

<!-- TODO: your rationale. Points from the design you may want to cover: -->
<!--
- Resource overhead: at most 3 threads (main + 2 workers) for a 2-player game; thread cost is negligible, and a selector loop's main advantage (thousands of connections) doesn't apply.
- Context switching: each worker blocks in poll() with POLL_MS = 50 ms, so idle cost is small; a single select() loop would avoid switches but serialize all I/O and clock checks in one loop.
- Synchronization: no mutex around the game. Ownership hand-off with release/acquire atomics, per-slot outbox bit flags, a CAS-updated draw word, an atomic_flag spin for join/rejoin, and an append-only move history that any worker may replay.
- State isolation: each client socket has exactly one writer (its worker), so messages never interleave; the main thread only writes sockets no worker owns (refused or rejoining connections).
- Scalability: limited to one match at a time by design; scaling to many rooms would favour selectors/epoll or a thread pool.
- The client is single-threaded with poll() over the socket and stdin — effectively the selector model — because it has only two descriptors.
-->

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
| `<stdio.h>`, `<string.h>`, `<stdlib.h>`, `<ctype.h>` | Console UI, buffers, parsing | — |

## B.3 Project Retrospective

### What Went Right

<!-- TODO -->

### What Could Be Improved

<!-- TODO -->
