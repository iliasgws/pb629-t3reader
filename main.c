/*
 * T3 Code reader - a native InkView client for the PocketBook Verse (PB629).
 *
 * Step one: pairing and authentication.
 *
 * The app reads a T3 Code pairing link, exchanges the one-time credential for
 * an access token, and checks the session against the server. The exchange
 * follows the T3 Code client protocol:
 *
 *   POST <base>/oauth/token
 *     grant_type=urn:ietf:params:oauth:grant-type:token-exchange
 *     subject_token=<credential>
 *     subject_token_type=urn:t3:params:oauth:token-type:environment-bootstrap
 *     requested_token_type=urn:ietf:params:oauth:token-type:access_token
 *
 *   GET <base>/api/auth/session
 *     Authorization: Bearer <access_token>
 *
 * This uses plain bearer auth over the local network. T3 Connect sign-in needs
 * a browser-based Clerk session, which this device cannot run.
 */

#include <arpa/inet.h>
#include <ctype.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <curl/curl.h>

#include "inkview.h"
#define JSMN_PARENT_LINKS
#include "jsmn.h"
#include "icon_png.h"
#include "icons_png.h"

#define APP_NAME "t3reader"
#define APP_DIR "/mnt/ext1/applications/" APP_NAME
#define CONFIG APP_DIR "/config.json"
#define CA_BUNDLE "/etc/ssl/certs/ca-certificates.crt"
#define SETUP_PORT 8099

#define MAX_BODY 32768
#define MAX_TOKENS 1024

#define GRANT_TYPE "urn:ietf:params:oauth:grant-type:token-exchange"
#define BOOTSTRAP_TYPE "urn:t3:params:oauth:token-type:environment-bootstrap"
#define ACCESS_TYPE "urn:ietf:params:oauth:token-type:access_token"

/* Public T3 Connect settings, read from the T3 Code bundle. */
#define CLERK_DEVICE_URL "https://clerk.t3.codes/oauth/device_authorization"
#define CLERK_TOKEN_URL "https://clerk.t3.codes/oauth/token"
#define CLERK_CLIENT_ID "hzxSgY2cH10sDU2r"

typedef enum {
    ST_UNPAIRED = 0,
    ST_READY,
    ST_BUSY,
    ST_CONNECTED,
    ST_DEVICE,
    ST_SIGNED_IN,
    ST_RELAY,
    ST_SETTINGS,
    ST_PROJECTS,
    ST_ERROR
} status_t;

typedef struct {
    char base[256];
    char credential[1024];
    char token[1024];
    char clerk_token[4096];
    char gate_name[64];
    char gate_value[256];
    char user_code[32];
    char verify_uri[128];
    char label[128];
    char version[64];
    char environment_id[64];
    int expires_in;
    int threads_loaded;
    status_t status;
    char message[768];
} app_t;

static app_t app;
static ifont *font_title;
static ifont *font_body;
static ifont *font_small;
static ifont *font_status;
static ibitmap *icon;
static int boot_checked;

/* Main screen data. */
#define MAX_THREADS 80
#define MAX_PROJECTS 80
typedef struct {
    char id[64];
    char project_id[64];
    char title[160];
    char project[96];
    char updated[32];
    char started[32];
    char machine[48];
    int settled;
    int snoozed;
    int working;
} thread_row;

static thread_row threads[MAX_THREADS];
static int thread_count;
static struct { char id[64]; char title[96]; } projects[MAX_PROJECTS];
static int project_count;
static int scroll_y;
static int content_height;
static int sec_open[4] = {1, 1, 0, 1};
static int sec_y[4];
static int drag_y = -1;
static char filter_project[64];
static char filter_label[96];
static char search_query[96];
static int card_y[MAX_THREADS];
static int card_thread[MAX_THREADS];
static int card_count;
static struct {
    int y;
    char id[64];
    char label[96];
} proj_rows[80];
static int proj_row_count;

enum {
    IC_SEARCH, IC_FOLDER, IC_PEN, IC_FUNNEL, IC_SETTINGS, IC_MONITOR,
    IC_ALARM, IC_CHECK, IC_CHEV_D, IC_CHEV_R, IC_UNDO, IC_ARROW_LEFT,
    IC_REFRESH, IC_CIRCLE_DASHED, IC_FOLDER_OPEN, IC_COUNT
};
static ibitmap *icon_bmps[IC_COUNT];

/* The setup page runs on a background thread and hands one link to the UI. */
static volatile int g_link_ready;
static char g_link[1600];

/* Device-code sign-in state, written by the poll thread. */
static volatile int g_device_state; /* 0 idle, 1 signed in, 2 failed */
static char g_device_token[4096];
static char g_device_error[256];

#define RELAY_URL "https://relay.t3.codes"
#define MAX_ENVS 6
static int relay_count;
static struct {
    char label[64];
    char base[192];
    char id[64];
} relay_envs[MAX_ENVS];

static void pairing_done(char *text);
static void redraw(void);
static void config_save(void);
static void set_error(const char *text, int code);

/* ------------------------------------------------------------------ */
/* Small helpers                                                      */
/* ------------------------------------------------------------------ */

static void copy_text(char *dst, size_t size, const char *src)
{
    if (!size)
        return;
    snprintf(dst, size, "%s", src ? src : "");
}

static size_t curl_write(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    char *buf = (char *)userdata;
    size_t used = strlen(buf);
    size_t room = MAX_BODY - used - 1;
    size_t n = size * nmemb;
    if (n > room)
        n = room;
    memcpy(buf + used, ptr, n);
    buf[used + n] = 0;
    return size * nmemb;
}

static int url_encode(const char *in, char *out, size_t size)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p; p++) {
        int safe = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                   (*p >= '0' && *p <= '9') || *p == '-' || *p == '.' ||
                   *p == '_' || *p == '~';
        if (safe) {
            if (o + 1 >= size)
                return 0;
            out[o++] = (char)*p;
        } else {
            if (o + 3 >= size)
                return 0;
            out[o++] = '%';
            out[o++] = hex[*p >> 4];
            out[o++] = hex[*p & 15];
        }
    }
    out[o] = 0;
    return 1;
}

static void decode_percent(char *s)
{
    char *in = s;
    char *out = s;
    while (*in) {
        if (in[0] == '%' && in[1] && in[2]) {
            char hi = in[1], lo = in[2];
            int hv = hi >= 'a' ? hi - 'a' + 10 : hi >= 'A' ? hi - 'A' + 10 : hi - '0';
            int lv = lo >= 'a' ? lo - 'a' + 10 : lo >= 'A' ? lo - 'A' + 10 : lo - '0';
            *out++ = (char)(hv * 16 + lv);
            in += 3;
        } else if (*in == '+') {
            *out++ = ' ';
            in++;
        } else {
            *out++ = *in++;
        }
    }
    *out = 0;
}

/* ------------------------------------------------------------------ */
/* JSON helpers (jsmn)                                                */
/* ------------------------------------------------------------------ */

static int token_eq(const char *js, jsmntok_t *tok, const char *text)
{
    int len = tok->end - tok->start;
    return tok->type == JSMN_STRING && (int)strlen(text) == len &&
           strncmp(js + tok->start, text, len) == 0;
}

static jsmntok_t *find_key(const char *js, jsmntok_t *tokens, int count,
                           const char *key)
{
    for (int i = 0; i < count - 1; i++) {
        if (tokens[i].type == JSMN_STRING && token_eq(js, &tokens[i], key))
            return &tokens[i + 1];
    }
    return NULL;
}

static void json_string(const char *js, jsmntok_t *tokens, int count,
                        const char *key, char *out, size_t size)
{
    jsmntok_t *tok = find_key(js, tokens, count, key);
    if (!tok || tok->type != JSMN_STRING) {
        copy_text(out, size, "");
        return;
    }
    int len = tok->end - tok->start;
    if (len > (int)size - 1)
        len = (int)size - 1;
    memcpy(out, js + tok->start, len);
    out[len] = 0;
}

static int json_int(const char *js, jsmntok_t *tokens, int count,
                    const char *key, int fallback)
{
    jsmntok_t *tok = find_key(js, tokens, count, key);
    if (!tok)
        return fallback;
    char buf[32];
    int len = tok->end - tok->start;
    if (len > (int)sizeof(buf) - 1)
        len = (int)sizeof(buf) - 1;
    memcpy(buf, js + tok->start, len);
    buf[len] = 0;
    return atoi(buf);
}

static void json_token_text(const char *js, jsmntok_t *tok, char *out, size_t size)
{
    if (!tok || tok->type != JSMN_STRING) {
        copy_text(out, size, "");
        return;
    }
    int len = tok->end - tok->start;
    if (len > (int)size - 1)
        len = (int)size - 1;
    memcpy(out, js + tok->start, len);
    out[len] = 0;
}

static int json_parse(char *body, jsmntok_t *tokens)
{
    jsmn_parser parser;
    jsmn_init(&parser);
    return jsmn_parse(&parser, body, strlen(body), tokens, MAX_TOKENS);
}

/* ------------------------------------------------------------------ */
/* HTTP                                                               */
/* ------------------------------------------------------------------ */

/* Returns the HTTP status code, or a negative libcurl error. */
static int http_post_form(const char *url, const char *body, char *out)
{
    CURL *curl = curl_easy_init();
    if (!curl)
        return -1;
    out[0] = 0;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Content-Type: application/x-www-form-urlencoded");
    headers = curl_slist_append(headers, "Accept: application/json");
    if (app.gate_name[0] && app.gate_value[0]) {
        char gate[400];
        snprintf(gate, sizeof(gate), "%s: %s", app.gate_name, app.gate_value);
        headers = curl_slist_append(headers, gate);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "t3reader-pb629/0.1");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(curl, CURLOPT_CAINFO, CA_BUNDLE);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return rc == CURLE_OK ? (int)code : -(int)rc;
}

static int http_get(const char *url, const char *bearer, char *out)
{
    CURL *curl = curl_easy_init();
    if (!curl)
        return -1;
    out[0] = 0;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json");
    if (app.gate_name[0] && app.gate_value[0]) {
        char gate[400];
        snprintf(gate, sizeof(gate), "%s: %s", app.gate_name, app.gate_value);
        headers = curl_slist_append(headers, gate);
    }
    if (bearer && bearer[0]) {
        char line[1200];
        snprintf(line, sizeof(line), "Authorization: Bearer %s", bearer);
        headers = curl_slist_append(headers, line);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "t3reader-pb629/0.1");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(curl, CURLOPT_CAINFO, CA_BUNDLE);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);

    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return rc == CURLE_OK ? (int)code : -(int)rc;
}

/* ------------------------------------------------------------------ */
/* Setup page (open it on a phone or computer)                        */
/* ------------------------------------------------------------------ */

static void local_ip(char *out, size_t size)
{
    out[0] = 0;
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list) != 0)
        return;
    for (struct ifaddrs *ifa = list; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
            continue;
        const char *name = ifa->ifa_name;
        if (!name || strcmp(name, "lo") == 0)
            continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        char buf[64];
        inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf));
        if (!buf[0] || strcmp(buf, "127.0.0.1") == 0)
            continue;
        if (strncmp(name, "wlan", 4) == 0 || strncmp(name, "eth", 3) == 0) {
            copy_text(out, size, buf);
            freeifaddrs(list);
            return;
        }
        if (!out[0])
            copy_text(out, size, buf);
    }
    freeifaddrs(list);
}

static int send_all(int fd, const char *data, size_t len)
{
    while (len) {
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
        if (n <= 0)
            return 0;
        data += n;
        len -= (size_t)n;
    }
    return 1;
}

static void respond(int fd, int code, const char *reason, const char *body)
{
    char hdr[512];
    int n = snprintf(hdr, sizeof(hdr),
                     "HTTP/1.1 %d %s\r\n"
                     "Content-Type: text/html; charset=utf-8\r\n"
                     "Content-Length: %u\r\nConnection: close\r\n\r\n",
                     code, reason, (unsigned)strlen(body));
    send_all(fd, hdr, (size_t)n);
    send_all(fd, body, strlen(body));
}

static const char PAGE_FORM[] =
    "<!doctype html><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
    "<title>Pair PocketBook</title>"
    "<style>body{font-family:sans-serif;max-width:40rem;margin:2rem auto;padding:0 1rem}"
    "input{width:100%;padding:.7rem;font-size:1rem;box-sizing:border-box}"
    "button{margin-top:1rem;padding:.8rem 1.2rem;font-size:1.1rem}</style>"
    "<h1>Pair the PocketBook</h1>"
    "<p>Paste the pairing link from <code>t3 pair</code> here. It looks like "
    "<code>http://192.168.1.20:3773/pair#token=...</code>.</p>"
    "<form method=\"post\" action=\"/pair\">"
    "<input name=\"url\" type=\"text\" autofocus required>"
    "<button>Pair this reader</button></form>";

static void handle_client(int fd)
{
    static char req[8192];
    size_t used = 0;
    char *end = NULL;
    size_t content_len = 0;

    while (used < sizeof(req) - 1) {
        ssize_t n = recv(fd, req + used, sizeof(req) - 1 - used, 0);
        if (n <= 0)
            break;
        used += (size_t)n;
        req[used] = 0;
        if (!end)
            end = strstr(req, "\r\n\r\n");
        if (end) {
            char *cl = strstr(req, "Content-Length:");
            content_len = cl ? (size_t)atoi(cl + 15) : 0;
            size_t need = (size_t)(end - req) + 4 + content_len;
            if (used >= need)
                break;
        }
    }
    req[used] = 0;
    if (!end)
        end = strstr(req, "\r\n\r\n");

    if (strncmp(req, "GET /", 5) == 0) {
        respond(fd, 200, "OK", PAGE_FORM);
        return;
    }
    if (strncmp(req, "POST /pair", 10) == 0 && end) {
        char *body = end + 4;
        char *f = strstr(body, "url=");
        if (f) {
            f += 4;
            char *amp = strchr(f, '&');
            if (amp)
                *amp = 0;
            decode_percent(f);
            if (f[0]) {
                copy_text(g_link, sizeof(g_link), f);
                g_link_ready = 1;
                respond(fd, 200, "OK",
                        "<!doctype html><meta name=viewport content=\"width=device-width\">"
                        "<p style=\"font-family:sans-serif;font-size:1.2rem\">"
                        "Sent. Look at the PocketBook screen.</p>");
                return;
            }
        }
        respond(fd, 400, "Bad Request", "<p>No link received.</p>");
        return;
    }
    respond(fd, 404, "Not Found", "<p>Not found.</p>");
}

static void *setup_server(void *arg)
{
    (void)arg;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return NULL;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(SETUP_PORT);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
        close(fd);
        return NULL;
    }
    for (;;) {
        int client = accept(fd, NULL, NULL);
        if (client < 0)
            continue;
        handle_client(client);
        close(client);
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* T3 Connect device-code sign-in                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    char device_code[256];
    int interval;
    int expires;
} dev_job;

static void *device_poll(void *arg)
{
    dev_job *job = (dev_job *)arg;
    time_t deadline = time(NULL) + job->expires;
    int interval = job->interval > 0 ? job->interval : 5;
    char *out = (char *)malloc(MAX_BODY);
    if (!out) {
        copy_text(g_device_error, sizeof(g_device_error), "Out of memory.");
        g_device_state = 2;
        free(job);
        return NULL;
    }

    while (time(NULL) < deadline && g_device_state == 0) {
        sleep((unsigned)interval);
        char body[640];
        snprintf(body, sizeof(body),
                 "grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Adevice_code"
                 "&device_code=%s&client_id=%s",
                 job->device_code, CLERK_CLIENT_ID);
        int code = http_post_form(CLERK_TOKEN_URL, body, out);
        if (code == 200) {
            jsmntok_t tokens[MAX_TOKENS];
            int count = json_parse(out, tokens);
            if (count > 0)
                json_string(out, tokens, count, "access_token", g_device_token,
                            sizeof(g_device_token));
            if (!g_device_token[0] && count > 0)
                json_string(out, tokens, count, "token", g_device_token,
                            sizeof(g_device_token));
            if (g_device_token[0]) {
                g_device_state = 1;
                break;
            }
        } else {
            jsmntok_t tokens[MAX_TOKENS];
            int count = json_parse(out, tokens);
            char err[64] = "";
            if (count > 0)
                json_string(out, tokens, count, "error", err, sizeof(err));
            if (strcmp(err, "authorization_pending") == 0)
                continue;
            if (strcmp(err, "slow_down") == 0) {
                interval += 5;
                continue;
            }
            if (strcmp(err, "access_denied") == 0) {
                copy_text(g_device_error, sizeof(g_device_error),
                          "The sign-in was denied.");
                g_device_state = 2;
                break;
            }
            if (strcmp(err, "expired_token") == 0)
                break;
            if (code < 0) {
                snprintf(g_device_error, sizeof(g_device_error),
                         "Network error %d while waiting.", -code);
                g_device_state = 2;
                break;
            }
        }
    }
    free(out);
    free(job);
    if (g_device_state == 0) {
        copy_text(g_device_error, sizeof(g_device_error),
                  "The sign-in code expired. Try again.");
        g_device_state = 2;
    }
    return NULL;
}

static void start_device_login(void)
{
    char body[256];
    snprintf(body, sizeof(body), "client_id=%s", CLERK_CLIENT_ID);
    char *out = (char *)malloc(MAX_BODY);
    if (!out)
        return;
    app.status = ST_BUSY;
    copy_text(app.message, sizeof(app.message), "Asking T3 Connect for a code...");
    redraw();

    int code = http_post_form(CLERK_DEVICE_URL, body, out);
    if (code != 200) {
        set_error("Could not reach T3 Connect.", code);
        free(out);
        redraw();
        return;
    }
    jsmntok_t tokens[MAX_TOKENS];
    int count = json_parse(out, tokens);
    if (count < 1) {
        set_error("T3 Connect returned bad JSON.", code);
        free(out);
        redraw();
        return;
    }
    dev_job *job = (dev_job *)calloc(1, sizeof(dev_job));
    if (!job) {
        free(out);
        return;
    }
    json_string(out, tokens, count, "device_code", job->device_code,
                sizeof(job->device_code));
    json_string(out, tokens, count, "user_code", app.user_code, sizeof(app.user_code));
    json_string(out, tokens, count, "verification_uri", app.verify_uri,
                sizeof(app.verify_uri));
    job->expires = json_int(out, tokens, count, "expires_in", 600);
    job->interval = json_int(out, tokens, count, "interval", 5);
    free(out);

    if (!job->device_code[0]) {
        free(job);
        set_error("T3 Connect did not send a device code.", code);
        redraw();
        return;
    }
    app.status = ST_DEVICE;
    copy_text(app.message, sizeof(app.message),
              "Open the address on your phone, enter the code, and approve.");
    redraw();
    g_device_state = 0;
    pthread_t th;
    if (pthread_create(&th, NULL, device_poll, job) != 0) {
        free(job);
        set_error("Could not start the sign-in wait.", 0);
        redraw();
        return;
    }
    pthread_detach(th);
}

/* The timer runs on the UI thread, so drawing stays safe. */
static void poll_link(void)
{
    /* Re-arm: a weak timer fires once, and a link can arrive at any time. */
    SetWeakTimer("pairpoll", poll_link, 300);

    if (g_device_state == 1) {
        copy_text(app.clerk_token, sizeof(app.clerk_token), g_device_token);
        g_device_state = 0;
        app.status = ST_SIGNED_IN;
        copy_text(app.message, sizeof(app.message),
                  "Signed in to T3 Connect. The relay step comes next.");
        config_save();
        redraw();
        return;
    }
    if (g_device_state == 2) {
        g_device_state = 0;
        app.status = ST_ERROR;
        copy_text(app.message, sizeof(app.message), g_device_error);
        redraw();
        return;
    }

    if (!g_link_ready)
        return;
    char link[1600];
    copy_text(link, sizeof(link), g_link);
    g_link_ready = 0;
    pairing_done(link);
}

/* ------------------------------------------------------------------ */
/* Config                                                             */
/* ------------------------------------------------------------------ */

static void config_defaults(void)
{
    memset(&app, 0, sizeof(app));
    app.status = ST_UNPAIRED;
    copy_text(app.message, sizeof(app.message),
              "No server yet. Start T3 Code on your computer, run `t3 pair`, then copy the link here.");
}

static void config_load(void)
{
    config_defaults();
    FILE *f = fopen(CONFIG, "rb");
    if (!f)
        return;
    static char js[MAX_BODY];
    size_t n = fread(js, 1, sizeof(js) - 1, f);
    fclose(f);
    js[n] = 0;
    jsmntok_t tokens[MAX_TOKENS];
    int count = json_parse(js, tokens);
    if (count < 1)
        return;
    json_string(js, tokens, count, "base", app.base, sizeof(app.base));
    json_string(js, tokens, count, "credential", app.credential, sizeof(app.credential));
    json_string(js, tokens, count, "token", app.token, sizeof(app.token));
    json_string(js, tokens, count, "clerk_token", app.clerk_token,
                sizeof(app.clerk_token));
    json_string(js, tokens, count, "gate_name", app.gate_name, sizeof(app.gate_name));
    json_string(js, tokens, count, "gate_value", app.gate_value, sizeof(app.gate_value));
    json_string(js, tokens, count, "label", app.label, sizeof(app.label));
    json_string(js, tokens, count, "version", app.version, sizeof(app.version));
    json_string(js, tokens, count, "environment_id", app.environment_id,
                sizeof(app.environment_id));
    app.expires_in = json_int(js, tokens, count, "expires_in", 0);
    if (app.base[0] && app.token[0]) {
        app.status = ST_READY;
        copy_text(app.message, sizeof(app.message),
                  "Saved server. Tap Test connection to check it.");
    } else if (app.clerk_token[0]) {
        app.status = ST_SIGNED_IN;
        copy_text(app.message, sizeof(app.message),
                  "Signed in to T3 Connect. The relay step comes next.");
    }
}

static void json_escape(const char *in, char *out, size_t size)
{
    size_t o = 0;
    for (const char *p = in; *p && o + 2 < size; p++) {
        if (*p == '"' || *p == '\\') {
            out[o++] = '\\';
            out[o++] = *p;
        } else if ((unsigned char)*p < 0x20) {
            o += (size_t)snprintf(out + o, size - o, "\\u%04x", (unsigned char)*p);
        } else {
            out[o++] = *p;
        }
    }
    out[o] = 0;
}

static void config_save(void)
{
    mkdir(APP_DIR, 0777);
    char tmp[160];
    snprintf(tmp, sizeof(tmp), "%s.tmp", CONFIG);
    FILE *f = fopen(tmp, "wb");
    if (!f)
        return;
    char base[600], cred[2100], token[2100], clerk[8300], label[300], version[160], env[160],
        gname[160], gvalue[600];
    json_escape(app.base, base, sizeof(base));
    json_escape(app.credential, cred, sizeof(cred));
    json_escape(app.token, token, sizeof(token));
    json_escape(app.clerk_token, clerk, sizeof(clerk));
    json_escape(app.label, label, sizeof(label));
    json_escape(app.version, version, sizeof(version));
    json_escape(app.environment_id, env, sizeof(env));
    json_escape(app.gate_name, gname, sizeof(gname));
    json_escape(app.gate_value, gvalue, sizeof(gvalue));
    fprintf(f,
            "{\n"
            "  \"base\": \"%s\",\n"
            "  \"credential\": \"%s\",\n"
            "  \"token\": \"%s\",\n"
            "  \"clerk_token\": \"%s\",\n"
            "  \"gate_name\": \"%s\",\n"
            "  \"gate_value\": \"%s\",\n"
            "  \"label\": \"%s\",\n"
            "  \"version\": \"%s\",\n"
            "  \"environment_id\": \"%s\",\n"
            "  \"expires_in\": %d\n"
            "}\n",
            base, cred, token, clerk, gname, gvalue, label, version, env,
            app.expires_in);
    fclose(f);
    rename(tmp, CONFIG);
}

/* ------------------------------------------------------------------ */
/* Pairing link                                                       */
/* ------------------------------------------------------------------ */

/*
 * Accepts:
 *   http://192.168.1.20:3773/pair#token=ABC
 *   http://192.168.1.20:3773/pair?token=ABC
 *   http://192.168.1.20:3773#token=ABC
 * Fills base ("http://host:port") and credential. Returns 1 on success.
 */
static int parse_pairing(const char *input, char *base, size_t base_size,
                         char *credential, size_t cred_size, char *err,
                         size_t err_size)
{
    char work[1600];
    copy_text(work, sizeof(work), input);
    /* Strip surrounding whitespace. */
    char *start = work;
    while (*start == ' ' || *start == '\n' || *start == '\r' || *start == '\t')
        start++;
    char *end = start + strlen(start);
    while (end > start && (end[-1] == ' ' || end[-1] == '\n' || end[-1] == '\r' ||
                           end[-1] == '\t'))
        *--end = 0;

    char *scheme = strstr(start, "://");
    if (!scheme) {
        snprintf(err, err_size, "That is not a link. It must start with http:// or https://.");
        return 0;
    }
    size_t scheme_len = (size_t)(scheme - start);
    if (!((scheme_len == 4 && strncmp(start, "http", 4) == 0) ||
          (scheme_len == 5 && strncmp(start, "https", 5) == 0))) {
        snprintf(err, err_size, "Only http:// and https:// links are supported.");
        return 0;
    }
    char *authority = scheme + 3;
    char *path = authority;
    while (*path && *path != '/' && *path != '#' && *path != '?')
        path++;
    if (path == authority) {
        snprintf(err, err_size, "The link has no server address.");
        return 0;
    }

    size_t prefix = (size_t)(path - start);
    if (prefix >= base_size)
        prefix = base_size - 1;
    memcpy(base, start, prefix);
    base[prefix] = 0;

    /* The token comes after '#token=' or '?token='. */
    char *token = strstr(path, "token=");
    if (!token) {
        snprintf(err, err_size,
                 "The link has no token. Run `t3 pair` again and copy the full link.");
        return 0;
    }
    token += 6;
    char tokenbuf[1200];
    size_t tlen = strcspn(token, "&");
    if (tlen >= sizeof(tokenbuf))
        tlen = sizeof(tokenbuf) - 1;
    memcpy(tokenbuf, token, tlen);
    tokenbuf[tlen] = 0;
    decode_percent(tokenbuf);
    if (!tokenbuf[0]) {
        snprintf(err, err_size, "The token in the link is empty.");
        return 0;
    }
    copy_text(credential, cred_size, tokenbuf);

    /* Optional gate secret, written as &gate=... in the same link. */
    char *gate = strstr(path, "gate=");
    if (gate) {
        gate += 5;
        char gbuf[256];
        size_t glen = strcspn(gate, "&");
        if (glen >= sizeof(gbuf))
            glen = sizeof(gbuf) - 1;
        memcpy(gbuf, gate, glen);
        gbuf[glen] = 0;
        decode_percent(gbuf);
        if (gbuf[0]) {
            copy_text(app.gate_name, sizeof(app.gate_name), "X-T3-Gate");
            copy_text(app.gate_value, sizeof(app.gate_value), gbuf);
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Authentication                                                     */
/* ------------------------------------------------------------------ */

static void set_error(const char *text, int code)
{
    app.status = ST_ERROR;
    if (code < 0)
        snprintf(app.message, sizeof(app.message), "%s (network error %d)", text, -code);
    else if (code > 0)
        snprintf(app.message, sizeof(app.message), "%s (HTTP %d)", text, code);
    else
        snprintf(app.message, sizeof(app.message), "%s", text);
}

static int exchange_token(void)
{
    char cred[2200];
    char body[3000];
    if (!url_encode(app.credential, cred, sizeof(cred))) {
        set_error("The token is too long.", 0);
        return 0;
    }
    snprintf(body, sizeof(body),
             "grant_type=%s&subject_token=%s&subject_token_type=%s"
             "&requested_token_type=%s&client_label=PocketBook%%20Verse"
             "&client_device_type=tablet&client_os=Linux",
             GRANT_TYPE, cred, BOOTSTRAP_TYPE, ACCESS_TYPE);

    char url[420];
    snprintf(url, sizeof(url), "%s/oauth/token", app.base);
    static char out[MAX_BODY];
    int code = http_post_form(url, body, out);
    if (code != 200) {
        set_error("The server refused the pairing token.", code);
        return 0;
    }

    jsmntok_t tokens[MAX_TOKENS];
    int count = json_parse(out, tokens);
    if (count < 1) {
        set_error("The server returned bad JSON.", code);
        return 0;
    }
    json_string(out, tokens, count, "access_token", app.token, sizeof(app.token));
    app.expires_in = json_int(out, tokens, count, "expires_in", 0);
    if (!app.token[0]) {
        set_error("The reply had no access token.", code);
        return 0;
    }
    return 1;
}

static int fetch_descriptor(void)
{
    char url[420];
    snprintf(url, sizeof(url), "%s/.well-known/t3/environment", app.base);
    static char out[MAX_BODY];
    int code = http_get(url, NULL, out);
    if (code != 200)
        return 0;
    jsmntok_t tokens[MAX_TOKENS];
    int count = json_parse(out, tokens);
    if (count < 1)
        return 0;
    json_string(out, tokens, count, "label", app.label, sizeof(app.label));
    json_string(out, tokens, count, "serverVersion", app.version, sizeof(app.version));
    json_string(out, tokens, count, "environmentId", app.environment_id,
                sizeof(app.environment_id));
    return 1;
}

static int check_session(void)
{
    char url[420];
    snprintf(url, sizeof(url), "%s/api/auth/session", app.base);
    static char out[MAX_BODY];
    int code = http_get(url, app.token, out);
    if (code <= 0) {
        set_error("No network to the server.", code);
        return -1;
    }
    if (code == 401 || code == 403) {
        set_error("The server rejected the saved token.", code);
        return 0;
    }
    if (code != 200) {
        set_error("Could not read the session.", code);
        return -1;
    }
    jsmntok_t tokens[MAX_TOKENS];
    int count = json_parse(out, tokens);
    if (count < 1) {
        set_error("The session reply was not JSON.", code);
        return -1;
    }
    app.status = ST_CONNECTED;
    copy_text(app.message, sizeof(app.message),
              "Paired and signed in. The server accepts this device.");
    return 1;
}

static int ensure_network(void)
{
    return NetConnectSilent(NULL) == NET_OK;
}

static void fetch_relay_envs(void)
{
    if (!app.clerk_token[0]) {
        set_error("Sign in to T3 Connect first.", 0);
        redraw();
        return;
    }
    if (!ensure_network()) {
        set_error("No network. Connect the reader to Wi-Fi first.", 0);
        redraw();
        return;
    }
    app.status = ST_BUSY;
    copy_text(app.message, sizeof(app.message),
              "Reading your linked machines from T3 Connect...");
    redraw();

    char url[160];
    snprintf(url, sizeof(url), "%s/v1/environments", RELAY_URL);
    static char out[MAX_BODY];
    int code = http_get(url, app.clerk_token, out);
    if (code != 200) {
        set_error("Could not read the T3 Connect machine list.", code);
        redraw();
        return;
    }
    jsmntok_t tokens[MAX_TOKENS];
    int count = json_parse(out, tokens);
    if (count < 1) {
        set_error("T3 Connect returned bad JSON.", code);
        redraw();
        return;
    }

    relay_count = 0;
    for (int i = 0; i < count && relay_count < MAX_ENVS; i++) {
        if (tokens[i].type != JSMN_STRING || !token_eq(out, &tokens[i], "label"))
            continue;
        if (i + 1 >= count || tokens[i + 1].type != JSMN_STRING)
            continue;
        int r = relay_count;
        relay_envs[r].label[0] = 0;
        relay_envs[r].base[0] = 0;
        relay_envs[r].id[0] = 0;
        json_token_text(out, &tokens[i + 1], relay_envs[r].label,
                        sizeof(relay_envs[r].label));
        for (int j = i + 2; j < count; j++) {
            if (tokens[j].type == JSMN_STRING && token_eq(out, &tokens[j], "label"))
                break;
            if (tokens[j].type != JSMN_STRING)
                continue;
            if (j + 1 < count && token_eq(out, &tokens[j], "httpBaseUrl"))
                json_token_text(out, &tokens[j + 1], relay_envs[r].base,
                                sizeof(relay_envs[r].base));
            if (j + 1 < count && token_eq(out, &tokens[j], "environmentId"))
                json_token_text(out, &tokens[j + 1], relay_envs[r].id,
                                sizeof(relay_envs[r].id));
        }
        relay_count++;
    }

    app.status = ST_RELAY;
    copy_text(app.message, sizeof(app.message),
              relay_count > 0 ? "Machines linked to your T3 Connect account."
                              : "No linked machines were found.");
    redraw();
}

/* ------------------------------------------------------------------ */
/* Thread list                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t size;
    size_t used;
} big_sink;

static size_t big_write(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    big_sink *s = (big_sink *)userdata;
    size_t n = size * nmemb;
    if (s->used + n >= s->size)
        n = s->size - s->used - 1;
    memcpy(s->data + s->used, ptr, n);
    s->used += n;
    s->data[s->used] = 0;
    return size * nmemb;
}

static int http_get_shell(const char *url, char *out, size_t cap)
{
    CURL *curl = curl_easy_init();
    if (!curl)
        return -1;
    out[0] = 0;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "x-t3-orchestration-protocol: 2");
    char auth[1300];
    snprintf(auth, sizeof(auth), "Authorization: Bearer %s", app.token);
    headers = curl_slist_append(headers, auth);
    if (app.gate_name[0] && app.gate_value[0]) {
        char gate[400];
        snprintf(gate, sizeof(gate), "%s: %s", app.gate_name, app.gate_value);
        headers = curl_slist_append(headers, gate);
    }
    big_sink sink = {out, cap, 0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "t3reader-pb629/0.2");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, big_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &sink);
    curl_easy_setopt(curl, CURLOPT_CAINFO, CA_BUNDLE);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    return rc == CURLE_OK ? (int)code : -(int)rc;
}

static jsmntok_t *top_key(const char *js, jsmntok_t *t, int count, const char *key)
{
    for (int i = 0; i < count; i++) {
        if (t[i].parent == 0 && t[i].type == JSMN_STRING && token_eq(js, &t[i], key))
            return &t[i + 1];
    }
    return NULL;
}

static jsmntok_t *obj_get(const char *js, jsmntok_t *t, int count, int obj, const char *key)
{
    for (int i = obj + 1; i < count; i++) {
        if (t[i].start >= t[obj].end)
            break;
        if (t[i].parent != obj)
            continue;
        if (token_eq(js, &t[i], key))
            return &t[i + 1];
    }
    return NULL;
}

static int tok_str(const char *js, jsmntok_t *t, char *out, size_t size)
{
    if (!t || t->type != JSMN_STRING) {
        if (size)
            out[0] = 0;
        return 0;
    }
    int len = t->end - t->start;
    if (len > (int)size - 1)
        len = (int)size - 1;
    memcpy(out, js + t->start, len);
    out[len] = 0;
    return 1;
}

static void rel_time(const char *iso, char *out, size_t size)
{
    out[0] = 0;
    int Y, M, D, h, m, s;
    if (sscanf(iso, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &s) < 5)
        return;
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = Y - 1900;
    tm.tm_mon = M - 1;
    tm.tm_mday = D;
    tm.tm_hour = h;
    tm.tm_min = m;
    tm.tm_sec = s;
    time_t t = timegm(&tm);
    long d = (long)(time(NULL) - t);
    if (d < 0)
        d = 0;
    if (d < 60)
        snprintf(out, size, "now");
    else if (d < 3600)
        snprintf(out, size, "%ld min ago", d / 60);
    else if (d < 86400)
        snprintf(out, size, "%ld hours ago", d / 3600);
    else
        snprintf(out, size, "%ld days ago", d / 86400);
}

static const char *project_title(const char *id)
{
    for (int i = 0; i < project_count; i++)
        if (strcmp(projects[i].id, id) == 0)
            return projects[i].title;
    return "No project";
}

static void fetch_threads(void)
{
    if (!app.base[0] || !app.token[0])
        return;
    char url[520];
    snprintf(url, sizeof(url),
             "%s/api/orchestration/shell?omitIdleSubagents=1&omitOlderSettled=1", app.base);
    const size_t cap = 700000;
    char *body = (char *)malloc(cap);
    if (!body)
        return;
    int code = http_get_shell(url, body, cap);
    if (code != 200) {
        free(body);
        return;
    }
    jsmntok_t *t = (jsmntok_t *)malloc(sizeof(jsmntok_t) * 32768);
    if (!t) {
        free(body);
        return;
    }
    jsmn_parser parser;
    jsmn_init(&parser);
    int n = jsmn_parse(&parser, body, strlen(body), t, 32768);
    if (n < 1) {
        free(t);
        free(body);
        return;
    }

    project_count = 0;
    jsmntok_t *pa = top_key(body, t, n, "projects");
    if (pa && pa->type == JSMN_ARRAY) {
        int ai = (int)(pa - t);
        for (int i = ai + 1; i < n && t[i].start < pa->end && project_count < MAX_PROJECTS; i++) {
            if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
                continue;
            jsmntok_t *id = obj_get(body, t, n, i, "id");
            jsmntok_t *title = obj_get(body, t, n, i, "title");
            if (!tok_str(body, id, projects[project_count].id, sizeof(projects[0].id)))
                continue;
            tok_str(body, title, projects[project_count].title, sizeof(projects[0].title));
            project_count++;
        }
    }

    thread_count = 0;
    jsmntok_t *ta = top_key(body, t, n, "threads");
    if (ta && ta->type == JSMN_ARRAY) {
        int ai = (int)(ta - t);
        for (int i = ai + 1; i < n && t[i].start < ta->end && thread_count < MAX_THREADS; i++) {
            if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
                continue;
            thread_row *r = &threads[thread_count];
            memset(r, 0, sizeof(*r));
            jsmntok_t *id = obj_get(body, t, n, i, "id");
            jsmntok_t *title = obj_get(body, t, n, i, "title");
            jsmntok_t *pid = obj_get(body, t, n, i, "projectId");
            jsmntok_t *upd = obj_get(body, t, n, i, "updatedAt");
            jsmntok_t *set = obj_get(body, t, n, i, "settledAt");
            jsmntok_t *sno = obj_get(body, t, n, i, "snoozedUntil");
            jsmntok_t *status = obj_get(body, t, n, i, "status");
            jsmntok_t *arun = obj_get(body, t, n, i, "activityRunStatus");
            jsmntok_t *start = obj_get(body, t, n, i, "activityRunStartedAt");
            jsmntok_t *lstart = obj_get(body, t, n, i, "latestRunStartedAt");
            if (!tok_str(body, id, r->id, sizeof(r->id)))
                continue;
            tok_str(body, title, r->title, sizeof(r->title));
            tok_str(body, pid, r->project_id, sizeof(r->project_id));
            tok_str(body, upd, r->updated, sizeof(r->updated));
            r->settled = set && set->type == JSMN_STRING;
            r->snoozed = sno && sno->type == JSMN_STRING;
            char st[32] = "", ar[32] = "";
            tok_str(body, status, st, sizeof(st));
            tok_str(body, arun, ar, sizeof(ar));
            r->working = strcmp(st, "running") == 0 || strcmp(ar, "running") == 0;
            if (!tok_str(body, start, r->started, sizeof(r->started)))
                tok_str(body, lstart, r->started, sizeof(r->started));
            copy_text(r->project, sizeof(r->project), project_title(r->project_id));
            copy_text(r->machine, sizeof(r->machine), app.label[0] ? app.label : "server");
            thread_count++;
        }
    }
    app.threads_loaded = 1;
    free(t);
    free(body);
}

static void load_icons(void)
{
    char dir[180];
    snprintf(dir, sizeof(dir), "%s/icons", APP_DIR);
    mkdir(dir, 0777);
    for (int i = 0; i < IC_COUNT; i++) {
        char path[260];
        snprintf(path, sizeof(path), "%s/%s.png", dir, ICON_TABLE[i].name);
        FILE *f = fopen(path, "rb");
        int need = 1;
        if (f) {
            fseek(f, 0, SEEK_END);
            long size = ftell(f);
            fclose(f);
            need = size != (long)ICON_TABLE[i].len;
        }
        if (need) {
            f = fopen(path, "wb");
            if (f) {
                fwrite(ICON_TABLE[i].data, 1, ICON_TABLE[i].len, f);
                fclose(f);
            }
        }
        icon_bmps[i] = LoadPNGStretch(path, 48, 48, 1, 1);
    }
}

static void draw_icon(int idx, int x, int y, int size)
{
    if (idx >= 0 && idx < IC_COUNT && icon_bmps[idx])
        StretchBitmap(x, y, size, size, icon_bmps[idx], 0);
}

static void fit_text(const char *src, int max_w, char *out, size_t size)
{
    copy_text(out, size, src);
    int len = (int)strlen(out);
    while (len > 3 && StringWidth(out) > max_w)
        out[--len] = 0;
    if (len < (int)strlen(src)) {
        if (len > (int)size - 4)
            len = (int)size - 4;
        out[len] = 0;
        strcat(out, "...");
    }
}

static void initials(const char *text, char *out, size_t size)
{
    out[0] = 0;
    int used = 0;
    for (const char *p = text; *p && used < 2; p++) {
        if (isalnum((unsigned char)*p) && (p == text || !isalnum((unsigned char)p[-1]))) {
            out[used++] = (char)toupper((unsigned char)*p);
        }
    }
    if (!used) {
        out[0] = '?';
        out[1] = 0;
    } else {
        out[used] = 0;
    }
}

static int draw_section(const char *title, int count, int y, int open, int icon)
{
    int tx = 24;
    if (icon >= 0) {
        draw_icon(icon, 24, y + 10, 26);
        tx = 58;
    }
    SetFont(font_status, DGRAY);
    DrawTextRect(tx, y, 400, 46, title, ALIGN_LEFT | VALIGN_MIDDLE);
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", count);
    SetFont(font_body, DGRAY);
    DrawTextRect(620, y + 10, 50, 30, buf, ALIGN_RIGHT | VALIGN_TOP);
    draw_icon(open ? IC_CHEV_D : IC_CHEV_R, 690, y + 8, 28);
    return y + 54;
}

static void elapsed_text(const char *iso, char *out, size_t size)
{
    out[0] = 0;
    int Y, M, D, h, m, s;
    if (sscanf(iso, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &s) < 5)
        return;
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = Y - 1900;
    tm.tm_mon = M - 1;
    tm.tm_mday = D;
    tm.tm_hour = h;
    tm.tm_min = m;
    tm.tm_sec = s;
    time_t t = timegm(&tm);
    long d = (long)(time(NULL) - t);
    if (d < 0)
        d = 0;
    if (d < 60)
        snprintf(out, size, "Working now");
    else if (d < 3600)
        snprintf(out, size, "Working for %ldm", d / 60);
    else
        snprintf(out, size, "Working for %ldh", d / 3600);
}

static void draw_round_rect(int x, int y, int w, int h, int r)
{
    DrawLine(x + r, y, x + w - r, y, BLACK);
    DrawLine(x + r, y + h, x + w - r, y + h, BLACK);
    DrawLine(x, y + r, x, y + h - r, BLACK);
    DrawLine(x + w, y + r, x + w, y + h - r, BLACK);
    DrawCircleQuarter(x + r, y + r, r, ROUND_TOP_LEFT, 1, BLACK, WHITE);
    DrawCircleQuarter(x + w - r, y + r, r, ROUND_TOP_RIGHT, 1, BLACK, WHITE);
    DrawCircleQuarter(x + r, y + h - r, r, ROUND_BOTTOM_LEFT, 1, BLACK, WHITE);
    DrawCircleQuarter(x + w - r, y + h - r, r, ROUND_BOTTOM_RIGHT, 1, BLACK, WHITE);
}

static void draw_centered(int x, int y, int w, int h, const char *text, ifont *font, int color)
{
    SetFont(font, color);
    int tw = StringWidth(text);
    int fh = font->height > 0 ? font->height : h;
    DrawTextRect(x + (w - tw) / 2, y + (h - fh) / 2, tw, fh, text,
                 ALIGN_LEFT | VALIGN_TOP);
}

static void draw_card(int index, int y)
{
    thread_row *r = &threads[index];
    draw_round_rect(24, y, 710, 150, 12);
    draw_round_rect(44, y + 20, 46, 46, 8);
    char ini[8];
    initials(r->project, ini, sizeof(ini));
    draw_centered(44, y + 20, 46, 46, ini, font_body, BLACK);
    SetFont(font_small, DGRAY);
    char pfit[140];
    fit_text(r->project, 420, pfit, sizeof(pfit));
    DrawTextRect(104, y + 22, 430, 26, pfit, ALIGN_LEFT | VALIGN_TOP);
    char rel[40];
    if (r->working) {
        elapsed_text(r->started, rel, sizeof(rel));
        draw_icon(IC_CIRCLE_DASHED, 552, y + 23, 20);
        SetFont(font_small, DGRAY);
        DrawTextRect(578, y + 22, 140, 26, rel, ALIGN_LEFT | VALIGN_TOP);
    } else {
        rel_time(r->updated, rel, sizeof(rel));
        DrawTextRect(540, y + 22, 170, 26, rel, ALIGN_RIGHT | VALIGN_TOP);
    }
    SetFont(font_body, BLACK);
    char fit[200];
    fit_text(r->title, 650, fit, sizeof(fit));
    DrawTextRect(44, y + 78, 650, 32, fit, ALIGN_LEFT | VALIGN_TOP);
    draw_icon(IC_MONITOR, 44, y + 118, 22);
    SetFont(font_small, DGRAY);
    DrawTextRect(74, y + 118, 220, 22, r->machine, ALIGN_LEFT | VALIGN_MIDDLE);
    draw_icon(IC_ALARM, 470, y + 118, 22);
    DrawTextRect(500, y + 118, 80, 22, "Snooze", ALIGN_LEFT | VALIGN_MIDDLE);
    draw_icon(IC_CHECK, 600, y + 118, 22);
    DrawTextRect(630, y + 118, 80, 22, "Settle", ALIGN_LEFT | VALIGN_MIDDLE);
}

static void draw_compact(int index, int y, int undo)
{
    thread_row *r = &threads[index];
    draw_round_rect(24, y, 710, 50, 10);
    draw_round_rect(40, y + 7, 36, 36, 7);
    char ini[8];
    initials(r->project, ini, sizeof(ini));
    draw_centered(40, y + 7, 36, 36, ini, font_small, BLACK);
    SetFont(font_body, BLACK);
    char fit[80];
    fit_text(r->title, 380, fit, sizeof(fit));
    DrawTextRect(88, y + 11, 390, 30, fit, ALIGN_LEFT | VALIGN_TOP);
    if (undo) {
        draw_icon(IC_UNDO, 492, y + 13, 22);
        SetFont(font_small, DGRAY);
        DrawTextRect(520, y + 11, 100, 28, "Un-Settle", ALIGN_LEFT | VALIGN_TOP);
    }
    char rel[40];
    rel_time(r->updated, rel, sizeof(rel));
    SetFont(font_small, DGRAY);
    DrawTextRect(590, y + 11, 120, 28, rel, ALIGN_RIGHT | VALIGN_TOP);
}

static void draw_topbar(void)
{
    int w = ScreenWidth();
    FillArea(0, 0, w, 96, WHITE);
    if (icon)
        StretchBitmap(24, 18, 56, 56, icon, 0);
    draw_round_rect(100, 26, 350, 50, 10);
    draw_icon(IC_SEARCH, 112, 38, 26);
    SetFont(font_body, DGRAY);
    DrawTextRect(148, 26 + (50 - font_body->height) / 2, 290, font_body->height,
                 search_query[0] ? search_query
                                 : (filter_project[0] ? filter_label : "Search for threads"),
                 ALIGN_LEFT | VALIGN_TOP);
    draw_icon(filter_project[0] ? IC_FOLDER_OPEN : IC_FOLDER, 512, 32, 36);
    draw_icon(IC_PEN, 574, 32, 36);
    draw_icon(IC_REFRESH, 636, 32, 36);
    draw_icon(IC_SETTINGS, 698, 32, 36);
}

static int thread_matches(int i)
{
    if (search_query[0]) {
        if (!strcasestr(threads[i].title, search_query) &&
            !strcasestr(threads[i].project, search_query) &&
            !strcasestr(threads[i].machine, search_query))
            return 0;
    }
    if (!filter_project[0])
        return 1;
    if (strcmp(filter_project, "__none__") == 0)
        return strcmp(threads[i].project, "No project") == 0;
    return strcmp(threads[i].project_id, filter_project) == 0;
}

static int measure_content(void)
{
    int y = 0;
    y += 54;
    if (sec_open[0]) {
        int n = 0;
        for (int i = 0; i < thread_count; i++)
            if (thread_matches(i) && threads[i].working)
                n++;
        y += n * 164;
    }
    y += 54;
    if (sec_open[1]) {
        int n = 0;
        for (int i = 0; i < thread_count; i++)
            if (thread_matches(i) && !threads[i].working && !threads[i].settled && !threads[i].snoozed)
                n++;
        y += n * 164;
    }
    y += 54;
    if (sec_open[2]) {
        int n = 0;
        for (int i = 0; i < thread_count; i++)
            if (thread_matches(i) && !threads[i].working && !threads[i].settled && threads[i].snoozed)
                n++;
        y += n * 60;
    }
    y += 54;
    if (sec_open[3]) {
        int n = 0;
        for (int i = 0; i < thread_count; i++)
            if (thread_matches(i) && threads[i].settled)
                n++;
        y += n * 60;
    }
    return 104 + y;
}

static void draw_threads(void)
{
    ClearScreen();
    int working = 0, done = 0, snoozed = 0, settled = 0;
    for (int i = 0; i < thread_count; i++) {
        if (!thread_matches(i))
            continue;
        if (threads[i].working)
            working++;
        else if (threads[i].settled)
            settled++;
        else if (threads[i].snoozed)
            snoozed++;
        else
            done++;
    }

    card_count = 0;
    int y = 104 - scroll_y;
    sec_y[0] = y;
    y = draw_section("Working", working, y, sec_open[0], IC_CIRCLE_DASHED);
    if (sec_open[0]) {
        for (int i = 0; i < thread_count; i++) {
            if (thread_matches(i) && threads[i].working) {
                card_y[card_count] = y;
                card_thread[card_count] = i;
                card_count++;
                draw_card(i, y);
                y += 164;
            }
        }
    }
    sec_y[1] = y;
    y = draw_section("Done", done, y, sec_open[1], -1);
    if (sec_open[1]) {
        for (int i = 0; i < thread_count; i++) {
            if (thread_matches(i) && !threads[i].working && !threads[i].settled &&
                !threads[i].snoozed) {
                card_y[card_count] = y;
                card_thread[card_count] = i;
                card_count++;
                draw_card(i, y);
                y += 164;
            }
        }
    }
    sec_y[2] = y;
    y = draw_section("Snoozed", snoozed, y, sec_open[2], -1);
    if (sec_open[2]) {
        for (int i = 0; i < thread_count; i++) {
            if (thread_matches(i) && !threads[i].working && !threads[i].settled &&
                threads[i].snoozed) {
                draw_compact(i, y, 0);
                y += 60;
            }
        }
    }
    sec_y[3] = y;
    y = draw_section("Settled", settled, y, sec_open[3], -1);
    if (sec_open[3]) {
        for (int i = 0; i < thread_count; i++) {
            if (thread_matches(i) && threads[i].settled) {
                draw_compact(i, y, 1);
                y += 60;
            }
        }
    }
    content_height = measure_content();
    int max_scroll = content_height - 900;
    if (max_scroll < 0)
        max_scroll = 0;
    if (scroll_y > max_scroll)
        scroll_y = max_scroll;
    if (scroll_y < 0)
        scroll_y = 0;

    draw_topbar();

    /* Dotted scrollbar track, with a solid thumb when the list scrolls. */
    for (int dot = 110; dot < 960; dot += 10)
        FillArea(746, dot, 3, 4, BLACK);
    if (content_height > 900) {
        int track = 860, top = 110;
        int thumb = track * 900 / content_height;
        if (thumb < 40)
            thumb = 40;
        int max_scroll = content_height - 900;
        if (max_scroll < 1)
            max_scroll = 1;
        int pos = top + scroll_y * (track - thumb) / max_scroll;
        FillArea(744, pos, 6, thumb, BLACK);
    }
    FullUpdate();
}

static void draw_project_row(int y, const char *label, const char *id, int selected)
{
    draw_round_rect(24, y, 710, 56, 10);
    SetFont(font_body, BLACK);
    char fit[140];
    fit_text(label, 580, fit, sizeof(fit));
    DrawTextRect(44, y + 12, 580, 32, fit, ALIGN_LEFT | VALIGN_TOP);
    if (selected)
        draw_icon(IC_CHECK, 688, y + 15, 26);
    if (proj_row_count < 80) {
        proj_rows[proj_row_count].y = y;
        copy_text(proj_rows[proj_row_count].id, sizeof(proj_rows[0].id), id);
        copy_text(proj_rows[proj_row_count].label, sizeof(proj_rows[0].label), label);
        proj_row_count++;
    }
}

static void draw_projects(void)
{
    ClearScreen();
    draw_icon(IC_ARROW_LEFT, 24, 24, 40);
    SetFont(font_title, BLACK);
    DrawTextRect(84, 20, 400, 56, "Projects", ALIGN_LEFT | VALIGN_TOP);
    proj_row_count = 0;
    int y = 104;
    draw_project_row(y, "All projects", "", filter_project[0] == 0);
    y += 66;
    draw_project_row(y, "No project", "__none__", strcmp(filter_project, "__none__") == 0);
    y += 66;
    char seen[80][64];
    int seen_count = 0;
    for (int i = 0; i < thread_count && y < 940; i++) {
        if (strcmp(threads[i].project, "No project") == 0 || !threads[i].project_id[0])
            continue;
        int dup = 0;
        for (int j = 0; j < seen_count; j++)
            if (strcmp(seen[j], threads[i].project_id) == 0) {
                dup = 1;
                break;
            }
        if (dup)
            continue;
        copy_text(seen[seen_count], sizeof(seen[0]), threads[i].project_id);
        seen_count++;
        draw_project_row(y, threads[i].project, threads[i].project_id,
                         strcmp(filter_project, threads[i].project_id) == 0);
        y += 66;
    }
    FullUpdate();
}

static void refresh_threads(void)
{
    FillArea(0, 96, ScreenWidth(), 44, WHITE);
    SetFont(font_body, DGRAY);
    DrawTextRect(30, 102, ScreenWidth() - 60, 30, "Refreshing threads...",
                 ALIGN_LEFT | VALIGN_TOP);
    FullUpdate();
    fetch_threads();
    app.status = ST_CONNECTED;
    redraw();
}

static void refresh_tick(void)
{
    SetWeakTimer("refreshtick", refresh_tick, 60000);
    if (app.status != ST_CONNECTED || !app.threads_loaded)
        return;
    int working = 0;
    for (int i = 0; i < thread_count; i++)
        if (thread_matches(i) && threads[i].working)
            working++;
    if (!working)
        return;
    fetch_threads();
    if (app.status == ST_CONNECTED)
        redraw();
}

static int connect_now(void)
{
    if (!app.base[0]) {
        set_error("Add a pairing link first.", 0);
        return 0;
    }
    app.status = ST_BUSY;
    copy_text(app.message, sizeof(app.message), "Contacting the server...");
    if (!ensure_network()) {
        set_error("No network. Connect the reader to Wi-Fi first.", 0);
        return 0;
    }

    /* Use the saved access token. The one-time pairing token expires fast. */
    if (!app.token[0]) {
        if (!app.credential[0]) {
            set_error("Pair the reader first.", 0);
            return 0;
        }
        if (!exchange_token())
            return 0;
    }

    fetch_descriptor();
    int session = check_session();
    if (session == 1) {
        fetch_threads();
        return 1;
    }
    if (session < 0)
        return 0;

    /* The saved access token was rejected. Try the pairing token once. */
    if (app.credential[0]) {
        copy_text(app.message, sizeof(app.message),
                  "Saved token rejected. Trying the pairing token...");
        if (exchange_token()) {
            fetch_descriptor();
            if (check_session() == 1) {
                fetch_threads();
                return 1;
            }
        }
    }
    set_error("The saved token is no longer valid. Pair the reader again.", 0);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Drawing                                                            */
/* ------------------------------------------------------------------ */

static const char *status_text(void)
{
    switch (app.status) {
    case ST_UNPAIRED:
        return "Not paired";
    case ST_READY:
        return "Ready";
    case ST_BUSY:
        return "Connecting";
    case ST_CONNECTED:
        return "Connected";
    case ST_DEVICE:
        return "T3 Connect sign-in";
    case ST_SIGNED_IN:
        return "Signed in";
    case ST_RELAY:
        return "T3 Connect machines";
    case ST_SETTINGS:
        return "Settings";
    case ST_PROJECTS:
        return "Projects";
    case ST_ERROR:
        return "Problem";
    }
    return "?";
}

static void draw_button(int x, int y, int w, int h, const char *label)
{
    draw_round_rect(x, y, w, h, 10);
    draw_centered(x, y, w, h, label, font_body, BLACK);
}

static void settings_row(int y, const char *label, const char *value)
{
    SetFont(font_small, DGRAY);
    DrawTextRect(44, y, 140, 30, label, ALIGN_LEFT | VALIGN_TOP);
    SetFont(font_body, BLACK);
    char fit[300];
    fit_text(value, 500, fit, sizeof(fit));
    DrawTextRect(190, y, 520, 30, fit, ALIGN_LEFT | VALIGN_TOP);
}

static void draw_settings(void)
{
    int w = ScreenWidth();
    ClearScreen();
    draw_icon(IC_ARROW_LEFT, 24, 24, 40);
    SetFont(font_title, BLACK);
    DrawTextRect(84, 20, 400, 56, "Settings", ALIGN_LEFT | VALIGN_TOP);

    SetFont(font_status, DGRAY);
    DrawTextRect(30, 104, 400, 46, "Connection", ALIGN_LEFT | VALIGN_TOP);
    draw_round_rect(24, 154, 710, 190, 12);
    settings_row(174, "Server", app.base[0] ? app.base : "not set");
    settings_row(218, "Gate", app.gate_value[0] ? "secret saved" : "not set");
    settings_row(262, "T3 Connect",
                 app.clerk_token[0] ? "signed in" : "not signed in");
    settings_row(306, "Status",
                 app.threads_loaded ? "Connected" : (app.token[0] ? "Ready" : "Not paired"));

    draw_button(24, 380, 710, 64, "Test connection");
    draw_button(24, 456, 710, 64, "Pair with link");
    draw_button(24, 532, 710, 64,
                app.clerk_token[0] ? "T3 Connect machines" : "T3 Connect sign-in");

    SetFont(font_status, DGRAY);
    DrawTextRect(30, 630, 400, 46, "Machine", ALIGN_LEFT | VALIGN_TOP);
    draw_round_rect(24, 680, 710, 150, 12);
    settings_row(700, "Machine", app.label[0] ? app.label : "unknown");
    settings_row(744, "Environment",
                 app.environment_id[0] ? app.environment_id : "unknown");
    settings_row(788, "Version", app.version[0] ? app.version : "unknown");

    draw_button(24, 870, 710, 64, "Refresh threads");
    SetFont(font_small, DGRAY);
    DrawTextRect(30, 960, w - 60, 26, "Home = exit", ALIGN_LEFT | VALIGN_TOP);
    FullUpdate();
}

/* Keep the icon beside the config, so one installed folder has everything. */
static void load_icon(void)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/icon.png", APP_DIR);
    int need = 1;
    FILE *f = fopen(path, "rb");
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fclose(f);
        need = n != (long)icon_png_len;
    }
    if (need) {
        f = fopen(path, "wb");
        if (f) {
            fwrite(icon_png, 1, icon_png_len, f);
            fclose(f);
        }
    }
    icon = LoadPNGStretch(path, 84, 84, 1, 1);
}

static void draw_all(void)
{
    if (app.status == ST_PROJECTS) {
        draw_projects();
        return;
    }
    if (app.status == ST_SETTINGS) {
        draw_settings();
        return;
    }
    if (app.status == ST_CONNECTED && app.threads_loaded) {
        draw_threads();
        return;
    }
    int w = ScreenWidth();
    ClearScreen();

    /* Header: the icon alone. */
    if (icon)
        DrawBitmap(30, 14, icon);

    /* Big status */
    SetFont(font_status, BLACK);
    DrawTextRect(30, 132, w - 60, 64, status_text(), ALIGN_LEFT | VALIGN_TOP);
    SetFont(font_small, DGRAY);
    char status[320];
    snprintf(status, sizeof(status), "%s", app.message);
    DrawTextRect(30, 204, w - 60, 92, status, ALIGN_LEFT | VALIGN_TOP);

    if (app.status == ST_RELAY) {
        int ry = 300;
        for (int i = 0; i < relay_count && ry < 700; i++) {
            SetFont(font_body, BLACK);
            DrawTextRect(30, ry, w - 60, 30,
                         relay_envs[i].label[0] ? relay_envs[i].label : "(no name)",
                         ALIGN_LEFT | VALIGN_TOP);
            SetFont(font_small, DGRAY);
            DrawTextRect(30, ry + 30, w - 60, 24,
                         relay_envs[i].base[0] ? relay_envs[i].base : "(no address)",
                         ALIGN_LEFT | VALIGN_TOP);
            ry += 78;
        }
    } else if (app.status == ST_DEVICE) {
        /* Device-code sign-in screen. */
        SetFont(font_small, DGRAY);
        DrawTextRect(30, 300, w - 60, 24, "Open this address on your phone:",
                     ALIGN_LEFT | VALIGN_TOP);
        SetFont(font_body, BLACK);
        DrawTextRect(30, 330, w - 60, 30,
                     app.verify_uri[0] ? app.verify_uri : "https://accounts.t3.codes/device",
                     ALIGN_LEFT | VALIGN_TOP);
        SetFont(font_small, DGRAY);
        DrawTextRect(30, 380, w - 60, 24, "Then enter this code:", ALIGN_LEFT | VALIGN_TOP);
        SetFont(font_status, BLACK);
        DrawTextRect(30, 410, w - 60, 70, app.user_code[0] ? app.user_code : "----",
                     ALIGN_LEFT | VALIGN_TOP);
        SetFont(font_small, DGRAY);
        DrawTextRect(30, 492, w - 60, 24, "Waiting for your approval...",
                     ALIGN_LEFT | VALIGN_TOP);
    } else {
        /* Setup page address. Only useful before the first successful pair. */
        if (app.status == ST_UNPAIRED || app.status == ST_READY || app.status == ST_SIGNED_IN) {
            char ip[64];
            char setup[192];
            local_ip(ip, sizeof(ip));
            if (ip[0])
                snprintf(setup, sizeof(setup), "Open on your phone: http://%s:%d", ip, SETUP_PORT);
            else
                snprintf(setup, sizeof(setup), "Connect Wi-Fi to see the setup address.");
            SetFont(font_body, BLACK);
            DrawTextRect(30, 300, w - 60, 30, setup, ALIGN_LEFT | VALIGN_TOP);
            SetFont(font_small, DGRAY);
            DrawTextRect(30, 334, w - 60, 24,
                         "Then paste the pairing link there. No typing on this screen.",
                         ALIGN_LEFT | VALIGN_TOP);
        }

        /* Details */
        int y = 380;
        SetFont(font_small, DGRAY);
        DrawTextRect(30, y, 150, 26, "Server", ALIGN_LEFT | VALIGN_TOP);
        DrawTextRect(30, y + 28, 150, 26, "Device", ALIGN_LEFT | VALIGN_TOP);
        DrawTextRect(30, y + 56, 150, 26, "Version", ALIGN_LEFT | VALIGN_TOP);
        DrawTextRect(30, y + 84, 150, 26, "T3 Connect", ALIGN_LEFT | VALIGN_TOP);

        SetFont(font_body, BLACK);
        DrawTextRect(190, y, w - 220, 26, app.base[0] ? app.base : "not set",
                     ALIGN_LEFT | VALIGN_TOP);
        DrawTextRect(190, y + 28, w - 220, 26, app.label[0] ? app.label : "unknown",
                     ALIGN_LEFT | VALIGN_TOP);
        DrawTextRect(190, y + 56, w - 220, 26, app.version[0] ? app.version : "unknown",
                     ALIGN_LEFT | VALIGN_TOP);
        char tok[64];
        if (app.clerk_token[0]) {
            snprintf(tok, sizeof(tok), "signed in");
        } else if (app.token[0]) {
            snprintf(tok, sizeof(tok), "server token saved");
        } else {
            snprintf(tok, sizeof(tok), "not signed in");
        }
        DrawTextRect(190, y + 84, w - 220, 26, tok, ALIGN_LEFT | VALIGN_TOP);

        DrawLine(30, 500, w - 30, 500, BLACK);
    }

    /* Buttons */
    if (app.status == ST_RELAY) {
        draw_button(30, 776, w - 60, 64, "Refresh list");
        draw_button(30, 858, w - 60, 64, "Back");
    } else {
        draw_button(30, 776, w - 60, 64,
                    app.status == ST_DEVICE
                        ? "Start a new code"
                        : (app.clerk_token[0] ? "T3 Connect machines"
                                             : "T3 Connect sign-in"));
        draw_button(30, 858, 330, 64, "Pair with link");
        draw_button(398, 858, 330, 64, "Test connection");
    }

    /* Footer */
    SetFont(font_small, DGRAY);
    DrawTextRect(30, 936, w - 60, 26,
                 "Pair: run `t3 pair`, then paste the link into the phone page above.",
                 ALIGN_LEFT | VALIGN_TOP);
    DrawTextRect(30, 966, w - 60, 26, "Home = exit", ALIGN_LEFT | VALIGN_TOP);

    FullUpdate();
}

static void redraw(void)
{
    draw_all();
}

/* ------------------------------------------------------------------ */
/* Keyboard and actions                                               */
/* ------------------------------------------------------------------ */

static char kb_buffer[1600];

static void pairing_done(char *text)
{
    if (!text || !text[0])
        return;
    char err[256];
    char base[256];
    char cred[1024];
    if (!parse_pairing(text, base, sizeof(base), cred, sizeof(cred), err, sizeof(err))) {
        app.status = ST_ERROR;
        copy_text(app.message, sizeof(app.message), err);
        redraw();
        return;
    }
    copy_text(app.base, sizeof(app.base), base);
    copy_text(app.credential, sizeof(app.credential), cred);
    copy_text(app.token, sizeof(app.token), "");
    app.status = ST_READY;
    copy_text(app.message, sizeof(app.message), "Token accepted. Contacting the server...");
    redraw();
    connect_now();
    config_save();
    redraw();
}

static void open_pair_keyboard(void)
{
    copy_text(kb_buffer, sizeof(kb_buffer), "");
    OpenKeyboard("Paste the T3 Code pairing link", kb_buffer, sizeof(kb_buffer) - 1,
                 0, pairing_done);
}

static char search_buf[96];

static void search_done(char *text)
{
    copy_text(search_query, sizeof(search_query), text ? text : "");
    scroll_y = 0;
    redraw();
}

static void open_search_keyboard(void)
{
    copy_text(search_buf, sizeof(search_buf), search_query);
    OpenKeyboard("Search threads", search_buf, sizeof(search_buf) - 1, 0, search_done);
}

static int inside(int x, int y, int rx, int ry, int rw, int rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

static void handle_touch(int x, int y)
{
    int w = ScreenWidth();
    if (app.status == ST_PROJECTS) {
        if (inside(x, y, 24, 16, 70, 64)) {
            app.status = ST_CONNECTED;
            redraw();
            return;
        }
        for (int i = 0; i < proj_row_count; i++) {
            if (inside(x, y, 24, proj_rows[i].y, 710, 56)) {
                if (proj_rows[i].id[0]) {
                    copy_text(filter_project, sizeof(filter_project), proj_rows[i].id);
                    copy_text(filter_label, sizeof(filter_label), proj_rows[i].label);
                } else {
                    filter_project[0] = 0;
                    filter_label[0] = 0;
                }
                app.status = ST_CONNECTED;
                scroll_y = 0;
                redraw();
                return;
            }
        }
        return;
    }
    if (app.status == ST_SETTINGS) {
        if (inside(x, y, 24, 16, 70, 64)) {
            app.status = app.threads_loaded ? ST_CONNECTED
                        : app.token[0]     ? ST_READY
                        : app.clerk_token[0] ? ST_SIGNED_IN
                                             : ST_UNPAIRED;
            redraw();
            return;
        }
        if (inside(x, y, 24, 380, 710, 64)) {
            redraw();
            connect_now();
            config_save();
            redraw();
            return;
        }
        if (inside(x, y, 24, 456, 710, 64)) {
            open_pair_keyboard();
            return;
        }
        if (inside(x, y, 24, 532, 710, 64)) {
            if (app.clerk_token[0])
                fetch_relay_envs();
            else
                start_device_login();
            return;
        }
        if (inside(x, y, 24, 870, 710, 64)) {
            fetch_threads();
            app.status = ST_CONNECTED;
            redraw();
            return;
        }
        return;
    }
    if (app.status == ST_CONNECTED && app.threads_loaded) {
        if (inside(x, y, 100, 26, 350, 50)) {
            open_search_keyboard();
            return;
        }
        if (inside(x, y, 512, 32, 36, 36)) {
            app.status = ST_PROJECTS;
            redraw();
            return;
        }
        if (inside(x, y, 636, 32, 36, 36)) {
            refresh_threads();
            return;
        }
        if (inside(x, y, 698, 32, 36, 36)) {
            app.status = ST_SETTINGS;
            redraw();
            return;
        }
        if (x >= 738 && content_height > 900) {
            int track = 860, top = 110;
            int thumb = track * 900 / content_height;
            if (thumb < 40)
                thumb = 40;
            int span = track - thumb;
            if (span < 1)
                span = 1;
            int rel = y - top;
            if (rel < 0)
                rel = 0;
            if (rel > span)
                rel = span;
            int max_scroll = content_height - 900;
            scroll_y = rel * max_scroll / span;
            redraw();
            return;
        }
        for (int i = 0; i < 4; i++) {
            if (inside(x, y, 24, sec_y[i], 710, 54)) {
                sec_open[i] = !sec_open[i];
                int max_scroll = measure_content() - 900;
                if (max_scroll < 0)
                    max_scroll = 0;
                if (scroll_y > max_scroll)
                    scroll_y = max_scroll;
                if (scroll_y < 0)
                    scroll_y = 0;
                redraw();
                return;
            }
        }
        for (int k = 0; k < card_count; k++) {
            if (inside(x, y, 44, card_y[k] + 18, 470, 52)) {
                thread_row *r = &threads[card_thread[k]];
                if (strcmp(r->project, "No project") == 0) {
                    copy_text(filter_project, sizeof(filter_project), "__none__");
                    copy_text(filter_label, sizeof(filter_label), "No project");
                } else {
                    copy_text(filter_project, sizeof(filter_project), r->project_id);
                    copy_text(filter_label, sizeof(filter_label), r->project);
                }
                scroll_y = 0;
                redraw();
                return;
            }
        }
        return;
    }
    if (app.status == ST_RELAY) {
        if (inside(x, y, 30, 776, w - 60, 64)) {
            fetch_relay_envs();
            return;
        }
        if (inside(x, y, 30, 858, w - 60, 64)) {
            app.status = ST_SETTINGS;
            copy_text(app.message, sizeof(app.message),
                      "Signed in to T3 Connect. The relay step comes next.");
            redraw();
            return;
        }
        return;
    }
    if (inside(x, y, 30, 776, w - 60, 64)) {
        if (app.status == ST_BUSY)
            return;
        if (app.status == ST_DEVICE || !app.clerk_token[0])
            start_device_login();
        else
            fetch_relay_envs();
        return;
    }
    if (inside(x, y, 30, 858, 330, 64)) {
        open_pair_keyboard();
        return;
    }
    if (inside(x, y, 398, 858, 330, 64)) {
        if (app.status == ST_BUSY || app.status == ST_DEVICE)
            return;
        redraw();
        connect_now();
        config_save();
        redraw();
        return;
    }
}

/* ------------------------------------------------------------------ */
/* InkView entry                                                      */
/* ------------------------------------------------------------------ */

static int main_handler(int type, int par1, int par2)
{
    switch (type) {
    case EVT_INIT:
        /* Use the full 758x1024 panel, or later full updates shift by 70px. */
        SetPanelType(PANEL_DISABLED);
        font_title = OpenFont(DEFAULTFONTB, 40, 1);
        font_status = OpenFont(DEFAULTFONTB, 32, 1);
        font_body = OpenFont(DEFAULTFONT, 22, 1);
        font_small = OpenFont(DEFAULTFONT, 17, 1);
        load_icon();
        load_icons();
        config_load();
        SetWeakTimer("refreshtick", refresh_tick, 60000);
        pthread_t th;
        if (pthread_create(&th, NULL, setup_server, NULL) == 0)
            pthread_detach(th);
        SetWeakTimer("pairpoll", poll_link, 300);
        break;

    case EVT_SHOW:
        redraw();
        if (!boot_checked) {
            boot_checked = 1;
            if (app.base[0] && app.token[0]) {
                copy_text(app.message, sizeof(app.message),
                          "Checking the saved server token...");
                redraw();
                connect_now();
                config_save();
                redraw();
            }
        }
        return 1;

    case EVT_POINTERDOWN:
        if (app.status == ST_CONNECTED && app.threads_loaded)
            drag_y = par2;
        return 1;

    case EVT_POINTERUP:
        if (app.status == ST_CONNECTED && app.threads_loaded && drag_y >= 0) {
            int dy = drag_y - par2;
            drag_y = -1;
            if (dy > 24 || dy < -24) {
                int max_scroll = content_height - 900;
                if (max_scroll < 0)
                    max_scroll = 0;
                scroll_y += dy;
                if (scroll_y > max_scroll)
                    scroll_y = max_scroll;
                if (scroll_y < 0)
                    scroll_y = 0;
                redraw();
                return 1;
            }
        }
        handle_touch(par1, par2);
        return 1;

    case EVT_KEYDOWN:
        if (par1 == IV_KEY_HOME)
            CloseApp();
        else if (par1 == IV_KEY_MENU)
            open_pair_keyboard();
        else if (app.status == ST_CONNECTED && app.threads_loaded &&
                 (par1 == IV_KEY_NEXT || par1 == IV_KEY_PREV)) {
            int max_scroll = content_height - 900;
            if (max_scroll < 0)
                max_scroll = 0;
            scroll_y += (par1 == IV_KEY_NEXT) ? 300 : -300;
            if (scroll_y > max_scroll)
                scroll_y = max_scroll;
            if (scroll_y < 0)
                scroll_y = 0;
            redraw();
        }
        return 1;

    case EVT_EXIT:
        if (font_title)
            CloseFont(font_title);
        if (font_status)
            CloseFont(font_status);
        if (font_body)
            CloseFont(font_body);
        if (font_small)
            CloseFont(font_small);
        break;
    }
    return 0;
}

int main(void)
{
    curl_global_init(CURL_GLOBAL_DEFAULT);
    mkdir(APP_DIR, 0777);
    InkViewMain(main_handler);
    return 0;
}
