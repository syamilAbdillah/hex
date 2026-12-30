// DeepSeek engine test: runs cloud_asr_linux.c against a scripted HTTP server on 127.0.0.1.
#undef NDEBUG
#include <arpa/inet.h>
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

uint64_t hex_asr_shim_load(const uint8_t *path, size_t path_len, uint64_t use_gpu, uint64_t n_threads,
                           uint64_t *out_caps, size_t caps_cap, uint8_t *out_err, size_t err_cap);
void     hex_asr_shim_free(uint64_t handle);
void     hex_asr_shim_set_abort(uint64_t handle, uint64_t aborted);
uint64_t hex_asr_shim_copy_text(uint64_t handle, uint8_t *out, size_t out_cap);
int64_t  hex_asr_shim_transcribe(uint64_t handle, const float *pcm, size_t n_samples, const uint8_t *lang, size_t lang_len,
                                 uint32_t timed, uint32_t vocab_mode, const uint8_t *vb, size_t n_vb, const int32_t *to, size_t n_to,
                                 const int32_t *so, size_t n_so, const int32_t *st_idx, size_t n_st, const int32_t *ctx, size_t n_ctx,
                                 uint64_t *out_meta, size_t meta_cap, uint8_t *out, size_t out_cap);

#define KEY "sk-test-0123456789abcdef"
#define SAMPLES 1600u

static int         g_listen = -1;
static const char *g_replies[4];
static atomic_int  g_requests = 0;
static uint8_t     g_request[65536];
static size_t      g_request_len = 0;

static void *serve(void *arg) {
    (void)arg;
    for (;;) {
        int fd = accept(g_listen, NULL, NULL);
        if (fd < 0) return NULL;
        size_t n = 0, want = 0;
        while (want == 0 || n < want) {
            ssize_t got = recv(fd, g_request + n, sizeof(g_request) - 1u - n, 0);
            if (got <= 0) break;
            n += (size_t)got;
            g_request[n] = 0;
            char *end = strstr((char *)g_request, "\r\n\r\n");
            char *len = strcasestr((char *)g_request, "content-length:");
            if (end && len && want == 0) want = (size_t)(end + 4 - (char *)g_request) + strtoul(len + 15, NULL, 10);
            if (strcasestr((char *)g_request, "expect: 100-continue") && end && n == (size_t)(end + 4 - (char *)g_request))
                (void)!write(fd, "HTTP/1.1 100 Continue\r\n\r\n", 25);
        }
        g_request_len = n;
        int i = atomic_fetch_add(&g_requests, 1);
        const char *reply = i < 4 ? g_replies[i] : NULL;
        if (reply) (void)!write(fd, reply, strlen(reply));
        else sleep(20);  // Never answers: only a cancel gets the caller out.
        close(fd);
    }
}

static void script(const char *a, const char *b) {
    atomic_store(&g_requests, 0);
    memset(g_replies, 0, sizeof(g_replies));
    g_replies[0] = a;
    g_replies[1] = b;
}

static float    g_pcm[SAMPLES];
static uint8_t  g_out[4096];
static uint64_t g_meta[4];

static int64_t run(uint64_t h, size_t n) {
    memset(g_out, 0, sizeof(g_out));
    memset(g_meta, 0, sizeof(g_meta));
    return hex_asr_shim_transcribe(h, g_pcm, n, NULL, 0, 0, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, g_meta, 4, g_out, sizeof(g_out));
}

static void fails_with(uint64_t h, const char *status, const char *words) {
    char reply[256];
    snprintf(reply, sizeof(reply), "HTTP/1.1 %s\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}", status);
    script(reply, reply);
    assert(run(h, SAMPLES) == -1);
    assert(g_meta[0] == strlen((char *)g_out) && strstr((char *)g_out, words));
}

static void *cancel_soon(void *h) {
    struct timespec ts = { 0, 300000000L };
    nanosleep(&ts, NULL);
    hex_asr_shim_set_abort((uint64_t)(uintptr_t)h, 1);
    return NULL;
}

#define OK(body) "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n" body

int main(void) {
    char dir[] = "/tmp/hex-cloud-asr-XXXXXX", path[128], key_path[160], url[64];
    assert(mkdtemp(dir));
    snprintf(path, sizeof(path), "%s/deepseek-asr", dir);
    snprintf(key_path, sizeof(key_path), "%s.key", path);
    g_listen = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in at = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t at_len = sizeof(at);
    assert(bind(g_listen, (struct sockaddr *)&at, at_len) == 0 && listen(g_listen, 4) == 0);
    assert(getsockname(g_listen, (struct sockaddr *)&at, &at_len) == 0);
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/asr", ntohs(at.sin_port));
    setenv("BLOOD_HEX_TEST_ASR_URL", url, 1);
    setenv("no_proxy", "127.0.0.1", 1);
    pthread_t server;
    assert(pthread_create(&server, NULL, serve, NULL) == 0);

    uint64_t caps[7] = { 9, 9, 9, 9, 9, 9, 9 };
    uint8_t err[128] = { 0 };
    assert(hex_asr_shim_load((const uint8_t *)"/x/parakeet.gguf", 16, 1, 0, caps, 7, err, sizeof(err)) == 0 && caps[0] > 0);
    uint64_t h = hex_asr_shim_load((const uint8_t *)path, strlen(path), 1, 0, caps, 7, err, sizeof(err));
    assert(h != 0 && caps[0] == 0 && caps[1] == 1 && caps[2] == 118000 && caps[4] == 0 && caps[6] == 0);

    // Without a key nothing is sent.
    script(OK("{}"), NULL);
    assert(run(h, SAMPLES) == -1 && strstr((char *)g_out, "API key") && atomic_load(&g_requests) == 0);
    FILE *f = fopen(key_path, "w");
    assert(f && fputs(KEY "\n", f) >= 0 && fclose(f) == 0);

    g_pcm[0] = 1.0f; g_pcm[1] = -2.0f; g_pcm[2] = 0.5f;
    script(OK("{\"request_id\":\"\\\"text\\\":\",\"meta\":{\"text\":\"no\"},\"text\":\"Halo \\\"dunia\\\" \\u00e9 \\ud83d\\ude00\\n\",\"duration_ms\":100}"), NULL);
    const char *want = "Halo \"dunia\" \xC3\xA9 \xF0\x9F\x98\x80\n";
    assert(run(h, SAMPLES) == (int64_t)strlen(want) && strcmp((char *)g_out, want) == 0);
    uint8_t again[64] = { 0 };
    assert(hex_asr_shim_copy_text(h, again, sizeof(again)) == strlen(want) && strcmp((char *)again, want) == 0);
    assert(strncmp((char *)g_request, "POST /asr ", 10) == 0);
    assert(strstr((char *)g_request, "Authorization: Bearer " KEY "\r\n"));
    assert(strstr((char *)g_request, "name=\"file\"; filename=\"dictation.wav\""));
    uint8_t *wav = memmem(g_request, g_request_len, "RIFF", 4);
    assert(wav && memcmp(wav + 8, "WAVEfmt ", 8) == 0 && wav[22] == 1 && wav[24] == 0x80 && wav[25] == 0x3E && wav[34] == 16);
    assert((wav[40] | wav[41] << 8) == (int)SAMPLES * 2);
    int16_t pcm[3];
    memcpy(pcm, wav + 44, sizeof(pcm));
    assert(pcm[0] == 32767 && pcm[1] == -32767 && pcm[2] == 16383);
    assert(memcmp(wav + 44 + SAMPLES * 2u, "\r\n--hexCloudAsr", 15) == 0);

    script(OK("{\"text\":\"\"}"), NULL);
    assert(run(h, SAMPLES) == 0);
    fails_with(h, "401 Unauthorized", "refused the API key");
    assert(atomic_load(&g_requests) == 1);
    fails_with(h, "402 Payment Required", "balance is empty");
    fails_with(h, "500 Oops", "could not transcribe");
    fails_with(h, "429 Too Many Requests", "busy");
    assert(atomic_load(&g_requests) == 2);
    script("HTTP/1.1 503 Busy\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", OK("{\"text\":\"ok\"}"));
    assert(run(h, SAMPLES) == 2 && strcmp((char *)g_out, "ok") == 0);
    script(OK("not json"), NULL);
    assert(run(h, SAMPLES) == -1 && strstr((char *)g_out, "unreadable"));
    script(OK("{\"text\":\"\\ud83d"), NULL);
    assert(run(h, SAMPLES) == -1);
    assert(run(h, 0) == -1);

    // Over two minutes is refused before anything is sent.
    script(OK("{}"), NULL);
    assert(run(h, 16000u * 121u) == -1 && atomic_load(&g_requests) == 0);

    // Cancelling gets out of a request that never answers.
    script(NULL, NULL);
    pthread_t cancel;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    assert(pthread_create(&cancel, NULL, cancel_soon, (void *)(uintptr_t)h) == 0);
    assert(run(h, SAMPLES) == -2);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    assert(t1.tv_sec - t0.tv_sec < 5);
    pthread_join(cancel, NULL);
    hex_asr_shim_set_abort(h, 0);

    setenv("BLOOD_HEX_TEST_ASR_URL", "http://127.0.0.1:1/asr", 1);
    assert(run(h, SAMPLES) == -1 && strstr((char *)g_out, "reach DeepSeek"));
    hex_asr_shim_free(h);
    unlink(key_path);
    rmdir(dir);
    puts("test_cloud_asr_linux: ok");
    return 0;
}
