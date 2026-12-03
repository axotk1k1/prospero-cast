/* Follows one shm_scap ring of SceAvCapture by reading it only. Layout (firmware 12.40,
 * docs/AUDIT.md):
 *   ring:   {u32 size, u32 write, u32 reserve_end, u32 wraps}, then size-16 bytes of data
 *   record: {u32 meta_size, u32 data_max, u32 data_size, u32 0}, meta, data, padded to 4
 * Records wrap from the end of the data area to its start. The producer may be writing
 * anywhere in [write, reserve_end), so a copied record counts only if the producer had not
 * come within that reach of it by the time the copy ended. */
#ifndef SHM_RING_H
#define SHM_RING_H
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Copies n bytes from the producer's address space; 0 on success. */
typedef int (*ring_read_fn)(void *context, uint64_t address, void *out, size_t n);
typedef void (*ring_record_fn)(void *context, const uint8_t *record, size_t length);

#define RING_HEADER 16
#define RING_BACKWARDS_LIMIT 25 /* polls with a position behind ours before starting over */
#define RING_OVERRUN_POLLS 3    /* polls that must agree we were overrun */

struct ring {
    uint64_t address, size;
    uint64_t at;  /* our position, in bytes produced since the ring was created */
    int attached, backwards, overrun;
    unsigned long long records, lost, bad, restarts, unreadable;
    uint32_t write, wraps;
};

struct ring_state { uint64_t produced, reserve; uint32_t write, wraps; };

static int ring_state(const struct ring *r, ring_read_fn read, void *context, struct ring_state *s) {
    uint32_t h[4];
    /* write and reserve_end equal size when a record ends exactly at the end of the ring. */
    if (read(context, r->address, h, sizeof h) || h[0] != r->size || h[1] < RING_HEADER || h[1] > r->size ||
        h[2] < RING_HEADER || h[2] > r->size)
        return -1;
    uint64_t span = r->size - RING_HEADER;
    s->write = h[1];
    s->wraps = h[3];
    s->produced = (uint64_t)h[3] * span + (h[1] - RING_HEADER);
    s->reserve = ((uint64_t)h[2] + span - h[1]) % span;
    return 0;
}

static int ring_copy(const struct ring *r, ring_read_fn read, void *context, uint64_t position, uint8_t *out,
                     size_t n) {
    uint64_t span = r->size - RING_HEADER, offset = position % span;
    size_t first = n > span - offset ? (size_t)(span - offset) : n;
    if (read(context, r->address + RING_HEADER + offset, out, first)) return -1;
    return n > first ? read(context, r->address + RING_HEADER, out + first, n - first) : 0;
}

/* Where a block that may not be split starts when the position in front of it is at. */
static uint64_t ring_whole(uint64_t span, uint64_t at, uint64_t length) {
    uint64_t offset = at % span;
    return offset && span - offset < length ? at + (span - offset) : at;
}

/* Delivers every record completed since the last call, as prefix, meta and data in one
 * piece. buffer needs room for the largest record (the ring's size is always enough).
 * Returns the number delivered, -1 when the ring's header cannot be read or no longer
 * describes this ring. */
static int ring_poll(struct ring *r, ring_read_fn read, void *context, uint8_t *buffer, size_t max,
                     ring_record_fn deliver, void *user) {
    struct ring_state s;
    if (ring_state(r, read, context, &s)) { r->unreadable++; return -1; }
    uint64_t span = r->size - RING_HEADER;
    r->write = s.write;
    r->wraps = s.wraps;
    if (!r->attached) {
        /* A ring that has not wrapped yet still holds everything, the first key frame too. */
        r->at = s.wraps ? s.produced : 0;
        r->attached = 1;
        r->overrun = 0;
    }
    if (s.produced < r->at) {
        /* After a header that looked a lap ahead; or the ring started again. */
        if (++r->backwards >= RING_BACKWARDS_LIMIT) {
            r->restarts++;
            r->backwards = 0;
            r->attached = 0;
        }
        return 0;
    }
    r->backwards = 0;
    if (s.produced - r->at + s.reserve > span) {
        /* Real overruns last; a header caught between wraps and write does not. */
        if (++r->overrun >= RING_OVERRUN_POLLS) {
            r->overrun = 0;
            r->lost++;
            r->at = s.produced;
        }
        return 0;
    }
    r->overrun = 0;
    int count = 0;
    while (r->at < s.produced) {
        uint32_t p[4];
        uint64_t head = ring_whole(span, r->at, sizeof p);
        if (ring_copy(r, read, context, head, (uint8_t *)p, sizeof p)) { r->unreadable++; break; }
        int valid = !p[3] && p[0] >= 8 && p[0] <= 0x1000 && p[1] && p[1] <= span && p[2] <= p[1];
        uint64_t meta = 0, end = 0, length = 0;
        if (valid) {
            meta = ring_whole(span, head + sizeof p, p[0]);
            end = meta + p[0] + ((p[2] + 3ULL) & ~3ULL);
            length = sizeof p + (uint64_t)p[0] + p[2];
            uint64_t reservation = sizeof p + (uint64_t)p[0] + p[1];
            /* The reservation after the newest record includes whatever it had to skip. */
            valid = end <= s.produced && length <= max &&
                    (!s.reserve || (s.reserve >= reservation && s.reserve <= reservation + sizeof p + p[0]));
        }
        if (valid) {
            memcpy(buffer, p, sizeof p);
            if (ring_copy(r, read, context, meta, buffer + sizeof p, (size_t)(length - sizeof p))) {
                r->unreadable++;
                break;
            }
        }
        struct ring_state after;
        if (ring_state(r, read, context, &after)) { r->unreadable++; break; }
        /* Overtaken while copying, or seemingly: drop the copy, the next poll decides. */
        if (after.produced < r->at || after.produced - r->at + after.reserve > span) break;
        if (!valid) {
            r->bad++;
            r->at = s.produced;
            break;
        }
        deliver(user, buffer, (size_t)length);
        r->at = end;
        r->records++;
        count++;
    }
    return count;
}
#endif
