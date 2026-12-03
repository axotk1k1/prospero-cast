/* Streaming WebM with one VP9 video and one Opus audio track: an initialization segment,
 * then self-contained clusters. Times are milliseconds. */
#ifndef WEBM_H
#define WEBM_H
#include <stddef.h>
#include <stdint.h>

#define WEBM_VIDEO 1
#define WEBM_AUDIO 2
#define WEBM_INIT_MAX 512
#define WEBM_CLUSTER_HEAD_MAX 32
#define WEBM_BLOCK_HEAD_MAX 16

/* Everything that precedes the first cluster. Returns the length, 0 if max is too small. */
size_t webm_init(uint8_t *out, size_t max, int width, int height);
/* The bytes before a cluster's blocks, which take blocks bytes together. */
size_t webm_cluster_head(uint8_t out[WEBM_CLUSTER_HEAD_MAX], uint64_t time, size_t blocks);
/* The bytes before one frame of length bytes; relative to the cluster's time. */
size_t webm_block_head(uint8_t out[WEBM_BLOCK_HEAD_MAX], int track, int relative, int key, size_t length);
#endif
