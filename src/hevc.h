/* HEVC helpers for RTMP: Annex-B access units to the length-prefixed form, and the
 * HEVCDecoderConfigurationRecord (hvcC) from their parameter sets. */
#ifndef HEVC_H
#define HEVC_H
#include <stddef.h>
#include <stdint.h>

/* Writes hvcC from the first VPS, SPS and PPS found. Returns its length, 0 when one is
 * missing, malformed or does not fit. */
size_t hevc_config(const uint8_t *annexb, size_t n, uint8_t *out, size_t max);
/* Converts one access unit: parameter sets and delimiters are left out, every other NAL
 * unit gets a 4-byte big-endian length. is_key is set for random access pictures.
 * Returns the length, 0 when there is no picture or it does not fit. */
size_t hevc_frame(const uint8_t *annexb, size_t n, uint8_t *out, size_t max, int *is_key);
/* Next NAL unit at or after *at: its start and length without start code and trailing
 * zeros. Returns 0 when there is none left. */
int annexb_next(const uint8_t *data, size_t n, size_t *at, const uint8_t **nal, size_t *length);
#endif
