// DeepSeek speech to text behind the `hex_asr_shim_*` C ABI (Linux).
// Replaces asr_shim.c there: this fork links no transcribe.cpp and ships no local model.
// `load` accepts only the virtual model HEX_CLOUD_MODEL. libcurl is opened at runtime.
#include "hex_host.h"
#include <ctype.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define HEX_CLOUD_MODEL  "deepseek-asr"
#define HEX_CLOUD_URL    "https://api.deepseek.com/v1/tools/asr"
#define HEX_CLOUD_RATE   16000u
#define HEX_CLOUD_MAX_MS 118000u  // DeepSeek refuses audio over 120 s.
#define HEX_CLOUD_MAX_RESPONSE (4u * 1024u * 1024u)
#define HEX_CLOUD_RETRY_MS 1500

typedef struct {
    atomic_bool abort_flag;
    char       *text;
    uint64_t    text_len;
    char        key_path[4096];
} HexCloud;

typedef void (*hex_asr_exit_fn)(void);

static pthread_mutex_t          g_err_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t          g_anchor_mu = PTHREAD_MUTEX_INITIALIZER;
static char                     g_last_err[512];
static atomic_uint_fast64_t     g_anchor_box = 0;
static atomic_bool              g_atexit_armed = false;
static _Atomic(hex_asr_exit_fn) g_shutdown_cb = NULL;

static void on_process_exit(void) {
    if (atomic_load_explicit(&g_anchor_box, memory_order_acquire) == 0) return;
    hex_asr_exit_fn cb = atomic_load_explicit(&g_shutdown_cb, memory_order_acquire);
    if (cb) cb();
}

void hex_asr_shim_anchor_lock(void) { pthread_mutex_lock(&g_anchor_mu); }
void hex_asr_shim_anchor_unlock(void) { pthread_mutex_unlock(&g_anchor_mu); }
uint64_t hex_asr_shim_anchor_get(void) { return atomic_load_explicit(&g_anchor_box, memory_order_acquire); }
void hex_asr_shim_anchor_set(uint64_t id) { atomic_store_explicit(&g_anchor_box, id, memory_order_release); }

void hex_asr_shim_arm_atexit(hex_asr_exit_fn cb) {
    bool expected = false;
    if (cb && atomic_compare_exchange_strong(&g_atexit_armed, &expected, true)) {
        atomic_store_explicit(&g_shutdown_cb, cb, memory_order_release);
        (void)atexit(on_process_exit);
    }
}

void hex_asr_shim_init_logging(uint64_t verbose) { (void)verbose; }

void hex_asr_shim_log(const uint8_t *bytes, size_t len) {
    if (bytes && len > 0) (void)fwrite(bytes, 1, len, stderr);
}

void hex_asr_shim_set_error(const uint8_t *msg, size_t len) {
    pthread_mutex_lock(&g_err_mu);
    uint64_t n = (msg && len > 0) ? hex_utf8_safe_prefix((const char *)msg, len, sizeof(g_last_err) - 1u) : 0u;
    if (n > 0) memcpy(g_last_err, msg, (size_t)n);
    g_last_err[n] = '\0';
    pthread_mutex_unlock(&g_err_mu);
}

uint64_t hex_asr_shim_last_error(uint8_t *out, size_t out_cap) {
    pthread_mutex_lock(&g_err_mu);
    uint64_t n = hex_utf8_safe_prefix(g_last_err, strlen(g_last_err), out_cap);
    if (out && n > 0) memcpy(out, g_last_err, (size_t)n);
    pthread_mutex_unlock(&g_err_mu);
    return n;
}

void hex_asr_shim_set_worker_qos(uint32_t qos) { (void)qos; }

void hex_asr_shim_buf_geometry(int32_t *out, size_t cap) {
    for (size_t i = 0; out && i < cap && i < 3u; i++) out[i] = i == 1u ? 640 : -1;
}

// ---- API key: the first line of the file beside the model name ----

static bool cloud_key(const HexCloud *s, char *out, size_t cap) {
    char buf[512] = "";
    int fd = open(s->key_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    ssize_t got = read(fd, buf, sizeof(buf) - 1u);
    (void)close(fd);
    if (got <= 0) return false;
    buf[got] = '\0';
    char *start = buf;
    while (isspace((unsigned char)*start)) start++;
    size_t len = 0;
    // Visible ASCII only, so a key can never add a second header line.
    while (start[len] > ' ' && start[len] < 127) len++;
    for (const char *rest = start + len; *rest; rest++) {
        if (!isspace((unsigned char)*rest)) return false;
    }
    if (len == 0 || len >= cap) return false;
    memcpy(out, start, len);
    out[len] = '\0';
    return true;
}

// ---- libcurl, opened once ----

typedef void CURL;
struct curl_slist;
typedef int64_t cloud_off_t;
enum {
    OPT_URL = 10002, OPT_POSTFIELDS = 10015, OPT_HTTPHEADER = 10023, OPT_WRITEDATA = 10001,
    OPT_XFERINFODATA = 10057, OPT_WRITEFUNCTION = 20011, OPT_XFERINFOFUNCTION = 20219,
    OPT_POSTFIELDSIZE_LARGE = 30120, OPT_NOPROGRESS = 43, OPT_NOSIGNAL = 99, OPT_CONNECTTIMEOUT = 78,
    OPT_TIMEOUT = 13, OPT_POST = 47, INFO_RESPONSE_CODE = 0x200002,
};
static struct {
    int    (*global_init)(long);
    CURL  *(*easy_init)(void);
    int    (*easy_setopt)(CURL *, int, ...);
    int    (*easy_perform)(CURL *);
    int    (*easy_getinfo)(CURL *, int, ...);
    void   (*easy_cleanup)(CURL *);
    struct curl_slist *(*slist_append)(struct curl_slist *, const char *);
    void   (*slist_free_all)(struct curl_slist *);
    bool   ready;
} g_curl;
static pthread_once_t g_curl_once = PTHREAD_ONCE_INIT;

static void curl_open(void) {
    void *lib = dlopen("libcurl.so.4", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return;
    // POSIX's way to turn dlsym's object pointer into a function pointer.
    *(void **)&g_curl.global_init = dlsym(lib, "curl_global_init");
    *(void **)&g_curl.easy_init = dlsym(lib, "curl_easy_init");
    *(void **)&g_curl.easy_setopt = dlsym(lib, "curl_easy_setopt");
    *(void **)&g_curl.easy_perform = dlsym(lib, "curl_easy_perform");
    *(void **)&g_curl.easy_getinfo = dlsym(lib, "curl_easy_getinfo");
    *(void **)&g_curl.easy_cleanup = dlsym(lib, "curl_easy_cleanup");
    *(void **)&g_curl.slist_append = dlsym(lib, "curl_slist_append");
    *(void **)&g_curl.slist_free_all = dlsym(lib, "curl_slist_free_all");
    g_curl.ready = g_curl.global_init && g_curl.easy_init && g_curl.easy_setopt && g_curl.easy_perform &&
                   g_curl.easy_getinfo && g_curl.easy_cleanup && g_curl.slist_append && g_curl.slist_free_all &&
                   g_curl.global_init(3L) == 0;
}

typedef struct { char *data; size_t len; } CloudBody;

static size_t on_body(char *data, size_t size, size_t count, void *user) {
    CloudBody *b = (CloudBody *)user;
    size_t n = size * count;
    if (n > HEX_CLOUD_MAX_RESPONSE - b->len) return 0;
    char *grown = (char *)realloc(b->data, b->len + n + 1u);
    if (!grown) return 0;
    b->data = grown;
    memcpy(grown + b->len, data, n);
    b->len += n;
    grown[b->len] = '\0';
    return n;
}

static int on_progress(void *user, cloud_off_t a, cloud_off_t b, cloud_off_t c, cloud_off_t d) {
    (void)a; (void)b; (void)c; (void)d;
    return atomic_load_explicit(&((HexCloud *)user)->abort_flag, memory_order_acquire) ? 1 : 0;
}

// ---- Response JSON: the top-level "text" string ----

static const char *skip_string(const char *p) {
    for (p++; *p && *p != '"'; p++) {
        if (*p == '\\' && *++p == '\0') return NULL;
    }
    return *p == '"' ? p + 1 : NULL;
}

static int hex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0) return -1;
        v = v * 16 + d;
    }
    return v;
}

// Decodes the string literal at `p` (its opening quote); caller frees. Never longer than its source.
static char *json_string(const char *p) {
    const char *end = skip_string(p);
    char *out = end ? (char *)malloc((size_t)(end - p)) : NULL;
    if (!out) return NULL;
    size_t n = 0;
    for (p++; p < end - 1; p++) {
        if (*p != '\\') { out[n++] = *p; continue; }
        p++;
        if (*p != 'u') {
            static const char from[] = "nrtbf", to[] = "\n\r\t\b\f";
            const char *hit = strchr(from, *p);
            out[n++] = hit ? to[hit - from] : *p;
            continue;
        }
        int cp = hex4(p + 1);
        if (cp < 0) { free(out); return NULL; }
        p += 4;
        if (cp >= 0xD800 && cp < 0xDC00 && p[1] == '\\' && p[2] == 'u') {
            int low = hex4(p + 3);
            if (low >= 0xDC00 && low < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00); p += 6; }
        }
        if (cp == 0 || (cp >= 0xD800 && cp < 0xE000)) cp = 0xFFFD;
        if (cp < 0x80) out[n++] = (char)cp;
        else if (cp < 0x800) { out[n++] = (char)(0xC0 | cp >> 6); out[n++] = (char)(0x80 | (cp & 0x3F)); }
        else if (cp < 0x10000) {
            out[n++] = (char)(0xE0 | cp >> 12); out[n++] = (char)(0x80 | (cp >> 6 & 0x3F)); out[n++] = (char)(0x80 | (cp & 0x3F));
        } else {
            out[n++] = (char)(0xF0 | cp >> 18); out[n++] = (char)(0x80 | (cp >> 12 & 0x3F));
            out[n++] = (char)(0x80 | (cp >> 6 & 0x3F)); out[n++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    out[n] = '\0';
    return out;
}

static char *json_text(const char *p) {
    int depth = 0;
    while (p && *p) {
        if (*p == '"') {
            const char *after = skip_string(p);
            if (!after) return NULL;
            const char *v = after;
            while (isspace((unsigned char)*v)) v++;
            if (depth == 1 && *v == ':' && after - p == 6 && memcmp(p, "\"text\"", 6) == 0) {
                for (v++; isspace((unsigned char)*v); v++) {}
                return *v == '"' ? json_string(v) : NULL;
            }
            p = after;
            continue;
        }
        if (*p == '{' || *p == '[') depth++;
        if (*p == '}' || *p == ']') depth--;
        p++;
    }
    return NULL;
}

// ---- One request ----

static void put_le(uint8_t *p, uint32_t v, int bytes) {
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i));
}

#define BOUNDARY "hexCloudAsr7f3a91c05be2d846"
static const char PART_HEAD[] = "--" BOUNDARY "\r\nContent-Disposition: form-data; name=\"file\"; "
                                "filename=\"dictation.wav\"\r\nContent-Type: audio/wav\r\n\r\n";
static const char PART_TAIL[] = "\r\n--" BOUNDARY "--\r\n";

static uint8_t *multipart_wav(const float *pcm, size_t n, size_t *out_len) {
    const size_t head = sizeof(PART_HEAD) - 1u, tail = sizeof(PART_TAIL) - 1u, data = n * 2u;
    uint8_t *body = (uint8_t *)malloc(head + 44u + data + tail);
    if (!body) return NULL;
    memcpy(body, PART_HEAD, head);
    uint8_t *w = body + head;
    memcpy(w, "RIFF", 4); put_le(w + 4, (uint32_t)(36u + data), 4); memcpy(w + 8, "WAVEfmt ", 8);
    put_le(w + 16, 16, 4); put_le(w + 20, 1, 2); put_le(w + 22, 1, 2); put_le(w + 24, HEX_CLOUD_RATE, 4);
    put_le(w + 28, HEX_CLOUD_RATE * 2u, 4); put_le(w + 32, 2, 2); put_le(w + 34, 16, 2);
    memcpy(w + 36, "data", 4); put_le(w + 40, (uint32_t)data, 4);
    for (size_t i = 0; i < n; i++) {
        float s = pcm[i];
        s = s >= 1.0f ? 1.0f : s <= -1.0f ? -1.0f : s == s ? s : 0.0f;
        put_le(w + 44 + i * 2u, (uint32_t)(uint16_t)(int16_t)(s * 32767.0f), 2);
    }
    memcpy(w + 44 + data, PART_TAIL, tail);
    *out_len = head + 44u + data + tail;
    return body;
}

static const char *cloud_url(void) {
    // A test server on this computer; anything else would receive the key.
    const char *test = getenv("BLOOD_HEX_TEST_ASR_URL");
    return test && strncmp(test, "http://127.0.0.1:", 17) == 0 && !strchr(test, '@') ? test : HEX_CLOUD_URL;
}

// Waits before a retry; false when cancelled meanwhile.
static bool retry_wait(HexCloud *s) {
    for (int ms = 0; ms < HEX_CLOUD_RETRY_MS; ms += 50) {
        if (atomic_load_explicit(&s->abort_flag, memory_order_acquire)) return false;
        struct timespec ts = { 0, 50 * 1000000L };
        (void)nanosleep(&ts, NULL);
    }
    return true;
}

// Returns NULL and sets s->text, or the message to show. *aborted is set on cancel.
static const char *cloud_request(HexCloud *s, const float *pcm, size_t n, bool *aborted) {
    char key[256], auth[300];
    if (!cloud_key(s, key, sizeof(key))) return "Add your DeepSeek API key in Settings";
    pthread_once(&g_curl_once, curl_open);
    if (!g_curl.ready) return "libcurl.so.4 is missing; install libcurl";
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", key);
    size_t body_len = 0;
    uint8_t *body = multipart_wav(pcm, n, &body_len);
    struct curl_slist *h = g_curl.slist_append(NULL, auth);
    if (h) h = g_curl.slist_append(h, "Content-Type: multipart/form-data; boundary=" BOUNDARY);
    CURL *c = g_curl.easy_init();
    const char *err = "out of memory";
    if (body && h && c) {
        g_curl.easy_setopt(c, OPT_URL, cloud_url());
        g_curl.easy_setopt(c, OPT_HTTPHEADER, h);
        g_curl.easy_setopt(c, OPT_POST, 1L);
        g_curl.easy_setopt(c, OPT_POSTFIELDS, body);
        g_curl.easy_setopt(c, OPT_POSTFIELDSIZE_LARGE, (cloud_off_t)body_len);
        g_curl.easy_setopt(c, OPT_WRITEFUNCTION, on_body);
        g_curl.easy_setopt(c, OPT_XFERINFOFUNCTION, on_progress);
        g_curl.easy_setopt(c, OPT_XFERINFODATA, s);
        g_curl.easy_setopt(c, OPT_NOPROGRESS, 0L);
        g_curl.easy_setopt(c, OPT_NOSIGNAL, 1L);
        g_curl.easy_setopt(c, OPT_CONNECTTIMEOUT, 10L);
        g_curl.easy_setopt(c, OPT_TIMEOUT, 25L);
        for (int attempt = 0;; attempt++) {
            CloudBody reply = { NULL, 0 };
            long status = 0;
            g_curl.easy_setopt(c, OPT_WRITEDATA, &reply);
            int rc = g_curl.easy_perform(c);
            g_curl.easy_getinfo(c, INFO_RESPONSE_CODE, &status);
            *aborted = atomic_load_explicit(&s->abort_flag, memory_order_acquire);
            bool again = false;
            if (*aborted) err = "cancelled";
            else if (rc == 28) err = "DeepSeek took too long to answer";
            else if (rc != 0) err = "Could not reach DeepSeek; check your connection";
            else if (status == 401) err = "DeepSeek refused the API key";
            else if (status == 402) err = "Your DeepSeek balance is empty";
            else if (status == 429 || status == 503) { err = "DeepSeek is busy; try again"; again = attempt == 0; }
            else if (status != 200) err = "DeepSeek could not transcribe this recording";
            else {
                s->text = reply.data ? json_text(reply.data) : NULL;
                s->text_len = s->text ? strlen(s->text) : 0u;
                err = s->text ? NULL : "DeepSeek sent an unreadable answer";
            }
            free(reply.data);
            if (!again) break;
            if (!retry_wait(s)) { *aborted = true; break; }
        }
    }
    if (c) g_curl.easy_cleanup(c);
    if (h) g_curl.slist_free_all(h);
    free(body);
    explicit_bzero(key, sizeof(key));
    explicit_bzero(auth, sizeof(auth));
    return err;
}

// ---- Engine ABI ----

static uint64_t put_err(uint8_t *out, size_t cap, const char *msg) {
    uint64_t n = hex_utf8_safe_prefix(msg, strlen(msg), cap);
    if (out && n > 0) memcpy(out, msg, (size_t)n);
    return n;
}

static int64_t fail_meta(uint64_t *meta, size_t mcap, uint8_t *out, size_t ocap, const char *msg) {
    uint64_t n = put_err(out, ocap, msg);
    if (meta && mcap >= 1u) meta[0] = n;
    return -1;
}

uint64_t hex_asr_shim_load(const uint8_t *path, size_t path_len, uint64_t use_gpu, uint64_t n_threads,
                           uint64_t *out_caps, size_t caps_cap, uint8_t *out_err, size_t err_cap) {
    (void)use_gpu; (void)n_threads;
    const size_t want = sizeof(HEX_CLOUD_MODEL) - 1u;
    const char *err = "This build has no local speech models; it transcribes with DeepSeek";
    if (path && path_len >= want && path_len < 4090u && memcmp(path + path_len - want, HEX_CLOUD_MODEL, want) == 0) {
        HexCloud *s = (HexCloud *)calloc(1, sizeof(*s));
        if (s) {
            atomic_init(&s->abort_flag, false);
            memcpy(s->key_path, path, path_len);
            memcpy(s->key_path + path_len, ".key", 5);
            for (size_t i = 0; out_caps && i < caps_cap; i++) out_caps[i] = 0;
            if (out_caps && caps_cap >= 3u) { out_caps[1] = 1u; out_caps[2] = HEX_CLOUD_MAX_MS; }
            hex_asr_shim_set_error(NULL, 0);
            return (uint64_t)(uintptr_t)s;
        }
        err = "out of memory";
    }
    hex_asr_shim_set_error((const uint8_t *)err, strlen(err));
    uint64_t n = put_err(out_err, err_cap, err);
    if (out_caps && caps_cap >= 1u) out_caps[0] = n;
    return 0;
}

void hex_asr_shim_free(uint64_t handle) {
    HexCloud *s = (HexCloud *)(uintptr_t)handle;
    if (!s) return;
    free(s->text);
    free(s);
}

void hex_asr_shim_set_abort(uint64_t handle, uint64_t aborted) {
    HexCloud *s = (HexCloud *)(uintptr_t)handle;
    if (s) atomic_store_explicit(&s->abort_flag, aborted != 0, memory_order_release);
}

uint64_t hex_asr_shim_copy_text(uint64_t handle, uint8_t *out, size_t out_cap) {
    HexCloud *s = (HexCloud *)(uintptr_t)handle;
    if (!s || !s->text || !out) return 0;
    uint64_t n = s->text_len < out_cap ? s->text_len : out_cap;
    memcpy(out, s->text, (size_t)n);
    return n;
}

int64_t hex_asr_shim_transcribe(
    uint64_t handle, const float *pcm, size_t n_samples,
    const uint8_t *lang, size_t lang_len, uint32_t timed, uint32_t vocab_mode,
    const uint8_t *vb, size_t n_vb, const int32_t *to, size_t n_to,
    const int32_t *so, size_t n_so, const int32_t *st_idx, size_t n_st,
    const int32_t *ctx, size_t n_ctx,
    uint64_t *out_meta, size_t meta_cap, uint8_t *out, size_t out_cap
) {
    // DeepSeek takes the audio alone: no language, vocabulary or timestamps.
    (void)lang; (void)lang_len; (void)timed; (void)vocab_mode; (void)vb; (void)n_vb; (void)to; (void)n_to;
    (void)so; (void)n_so; (void)st_idx; (void)n_st; (void)ctx; (void)n_ctx;
    HexCloud *s = (HexCloud *)(uintptr_t)handle;
    if (!s || !pcm || n_samples == 0) return fail_meta(out_meta, meta_cap, out, out_cap, "invalid transcribe arguments");
    free(s->text);
    s->text = NULL;
    s->text_len = 0;
    if (n_samples > (size_t)HEX_CLOUD_MAX_MS * HEX_CLOUD_RATE / 1000u)
        return fail_meta(out_meta, meta_cap, out, out_cap, "DeepSeek takes at most 2 minutes at a time");
    bool aborted = false;
    const char *err = cloud_request(s, pcm, n_samples, &aborted);
    if (aborted) return -2;
    if (err) return fail_meta(out_meta, meta_cap, out, out_cap, err);
    if (out && s->text_len <= out_cap) memcpy(out, s->text, (size_t)s->text_len);
    return (int64_t)s->text_len;
}

void hex_asr_shim_timing_counts(uint64_t handle, int32_t *out, size_t cap) {
    (void)handle;
    for (size_t i = 0; out && i < cap && i < 3u; i++) out[i] = 0;
}

int64_t hex_asr_shim_timing_row(uint64_t handle, uint32_t is_word, int32_t idx,
                                int64_t *out_ms, size_t ms_cap, uint8_t *out, size_t out_cap) {
    (void)handle; (void)is_word; (void)idx; (void)out_ms; (void)ms_cap; (void)out; (void)out_cap;
    return -1;
}

int64_t hex_asr_shim_stream_begin(
    uint64_t handle, const uint8_t *lang, size_t lang_len, uint32_t vocab_mode,
    const uint8_t *vb, size_t n_vb, const int32_t *to, size_t n_to,
    const int32_t *so, size_t n_so, const int32_t *st_idx, size_t n_st,
    const int32_t *ctx, size_t n_ctx,
    uint32_t policy, int32_t p0, int32_t p1, int32_t p2,
    uint8_t *out_err, size_t err_cap
) {
    (void)handle; (void)lang; (void)lang_len; (void)vocab_mode; (void)vb; (void)n_vb; (void)to; (void)n_to;
    (void)so; (void)n_so; (void)st_idx; (void)n_st; (void)ctx; (void)n_ctx; (void)policy; (void)p0; (void)p1; (void)p2;
    return -(int64_t)(put_err(out_err, err_cap, "DeepSeek has no live words") + 1u);
}

int64_t hex_asr_shim_stream_feed(uint64_t handle, const float *pcm, size_t n_samples,
                                 uint64_t *out_meta, size_t meta_cap, uint8_t *out, size_t out_cap) {
    (void)handle; (void)pcm; (void)n_samples;
    return fail_meta(out_meta, meta_cap, out, out_cap, "DeepSeek has no live words");
}

int64_t hex_asr_shim_stream_finish(uint64_t handle, uint64_t *out_meta, size_t meta_cap, uint8_t *out, size_t out_cap) {
    (void)handle;
    return fail_meta(out_meta, meta_cap, out, out_cap, "DeepSeek has no live words");
}

void hex_asr_shim_stream_reset(uint64_t handle) { (void)handle; }
uint64_t hex_asr_shim_stream_is_active(uint64_t handle) { (void)handle; return 0; }
