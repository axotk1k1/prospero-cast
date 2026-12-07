/* The broadcast: one worker thread with reconnects and live figures. */
#ifndef STREAM_H
#define STREAM_H
#include <stddef.h>

int stream_start(char *error, size_t max);
void stream_stop(void); /* returns when the worker has ended */
int stream_active(void);
int stream_running(void); /* 0 also after the worker has given up */
/* Holds back what is captured instead of sending it (DASH only). 0 on success. */
int stream_pause(int on, char *error, size_t max);
size_t stream_status_json(char *out, size_t max);
#endif
