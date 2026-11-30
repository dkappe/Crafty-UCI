#!/usr/bin/env python3

import argparse
import concurrent.futures
import os
import queue
import re
import subprocess
import sys
import tempfile
import time
import traceback
from contextlib import contextmanager

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
ENGINE = None
ALLOWED_PREFIXES = ("id ", "option ", "uciok", "readyok", "info ", "bestmove ", "registration ")


class Engine:
    def __init__(self, path, cwd):
        self.proc = subprocess.Popen(
            [path, "uci"],
            cwd=cwd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            bufsize=1,
        )
        self.lines = []
        self.queue = queue.Queue()
        self.reader = concurrent.futures.ThreadPoolExecutor(max_workers=1)
        self.reader.submit(self._read)

    def _read(self):
        try:
            for line in self.proc.stdout:
                line = line.rstrip("\r\n")
                self.lines.append(line)
                self.queue.put(line)
        except Exception:
            pass

    def send(self, text):
        self.proc.stdin.write(text + "\n")
        self.proc.stdin.flush()

    def expect(self, predicate, timeout, description):
        deadline = time.monotonic() + timeout
        seen = []
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise AssertionError(
                    "timed out waiting for %s; last lines: %r"
                    % (description, seen[-8:])
                )
            try:
                line = self.queue.get(timeout=min(0.05, remaining))
            except queue.Empty:
                continue
            seen.append(line)
            if predicate(line):
                return line, seen

    def expect_contains(self, needle, timeout=5.0):
        return self.expect(lambda line: needle in line, timeout, needle)

    def drain(self, duration=0.15):
        deadline = time.monotonic() + duration
        out = []
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return out
            try:
                out.append(self.queue.get(timeout=min(0.02, remaining)))
            except queue.Empty:
                pass

    def assert_protocol(self):
        for line in self.lines:
            if not line.startswith(ALLOWED_PREFIXES):
                raise AssertionError("non-UCI text on stdout: %r" % line)

    def close(self):
        if self.proc.poll() is None:
            try:
                self.send("quit")
            except Exception:
                pass
        try:
            self.proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=3)
        self.reader.shutdown(wait=False)


@contextmanager
def uci_engine():
    with tempfile.TemporaryDirectory(prefix="crafty-uci-test-") as tmp:
        engine = Engine(ENGINE, tmp)
        try:
            yield engine
        except Exception:
            raise
        else:
            engine.assert_protocol()
        finally:
            engine.close()


def expect_bestmove(engine, timeout=5.0):
    line, seen = engine.expect(
        lambda text: text.startswith("bestmove "), timeout, "bestmove"
    )
    move = line.split()[1]
    return move, seen


def info_values(lines):
    values = []
    pattern = re.compile(r"^info depth (\d+).*?score (cp|mate) (-?\d+)")
    for line in lines:
        match = pattern.search(line)
        if match:
            values.append((int(match.group(1)), match.group(2), int(match.group(3))))
    return values


def last_cp(lines, depth=None):
    values = [v for v in info_values(lines) if v[1] == "cp"]
    if depth is not None:
        values = [v for v in values if v[0] >= depth]
    if not values:
        raise AssertionError("no cp score in %r" % lines[-8:])
    return values[-1][2]


TESTS = []


def test(fn):
    TESTS.append(fn)
    return fn


@test
def handshake_and_options():
    with uci_engine() as engine:
        engine.send("uci")
        engine.expect_contains("uciok", 5.0)
        assert any(line.startswith("id name Crafty") for line in engine.lines)
        for option in ("Hash", "Threads", "Ponder", "OwnBook", "Move Overhead", "UCI_Opponent"):
            assert any(
                line.startswith("option name %s " % option) for line in engine.lines
            ), "missing option %s" % option
        engine.send("isready")
        engine.expect_contains("readyok", 2.0)


@test
def setoption_and_invalid_values():
    with uci_engine() as engine:
        engine.send("uci")
        engine.expect_contains("uciok")
        engine.send("setoption name Hash value 32")
        engine.send("setoption name Threads value 1")
        engine.send("setoption name Ponder value false")
        engine.send("setoption name OwnBook value false")
        engine.send("setoption name Unknown value 123")
        engine.send("setoption name Hash value nope")
        engine.expect_contains("info string invalid Hash value", 2.0)
        engine.send("isready")
        engine.expect_contains("readyok", 2.0)


@test
def startpos_depth_and_legality():
    with uci_engine() as engine:
        engine.send("position startpos")
        engine.send("go depth 3")
        move, seen = expect_bestmove(engine)
        assert move != "0000"
        depths = [value[0] for value in info_values(seen)]
        assert depths and max(depths) >= 3, "did not reach depth 3: %r" % seen
        assert any(" pv " in line for line in seen), "info lines have no pv"
        engine.send("position startpos moves %s" % move)
        engine.send("isready")
        _, seen = engine.expect_contains("readyok", 2.0)
        assert not any("illegal move" in line for line in seen)


@test
def fen_positions_and_mate_signs():
    with uci_engine() as engine:
        engine.send("position fen 6k1/5ppp/8/8/8/8/5PPP/4R1K1 w - - 0 1")
        engine.send("go depth 3")
        move, seen = expect_bestmove(engine)
        assert move == "e1e8", move
        assert any(value[1] == "mate" and value[2] == 1 for value in info_values(seen))

        engine.send("position fen 4r1k1/8/8/8/8/8/5PPP/6K1 b - - 0 1")
        engine.send("go depth 3")
        move, seen = expect_bestmove(engine)
        assert move == "e8e1", move
        assert any(value[1] == "mate" and value[2] == 1 for value in info_values(seen))


@test
def score_perspective():
    with uci_engine() as engine:
        engine.send("position fen 4k3/8/8/8/8/8/8/3RK3 b - - 0 1")
        engine.send("go depth 3")
        _, seen = expect_bestmove(engine)
        assert last_cp(seen, 3) < 0, "black score should be negative"

        engine.send("position fen 4k3/8/8/8/8/8/8/3RK3 w - - 0 1")
        engine.send("go depth 3")
        _, seen = expect_bestmove(engine)
        assert last_cp(seen, 3) > 0, "white score should be positive"


@test
def searchmoves_restriction():
    with uci_engine() as engine:
        engine.send("position startpos")
        engine.send("go depth 3 searchmoves e2e4")
        move, seen = expect_bestmove(engine)
        assert move == "e2e4", move
        assert all(
            " e2e4" in line or not line.startswith("info depth")
            for line in seen
        )

        engine.send("position startpos")
        engine.send("go depth 3 searchmoves e2e4 d2d4")
        move, _ = expect_bestmove(engine)
        assert move in ("e2e4", "d2d4"), move


@test
def optional_commands_and_trace():
    with uci_engine() as engine:
        engine.send("uci")
        engine.expect_contains("uciok")
        engine.send("setoption name Move Overhead value 50")
        engine.send("setoption name UCI_Opponent value Crafty 2500 none")
        engine.send("setoption name UCI_Opponent value none")
        engine.send("debug on")
        engine.expect_contains("info string debug on", 2.0)
        engine.send("register later")
        engine.expect_contains("registration ok", 2.0)
        engine.send("position startpos")
        engine.send("go movetime 200")
        move, _ = expect_bestmove(engine)
        assert move != "0000"

    with tempfile.TemporaryDirectory(prefix="crafty-uci-trace-") as tmp:
        trace = os.path.join(tmp, "trace.log")
        env = os.environ.copy()
        env["CRAFTY_UCI_LOG"] = trace
        result = subprocess.run(
            [ENGINE, "uci"],
            cwd=tmp,
            input="uci\nisready\nquit\n",
            text=True,
            capture_output=True,
            timeout=15,
            env=env,
        )
        assert result.returncode == 0
        with open(trace, "r", encoding="utf-8") as handle:
            contents = handle.read()
        assert "<< uci" in contents
        assert ">> uciok" in contents
        assert ">> readyok" in contents


@test
def time_controls():
    with uci_engine() as engine:
        engine.send("position startpos")
        start = time.monotonic()
        engine.send("go movetime 300")
        move, _ = expect_bestmove(engine, 5.0)
        elapsed = time.monotonic() - start
        assert move != "0000"
        assert 0.05 <= elapsed <= 2.5, "movetime took %.3fs" % elapsed

        engine.send("position startpos")
        start = time.monotonic()
        engine.send("go nodes 5000")
        move, _ = expect_bestmove(engine, 5.0)
        assert move != "0000"
        assert time.monotonic() - start < 5.0


@test
def stop_during_search():
    with uci_engine() as engine:
        engine.send("position startpos")
        engine.send("go infinite")
        time.sleep(0.3)
        early = engine.drain(0.1)
        assert not any(line.startswith("bestmove ") for line in early)
        start = time.monotonic()
        engine.send("stop")
        move, _ = expect_bestmove(engine, 2.0)
        latency = time.monotonic() - start
        assert move != "0000"
        assert latency < 1.0, "stop latency %.3fs" % latency


@test
def ponderhit():
    with uci_engine() as engine:
        engine.send("position startpos moves e2e4 e7e5")
        engine.send("go ponder movetime 300")
        time.sleep(0.3)
        early = engine.drain(0.1)
        assert not any(line.startswith("bestmove ") for line in early)
        engine.send("ponderhit")
        move, _ = expect_bestmove(engine, 3.0)
        assert move != "0000"


@test
def ponder_stop_discards_result():
    with uci_engine() as engine:
        engine.send("position startpos moves e2e4 e7e5")
        engine.send("go ponder infinite")
        time.sleep(0.3)
        engine.send("stop")
        out = engine.drain(0.5)
        assert not any(line.startswith("bestmove ") for line in out)
        engine.send("isready")
        engine.expect_contains("readyok", 2.0)
        engine.send("position startpos")
        engine.send("go depth 2")
        move, _ = expect_bestmove(engine)
        assert move != "0000"


@test
def repeated_newgame():
    with uci_engine() as engine:
        for _ in range(3):
            engine.send("ucinewgame")
            engine.send("position startpos")
            engine.send("go depth 2")
            move, _ = expect_bestmove(engine)
            assert move != "0000"


@test
def eof_during_search():
    with tempfile.TemporaryDirectory(prefix="crafty-uci-test-") as tmp:
        engine = Engine(ENGINE, tmp)
        try:
            engine.send("uci")
            engine.expect_contains("uciok")
            engine.send("position startpos")
            engine.send("go infinite")
            time.sleep(0.3)
            engine.proc.stdin.close()
            engine.proc.wait(timeout=3)
            assert engine.proc.returncode == 0
        finally:
            if engine.proc.poll() is None:
                engine.proc.kill()
                engine.proc.wait(timeout=3)
            engine.reader.shutdown(wait=False)


@test
def xboard_smoke():
    with tempfile.TemporaryDirectory(prefix="crafty-xboard-test-") as tmp:
        result = subprocess.run(
            [ENGINE],
            cwd=tmp,
            input="xboard\nprotover 2\nquit\n",
            text=True,
            capture_output=True,
            timeout=15,
        )
        assert "feature done=1" in result.stdout
        assert "Crafty v" in result.stdout
        assert "info depth" not in result.stdout


def main():
    global ENGINE
    parser = argparse.ArgumentParser(description="Crafty UCI regression tests")
    parser.add_argument(
        "--engine",
        default=os.environ.get("CRAFTY_UCI_ENGINE", os.path.join(ROOT, "src", "crafty")),
        help="path to the Crafty executable (default: src/crafty)",
    )
    args = parser.parse_args()
    ENGINE = os.path.abspath(args.engine)
    if not os.path.isfile(ENGINE) or not os.access(ENGINE, os.X_OK):
        print("ERROR: engine not found or not executable: %s" % ENGINE)
        return 2

    failures = 0
    for fn in TESTS:
        name = fn.__name__
        try:
            fn()
            print("PASS %s" % name)
        except Exception:
            failures += 1
            print("FAIL %s" % name)
            traceback.print_exc()
    print("\n%d/%d tests passed" % (len(TESTS) - failures, len(TESTS)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
