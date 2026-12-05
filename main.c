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
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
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
    ST_THREAD,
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
static int card_h[MAX_THREADS];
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
    IC_REFRESH, IC_CIRCLE_DASHED, IC_FOLDER_OPEN, IC_TERMINAL,
    IC_ALERT, IC_SEND, IC_BRAIN, IC_COUNT
};
static ibitmap *icon_bmps[IC_COUNT];
static ibitmap *icon_bmps_w[IC_COUNT];
static ibitmap *icon_bmps_g[IC_COUNT];
static ibitmap *icon_bmps_lg[IC_COUNT];

/*
 * One palette for the whole app. The reader can invert the panel; when it
 * does, the background and foreground swap and the two grays swap too.
 */
static int ui_dark;
#define COL_BG   (ui_dark ? BLACK : WHITE)
#define COL_FG   (ui_dark ? WHITE : BLACK)
#define COL_2    (ui_dark ? LGRAY : DGRAY)
#define COL_LINE (ui_dark ? DGRAY : LGRAY)

/* Thread screen. */
#define MAX_CHAT_ITEMS 900
#define CHAT_VIEW_TOP 104
#define CHAT_VIEW_BOTTOM 872
#define CHAT_VIEW_H (CHAT_VIEW_BOTTOM - CHAT_VIEW_TOP)
#define COMPOSER_Y 904
#define COMPOSER_H 56
#define CHAT_MAX_BODY (8 * 1024 * 1024)

typedef enum {
    CK_USER,
    CK_ASSISTANT,
    CK_TOOL,
    CK_FILE,
    CK_ERROR,
    CK_NOTICE,
    CK_REASONING
} chat_kind;

typedef struct {
    chat_kind kind;
    char *text;
    char *detail;
    char time[24];
    char message_id[40];
    int failed;
    int expanded;
    int queued;
    int height;
} chat_item;

static chat_item chat_items[MAX_CHAT_ITEMS];
static int chat_count;
static int chat_total_h;
static int chat_scroll;
static int reason_y[MAX_CHAT_ITEMS];
static int reason_h[MAX_CHAT_ITEMS];
static int reason_idx[MAX_CHAT_ITEMS];
static int reason_count;
static int chat_state; /* 0 loading, 1 ready, 2 error, 3 empty */
static char chat_error[240];
static char chat_status[240];
static int chat_sending;
static int list_scroll_saved;
static thread_row cur_thread;
static int cur_valid;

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
static void draw_button(int x, int y, int w, int h, const char *label);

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

/* Follow the reader's own inverted-screen / night setting. No app toggle. */
static void palette_update(void)
{
    iconfig *cfg = GetGlobalConfig();
    int inverted = 0;
    int night = 0;
    if (cfg) {
        inverted = ReadInt(cfg, "screen_mode_inverted", 0);
        night = ReadInt(cfg, "night_mode", 0);
    }
    ui_dark = (inverted != 0 || night != 0);
}

static void clear_canvas(void)
{
    FillArea(0, 0, ScreenWidth(), ScreenHeight(), COL_BG);
}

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

/* ------------------------------------------------------------------ */
/* Thread transcript                                                  */
/* ------------------------------------------------------------------ */

static int utf8_step(const char *s)
{
    unsigned char c = (unsigned char)*s;
    if (c < 0x80)
        return 1;
    if ((c & 0xe0) == 0xc0)
        return 2;
    if ((c & 0xf0) == 0xe0)
        return 3;
    if ((c & 0xf8) == 0xf0)
        return 4;
    return 1;
}

typedef void (*line_fn)(void *ctx, const char *line, int index);

/* Wrap UTF-8 text at spaces, and break a word that is wider than the line. */
static int text_walk(const char *src, ifont *font, int max_w, line_fn fn, void *ctx)
{
    if (font)
        SetFont(font, COL_FG);
    char line[512];
    int n = 0;
    int index = 0;
    const char *p = src ? src : "";
    line[0] = 0;
    for (;;) {
        if (*p == 0 || *p == '\n') {
            line[n] = 0;
            if (fn)
                fn(ctx, line, index);
            index++;
            n = 0;
            if (*p == 0)
                break;
            p++;
            continue;
        }
        int step = utf8_step(p);
        if (n + step >= (int)sizeof(line) - 1) {
            line[n] = 0;
            if (fn)
                fn(ctx, line, index);
            index++;
            n = 0;
        }
        memcpy(line + n, p, (size_t)step);
        n += step;
        line[n] = 0;
        if (StringWidth(line) > max_w && n > step) {
            int cut = -1;
            for (int i = n - step - 1; i > 0; i--)
                if (line[i] == ' ') {
                    cut = i;
                    break;
                }
            if (cut > 0) {
                line[cut] = 0;
                if (fn)
                    fn(ctx, line, index);
                index++;
                int rest = n - cut - 1;
                memmove(line, line + cut + 1, (size_t)rest);
                n = rest;
                line[n] = 0;
            } else {
                n -= step;
                line[n] = 0;
                if (fn)
                    fn(ctx, line, index);
                index++;
                memcpy(line, p, (size_t)step);
                n = step;
                line[n] = 0;
            }
        }
        p += step;
    }
    return index;
}

static int text_height(const char *text, ifont *font, int width, int line_h)
{
    int lines = text_walk(text, font, width, NULL, NULL);
    return lines * line_h;
}

typedef struct {
    int x, y, width, line_h, limit;
} draw_text_ctx;

static void draw_line_cb(void *vctx, const char *line, int index)
{
    draw_text_ctx *ctx = (draw_text_ctx *)vctx;
    int y = ctx->y + index * ctx->line_h;
    if (y >= ctx->limit)
        return;
    DrawString(ctx->x, y, line);
}

static void draw_wrapped(const char *text, ifont *font, int color, int x, int y,
                         int width, int line_h, int limit)
{
    SetFont(font, color);
    draw_text_ctx ctx = {x, y, width, line_h, limit};
    text_walk(text, font, width, draw_line_cb, &ctx);
}

static char *tok_unescape(const char *js, jsmntok_t *tok)
{
    if (!tok || tok->type != JSMN_STRING)
        return NULL;
    int len = tok->end - tok->start;
    if (len < 0)
        return NULL;
    char *out = (char *)malloc((size_t)len + 1);
    if (!out)
        return NULL;
    int o = 0;
    for (int i = 0; i < len; i++) {
        unsigned char c = (unsigned char)js[tok->start + i];
        if (c != '\\' || i + 1 >= len) {
            out[o++] = (char)c;
            continue;
        }
        i++;
        char e = js[tok->start + i];
        switch (e) {
        case '"': out[o++] = '"'; break;
        case '\\': out[o++] = '\\'; break;
        case '/': out[o++] = '/'; break;
        case 'b': out[o++] = '\b'; break;
        case 'f': out[o++] = '\f'; break;
        case 'n': out[o++] = '\n'; break;
        case 'r': out[o++] = '\r'; break;
        case 't': out[o++] = '\t'; break;
        case 'u': {
            if (i + 4 >= len)
                break;
            char hex[5];
            memcpy(hex, js + tok->start + i + 1, 4);
            hex[4] = 0;
            unsigned cp = (unsigned)strtoul(hex, NULL, 16);
            i += 4;
            if (cp >= 0xd800 && cp <= 0xdbff && i + 6 < len &&
                js[tok->start + i + 1] == '\\' && js[tok->start + i + 2] == 'u') {
                char hex2[5];
                memcpy(hex2, js + tok->start + i + 3, 4);
                hex2[4] = 0;
                unsigned lo = (unsigned)strtoul(hex2, NULL, 16);
                if (lo >= 0xdc00 && lo <= 0xdfff) {
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (lo - 0xdc00);
                    i += 6;
                }
            }
            if (cp < 0x80) {
                out[o++] = (char)cp;
            } else if (cp < 0x800) {
                out[o++] = (char)(0xc0 | (cp >> 6));
                out[o++] = (char)(0x80 | (cp & 0x3f));
            } else if (cp < 0x10000) {
                out[o++] = (char)(0xe0 | (cp >> 12));
                out[o++] = (char)(0x80 | ((cp >> 6) & 0x3f));
                out[o++] = (char)(0x80 | (cp & 0x3f));
            } else {
                out[o++] = (char)(0xf0 | (cp >> 18));
                out[o++] = (char)(0x80 | ((cp >> 12) & 0x3f));
                out[o++] = (char)(0x80 | ((cp >> 6) & 0x3f));
                out[o++] = (char)(0x80 | (cp & 0x3f));
            }
            break;
        }
        default: out[o++] = e; break;
        }
    }
    out[o] = 0;
    return out;
}

/* Remove the markers that the e-ink text cannot show as formatting. */
static void clean_markdown(char *s)
{
    char *r = s;
    char *w = s;
    int line_start = 1;
    while (*r) {
        if (line_start && *r == '#') {
            while (*r == '#')
                r++;
            if (*r == ' ')
                r++;
            line_start = 0;
            continue;
        }
        if (r[0] == '*' && r[1] == '*') {
            r += 2;
            continue;
        }
        if (r[0] == '_' && r[1] == '_') {
            r += 2;
            continue;
        }
        if (*r == '`') {
            r++;
            continue;
        }
        *w++ = *r;
        if (*r == '\n')
            line_start = 1;
        else if (*r != ' ' && *r != '\t' && *r != '\r')
            line_start = 0;
        r++;
    }
    *w = 0;
}

static void chat_clear(void)
{
    for (int i = 0; i < chat_count; i++) {
        free(chat_items[i].text);
        free(chat_items[i].detail);
    }
    chat_count = 0;
    chat_total_h = 0;
    chat_scroll = 0;
}

static int chat_max_scroll(void)
{
    int max = chat_total_h - CHAT_VIEW_H;
    return max > 0 ? max : 0;
}

static void chat_scroll_by(int dy)
{
    chat_scroll += dy;
    int max = chat_max_scroll();
    if (chat_scroll > max)
        chat_scroll = max;
    if (chat_scroll < 0)
        chat_scroll = 0;
}

static void chat_measure_item(chat_item *item)
{
    if (item->kind == CK_USER) {
        int h = text_height(item->text, font_body, 566, 30);
        item->height = 10 + 22 + 4 + h + 12;
    } else if (item->kind == CK_ASSISTANT) {
        int h = text_height(item->text, font_body, 660, 30);
        item->height = 24 + h + 8;
    } else if (item->kind == CK_TOOL) {
        item->height = item->failed ? 54 : 34;
    } else if (item->kind == CK_FILE) {
        item->height = 34;
    } else if (item->kind == CK_ERROR) {
        int h = text_height(item->text, font_body, 620, 28);
        item->height = 12 + 26 + h + 12;
    } else if (item->kind == CK_REASONING) {
        if (!item->expanded) {
            item->height = 34;
        } else {
            int h = text_height(item->text, font_small, 650, 24);
            item->height = 34 + h + 10;
        }
    } else {
        int h = text_height(item->text, font_small, 660, 24);
        item->height = 10 + h;
    }
}

static void chat_recalc(void)
{
    chat_total_h = 20;
    for (int i = 0; i < chat_count; i++) {
        chat_measure_item(&chat_items[i]);
        chat_total_h += chat_items[i].height + 6;
    }
    int max = chat_max_scroll();
    if (chat_scroll > max)
        chat_scroll = max;
    if (chat_scroll < 0)
        chat_scroll = 0;
}

static int chat_add(chat_kind kind, char *text, char *detail, char *time, int failed);

/*
 * A follow-up sent while a turn runs is accepted at once but reaches the
 * transcript a moment later. Show the acknowledged text as Queued until the
 * real transcript item arrives.
 */
static void chat_ensure_queued(const char *text, const char *message_id)
{
    for (int i = 0; i < chat_count; i++) {
        if (message_id[0] && strcmp(chat_items[i].message_id, message_id) == 0)
            return;
    }
    char *copy = strdup(text);
    if (!copy)
        return;
    int before = chat_count;
    if (!chat_add(CK_USER, copy, NULL, "", 0))
        return;
    chat_items[before].queued = 1;
    copy_text(chat_items[before].message_id, sizeof(chat_items[before].message_id),
              message_id);
    if (chat_state == 3)
        chat_state = 1;
    chat_recalc();
    chat_scroll = chat_max_scroll();
}

static int chat_add(chat_kind kind, char *text, char *detail, char *time, int failed)
{
    if (!text || !text[0]) {
        free(text);
        free(detail);
        return 0;
    }
    if (chat_count >= MAX_CHAT_ITEMS) {
        free(text);
        free(detail);
        return 0;
    }
    chat_item *item = &chat_items[chat_count];
    memset(item, 0, sizeof(*item));
    item->kind = kind;
    item->text = text;
    item->detail = detail;
    item->failed = failed;
    if (time)
        copy_text(item->time, sizeof(item->time), time);
    chat_count++;
    return 1;
}

static char *first_line(const char *s)
{
    if (!s)
        return NULL;
    size_t n = strcspn(s, "\r\n");
    if (n > 180)
        n = 180;
    char *out = (char *)malloc(n + 1);
    if (!out)
        return NULL;
    memcpy(out, s, n);
    out[n] = 0;
    return out;
}

static void item_time_text(const char *js, jsmntok_t *t, int n, int obj, char *out,
                           size_t size)
{
    out[0] = 0;
    jsmntok_t *ts = obj_get(js, t, n, obj, "completedAt");
    if (!ts || ts->type != JSMN_STRING)
        ts = obj_get(js, t, n, obj, "startedAt");
    if (!ts || ts->type != JSMN_STRING)
        ts = obj_get(js, t, n, obj, "updatedAt");
    char iso[48];
    if (tok_str(js, ts, iso, sizeof(iso)) && iso[0])
        rel_time(iso, out, size);
}

static void parse_chat_item(const char *js, jsmntok_t *t, int n, int obj)
{
    jsmntok_t *ty = obj_get(js, t, n, obj, "type");
    char type[40];
    if (!tok_str(js, ty, type, sizeof(type)))
        return;

    char time[24];
    item_time_text(js, t, n, obj, time, sizeof(time));

    if (strcmp(type, "user_message") == 0 || strcmp(type, "assistant_message") == 0) {
        char *text = tok_unescape(js, obj_get(js, t, n, obj, "text"));
        if (!text)
            return;
        chat_kind kind = type[0] == 'u' ? CK_USER : CK_ASSISTANT;
        if (kind == CK_ASSISTANT)
            clean_markdown(text);
        int before = chat_count;
        chat_add(kind, text, NULL, time, 0);
        if (kind == CK_USER && chat_count > before)
            tok_str(js, obj_get(js, t, n, obj, "messageId"),
                    chat_items[before].message_id,
                    sizeof(chat_items[before].message_id));
        return;
    }

    if (strcmp(type, "command_execution") == 0) {
        char *label = tok_unescape(js, obj_get(js, t, n, obj, "title"));
        if (!label || !label[0]) {
            free(label);
            label = first_line(tok_unescape(js, obj_get(js, t, n, obj, "input")));
        }
        if (!label || !label[0]) {
            free(label);
            return;
        }
        if (label[0] == '-' || label[0] == '$')
            ; /* keep the command text as it is */
        int failed = 0;
        jsmntok_t *fail = obj_get(js, t, n, obj, "outputIndicatesFailure");
        if (fail && fail->type == JSMN_PRIMITIVE &&
            (fail->end - fail->start) == 4 && strncmp(js + fail->start, "true", 4) == 0)
            failed = 1;
        jsmntok_t *exit_code = obj_get(js, t, n, obj, "exitCode");
        if (exit_code && exit_code->type == JSMN_PRIMITIVE) {
            char buf[16];
            tok_str(js, exit_code, buf, sizeof(buf));
            if (buf[0] && atoi(buf) != 0)
                failed = 1;
        }
        char *detail = NULL;
        if (failed)
            detail = first_line(tok_unescape(js, obj_get(js, t, n, obj, "output")));
        chat_add(CK_TOOL, label, detail, time, failed);
        return;
    }

    if (strcmp(type, "dynamic_tool") == 0) {
        char *name = tok_unescape(js, obj_get(js, t, n, obj, "toolName"));
        char *label;
        if (name && name[0]) {
            if (strcmp(name, "execute") == 0) {
                free(name);
                label = strdup("Ran a tool");
            } else {
                size_t len = strlen(name) + 8;
                label = (char *)malloc(len);
                if (label)
                    snprintf(label, len, "%s tool", name);
                free(name);
            }
        } else {
            free(name);
            label = strdup("Tool call");
        }
        if (label)
            chat_add(CK_TOOL, label, NULL, time, 0);
        return;
    }

    if (strcmp(type, "file_change") == 0) {
        char *file = tok_unescape(js, obj_get(js, t, n, obj, "fileName"));
        if (!file || !file[0]) {
            free(file);
            return;
        }
        size_t len = strlen(file) + 12;
        char *label = (char *)malloc(len);
        if (label)
            snprintf(label, len, "Edited %s", file);
        free(file);
        char detail[48] = "";
        jsmntok_t *add = obj_get(js, t, n, obj, "additions");
        jsmntok_t *del = obj_get(js, t, n, obj, "deletions");
        char ab[16] = "", db[16] = "";
        tok_str(js, add, ab, sizeof(ab));
        tok_str(js, del, db, sizeof(db));
        if (ab[0] || db[0])
            snprintf(detail, sizeof(detail), "+%s -%s", ab[0] ? ab : "0", db[0] ? db : "0");
        chat_add(CK_FILE, label, detail[0] ? strdup(detail) : NULL, time, 0);
        return;
    }

    if (strcmp(type, "error") == 0) {
        jsmntok_t *failure = obj_get(js, t, n, obj, "failure");
        char *text = NULL;
        if (failure && failure->type == JSMN_OBJECT)
            text = tok_unescape(js, obj_get(js, t, n, (int)(failure - t), "message"));
        if (!text || !text[0]) {
            free(text);
            text = strdup("The agent reported an error.");
        }
        chat_add(CK_ERROR, text, NULL, time, 1);
        return;
    }

    if (strcmp(type, "system_notice") == 0 || strcmp(type, "notification") == 0) {
        jsmntok_t *msg = obj_get(js, t, n, obj, "message");
        if (!msg || msg->type != JSMN_STRING)
            msg = obj_get(js, t, n, obj, "summary");
        char *text = tok_unescape(js, msg);
        if (text)
            chat_add(CK_NOTICE, text, NULL, time, 0);
        return;
    }

    if (strcmp(type, "run_interrupt_request") == 0 ||
        strcmp(type, "run_interrupt_result") == 0) {
        char *text = tok_unescape(js, obj_get(js, t, n, obj, "message"));
        if (text)
            chat_add(CK_NOTICE, text, NULL, time, 0);
        return;
    }

    if (strcmp(type, "web_search") == 0 || strcmp(type, "file_search") == 0) {
        jsmntok_t *patterns = obj_get(js, t, n, obj, "patterns");
        char *what = NULL;
        if (patterns && patterns->type == JSMN_ARRAY) {
            jsmntok_t *first = patterns + 1;
            if (first->type == JSMN_STRING)
                what = tok_unescape(js, first);
        }
        if (!what)
            what = tok_unescape(js, obj_get(js, t, n, obj, "pattern"));
        size_t len = strlen(what ? what : "") + 32;
        char *label = (char *)malloc(len);
        if (label)
            snprintf(label, len, "%s %s",
                     type[0] == 'w' ? "Searched the web for" : "Searched files for",
                     what && what[0] ? what : "text");
        free(what);
        if (label)
            chat_add(CK_TOOL, label, NULL, time, 0);
        return;
    }

    if (strcmp(type, "proposed_plan") == 0) {
        char *text = tok_unescape(js, obj_get(js, t, n, obj, "markdown"));
        if (text) {
            clean_markdown(text);
            chat_add(CK_ASSISTANT, text, NULL, time, 0);
        }
        return;
    }

    if (strcmp(type, "reasoning") == 0) {
        char *text = tok_unescape(js, obj_get(js, t, n, obj, "text"));
        if (!text)
            return;
        if (strlen(text) > 4000) {
            text[3997] = 0;
            strcat(text, "...");
        }
        chat_add(CK_REASONING, text, NULL, time, 0);
        return;
    }
}

static int http_get_thread(const char *url, char *out, size_t cap)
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
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "t3reader-pb629/0.3");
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

static int http_post_api(const char *url, const char *body, char *out, size_t cap)
{
    CURL *curl = curl_easy_init();
    if (!curl)
        return -1;
    out[0] = 0;
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Accept: application/json");
    headers = curl_slist_append(headers, "Content-Type: application/json");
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
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body ? body : "");
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)(body ? strlen(body) : 0));
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "t3reader-pb629/0.3");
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

static void fetch_transcript(const char *thread_id)
{
    chat_clear();
    chat_state = 0;
    chat_error[0] = 0;
    chat_status[0] = 0;
    redraw();

    if (!app.base[0] || !app.token[0] || !thread_id[0]) {
        chat_state = 2;
        copy_text(chat_error, sizeof(chat_error), "No server is saved on this reader.");
        redraw();
        return;
    }

    char url[600];
    snprintf(url, sizeof(url), "%s/api/orchestration/threads/%s/transcript", app.base,
             thread_id);
    char *body = (char *)malloc(CHAT_MAX_BODY);
    if (!body) {
        chat_state = 2;
        copy_text(chat_error, sizeof(chat_error), "Not enough memory for this thread.");
        redraw();
        return;
    }
    int code = http_get_thread(url, body, CHAT_MAX_BODY);
    if (code != 200) {
        free(body);
        chat_state = 2;
        if (code < 0)
            snprintf(chat_error, sizeof(chat_error),
                     "No network to the server (error %d).", -code);
        else
            snprintf(chat_error, sizeof(chat_error),
                     "The server could not send this thread (HTTP %d).", code);
        redraw();
        return;
    }

    const int max_tokens = 400000;
    jsmntok_t *t = (jsmntok_t *)malloc(sizeof(jsmntok_t) * (size_t)max_tokens);
    if (!t) {
        free(body);
        chat_state = 2;
        copy_text(chat_error, sizeof(chat_error), "Not enough memory for this thread.");
        redraw();
        return;
    }
    jsmn_parser parser;
    jsmn_init(&parser);
    int n = jsmn_parse(&parser, body, strlen(body), t, max_tokens);
    if (n < 1) {
        free(t);
        free(body);
        chat_state = 2;
        copy_text(chat_error, sizeof(chat_error), "The server sent a transcript the reader cannot read.");
        redraw();
        return;
    }

    jsmntok_t *items = top_key(body, t, n, "items");
    if (items && items->type == JSMN_ARRAY) {
        int ai = (int)(items - t);
        for (int i = ai + 1; i < n && t[i].start < items->end; i++) {
            if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
                continue;
            jsmntok_t *inside = obj_get(body, t, n, i, "item");
            if (!inside || inside->type != JSMN_OBJECT)
                continue;
            parse_chat_item(body, t, n, (int)(inside - t));
        }
    }
    free(t);
    free(body);

    chat_recalc();
    if (chat_count == 0) {
        chat_state = 3;
    } else {
        chat_state = 1;
        chat_scroll = chat_max_scroll();
    }
    redraw();
}

static void make_uuid(char *out)
{
    unsigned char b[16];
    int ok = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        ok = fread(b, 1, sizeof(b), f) == sizeof(b);
        fclose(f);
    }
    if (!ok) {
        unsigned long seed = (unsigned long)time(NULL) ^ (unsigned long)getpid();
        for (int i = 0; i < 16; i++)
            b[i] = (unsigned char)(seed >> ((i % 8) * 8));
    }
    b[6] = (unsigned char)((b[6] & 0x0f) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3f) | 0x80);
    snprintf(out, 37,
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10],
             b[11], b[12], b[13], b[14], b[15]);
}

static void random_bytes(unsigned char *out, size_t n)
{
    size_t got = 0;
    FILE *f = fopen("/dev/urandom", "rb");
    if (f) {
        got = fread(out, 1, n, f);
        fclose(f);
    }
    for (size_t i = got; i < n; i++)
        out[i] = (unsigned char)(time(NULL) * 31 + (long)i * 97 + getpid());
}

static int ws_wait(CURL *curl, short events, int ms)
{
    curl_socket_t sock = CURL_SOCKET_BAD;
    curl_easy_getinfo(curl, CURLINFO_ACTIVESOCKET, &sock);
    if (sock == CURL_SOCKET_BAD)
        return 0;
    struct pollfd pfd;
    pfd.fd = sock;
    pfd.events = events;
    pfd.revents = 0;
    return poll(&pfd, 1, ms) > 0;
}

static int ws_raw_send(CURL *curl, const void *data, size_t len)
{
    const char *p = (const char *)data;
    size_t off = 0;
    time_t deadline = time(NULL) + 15;
    while (off < len) {
        size_t sent = 0;
        CURLcode rc = curl_easy_send(curl, p + off, len - off, &sent);
        if (rc == CURLE_AGAIN) {
            if (time(NULL) >= deadline)
                return 0;
            ws_wait(curl, POLLOUT, 500);
            continue;
        }
        if (rc != CURLE_OK || sent == 0)
            return 0;
        off += sent;
    }
    return 1;
}

/* -1 = nothing yet, 0 = closed or error, 1 = bytes received. */
static int ws_raw_recv(CURL *curl, char *buf, size_t cap, size_t *got, int wait_ms)
{
    *got = 0;
    if (!ws_wait(curl, POLLIN, wait_ms))
        return -1;
    CURLcode rc = curl_easy_recv(curl, buf, cap, got);
    if (rc == CURLE_AGAIN)
        return -1;
    if (rc != CURLE_OK)
        return 0;
    return *got > 0 ? 1 : 0;
}

/* A client frame must be masked. Control frames use the same form. */
static int ws_send_frame(CURL *curl, int opcode, const char *payload, size_t len)
{
    unsigned char hdr[14];
    int h = 0;
    hdr[h++] = (unsigned char)(0x80 | opcode);
    if (len < 126) {
        hdr[h++] = (unsigned char)(0x80 | len);
    } else if (len <= 65535) {
        hdr[h++] = (unsigned char)(0x80 | 126);
        hdr[h++] = (unsigned char)((len >> 8) & 0xff);
        hdr[h++] = (unsigned char)(len & 0xff);
    } else {
        hdr[h++] = (unsigned char)(0x80 | 127);
        for (int i = 7; i >= 0; i--)
            hdr[h++] = (unsigned char)((len >> (i * 8)) & 0xff);
    }
    unsigned char mask[4];
    random_bytes(mask, 4);
    memcpy(hdr + h, mask, 4);
    h += 4;
    unsigned char *buf = (unsigned char *)malloc(h + len);
    if (!buf)
        return 0;
    memcpy(buf, hdr, (size_t)h);
    for (size_t i = 0; i < len; i++)
        buf[h + i] = (unsigned char)payload[i] ^ mask[i & 3];
    int ok = ws_raw_send(curl, buf, (size_t)h + len);
    free(buf);
    return ok;
}

/*
 * The device libcurl is built without the ws/wss protocols. It does speak
 * HTTPS, so open a TLS connection with CONNECT_ONLY and do the WebSocket
 * upgrade and framing here.
 */
static int ws_open(CURL *curl, const char *host, const char *path, char *err,
                   size_t err_size)
{
    char url[4600];
    snprintf(url, sizeof(url), "%s%s", app.base, path);
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "User-Agent: t3reader-pb629/0.4");
    if (app.gate_name[0] && app.gate_value[0]) {
        char gate[400];
        snprintf(gate, sizeof(gate), "%s: %s", app.gate_name, app.gate_value);
        headers = curl_slist_append(headers, gate);
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_CAINFO, CA_BUNDLE);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(curl, CURLOPT_SSL_ENABLE_ALPN, 0L);
    CURLcode rc = curl_easy_perform(curl);
    curl_slist_free_all(headers);
    if (rc != CURLE_OK) {
        snprintf(err, err_size, "could not connect to the server (%s)",
                 curl_easy_strerror(rc));
        return 0;
    }

    unsigned char keyraw[16];
    random_bytes(keyraw, sizeof(keyraw));
    char key[32];
    base64_encode(keyraw, (int)sizeof(keyraw), key);
    char req[8192];
    int n = snprintf(req, sizeof(req),
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "Sec-WebSocket-Version: 13\r\n",
                     path, host, key);
    if (app.gate_name[0] && app.gate_value[0] && n > 0 && n < (int)sizeof(req))
        n += snprintf(req + n, sizeof(req) - (size_t)n, "%s: %s\r\n",
                      app.gate_name, app.gate_value);
    if (n <= 0 || n >= (int)sizeof(req) - 3) {
        copy_text(err, err_size, "the WebSocket request is too long");
        return 0;
    }
    n += snprintf(req + n, sizeof(req) - (size_t)n, "\r\n");
    if (!ws_raw_send(curl, req, (size_t)n)) {
        copy_text(err, err_size, "the WebSocket request did not leave the reader");
        return 0;
    }

    char resp[8192];
    size_t used = 0;
    resp[0] = 0;
    int status_ok = 0;
    time_t deadline = time(NULL) + 12;
    while (time(NULL) < deadline) {
        char *hend = strstr(resp, "\r\n\r\n");
        if (hend) {
            status_ok = (strncmp(resp, "HTTP/1.", 7) == 0 && strstr(resp, " 101 ") != NULL);
            if (!status_ok) {
                char line[120];
                size_t l = 0;
                while (l + 1 < sizeof(line) && resp[l] && resp[l] != '\r' && resp[l] != '\n') {
                    line[l] = resp[l];
                    l++;
                }
                line[l] = 0;
                snprintf(err, err_size, "the server refused the socket (%s)", line);
                return 0;
            }
            break;
        }
        if (used + 1 >= sizeof(resp)) {
            copy_text(err, err_size, "the WebSocket answer is too long");
            return 0;
        }
        size_t got = 0;
        int r = ws_raw_recv(curl, resp + used, sizeof(resp) - used - 1, &got, 1000);
        if (r < 0)
            continue;
        if (r == 0) {
            copy_text(err, err_size, "the server closed the socket during the upgrade");
            return 0;
        }
        used += got;
        resp[used] = 0;
    }
    if (!status_ok) {
        copy_text(err, err_size, "the server did not answer the WebSocket upgrade");
        return 0;
    }

    /* Bytes after the header are already WebSocket frames. */
    char *hend = strstr(resp, "\r\n\r\n");
    size_t prelen = used - (size_t)(hend + 4 - resp);
    if (prelen) {
        /* Keep them in the caller's read buffer through a small static handoff. */
        memmove(resp, hend + 4, prelen);
        resp[prelen] = 0;
        used = prelen;
    } else {
        used = 0;
    }
    /* A short upgrade answer cannot carry a whole Exit here, so drop stray bytes. */
    (void)used;
    return 1;
}

/* A one-shot WebSocket call: ticket, TLS upgrade, dispatch, read the Exit. */
static int ws_dispatch_message(const char *thread_id, const char *text, char *message_id,
                               size_t message_id_size, char *err, size_t err_size)
{
    message_id[0] = 0;
    err[0] = 0;
    char request[8192];
    char *out = (char *)malloc(65536);
    if (!out) {
        copy_text(err, err_size, "not enough memory");
        return 0;
    }
    char url[520];
    snprintf(url, sizeof(url), "%s/api/auth/websocket-ticket/rpc", app.base);
    int code = http_post_api(url, "", out, 65536);
    if (code != 200) {
        free(out);
        if (code < 0)
            snprintf(err, err_size, "could not get a WebSocket ticket (error %d)", -code);
        else
            snprintf(err, err_size, "could not get a WebSocket ticket (HTTP %d)", code);
        return 0;
    }
    jsmntok_t tokens[512];
    int count = json_parse(out, tokens);
    char ticket[1200] = "";
    if (count > 0)
        json_string(out, tokens, count, "ticket", ticket, sizeof(ticket));
    free(out);
    if (!ticket[0]) {
        copy_text(err, err_size, "the server sent no WebSocket ticket");
        return 0;
    }

    char host[520];
    const char *p = app.base;
    if (strncmp(p, "https://", 8) == 0)
        p += 8;
    else if (strncmp(p, "http://", 7) == 0)
        p += 7;
    snprintf(host, sizeof(host), "%s", p);
    for (char *q = host; *q; q++)
        if (*q == '/') {
            *q = 0;
            break;
        }
    char enc_ticket[3600];
    if (!url_encode(ticket, enc_ticket, sizeof(enc_ticket))) {
        copy_text(err, err_size, "the WebSocket ticket is too long");
        return 0;
    }
    char path[4600];
    snprintf(path, sizeof(path), "/ws?orchestrationProtocol=2&wsTicket=%s", enc_ticket);

    CURL *curl = curl_easy_init();
    if (!curl) {
        copy_text(err, err_size, "could not start the WebSocket");
        return 0;
    }
    if (!ws_open(curl, host, path, err, err_size)) {
        curl_easy_cleanup(curl);
        return 0;
    }

    char command_id[40], new_message_id[40];
    make_uuid(command_id);
    make_uuid(new_message_id);
    copy_text(message_id, message_id_size, new_message_id);
    size_t esc_size = strlen(text) * 6 + 256;
    char *escaped = (char *)malloc(esc_size);
    if (!escaped) {
        snprintf(err, err_size, "not enough memory");
        curl_easy_cleanup(curl);
        return 0;
    }
    json_escape(text, escaped, esc_size);
    snprintf(request, sizeof(request),
             "{\"_tag\":\"Request\",\"id\":\"1\","
             "\"tag\":\"orchestration.dispatchCommand\",\"payload\":{"
             "\"type\":\"message.dispatch\",\"commandId\":\"%s\","
             "\"createdBy\":\"user\",\"creationSource\":\"mobile\","
             "\"threadId\":\"%s\",\"messageId\":\"%s\",\"text\":\"%s\","
             "\"attachments\":[],\"dispatchMode\":{\"type\":\"start_immediately\"}},"
             "\"headers\":[]}",
             command_id, thread_id, new_message_id, escaped);
    free(escaped);

    if (!ws_send_frame(curl, 1, request, strlen(request))) {
        snprintf(err, err_size, "the message did not leave the reader");
        curl_easy_cleanup(curl);
        return 0;
    }

    char rbuf[65536];
    char accum[65536];
    size_t used = 0;
    size_t accum_len = 0;
    int success = 0;
    int answered = 0;
    time_t deadline = time(NULL) + 25;
    while (!answered && time(NULL) < deadline) {
        int progress = 1;
        while (progress && !answered) {
            progress = 0;
            if (used < 2)
                break;
            unsigned char b0 = (unsigned char)rbuf[0];
            unsigned char b1 = (unsigned char)rbuf[1];
            int fin = b0 & 0x80;
            int opcode = b0 & 0x0f;
            size_t len = b1 & 0x7f;
            size_t h = 2;
            if (len == 126) {
                if (used < 4)
                    break;
                len = ((size_t)(unsigned char)rbuf[2] << 8) | (unsigned char)rbuf[3];
                h = 4;
            } else if (len == 127) {
                if (used < 10)
                    break;
                len = 0;
                for (int i = 0; i < 8; i++)
                    len = (len << 8) | (unsigned char)rbuf[2 + i];
                h = 10;
            }
            if (b1 & 0x80) {
                if (used < h + 4)
                    break;
                h += 4;
            }
            if (len > sizeof(rbuf) || used < h + len)
                break;
            unsigned char *pay = (unsigned char *)rbuf + h;
            if (opcode == 9) {
                ws_send_frame(curl, 10, (const char *)pay, len);
            } else if (opcode == 8) {
                answered = 1;
                copy_text(err, err_size, "the server closed the socket");
            } else if (opcode == 1 || opcode == 0) {
                if (accum_len + len < sizeof(accum)) {
                    memcpy(accum + accum_len, pay, len);
                    accum_len += len;
                    accum[accum_len] = 0;
                }
                if (fin) {
                    if (strstr(accum, "\"Exit\"") &&
                        strstr(accum, "\"requestId\":\"1\"")) {
                        answered = 1;
                        if (strstr(accum, "\"exit\":{\"_tag\":\"Success\"")) {
                            success = 1;
                        } else {
                            jsmntok_t et[2048];
                            int ec = json_parse(accum, et);
                            char msg[200] = "";
                            if (ec > 0)
                                json_string(accum, et, ec, "message", msg, sizeof(msg));
                            if (msg[0])
                                snprintf(err, err_size, "%s", msg);
                            else
                                copy_text(err, err_size, "the server refused the message");
                        }
                    }
                    accum_len = 0;
                }
            }
            memmove(rbuf, rbuf + h + len, used - (h + len));
            used -= h + len;
            progress = 1;
        }
        if (answered)
            break;
        if (used > sizeof(rbuf) - 8192) {
            copy_text(err, err_size, "the socket reply is too long");
            break;
        }
        size_t got = 0;
        int r = ws_raw_recv(curl, rbuf + used, sizeof(rbuf) - used, &got, 1000);
        if (r < 0)
            continue;
        if (r == 0) {
            copy_text(err, err_size, "the server closed the socket");
            break;
        }
        used += got;
    }
    if (!answered && !err[0])
        copy_text(err, err_size, "the server did not answer in time");
    ws_send_frame(curl, 8, "", 0);
    curl_easy_cleanup(curl);

    if (success)
        return 1;
    if (!err[0])
        copy_text(err, err_size, "the server did not accept the message");
    return 0;
}

static void close_thread(void)
{
    chat_clear();
    chat_error[0] = 0;
    chat_status[0] = 0;
    chat_sending = 0;
    app.status = ST_CONNECTED;
    scroll_y = list_scroll_saved;
    redraw();
}

static void open_thread(int index)
{
    if (index < 0 || index >= thread_count)
        return;
    cur_thread = threads[index];
    cur_valid = 1;
    list_scroll_saved = scroll_y;
    chat_scroll = 0;
    app.status = ST_THREAD;
    fetch_transcript(cur_thread.id);
}

static void composer_done(char *text)
{
    if (app.status != ST_THREAD)
        return;
    if (!text || !text[0]) {
        redraw();
        return;
    }
    chat_sending = 1;
    copy_text(chat_status, sizeof(chat_status), "Sending your message...");
    redraw();

    char err[220];
    char mid[40] = "";
    int ok = ws_dispatch_message(cur_thread.id, text, mid, sizeof(mid), err, sizeof(err));
    chat_sending = 0;
    if (ok) {
        copy_text(chat_status, sizeof(chat_status),
                  "Sent. The server is adding it to the thread...");
        redraw();
        /* The turn queue records the message a moment after the reply. */
        sleep(2);
        fetch_transcript(cur_thread.id);
        int queued = 0;
        if (chat_state == 1 || chat_state == 3) {
            int found = 0;
            for (int i = 0; i < chat_count; i++) {
                if (mid[0] && strcmp(chat_items[i].message_id, mid) == 0) {
                    found = 1;
                    break;
                }
            }
            if (!found) {
                chat_ensure_queued(text, mid);
                queued = 1;
            }
        }
        copy_text(chat_status, sizeof(chat_status),
                  queued ? "Message queued. It will run after the current turn."
                         : "Message sent.");
        redraw();
    } else {
        snprintf(chat_status, sizeof(chat_status), "Not sent: %s.", err);
        redraw();
    }
}

static char composer_buf[1100];

static void open_composer_keyboard(void)
{
    if (app.status != ST_THREAD || chat_sending || chat_state == 0 || chat_state == 2)
        return;
    copy_text(composer_buf, sizeof(composer_buf), "");
    OpenKeyboard("Write a message", composer_buf, sizeof(composer_buf) - 1, 0,
                 composer_done);
}

static ibitmap *load_icon_one(const char *dir, const char *name,
                              const unsigned char *data, unsigned int len,
                              const char *suffix)
{
    char path[300];
    snprintf(path, sizeof(path), "%s/%s%s.png", dir, name, suffix);
    FILE *f = fopen(path, "rb");
    int need = 1;
    if (f) {
        fseek(f, 0, SEEK_END);
        long size = ftell(f);
        fclose(f);
        need = size != (long)len;
    }
    if (need) {
        f = fopen(path, "wb");
        if (f) {
            fwrite(data, 1, len, f);
            fclose(f);
        }
    }
    return LoadPNGStretch(path, 48, 48, 1, 1);
}

static void load_icons(void)
{
    char dir[180];
    snprintf(dir, sizeof(dir), "%s/icons", APP_DIR);
    mkdir(dir, 0777);
    for (int i = 0; i < IC_COUNT; i++) {
        icon_bmps[i] = load_icon_one(dir, ICON_TABLE[i].name, ICON_TABLE[i].data,
                                     ICON_TABLE[i].len, "");
        icon_bmps_w[i] = load_icon_one(dir, ICON_TABLE_W[i].name,
                                       ICON_TABLE_W[i].data, ICON_TABLE_W[i].len, "_w");
        icon_bmps_g[i] = load_icon_one(dir, ICON_TABLE_G[i].name,
                                       ICON_TABLE_G[i].data, ICON_TABLE_G[i].len, "_g");
        icon_bmps_lg[i] = load_icon_one(dir, ICON_TABLE_LG[i].name,
                                        ICON_TABLE_LG[i].data, ICON_TABLE_LG[i].len, "_lg");
    }
}

static void draw_icon(int idx, int x, int y, int size)
{
    ibitmap *bmp = NULL;
    if (idx >= 0 && idx < IC_COUNT)
        bmp = ui_dark ? icon_bmps_w[idx] : icon_bmps[idx];
    if (bmp)
        StretchBitmap(x, y, size, size, bmp, 0);
}

static void draw_icon_soft(int idx, int x, int y, int size)
{
    ibitmap *bmp = NULL;
    if (idx >= 0 && idx < IC_COUNT)
        bmp = ui_dark ? icon_bmps_lg[idx] : icon_bmps_g[idx];
    if (bmp)
        StretchBitmap(x, y, size, size, bmp, 0);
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
    SetFont(font_status, COL_2);
    DrawTextRect(tx, y, 400, 46, title, ALIGN_LEFT | VALIGN_MIDDLE);
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", count);
    SetFont(font_body, COL_2);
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
    DrawLine(x + r, y, x + w - r, y, COL_FG);
    DrawLine(x + r, y + h, x + w - r, y + h, COL_FG);
    DrawLine(x, y + r, x, y + h - r, COL_FG);
    DrawLine(x + w, y + r, x + w, y + h - r, COL_FG);
    DrawCircleQuarter(x + r, y + r, r, ROUND_TOP_LEFT, 1, COL_FG, COL_BG);
    DrawCircleQuarter(x + w - r, y + r, r, ROUND_TOP_RIGHT, 1, COL_FG, COL_BG);
    DrawCircleQuarter(x + r, y + h - r, r, ROUND_BOTTOM_LEFT, 1, COL_FG, COL_BG);
    DrawCircleQuarter(x + w - r, y + h - r, r, ROUND_BOTTOM_RIGHT, 1, COL_FG, COL_BG);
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
    draw_centered(44, y + 20, 46, 46, ini, font_body, COL_FG);
    SetFont(font_small, COL_2);
    char pfit[140];
    fit_text(r->project, 420, pfit, sizeof(pfit));
    DrawTextRect(104, y + 22, 430, 26, pfit, ALIGN_LEFT | VALIGN_TOP);
    char rel[40];
    if (r->working) {
        elapsed_text(r->started, rel, sizeof(rel));
        draw_icon(IC_CIRCLE_DASHED, 552, y + 23, 20);
        SetFont(font_small, COL_2);
        DrawTextRect(578, y + 22, 140, 26, rel, ALIGN_LEFT | VALIGN_TOP);
    } else {
        rel_time(r->updated, rel, sizeof(rel));
        DrawTextRect(540, y + 22, 170, 26, rel, ALIGN_RIGHT | VALIGN_TOP);
    }
    SetFont(font_body, COL_FG);
    char fit[200];
    fit_text(r->title, 650, fit, sizeof(fit));
    DrawTextRect(44, y + 78, 650, 32, fit, ALIGN_LEFT | VALIGN_TOP);
    draw_icon(IC_MONITOR, 44, y + 118, 22);
    SetFont(font_small, COL_2);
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
    draw_centered(40, y + 7, 36, 36, ini, font_small, COL_FG);
    SetFont(font_body, COL_FG);
    char fit[80];
    fit_text(r->title, 380, fit, sizeof(fit));
    DrawTextRect(88, y + 11, 390, 30, fit, ALIGN_LEFT | VALIGN_TOP);
    if (undo) {
        draw_icon(IC_UNDO, 492, y + 13, 22);
        SetFont(font_small, COL_2);
        DrawTextRect(520, y + 11, 100, 28, "Un-Settle", ALIGN_LEFT | VALIGN_TOP);
    }
    char rel[40];
    rel_time(r->updated, rel, sizeof(rel));
    SetFont(font_small, COL_2);
    DrawTextRect(590, y + 11, 120, 28, rel, ALIGN_RIGHT | VALIGN_TOP);
}

static void draw_topbar(void)
{
    int w = ScreenWidth();
    FillArea(0, 0, w, 96, COL_BG);
    if (icon)
        StretchBitmap(24, 18, 56, 56, icon, 0);
    draw_round_rect(100, 26, 350, 50, 10);
    draw_icon(IC_SEARCH, 112, 38, 26);
    SetFont(font_body, COL_2);
    DrawTextRect(148, 26 + (50 - font_body->height) / 2, 290, font_body->height,
                 search_query[0] ? search_query
                                 : (filter_project[0] ? filter_label : "Search for threads"),
                 ALIGN_LEFT | VALIGN_TOP);
    draw_icon(filter_project[0] ? IC_FOLDER_OPEN : IC_FOLDER, 512, 32, 36);
    draw_icon(IC_PEN, 574, 32, 36);
    draw_icon(IC_REFRESH, 636, 32, 36);
    draw_icon(IC_SETTINGS, 698, 32, 36);
}

static void draw_chat_item(chat_item *item, int y)
{
    int w = ScreenWidth();
    if (item->kind == CK_USER) {
        int bx = 104, bw = 630;
        draw_round_rect(bx, y, bw, item->height, 14);
        SetFont(font_small, COL_2);
        char label[64];
        if (item->queued)
            copy_text(label, sizeof(label), "You  ·  Queued");
        else if (item->time[0])
            snprintf(label, sizeof(label), "You  ·  %s", item->time);
        else
            copy_text(label, sizeof(label), "You");
        DrawTextRect(bx + 16, y + 10, bw - 32, 22, label, ALIGN_LEFT | VALIGN_TOP);
        draw_wrapped(item->text, font_body, COL_FG, bx + 16, y + 36, bw - 32, 30,
                     y + item->height - 8);
        return;
    }
    if (item->kind == CK_ASSISTANT) {
        SetFont(font_small, COL_2);
        char label[64];
        if (item->time[0])
            snprintf(label, sizeof(label), "T3  ·  %s", item->time);
        else
            copy_text(label, sizeof(label), "T3");
        DrawTextRect(32, y + 2, w - 64, 22, label, ALIGN_LEFT | VALIGN_TOP);
        draw_wrapped(item->text, font_body, COL_FG, 32, y + 26, w - 64, 30,
                     y + item->height);
        return;
    }
    if (item->kind == CK_TOOL) {
        draw_icon(IC_TERMINAL, 30, y + 6, 22);
        SetFont(font_small, COL_2);
        char fit[400];
        fit_text(item->text, 620, fit, sizeof(fit));
        DrawTextRect(60, y + 4, 650, 26, fit, ALIGN_LEFT | VALIGN_TOP);
        if (item->failed && item->detail) {
            SetFont(font_small, COL_2);
            fit_text(item->detail, 620, fit, sizeof(fit));
            DrawTextRect(60, y + 30, 650, 22, fit, ALIGN_LEFT | VALIGN_TOP);
        }
        return;
    }
    if (item->kind == CK_FILE) {
        draw_icon(IC_PEN, 30, y + 6, 22);
        SetFont(font_small, COL_2);
        char label[220];
        fit_text(item->text, 500, label, sizeof(label));
        DrawTextRect(60, y + 4, 520, 26, label, ALIGN_LEFT | VALIGN_TOP);
        if (item->detail && item->detail[0]) {
            SetFont(font_small, COL_LINE);
            DrawTextRect(590, y + 4, 120, 26, item->detail, ALIGN_RIGHT | VALIGN_TOP);
        }
        return;
    }
    if (item->kind == CK_ERROR) {
        draw_round_rect(24, y, 710, item->height, 12);
        draw_icon(IC_ALERT, 40, y + 12, 26);
        SetFont(font_small, COL_2);
        DrawTextRect(76, y + 10, 620, 22, "Error", ALIGN_LEFT | VALIGN_TOP);
        draw_wrapped(item->text, font_body, COL_FG, 76, y + 38, 620, 28,
                     y + item->height - 8);
        return;
    }
    if (item->kind == CK_REASONING) {
        draw_icon_soft(IC_BRAIN, 30, y + 6, 22);
        SetFont(font_small, COL_2);
        DrawTextRect(60, y + 4, 360, 26, "Thinking", ALIGN_LEFT | VALIGN_TOP);
        draw_icon_soft(item->expanded ? IC_CHEV_D : IC_CHEV_R, 704, y + 6, 22);
        if (item->expanded)
            draw_wrapped(item->text, font_small, COL_2, 60, y + 34, 650, 24,
                         y + item->height - 6);
        return;
    }
    draw_wrapped(item->text, font_small, COL_2, 32, y + 6, w - 64, 24,
                 y + item->height);
}

static void draw_thread_header(void)
{
    int w = ScreenWidth();
    FillArea(0, 0, w, 100, COL_BG);
    draw_icon(IC_ARROW_LEFT, 24, 22, 40);
    draw_icon(IC_REFRESH, 696, 28, 30);

    SetFont(font_status, COL_FG);
    char title[220];
    fit_text(cur_valid ? cur_thread.title : "Thread", 580, title, sizeof(title));
    DrawTextRect(82, 6, 590, 42, title, ALIGN_LEFT | VALIGN_TOP);

    SetFont(font_small, COL_2);
    char meta[260];
    if (cur_valid && cur_thread.working) {
        char elapsed[40];
        elapsed_text(cur_thread.started, elapsed, sizeof(elapsed));
        snprintf(meta, sizeof(meta), "%s  ·  %s  ·  %s", cur_thread.project,
                 cur_thread.machine, elapsed);
    } else if (cur_valid) {
        snprintf(meta, sizeof(meta), "%s  ·  %s", cur_thread.project,
                 cur_thread.machine);
    } else {
        meta[0] = 0;
    }
    char mfit[260];
    fit_text(meta, 500, mfit, sizeof(mfit));
    DrawTextRect(84, 50, 510, 22, mfit, ALIGN_LEFT | VALIGN_TOP);

    if (cur_valid) {
        char rel[40];
        rel_time(cur_thread.updated, rel, sizeof(rel));
        if (rel[0])
            DrawTextRect(530, 50, 140, 22, rel, ALIGN_RIGHT | VALIGN_TOP);
    }
    DrawLine(24, 94, 734, 94, COL_LINE);
}

static void draw_thread(void)
{
    int w = ScreenWidth();
    clear_canvas();
    draw_thread_header();

    if (chat_state == 0) {
        draw_centered(0, 380, w, 40, "Loading transcript...", font_body, COL_2);
    } else if (chat_state == 2) {
        draw_icon(IC_ALERT, (w - 40) / 2, 300, 40);
        char fit[240];
        fit_text(chat_error[0] ? chat_error : "Could not load this thread.", 640, fit,
                 sizeof(fit));
        draw_centered(0, 354, w, 30, fit, font_body, COL_2);
        draw_button(250, 430, 258, 60, "Try again");
    } else if (chat_state == 3) {
        draw_centered(0, 366, w, 44, "No messages yet.", font_status, COL_FG);
        draw_centered(0, 424, w, 30, "Tap the reply row below to send the first message.",
                      font_small, COL_2);
    } else {
        int y = CHAT_VIEW_TOP + 10 - chat_scroll;
        reason_count = 0;
        SetClip(0, CHAT_VIEW_TOP, w, CHAT_VIEW_H);
        for (int i = 0; i < chat_count; i++) {
            int h = chat_items[i].height;
            if (y + h >= CHAT_VIEW_TOP && y <= CHAT_VIEW_BOTTOM) {
                draw_chat_item(&chat_items[i], y);
                if (chat_items[i].kind == CK_REASONING && reason_count < MAX_CHAT_ITEMS) {
                    reason_y[reason_count] = y;
                    reason_h[reason_count] = h;
                    reason_idx[reason_count] = i;
                    reason_count++;
                }
            }
            y += h + 6;
        }
        if (cur_valid && cur_thread.working && y > CHAT_VIEW_TOP && y < CHAT_VIEW_BOTTOM) {
            char elapsed[40];
            elapsed_text(cur_thread.started, elapsed, sizeof(elapsed));
            draw_icon(IC_CIRCLE_DASHED, 32, y + 4, 22);
            SetFont(font_small, COL_2);
            DrawTextRect(62, y + 2, 300, 26, elapsed, ALIGN_LEFT | VALIGN_TOP);
        }
        SetClip(0, 0, w, ScreenHeight());
    }

    if (chat_total_h > CHAT_VIEW_H) {
        int track = 750, top = 110;
        int thumb = track * CHAT_VIEW_H / chat_total_h;
        if (thumb < 40)
            thumb = 40;
        for (int dot = top; dot < top + track; dot += 10)
            FillArea(746, dot, 3, 4, COL_LINE);
        int max = chat_max_scroll();
        if (max < 1)
            max = 1;
        int pos = top + chat_scroll * (track - thumb) / max;
        FillArea(744, pos, 6, thumb, COL_FG);
    }

    if (chat_status[0]) {
        SetFont(font_small, COL_2);
        char fit[300];
        fit_text(chat_status, 710, fit, sizeof(fit));
        DrawTextRect(24, 876, 710, 22, fit, ALIGN_LEFT | VALIGN_TOP);
    }

    draw_round_rect(24, COMPOSER_Y, 710, COMPOSER_H, 12);
    draw_icon(IC_PEN, 38, COMPOSER_Y + 14, 28);
    const char *hint = chat_sending ? "Sending..."
                        : chat_state == 2 ? "Reply is not available"
                                          : "Write a reply...";
    SetFont(font_body, COL_2);
    DrawTextRect(80, COMPOSER_Y + (COMPOSER_H - font_body->height) / 2, 620,
                 font_body->height, hint, ALIGN_LEFT | VALIGN_TOP);

    FullUpdate();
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
    clear_canvas();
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
                card_h[card_count] = 150;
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
                card_h[card_count] = 150;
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
                if (card_count < MAX_THREADS) {
                    card_y[card_count] = y;
                    card_thread[card_count] = i;
                    card_h[card_count] = 50;
                    card_count++;
                }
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
                if (card_count < MAX_THREADS) {
                    card_y[card_count] = y;
                    card_thread[card_count] = i;
                    card_h[card_count] = 50;
                    card_count++;
                }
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
        FillArea(746, dot, 3, 4, COL_FG);
    if (content_height > 900) {
        int track = 860, top = 110;
        int thumb = track * 900 / content_height;
        if (thumb < 40)
            thumb = 40;
        int max_scroll = content_height - 900;
        if (max_scroll < 1)
            max_scroll = 1;
        int pos = top + scroll_y * (track - thumb) / max_scroll;
        FillArea(744, pos, 6, thumb, COL_FG);
    }
    FullUpdate();
}

static void draw_project_row(int y, const char *label, const char *id, int selected)
{
    draw_round_rect(24, y, 710, 56, 10);
    SetFont(font_body, COL_FG);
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
    clear_canvas();
    draw_icon(IC_ARROW_LEFT, 24, 24, 40);
    SetFont(font_title, COL_FG);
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
    FillArea(0, 96, ScreenWidth(), 44, COL_BG);
    SetFont(font_body, COL_2);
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
    if (app.status == ST_THREAD) {
        if (cur_valid && cur_thread.working)
            redraw();
        return;
    }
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
    case ST_THREAD:
        return "Thread";
    case ST_ERROR:
        return "Problem";
    }
    return "?";
}

static void draw_button(int x, int y, int w, int h, const char *label)
{
    draw_round_rect(x, y, w, h, 10);
    draw_centered(x, y, w, h, label, font_body, COL_FG);
}

static void settings_row(int y, const char *label, const char *value)
{
    SetFont(font_small, COL_2);
    DrawTextRect(44, y, 140, 30, label, ALIGN_LEFT | VALIGN_TOP);
    SetFont(font_body, COL_FG);
    char fit[300];
    fit_text(value, 500, fit, sizeof(fit));
    DrawTextRect(190, y, 520, 30, fit, ALIGN_LEFT | VALIGN_TOP);
}

static void draw_settings(void)
{
    int w = ScreenWidth();
    clear_canvas();
    draw_icon(IC_ARROW_LEFT, 24, 24, 40);
    SetFont(font_title, COL_FG);
    DrawTextRect(84, 20, 400, 56, "Settings", ALIGN_LEFT | VALIGN_TOP);

    SetFont(font_status, COL_2);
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

    SetFont(font_status, COL_2);
    DrawTextRect(30, 630, 400, 46, "Machine", ALIGN_LEFT | VALIGN_TOP);
    draw_round_rect(24, 680, 710, 150, 12);
    settings_row(700, "Machine", app.label[0] ? app.label : "unknown");
    settings_row(744, "Environment",
                 app.environment_id[0] ? app.environment_id : "unknown");
    settings_row(788, "Version", app.version[0] ? app.version : "unknown");

    draw_button(24, 870, 710, 64, "Refresh threads");
    SetFont(font_small, COL_2);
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
    if (app.status == ST_THREAD) {
        draw_thread();
        return;
    }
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
    clear_canvas();

    /* Header: the icon alone. */
    if (icon)
        DrawBitmap(30, 14, icon);

    /* Big status */
    SetFont(font_status, COL_FG);
    DrawTextRect(30, 132, w - 60, 64, status_text(), ALIGN_LEFT | VALIGN_TOP);
    SetFont(font_small, COL_2);
    char status[320];
    snprintf(status, sizeof(status), "%s", app.message);
    DrawTextRect(30, 204, w - 60, 92, status, ALIGN_LEFT | VALIGN_TOP);

    if (app.status == ST_RELAY) {
        int ry = 300;
        for (int i = 0; i < relay_count && ry < 700; i++) {
            SetFont(font_body, COL_FG);
            DrawTextRect(30, ry, w - 60, 30,
                         relay_envs[i].label[0] ? relay_envs[i].label : "(no name)",
                         ALIGN_LEFT | VALIGN_TOP);
            SetFont(font_small, COL_2);
            DrawTextRect(30, ry + 30, w - 60, 24,
                         relay_envs[i].base[0] ? relay_envs[i].base : "(no address)",
                         ALIGN_LEFT | VALIGN_TOP);
            ry += 78;
        }
    } else if (app.status == ST_DEVICE) {
        /* Device-code sign-in screen. */
        SetFont(font_small, COL_2);
        DrawTextRect(30, 300, w - 60, 24, "Open this address on your phone:",
                     ALIGN_LEFT | VALIGN_TOP);
        SetFont(font_body, COL_FG);
        DrawTextRect(30, 330, w - 60, 30,
                     app.verify_uri[0] ? app.verify_uri : "https://accounts.t3.codes/device",
                     ALIGN_LEFT | VALIGN_TOP);
        SetFont(font_small, COL_2);
        DrawTextRect(30, 380, w - 60, 24, "Then enter this code:", ALIGN_LEFT | VALIGN_TOP);
        SetFont(font_status, COL_FG);
        DrawTextRect(30, 410, w - 60, 70, app.user_code[0] ? app.user_code : "----",
                     ALIGN_LEFT | VALIGN_TOP);
        SetFont(font_small, COL_2);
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
            SetFont(font_body, COL_FG);
            DrawTextRect(30, 300, w - 60, 30, setup, ALIGN_LEFT | VALIGN_TOP);
            SetFont(font_small, COL_2);
            DrawTextRect(30, 334, w - 60, 24,
                         "Then paste the pairing link there. No typing on this screen.",
                         ALIGN_LEFT | VALIGN_TOP);
        }

        /* Details */
        int y = 380;
        SetFont(font_small, COL_2);
        DrawTextRect(30, y, 150, 26, "Server", ALIGN_LEFT | VALIGN_TOP);
        DrawTextRect(30, y + 28, 150, 26, "Device", ALIGN_LEFT | VALIGN_TOP);
        DrawTextRect(30, y + 56, 150, 26, "Version", ALIGN_LEFT | VALIGN_TOP);
        DrawTextRect(30, y + 84, 150, 26, "T3 Connect", ALIGN_LEFT | VALIGN_TOP);

        SetFont(font_body, COL_FG);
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

        DrawLine(30, 500, w - 30, 500, COL_FG);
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
    SetFont(font_small, COL_2);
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
    if (app.status == ST_THREAD) {
        if (inside(x, y, 16, 16, 70, 64)) {
            close_thread();
            return;
        }
        if (inside(x, y, 680, 20, 60, 60)) {
            fetch_transcript(cur_thread.id);
            return;
        }
        if (chat_state == 2 && inside(x, y, 250, 430, 258, 60)) {
            fetch_transcript(cur_thread.id);
            return;
        }
        if (x >= 738 && chat_total_h > CHAT_VIEW_H) {
            int track = 750, top = 110;
            int thumb = track * CHAT_VIEW_H / chat_total_h;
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
            chat_scroll = rel * chat_max_scroll() / span;
            redraw();
            return;
        }
        for (int i = 0; i < reason_count; i++) {
            if (inside(x, y, 24, reason_y[i], 710, reason_h[i])) {
                chat_items[reason_idx[i]].expanded = !chat_items[reason_idx[i]].expanded;
                chat_recalc();
                redraw();
                return;
            }
        }
        if (inside(x, y, 24, COMPOSER_Y, 710, COMPOSER_H)) {
            open_composer_keyboard();
            return;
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
            int cy = card_y[k];
            int ch = card_h[k];
            if (!inside(x, y, 24, cy, 710, ch))
                continue;
            /* The project badge still filters. The rest of the card opens it. */
            if (ch == 150 && inside(x, y, 44, cy + 20, 46, 46)) {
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
            open_thread(card_thread[k]);
            return;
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
        palette_update();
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
        if ((app.status == ST_CONNECTED && app.threads_loaded) ||
            app.status == ST_THREAD)
            drag_y = par2;
        return 1;

    case EVT_POINTERUP:
        if (app.status == ST_THREAD && drag_y >= 0) {
            int dy = drag_y - par2;
            drag_y = -1;
            if (dy > 24 || dy < -24) {
                chat_scroll_by(dy);
                redraw();
                return 1;
            }
        }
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
        else if (app.status == ST_THREAD &&
                 (par1 == IV_KEY_NEXT || par1 == IV_KEY_PREV)) {
            chat_scroll_by(par1 == IV_KEY_NEXT ? 320 : -320);
            redraw();
        } else if (app.status == ST_CONNECTED && app.threads_loaded &&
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

    case EVT_CONFIGCHANGED:
        palette_update();
        redraw();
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
