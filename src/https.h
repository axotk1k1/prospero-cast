/* One HTTPS request and its whole answer, for the Google APIs. */
#ifndef HTTPS_H
#define HTTPS_H
#include <stdatomic.h>
#include <stddef.h>

/* url is https://host[:port]/path?query (plain http only to this machine, for tests).
 * headers: extra header lines, each ending in CRLF. The body of the answer is stored in
 * answer, zero terminated. Returns the HTTP status, or -1 with a reason in error. */
int https_request(const char *method, const char *url, const char *headers, const char *body, char *answer,
                  size_t max, const atomic_int *cancel, char *error, size_t error_max);
#endif
