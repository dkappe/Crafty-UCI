#include <signal.h>
#include "chess.h"
#include "data.h"
/* last modified 01/17/09 */
/*
 *******************************************************************************
 *                                                                             *
 *   Interrupt() is used to read in a move when the operator types something   *
 *   while a search is in progress (during pondering as one example.)  This    *
 *   routine reads in a command (move) and then makes two attempts to use this *
 *   input:  (1) call Option() to see if the command can be executed;  (2) try *
 *   InputMove() to see if this input is a legal move; If so, and we are       *
 *   pondering see if it matches the move we are pondering.                    *
 *                                                                             *
 *******************************************************************************
 */
void Interrupt(void) {
/*
 ************************************************************
 *                                                          *
 *  Input during a search is handled by the UCI module so   *
 *  that stop/ponderhit/isready/quit follow the protocol.   *
 *                                                          *
 ************************************************************
 */
  uci_interrupt();
}
