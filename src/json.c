/* Just enough JSON: flat objects for settings, dotted paths into API answers. */
#include "app.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

size_t json_escape(char *out, size_t max, const char *in) {
    size_t at = 0;
    for (; *in && at + 7 < max; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[at++] = '\\'; out[at++] = (char)c; }
        else if (c < 0x20) at += (size_t)snprintf(out + at, max - at, "\\u%04x", c);
        else out[at++] = (char)c;
    }
    if (max) out[at] = 0;
    return at;
}

static const char *space(const char *p) {
    while (isspace((unsigned char)*p)) p++;
    return p;
}

/* Parses a string starting at the quote. With out == NULL only skips it. */
static const char *string(const char *p, char *out, size_t max, int *overflow) {
    size_t at = 0;
    if (*p++ != '"') return NULL;
    while (*p != '"') {
        unsigned c = (unsigned char)*p++;
        if (c < 0x20) return NULL;
        if (c == '\\') {
            c = (unsigned char)*p++;
            switch (c) {
            case '"': case '\\': case '/': break;
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'u': {
                char hex[5] = {0};
                for (int i = 0; i < 4; i++) {
                    if (!isxdigit((unsigned char)*p)) return NULL;
                    hex[i] = *p++;
                }
                c = (unsigned)strtoul(hex, NULL, 16);
                if (!c || (c >= 0xD800 && c < 0xE000)) c = '?'; /* halves of rare characters */
                if (c > 0x7f) { /* to UTF-8: all but the last byte go out here */
                    if (out) {
                        if (at + 4 < max) {
                            if (c > 0x7ff) {
                                out[at++] = (char)(0xE0 | c >> 12);
                                out[at++] = (char)(0x80 | (c >> 6 & 63));
                            } else out[at++] = (char)(0xC0 | c >> 6);
                        } else *overflow = 1;
                    }
                    c = 0x80 | (c & 63);
                }
                break;
            }
            default: return NULL;
            }
        }
        if (out) {
            if (at + 1 < max) out[at++] = (char)c;
            else *overflow = 1;
        }
    }
    if (out && max) out[at] = 0;
    return p + 1;
}

int json_get(const char *json, const char *key, char *out, size_t max) {
    const char *p = space(json);
    if (*p++ != '{') return -1;
    for (;;) {
        char name[64];
        int long_name = 0, overflow = 0;
        p = space(p);
        if (*p == '}') return 0;
        p = string(p, name, sizeof name, &long_name);
        if (!p) return -1;
        p = space(p);
        if (*p++ != ':') return -1;
        p = space(p);
        int match = !long_name && !strcmp(name, key);
        if (*p == '"') {
            p = string(p, match ? out : NULL, max, &overflow);
            if (!p) return -1;
        } else {
            const char *start = p;
            while (*p && (isalnum((unsigned char)*p) || strchr("+-.", *p))) p++;
            size_t n = (size_t)(p - start);
            if (!n) return -1; /* nested values are not accepted */
            if (match) {
                if (n >= max) return -1;
                memcpy(out, start, n);
                out[n] = 0;
            }
        }
        if (match) return overflow ? -1 : 1;
        p = space(p);
        if (*p == ',') p++;
        else if (*p != '}') return -1;
    }
}

/* Steps over one value of any kind. */
static const char *skip(const char *p, int depth) {
    int unused = 0;
    p = space(p);
    if (*p == '"') return string(p, NULL, 0, &unused);
    if (*p != '{' && *p != '[') {
        const char *start = p;
        while (*p && (isalnum((unsigned char)*p) || strchr("+-.", *p))) p++;
        return p == start ? NULL : p;
    }
    if (depth > 24) return NULL;
    char close = *p == '{' ? '}' : ']';
    p = space(p + 1);
    while (*p != close) {
        if (close == '}') {
            p = string(p, NULL, 0, &unused);
            if (!p || *(p = space(p)) != ':') return NULL;
            p++;
        }
        p = skip(p, depth + 1);
        if (!p) return NULL;
        p = space(p);
        if (*p == ',') p = space(p + 1);
        else if (*p != close) return NULL;
    }
    return p + 1;
}

int json_path(const char *json, const char *path, char *out, size_t max) {
    const char *p = space(json);
    while (*path) {
        size_t n = strcspn(path, ".");
        int object = *p == '{', found = 0;
        if (!object && *p != '[') return 0;
        long wanted = object ? -1 : strtol(path, NULL, 10);
        p = space(p + 1);
        for (long index = 0; !found && *p != (object ? '}' : ']'); index++) {
            if (object) {
                char name[64];
                int long_name = 0;
                p = string(p, name, sizeof name, &long_name);
                if (!p || *(p = space(p)) != ':') return -1;
                p = space(p + 1);
                found = !long_name && strlen(name) == n && !memcmp(name, path, n);
            } else found = index == wanted;
            if (found) break;
            p = skip(p, 0);
            if (!p) return -1;
            p = space(p);
            if (*p == ',') p = space(p + 1);
        }
        if (!found) return 0;
        path += n;
        if (*path == '.') path++;
    }
    if (*p == '"') {
        int overflow = 0;
        return string(p, out, max, &overflow) && !overflow ? 1 : -1;
    }
    if (*p == '{' || *p == '[') return -1;
    const char *end = skip(p, 0);
    if (!end || (size_t)(end - p) >= max) return -1;
    memcpy(out, p, (size_t)(end - p));
    out[end - p] = 0;
    return 1;
}

void utf8_trim(char *text) {
    size_t n = strlen(text), start = n;
    while (start && (text[start - 1] & 0xC0) == 0x80) start--; /* continuation bytes at the end */
    if (!start) return;
    unsigned char lead = (unsigned char)text[start - 1];
    size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : lead >= 0xC0 ? 2 : 1;
    if (lead >= 0xC0 && n - (start - 1) < need) text[start - 1] = 0;
}
