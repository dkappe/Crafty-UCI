#include <stdarg.h>
#include <ctype.h>
#include "chess.h"
#include "data.h"
#if defined(SYZYGY)
#  include "tbprobe.h"
#endif
/*
 ************************************************************
 *                                                          *
 *  UCI pondering state.  A "go ponder" search keeps running *
 *  until ponderhit or stop is received.  If it finishes     *
 *  early (mate, depth, or nodes limit), the result is kept  *
 *  so a later ponderhit can still produce bestmove.         *
 *                                                          *
 ************************************************************
 */
static int uci_go_ponder;
static int uci_ponder_search;
static int uci_ponderhit;
static int uci_have_ponder_result;
static PATH uci_ponder_pv;
/*
 ************************************************************
 *                                                          *
 *  Optional UCI features and diagnostic state.              *
 *                                                          *
 ************************************************************
 */
static int uci_searchmoves[256];
static int n_uci_searchmoves;
static int uci_move_overhead;
static int uci_debug;
static char uci_opponent[256] = { "" };
static FILE *uci_trace;
static int uci_trace_checked;
/* last modified 11/30/26 */
/*
 *******************************************************************************
 *                                                                             *
 *   UCI support.  This module implements the UCI protocol front-end while    *
 *   reusing the existing Crafty board, search, and time-control code.  The    *
 *   XBoard/WinBoard front-end in main() is left untouched; uci_mode is only   *
 *   set when the engine is started with "crafty uci" or CRAFTY_UCI.           *
 *                                                                             *
 *******************************************************************************
 */
/*
 *******************************************************************************
 *                                                                             *
 *   UCITraceInit() and UCITraceLine() implement optional protocol tracing.   *
 *   They must be called with lock_io held.  Setting CRAFTY_UCI_LOG to a file *
 *   path (or "stderr") records both incoming and outgoing protocol lines.    *
 *                                                                             *
 *******************************************************************************
 */
static void UCITraceInit(void) {
  char *path;

  if (uci_trace_checked)
    return;
  uci_trace_checked = 1;
  path = getenv("CRAFTY_UCI_LOG");
  if (!path || !*path)
    return;
  if (!strcmp(path, "stderr") || !strcmp(path, "-"))
    uci_trace = stderr;
  else
    uci_trace = fopen(path, "a");
}

static void UCITraceLine(char *direction, char *text) {
  if (!uci_trace)
    return;
  fprintf(uci_trace, "%s %s\n", direction, text);
  fflush(uci_trace);
}

static void UCITraceIncoming(char *line) {
  Lock(lock_io);
  UCITraceInit();
  UCITraceLine("<<", line);
  Unlock(lock_io);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIOut() writes a protocol line to stdout.  All writes go through        *
 *   lock_io so that they can not interleave with parallel search output.     *
 *                                                                             *
 *******************************************************************************
 */
static void UCIOut(char *fmt, ...) {
  char buffer[4096];
  char *p;
  int len;
  va_list ap;

  va_start(ap, fmt);
  vsnprintf(buffer, sizeof(buffer), fmt, ap);
  va_end(ap);
  Lock(lock_io);
  UCITraceInit();
  fputs(buffer, stdout);
  fflush(stdout);
  p = buffer;
  len = (int) strlen(p);
  while (len > 0 && (p[len - 1] == '\n' || p[len - 1] == '\r'))
    p[--len] = 0;
  UCITraceLine(">>", p);
  Unlock(lock_io);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIEqual() compares two strings without regard to case.                  *
 *                                                                             *
 *******************************************************************************
 */
static int UCIEqual(char *a, char *b) {
  while (*a && *b) {
    if (tolower((unsigned char) *a) != tolower((unsigned char) *b))
      return 0;
    a++;
    b++;
  }
  return *a == 0 && *b == 0;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIBool() parses a UCI check-option value.                               *
 *                                                                             *
 *******************************************************************************
 */
static int UCIBool(char *value, int *ok) {
  if (UCIEqual(value, "true") || UCIEqual(value, "on") ||
      !strcmp(value, "1")) {
    *ok = 1;
    return 1;
  }
  if (UCIEqual(value, "false") || UCIEqual(value, "off") ||
      !strcmp(value, "0")) {
    *ok = 1;
    return 0;
  }
  *ok = 0;
  return 0;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIAllowedMove() implements the "searchmoves" restriction.  It returns   *
 *   true when there is no restriction or when the move is in the list.       *
 *                                                                             *
 *******************************************************************************
 */
int UCIAllowedMove(int move) {
  int i;

  if (n_uci_searchmoves == 0)
    return 1;
  for (i = 0; i < n_uci_searchmoves; i++)
    if (From(move) == From(uci_searchmoves[i]) &&
        To(move) == To(uci_searchmoves[i]) &&
        Promote(move) == Promote(uci_searchmoves[i]))
      return 1;
  return 0;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIHashDefault() reports the current transposition table size in MB.     *
 *                                                                             *
 *******************************************************************************
 */
static long long UCIHashDefault(void) {
  uint64_t bytes = (uint64_t) hash_table_size * sizeof(HASH_ENTRY);
  long long mb = bytes / (1024 * 1024);

  return (mb < 1) ? 1 : mb;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIMaxThreads() reports the largest usable thread count.                 *
 *                                                                             *
 *******************************************************************************
 */
static int UCIMaxThreads(void) {
  int maxthreads = CPUS;

  if (hardware_processors > 0 && hardware_processors < maxthreads)
    maxthreads = hardware_processors;
  if (maxthreads < 1)
    maxthreads = 1;
  return maxthreads;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIOptions() advertises the options this build actually supports.        *
 *                                                                             *
 *******************************************************************************
 */
static void UCIOptions(void) {
  int maxthreads = UCIMaxThreads();
  int threads = (smp_max_threads > 0) ? (int) smp_max_threads : 1;

  UCIOut("option name Hash type spin default %lld min 1 max 65536\n",
      UCIHashDefault());
  UCIOut("option name Threads type spin default %d min 1 max %d\n",
      threads, maxthreads);
  UCIOut("option name Ponder type check default %s\n",
      ponder ? "true" : "false");
  UCIOut("option name OwnBook type check default %s\n",
      book_file ? "true" : "false");
  UCIOut("option name Move Overhead type spin default 0 min 0 max 5000\n");
  UCIOut("option name UCI_Opponent type string default none\n");
#if defined(SYZYGY)
  UCIOut("option name SyzygyPath type string default %s\n", tb_path);
#endif
#if defined(ELO)
  {
    int skill = 20;

    if (elo < 3600) {
      skill = (elo - 800) / 140;
      if (skill < 0)
        skill = 0;
      if (skill > 20)
        skill = 20;
    }
    UCIOut("option name Skill Level type spin default %d min 0 max 20\n",
        skill);
  }
#endif
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCISetOption() parses and applies "setoption name <name> [value <v>]".   *
 *   Option names are matched case-insensitively and may contain spaces.      *
 *                                                                             *
 *******************************************************************************
 */
static void UCISetOption(TREE * tree, int nargs, char *tokens[]) {
  char name[256], value[1024];
  char *p;
  int i, j, name_len = 0, value_len = 0, value_at = -1;
  int ok, flag;
  long long n;

  if (nargs < 3 || !UCIEqual(tokens[1], "name"))
    return;
  for (i = 2; i < nargs; i++)
    if (UCIEqual(tokens[i], "value")) {
      value_at = i;
      break;
    }
  for (j = 2; j < ((value_at < 0) ? nargs : value_at); j++) {
    if (name_len && name_len < 255)
      name[name_len++] = ' ';
    for (p = tokens[j]; *p && name_len < 255; p++)
      name[name_len++] = tolower((unsigned char) *p);
  }
  name[name_len] = 0;
  if (value_at >= 0) {
    for (j = value_at + 1; j < nargs; j++) {
      if (value_len && value_len < 1023)
        value[value_len++] = ' ';
      for (p = tokens[j]; *p && value_len < 1023; p++)
        value[value_len++] = *p;
    }
  }
  value[value_len] = 0;
  if (thinking || pondering) {
    UCIOut("info string setoption ignored while searching\n");
    return;
  }
  if (!strcmp(name, "hash")) {
    n = strtoll(value, 0, 10);
    if (n < 1) {
      UCIOut("info string invalid Hash value\n");
      return;
    }
    if (n > 65536)
      n = 65536;
    sprintf(buffer, "hash %lldM", n);
    Option(tree);
  } else if (!strcmp(name, "threads")) {
    n = strtoll(value, 0, 10);
    if (n < 1)
      n = 1;
    if (n > UCIMaxThreads())
      n = UCIMaxThreads();
    sprintf(buffer, "cores %lld", n);
    Option(tree);
  } else if (!strcmp(name, "ponder")) {
    flag = UCIBool(value, &ok);
    if (!ok) {
      UCIOut("info string invalid Ponder value\n");
      return;
    }
    sprintf(buffer, "ponder %s", flag ? "on" : "off");
    Option(tree);
  } else if (!strcmp(name, "ownbook")) {
    flag = UCIBool(value, &ok);
    if (!ok) {
      UCIOut("info string invalid OwnBook value\n");
      return;
    }
    sprintf(buffer, "book %s", flag ? "on" : "off");
    Option(tree);
  } else if (!strcmp(name, "move overhead")) {
    n = strtoll(value, 0, 10);
    if (n < 0)
      n = 0;
    if (n > 5000)
      n = 5000;
    uci_move_overhead = (int) n;
  } else if (!strcmp(name, "uci_opponent")) {
    if (!value_len)
      strcpy(uci_opponent, "none");
    else {
      strncpy(uci_opponent, value, sizeof(uci_opponent) - 1);
      uci_opponent[sizeof(uci_opponent) - 1] = 0;
    }
  }
#if defined(SYZYGY)
  else if (!strcmp(name, "syzygypath")) {
    if (!value_len || !strcmp(value, "<empty>")) {
      strcpy(tb_path, "");
      tb_init(tb_path);
      EGTB_setup = 0;
      EGTBlimit = 0;
      UCIOut("info string Syzygy tablebases disabled\n");
    } else {
      strncpy(tb_path, value, sizeof(tb_path) - 1);
      tb_path[sizeof(tb_path) - 1] = 0;
      tb_init(tb_path);
      EGTB_setup = 1;
      EGTBlimit = TB_LARGEST;
      UCIOut("info string Syzygy tablebases: %u pieces\n", TB_LARGEST);
    }
  }
#endif
#if defined(ELO)
  else if (!strcmp(name, "skill level") || !strcmp(name, "skill") ||
      !strcmp(name, "elo")) {
    n = strtoll(value, 0, 10);
    if (!strcmp(name, "skill level") || !strcmp(name, "skill")) {
      if (n < 0)
        n = 0;
      if (n > 20)
        n = 20;
      n = 800 + n * 140;
    } else {
      if (n < 800)
        n = 800;
      if (n > 3600)
        n = 3600;
    }
    sprintf(buffer, "elo %lld", n);
    Option(tree);
  }
#endif
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIScore() formats a Crafty score as a UCI "score cp" or "score mate"    *
 *   field.  Crafty search values are from the side-to-move point of view,    *
 *   which is exactly what UCI expects.                                       *
 *                                                                             *
 *******************************************************************************
 */
static void UCIScore(int value, char *text) {
  int moves;

  if (Abs(value) >= 32000) {
    moves = (MATE - Abs(value)) / 2;
    if (moves < 1)
      moves = 1;
    sprintf(text, "mate %d", (value > 0) ? moves : -moves);
  } else if (EGTBScore(value)) {
/*
 ************************************************************
 *                                                          *
 *  Tablebase win/loss scores carry no mate distance.  Use  *
 *  a conventional large centipawn value so GUIs still show *
 *  a decisive advantage.                                   *
 *                                                          *
 ************************************************************
 */
    sprintf(text, "cp %d", (value > 0) ? 20000 : -20000);
  } else
    sprintf(text, "cp %d", value);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIInfo() emits one complete "info" record for a finished iteration.     *
 *   The PV is formatted with OutputMoveUCI() and the whole line is written   *
 *   under lock_io by UCIOut().                                               *
 *                                                                             *
 *******************************************************************************
 */
void UCIInfo(TREE * tree, int wtm, int time, PATH * pv) {
  char line[4096], score[32];
  char *move;
  uint64_t nps;
  int i, len, depth, seldepth;

  (void) wtm;
  depth = iteration;
  seldepth = pv->pathd;
  if (seldepth < depth)
    seldepth = depth;
  nps = tree->nodes_searched * 100 / (uint64_t) ((time > 0) ? time : 1);
  UCIScore(pv->pathv, score);
  len = sprintf(line,
      "info depth %d seldepth %d multipv 1 score %s nodes %" PRIu64
      " nps %" PRIu64 " time %d", depth, seldepth, score,
      tree->nodes_searched, nps, time * 10);
  if (pv->pathl > 1 && len < 4000)
    len += sprintf(line + len, " pv");
  for (i = 1; i < pv->pathl && len < 4000; i++) {
    move = OutputMoveUCI(pv->path[i]);
    len += sprintf(line + len, " %s", move);
  }
  UCIOut("%s\n", line);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIBestMove() prints bestmove (and a ponder move when available) from    *
 *   a PV.  It is shared by normal search, ponderhit, and stop handling.      *
 *                                                                             *
 *******************************************************************************
 */
static void UCIBestMove(PATH * pv) {
  char best[8], pond[8];

  if (pv->pathl < 2 || !pv->path[1]) {
    if (n_root_moves > 0 && root_moves[0].move)
      strcpy(best, OutputMoveUCI(root_moves[0].move));
    else
      strcpy(best, "0000");
    UCIOut("bestmove %s\n", best);
    return;
  }
  strcpy(best, OutputMoveUCI(pv->path[1]));
  if (pv->pathl > 2 && pv->path[2]) {
    strcpy(pond, OutputMoveUCI(pv->path[2]));
    UCIOut("bestmove %s ponder %s\n", best, pond);
  } else
    UCIOut("bestmove %s\n", best);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIStop() stops the current search.  If a ponder search already finished *
 *   and its result is only waiting for ponderhit, a stop discards that       *
 *   result (the opponent did not play the predicted move).                   *
 *                                                                             *
 *******************************************************************************
 */
static void UCIStop(void) {
  if (thinking || pondering) {
    abort_search = 1;
    return;
  }
  uci_have_ponder_result = 0;
  uci_ponder_search = 0;
  uci_ponderhit = 0;
  uci_ponder_pv.pathd = 0;
  uci_ponder_pv.pathl = 0;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIPonderHit() switches a running ponder search to a normal timed search *
 *   without restarting it.  If the ponder search finished early, its stored  *
 *   result is used immediately.                                              *
 *                                                                             *
 *******************************************************************************
 */
static void UCIPonderHit(void) {
  PATH pv;

  if (thinking || pondering) {
    if (uci_ponder_search) {
      uci_ponderhit = 1;
      pondering = 0;
      thinking = 1;
      start_time = ReadClock();
      program_start_time = start_time;
    }
    return;
  }
  if (uci_have_ponder_result) {
    pv = uci_ponder_pv;
    uci_have_ponder_result = 0;
    uci_ponder_search = 0;
    uci_ponderhit = 0;
    uci_ponder_pv.pathd = 0;
    uci_ponder_pv.pathl = 0;
    UCIBestMove(&pv);
  }
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIParseGo() maps the UCI "go" parameters onto Crafty's time and search  *
 *   limit controls.  Crafty works in centiseconds while UCI uses             *
 *   milliseconds, so all clock values are converted at this boundary.        *
 *                                                                             *
 *******************************************************************************
 */
static int UCIParse(char *line, char *tokens[], int max_tokens) {
  int nargs = 0;
  char *p = line;

  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
      p++;
    if (!*p)
      break;
    if (nargs >= max_tokens)
      break;
    tokens[nargs++] = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n')
      p++;
    if (*p)
      *p++ = 0;
  }
  return nargs;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIClearSearchState() discards any search state left over from a         *
 *   previous position so that a new "go" starts from scratch.                *
 *                                                                             *
 *******************************************************************************
 */
static void UCIClearSearchState(TREE * tree) {
  last_pv.pathd = 0;
  last_pv.pathl = 0;
  last_value = 0;
  last_root_value = 0;
  last_mate_score = 0;
  last_search_value = 0;
  ponder_move = 0;
  over = 0;
  abort_search = 0;
  search_move = 0;
  force = 0;
  thinking = 0;
  pondering = 0;
  uci_no_time_limit = 0;
  uci_go_ponder = 0;
  uci_ponder_search = 0;
  uci_ponderhit = 0;
  uci_have_ponder_result = 0;
  uci_ponder_pv.pathd = 0;
  uci_ponder_pv.pathl = 0;
  n_uci_searchmoves = 0;
  tree->pv[0].pathd = 0;
  tree->pv[0].pathl = 0;
  tree->curmv[0] = 0;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIResetTime() restores the default Crafty time controls.                *
 *                                                                             *
 *******************************************************************************
 */
static void UCIResetTime(void) {
  tc_moves = 60;
  tc_time = 180000;
  tc_time_remaining[white] = 180000;
  tc_time_remaining[black] = 180000;
  tc_moves_remaining[white] = 60;
  tc_moves_remaining[black] = 60;
  tc_secondary_moves = 30;
  tc_secondary_time = 90000;
  tc_increment = 0;
  tc_sudden_death = 0;
  tc_safety_margin = 0;
  search_depth = 0;
  search_time_limit = 0;
  search_nodes = 0;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCISetStartPosition() sets the standard initial chess position.          *
 *                                                                             *
 *******************************************************************************
 */
static void UCISetStartPosition(TREE * tree) {
  char board[] = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR";
  char side[] = "w";
  char castle[] = "KQkq";
  char ep[] = "-";
  char *fen[4] = { board, side, castle, ep };

  SetBoard(tree, 4, fen, 0);
  move_number = 1;
  over = 0;
  UCIClearSearchState(tree);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCINewGame() resets the board and search state for a new game.           *
 *                                                                             *
 *******************************************************************************
 */
static void UCINewGame(TREE * tree) {
  UCISetStartPosition(tree);
  InitializeHashTables(0);
  InitializeKillers();
  UCIResetTime();
  UCIClearSearchState(tree);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIPosition() handles "position startpos|fen ... [moves ...]".           *
 *                                                                             *
 *******************************************************************************
 */
static void UCIPosition(TREE * tree, int nargs, char *tokens[]) {
  char *fen_args[8];
  int i, moves_at = nargs, fen_fields;

  if (nargs < 2)
    return;
  for (i = 2; i < nargs; i++)
    if (!strcmp(tokens[i], "moves")) {
      moves_at = i;
      break;
    }
  if (!strcmp(tokens[1], "startpos")) {
    UCISetStartPosition(tree);
  } else if (!strcmp(tokens[1], "fen")) {
    fen_fields = moves_at - 2;
    if (fen_fields > 6)
      fen_fields = 6;
    if (fen_fields < 4) {
      UCIOut("info string invalid fen\n");
      UCISetStartPosition(tree);
      return;
    }
    for (i = 0; i < fen_fields; i++)
      fen_args[i] = tokens[2 + i];
    SetBoard(tree, fen_fields, fen_args, 0);
    if (fen_fields >= 6 && atoi(fen_args[5]) > 0)
      move_number = atoi(fen_args[5]);
    else
      move_number = 1;
    over = 0;
    UCIClearSearchState(tree);
  } else {
    UCIOut("info string invalid position command\n");
    return;
  }
/*
 ************************************************************
 *                                                          *
 *  Apply the move list, if any.  InputMoveICS() understands *
 *  the long algebraic notation used by UCI.                 *
 *                                                          *
 ************************************************************
 */
  for (i = moves_at + 1; i < nargs; i++) {
    int move = InputMoveICS(tree, 0, game_wtm, 0, 0, tokens[i]);

    if (!move) {
      UCIOut("info string illegal move %s\n", tokens[i]);
      break;
    }
    MakeMoveRoot(tree, game_wtm, move);
    tree->curmv[0] = move;
    game_wtm = Flip(game_wtm);
    if (game_wtm)
      move_number++;
  }
  over = 0;
  UCIClearSearchState(tree);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCICentiseconds() converts UCI milliseconds to Crafty centiseconds.      *
 *                                                                             *
 *******************************************************************************
 */
static int UCICentiseconds(long long ms) {
  if (ms < 0)
    return 0;
  if (ms / 10 > 2000000000LL)
    return 2000000000;
  return (int) (ms / 10);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIParseGo() maps the UCI "go" parameters onto Crafty's time and search  *
 *   limit controls.  Crafty works in centiseconds while UCI uses             *
 *   milliseconds, so all clock values are converted at this boundary.        *
 *                                                                             *
 *******************************************************************************
 */
static int UCIGoKeyword(char *token) {
  return (!strcmp(token, "wtime") || !strcmp(token, "btime") ||
      !strcmp(token, "winc") || !strcmp(token, "binc") ||
      !strcmp(token, "movestogo") || !strcmp(token, "movetime") ||
      !strcmp(token, "depth") || !strcmp(token, "nodes") ||
      !strcmp(token, "infinite") || !strcmp(token, "ponder") ||
      !strcmp(token, "searchmoves"));
}

static void UCIParseGo(TREE * tree, int nargs, char *tokens[]) {
  long long wtime = -1, btime = -1, winc = -1, binc = -1;
  long long movestogo = 0, movetime = -1, depth = 0;
  uint64_t nodes = 0;
  int have_clock = 0, have_depth = 0, have_nodes = 0, infinite = 0;
  int ponder = 0;
  int i;

  n_uci_searchmoves = 0;
  for (i = 1; i < nargs; i++) {
    if (!strcmp(tokens[i], "wtime") && i + 1 < nargs) {
      wtime = strtoll(tokens[++i], 0, 10);
      have_clock = 1;
    } else if (!strcmp(tokens[i], "btime") && i + 1 < nargs) {
      btime = strtoll(tokens[++i], 0, 10);
      have_clock = 1;
    } else if (!strcmp(tokens[i], "winc") && i + 1 < nargs) {
      winc = strtoll(tokens[++i], 0, 10);
    } else if (!strcmp(tokens[i], "binc") && i + 1 < nargs) {
      binc = strtoll(tokens[++i], 0, 10);
    } else if (!strcmp(tokens[i], "movestogo") && i + 1 < nargs) {
      movestogo = strtoll(tokens[++i], 0, 10);
    } else if (!strcmp(tokens[i], "movetime") && i + 1 < nargs) {
      movetime = strtoll(tokens[++i], 0, 10);
    } else if (!strcmp(tokens[i], "depth") && i + 1 < nargs) {
      depth = strtoll(tokens[++i], 0, 10);
      have_depth = 1;
    } else if (!strcmp(tokens[i], "nodes") && i + 1 < nargs) {
      nodes = strtoull(tokens[++i], 0, 10);
      have_nodes = 1;
    } else if (!strcmp(tokens[i], "infinite")) {
      infinite = 1;
    } else if (!strcmp(tokens[i], "ponder")) {
      ponder = 1;
    } else if (!strcmp(tokens[i], "searchmoves")) {
      int j = i + 1;

      while (j < nargs && !UCIGoKeyword(tokens[j])) {
        int move = InputMoveICS(tree, 0, game_wtm, 0, 0, tokens[j]);

        if (move && n_uci_searchmoves < 256)
          uci_searchmoves[n_uci_searchmoves++] = move;
        j++;
      }
      i = j - 1;
    }
  }
/*
 ************************************************************
 *                                                          *
 *  Reset one-shot limits before applying this command.      *
 *                                                          *
 ************************************************************
 */
  search_depth = 0;
  search_time_limit = 0;
  search_nodes = 0;
  uci_no_time_limit = 0;
  uci_go_ponder = ponder;
  tc_safety_margin = uci_move_overhead / 10;
/*
 ************************************************************
 *                                                          *
 *  Clock controls.  UCI clocks are the time remaining for   *
 *  each side; Crafty keeps both in tc_time_remaining[].     *
 *                                                          *
 ************************************************************
 */
  if (have_clock) {
    if (wtime >= 0)
      tc_time_remaining[white] = UCICentiseconds(wtime);
    if (btime >= 0)
      tc_time_remaining[black] = UCICentiseconds(btime);
    if (winc >= 0 || binc >= 0) {
      long long inc = (game_wtm == white) ? winc : binc;

      if (inc < 0)
        inc = (game_wtm == white) ? binc : winc;
      tc_increment = UCICentiseconds((inc < 0) ? 0 : inc);
    } else
      tc_increment = 0;
    if (movestogo > 0) {
      tc_sudden_death = 0;
      tc_moves = (int) movestogo;
      tc_secondary_moves = (int) movestogo;
      tc_moves_remaining[white] = (int) movestogo;
      tc_moves_remaining[black] = (int) movestogo;
      tc_time = tc_time_remaining[game_wtm];
      tc_secondary_time = tc_time;
    } else {
      tc_sudden_death = 1;
      tc_moves = 1000;
      tc_secondary_moves = 1000;
      tc_moves_remaining[white] = 1000;
      tc_moves_remaining[black] = 1000;
      tc_time = tc_time_remaining[game_wtm];
      tc_secondary_time = tc_time;
    }
  }
  if (movetime >= 0) {
    long long budget = movetime - uci_move_overhead;

    if (budget < 1)
      budget = 1;
    search_time_limit = UCICentiseconds(budget);
  }
  if (search_time_limit <= 0 && movetime >= 0)
    search_time_limit = 1;
  if (have_depth && depth > 0)
    search_depth = (int) depth;
  if (have_nodes && nodes > 0)
    search_nodes = nodes;
/*
 ************************************************************
 *                                                          *
 *  A depth-only or nodes-only search, and "go infinite",    *
 *  must not be terminated by the default clock.             *
 *                                                          *
 ************************************************************
 */
  if (infinite)
    uci_no_time_limit = 1;
  else if ((search_depth || search_nodes) && !have_clock &&
      movetime < 0)
    uci_no_time_limit = 1;
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCIGo() runs a search for the current position and prints bestmove.      *
 *                                                                             *
 *******************************************************************************
 */
static void UCIGo(TREE * tree, int nargs, char *tokens[]) {
  PATH pv;
  int value;

  UCIClearSearchState(tree);
  UCIParseGo(tree, nargs, tokens);
  uci_ponder_search = uci_go_ponder;
  uci_ponderhit = 0;
  uci_have_ponder_result = 0;
  crafty_is_white = game_wtm;
  thinking = 1;
  pondering = uci_ponder_search ? 1 : 0;
  force = 0;
  abort_search = 0;
  value = Iterate(game_wtm, think, 0);
  thinking = 0;
  last_value = value;
  last_search_value = value;
  last_pv = tree->pv[0];
  if (uci_ponder_search) {
    if (!uci_ponderhit) {
      pondering = 0;
      uci_ponder_search = 0;
      if (!abort_search) {
        uci_have_ponder_result = 1;
        uci_ponder_pv = tree->pv[0];
      }
      return;
    }
    uci_ponderhit = 0;
    uci_ponder_search = 0;
    pondering = 0;
  }
  pv = tree->pv[0];
  UCIBestMove(&pv);
}

/*
 *******************************************************************************
 *                                                                             *
 *   UCICommand() dispatches one UCI command line.                            *
 *                                                                             *
 *******************************************************************************
 */
static void UCICommand(TREE * tree, char *line) {
  char *tokens[512];
  int nargs;

  UCITraceIncoming(line);
  nargs = UCIParse(line, tokens, 512);
  if (!nargs)
    return;
  if (!strcmp(tokens[0], "uci")) {
    UCIOut("id name Crafty %s\n", version);
    UCIOut("id author Robert M. Hyatt et al.\n");
    UCIOptions();
    UCIOut("uciok\n");
  } else if (!strcmp(tokens[0], "isready")) {
    UCIOut("readyok\n");
  } else if (!strcmp(tokens[0], "setoption")) {
    UCISetOption(tree, nargs, tokens);
  } else if (!strcmp(tokens[0], "ucinewgame")) {
    UCINewGame(tree);
  } else if (!strcmp(tokens[0], "position")) {
    UCIPosition(tree, nargs, tokens);
  } else if (!strcmp(tokens[0], "go")) {
    UCIGo(tree, nargs, tokens);
  } else if (!strcmp(tokens[0], "stop")) {
    UCIStop();
  } else if (!strcmp(tokens[0], "ponderhit")) {
    UCIPonderHit();
  } else if (!strcmp(tokens[0], "debug")) {
    uci_debug = (nargs > 1 && !strcmp(tokens[1], "on"));
    UCIOut("info string debug %s\n", uci_debug ? "on" : "off");
  } else if (!strcmp(tokens[0], "register")) {
    UCIOut("registration ok\n");
  } else if (!strcmp(tokens[0], "quit")) {
    CraftyExit(0);
  }
}

/*
 *******************************************************************************
 *                                                                             *
 *   uci_interrupt() is called by Interrupt() when input is available during  *
 *   a search.  Only commands that are legal in that state are handled here;  *
 *   after "stop" we stop reading so that any following "position"/"go" lines *
 *   remain buffered for the main UCI loop.                                   *
 *                                                                             *
 *******************************************************************************
 */
void uci_interrupt(void) {
  char line[4096];
  char *tokens[512];
  int nargs, stat;

  while (1) {
    stat = Read(0, line);
    if (stat < 0) {
      quit = 1;
      abort_search = 2;
      break;
    }
    if (stat == 0)
      break;
    UCITraceIncoming(line);
    nargs = UCIParse(line, tokens, 512);
    if (!nargs)
      continue;
    if (!strcmp(tokens[0], "stop")) {
      UCIStop();
      break;
    } else if (!strcmp(tokens[0], "ponderhit")) {
      UCIPonderHit();
    } else if (!strcmp(tokens[0], "isready")) {
      UCIOut("readyok\n");
    } else if (!strcmp(tokens[0], "register")) {
      UCIOut("registration ok\n");
    } else if (!strcmp(tokens[0], "quit")) {
      quit = 1;
      abort_search = 2;
      break;
    }
  }
}

/*
 *******************************************************************************
 *                                                                             *
 *   uci_loop() is the UCI replacement for the XBoard main loop.  It reads    *
 *   complete command lines until EOF or "quit".                              *
 *                                                                             *
 *******************************************************************************
 */
void uci_loop(TREE * tree) {
  char line[4096];

  while (1) {
    if (Read(1, line) < 0)
      CraftyExit(0);
    UCICommand(tree, line);
  }
}
