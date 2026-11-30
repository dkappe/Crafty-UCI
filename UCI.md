# Crafty UCI Interface

Crafty is a native UCI engine and speaks UCI by default.

## Starting the engine

```sh
./crafty
# The legacy `uci` argument and CRAFTY_UCI environment variable still work:
./crafty uci
CRAFTY_UCI=1 ./crafty
```

Stdout contains only UCI protocol lines. Human-readable messages, warnings, and
the normal Crafty log go to stderr/log files.

## Supported commands

| Command | Notes |
|---|---|
| `uci` | Engine identification and option list, followed by `uciok`. |
| `isready` | Replies `readyok`, including during a search. |
| `ucinewgame` | Resets board, repetition state, hash tables, killers, clocks, and search limits. |
| `setoption name <name> [value <value>]` | Case-insensitive names, including multi-word names. |
| `position startpos [moves ...]` | Long algebraic moves (`e2e4`, `e7e8q`). |
| `position fen <FEN> [moves ...]` | Standard six-field FEN. |
| `go` | See parameters below. |
| `stop` | Stops the search and returns `bestmove`. |
| `ponderhit` | Converts a running ponder search into a normal timed search. |
| `debug on/off` | Toggles debug mode (currently informational). |
| `register ...` | Acknowledged with `registration ok`; no registration is required. |
| `quit` | Exits cleanly. |

### `go` parameters

Supported: `wtime`, `btime`, `winc`, `binc`, `movestogo`, `movetime`, `depth`,
`nodes`, `infinite`, `ponder`, and `searchmoves`.

`searchmoves` restricts the root move list to the listed moves. Illegal or
unmatched entries are skipped.

Not yet implemented: MultiPV and Chess960.

If a depth-only or nodes-only search has no clock parameters, it is not cut off
by the default time allocation. `go infinite` searches until `stop`, `quit`, or
EOF.

## Options

Advertised options depend on how Crafty was compiled.

| Option | Type | Notes |
|---|---|---|
| `Hash` | spin | Transposition table size in MB. |
| `Threads` | spin | Bounded by `CPUS` and the available hardware. |
| `Ponder` | check | Enables ponder-related time allocation. Actual pondering is triggered by `go ponder`. |
| `OwnBook` | check | Enables/disables the opening book file. |
| `Move Overhead` | spin | Milliseconds reserved per move, 0-5000. |
| `UCI_Opponent` | string | Stored for GUI compatibility; no effect on play. |
| `SyzygyPath` | string | Only with `-DSYZYGY`; empty or `<empty>` disables tablebases. |
| `Skill Level` | spin | 0-20, only with `-DELO`; maps to Crafty's Elo limiting. |

Unknown options are ignored. Invalid values produce an `info string` message.

## Search output

Each completed iteration emits one line:

```text
info depth N seldepth N multipv 1 score cp X nodes N nps N time MS pv ...
```

Scores are from the side-to-move point of view. Mate scores use `score mate N`.
Tablebase win/loss scores without a mate distance are reported as `cp 20000` /
`cp -20000`.

## Pondering

`go ponder` starts a search that does not return on time. `ponderhit` switches
it to the normal clock without restarting the search. `stop` during pondering
discards the ponder result, since the opponent did not play the predicted move.
If a ponder search finishes early (mate or a depth/node limit), the result is
kept until `ponderhit` or `stop`.

## Protocol tracing

Set `CRAFTY_UCI_LOG` to a file path, `stderr`, or `-` before starting the
engine. Incoming and outgoing protocol lines are then recorded without
polluting engine stdout:

```sh
CRAFTY_UCI_LOG=/tmp/crafty-uci.log ./crafty uci
```

Lines are prefixed with `<<` for input and `>>` for output.

## Baseline benchmark

The serial `bench` result was recorded before and after the UCI work using
`-DCPUS=12 -DSYZYGY -O3` on Linux:

| Build | Serial total nodes |
|---|---|
| Pre-UCI `crafty-linux` | 169,819,633 |
| UCI build | 169,819,633 |

Node counts are identical, so fixed-depth search behavior is unchanged. Raw
NPS varies with machine load and run order.

## Building

UCI support lives in `src/uci.c` and is included by the unity build in
`src/crafty.c`. No separate binary or Makefile target is needed.

Convenience targets in `src/Makefile`:

```sh
make linux      # gcc, native Linux
make mac        # clang, native macOS
make windows    # MinGW, cross-compile or build natively on Windows
make            # auto-select linux, mac, or windows
```

Override `CPUS`, `POPCNT`, or the compiler variables as needed:

```sh
make linux CPUS=8
make mac POPCNT=
make windows MINGW_CC=i686-w64-mingw32-gcc
```

Equivalent manual build:

```sh
gcc -DUNIX -DCPUS=4 -DSYZYGY -DELO -O3 -mpopcnt -pthread \
  -o crafty crafty.c -lm
```

The existing unity-build Makefiles (`Makefile`, `Makefile-no-skill`,
`Makefile-official`, `makefile.win`) all compile `crafty.c`, so they pick up
`uci.c` automatically. The Windows target emits `crafty.exe`; MSVC users can
continue to use `makefile.win`.

## Testing

A self-contained regression harness is in `tests/uci/run_tests.py`:

```sh
python3 tests/uci/run_tests.py --engine ./src/crafty
```

It covers the handshake, options, `searchmoves`, position/FEN handling, legal
`bestmove` playback, mate score signs, time controls, `stop`, pondering,
`ucinewgame`, EOF handling, protocol tracing, stdout cleanliness, and rejection
of legacy XBoard commands.

For a search-speed sanity check, run `bench` in both modes. The serial
benchmark node count should be unchanged from the pre-UCI build; small NPS
differences are normal machine/run-to-run variance.

## Known limitations

- Standard chess only; no Chess960 or variant support.
- MultiPV is not implemented; each `info` line reports `multipv 1`.
- Crafty opens its book/log/history files relative to the working directory.
  Use Crafty's path options or environment variables to relocate them.
- Pondering is implemented for `go ponder`; the `Ponder` option itself only
  controls time allocation until a GUI sends a ponder search.
