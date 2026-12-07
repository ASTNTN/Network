# Open Issues

Specification gaps and ambiguities found during implementation. Each entry is **Open** (needs a decision), **Interim** (placeholder in the code, awaiting a decision), or **Resolved**.

## ISSUE-01 — Error codes for rejected rejoins
**Status:** Resolved (2026-12-06)
**Where:** `shared/protocol.h`, `sprint_1_protocol.md` (Error Codes)
**Decision:** keep `ERR_BAD_SESSION_TOKEN = 0x17` (the ID matches an absent player but the token is wrong) and `ERR_NO_SESSION = 0x18` (a token was sent but no game is held for it) as two separate codes.

## ISSUE-02 — Both players away at once
**Status:** Resolved (2026-12-06)
**Where:** `src/server.c` (`expire_absent`), `sprint_2_concurrency.md` (Reconnection), `sprint_1_fsm.md` (TURN)
**Decision:** if a grace period runs out while the other player is also away, the game ends **tied**. The server sets `abandon_tie` before marking either slot dead, the same ordering `config_tie` uses.

## ISSUE-03 — Token storage location
**Status:** Resolved (2026-12-06)
**Where:** `src/client.c` (`token_path`)
**Decision:** accepted as implemented: one token file per player ID in `~/.fairychess/<hex ID>.token`, mode 0600.

## ISSUE-04 — SOW §5 still described two routers
**Status:** Resolved (2026-12-06)
**Where:** `sprint_0_sow.md` §5.1–5.3
**Decision:** §5 now describes the Sprint 5 single-router topology. R1 is the gateway on `Gi0/1`–`Gi0/3`, the DHCP server for Subnets A and B, and the authoritative DNS server for `server.stanton.edu` → `192.168.20.100`.

## ISSUE-05 — END for an absent player
**Status:** Resolved (2026-12-06)
**Where:** `src/server.c` (`finish_game`)
**Decision:** acceptable as implemented. If the game ends while a player is away, that player's `END` (result and score) is dropped. If they rerun the client afterwards, they join a new game.

## ISSUE-06 — Ctrl-C ignored while waiting for players
**Status:** Resolved (2026-12-07)
**Where:** `src/server.c` (`wait_for_players`, `main`), `sprint_1_fsm.md`, `sprint_0_sow.md` §Interrupts, `sprint_2_concurrency.md`
**Decision:** the specs had `EXIT` take effect only at `CLEANUP`, so a server with no game in progress never exited on Ctrl-C. Now Ctrl-C in `WAIT_P1`/`WAIT_P2` sends `DISCONNECT` to any waiting client and exits immediately. During a game it still waits for the game to complete.
