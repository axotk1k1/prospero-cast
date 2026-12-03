/* The DualSense shortcut that opens the menu on the console (menu.c), and the buttons that
 * steer it. */
#ifndef PAD_HOTKEY_H
#define PAD_HOTKEY_H

void pad_start(int port, const char *data_dir); /* a background thread */
void pad_stop(void);
/* Asks the controller's thread to open or close the menu, as the shortcut does. -1 when that
 * thread is not running. */
int pad_menu_toggle(void);
#endif
