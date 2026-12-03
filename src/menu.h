/* The menu on the console, steered with the controller. It cannot be drawn into a game's
 * picture (docs/AUDIT.md), so each view of it is a system notification. All functions are
 * for the controller's thread. */
#ifndef MENU_H
#define MENU_H
#include <stdint.h>

enum menu_key { KEY_LEFT, KEY_RIGHT, KEY_CROSS, KEY_CIRCLE };
void menu_set_panel(int port);
void menu_open(int64_t now_ms);
void menu_close(const char *by);
int menu_is_open(void);
void menu_key(enum menu_key key, int64_t now_ms);
void menu_tick(int64_t now_ms); /* shows a view that is due, closes a forgotten menu */
#endif
