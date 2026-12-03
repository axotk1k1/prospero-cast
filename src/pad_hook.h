/* Controller buttons taken from the running game: its calls of scePadReadState are routed
 * through a few instructions placed in the game's process. A payload cannot open the
 * controller itself (firmware 12.40 answers 0x809b0081), the game has it open already.
 * This writes into the game's memory, so it happens only when the user has switched it on. */
#ifndef PAD_HOOK_H
#define PAD_HOOK_H
#include <stdint.h>

/* To be called every poll from one thread. enabled: the user's switch; open: while 1 the
 * game gets a resting controller; shortcut: the buttons which, all down, are kept from the
 * game too (never 0). 0 and the buttons the game has just read, -1 when there
 * is no game, no hook, or the game is not reading. */
int pad_hook_read(int enabled, int open, uint32_t shortcut, int64_t now_ms, uint32_t *buttons);
void pad_hook_remove(void); /* gives the game its own function back */
#endif
