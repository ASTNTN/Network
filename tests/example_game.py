#!/usr/bin/env python3
"""
Scripted example game: Paul Morphy's "Opera Game" (Paris, 1858), played
through the real server and two real clients.

    Morphy (White) vs. Duke Karl of Brunswick & Count Isouard (Black)
    1.e4 e5 2.Nf3 d6 3.d4 Bg4 4.dxe5 Bxf3 5.Qxf3 dxe5 6.Bc4 Nf6 7.Qb3 Qe7
    8.Nc3 c6 9.Bg5 b5 10.Nxb5 cxb5 11.Bxb5+ Nbd7 12.O-O-O Rd8 13.Rxd7 Rxd7
    14.Rd1 Qe6 15.Bxd7+ Nxd7 16.Qb8+ Nxb8 17.Rd8# 1-0

It exercises captures, checks, queenside castling (e1c1), sacrifices and
checkmate. The server picks colours at random, so whichever client is told
"You play White" plays Morphy's moves.

Also shown, unless --no-invalid:
  - a move typed out of turn (refused by the client),
  - an illegal move (refused by the server with ERR_MOVE_PATTERN, then retried).

With --reconnect, White is dropped with Ctrl-C after 10...cxb5, the client is
run again with the same player ID, and the game resumes from STATE_RESUME.

Usage:
  make && python3 tests/example_game.py                 # local server, fast
  python3 tests/example_game.py --delay 1.5 --echo      # watchable, shows both clients
  python3 tests/example_game.py --reconnect --server-verbose
  python3 tests/example_game.py --host server.stanton.edu --port 8080 --no-server
"""
import argparse
import os
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# (move number, SAN for the narration, white's move, black's move or None)
OPERA_GAME = [
    (1, "e4 e5", "e2e4", "e7e5"),
    (2, "Nf3 d6", "g1f3", "d7d6"),
    (3, "d4 Bg4", "d2d4", "c8g4"),
    (4, "dxe5 Bxf3", "d4e5", "g4f3"),
    (5, "Qxf3 dxe5", "d1f3", "d6e5"),
    (6, "Bc4 Nf6", "f1c4", "g8f6"),
    (7, "Qb3 Qe7", "f3b3", "d8e7"),
    (8, "Nc3 c6", "b1c3", "c7c6"),
    (9, "Bg5 b5", "c1g5", "b7b5"),
    (10, "Nxb5 cxb5", "c3b5", "c6b5"),
    (11, "Bxb5+ Nbd7", "c4b5", "b8d7"),
    (12, "O-O-O Rd8", "e1c1", "a8d8"),
    (13, "Rxd7 Rxd7", "d1d7", "d8d7"),
    (14, "Rd1 Qe6", "h1d1", "e7e6"),
    (15, "Bxd7+ Nxd7", "b5d7", "f6d7"),
    (16, "Qb8+ Nxb8", "b3b8", "d7b8"),
    (17, "Rd8#", "d1d8", None),
]
RECONNECT_AFTER = 10   # Drop White once this move number is complete
ILLEGAL_AT = 2         # White first tries a knight move the knight can't make
ILLEGAL_MOVE = "g1g3"


class Proc:
    def __init__(self, name, argv, home=None, stdin=True, echo=False, stderr_path=None):
        env = dict(os.environ)
        if home:
            env["HOME"] = home
        self.name = name
        self.echo = echo
        # A client's -v trace goes to its own file so it can't split the game output
        err = open(stderr_path, "a") if stderr_path else subprocess.STDOUT
        self.p = subprocess.Popen(argv, cwd=ROOT, env=env, text=True, bufsize=1,
                                  stdin=subprocess.PIPE if stdin else subprocess.DEVNULL,
                                  stdout=subprocess.PIPE, stderr=err)
        self.out = ""
        self.lock = threading.Lock()
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        line = ""
        for ch in iter(lambda: self.p.stdout.read(1), ""):
            with self.lock:
                self.out += ch
            if self.echo:
                line += ch
                if ch == "\n":
                    print(f"  {self.name:>8} | {line.rstrip()}", flush=True)
                    line = ""

    def send(self, line):
        if self.echo:
            print(f"  {self.name:>8} < {line}", flush=True)
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()

    def wait_for(self, pattern, timeout=15, start=0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.lock:
                m = re.search(pattern, self.out[start:])
            if m:
                return m
            if self.p.poll() is not None:
                time.sleep(0.2) # Let the pump catch up before the last check
                with self.lock:
                    m = re.search(pattern, self.out[start:])
                if m:
                    return m
                break
            time.sleep(0.05)
        raise AssertionError(f"{self.name}: waiting for /{pattern}/ failed\n--- output ---\n{self.out}")

    def mark(self):
        with self.lock:
            return len(self.out)

    def stop(self, sig):
        self.p.send_signal(sig)
        self.p.wait(timeout=5)


class Player:
    """One client, with the position in its output after its last prompt."""

    def __init__(self, label, ident, home, args):
        self.label, self.ident, self.home, self.args = label, ident, home, args
        self.seen = 0
        self.proc = None

    def launch(self):
        argv = ["./client", "-i", self.args.host, "-p", str(self.args.port)]
        log = None
        if self.args.client_verbose:
            argv.append("-v")
            log = os.path.join(self.home, "client-debug.log")
        self.proc = Proc(self.label, argv, self.home, echo=self.args.echo, stderr_path=log)
        self.proc.send(self.ident)
        self.seen = 0
        return self.proc

    def next_prompt(self):
        m = self.proc.wait_for(r"Your move: ", start=self.seen)
        self.seen += m.end()

    def play(self, move, opponent):
        self.next_prompt()
        om, mm = opponent.proc.mark(), self.proc.mark()
        self.proc.send(move)
        self.proc.wait_for(r"played " + re.escape(move), start=mm)
        opponent.proc.wait_for(r"played " + re.escape(move), start=om)


def say(text):
    print(text, flush=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--host", default="localhost", help="server hostname for the clients (default localhost)")
    ap.add_argument("--port", type=int, default=18458)
    ap.add_argument("--no-server", action="store_true", help="use a server that is already running")
    ap.add_argument("--delay", type=float, default=0.0, help="seconds to pause before each move")
    ap.add_argument("--echo", action="store_true", help="show both clients' output as it arrives")
    ap.add_argument("--reconnect", action="store_true",
                    help=f"drop White with Ctrl-C after move {RECONNECT_AFTER}, then resume")
    ap.add_argument("--no-invalid", action="store_true", help="skip the out-of-turn and illegal moves")
    ap.add_argument("--server-verbose", action="store_true", help="run the server with -v")
    ap.add_argument("--client-verbose", action="store_true",
                    help="run the clients with -v; their traces are saved to client-debug.log files")
    args = ap.parse_args()

    tmp = tempfile.mkdtemp(prefix="example_game_")
    homes = {k: os.path.join(tmp, k) for k in ("alice", "bob")}
    for h in homes.values():
        os.makedirs(h)

    procs = []
    server = None
    if not args.no_server:
        argv = ["./server", "-p", str(args.port)] + (["-v"] if args.server_verbose else [])
        server = Proc("server", argv, stdin=False)
        procs.append(server)
        server.wait_for(r"Listening")

    try:
        alice = Player("Alice", "Alice", homes["alice"], args)
        bob = Player("Bob", "Bob", homes["bob"], args)
        procs.append(alice.launch())
        alice.proc.wait_for(r"Waiting for Player 2")
        procs.append(bob.launch())
        for p in (alice, bob):
            p.proc.wait_for(r"You play (White|Black)")
        white, black = (alice, bob) if "You play White" in alice.proc.out else (bob, alice)
        say(f"The Opera Game, Paris 1858: {white.ident} plays Morphy's White, "
            f"{black.ident} plays the Duke and Count's Black.\n")

        for num, san, wmove, bmove in OPERA_GAME:
            time.sleep(args.delay)
            if num == 1 and not args.no_invalid:
                m = black.proc.mark()
                black.proc.send("e7e5")
                black.proc.wait_for(r"It's not your turn yet", start=m)
                say("    (Black typed a move out of turn: the client refused it.)")

            if num == ILLEGAL_AT and not args.no_invalid:
                white.next_prompt()
                m = white.proc.mark()
                white.proc.send(ILLEGAL_MOVE)
                white.proc.wait_for(r"\[SERVER ERROR\] that piece cannot move there", start=m)
                say(f"    (White tried {ILLEGAL_MOVE}, a knight moving like a rook: the server "
                    "refused it with ERR_MOVE_PATTERN and sent GO again.)")
                time.sleep(args.delay)

            white.play(wmove, black)
            if bmove:
                time.sleep(args.delay)
                black.play(bmove, white)
            say(f"{num:>3}. {san:<12} ({wmove}{' ' + bmove if bmove else ''})")

            if args.reconnect and num == RECONNECT_AFTER:
                say(f"\n    Dropping {white.ident} with Ctrl-C mid-game...")
                bm = black.proc.mark()
                white.proc.stop(signal.SIGINT)
                black.proc.wait_for(r"\[STATUS\] .* temporarily disconnected", start=bm)
                say(f"    {black.ident} was told the opponent is temporarily disconnected.")
                time.sleep(max(args.delay, 1.0))
                procs.append(white.launch())
                moves = 2 * RECONNECT_AFTER
                white.proc.wait_for(r"STATE_RESUME: rejoined")
                white.proc.wait_for(rf"Restored {moves} moves")
                black.proc.wait_for(r"\[STATUS\] .* reconnected", start=bm)
                say(f"    {white.ident} re-ran the client: STATE_RESUME restored all {moves} moves "
                    "and the clocks. Play continues.\n")

        white.proc.wait_for(r"Checkmate!")
        wres = white.proc.wait_for(r"=== Game over: You won! ===\s*\n(Score summary:[^\n]*)")
        bres = black.proc.wait_for(r"=== Game over: You lost\. ===\s*\n(Score summary:[^\n]*)")
        if server:
            server.wait_for(r"Checkmate")
            server.wait_for(r"Game over: \S+ wins")
        say("\nCheckmate: Morphy wins, 1-0.")
        say(f"  {white.ident} (White): {wres.group(1)}")
        say(f"  {black.ident} (Black): {bres.group(1)}")

        if not args.echo:
            final = white.proc.out
            board = final[final.rfind("played d1d8"):]
            say("\nFinal position, from White's side:\n" + board.split("Checkmate!")[0])
        say("Example game completed.")
    finally:
        for p in procs:
            if p.p.poll() is None:
                p.p.kill()
        if server:
            print("\n--- server log ---\n" + server.out, flush=True)
        if args.client_verbose:
            for k, h in homes.items():
                print(f"{k} client trace: {os.path.join(h, 'client-debug.log')}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except AssertionError as e:
        print(f"FAIL  {e}")
        sys.exit(1)
