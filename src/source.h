/* A source delivers ready H.264 or HEVC access units (length-prefixed NAL units) and
 * AAC-LC frames at 48 kHz stereo. A future console capture backend implements the same
 * calls. The payload has the generated test signal (H.264); source_file.c replays HEVC
 * in a host build. */
#ifndef SOURCE_H
#define SOURCE_H
#include <stddef.h>
#include <stdint.h>

#define SOURCE_FRAME_MAX (512 * 1024)

struct source;
struct source *source_open(int width, int height, int fps, int kbps, int level);
const char *source_name(void);
enum source_codec { SOURCE_H264, SOURCE_HEVC };
enum source_codec source_codec(void);
/* avcC or hvcC record for the stream header, as source_codec() says. */
size_t source_video_config(const struct source *s, uint8_t *out, size_t max);
/* Next picture. A key frame comes every two seconds and whenever force_key is set. */
size_t source_video(struct source *s, int force_key, uint8_t *out, size_t max, int *is_key);
/* AudioSpecificConfig and the next 1024-sample frame. */
size_t source_audio_config(uint8_t *out, size_t max);
size_t source_audio(uint8_t *out, size_t max);
void source_close(struct source *s);
#endif
