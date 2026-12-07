#include "youtube.h"
#include "dash.h"
#include "https.h"
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SCOPE "https://www.googleapis.com/auth/youtube"
#define ANSWER_MAX (64 * 1024)
#define PENDING_SECONDS 600

struct account {
    char client_id[200], client_secret[200], refresh[600], access[2100], channel[200], stream[80];
    char stream_type[12]; /* of that stream, as YouTube last said; "": not asked yet */
    long long expires; /* of the access token, seconds since 1970 */
};

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER; /* everything below */
static struct account account;
static unsigned epoch;   /* grows when the account changes: stale results are discarded */
static unsigned attempts; /* grows with every start or end of linking */
static struct {
    char user_code[40], verification[200], address[1400], state[40], verifier[64], error[300];
    long long expires; /* of a pending link; 0: none */
    char broadcast[64]; /* on air, made by us */
} view;
static pthread_mutex_t poller_mutex = PTHREAD_MUTEX_INITIALIZER; /* start and stop of the thread */
static pthread_t poller;
static int poller_running;
static atomic_int poller_cancel;
static char file[600];
static char save_error[700]; /* under mutex: why the newest write failed, "" if it did not */
static int port;

/* ---------- addresses ---------- */
enum { DEVICE, TOKEN, REVOKE, CONSENT, API };
static void endpoint(int which, const char *rest, char *out, size_t max) {
    static const char *const real[] = {"https://oauth2.googleapis.com/device/code",
                                       "https://oauth2.googleapis.com/token",
                                       "https://oauth2.googleapis.com/revoke",
                                       "https://accounts.google.com/o/oauth2/v2/auth",
                                       "https://www.googleapis.com/youtube/v3/"};
#ifndef __PROSPERO__
    static const char *const test[] = {"/device/code", "/token", "/revoke", "/auth", "/youtube/v3/"};
    const char *base = getenv("PS5STREAM_GOOGLE_BASE"); /* host tests only */
    if (base) { snprintf(out, max, "%s%s%s", base, test[which], rest); return; }
#endif
    snprintf(out, max, "%s%s", real[which], rest);
}

/* Appends name=value to a form or query, percent encoded. */
static void field(char *out, size_t max, const char *name, const char *value) {
    size_t at = strlen(out);
    at += (size_t)snprintf(out + at, max - at, "%s%s=", at && out[at - 1] != '?' ? "&" : "", name);
    for (; *value && at + 4 < max; value++) {
        unsigned char c = (unsigned char)*value;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr("-._~", c))
            out[at++] = (char)c;
        else at += (size_t)snprintf(out + at, max - at, "%%%02X", c);
    }
    if (at < max) out[at] = 0;
}

static int hex(char c) {
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
}
/* One parameter of a query string, decoded. */
static int parameter(const char *query, const char *name, char *out, size_t max) {
    size_t n = strlen(name);
    for (const char *p = query; p; p = strchr(p, '&'), p = p ? p + 1 : NULL) {
        if (strncmp(p, name, n) || p[n] != '=') continue;
        size_t at = 0;
        for (p += n + 1; *p && *p != '&' && *p != '#'; p++) {
            char c = *p;
            if (c == '%' && hex(p[1]) >= 0 && hex(p[2]) >= 0) { c = (char)(hex(p[1]) * 16 + hex(p[2])); p += 2; }
            else if (c == '+') c = ' ';
            if (at + 1 >= max) return 0;
            out[at++] = c;
        }
        out[at] = 0;
        return at > 0;
    }
    return 0;
}

/* ---------- storage ---------- */
static int store_locked(void) {
    char id[400], secret[400], refresh[1200], access[4200], channel[400], stream[160], type[30], text[8000];
    json_escape(id, sizeof id, account.client_id);
    json_escape(secret, sizeof secret, account.client_secret);
    json_escape(refresh, sizeof refresh, account.refresh);
    json_escape(access, sizeof access, account.access);
    json_escape(channel, sizeof channel, account.channel);
    json_escape(stream, sizeof stream, account.stream);
    json_escape(type, sizeof type, account.stream_type);
    int n = snprintf(text, sizeof text,
                     "{\"client_id\":\"%s\",\"client_secret\":\"%s\",\"refresh_token\":\"%s\",\"access_token\":\"%s\","
                     "\"expires_at\":%lld,\"channel\":\"%s\",\"stream_id\":\"%s\",\"stream_type\":\"%s\"}\n",
                     id, secret, refresh, access, account.expires, channel, stream, type);
    errno = EOVERFLOW;
    if (n >= 0 && (size_t)n < sizeof text && !save_private(file, text, (size_t)n)) {
        save_error[0] = 0;
        return 0;
    }
    snprintf(save_error, sizeof save_error, "could not write %s: %s", file, strerror(errno));
    log_line("%s", save_error);
    return -1;
}

const char *youtube_file(void) { return file; }

/* After a change the user asked for: 0, or -1 with why it is only in memory. */
static int saved(char *error, size_t max) {
    pthread_mutex_lock(&mutex);
    int failed = *save_error != 0;
    if (failed) snprintf(error, max, "%s (it will be lost when the payload restarts)", save_error);
    pthread_mutex_unlock(&mutex);
    return failed ? -1 : 0;
}

static void read_member(const char *json, const char *name, char *out, size_t max) {
    if (json_get(json, name, out, max) != 1) out[0] = 0;
}

void youtube_init(const char *dir, int panel_port) {
    port = panel_port;
    snprintf(file, sizeof file, "%s/youtube_auth.json", dir);
    FILE *f = fopen(file, "r");
    if (!f) {
        if (errno != ENOENT) log_line("could not read %s: %s", file, strerror(errno));
        return;
    }
    char text[8000], number[24];
    size_t n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = 0;
    read_member(text, "client_id", account.client_id, sizeof account.client_id);
    read_member(text, "client_secret", account.client_secret, sizeof account.client_secret);
    read_member(text, "refresh_token", account.refresh, sizeof account.refresh);
    read_member(text, "access_token", account.access, sizeof account.access);
    read_member(text, "channel", account.channel, sizeof account.channel);
    read_member(text, "stream_id", account.stream, sizeof account.stream);
    read_member(text, "stream_type", account.stream_type, sizeof account.stream_type);
    read_member(text, "expires_at", number, sizeof number);
    account.expires = atoll(number);
    log_line("YouTube: %s loaded from %s", *account.refresh ? "linked account" : *account.client_id ? "OAuth client" : "nothing",
             file);
}

static struct account snapshot(unsigned *at) {
    pthread_mutex_lock(&mutex);
    struct account a = account;
    if (at) *at = epoch;
    pthread_mutex_unlock(&mutex);
    return a;
}

int youtube_linked(void) {
    pthread_mutex_lock(&mutex);
    int linked = *account.refresh != 0;
    pthread_mutex_unlock(&mutex);
    return linked;
}

size_t youtube_status_json(char *out, size_t max) {
    char channel[400], code[80], verification[400], address[2800], error[600], unsaved[1400], type[30];
    pthread_mutex_lock(&mutex);
    long long now = (long long)time(NULL), left = view.expires > now ? view.expires - now : 0;
    json_escape(channel, sizeof channel, account.channel);
    json_escape(code, sizeof code, left ? view.user_code : "");
    json_escape(verification, sizeof verification, left ? view.verification : "");
    json_escape(address, sizeof address, left ? view.address : "");
    json_escape(error, sizeof error, view.error);
    json_escape(unsaved, sizeof unsaved, save_error);
    json_escape(type, sizeof type, account.stream_type);
    int n = snprintf(out, max,
                     "{\"client_set\":%s,\"linked\":%s,\"channel\":\"%s\",\"user_code\":\"%s\",\"verification_url\":\"%s\","
                     "\"consent_url\":\"%s\",\"expires_in\":%lld,\"broadcast\":\"%s\",\"error\":\"%s\",\"save_error\":\"%s\",\"stream_saved\":%s,\"stream_type\":\"%s\"}",
                     *account.client_id ? "true" : "false", *account.refresh ? "true" : "false", channel, code,
                     verification, address, left, view.broadcast, error, unsaved,
                     *account.stream ? "true" : "false", type);
    pthread_mutex_unlock(&mutex);
    return n < 0 || (size_t)n >= max ? 0 : (size_t)n;
}

/* ---------- Google answers ---------- */
/* A one line reason from an error answer of the OAuth or YouTube API. */
static void reason(const char *answer, int status, char *error, size_t max) {
    char code[100] = "", text[200] = "";
    if (json_path(answer, "error.errors.0.reason", code, sizeof code) == 1)
        (void)json_path(answer, "error.message", text, sizeof text);
    else {
        if (json_path(answer, "error", code, sizeof code) != 1 && json_path(answer, "error_code", code, sizeof code) != 1)
            code[0] = 0;
        (void)json_path(answer, "error_description", text, sizeof text);
    }
    snprintf(error, max, "Google: HTTP %d %s%s%.150s", status, code, *text ? ": " : "", text);
}

/* POSTs a form to an OAuth endpoint. answer has ANSWER_MAX bytes. */
static int post_form(int which, const char *form, char *answer, const atomic_int *cancel, char *error, size_t max) {
    char url[300];
    endpoint(which, "", url, sizeof url);
    return https_request("POST", url, "Content-Type: application/x-www-form-urlencoded\r\n", form, answer, ANSWER_MAX,
                         cancel, error, max);
}

/* Gets a fresh access token from the refresh token. */
static int refresh_access(const atomic_int *cancel, char *error, size_t max) {
    unsigned at;
    struct account a = snapshot(&at);
    if (!*a.refresh) { snprintf(error, max, "YouTube is not linked"); return -1; }
    char form[2600] = "", *answer = malloc(ANSWER_MAX), token[2100], seconds[16] = "";
    if (!answer) { snprintf(error, max, "out of memory"); return -1; }
    field(form, sizeof form, "client_id", a.client_id);
    field(form, sizeof form, "client_secret", a.client_secret);
    field(form, sizeof form, "refresh_token", a.refresh);
    field(form, sizeof form, "grant_type", "refresh_token");
    int status = post_form(TOKEN, form, answer, cancel, error, max), result = -1;
    if (status == 200 && json_path(answer, "access_token", token, sizeof token) == 1) {
        (void)json_path(answer, "expires_in", seconds, sizeof seconds);
        pthread_mutex_lock(&mutex);
        if (at == epoch) {
            memcpy(account.access, token, strlen(token) + 1);
            account.expires = (long long)time(NULL) + atoll(seconds);
            store_locked();
            result = 0;
        } else snprintf(error, max, "the account changed meanwhile");
        pthread_mutex_unlock(&mutex);
    } else if (status >= 0) {
        char code[40] = "";
        (void)json_path(answer, "error", code, sizeof code);
        if (!strcmp(code, "invalid_grant")) { /* expired or revoked: it will never work again */
            pthread_mutex_lock(&mutex);
            if (at == epoch) {
                account.refresh[0] = account.access[0] = account.channel[0] = 0;
                snprintf(view.error, sizeof view.error, "the YouTube link has expired or was revoked: link again");
                store_locked();
            }
            pthread_mutex_unlock(&mutex);
            snprintf(error, max, "the YouTube link has expired or was revoked: link again");
        } else reason(answer, status, error, max);
    }
    free(answer);
    return result;
}

/* A YouTube API call. body: JSON or NULL. Renews the token once if it is refused.
 * Returns the status; answer has ANSWER_MAX bytes. */
static int api(const char *method, const char *rest, const char *body, char *answer, const atomic_int *cancel,
               char *error, size_t max) {
    for (int attempt = 0;; attempt++) {
        struct account a = snapshot(NULL);
        if (!*a.access || a.expires < (long long)time(NULL) + 60) {
            if (refresh_access(cancel, error, max)) return -1;
            a = snapshot(NULL);
        }
        char url[900], headers[2300];
        endpoint(API, rest, url, sizeof url);
        snprintf(headers, sizeof headers, "Authorization: Bearer %s\r\n%s", a.access,
                 body ? "Content-Type: application/json\r\n" : "");
        int status = https_request(method, url, headers, body, answer, ANSWER_MAX, cancel, error, max);
        if (status == 401 && !attempt) {
            pthread_mutex_lock(&mutex);
            account.expires = 0;
            pthread_mutex_unlock(&mutex);
            continue;
        }
        if (status >= 0 && status != 200) reason(answer, status, error, max);
        return status;
    }
}

/* ---------- linking ---------- */
/* Stores the tokens of a successful grant and looks up the channel's name. */
static int adopt(const char *answer, unsigned at, const atomic_int *cancel, char *error, size_t max) {
    char access[2100], refresh[600], seconds[16] = "";
    if (json_path(answer, "access_token", access, sizeof access) != 1 ||
        json_path(answer, "refresh_token", refresh, sizeof refresh) != 1) {
        snprintf(error, max, "Google sent no refresh token");
        return -1;
    }
    (void)json_path(answer, "expires_in", seconds, sizeof seconds);
    pthread_mutex_lock(&mutex);
    if (at != attempts) {
        pthread_mutex_unlock(&mutex);
        snprintf(error, max, "linking was cancelled");
        return -1;
    }
    at = ++epoch;
    memcpy(account.access, access, strlen(access) + 1);
    memcpy(account.refresh, refresh, strlen(refresh) + 1);
    account.expires = (long long)time(NULL) + atoll(seconds);
    account.channel[0] = account.stream[0] = account.stream_type[0] = 0;
    view.expires = 0;
    view.error[0] = 0;
    store_locked();
    pthread_mutex_unlock(&mutex);

    char *list = malloc(ANSWER_MAX), name[200] = "", why[300] = "";
    if (list && api("GET", "channels?part=snippet&mine=true", NULL, list, cancel, why, sizeof why) == 200) {
        if (json_path(list, "items.0.snippet.title", name, sizeof name) != 1)
            snprintf(why, sizeof why, "this Google account has no YouTube channel");
    }
    pthread_mutex_lock(&mutex);
    if (at == epoch) {
        snprintf(account.channel, sizeof account.channel, "%s", name);
        if (!*name) snprintf(view.error, sizeof view.error, "%s", why);
        if (store_locked()) snprintf(view.error, sizeof view.error, "%.299s", save_error);
    }
    pthread_mutex_unlock(&mutex);
    free(list);
    notify("YouTube привязан", "YouTube account linked"); /* logs the line too */
    return 0;
}

struct poll_job { char device_code[600]; unsigned interval, at; long long expires; };

static void *poll_device(void *argument) {
    struct poll_job *job = argument;
    char *answer = malloc(ANSWER_MAX), error[300] = "";
    unsigned interval = job->interval;
    while (answer && !atomic_load(&poller_cancel)) {
        for (unsigned i = 0; i < interval * 10 && !atomic_load(&poller_cancel); i++) usleep(100000);
        if (atomic_load(&poller_cancel)) break;
        if ((long long)time(NULL) >= job->expires) { snprintf(error, sizeof error, "the code has expired"); break; }
        struct account a = snapshot(NULL);
        char form[2000] = "", code[60] = "";
        field(form, sizeof form, "client_id", a.client_id);
        field(form, sizeof form, "client_secret", a.client_secret);
        field(form, sizeof form, "device_code", job->device_code);
        field(form, sizeof form, "grant_type", "urn:ietf:params:oauth:grant-type:device_code");
        int status = post_form(TOKEN, form, answer, &poller_cancel, error, sizeof error);
        if (status < 0) continue; /* network trouble: try until the code expires */
        if (status == 200) {
            if (!adopt(answer, job->at, &poller_cancel, error, sizeof error)) error[0] = 0;
            break;
        }
        (void)json_path(answer, "error", code, sizeof code);
        if (!strcmp(code, "authorization_pending")) { error[0] = 0; continue; }
        if (!strcmp(code, "slow_down")) { interval += 5; error[0] = 0; continue; }
        if (!strcmp(code, "access_denied")) snprintf(error, sizeof error, "access was refused on google.com");
        else if (status >= 500) continue;
        else reason(answer, status, error, sizeof error);
        break;
    }
    pthread_mutex_lock(&mutex);
    if (job->at == attempts && *error) {
        view.expires = 0;
        snprintf(view.error, sizeof view.error, "%s", error);
        log_line("linking failed: %s", error);
    }
    pthread_mutex_unlock(&mutex);
    free(answer);
    free(job);
    return NULL;
}

static void stop_poller_locked(void) {
    if (!poller_running) return;
    atomic_store(&poller_cancel, 1);
    pthread_join(poller, NULL);
    poller_running = 0;
}

/* Ends any link in progress; the account itself stays. */
static unsigned new_attempt(void) {
    pthread_mutex_lock(&mutex);
    unsigned at = ++attempts;
    view.expires = 0;
    view.user_code[0] = view.verification[0] = view.address[0] = view.state[0] = view.error[0] = 0;
    pthread_mutex_unlock(&mutex);
    return at;
}

void youtube_cancel(void) {
    pthread_mutex_lock(&poller_mutex);
    new_attempt();
    stop_poller_locked();
    pthread_mutex_unlock(&poller_mutex);
}

static int printable(const char *s) {
    if (!*s) return 0;
    for (; *s; s++)
        if ((unsigned char)*s <= 0x20 || (unsigned char)*s >= 0x7f) return 0;
    return 1;
}

/* A different client makes the old tokens useless; the same one keeps them. */
static void take_client(const char *id, const char *secret) {
    youtube_cancel();
    pthread_mutex_lock(&mutex);
    if (strcmp(account.client_id, id) || strcmp(account.client_secret, secret)) {
        epoch++;
        memset(&account, 0, sizeof account);
        snprintf(account.client_id, sizeof account.client_id, "%s", id);
        snprintf(account.client_secret, sizeof account.client_secret, "%s", secret);
    }
    store_locked();
    pthread_mutex_unlock(&mutex);
}

int youtube_set_client(const char *id, const char *secret, char *error, size_t max) {
    if (!printable(id) || !printable(secret)) {
        snprintf(error, max, "client_id and client_secret may not be empty or hold spaces");
        return -1;
    }
    take_client(id, secret);
    return saved(error, max);
}

static int link_device_locked(char *error, size_t max) {
    stop_poller_locked();
    unsigned at = new_attempt();
    struct account a = snapshot(NULL);
    if (!*a.client_id) { snprintf(error, max, "save client_id and client_secret first"); return -1; }
    char form[900] = "", *answer = malloc(ANSWER_MAX), user[40], verification[200], seconds[16] = "", every[16] = "";
    struct poll_job *job = calloc(1, sizeof *job);
    int result = -1;
    if (!answer || !job) { snprintf(error, max, "out of memory"); goto out; }
    field(form, sizeof form, "client_id", a.client_id);
    field(form, sizeof form, "scope", SCOPE);
    int status = post_form(DEVICE, form, answer, NULL, error, max);
    if (status < 0) goto out;
    if (status != 200 || json_path(answer, "device_code", job->device_code, sizeof job->device_code) != 1 ||
        json_path(answer, "user_code", user, sizeof user) != 1 ||
        json_path(answer, "verification_url", verification, sizeof verification) != 1 ||
        strncmp(verification, "https://", 8)) {
        reason(answer, status, error, max);
        goto out;
    }
    (void)json_path(answer, "expires_in", seconds, sizeof seconds);
    (void)json_path(answer, "interval", every, sizeof every);
    long long life = atoll(seconds) > 0 ? atoll(seconds) : PENDING_SECONDS;
    job->interval = atoi(every) > 0 && atoi(every) < 60 ? (unsigned)atoi(every) : 5;
    job->at = at;
    job->expires = (long long)time(NULL) + life;
    pthread_mutex_lock(&mutex);
    snprintf(view.user_code, sizeof view.user_code, "%s", user);
    snprintf(view.verification, sizeof view.verification, "%s", verification);
    view.expires = job->expires;
    pthread_mutex_unlock(&mutex);
    atomic_store(&poller_cancel, 0);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    int failed = pthread_create(&poller, &attr, poll_device, job);
    pthread_attr_destroy(&attr);
    if (failed) { snprintf(error, max, "could not start a thread"); goto out; }
    poller_running = 1;
    job = NULL;
    result = 0;
out:
    free(job);
    free(answer);
    return result;
}

int youtube_link_device(char *error, size_t max) {
    pthread_mutex_lock(&poller_mutex);
    int result = link_device_locked(error, max);
    pthread_mutex_unlock(&poller_mutex);
    if (result) {
        pthread_mutex_lock(&mutex);
        snprintf(view.error, sizeof view.error, "%s", error);
        pthread_mutex_unlock(&mutex);
    }
    return result;
}

static void base64url(char *out, const uint8_t *in, size_t n) {
    static const char set[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    uint32_t bits = 0;
    int held = 0;
    for (size_t i = 0; i < n; i++) {
        bits = bits << 8 | in[i];
        held += 8;
        while (held >= 6) { held -= 6; *out++ = set[bits >> held & 63]; }
    }
    if (held) *out++ = set[bits << (6 - held) & 63];
    *out = 0;
}

static void redirect_uri(char *out, size_t max) { snprintf(out, max, "http://127.0.0.1:%d/api/oauth/callback", port); }

int youtube_link_redirect(char *error, size_t max) {
    youtube_cancel();
    struct account a = snapshot(NULL);
    if (!*a.client_id) { snprintf(error, max, "save client_id and client_secret first"); return -1; }
    uint8_t random[48], digest[SHA256_DIGEST_LENGTH];
    char state[40], verifier[64], challenge[64], back[80], address[1400];
    if (RAND_bytes(random, sizeof random) != 1) { snprintf(error, max, "no random numbers"); return -1; }
    base64url(verifier, random, 32);
    base64url(state, random + 32, 16);
    SHA256((const uint8_t *)verifier, strlen(verifier), digest);
    base64url(challenge, digest, sizeof digest);
    redirect_uri(back, sizeof back);
    endpoint(CONSENT, "?", address, sizeof address);
    field(address, sizeof address, "client_id", a.client_id);
    field(address, sizeof address, "redirect_uri", back);
    field(address, sizeof address, "response_type", "code");
    field(address, sizeof address, "scope", SCOPE);
    field(address, sizeof address, "access_type", "offline");
    field(address, sizeof address, "prompt", "consent");
    field(address, sizeof address, "state", state);
    field(address, sizeof address, "code_challenge", challenge);
    field(address, sizeof address, "code_challenge_method", "S256");
    pthread_mutex_lock(&mutex);
    memcpy(view.state, state, sizeof view.state);
    memcpy(view.verifier, verifier, sizeof view.verifier);
    memcpy(view.address, address, sizeof view.address);
    view.expires = (long long)time(NULL) + PENDING_SECONDS;
    pthread_mutex_unlock(&mutex);
    return 0;
}

int youtube_finish(const char *query, char *error, size_t max) {
    char state[64], code[1000], refused[80], verifier[64];
    if (!parameter(query, "state", state, sizeof state)) { snprintf(error, max, "no state in the address"); return -1; }
    pthread_mutex_lock(&mutex);
    int ours = view.expires > (long long)time(NULL) && *view.state && !strcmp(state, view.state);
    unsigned at = attempts;
    memcpy(verifier, view.verifier, sizeof verifier);
    if (ours) view.state[0] = 0; /* one use */
    pthread_mutex_unlock(&mutex);
    if (!ours) { snprintf(error, max, "this link request is unknown or has expired: start again in the panel"); return -1; }
    if (!parameter(query, "code", code, sizeof code)) {
        if (!parameter(query, "error", refused, sizeof refused)) strcpy(refused, "no code");
        snprintf(error, max, "Google: %s", refused);
        return -1;
    }
    struct account a = snapshot(NULL);
    char form[4000] = "", back[80], *answer = malloc(ANSWER_MAX);
    if (!answer) { snprintf(error, max, "out of memory"); return -1; }
    redirect_uri(back, sizeof back);
    field(form, sizeof form, "client_id", a.client_id);
    field(form, sizeof form, "client_secret", a.client_secret);
    field(form, sizeof form, "code", code);
    field(form, sizeof form, "code_verifier", verifier);
    field(form, sizeof form, "grant_type", "authorization_code");
    field(form, sizeof form, "redirect_uri", back);
    int status = post_form(TOKEN, form, answer, NULL, error, max), result = -1;
    if (status == 200) result = adopt(answer, at, NULL, error, max);
    else if (status >= 0) reason(answer, status, error, max);
    if (result) {
        pthread_mutex_lock(&mutex);
        snprintf(view.error, sizeof view.error, "%s", error);
        pthread_mutex_unlock(&mutex);
    }
    free(answer);
    return result;
}

int youtube_unlink(char *why, size_t max) {
    youtube_cancel();
    struct account a = snapshot(NULL);
    pthread_mutex_lock(&mutex);
    epoch++;
    account.refresh[0] = account.access[0] = account.channel[0] = account.stream[0] = account.stream_type[0] = 0;
    account.expires = 0;
    store_locked();
    pthread_mutex_unlock(&mutex);
    char form[2000] = "", *answer = malloc(ANSWER_MAX), error[300];
    if (answer && *a.refresh) {
        field(form, sizeof form, "token", a.refresh);
        if (post_form(REVOKE, form, answer, NULL, error, sizeof error) != 200)
            log_line("Google did not confirm the revocation: remove access at myaccount.google.com/permissions");
    }
    free(answer);
    return saved(why, max);
}

/* ---------- broadcasts ---------- */
static int identifier(const char *s) { /* safe to put into a query */
    if (!*s) return 0;
    for (; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || strchr("-_.", *s)))
            return 0;
    return 1;
}

/* What a stream is declared as. The capture is 59.94 fps; 60fps exists from 720p up. */
static const char *resolution_name(int height) {
    return height >= 2160 ? "2160p" : height >= 1440 ? "1440p" : height >= 1080 || height <= 0 ? "1080p" : "720p";
}

static void remember(unsigned at, const char *id, const char *type) {
    pthread_mutex_lock(&mutex);
    if (at == epoch && (strcmp(account.stream, id) || strcmp(account.stream_type, type))) {
        snprintf(account.stream, sizeof account.stream, "%s", id);
        snprintf(account.stream_type, sizeof account.stream_type, "%s", type);
        store_locked();
    }
    pthread_mutex_unlock(&mutex);
}

/* A member of the stream resource at root ("" or "items.N."); "" when it is not there. */
static void stream_member(const char *answer, const char *root, const char *name, char *out, size_t max) {
    char path[80];
    snprintf(path, sizeof path, "%s%s", root, name);
    if (json_path(answer, path, out, max) != 1) out[0] = 0;
}

/* Whether the stream at root takes this DASH upload: its address is then in ingest. The
 * address is complete as YouTube gives it (…/dash_upload?cid=<streamName>&copy=0&file=);
 * segment names are appended to it. */
static int usable(const char *answer, const char *root, const char *resolution, char *ingest, size_t ingest_max) {
    char type[12], declared[12], rate[12];
    stream_member(answer, root, "cdn.ingestionType", type, sizeof type);
    stream_member(answer, root, "cdn.resolution", declared, sizeof declared);
    stream_member(answer, root, "cdn.frameRate", rate, sizeof rate);
    stream_member(answer, root, "cdn.ingestionInfo.ingestionAddress", ingest, ingest_max);
    return !strcmp(type, "dash") && *ingest && (!*declared || !strcmp(declared, "variable") || !strcmp(declared, resolution)) &&
           (!*rate || !strcmp(rate, "variable") || !strcmp(rate, "60fps"));
}

/* Looks among the account's reusable streams. 1 found, 0 none, -1 failure. */
static int find_stream(char *answer, const atomic_int *cancel, const char *resolution, char *stream, size_t stream_max,
                       char *ingest, size_t ingest_max, char *error, size_t max) {
    char page[200] = "";
    for (int pages = 0; pages < 4; pages++) {
        char rest[400] = "liveStreams?part=cdn&mine=true&maxResults=25";
        if (*page) field(rest, sizeof rest, "pageToken", page);
        if (api("GET", rest, NULL, answer, cancel, error, max) != 200) return -1;
        for (int i = 0; i < 25; i++) {
            char root[24];
            snprintf(root, sizeof root, "items.%d.", i);
            stream_member(answer, root, "id", stream, stream_max);
            if (!*stream) break;
            if (identifier(stream) && usable(answer, root, resolution, ingest, ingest_max)) return 1;
        }
        if (json_path(answer, "nextPageToken", page, sizeof page) != 1) break;
    }
    return 0;
}

/* The stream resource carries the ingestion address. The saved stream is used while it is
 * a DASH one that fits; else another of the account's; else one is made. fresh: make one. */
static int ingestion(char *answer, const atomic_int *cancel, int height, int fresh, char *stream, size_t stream_max,
                     char *ingest, size_t ingest_max, char *error, size_t max) {
    unsigned at;
    struct account a = snapshot(&at);
    const char *resolution = resolution_name(height);
    char rest[200], type[12] = "", body[300];
    if (!fresh) {
        if (identifier(a.stream)) {
            snprintf(rest, sizeof rest, "liveStreams?part=cdn&id=%s", a.stream);
            if (api("GET", rest, NULL, answer, cancel, error, max) != 200) return -1;
            stream_member(answer, "items.0.", "cdn.ingestionType", type, sizeof type);
            if (usable(answer, "items.0.", resolution, ingest, ingest_max)) {
                remember(at, a.stream, type);
                snprintf(stream, stream_max, "%s", a.stream);
                return 0;
            }
            if (!*type) log_line("the saved stream is gone from YouTube: looking for another");
            else log_line("the saved %s stream does not fit DASH %s: looking for another", type, resolution);
        }
        int found = find_stream(answer, cancel, resolution, stream, stream_max, ingest, ingest_max, error, max);
        if (found < 0) return -1;
        if (found) {
            log_line("using a DASH stream of the account");
            remember(at, stream, "dash");
            return 0;
        }
    }
    snprintf(body, sizeof body,
             "{\"snippet\":{\"title\":\"PS5 DASH %s60\"},"
             "\"cdn\":{\"ingestionType\":\"dash\",\"resolution\":\"%s\",\"frameRate\":\"60fps\"},"
             "\"contentDetails\":{\"isReusable\":true}}",
             resolution, resolution);
    if (api("POST", "liveStreams?part=snippet,cdn,contentDetails", body, answer, cancel, error, max) != 200) return -1;
    stream_member(answer, "", "id", stream, stream_max);
    stream_member(answer, "", "cdn.ingestionInfo.ingestionAddress", ingest, ingest_max);
    if (!identifier(stream) || !*ingest) {
        snprintf(error, max, "YouTube returned a stream without an ingestion address");
        return -1;
    }
    log_line("DASH stream created (%s60)", resolution);
    remember(at, stream, "dash");
    return 0;
}

int youtube_stream_check(char *error, size_t max) {
    unsigned at;
    struct account a = snapshot(&at);
    if (!*a.refresh) { snprintf(error, max, "YouTube is not linked"); return -1; }
    if (!identifier(a.stream)) return 0;
    char *answer = malloc(ANSWER_MAX), rest[200], type[12] = "";
    if (!answer) { snprintf(error, max, "out of memory"); return -1; }
    snprintf(rest, sizeof rest, "liveStreams?part=cdn&id=%s", a.stream);
    int result = api("GET", rest, NULL, answer, NULL, error, max) == 200 ? 0 : -1;
    if (!result) {
        stream_member(answer, "items.0.", "cdn.ingestionType", type, sizeof type);
        remember(at, *type ? a.stream : "", type); /* no type: YouTube no longer has it */
    }
    free(answer);
    return result;
}

int youtube_stream_new(char *error, size_t max) {
    if (!youtube_linked()) { snprintf(error, max, "YouTube is not linked"); return -1; }
    char *answer = malloc(ANSWER_MAX), stream[80], ingest[URL_MAX];
    if (!answer) { snprintf(error, max, "out of memory"); return -1; }
    int result = ingestion(answer, NULL, 1080, 1, stream, sizeof stream, ingest, sizeof ingest, error, max);
    free(answer);
    return result ? -1 : saved(error, max);
}

int youtube_go_live(const char *title, const char *description, const char *privacy, int kids, int height,
                    const atomic_int *cancel, struct youtube_live *out, char *error, size_t max) {
    memset(out, 0, sizeof *out);
    if (refresh_access(cancel, error, max)) return -1; /* a full hour from here on */
    char *answer = malloc(ANSWER_MAX), stream[80], escaped[700], told[DESCRIPTION_MAX * 2], body[sizeof told + 1400],
         rest[300], when[32], id[64];
    struct dash_url parsed;
    int result = -1;
    if (!answer) { snprintf(error, max, "out of memory"); return -1; }
    if (ingestion(answer, cancel, height, 0, stream, sizeof stream, out->ingest, sizeof out->ingest, error, max)) goto out;
    if (dash_url_parse(out->ingest, &parsed)) {
        snprintf(error, max, "YouTube returned an ingestion address of an unexpected form");
        goto out;
    }
    time_t now = time(NULL);
    struct tm parts;
    if (!gmtime_r(&now, &parts) || !strftime(when, sizeof when, "%Y-%m-%dT%H:%M:%SZ", &parts)) goto out;
    json_escape(escaped, sizeof escaped, title);
    json_escape(told, sizeof told, description);
    snprintf(body, sizeof body,
             "{\"snippet\":{\"title\":\"%s\",\"description\":\"%s\",\"scheduledStartTime\":\"%s\"},"
             "\"status\":{\"privacyStatus\":\"%s\",\"selfDeclaredMadeForKids\":%s},"
             "\"contentDetails\":{\"enableAutoStart\":true,\"enableAutoStop\":false,"
             "\"monitorStream\":{\"enableMonitorStream\":false}}}",
             escaped, told, when, privacy, kids ? "true" : "false");
    if (api("POST", "liveBroadcasts?part=snippet,status,contentDetails", body, answer, cancel, error, max) != 200)
        goto out;
    if (json_path(answer, "id", id, sizeof id) != 1 || !identifier(id)) {
        snprintf(error, max, "YouTube returned a broadcast without an id");
        goto out;
    }
    snprintf(rest, sizeof rest, "liveBroadcasts/bind?id=%s&streamId=%s&part=id,contentDetails", id, stream);
    if (api("POST", rest, NULL, answer, cancel, error, max) != 200) {
        log_line("broadcast %s was created but not bound: delete it in YouTube Studio", id);
        goto out;
    }
    snprintf(out->broadcast, sizeof out->broadcast, "%s", id);
    pthread_mutex_lock(&mutex);
    snprintf(view.broadcast, sizeof view.broadcast, "%s", id);
    pthread_mutex_unlock(&mutex);
    result = 0;
out:
    free(answer);
    return result;
}

void youtube_complete(const char *broadcast) {
    char *answer = malloc(ANSWER_MAX), rest[200], error[300] = "", why[80] = "";
    if (answer) {
        snprintf(rest, sizeof rest, "liveBroadcasts/transition?broadcastStatus=complete&id=%s&part=status", broadcast);
        int status = api("POST", rest, NULL, answer, NULL, error, sizeof error);
        if (status > 0) (void)json_path(answer, "error.errors.0.reason", why, sizeof why);
        if (status == 200 || !strcmp(why, "redundantTransition")) log_line("broadcast %s completed", broadcast);
        else if (!strcmp(why, "invalidTransition"))
            log_line("broadcast %s never went live: it is left in YouTube Studio", broadcast);
        else log_line("broadcast %s not completed, end it in YouTube Studio: %s", broadcast, error);
    }
    free(answer);
    pthread_mutex_lock(&mutex);
    view.broadcast[0] = 0;
    pthread_mutex_unlock(&mutex);
}

/* ---------- import ---------- */
/* A string member under root; 1 found, 0 absent or empty, -1 unusable. */
static int imported(const char *json, const char *root, const char *name, char *out, size_t max) {
    char path[48];
    snprintf(path, sizeof path, "%s%s", root, name);
    int found = json_path(json, path, out, max);
    if (found != 1) out[0] = 0;
    return found == 1 && !*out ? 0 : found;
}

int youtube_import(const char *json, struct youtube_import *out, char *error, size_t max) {
    static const char *const roots[] = {"installed.", "web.", ""};
    static const char *const kinds[] = {"installed", "web", "saved"};
    struct account a;
    char number[24];
    memset(out, 0, sizeof *out);
    int r = 0;
    for (; r < 3; r++) {
        memset(&a, 0, sizeof a);
        if (imported(json, roots[r], "client_id", a.client_id, sizeof a.client_id) == 1 &&
            imported(json, roots[r], "client_secret", a.client_secret, sizeof a.client_secret) == 1)
            break;
    }
    if (r == 3 || !printable(a.client_id) || !printable(a.client_secret)) {
        snprintf(error, max, "no client_id and client_secret in this file: download the JSON of an OAuth client "
                             "from Google Cloud");
        return -1;
    }
    snprintf(out->kind, sizeof out->kind, "%s", kinds[r]);
    /* Tokens sit beside the client in a saved youtube_auth.json, or at the top. */
    const char *at = roots[r];
    if (imported(json, at, "refresh_token", a.refresh, sizeof a.refresh) == 0) at = "";
    int has_refresh = imported(json, at, "refresh_token", a.refresh, sizeof a.refresh);
    int has_access = imported(json, at, "access_token", a.access, sizeof a.access);
    if (has_refresh < 0 && strstr(json, "\"refresh_token\"")) {
        snprintf(error, max, "the refresh_token in this file cannot be read");
        return -1;
    }
    if (has_refresh != 1 || !printable(a.refresh)) {
        take_client(a.client_id, a.client_secret);
        if (has_access == 1)
            snprintf(out->warning, sizeof out->warning, "an access_token without a refresh_token cannot restore a link");
        out->linked = youtube_linked();
        return saved(error, max);
    }
    if (has_access != 1 || !printable(a.access)) a.access[0] = 0;
    (void)imported(json, at, "channel", a.channel, sizeof a.channel);
    if (imported(json, at, "stream_id", a.stream, sizeof a.stream) != 1 || !identifier(a.stream)) a.stream[0] = 0;
    if (!*a.stream || imported(json, at, "stream_type", a.stream_type, sizeof a.stream_type) != 1) a.stream_type[0] = 0;
    if (imported(json, at, "expires_at", number, sizeof number) == 1) a.expires = atoll(number);

    youtube_cancel();
    pthread_mutex_lock(&mutex);
    unsigned now = ++epoch;
    account = a;
    view.error[0] = 0;
    store_locked();
    pthread_mutex_unlock(&mutex);
    /* Does Google still honour it, and whose channel is it? */
    char why[300] = "", name[200] = "", *answer = malloc(ANSWER_MAX);
    if (!answer) snprintf(why, sizeof why, "out of memory");
    else if (!refresh_access(NULL, why, sizeof why) &&
             api("GET", "channels?part=snippet&mine=true", NULL, answer, NULL, why, sizeof why) == 200) {
        if (json_path(answer, "items.0.snippet.title", name, sizeof name) == 1) why[0] = 0;
        else snprintf(why, sizeof why, "this Google account has no YouTube channel");
    }
    free(answer);
    pthread_mutex_lock(&mutex);
    if (now == epoch && *name) {
        snprintf(account.channel, sizeof account.channel, "%s", name);
        store_locked();
    }
    out->linked = *account.refresh != 0;
    pthread_mutex_unlock(&mutex);
    if (!out->linked) {
        snprintf(error, max, "the client was saved, but %s", why);
        return -1;
    }
    if (*why) snprintf(out->warning, sizeof out->warning, "the tokens were saved but not checked: %s", why);
    log_line("YouTube account imported");
    return saved(error, max);
}
