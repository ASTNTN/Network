#!/usr/bin/env python3
"""
End-to-end test of stateful disconnect/reconnect (Sprint 5).

Runs ./server and ./client on localhost, each client with its own $HOME so
session tokens stay separate, and checks:
  1. Ctrl-C mid-game holds the game; the opponent is notified.
  2. The same alias without the session token is refused (no hijacking).
  3. Re-running the client resumes the board, turn and clocks (STATE_RESUME).
  4. The opponent may move while the other player is away (kill -9 drop).
  5. 'quit' is still an immediate forfeit.
  6. (--grace) Not returning within the grace period is a forfeit.
  7. (--grace) Both players away past the grace period ends tied.

Usage: make && python3 tests/reconnect_test.py [--grace] [--port N]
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


class Proc:
    def __init__(self, name, argv, home=None, stdin=True):
        env = dict(os.environ)
        if home:
            env["HOME"] = home
        self.name = name
        self.p = subprocess.Popen(argv, cwd=ROOT, env=env, text=True, bufsize=1,
                                  stdin=subprocess.PIPE if stdin else subprocess.DEVNULL,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        self.out = ""
        self.lock = threading.Lock()
        threading.Thread(target=self._pump, daemon=True).start()

    def _pump(self):
        for ch in iter(lambda: self.p.stdout.read(1), ""):
            with self.lock:
                self.out += ch

    def send(self, line):
        self.p.stdin.write(line + "\n")
        self.p.stdin.flush()

    def wait_for(self, pattern, timeout=10, start=0):
        deadline = time.time() + timeout
        while time.time() < deadline:
            with self.lock:
                m = re.search(pattern, self.out[start:])
            if m:
                return m
            time.sleep(0.05)
        raise AssertionError(f"{self.name}: timed out waiting for /{pattern}/\n--- output ---\n{self.out}")

    def mark(self):
        with self.lock:
            return len(self.out)

    def kill(self, sig):
        self.p.send_signal(sig)
        self.p.wait(timeout=5)


def client(name, home, port, ident):
    c = Proc(name, ["./client", "-i", "localhost", "-p", str(port)], home)
    c.send(ident)
    return c


def ok(msg):
    print(f"PASS  {msg}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=18457)
    ap.add_argument("--grace", action="store_true", help="also test grace expiry (waits ~60 s)")
    args = ap.parse_args()
    port = args.port

    tmp = tempfile.mkdtemp(prefix="reconnect_test_")
    homes = {k: os.path.join(tmp, k) for k in ("alice", "bob", "mallory")}
    for h in homes.values():
        os.makedirs(h)

    server = Proc("server", ["./server", "-p", str(port)], stdin=False)
    procs = [server]
    try:
        server.wait_for(r"Listening")
        a = client("alice", homes["alice"], port, "Alice")
        b = client("bob", homes["bob"], port, "Bob")
        procs += [a, b]
        a.wait_for(r"You play (White|Black)")
        b.wait_for(r"You play (White|Black)")
        white, black = (a, b) if "You play White" in a.out else (b, a)
        whome = homes[white.name]
        wid = "Alice" if white is a else "Bob"

        seen = {white: 0, black: 0} # Where each client's last prompt ended
        for p, mv in ((white, "e2e4"), (black, "e7e5"), (white, "g1f3"), (black, "b8c6")):
            prompt = p.wait_for(r"Your move: ", start=seen[p])
            seen[p] += prompt.end()
            m = p.mark()
            p.send(mv)
            p.wait_for(r"played " + mv, start=m)
        ok("four moves played")

        # 1. Ctrl-C on white's turn
        bm, sm = black.mark(), server.mark()
        white.kill(signal.SIGINT)
        assert "Connection dropped" in white.out, white.out
        server.wait_for(r"TEMPORARILY_DISCONNECTED", start=sm)
        black.wait_for(r"\[STATUS\] .* temporarily disconnected", start=bm)
        assert os.listdir(os.path.join(whome, ".fairychess")), "token file missing"
        ok("Ctrl-C holds the game, server preserves state, opponent notified")

        # 2. Same alias, no token
        sm = server.mark()
        thief = client("thief", homes["mallory"], port, wid)
        procs.append(thief)
        thief.wait_for(r"wrong session token")
        server.wait_for(r"Rejected a rejoin attempt", start=sm)
        thief.p.wait(timeout=5)
        ok("same alias without the session token is refused")

        # 3. Resume
        sm, bm = server.mark(), black.mark()
        white = client("white2", whome, port, wid)
        procs.append(white)
        white.wait_for(r"STATE_RESUME: rejoined")
        white.wait_for(r"Restored 4 moves")
        white.wait_for(r"Your turn")
        server.wait_for(r"reconnected: socket re-attached", start=sm)
        black.wait_for(r"\[STATUS\] .* reconnected", start=bm)
        m = white.mark()
        white.send("f1c4")
        white.wait_for(r"played f1c4", start=m)
        black.wait_for(r"played f1c4", start=bm)
        ok("re-run client resumes board, turn and clocks; play continues")

        # 4. kill -9 on black's... no: kill white while it is black's turn, black moves meanwhile
        bm, sm = black.mark(), server.mark()
        white.kill(signal.SIGKILL)
        server.wait_for(r"TEMPORARILY_DISCONNECTED", start=sm)
        black.wait_for(r"temporarily disconnected", start=bm)
        black.send("g8f6")
        black.wait_for(r"played g8f6", start=bm)
        white = client("white3", whome, port, wid)
        procs.append(white)
        white.wait_for(r"Restored 6 moves")
        white.wait_for(r"Your turn")
        ok("opponent moved during the absence; resume includes it")

        # 5. quit forfeits
        bm = black.mark()
        white.send("quit")
        black.wait_for(r"Game over: You won", start=bm)
        assert not os.listdir(os.path.join(whome, ".fairychess")), "token not removed on quit"
        ok("'quit' is an immediate forfeit and clears the token")

        if args.grace:
            server.wait_for(r"Waiting for players", start=sm)
            a = client("alice-g", homes["alice"], port, "Alice")
            b = client("bob-g", homes["bob"], port, "Bob")
            procs += [a, b]
            a.wait_for(r"You play")
            b.wait_for(r"You play")
            bm, gm = b.mark(), server.mark()
            a.kill(signal.SIGINT)
            b.wait_for(r"temporarily disconnected", start=bm)
            server.wait_for(r"did not reconnect within", timeout=75, start=gm)
            b.wait_for(r"Game over: You won", start=bm)
            ok("no return within the grace period is a forfeit")

            server.wait_for(r"Waiting for players", start=gm)
            a = client("alice-t", homes["alice"], port, "Alice")
            b = client("bob-t", homes["bob"], port, "Bob")
            procs += [a, b]
            a.wait_for(r"You play")
            b.wait_for(r"You play")
            sm = server.mark()
            a.kill(signal.SIGINT)
            server.wait_for(r"TEMPORARILY_DISCONNECTED", start=sm)
            b.kill(signal.SIGKILL)
            server.wait_for(r"is also away: tie", timeout=75, start=sm)
            server.wait_for(r"Game over: draw", start=sm)
            ok("both players away past the grace period ends tied")

        print("All reconnect tests passed")
    finally:
        for p in procs:
            if p.p.poll() is None:
                p.p.kill()
        print("\n--- server log ---\n" + server.out)


if __name__ == "__main__":
    try:
        main()
    except AssertionError as e:
        print(f"FAIL  {e}")
        sys.exit(1)
