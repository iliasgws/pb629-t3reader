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
    ST_ACTIONS,
    ST_ATTACHMENT,
    ST_REFRESH,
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
    int refresh_ms;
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
    char id[128];
    char project_id[128];
    char title[160];
    char project[96];
    char updated[32];
    char started[32];
    char machine[48];
    int settled;
    int snoozed;
    int pinned;
    int archived;
    int completed_run;
    int working;
} thread_row;

static thread_row threads[MAX_THREADS];
static int thread_count;
static struct { char id[128]; char title[96]; } projects[MAX_PROJECTS];
static int project_count;
static int scroll_y;
static int content_height;
static int sec_open[5] = {1, 1, 0, 1, 0};
static int sec_y[5];
static int drag_y = -1;
static int touch_last_y;
static int touch_moved;
static char filter_project[64];
static char filter_label[96];
static char search_query[96];
static int card_y[MAX_THREADS];
static int card_thread[MAX_THREADS];
static int card_h[MAX_THREADS];
static int card_count;
static struct {
    int y;
    char id[128];
    char label[96];
} proj_rows[80];
static int proj_row_count;

enum {
    IC_SEARCH, IC_FOLDER, IC_PEN, IC_FUNNEL, IC_SETTINGS, IC_MONITOR,
    IC_ALARM, IC_CHECK, IC_CHEV_D, IC_CHEV_R, IC_UNDO, IC_ARROW_LEFT,
    IC_REFRESH, IC_CIRCLE_DASHED, IC_FOLDER_OPEN, IC_TERMINAL,
    IC_ALERT, IC_SEND, IC_BRAIN, IC_PIN, IC_ARCHIVE, IC_MAIL, IC_TRASH,
    IC_CLOCK, IC_SHIELD, IC_HELP, IC_PAPERCLIP, IC_LIST, IC_STOP, IC_COUNT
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
#define MAX_CHAT_ITEMS 2500
#define CHAT_VIEW_TOP 104
#define CHAT_VIEW_BOTTOM 872
#define CHAT_VIEW_H (CHAT_VIEW_BOTTOM - CHAT_VIEW_TOP)
#define COMPOSER_Y 910
#define COMPOSER_H 56
#define CHAT_MAX_BODY (16 * 1024 * 1024)

typedef enum {
    CK_USER,
    CK_ASSISTANT,
    CK_TOOL,
    CK_FILE,
    CK_ERROR,
    CK_NOTICE,
    CK_REASONING,
    CK_SUBAGENT,
    CK_PLAN,
    CK_APPROVAL,
    CK_QUESTION
} chat_kind;

typedef struct {
    chat_kind kind;
    char *text;
    char *detail;
    char time[24];
    char item_id[512];
    int ordinal;
    char message_id[128];
    char request_id[128];
    char question_id[128];
    char question[240];
    char options[4][80];
    char option_ids[4][40];
    int option_count;
    int multi_select;
    int allow_custom;
    char run_id[200];
    char start_iso[32];
    char end_iso[32];
    char group_summary[96];
    char attach_id[120];
    char attach_name[128];
    char attach_mime[64];
    char child_thread[128];
    char subagent_title[128];
    ibitmap *thumb;
    int subagent_working;
    int can_retry;
    int failed;
    int expanded;
    int queued;
    int group_head;
    int group_count;
    int group_expanded;
    int group_active;
    int skip;
    int running;
    int background;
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

typedef enum {
    CZ_APPROVAL,
    CZ_QUESTION_OPTION,
    CZ_QUESTION_CUSTOM,
    CZ_RETRY,
    CZ_STOP,
    CZ_ATTACHMENT,
    CZ_SUBAGENT
} chat_zone_kind;

typedef struct {
    int x, y, w, h;
    chat_zone_kind kind;
    char request_id[128];
    char value[128];
    char question_id[128];
    char run_id[200];
    char attach_id[120];
    char attach_name[128];
    char attach_mime[64];
    char child_thread[128];
    char child_title[128];
    int child_working;
} chat_zone;

static chat_zone chat_zones[48];
static int chat_zone_count;
static int group_y[MAX_CHAT_ITEMS];
static int group_h[MAX_CHAT_ITEMS];
static int group_idx[MAX_CHAT_ITEMS];
static int group_zone_count;
static int thread_depth;
static thread_row thread_parent;
static int thread_parent_scroll;
static int thread_parent_start;
static int thread_parent_latest;
static ibitmap *attachment_bmp;
static char attachment_title[200];
static char attachment_error[220];
static int attachment_state;
static int attachment_zoom;
static long attachment_last_tap;
static int chat_state; /* 0 loading, 1 ready, 2 error, 3 empty */
static char chat_error[240];
static char chat_status[240];
static char active_run_id[200];
static char parse_start_iso[32];
static char parse_end_iso[32];
static volatile int watch_gen;
static volatile int notify_pending;
static volatile int stream_gen;
static volatile int stream_event;
static long last_stream_fetch;
static int stream_run_ordinal;
static char parse_item_id[512];
static char parse_message_id[128];
static int parse_ordinal;
static char pending_question_id[128];
static char pending_request_id[128];
static int chat_visible_start;
static int chat_latest_window;
static int chat_reset_view;
static int chat_silent_refresh;
static int load_more_y;
static int load_more_visible;
static int refresh_row_y[8];
static int refresh_row_ms[8];
static int refresh_row_count;
static char refresh_buf[16];
static int chat_sending;
static int list_scroll_saved;
static thread_row cur_thread;
static int cur_valid;

#define MAX_LOCAL_ARCHIVED 16
static thread_row local_archived[MAX_LOCAL_ARCHIVED];
static int local_archived_count;

/* Thread action sheet. */
enum {
    ACT_PIN, ACT_UNPIN, ACT_SETTLE, ACT_UNSETTLE, ACT_SNOOZE_MENU, ACT_UNSNOOZE,
    ACT_RENAME, ACT_MARK_UNREAD, ACT_ARCHIVE, ACT_UNARCHIVE, ACT_DELETE_MENU,
    ACT_DELETE_CONFIRM, ACT_SNOOZE_1H, ACT_SNOOZE_TONIGHT, ACT_SNOOZE_TOMORROW,
    ACT_SNOOZE_WEEK, ACT_SNOOZE_BACK, ACT_CANCEL, ACT_SHEET
};
static int sheet_thread = -1;
static char sheet_id[128];
static int sheet_page; /* 0 main, 1 snooze, 2 delete */
static char sheet_error[240];
static char sheet_rename[200];
static int sheet_row_action[16];
static int sheet_row_y[16];
static int sheet_row_h[16];
static int sheet_row_hold[16];
static int sheet_row_count;
static char list_toast[240];
static int list_toast_error;

/* Press and hold. */
static int hold_active;
static long hold_start_ms;
static int hold_action;
static int hold_thread;
static int hold_cx, hold_cy, hold_r;
static int hold_origin_x, hold_origin_y;
static int hold_fired;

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
static void fetch_archived(void);
static void load_thumbnails(void);
static void thread_refresh_tick(void);
static void fetch_threads(void);
static void fetch_transcript(const char *thread_id);
static void ensure_shell_stream(void);
static void shell_shadow_take(void);
static void thread_apply_pending(void);
static long now_ms(void);
static int chat_max_scroll(void);
static int inside(int x, int y, int rx, int ry, int rw, int rh);
static void toast_tick(void);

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
    app.refresh_ms = 5000;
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
    app.refresh_ms = json_int(js, tokens, count, "refresh_ms", 5000);
    if (app.refresh_ms < 100 || app.refresh_ms > 600000)
        app.refresh_ms = 5000;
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
            "  \"expires_in\": %d,\n"
            "  \"refresh_ms\": %d\n"
            "}\n",
            base, cred, token, clerk, gname, gvalue, label, version, env,
            app.expires_in, app.refresh_ms);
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

typedef struct {
    int gen;
    char id[128];
    char title[160];
} watch_job;

static int fetch_thread_working(const char *thread_id)
{
    if (!app.base[0] || !app.token[0] || !thread_id[0])
        return -1;
    char url[520];
    snprintf(url, sizeof(url),
             "%s/api/orchestration/shell?omitIdleSubagents=1&omitOlderSettled=1",
             app.base);
    const size_t cap = 700000;
    char *body = (char *)malloc(cap);
    jsmntok_t *t = (jsmntok_t *)malloc(sizeof(jsmntok_t) * 32768);
    if (!body || !t) {
        free(body);
        free(t);
        return -1;
    }
    int code = http_get_shell(url, body, cap);
    if (code != 200) {
        free(body);
        free(t);
        return -1;
    }
    jsmn_parser parser;
    jsmn_init(&parser);
    int n = jsmn_parse(&parser, body, strlen(body), t, 32768);
    if (n < 1) {
        free(body);
        free(t);
        return -1;
    }
    int working = -1;
    jsmntok_t *ta = top_key(body, t, n, "threads");
    if (ta && ta->type == JSMN_ARRAY) {
        int ai = (int)(ta - t);
        for (int i = ai + 1; i < n && t[i].start < ta->end; i++) {
            if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
                continue;
            char id[128] = "";
            tok_str(body, obj_get(body, t, n, i, "id"), id, sizeof(id));
            if (strcmp(id, thread_id) != 0)
                continue;
            char st[32] = "", ar[32] = "";
            tok_str(body, obj_get(body, t, n, i, "status"), st, sizeof(st));
            tok_str(body, obj_get(body, t, n, i, "activityRunStatus"), ar, sizeof(ar));
            working = strcmp(st, "running") == 0 || strcmp(ar, "running") == 0;
            break;
        }
    }
    free(body);
    free(t);
    return working;
}

static void *notify_watch_thread(void *arg)
{
    watch_job *job = (watch_job *)arg;
    for (int i = 0; i < 720; i++) {
        sleep(5);
        if (job->gen != watch_gen)
            break;
        int w = fetch_thread_working(job->id);
        if (w < 0)
            continue;
        if (w == 0) {
            if (IsTaskActive()) {
                notify_pending = 1;
            } else {
                char text[240];
                snprintf(text, sizeof(text), "Thread finished: %s",
                         job->title[0] ? job->title : "T3 Code");
                Message(ICON_INFORMATION, "T3 Code", text, 4000);
            }
            break;
        }
    }
    free(job);
    return NULL;
}

static void start_watch(void)
{
    if (!cur_valid || !cur_thread.working)
        return;
    watch_gen++;
    watch_job *job = (watch_job *)calloc(1, sizeof(watch_job));
    if (!job)
        return;
    job->gen = watch_gen;
    copy_text(job->id, sizeof(job->id), cur_thread.id);
    copy_text(job->title, sizeof(job->title), cur_thread.title);
    pthread_t th;
    if (pthread_create(&th, NULL, notify_watch_thread, job) == 0)
        pthread_detach(th);
    else
        free(job);
}

static void notify_poll(void)
{
    SetWeakTimer("notifypoll", notify_poll, 500);
    if (app.status == ST_THREAD && cur_valid)
        thread_apply_pending();
    ensure_shell_stream();
    shell_shadow_take();
    if (!notify_pending)
        return;
    notify_pending = 0;
    if (app.status == ST_THREAD) {
        copy_text(chat_status, sizeof(chat_status), "Run finished.");
        redraw();
    } else if (app.status == ST_CONNECTED && app.threads_loaded) {
        copy_text(list_toast, sizeof(list_toast), "A T3 Code run finished.");
        list_toast_error = 0;
        fetch_threads();
        redraw();
    }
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
            jsmntok_t *pin = obj_get(body, t, n, i, "pinnedAt");
            jsmntok_t *arc = obj_get(body, t, n, i, "archivedAt");
            jsmntok_t *done_run = obj_get(body, t, n, i, "latestRunCompletedAt");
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
            r->pinned = pin && pin->type == JSMN_STRING;
            r->archived = arc && arc->type == JSMN_STRING;
            r->completed_run = done_run && done_run->type == JSMN_STRING;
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
    fetch_archived();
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

/* Attachment images already show in the attachment line. */
static void strip_image_markdown(char *s)
{
    char *r = s;
    char *w = s;
    while (*r) {
        if (r[0] == '!' && r[1] == '[') {
            char *close = strchr(r + 2, ']');
            if (close && close[1] == '(') {
                char *end = strchr(close + 2, ')');
                if (end) {
                    r = end + 1;
                    continue;
                }
            }
        }
        *w++ = *r++;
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
    int extra = item->detail && item->detail[0] ? 28 : 0;
    int thumb_h = item->thumb ? item->thumb->height + 10 : 0;
    if (item->kind == CK_USER) {
        int h = text_height(item->text, font_body, 566, 30);
        item->height = 10 + 22 + 4 + h + extra + thumb_h + 12;
    } else if (item->kind == CK_ASSISTANT) {
        int h = text_height(item->text, font_body, 660, 30);
        item->height = 24 + h + extra + thumb_h + 8;
    } else if (item->kind == CK_SUBAGENT) {
        int h = text_height(item->text, font_body, 630, 28);
        item->height = 34 + h + (item->detail && item->detail[0] ? 24 : 0) + 12;
    } else if (item->kind == CK_PLAN) {
        int h = text_height(item->text, font_body, 650, 30);
        item->height = 34 + h + 10;
    } else if (item->kind == CK_APPROVAL) {
        int h = text_height(item->text, font_small, 640, 26);
        int rows = (item->option_count + 1) / 2;
        item->height = 34 + h + rows * 48 + 16;
    } else if (item->kind == CK_QUESTION) {
        int h = text_height(item->text, font_small, 650, 26);
        item->height = 34 + h + item->option_count * 46 + 50 + 16;
    } else if (item->kind == CK_TOOL) {
        item->height = item->failed ? 54 : 34;
    } else if (item->kind == CK_FILE) {
        item->height = 34;
    } else if (item->kind == CK_ERROR) {
        int h = text_height(item->text, font_body, 620, 28);
        item->height = 12 + 26 + h + (item->can_retry ? 48 : 0) + 12;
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

static int is_work_item(const chat_item *item)
{
    return item->kind == CK_REASONING || item->kind == CK_TOOL || item->kind == CK_FILE;
}

static time_t iso_time(const char *iso)
{
    int Y, M, D, h, m, s;
    if (!iso || sscanf(iso, "%d-%d-%dT%d:%d:%d", &Y, &M, &D, &h, &m, &s) < 5)
        return 0;
    struct tm tm;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = Y - 1900;
    tm.tm_mon = M - 1;
    tm.tm_mday = D;
    tm.tm_hour = h;
    tm.tm_min = m;
    tm.tm_sec = s;
    return timegm(&tm);
}

static void format_duration(long sec, char *out, size_t size)
{
    if (sec < 60)
        snprintf(out, size, "%lds", sec);
    else if (sec < 3600)
        snprintf(out, size, "%ldm %lds", sec / 60, sec % 60);
    else
        snprintf(out, size, "%ldh %ldm", sec / 3600, (sec % 3600) / 60);
}

static void build_work_groups(void)
{
    for (int i = 0; i < chat_count; i++) {
        chat_items[i].skip = 0;
        chat_items[i].group_head = 0;
        chat_items[i].group_count = 0;
    }
    for (int i = 0; i < chat_count;) {
        if (!is_work_item(&chat_items[i])) {
            i++;
            continue;
        }
        int start = i;
        int count = 0;
        int tools = 0, files = 0;
        while (i + count < chat_count && is_work_item(&chat_items[i + count])) {
            if (chat_items[i + count].kind == CK_TOOL)
                tools++;
            else if (chat_items[i + count].kind == CK_FILE)
                files++;
            count++;
        }
        if (count == 0)
            break;
        chat_item *head = &chat_items[start];
        chat_item *last = &chat_items[start + count - 1];
        head->group_head = 1;
        head->group_count = count;
        time_t a = iso_time(head->start_iso);
        time_t b = iso_time(last->end_iso);
        int working = (start + count == chat_count) && cur_valid && cur_thread.working;
        head->group_active = working;
        if (working)
            b = time(NULL);
        char dur[32] = "";
        if (a > 0 && b > a && b - a >= 1)
            format_duration((long)(b - a), dur, sizeof(dur));
        if (dur[0])
            snprintf(head->group_summary, sizeof(head->group_summary), "%s for %s",
                     working ? "Working" : "Worked", dur);
        else if (tools + files > 0)
            snprintf(head->group_summary, sizeof(head->group_summary), "Used %d tool%s",
                     tools + files, tools + files == 1 ? "" : "s");
        else
            copy_text(head->group_summary, sizeof(head->group_summary), "Thinking");
        if (working) {
            int run_idx = -1;
            for (int j = start; j < start + count; j++)
                if (chat_items[j].kind == CK_TOOL && chat_items[j].running)
                    run_idx = j;
            if (run_idx >= 0) {
                copy_text(head->group_summary, sizeof(head->group_summary),
                          chat_items[run_idx].background ? "Background command running"
                                                         : "Waiting on a command");
                head->group_active = 1;
            }
        }
        int h = 36;
        if (head->group_expanded) {
            for (int j = start; j < start + count; j++)
                h += chat_items[j].height + 6;
        }
        head->height = h;
        for (int j = start + 1; j < start + count; j++)
            chat_items[j].skip = 1;
        i = start + count;
    }
}

static void chat_recalc(void)
{
    int was_bottom = chat_scroll >= chat_max_scroll() - 8;
    for (int i = 0; i < chat_count; i++)
        chat_measure_item(&chat_items[i]);
    build_work_groups();
    if (chat_visible_start > chat_count)
        chat_visible_start = chat_count;
    while (chat_visible_start > 0 && chat_visible_start < chat_count &&
           chat_items[chat_visible_start].skip)
        chat_visible_start--;
    chat_total_h = 40 + (chat_visible_start > 0 ? 36 : 0);
    for (int i = chat_visible_start; i < chat_count; i++) {
        if (chat_items[i].skip)
            continue;
        chat_total_h += chat_items[i].height + 6;
    }
    int max = chat_max_scroll();
    if (was_bottom)
        chat_scroll = max;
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
    parse_start_iso[0] = 0;
    parse_end_iso[0] = 0;
    parse_item_id[0] = 0;
    parse_message_id[0] = 0;
    parse_ordinal = -1;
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
    if (parse_item_id[0])
        copy_text(item->item_id, sizeof(item->item_id), parse_item_id);
    if (parse_message_id[0])
        copy_text(item->message_id, sizeof(item->message_id), parse_message_id);
    item->ordinal = parse_ordinal;
    if (parse_start_iso[0])
        copy_text(item->start_iso, sizeof(item->start_iso), parse_start_iso);
    if (parse_end_iso[0])
        copy_text(item->end_iso, sizeof(item->end_iso), parse_end_iso);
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

static char *attachment_summary(const char *js, jsmntok_t *t, int n, int obj)
{
    jsmntok_t *arr = obj_get(js, t, n, obj, "attachments");
    if (!arr || arr->type != JSMN_ARRAY)
        return NULL;
    int ai = (int)(arr - t);
    char buf[500];
    int o = 0, count = 0;
    for (int i = ai + 1; i < n && t[i].start < arr->end; i++) {
        if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
            continue;
        char name[120] = "", mime[60] = "";
        tok_str(js, obj_get(js, t, n, i, "name"), name, sizeof(name));
        tok_str(js, obj_get(js, t, n, i, "mimeType"), mime, sizeof(mime));
        int size = 0;
        jsmntok_t *sz = obj_get(js, t, n, i, "sizeBytes");
        if (sz && sz->type == JSMN_PRIMITIVE) {
            char nb[24];
            tok_str(js, sz, nb, sizeof(nb));
            size = atoi(nb);
        }
        if (!name[0])
            continue;
        if (count == 0)
            o += snprintf(buf + o, sizeof(buf) - (size_t)o, "Attachments: ");
        else if (o < (int)sizeof(buf) - 4)
            o += snprintf(buf + o, sizeof(buf) - (size_t)o, ", ");
        if (size >= 1024 * 1024)
            o += snprintf(buf + o, sizeof(buf) - (size_t)o, "%s (%s, %d MB)", name,
                          mime[0] ? mime : "file", size / (1024 * 1024));
        else if (size >= 1024)
            o += snprintf(buf + o, sizeof(buf) - (size_t)o, "%s (%s, %d KB)", name,
                          mime[0] ? mime : "file", size / 1024);
        else if (size > 0)
            o += snprintf(buf + o, sizeof(buf) - (size_t)o, "%s (%s, %d B)", name,
                          mime[0] ? mime : "file", size);
        else
            o += snprintf(buf + o, sizeof(buf) - (size_t)o, "%s (%s)", name,
                          mime[0] ? mime : "file");
        count++;
        if (count == 3) {
            snprintf(buf + o, sizeof(buf) - (size_t)o, ", ...");
            break;
        }
    }
    return count ? strdup(buf) : NULL;
}

static void chat_item_attachment(const char *js, jsmntok_t *t, int n, int obj,
                                chat_item *it)
{
    jsmntok_t *arr = obj_get(js, t, n, obj, "attachments");
    if (!arr || arr->type != JSMN_ARRAY)
        return;
    int ai = (int)(arr - t);
    char first_id[120] = "", first_name[128] = "", first_mime[64] = "";
    for (int i = ai + 1; i < n && t[i].start < arr->end; i++) {
        if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
            continue;
        char id[120] = "", name[128] = "", mime[64] = "";
        tok_str(js, obj_get(js, t, n, i, "id"), id, sizeof(id));
        tok_str(js, obj_get(js, t, n, i, "name"), name, sizeof(name));
        tok_str(js, obj_get(js, t, n, i, "mimeType"), mime, sizeof(mime));
        if (!id[0])
            continue;
        if (!first_id[0]) {
            copy_text(first_id, sizeof(first_id), id);
            copy_text(first_name, sizeof(first_name), name);
            copy_text(first_mime, sizeof(first_mime), mime);
        }
        if (strncmp(mime, "image/", 6) == 0) {
            copy_text(it->attach_id, sizeof(it->attach_id), id);
            copy_text(it->attach_name, sizeof(it->attach_name), name);
            copy_text(it->attach_mime, sizeof(it->attach_mime), mime);
            return;
        }
    }
    if (first_id[0]) {
        copy_text(it->attach_id, sizeof(it->attach_id), first_id);
        copy_text(it->attach_name, sizeof(it->attach_name), first_name);
        copy_text(it->attach_mime, sizeof(it->attach_mime), first_mime);
    }
}

static char *subagent_detail(const char *result, const char *progress)
{
    const char *src = result;
    if (src && strncmp(src, "<background-result", 18) == 0) {
        char *gt = strchr(src, '>');
        if (gt)
            src = gt + 1;
        while (*src == '\n' || *src == '\r' || *src == ' ')
            src++;
    }
    if (src && src[0])
        return first_line(src);
    if (progress && progress[0])
        return first_line(progress);
    return NULL;
}

static void parse_chat_item(const char *js, jsmntok_t *t, int n, int obj)
{
    jsmntok_t *ty = obj_get(js, t, n, obj, "type");
    char type[40];
    if (!tok_str(js, ty, type, sizeof(type)))
        return;

    char time[24];
    item_time_text(js, t, n, obj, time, sizeof(time));
    parse_start_iso[0] = 0;
    parse_end_iso[0] = 0;
    parse_item_id[0] = 0;
    parse_message_id[0] = 0;
    parse_ordinal = -1;
    tok_str(js, obj_get(js, t, n, obj, "id"), parse_item_id, sizeof(parse_item_id));
    tok_str(js, obj_get(js, t, n, obj, "messageId"), parse_message_id,
            sizeof(parse_message_id));
    jsmntok_t *ord = obj_get(js, t, n, obj, "ordinal");
    if (ord && ord->type == JSMN_PRIMITIVE) {
        char nb[24];
        if (tok_str(js, ord, nb, sizeof(nb)))
            parse_ordinal = atoi(nb);
    }
    jsmntok_t *ps = obj_get(js, t, n, obj, "startedAt");
    if (!ps || ps->type != JSMN_STRING)
        ps = obj_get(js, t, n, obj, "updatedAt");
    jsmntok_t *pe = obj_get(js, t, n, obj, "completedAt");
    if (!pe || pe->type != JSMN_STRING)
        pe = obj_get(js, t, n, obj, "updatedAt");
    tok_str(js, ps, parse_start_iso, sizeof(parse_start_iso));
    tok_str(js, pe, parse_end_iso, sizeof(parse_end_iso));
    jsmntok_t *run = obj_get(js, t, n, obj, "runId");
    if (run && run->type == JSMN_STRING)
        tok_str(js, run, active_run_id, sizeof(active_run_id));

    if (strcmp(type, "user_message") == 0 || strcmp(type, "assistant_message") == 0) {
        char *text = tok_unescape(js, obj_get(js, t, n, obj, "text"));
        if (!text)
            return;
        chat_kind kind = type[0] == 'u' ? CK_USER : CK_ASSISTANT;
        strip_image_markdown(text);
        if (kind == CK_ASSISTANT)
            clean_markdown(text);
        char *attachments = attachment_summary(js, t, n, obj);
        int before = chat_count;
        chat_add(kind, text, attachments, time, 0);
        if (chat_count > before) {
            chat_item_attachment(js, t, n, obj, &chat_items[before]);
            if (kind == CK_USER)
                tok_str(js, obj_get(js, t, n, obj, "messageId"),
                        chat_items[before].message_id,
                        sizeof(chat_items[before].message_id));
            if (kind == CK_USER) {
                char intent[40] = "";
                tok_str(js, obj_get(js, t, n, obj, "inputIntent"), intent, sizeof(intent));
                if (strcmp(intent, "queued_turn") == 0)
                    chat_items[before].queued = 1;
            }
        }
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
        char status[24] = "";
        tok_str(js, obj_get(js, t, n, obj, "status"), status, sizeof(status));
        jsmntok_t *mon = obj_get(js, t, n, obj, "monitor");
        int background = mon && mon->type == JSMN_PRIMITIVE &&
                         (mon->end - mon->start) == 4 &&
                         strncmp(js + mon->start, "true", 4) == 0;
        int before = chat_count;
        chat_add(CK_TOOL, label, detail, time, failed);
        if (chat_count > before) {
            chat_items[before].running = strcmp(status, "running") == 0;
            chat_items[before].background = background;
        }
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
        int before = chat_count;
        chat_add(CK_ERROR, text, NULL, time, 1);
        if (chat_count > before) {
            chat_items[before].can_retry =
                obj_get(js, t, n, obj, "retry") != NULL && active_run_id[0];
            copy_text(chat_items[before].run_id, sizeof(chat_items[before].run_id),
                      active_run_id);
        }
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

    if (strcmp(type, "todo_list") == 0) {
        jsmntok_t *steps = obj_get(js, t, n, obj, "steps");
        if (!steps || steps->type != JSMN_ARRAY)
            return;
        char buf[3000];
        int o = 0;
        int si = (int)(steps - t);
        for (int i = si + 1; i < n && t[i].start < steps->end; i++) {
            if (t[i].parent != si || t[i].type != JSMN_OBJECT)
                continue;
            char text[240] = "", status[24] = "";
            tok_str(js, obj_get(js, t, n, i, "text"), text, sizeof(text));
            tok_str(js, obj_get(js, t, n, i, "status"), status, sizeof(status));
            if (!text[0])
                continue;
            o += snprintf(buf + o, sizeof(buf) - (size_t)o, "%s %s\n",
                          strcmp(status, "completed") == 0 ? "[x]"
                          : strcmp(status, "running") == 0 ? "[>]"
                                                          : "[ ]",
                          text);
            if (o >= (int)sizeof(buf) - 300)
                break;
        }
        if (o > 0)
            chat_add(CK_PLAN, strdup(buf), NULL, time, 0);
        return;
    }

    if (strcmp(type, "proposed_plan") == 0) {
        char *text = tok_unescape(js, obj_get(js, t, n, obj, "markdown"));
        if (text) {
            clean_markdown(text);
            chat_add(CK_PLAN, text, NULL, time, 0);
        }
        return;
    }

    if (strcmp(type, "approval_request") == 0) {
        char *prompt = tok_unescape(js, obj_get(js, t, n, obj, "prompt"));
        char *reason = tok_unescape(js, obj_get(js, t, n, obj, "reason"));
        char *text = prompt && prompt[0] ? prompt : reason;
        if (!text || !text[0]) {
            free(prompt);
            free(reason);
            text = strdup("The agent needs your approval.");
            reason = NULL;
        } else if (text == prompt) {
            reason = reason && reason[0] ? reason : (free(reason), NULL);
        } else {
            prompt = (free(prompt), NULL);
        }
        int before = chat_count;
        chat_add(CK_APPROVAL, text, reason, time, 0);
        if (chat_count > before) {
            chat_item *it = &chat_items[before];
            tok_str(js, obj_get(js, t, n, obj, "requestId"), it->request_id,
                    sizeof(it->request_id));
            jsmntok_t *opts = obj_get(js, t, n, obj, "options");
            if (opts && opts->type == JSMN_ARRAY) {
                int oi = (int)(opts - t);
                for (int i = oi + 1; i < n && t[i].start < opts->end &&
                                    it->option_count < 4; i++) {
                    if (t[i].parent != oi || t[i].type != JSMN_OBJECT)
                        continue;
                    char label[80] = "", decision[24] = "";
                    tok_str(js, obj_get(js, t, n, i, "label"), label, sizeof(label));
                    tok_str(js, obj_get(js, t, n, i, "decision"), decision,
                            sizeof(decision));
                    if (!label[0] || !decision[0])
                        continue;
                    copy_text(it->options[it->option_count], sizeof(it->options[0]), label);
                    copy_text(it->option_ids[it->option_count], sizeof(it->option_ids[0]),
                              decision);
                    it->option_count++;
                }
            }
            if (it->option_count == 0) {
                copy_text(it->options[0], sizeof(it->options[0]), "Approve");
                copy_text(it->option_ids[0], sizeof(it->option_ids[0]), "accept");
                copy_text(it->options[1], sizeof(it->options[1]), "Deny");
                copy_text(it->option_ids[1], sizeof(it->option_ids[1]), "decline");
                it->option_count = 2;
            }
        }
        return;
    }

    if (strcmp(type, "user_input_request") == 0) {
        jsmntok_t *qa = obj_get(js, t, n, obj, "questionAnswer");
        int answered = qa && qa->type == JSMN_OBJECT;
        jsmntok_t *qs = obj_get(js, t, n, obj, "questions");
        if (!qs || qs->type != JSMN_ARRAY)
            return;
        int qi = (int)(qs - t);
        int qobj = -1;
        for (int i = qi + 1; i < n && t[i].start < qs->end; i++)
            if (t[i].parent == qi && t[i].type == JSMN_OBJECT) {
                qobj = i;
                break;
            }
        if (qobj < 0)
            return;
        char *question = tok_unescape(js, obj_get(js, t, n, qobj, "question"));
        char *header = tok_unescape(js, obj_get(js, t, n, qobj, "header"));
        char *text = question && question[0] ? question : header;
        if (!text || !text[0]) {
            free(question);
            free(header);
            text = strdup("The agent has a question.");
        } else if (text == question) {
            free(header);
        } else {
            free(question);
        }
        int before = chat_count;
        char detail[320] = "";
        if (answered) {
            jsmntok_t *answers = obj_get(js, t, n, (int)(qa - t), "answers");
            char *ans = NULL;
            if (answers && answers->type == JSMN_OBJECT) {
                int ai = (int)(answers - t);
                for (int i = ai + 1; i < n && t[i].start < answers->end; i++)
                    if (t[i].parent == ai && t[i].type == JSMN_STRING) {
                        ans = tok_unescape(js, &t[i]);
                        break;
                    }
            }
            if (ans && ans[0])
                snprintf(detail, sizeof(detail), "Answered: %s", ans);
            else
                copy_text(detail, sizeof(detail), "Answered");
            free(ans);
        }
        chat_add(CK_QUESTION, text, detail[0] ? strdup(detail) : NULL, time, 0);
        if (chat_count > before) {
            chat_item *it = &chat_items[before];
            tok_str(js, obj_get(js, t, n, obj, "requestId"), it->request_id,
                    sizeof(it->request_id));
            tok_str(js, obj_get(js, t, n, qobj, "id"), it->question_id,
                    sizeof(it->question_id));
            if (answered)
                return;
            jsmntok_t *multi = obj_get(js, t, n, qobj, "multiSelect");
            it->multi_select = multi && multi->type == JSMN_PRIMITIVE &&
                               (multi->end - multi->start) == 4 &&
                               strncmp(js + multi->start, "true", 4) == 0;
            jsmntok_t *custom = obj_get(js, t, n, qobj, "allowCustomAnswer");
            it->allow_custom = !custom || (custom->type == JSMN_PRIMITIVE &&
                                           (custom->end - custom->start) == 4 &&
                                           strncmp(js + custom->start, "true", 4) == 0);
            jsmntok_t *opts = obj_get(js, t, n, qobj, "options");
            if (opts && opts->type == JSMN_ARRAY) {
                int oi = (int)(opts - t);
                for (int i = oi + 1; i < n && t[i].start < opts->end &&
                                    it->option_count < 4; i++) {
                    if (t[i].parent != oi || t[i].type != JSMN_OBJECT)
                        continue;
                    char label[80] = "", value[40] = "";
                    tok_str(js, obj_get(js, t, n, i, "label"), label, sizeof(label));
                    tok_str(js, obj_get(js, t, n, i, "value"), value, sizeof(value));
                    if (!label[0])
                        continue;
                    copy_text(it->options[it->option_count], sizeof(it->options[0]), label);
                    copy_text(it->option_ids[it->option_count], sizeof(it->option_ids[0]),
                              value[0] ? value : label);
                    it->option_count++;
                }
            }
        }
        return;
    }

    if (strcmp(type, "subagent") == 0) {
        char *title = tok_unescape(js, obj_get(js, t, n, obj, "title"));
        char *prompt = tok_unescape(js, obj_get(js, t, n, obj, "prompt"));
        char *progress = tok_unescape(js, obj_get(js, t, n, obj, "progress"));
        char *result = tok_unescape(js, obj_get(js, t, n, obj, "result"));
        char *label = NULL;
        if (title && title[0]) {
            label = title;
            title = NULL;
        } else if (prompt && prompt[0]) {
            label = first_line(prompt);
        } else if (progress && progress[0]) {
            label = first_line(progress);
        } else {
            label = strdup("Subagent");
        }
        char *detail = subagent_detail(result, progress);
        if (detail)
            clean_markdown(detail);
        if (label)
            clean_markdown(label);
        char labelbuf[120] = "";
        if (label)
            copy_text(labelbuf, sizeof(labelbuf), label);
        int before = chat_count;
        chat_add(CK_SUBAGENT, label, detail, time, 0);
        if (chat_count > before) {
            chat_item *it = &chat_items[before];
            tok_str(js, obj_get(js, t, n, obj, "childThreadId"), it->child_thread,
                    sizeof(it->child_thread));
            copy_text(it->subagent_title, sizeof(it->subagent_title), labelbuf);
            char status[32] = "";
            tok_str(js, obj_get(js, t, n, obj, "status"), status, sizeof(status));
            it->subagent_working = strcmp(status, "running") == 0;
        }
        free(title);
        free(prompt);
        free(progress);
        free(result);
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
    int silent = chat_silent_refresh;
    int was_bottom = chat_scroll >= chat_max_scroll() - 8;
    int old_scroll = chat_scroll;
    int old_start = chat_visible_start;
    if (!silent) {
        chat_clear();
        chat_reset_view = 1;
        chat_state = 0;
        chat_error[0] = 0;
        chat_status[0] = 0;
        redraw();
    }

    if (!app.base[0] || !app.token[0] || !thread_id[0]) {
        if (silent) {
            copy_text(chat_status, sizeof(chat_status), "Refresh failed: no server.");
            redraw();
            return;
        }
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
        if (silent) {
            copy_text(chat_status, sizeof(chat_status), "Refresh failed: no memory.");
            redraw();
            return;
        }
        chat_state = 2;
        copy_text(chat_error, sizeof(chat_error), "Not enough memory for this thread.");
        redraw();
        return;
    }
    int code = http_get_thread(url, body, CHAT_MAX_BODY);
    if (code != 200) {
        free(body);
        if (silent) {
            snprintf(chat_status, sizeof(chat_status), "Refresh failed (HTTP %d).", code);
            redraw();
            return;
        }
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

    const int max_tokens = 800000;
    jsmntok_t *t = (jsmntok_t *)malloc(sizeof(jsmntok_t) * (size_t)max_tokens);
    if (!t) {
        free(body);
        if (silent) {
            copy_text(chat_status, sizeof(chat_status), "Refresh failed: no memory.");
            redraw();
            return;
        }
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
        if (silent) {
            copy_text(chat_status, sizeof(chat_status), "Refresh failed: bad JSON.");
            redraw();
            return;
        }
        chat_state = 2;
        copy_text(chat_error, sizeof(chat_error),
                  "The server sent a transcript the reader cannot read.");
        redraw();
        return;
    }

    chat_clear();
    active_run_id[0] = 0;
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

    if (chat_reset_view) {
        int seen = 0;
        int start = 0;
        for (int i = chat_count - 1; i >= 0; i--) {
            if (is_work_item(&chat_items[i]))
                continue;
            seen++;
            if (seen >= 5) {
                start = i;
                break;
            }
        }
        chat_visible_start = start;
        chat_latest_window = 1;
        chat_reset_view = 0;
    } else {
        chat_visible_start = old_start;
    }

    load_thumbnails();
    chat_recalc();
    if (chat_count == 0) {
        chat_state = 3;
        chat_scroll = 0;
    } else {
        chat_state = 1;
        if (was_bottom)
            chat_scroll = chat_max_scroll();
        else if (silent)
            chat_scroll = old_scroll;
        else
            chat_scroll = chat_max_scroll();
        int max = chat_max_scroll();
        if (chat_scroll > max)
            chat_scroll = max;
        if (chat_scroll < 0)
            chat_scroll = 0;
    }
    if (silent && chat_status[0] &&
        (strncmp(chat_status, "Refresh failed", 14) == 0))
        chat_status[0] = 0;
    redraw();
}

/* ------------------------------------------------------------------ */
/* Live thread updates (orchestration.subscribeThread)                */
/* ------------------------------------------------------------------ */

#define THREAD_FRAME_MAX 48
#define THREAD_FRAME_MAX_BYTES (8 * 1024 * 1024)

typedef struct {
    char *json;
    int gen;
} thread_frame;

static thread_frame thread_frames[THREAD_FRAME_MAX];
static int thread_frame_head;
static int thread_frame_tail;
static pthread_mutex_t thread_frame_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int thread_need_http;

static jsmntok_t *big_json_parse(const char *json, int *count)
{
    size_t len = strlen(json);
    size_t cap = len / 2 + 4096;
    if (cap < 16384)
        cap = 16384;
    jsmntok_t *t = (jsmntok_t *)malloc(sizeof(jsmntok_t) * cap);
    if (!t)
        return NULL;
    jsmn_parser parser;
    jsmn_init(&parser);
    int n = jsmn_parse(&parser, json, len, t, (unsigned int)cap);
    if (n < 1) {
        free(t);
        return NULL;
    }
    *count = n;
    return t;
}

static void thread_frame_push(char *json, int gen)
{
    pthread_mutex_lock(&thread_frame_lock);
    int next = (thread_frame_tail + 1) % THREAD_FRAME_MAX;
    if (next == thread_frame_head) {
        /* The screen fell behind. Drop the frame and let HTTP catch up. */
        free(json);
        thread_need_http = 1;
    } else {
        thread_frames[thread_frame_tail].json = json;
        thread_frames[thread_frame_tail].gen = gen;
        thread_frame_tail = next;
    }
    pthread_mutex_unlock(&thread_frame_lock);
}

static char *thread_frame_pop(int *gen)
{
    char *json = NULL;
    pthread_mutex_lock(&thread_frame_lock);
    if (thread_frame_head != thread_frame_tail) {
        json = thread_frames[thread_frame_head].json;
        *gen = thread_frames[thread_frame_head].gen;
        thread_frames[thread_frame_head].json = NULL;
        thread_frame_head = (thread_frame_head + 1) % THREAD_FRAME_MAX;
    }
    pthread_mutex_unlock(&thread_frame_lock);
    return json;
}

static void thread_frames_clear(void)
{
    pthread_mutex_lock(&thread_frame_lock);
    while (thread_frame_head != thread_frame_tail) {
        free(thread_frames[thread_frame_head].json);
        thread_frames[thread_frame_head].json = NULL;
        thread_frame_head = (thread_frame_head + 1) % THREAD_FRAME_MAX;
    }
    thread_frame_head = 0;
    thread_frame_tail = 0;
    pthread_mutex_unlock(&thread_frame_lock);
}

/* Replace one row in place, keeping the reader's expanded state. */
static void thread_merge_row(int target, chat_item *fresh)
{
    chat_item *old = &chat_items[target];
    fresh->expanded = old->expanded;
    fresh->group_expanded = old->group_expanded;
    if (!fresh->thumb && strcmp(fresh->attach_id, old->attach_id) == 0)
        fresh->thumb = old->thumb;
    free(old->text);
    free(old->detail);
    *old = *fresh;
}

/*
 * A turn item updated on the server. The transcript row is rebuilt from the
 * payload and placed by item id, or by ordinal when it is new.
 */
static int thread_upsert_item(const char *js, jsmntok_t *t, int n, int obj)
{
    int before = chat_count;
    parse_chat_item(js, t, n, obj);
    int added = chat_count - before;
    if (added <= 0)
        return 0;
    if (added > 1) {
        /* One item should make one row. Ask the server for the full view. */
        thread_need_http = 1;
        return 0;
    }
    chat_item fresh = chat_items[chat_count - 1];
    chat_items[chat_count - 1].text = NULL;
    chat_items[chat_count - 1].detail = NULL;
    chat_count--;

    int target = -1;
    if (fresh.item_id[0]) {
        for (int i = 0; i < chat_count; i++)
            if (strcmp(chat_items[i].item_id, fresh.item_id) == 0) {
                target = i;
                break;
            }
    }
    if (target < 0 && fresh.message_id[0]) {
        for (int i = 0; i < chat_count; i++)
            if (strcmp(chat_items[i].message_id, fresh.message_id) == 0) {
                target = i;
                break;
            }
    }
    if (target >= 0) {
        thread_merge_row(target, &fresh);
        return 1;
    }
    if (chat_count >= MAX_CHAT_ITEMS)
        return 0;
    int pos = chat_count;
    if (fresh.ordinal >= 0) {
        while (pos > 0) {
            int prev = chat_items[pos - 1].ordinal;
            if (prev < 0 || prev <= fresh.ordinal)
                break;
            pos--;
        }
    }
    if (pos < chat_count)
        memmove(&chat_items[pos + 1], &chat_items[pos],
                sizeof(chat_item) * (size_t)(chat_count - pos));
    chat_items[pos] = fresh;
    chat_count++;
    return 1;
}

static int thread_upsert_message(const char *js, jsmntok_t *t, int n, int obj)
{
    char id[80] = "";
    tok_str(js, obj_get(js, t, n, obj, "id"), id, sizeof(id));
    if (!id[0])
        return 0;
    char role[24] = "";
    tok_str(js, obj_get(js, t, n, obj, "role"), role, sizeof(role));
    if (strcmp(role, "user") != 0 && strcmp(role, "assistant") != 0)
        return 0;
    char *text = tok_unescape(js, obj_get(js, t, n, obj, "text"));
    if (!text || !text[0]) {
        free(text);
        return 0;
    }
    chat_kind kind = strcmp(role, "user") == 0 ? CK_USER : CK_ASSISTANT;
    if (kind == CK_ASSISTANT)
        clean_markdown(text);
    else
        strip_image_markdown(text);
    char when[24] = "";
    char iso[48] = "";
    if (tok_str(js, obj_get(js, t, n, obj, "updatedAt"), iso, sizeof(iso)) ||
        tok_str(js, obj_get(js, t, n, obj, "createdAt"), iso, sizeof(iso)))
        rel_time(iso, when, sizeof(when));

    for (int i = 0; i < chat_count; i++) {
        if (strcmp(chat_items[i].message_id, id) != 0)
            continue;
        free(chat_items[i].text);
        chat_items[i].text = text;
        chat_items[i].kind = kind;
        if (when[0])
            copy_text(chat_items[i].time, sizeof(chat_items[i].time), when);
        return 1;
    }
    if (chat_count >= MAX_CHAT_ITEMS) {
        free(text);
        return 0;
    }
    parse_start_iso[0] = 0;
    parse_end_iso[0] = 0;
    parse_item_id[0] = 0;
    parse_message_id[0] = 0;
    parse_ordinal = -1;
    int before = chat_count;
    if (!chat_add(kind, text, NULL, when, 0))
        return 0;
    copy_text(chat_items[before].message_id, sizeof(chat_items[before].message_id), id);
    return 1;
}

static int run_status_active(const char *status)
{
    return strcmp(status, "preparing") == 0 || strcmp(status, "starting") == 0 ||
           strcmp(status, "running") == 0 || strcmp(status, "waiting") == 0;
}

static int thread_apply_run(const char *js, jsmntok_t *t, int n, int obj)
{
    int ordinal = 0;
    jsmntok_t *ord = obj_get(js, t, n, obj, "ordinal");
    char nb[24] = "";
    if (ord && ord->type == JSMN_PRIMITIVE && tok_str(js, ord, nb, sizeof(nb)))
        ordinal = atoi(nb);
    if (ordinal < stream_run_ordinal)
        return 0;
    char status[24] = "";
    tok_str(js, obj_get(js, t, n, obj, "status"), status, sizeof(status));
    if (!status[0])
        return 0;
    stream_run_ordinal = ordinal;
    int active = run_status_active(status);
    if (cur_valid && cur_thread.working != active) {
        cur_thread.working = active;
        return 1;
    }
    return 0;
}

static int thread_apply_event(const char *js, jsmntok_t *t, int n, int obj)
{
    char type[80] = "";
    tok_str(js, obj_get(js, t, n, obj, "type"), type, sizeof(type));
    jsmntok_t *payload = obj_get(js, t, n, obj, "payload");
    if (!type[0])
        return 0;
    if (strcmp(type, "turn-item.updated") == 0)
        return payload && payload->type == JSMN_OBJECT
                   ? thread_upsert_item(js, t, n, (int)(payload - t))
                   : 0;
    if (strcmp(type, "message.updated") == 0)
        return payload && payload->type == JSMN_OBJECT
                   ? thread_upsert_message(js, t, n, (int)(payload - t))
                   : 0;
    if (strcmp(type, "run.updated") == 0 || strcmp(type, "run.created") == 0)
        return payload && payload->type == JSMN_OBJECT
                   ? thread_apply_run(js, t, n, (int)(payload - t))
                   : 0;
    if (strcmp(type, "thread.metadata-updated") == 0 ||
        strcmp(type, "thread.created") == 0) {
        if (payload && payload->type == JSMN_OBJECT) {
            char title[160] = "";
            tok_str(js, obj_get(js, t, n, (int)(payload - t), "title"), title,
                    sizeof(title));
            if (title[0] && cur_valid && strcmp(title, cur_thread.title) != 0) {
                copy_text(cur_thread.title, sizeof(cur_thread.title), title);
                return 1;
            }
        }
        return 0;
    }
    if (strncmp(type, "thread.", 7) == 0)
        return 0;
    if (strcmp(type, "runtime-request.updated") == 0 ||
        strcmp(type, "plan.updated") == 0 ||
        strcmp(type, "subagent.updated") == 0 ||
        strcmp(type, "node.updated") == 0 ||
        strcmp(type, "run.output-submitted") == 0 ||
        strcmp(type, "run.background-work-cancelled") == 0 ||
        strncmp(type, "provider-", 9) == 0 ||
        strncmp(type, "run-attempt.", 12) == 0 ||
        strncmp(type, "checkpoint", 10) == 0 ||
        strncmp(type, "context-", 8) == 0)
        return 0;
    /* An event this build does not know. Let HTTP show the full state. */
    thread_need_http = 1;
    return 0;
}

static int thread_apply_snapshot(const char *js, jsmntok_t *t, int n, int obj)
{
    jsmntok_t *projection = obj_get(js, t, n, obj, "projection");
    if (!projection || projection->type != JSMN_OBJECT)
        return 0;
    int pi = (int)(projection - t);
    int silent = chat_count > 0;
    int merge = silent && !chat_reset_view;

    if (!merge) {
        chat_clear();
        active_run_id[0] = 0;
    }
    jsmntok_t *items = obj_get(js, t, n, pi, "visibleTurnItems");
    if (items && items->type == JSMN_ARRAY) {
        int ai = (int)(items - t);
        for (int i = ai + 1; i < n && t[i].start < items->end; i++) {
            if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
                continue;
            jsmntok_t *inside = obj_get(js, t, n, i, "item");
            if (!inside || inside->type != JSMN_OBJECT)
                continue;
            if (merge)
                thread_upsert_item(js, t, n, (int)(inside - t));
            else
                parse_chat_item(js, t, n, (int)(inside - t));
        }
    }

    jsmntok_t *runs = obj_get(js, t, n, pi, "runs");
    if (runs && runs->type == JSMN_ARRAY) {
        int ai = (int)(runs - t);
        int best = -1, best_ord = -1;
        char best_status[24] = "";
        for (int i = ai + 1; i < n && t[i].start < runs->end; i++) {
            if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
                continue;
            char nb[24] = "";
            jsmntok_t *ord = obj_get(js, t, n, i, "ordinal");
            int o = 0;
            if (ord && ord->type == JSMN_PRIMITIVE && tok_str(js, ord, nb, sizeof(nb)))
                o = atoi(nb);
            if (o >= best_ord) {
                best_ord = o;
                best = i;
            }
        }
        if (best >= 0) {
            tok_str(js, obj_get(js, t, n, best, "status"), best_status,
                    sizeof(best_status));
            stream_run_ordinal = best_ord;
            if (cur_valid)
                cur_thread.working = run_status_active(best_status);
        }
    }

    jsmntok_t *th = obj_get(js, t, n, pi, "thread");
    if (th && th->type == JSMN_OBJECT && cur_valid) {
        char title[160] = "";
        tok_str(js, obj_get(js, t, n, (int)(th - t), "title"), title, sizeof(title));
        if (title[0])
            copy_text(cur_thread.title, sizeof(cur_thread.title), title);
    }

    if (merge) {
        /* The snapshot covers recent rows. Keep the older rows already shown. */
        chat_recalc();
        if (chat_count == 0) {
            chat_state = 3;
            chat_scroll = 0;
        } else {
            chat_state = 1;
            int max = chat_max_scroll();
            if (chat_scroll > max)
                chat_scroll = max;
            if (chat_scroll < 0)
                chat_scroll = 0;
        }
        return 1;
    }

    int seen = 0;
    int start = 0;
    for (int i = chat_count - 1; i >= 0; i--) {
        if (is_work_item(&chat_items[i]))
            continue;
        seen++;
        if (seen >= 5) {
            start = i;
            break;
        }
    }
    chat_visible_start = start;
    chat_latest_window = 1;
    chat_reset_view = 0;

    load_thumbnails();
    chat_recalc();
    if (chat_count == 0) {
        chat_state = 3;
        chat_scroll = 0;
    } else {
        chat_state = 1;
        chat_scroll = chat_max_scroll();
        int max = chat_max_scroll();
        if (chat_scroll > max)
            chat_scroll = max;
        if (chat_scroll < 0)
            chat_scroll = 0;
    }
    return 1;
}

/* Apply one complete RPC frame. Returns 1 when the transcript changed. */
static int thread_apply_json(char *json)
{
    int count = 0;
    jsmntok_t *t = big_json_parse(json, &count);
    if (!t) {
        thread_need_http = 1;
        return 0;
    }
    char tag[32] = "";
    tok_str(json, obj_get(json, t, count, 0, "_tag"), tag, sizeof(tag));
    int changed = 0;
    if (strcmp(tag, "Chunk") == 0) {
        jsmntok_t *vals = obj_get(json, t, count, 0, "values");
        if (vals && vals->type == JSMN_ARRAY) {
            int ai = (int)(vals - t);
            for (int i = ai + 1; i < count && t[i].start < vals->end; i++) {
                if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
                    continue;
                char kind[32] = "";
                tok_str(json, obj_get(json, t, count, i, "kind"), kind, sizeof(kind));
                if (strcmp(kind, "snapshot") == 0) {
                    changed |= thread_apply_snapshot(json, t, count, i);
                } else if (strcmp(kind, "event") == 0) {
                    jsmntok_t *ev = obj_get(json, t, count, i, "event");
                    if (ev && ev->type == JSMN_OBJECT)
                        changed |= thread_apply_event(json, t, count, (int)(ev - t));
                } else if (strcmp(kind, "unknown-event") == 0) {
                    thread_need_http = 1;
                }
            }
        }
    } else if (tag[0] && strcmp(tag, "Exit") != 0 && strcmp(tag, "Pong") != 0) {
        thread_need_http = 1;
    }
    free(t);
    return changed;
}

/* UI thread: apply every frame the worker buffered. */
static void thread_apply_pending(void)
{
    if (app.status != ST_THREAD || !cur_valid || chat_sending || hold_active)
        return;
    int changed = 0;
    for (;;) {
        int gen = -1;
        char *json = thread_frame_pop(&gen);
        if (!json)
            break;
        if (gen == stream_gen)
            changed |= thread_apply_json(json);
        free(json);
    }
    if (changed) {
        chat_recalc();
        int max = chat_max_scroll();
        if (chat_scroll > max)
            chat_scroll = max;
        if (chat_scroll < 0)
            chat_scroll = 0;
    }
    if (thread_need_http) {
        long now = now_ms();
        if (now - last_stream_fetch >= 1500) {
            thread_need_http = 0;
            last_stream_fetch = now;
            int was_bottom = chat_scroll >= chat_max_scroll() - 8;
            if (was_bottom && chat_latest_window)
                chat_reset_view = 1;
            chat_silent_refresh = 1;
            fetch_transcript(cur_thread.id);
            chat_silent_refresh = 0;
            return;
        }
    }
    if (changed)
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
 *
 * The 101 answer can arrive in the same read as the first WebSocket frame, so
 * the bytes after the header go back to the caller in `pre`.
 */
static int ws_open(CURL *curl, const char *host, const char *path, char *err,
                   size_t err_size, char *pre, size_t pre_cap, size_t *pre_len)
{
    if (pre_len)
        *pre_len = 0;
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
    if (prelen && pre && pre_cap && pre_len) {
        if (prelen > pre_cap)
            prelen = pre_cap;
        memcpy(pre, hend + 4, prelen);
        *pre_len = prelen;
    }
    return 1;
}

/* Open a ticket, upgrade, send one request, and read the Exit frame. */
static int ws_exchange(const char *request, char *reply, size_t reply_cap, char *err,
                       size_t err_size)
{
    reply[0] = 0;
    err[0] = 0;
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
    char pre[8192];
    size_t prelen = 0;
    if (!ws_open(curl, host, path, err, err_size, pre, sizeof(pre), &prelen)) {
        curl_easy_cleanup(curl);
        return 0;
    }
    if (!ws_send_frame(curl, 1, request, strlen(request))) {
        snprintf(err, err_size, "the request did not leave the reader");
        curl_easy_cleanup(curl);
        return 0;
    }

    char rbuf[65536];
    size_t used = 0;
    if (prelen > sizeof(rbuf))
        prelen = sizeof(rbuf);
    memcpy(rbuf, pre, prelen);
    used = prelen;
    size_t out_len = 0;
    int answered = 0;
    time_t deadline = time(NULL) + 30;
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
                if (out_len + len >= reply_cap) {
                    answered = 1;
                    copy_text(err, err_size, "the socket answer is too long");
                } else {
                    memcpy(reply + out_len, pay, len);
                    out_len += len;
                    reply[out_len] = 0;
                }
                if (fin && !answered) {
                    if (strstr(reply, "\"Exit\"") &&
                        strstr(reply, "\"requestId\":\"1\"")) {
                        answered = 1;
                    } else {
                        out_len = 0;
                        reply[0] = 0;
                    }
                }
            }
            memmove(rbuf, rbuf + h + len, used - (h + len));
            used -= h + len;
            progress = 1;
        }
        if (answered)
            break;
        if (used > sizeof(rbuf) - 8192) {
            copy_text(err, err_size, "the socket answer is too long");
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
    ws_send_frame(curl, 8, "", 0);
    curl_easy_cleanup(curl);

    if (!answered) {
        if (!err[0])
            copy_text(err, err_size, "the server did not answer in time");
        return 0;
    }
    if (!strstr(reply, "\"exit\":{\"_tag\":\"Success\"")) {
        jsmntok_t et[2048];
        int ec = json_parse(reply, et);
        char msg[220] = "";
        if (ec > 0)
            json_string(reply, et, ec, "message", msg, sizeof(msg));
        if (msg[0])
            snprintf(err, err_size, "%s", msg);
        else
            copy_text(err, err_size, "the server refused the command");
        return 0;
    }
    return 1;
}

/* Archived threads leave the normal shell. Load them through the RPC. */
static size_t file_write(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    return fwrite(ptr, size, nmemb, (FILE *)userdata);
}

static int http_download(const char *url, const char *path, char *err, size_t err_size)
{
    CURL *curl = curl_easy_init();
    if (!curl) {
        copy_text(err, err_size, "could not start the download");
        return 0;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        curl_easy_cleanup(curl);
        copy_text(err, err_size, "could not open the image file");
        return 0;
    }
    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "Accept: image/*,*/*");
    if (app.gate_name[0] && app.gate_value[0]) {
        char gate[400];
        snprintf(gate, sizeof(gate), "%s: %s", app.gate_name, app.gate_value);
        headers = curl_slist_append(headers, gate);
    }
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "t3reader-pb629/0.5");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, file_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(curl, CURLOPT_CAINFO, CA_BUNDLE);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    fclose(f);
    if (rc != CURLE_OK) {
        remove(path);
        snprintf(err, err_size, "the image download failed (%s)", curl_easy_strerror(rc));
        return 0;
    }
    if (code != 200) {
        remove(path);
        snprintf(err, err_size, "the image server answered HTTP %ld", code);
        return 0;
    }
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size == 0) {
        remove(path);
        copy_text(err, err_size, "the image file is empty");
        return 0;
    }
    return 1;
}

static int mint_attachment(const char *id, const char *name, const char *mime,
                           char *url, size_t url_size, char *err, size_t err_size)
{
    char ename[400], emime[160];
    json_escape(name, ename, sizeof(ename));
    json_escape(mime, emime, sizeof(emime));
    char payload[1600];
    snprintf(payload, sizeof(payload),
             "{\"resource\":{\"_tag\":\"attachment\",\"attachmentId\":\"%s\","
             "\"fileName\":\"%s\",\"mimeType\":\"%s\",\"disposition\":\"inline\"}}",
             id, ename, emime);
    char request[1800];
    snprintf(request, sizeof(request),
             "{\"_tag\":\"Request\",\"id\":\"1\",\"tag\":\"assets.createUrl\","
             "\"payload\":%s,\"headers\":[]}",
             payload);
    char *reply = (char *)malloc(65536);
    if (!reply) {
        copy_text(err, err_size, "not enough memory");
        return 0;
    }
    if (!ws_exchange(request, reply, 65536, err, err_size)) {
        free(reply);
        return 0;
    }
    jsmntok_t et[4096];
    int ec = json_parse(reply, et);
    char rel[4096] = "";
    if (ec > 0)
        json_string(reply, et, ec, "relativeUrl", rel, sizeof(rel));
    free(reply);
    if (!rel[0]) {
        copy_text(err, err_size, "the server returned no image address");
        return 0;
    }
    if (rel[0] == '/')
        snprintf(url, url_size, "%s%s", app.base, rel);
    else
        snprintf(url, url_size, "%s", rel);
    return 1;
}

static void load_thumbnails(void)
{
    int slot = 0;
    for (int i = 0; i < chat_count && slot < 6; i++) {
        chat_item *it = &chat_items[i];
        if (!it->attach_id[0] || strncmp(it->attach_mime, "image/", 6) != 0)
            continue;
        char url[4600], err[180], path[220];
        if (mint_attachment(it->attach_id, it->attach_name, it->attach_mime, url,
                            sizeof(url), err, sizeof(err))) {
            snprintf(path, sizeof(path), "%s/thumb_%d.tmp", APP_DIR, slot);
            if (http_download(url, path, err, sizeof(err))) {
                if (strstr(it->attach_mime, "png"))
                    it->thumb = LoadPNGStretch(path, 240, 160, 1, 0);
                else
                    it->thumb = LoadJPEG(path, 240, 160, 64, 128, 1);
            }
        }
        slot++;
    }
}

static void open_attachment(const char *id, const char *name, const char *mime)
{
    copy_text(attachment_title, sizeof(attachment_title), name);
    attachment_error[0] = 0;
    attachment_state = 0;
    attachment_bmp = NULL;
    attachment_zoom = 0;
    attachment_last_tap = 0;
    app.status = ST_ATTACHMENT;
    redraw();

    if (strncmp(mime, "image/", 6) != 0) {
        attachment_state = 2;
        copy_text(attachment_error, sizeof(attachment_error),
                  "Only images can be shown on this reader.");
        redraw();
        return;
    }

    char ename[400], emime[160];
    json_escape(name, ename, sizeof(ename));
    json_escape(mime, emime, sizeof(emime));
    char payload[1600];
    snprintf(payload, sizeof(payload),
             "{\"resource\":{\"_tag\":\"attachment\",\"attachmentId\":\"%s\","
             "\"fileName\":\"%s\",\"mimeType\":\"%s\",\"disposition\":\"inline\"}}",
             id, ename, emime);
    char request[1800];
    snprintf(request, sizeof(request),
             "{\"_tag\":\"Request\",\"id\":\"1\",\"tag\":\"assets.createUrl\","
             "\"payload\":%s,\"headers\":[]}",
             payload);
    char *reply = (char *)malloc(65536);
    if (!reply) {
        attachment_state = 2;
        copy_text(attachment_error, sizeof(attachment_error), "Not enough memory.");
        redraw();
        return;
    }
    char err[220] = "";
    if (!ws_exchange(request, reply, 65536, err, sizeof(err))) {
        free(reply);
        attachment_state = 2;
        snprintf(attachment_error, sizeof(attachment_error),
                 "Could not open the attachment: %s.", err);
        redraw();
        return;
    }
    jsmntok_t et[4096];
    int ec = json_parse(reply, et);
    char rel[4096] = "";
    if (ec > 0)
        json_string(reply, et, ec, "relativeUrl", rel, sizeof(rel));
    free(reply);
    if (!rel[0]) {
        attachment_state = 2;
        copy_text(attachment_error, sizeof(attachment_error),
                  "The server did not return an image address.");
        redraw();
        return;
    }
    char url[4600];
    if (rel[0] == '/')
        snprintf(url, sizeof(url), "%s%s", app.base, rel);
    else
        snprintf(url, sizeof(url), "%s", rel);
    char path[220];
    snprintf(path, sizeof(path), "%s/attachment.tmp", APP_DIR);
    if (!http_download(url, path, err, sizeof(err))) {
        attachment_state = 2;
        snprintf(attachment_error, sizeof(attachment_error), "%s.", err);
        redraw();
        return;
    }
    if (strstr(mime, "png"))
        attachment_bmp = LoadPNGStretch(path, 1400, 1400, 1, 0);
    else
        attachment_bmp = LoadJPEG(path, 1400, 1400, 64, 128, 1);
    if (!attachment_bmp) {
        attachment_state = 2;
        copy_text(attachment_error, sizeof(attachment_error),
                  "The reader could not decode this image.");
        redraw();
        return;
    }
    attachment_state = 1;
    redraw();
}

static void fetch_archived(void)
{
    for (int i = 0; i < local_archived_count && thread_count < MAX_THREADS; i++) {
        int dup = 0;
        for (int j = 0; j < thread_count; j++)
            if (strcmp(threads[j].id, local_archived[i].id) == 0) {
                dup = 1;
                break;
            }
        if (!dup)
            threads[thread_count++] = local_archived[i];
    }
    char request[256];
    snprintf(request, sizeof(request),
             "{\"_tag\":\"Request\",\"id\":\"1\","
             "\"tag\":\"orchestration.getArchivedShellSnapshot\","
             "\"payload\":{},\"headers\":[]}");
    const size_t cap = 2 * 1024 * 1024;
    char *body = (char *)malloc(cap);
    char err[160];
    if (!body)
        return;
    if (!ws_exchange(request, body, cap, err, sizeof(err))) {
        free(body);
        return;
    }
    const int max_tokens = 200000;
    jsmntok_t *t = (jsmntok_t *)malloc(sizeof(jsmntok_t) * (size_t)max_tokens);
    if (!t) {
        free(body);
        return;
    }
    jsmn_parser parser;
    jsmn_init(&parser);
    int n = jsmn_parse(&parser, body, strlen(body), t, max_tokens);
    if (n < 1) {
        free(t);
        free(body);
        return;
    }
    jsmntok_t *ta = find_key(body, t, n, "threads");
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
            jsmntok_t *pin = obj_get(body, t, n, i, "pinnedAt");
            jsmntok_t *done_run = obj_get(body, t, n, i, "latestRunCompletedAt");
            jsmntok_t *status = obj_get(body, t, n, i, "status");
            jsmntok_t *arun = obj_get(body, t, n, i, "activityRunStatus");
            jsmntok_t *start = obj_get(body, t, n, i, "activityRunStartedAt");
            jsmntok_t *lstart = obj_get(body, t, n, i, "latestRunStartedAt");
            if (!tok_str(body, id, r->id, sizeof(r->id)))
                continue;
            int dup = 0;
            for (int j = 0; j < thread_count; j++)
                if (strcmp(threads[j].id, r->id) == 0) {
                    dup = 1;
                    break;
                }
            if (dup)
                continue;
            tok_str(body, title, r->title, sizeof(r->title));
            tok_str(body, pid, r->project_id, sizeof(r->project_id));
            tok_str(body, upd, r->updated, sizeof(r->updated));
            r->settled = set && set->type == JSMN_STRING;
            r->snoozed = sno && sno->type == JSMN_STRING;
            r->pinned = pin && pin->type == JSMN_STRING;
            r->archived = 1;
            r->completed_run = done_run && done_run->type == JSMN_STRING;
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
    free(t);
    free(body);
}

static int ws_run_payload(const char *payload, char *err, size_t err_size)
{
    size_t len = strlen(payload) + 256;
    char *request = (char *)malloc(len);
    char *reply = (char *)malloc(65536);
    if (!request || !reply) {
        free(request);
        free(reply);
        copy_text(err, err_size, "not enough memory");
        return 0;
    }
    snprintf(request, len,
             "{\"_tag\":\"Request\",\"id\":\"1\","
             "\"tag\":\"orchestration.dispatchCommand\",\"payload\":%s,\"headers\":[]}",
             payload);
    int ok = ws_exchange(request, reply, 65536, err, err_size);
    free(request);
    free(reply);
    return ok;
}

static int ws_dispatch_message(const char *thread_id, const char *text, char *message_id,
                               size_t message_id_size, char *err, size_t err_size)
{
    message_id[0] = 0;
    char command_id[40], new_message_id[40];
    make_uuid(command_id);
    make_uuid(new_message_id);
    copy_text(message_id, message_id_size, new_message_id);
    size_t esc_size = strlen(text) * 6 + 256;
    char *escaped = (char *)malloc(esc_size);
    if (!escaped) {
        copy_text(err, err_size, "not enough memory");
        return 0;
    }
    json_escape(text, escaped, esc_size);
    size_t payload_size = esc_size + 640;
    char *payload = (char *)malloc(payload_size);
    if (!payload) {
        free(escaped);
        copy_text(err, err_size, "not enough memory");
        return 0;
    }
    snprintf(payload, payload_size,
             "{\"type\":\"message.dispatch\",\"commandId\":\"%s\","
             "\"createdBy\":\"user\",\"creationSource\":\"mobile\","
             "\"threadId\":\"%s\",\"messageId\":\"%s\",\"text\":\"%s\","
             "\"attachments\":[],\"dispatchMode\":{\"type\":\"start_immediately\"}}",
             command_id, thread_id, new_message_id, escaped);
    free(escaped);
    int ok = ws_run_payload(payload, err, err_size);
    free(payload);
    return ok;
}

typedef struct {
    int gen;
    char id[128];
} stream_job;

static int stream_wait_gen(int gen, int seconds)
{
    while (seconds-- > 0) {
        if (gen != stream_gen)
            return 0;
        sleep(1);
    }
    return gen == stream_gen;
}

typedef struct {
    char *data;
    size_t len;
    size_t pos;
} ws_pre_buf;

/* Read exactly `need` bytes, taking the upgrade leftovers first. */
static int ws_read_exact(CURL *curl, ws_pre_buf *pre, char *buf, size_t need,
                         volatile int *genp, int gen)
{
    size_t used = 0;
    while (used < need && pre && pre->pos < pre->len)
        buf[used++] = pre->data[pre->pos++];
    while (used < need) {
        if (*genp != gen)
            return 0;
        size_t got = 0;
        int r = ws_raw_recv(curl, buf + used, need - used, &got, 1000);
        if (r < 0)
            continue;
        if (r == 0)
            return 0;
        used += got;
    }
    return 1;
}

/* Append bytes to a growable frame buffer. Returns 0 on a full or bad buffer. */
static int frame_append(char **buf, size_t *len, size_t *cap, const char *data,
                        size_t n)
{
    if (*len + n + 1 > THREAD_FRAME_MAX_BYTES)
        return 0;
    if (*len + n + 1 > *cap) {
        size_t next = *cap ? *cap : 8192;
        while (next < *len + n + 1)
            next *= 2;
        char *grown = (char *)realloc(*buf, next);
        if (!grown)
            return 0;
        *buf = grown;
        *cap = next;
    }
    memcpy(*buf + *len, data, n);
    *len += n;
    (*buf)[*len] = 0;
    return 1;
}

/*
 * Read one whole WebSocket message. Returns a malloc'd, NUL-terminated
 * payload. Sets `closed` on a close frame or a broken socket.
 */
static char *ws_read_message(CURL *curl, ws_pre_buf *pre, volatile int *genp,
                             int gen, size_t *out_len, int *closed)
{
    *out_len = 0;
    for (int round = 0; round < 8; round++) {
        unsigned char hdr[2];
        if (!ws_read_exact(curl, pre, (char *)hdr, 2, genp, gen))
            return NULL;
        int fin = hdr[0] & 0x80;
        int op = hdr[0] & 0x0f;
        size_t len = hdr[1] & 0x7f;
        if (len == 126) {
            unsigned char ext[2];
            if (!ws_read_exact(curl, pre, (char *)ext, 2, genp, gen))
                return NULL;
            len = ((size_t)ext[0] << 8) | ext[1];
        } else if (len == 127) {
            unsigned char ext[8];
            if (!ws_read_exact(curl, pre, (char *)ext, 8, genp, gen))
                return NULL;
            unsigned long long big = 0;
            for (int i = 0; i < 8; i++)
                big = (big << 8) | ext[i];
            if (big > THREAD_FRAME_MAX_BYTES)
                return NULL;
            len = (size_t)big;
        }
        unsigned char mask[4] = {0, 0, 0, 0};
        int masked = hdr[1] & 0x80;
        if (masked && !ws_read_exact(curl, pre, (char *)mask, 4, genp, gen))
            return NULL;

        if (op == 8) {
            if (closed)
                *closed = 1;
            return NULL;
        }
        if (op == 9) {
            if (len > 125)
                return NULL;
            char ping[125];
            if (!ws_read_exact(curl, pre, ping, len, genp, gen))
                return NULL;
            if (masked)
                for (size_t i = 0; i < len; i++)
                    ping[i] = (char)(ping[i] ^ mask[i & 3]);
            ws_send_frame(curl, 10, ping, len);
            continue;
        }
        if (op != 1 && op != 0 && op != 2) {
            /* Drop a control or unknown frame's payload and carry on. */
            char sink[512];
            size_t left = len;
            while (left > 0) {
                size_t part = left < sizeof(sink) ? left : sizeof(sink);
                if (!ws_read_exact(curl, pre, sink, part, genp, gen))
                    return NULL;
                left -= part;
            }
            continue;
        }
        char *pay = (char *)malloc(len + 1);
        if (!pay)
            return NULL;
        if (!ws_read_exact(curl, pre, pay, len, genp, gen)) {
            free(pay);
            return NULL;
        }
        if (masked)
            for (size_t i = 0; i < len; i++)
                pay[i] = (char)(pay[i] ^ mask[i & 3]);
        pay[len] = 0;
        *out_len = len;
        (void)fin;
        return pay;
    }
    return NULL;
}

/*
 * The subscription carries the data now. A worker collects each complete
 * RPC frame (joining the 48 KB parts) and the UI thread applies it.
 */
static void *thread_stream_thread(void *arg)
{
    stream_job *job = (stream_job *)arg;
    char *out = (char *)malloc(65536);
    if (!out) {
        free(job);
        return NULL;
    }

    while (job->gen == stream_gen) {
        char ticket[1200] = "";
        char url[520];
        snprintf(url, sizeof(url), "%s/api/auth/websocket-ticket/rpc", app.base);
        int code = http_post_api(url, "", out, 65536);
        if (code == 200) {
            jsmntok_t tokens[512];
            int count = json_parse(out, tokens);
            if (count > 0)
                json_string(out, tokens, count, "ticket", ticket, sizeof(ticket));
        }
        if (!ticket[0] || job->gen != stream_gen) {
            if (!stream_wait_gen(job->gen, 3))
                break;
            continue;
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
        if (!url_encode(ticket, enc_ticket, sizeof(enc_ticket)))
            break;
        char path[4600];
        snprintf(path, sizeof(path),
                 "/ws?orchestrationProtocol=2&frameParts=1&wsTicket=%s",
                 enc_ticket);

        CURL *curl = curl_easy_init();
        if (!curl)
            break;
        char err[180];
        char pre[8192];
        size_t prelen = 0;
        if (!ws_open(curl, host, path, err, sizeof(err), pre, sizeof(pre), &prelen)) {
            curl_easy_cleanup(curl);
            if (!stream_wait_gen(job->gen, 3))
                break;
            continue;
        }
        ws_pre_buf source = {pre, prelen, 0};
        char esc_id[240];
        json_escape(job->id, esc_id, sizeof(esc_id));
        char request[600];
        snprintf(request, sizeof(request),
                 "{\"_tag\":\"Request\",\"id\":\"1\","
                 "\"tag\":\"orchestration.subscribeThread\","
                 "\"payload\":{\"threadId\":\"%s\","
                 "\"acceptBoundedSnapshot\":true,"
                 "\"acceptCompactTurnItems\":true,"
                 "\"acceptDeferredWork\":true},\"headers\":[]}",
                 esc_id);
        if (!ws_send_frame(curl, 1, request, strlen(request))) {
            curl_easy_cleanup(curl);
            if (!stream_wait_gen(job->gen, 3))
                break;
            continue;
        }

        int closed = 0;
        char *part = NULL;
        size_t part_len = 0, part_cap = 0;
        while (job->gen == stream_gen && !closed) {
            size_t mlen = 0;
            char *msg = ws_read_message(curl, &source, &stream_gen, job->gen, &mlen,
                                        &closed);
            if (!msg)
                break;
            int is_part = mlen > 0 && (unsigned char)msg[0] == 0x1e;
            const char *body = is_part ? msg + 1 : msg;
            size_t body_len = is_part ? mlen - 1 : mlen;
            if (!frame_append(&part, &part_len, &part_cap, body, body_len)) {
                free(msg);
                free(part);
                part = NULL;
                part_len = part_cap = 0;
                thread_need_http = 1;
                break;
            }
            free(msg);
            if (!is_part) {
                char *whole = part ? part : strdup("");
                part = NULL;
                part_len = part_cap = 0;
                if (whole) {
                    thread_frame_push(whole, job->gen);
                }
                stream_event = 1;
            }
        }
        free(part);
        ws_send_frame(curl, 8, "", 0);
        curl_easy_cleanup(curl);
        if (job->gen != stream_gen)
            break;
        if (!stream_wait_gen(job->gen, 3))
            break;
    }

    free(out);
    free(job);
    return NULL;
}

static void start_thread_stream(void)
{
    if (!cur_valid || !cur_thread.id[0])
        return;
    thread_frames_clear();
    thread_need_http = 0;
    stream_run_ordinal = 0;
    stream_gen++;
    stream_event = 0;
    last_stream_fetch = now_ms();
    stream_job *job = (stream_job *)calloc(1, sizeof(stream_job));
    if (!job)
        return;
    job->gen = stream_gen;
    copy_text(job->id, sizeof(job->id), cur_thread.id);
    pthread_t th;
    if (pthread_create(&th, NULL, thread_stream_thread, job) == 0)
        pthread_detach(th);
    else
        free(job);
}

/* ------------------------------------------------------------------ */
/* Live list updates (orchestration.subscribeShell)                   */
/* ------------------------------------------------------------------ */

#define MAX_SHELL_THREADS 160

static volatile int shell_gen;
static volatile int shell_running;
static volatile int shell_reload;
static pthread_mutex_t shell_lock = PTHREAD_MUTEX_INITIALIZER;
static thread_row shell_threads[MAX_SHELL_THREADS];
static int shell_thread_count;
static struct {
    char id[128];
    char title[96];
} shell_projects[MAX_PROJECTS];
static int shell_project_count;
static int shell_dirty;

static const char *shell_project_title(const char *id)
{
    for (int i = 0; i < shell_project_count; i++)
        if (strcmp(shell_projects[i].id, id) == 0)
            return shell_projects[i].title;
    return "No project";
}

static void shell_parse_thread(const char *js, jsmntok_t *t, int n, int obj,
                               thread_row *r, int archived)
{
    memset(r, 0, sizeof(*r));
    if (!tok_str(js, obj_get(js, t, n, obj, "id"), r->id, sizeof(r->id)))
        return;
    tok_str(js, obj_get(js, t, n, obj, "title"), r->title, sizeof(r->title));
    tok_str(js, obj_get(js, t, n, obj, "projectId"), r->project_id,
            sizeof(r->project_id));
    tok_str(js, obj_get(js, t, n, obj, "updatedAt"), r->updated, sizeof(r->updated));
    jsmntok_t *set = obj_get(js, t, n, obj, "settledAt");
    jsmntok_t *sno = obj_get(js, t, n, obj, "snoozedUntil");
    jsmntok_t *pin = obj_get(js, t, n, obj, "pinnedAt");
    jsmntok_t *arc = obj_get(js, t, n, obj, "archivedAt");
    jsmntok_t *done_run = obj_get(js, t, n, obj, "latestRunCompletedAt");
    char st[32] = "", ar[32] = "";
    tok_str(js, obj_get(js, t, n, obj, "status"), st, sizeof(st));
    tok_str(js, obj_get(js, t, n, obj, "activityRunStatus"), ar, sizeof(ar));
    r->settled = set && set->type == JSMN_STRING;
    r->snoozed = sno && sno->type == JSMN_STRING;
    r->pinned = pin && pin->type == JSMN_STRING;
    r->archived = archived || (arc && arc->type == JSMN_STRING);
    r->completed_run = done_run && done_run->type == JSMN_STRING;
    r->working = strcmp(st, "running") == 0 || strcmp(ar, "running") == 0;
    jsmntok_t *start = obj_get(js, t, n, obj, "activityRunStartedAt");
    if (!tok_str(js, start, r->started, sizeof(r->started)))
        tok_str(js, obj_get(js, t, n, obj, "latestRunStartedAt"), r->started,
                sizeof(r->started));
    copy_text(r->project, sizeof(r->project), shell_project_title(r->project_id));
    copy_text(r->machine, sizeof(r->machine), app.label[0] ? app.label : "server");
}

static int thread_row_same(const thread_row *a, const thread_row *b)
{
    return strcmp(a->id, b->id) == 0 && strcmp(a->project_id, b->project_id) == 0 &&
           strcmp(a->title, b->title) == 0 && strcmp(a->updated, b->updated) == 0 &&
           strcmp(a->started, b->started) == 0 && strcmp(a->project, b->project) == 0 &&
           strcmp(a->machine, b->machine) == 0 && a->settled == b->settled &&
           a->snoozed == b->snoozed && a->pinned == b->pinned &&
           a->archived == b->archived && a->completed_run == b->completed_run &&
           a->working == b->working;
}

static int shell_find_thread(const char *id)
{
    for (int i = 0; i < shell_thread_count; i++)
        if (strcmp(shell_threads[i].id, id) == 0)
            return i;
    return -1;
}

static void shell_upsert_thread(const char *js, jsmntok_t *t, int n, int obj,
                                int archived)
{
    thread_row r;
    shell_parse_thread(js, t, n, obj, &r, archived);
    if (!r.id[0])
        return;
    int at = shell_find_thread(r.id);
    if (at >= 0) {
        if (!thread_row_same(&shell_threads[at], &r)) {
            shell_threads[at] = r;
            shell_dirty = 1;
        }
        return;
    }
    if (shell_thread_count >= MAX_SHELL_THREADS)
        return;
    shell_threads[shell_thread_count++] = r;
    shell_dirty = 1;
}

static void shell_remove_thread(const char *id)
{
    if (!id || !id[0])
        return;
    for (int i = 0; i < shell_thread_count; i++)
        if (strcmp(shell_threads[i].id, id) == 0) {
            shell_threads[i] = shell_threads[shell_thread_count - 1];
            shell_thread_count--;
            shell_dirty = 1;
            return;
        }
}

static void shell_upsert_project(const char *js, jsmntok_t *t, int n, int obj)
{
    char id[128] = "";
    if (!tok_str(js, obj_get(js, t, n, obj, "id"), id, sizeof(id)) || !id[0])
        return;
    char title[96] = "";
    tok_str(js, obj_get(js, t, n, obj, "title"), title, sizeof(title));
    for (int i = 0; i < shell_project_count; i++)
        if (strcmp(shell_projects[i].id, id) == 0) {
            if (strcmp(shell_projects[i].title, title) != 0) {
                copy_text(shell_projects[i].title, sizeof(shell_projects[0].title),
                          title);
                shell_dirty = 1;
            }
            return;
        }
    if (shell_project_count >= MAX_PROJECTS)
        return;
    copy_text(shell_projects[shell_project_count].id,
              sizeof(shell_projects[0].id), id);
    copy_text(shell_projects[shell_project_count].title,
              sizeof(shell_projects[0].title), title);
    shell_project_count++;
    shell_dirty = 1;
}

static void shell_remove_project(const char *id)
{
    for (int i = 0; i < shell_project_count; i++)
        if (strcmp(shell_projects[i].id, id) == 0) {
            shell_projects[i] = shell_projects[shell_project_count - 1];
            shell_project_count--;
            shell_dirty = 1;
            return;
        }
}

static int shell_array_threads(const char *js, jsmntok_t *t, int n, int arr,
                               int archived)
{
    int count = 0;
    if (!arr || t[arr].type != JSMN_ARRAY)
        return 0;
    for (int i = arr + 1; i < n && t[i].start < t[arr].end; i++) {
        if (t[i].parent != arr || t[i].type != JSMN_OBJECT)
            continue;
        shell_upsert_thread(js, t, n, i, archived);
        count++;
    }
    return count;
}

static void shell_apply_snapshot(const char *js, jsmntok_t *t, int n, int obj)
{
    jsmntok_t *snap = obj_get(js, t, n, obj, "snapshot");
    if (!snap || snap->type != JSMN_OBJECT)
        return;
    int si = (int)(snap - t);
    /* A second snapshot carries only resolved project identities. */
    int project_only = obj_get(js, t, n, obj, "resolvedRepositoryIdentityRoots") != NULL;
    jsmntok_t *pa = obj_get(js, t, n, si, "projects");
    if (pa && pa->type == JSMN_ARRAY) {
        if (!project_only)
            shell_project_count = 0;
        int ai = (int)(pa - t);
        for (int i = ai + 1; i < n && t[i].start < pa->end; i++) {
            if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
                continue;
            char id[128] = "";
            if (!tok_str(js, obj_get(js, t, n, i, "id"), id, sizeof(id)) || !id[0])
                continue;
            int at = -1;
            for (int j = 0; j < shell_project_count; j++)
                if (strcmp(shell_projects[j].id, id) == 0) {
                    at = j;
                    break;
                }
            if (at < 0) {
                if (shell_project_count >= MAX_PROJECTS)
                    continue;
                at = shell_project_count++;
                copy_text(shell_projects[at].id, sizeof(shell_projects[0].id), id);
            }
            char title[96] = "";
            tok_str(js, obj_get(js, t, n, i, "title"), title, sizeof(title));
            if (strcmp(shell_projects[at].title, title) != 0) {
                copy_text(shell_projects[at].title,
                          sizeof(shell_projects[0].title), title);
                shell_dirty = 1;
            }
        }
        shell_dirty = 1;
    }
    if (project_only)
        return;
    shell_thread_count = 0;
    jsmntok_t *active = obj_get(js, t, n, si, "threads");
    if (active && active->type == JSMN_ARRAY)
        shell_array_threads(js, t, n, (int)(active - t), 0);
    jsmntok_t *archived = obj_get(js, t, n, si, "archivedThreads");
    if (archived && archived->type == JSMN_ARRAY)
        shell_array_threads(js, t, n, (int)(archived - t), 1);
    shell_dirty = 1;
}

static void shell_apply_json(char *json)
{
    int count = 0;
    jsmntok_t *t = big_json_parse(json, &count);
    if (!t) {
        shell_reload = 1;
        return;
    }
    char tag[32] = "";
    tok_str(json, obj_get(json, t, count, 0, "_tag"), tag, sizeof(tag));
    if (strcmp(tag, "Chunk") == 0) {
        jsmntok_t *vals = obj_get(json, t, count, 0, "values");
        if (vals && vals->type == JSMN_ARRAY) {
            int ai = (int)(vals - t);
            for (int i = ai + 1; i < count && t[i].start < vals->end; i++) {
                if (t[i].parent != ai || t[i].type != JSMN_OBJECT)
                    continue;
                char kind[40] = "";
                tok_str(json, obj_get(json, t, count, i, "kind"), kind,
                        sizeof(kind));
                if (strcmp(kind, "snapshot") == 0) {
                    shell_apply_snapshot(json, t, count, i);
                } else if (strcmp(kind, "thread.updated") == 0) {
                    char loc[24] = "";
                    tok_str(json, obj_get(json, t, count, i, "location"), loc,
                            sizeof(loc));
                    jsmntok_t *th = obj_get(json, t, count, i, "thread");
                    if (th && th->type == JSMN_OBJECT)
                        shell_upsert_thread(json, t, count, (int)(th - t),
                                            strcmp(loc, "archive") == 0);
                } else if (strcmp(kind, "thread.removed") == 0) {
                    char id[128] = "";
                    tok_str(json, obj_get(json, t, count, i, "threadId"), id,
                            sizeof(id));
                    shell_remove_thread(id);
                } else if (strcmp(kind, "project.updated") == 0) {
                    jsmntok_t *pr = obj_get(json, t, count, i, "project");
                    if (pr && pr->type == JSMN_OBJECT)
                        shell_upsert_project(json, t, count, (int)(pr - t));
                } else if (strcmp(kind, "project.removed") == 0) {
                    char id[128] = "";
                    tok_str(json, obj_get(json, t, count, i, "projectId"), id,
                            sizeof(id));
                    shell_remove_project(id);
                } else if (strcmp(kind, "snapshot-required") == 0) {
                    shell_reload = 1;
                }
            }
        }
    } else if (tag[0] && strcmp(tag, "Exit") != 0 && strcmp(tag, "Pong") != 0) {
        shell_reload = 1;
    }
    free(t);
}

/* UI thread: publish the worker's changes into the visible list. */
static void shell_shadow_take(void)
{
    int dirty = 0;
    pthread_mutex_lock(&shell_lock);
    if (shell_dirty) {
        int count = shell_thread_count < MAX_THREADS ? shell_thread_count
                                                     : MAX_THREADS;
        memcpy(threads, shell_threads, sizeof(thread_row) * (size_t)count);
        thread_count = count;
        int pc = shell_project_count < MAX_PROJECTS ? shell_project_count : MAX_PROJECTS;
        memcpy(projects, shell_projects, sizeof(projects[0]) * (size_t)pc);
        project_count = pc;
        shell_dirty = 0;
        dirty = 1;
    }
    pthread_mutex_unlock(&shell_lock);
    if (!dirty)
        return;
    /* The server is the source for archived state; drop stale local rows. */
    for (int i = 0; i < local_archived_count;) {
        int found = 0;
        for (int j = 0; j < thread_count; j++)
            if (strcmp(threads[j].id, local_archived[i].id) == 0) {
                found = 1;
                break;
            }
        if (found) {
            local_archived[i] = local_archived[local_archived_count - 1];
            local_archived_count--;
        } else {
            i++;
        }
    }
    for (int i = 0; i < local_archived_count && thread_count < MAX_THREADS; i++) {
        int dup = 0;
        for (int j = 0; j < thread_count; j++)
            if (strcmp(threads[j].id, local_archived[i].id) == 0) {
                dup = 1;
                break;
            }
        if (!dup)
            threads[thread_count++] = local_archived[i];
    }
    app.threads_loaded = 1;
    if (app.status == ST_CONNECTED || app.status == ST_ACTIONS)
        redraw();
}

static void *shell_stream_thread(void *arg)
{
    int gen = *(int *)arg;
    free(arg);
    char *out = (char *)malloc(65536);
    if (!out) {
        if (gen == shell_gen)
            shell_running = 0;
        return NULL;
    }

    while (gen == shell_gen) {
        char ticket[1200] = "";
        char url[520];
        snprintf(url, sizeof(url), "%s/api/auth/websocket-ticket/rpc", app.base);
        int code = http_post_api(url, "", out, 65536);
        if (code == 200) {
            jsmntok_t tokens[512];
            int count = json_parse(out, tokens);
            if (count > 0)
                json_string(out, tokens, count, "ticket", ticket, sizeof(ticket));
        }
        if (!ticket[0] || gen != shell_gen) {
            sleep(3);
            continue;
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
        if (!url_encode(ticket, enc_ticket, sizeof(enc_ticket)))
            break;
        char path[4600];
        snprintf(path, sizeof(path),
                 "/ws?orchestrationProtocol=2&frameParts=1&wsTicket=%s",
                 enc_ticket);

        CURL *curl = curl_easy_init();
        if (!curl)
            break;
        char err[180];
        char pre[8192];
        size_t prelen = 0;
        if (!ws_open(curl, host, path, err, sizeof(err), pre, sizeof(pre), &prelen)) {
            curl_easy_cleanup(curl);
            sleep(3);
            continue;
        }
        ws_pre_buf source = {pre, prelen, 0};
        char request[320];
        snprintf(request, sizeof(request),
                 "{\"_tag\":\"Request\",\"id\":\"1\","
                 "\"tag\":\"orchestration.subscribeShell\","
                 "\"payload\":{\"omitIdleSubagents\":true,"
                 "\"omitOlderSettled\":true},\"headers\":[]}");
        if (!ws_send_frame(curl, 1, request, strlen(request))) {
            curl_easy_cleanup(curl);
            sleep(3);
            continue;
        }

        int closed = 0;
        char *part = NULL;
        size_t part_len = 0, part_cap = 0;
        while (gen == shell_gen && !closed) {
            size_t mlen = 0;
            char *msg = ws_read_message(curl, &source, &shell_gen, gen, &mlen,
                                        &closed);
            if (!msg)
                break;
            int is_part = mlen > 0 && (unsigned char)msg[0] == 0x1e;
            const char *body = is_part ? msg + 1 : msg;
            size_t body_len = is_part ? mlen - 1 : mlen;
            if (!frame_append(&part, &part_len, &part_cap, body, body_len)) {
                free(msg);
                shell_reload = 1;
                break;
            }
            free(msg);
            if (!is_part) {
                char *whole = part ? part : strdup("");
                part = NULL;
                part_len = part_cap = 0;
                if (whole) {
                    pthread_mutex_lock(&shell_lock);
                    shell_apply_json(whole);
                    pthread_mutex_unlock(&shell_lock);
                    free(whole);
                }
            }
        }
        free(part);
        ws_send_frame(curl, 8, "", 0);
        curl_easy_cleanup(curl);
        if (gen != shell_gen)
            break;
        sleep(3);
    }

    free(out);
    if (gen == shell_gen)
        shell_running = 0;
    return NULL;
}

static void ensure_shell_stream(void)
{
    int want = app.threads_loaded &&
               (app.status == ST_CONNECTED || app.status == ST_ACTIONS ||
                app.status == ST_PROJECTS || app.status == ST_REFRESH);
    if (want && !shell_running) {
        shell_running = 1;
        shell_gen++;
        int *arg = (int *)malloc(sizeof(int));
        if (!arg) {
            shell_running = 0;
            return;
        }
        *arg = shell_gen;
        pthread_t th;
        if (pthread_create(&th, NULL, shell_stream_thread, arg) == 0)
            pthread_detach(th);
        else {
            free(arg);
            shell_running = 0;
        }
    } else if (!want && shell_running) {
        shell_gen++;
        shell_running = 0;
    }
    if (shell_reload && app.status == ST_CONNECTED) {
        shell_reload = 0;
        fetch_threads();
    }
}

static void close_thread(void)
{
    thread_depth = 0;
    watch_gen++;
    stream_gen++;
    thread_frames_clear();
    chat_clear();
    chat_error[0] = 0;
    chat_status[0] = 0;
    chat_sending = 0;
    app.status = ST_CONNECTED;
    scroll_y = list_scroll_saved;
    redraw();
}

static void open_subagent_thread(const char *id, const char *title, int working)
{
    if (!id || !id[0])
        return;
    thread_parent = cur_thread;
    thread_parent_scroll = chat_scroll;
    thread_parent_start = chat_visible_start;
    thread_parent_latest = chat_latest_window;
    thread_depth = 1;
    memset(&cur_thread, 0, sizeof(cur_thread));
    copy_text(cur_thread.id, sizeof(cur_thread.id), id);
    copy_text(cur_thread.title, sizeof(cur_thread.title),
              title && title[0] ? title : "Subagent");
    copy_text(cur_thread.project, sizeof(cur_thread.project), "Subagent");
    copy_text(cur_thread.machine, sizeof(cur_thread.machine),
              app.label[0] ? app.label : "server");
    cur_thread.working = working;
    cur_valid = 1;
    watch_gen++;
    stream_gen++;
    chat_visible_start = 0;
    chat_reset_view = 1;
    chat_scroll = 0;
    app.status = ST_THREAD;
    fetch_transcript(cur_thread.id);
    start_watch();
    start_thread_stream();
}

static void thread_go_back(void)
{
    if (thread_depth > 0) {
        int scroll = thread_parent_scroll;
        int start = thread_parent_start;
        watch_gen++;
        stream_gen++;
        cur_thread = thread_parent;
        thread_depth = 0;
        chat_reset_view = 0;
        chat_visible_start = start;
        chat_latest_window = thread_parent_latest;
        chat_silent_refresh = 1;
        fetch_transcript(cur_thread.id);
        chat_silent_refresh = 0;
        chat_scroll = scroll;
        int max = chat_max_scroll();
        if (chat_scroll > max)
            chat_scroll = max;
        if (chat_scroll < 0)
            chat_scroll = 0;
        start_watch();
        start_thread_stream();
        redraw();
        return;
    }
    close_thread();
}

static void open_thread(int index)
{
    if (index < 0 || index >= thread_count)
        return;
    watch_gen++;
    stream_gen++;
    cur_thread = threads[index];
    cur_valid = 1;
    thread_depth = 0;
    list_scroll_saved = scroll_y;
    chat_scroll = 0;
    chat_visible_start = 0;
    chat_latest_window = 1;
    chat_reset_view = 1;
    app.status = ST_THREAD;
    fetch_transcript(cur_thread.id);
    start_watch();
    start_thread_stream();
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

/* ------------------------------------------------------------------ */
/* Thread actions and press and hold                                  */
/* ------------------------------------------------------------------ */

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void snooze_until(int choice, char *out, size_t size)
{
    time_t now = time(NULL);
    time_t wake = now;
    struct tm tm;
    localtime_r(&now, &tm);
    if (choice == 1) {
        wake = now + 3600;
    } else {
        if (choice == 2) {
            tm.tm_hour = 20;
            tm.tm_min = 0;
            tm.tm_sec = 0;
            wake = mktime(&tm);
            if (wake <= now) {
                tm.tm_hour = 23;
                wake = mktime(&tm);
            }
            if (wake <= now) {
                tm.tm_mday += 1;
                tm.tm_hour = 9;
                wake = mktime(&tm);
            }
        } else if (choice == 3) {
            tm.tm_mday += 1;
            tm.tm_hour = 9;
            tm.tm_min = 0;
            tm.tm_sec = 0;
            wake = mktime(&tm);
        } else {
            int add = (1 - tm.tm_wday + 7) % 7;
            if (add == 0)
                add = 7;
            tm.tm_mday += add;
            tm.tm_hour = 9;
            tm.tm_min = 0;
            tm.tm_sec = 0;
            wake = mktime(&tm);
        }
    }
    struct tm utc;
    gmtime_r(&wake, &utc);
    strftime(out, size, "%Y-%m-%dT%H:%M:%SZ", &utc);
}

static void thread_do_action(int action, int index);

static int thread_build_payload(int action, int index, char *payload, size_t cap,
                                char *err, size_t err_size)
{
    if (index < 0 || index >= thread_count) {
        copy_text(err, err_size, "the thread is no longer in the list");
        return 0;
    }
    thread_row *r = &threads[index];
    char cid[40];
    make_uuid(cid);
    if (action == ACT_RENAME) {
        char title[1200];
        json_escape(sheet_rename, title, sizeof(title));
        snprintf(payload, cap,
                 "{\"type\":\"thread.metadata.update\",\"commandId\":\"%s\","
                 "\"threadId\":\"%s\",\"title\":\"%s\"}",
                 cid, r->id, title);
        return 1;
    }
    if (action == ACT_SNOOZE_1H || action == ACT_SNOOZE_TONIGHT ||
        action == ACT_SNOOZE_TOMORROW || action == ACT_SNOOZE_WEEK) {
        int choice = action == ACT_SNOOZE_1H ? 1
                     : action == ACT_SNOOZE_TONIGHT ? 2
                     : action == ACT_SNOOZE_TOMORROW ? 3
                                                    : 4;
        char when[40];
        snooze_until(choice, when, sizeof(when));
        snprintf(payload, cap,
                 "{\"type\":\"thread.snooze\",\"commandId\":\"%s\","
                 "\"threadId\":\"%s\",\"snoozedUntil\":\"%s\"}",
                 cid, r->id, when);
        return 1;
    }
    const char *type = NULL;
    switch (action) {
    case ACT_PIN: type = "thread.pin"; break;
    case ACT_UNPIN: type = "thread.unpin"; break;
    case ACT_SETTLE: type = "thread.settle"; break;
    case ACT_UNSETTLE: type = "thread.unsettle"; break;
    case ACT_UNSNOOZE: type = "thread.unsnooze"; break;
    case ACT_MARK_UNREAD: type = "thread.mark-unread"; break;
    case ACT_ARCHIVE: type = "thread.archive"; break;
    case ACT_UNARCHIVE: type = "thread.unarchive"; break;
    case ACT_DELETE_CONFIRM: type = "thread.delete"; break;
    default: break;
    }
    if (!type) {
        copy_text(err, err_size, "unknown thread action");
        return 0;
    }
    if (action == ACT_UNSETTLE || action == ACT_UNSNOOZE)
        snprintf(payload, cap,
                 "{\"type\":\"%s\",\"commandId\":\"%s\",\"threadId\":\"%s\","
                 "\"reason\":\"user\"}",
                 type, cid, r->id);
    else
        snprintf(payload, cap,
                 "{\"type\":\"%s\",\"commandId\":\"%s\",\"threadId\":\"%s\"}",
                 type, cid, r->id);
    return 1;
}

static const char *action_done_text(int action)
{
    switch (action) {
    case ACT_PIN: return "Thread pinned.";
    case ACT_UNPIN: return "Thread unpinned.";
    case ACT_SETTLE: return "Thread settled.";
    case ACT_UNSETTLE: return "Thread un-settled.";
    case ACT_UNSNOOZE: return "Thread woken.";
    case ACT_RENAME: return "Thread renamed.";
    case ACT_MARK_UNREAD: return "Thread marked unread.";
    case ACT_ARCHIVE: return "Thread archived.";
    case ACT_UNARCHIVE: return "Thread unarchived.";
    case ACT_DELETE_CONFIRM: return "Thread deleted.";
    case ACT_SNOOZE_1H:
    case ACT_SNOOZE_TONIGHT:
    case ACT_SNOOZE_TOMORROW:
    case ACT_SNOOZE_WEEK: return "Thread snoozed.";
    default: return "Done.";
    }
}

static void thread_do_action(int action, int index)
{
    if (sheet_id[0]) {
        for (int i = 0; i < thread_count; i++)
            if (strcmp(threads[i].id, sheet_id) == 0) {
                index = i;
                break;
            }
    }
    char payload[2048];
    char err[240] = "";
    if (!thread_build_payload(action, index, payload, sizeof(payload), err, sizeof(err))) {
        if (app.status == ST_ACTIONS)
            copy_text(sheet_error, sizeof(sheet_error), err);
        else {
            copy_text(list_toast, sizeof(list_toast), err);
            list_toast_error = 1;
        }
        redraw();
        return;
    }
    int ok = ws_run_payload(payload, err, sizeof(err));
    if (!ok) {
        if (app.status == ST_ACTIONS)
            copy_text(sheet_error, sizeof(sheet_error), err);
        else {
            copy_text(list_toast, sizeof(list_toast), err);
            list_toast_error = 1;
        }
        redraw();
        return;
    }
    if (action == ACT_ARCHIVE && index >= 0 && index < thread_count) {
        if (local_archived_count < MAX_LOCAL_ARCHIVED) {
            local_archived[local_archived_count] = threads[index];
            local_archived[local_archived_count].archived = 1;
            local_archived_count++;
        }
    } else if (action == ACT_UNARCHIVE && index >= 0 && index < thread_count) {
        for (int i = 0; i < local_archived_count; i++)
            if (strcmp(local_archived[i].id, threads[index].id) == 0) {
                local_archived[i] = local_archived[local_archived_count - 1];
                local_archived_count--;
                break;
            }
    }
    app.status = ST_CONNECTED;
    sheet_thread = -1;
    sheet_page = 0;
    fetch_threads();
    copy_text(list_toast, sizeof(list_toast), action_done_text(action));
    list_toast_error = 0;
    redraw();
    SetWeakTimer("toast", toast_tick, 4000);
}

static void toast_tick(void)
{
    if (!list_toast[0])
        return;
    list_toast[0] = 0;
    redraw();
}

static void open_actions(int index)
{
    if (index < 0 || index >= thread_count)
        return;
    sheet_thread = index;
    copy_text(sheet_id, sizeof(sheet_id), threads[index].id);
    sheet_page = 0;
    sheet_error[0] = 0;
    app.status = ST_ACTIONS;
    redraw();
}

static void close_actions(void)
{
    app.status = ST_CONNECTED;
    sheet_thread = -1;
    sheet_page = 0;
    sheet_error[0] = 0;
    redraw();
}

static void rename_done(char *text)
{
    if (!text || !text[0] || sheet_thread < 0 ||
        (sheet_thread < thread_count && strcmp(text, threads[sheet_thread].title) == 0)) {
        sheet_page = 0;
        sheet_error[0] = 0;
        redraw();
        return;
    }
    char tmp[200];
    copy_text(tmp, sizeof(tmp), text);
    copy_text(sheet_rename, sizeof(sheet_rename), tmp);
    thread_do_action(ACT_RENAME, sheet_thread);
}

static void open_rename_keyboard(void)
{
    if (sheet_thread < 0 || sheet_thread >= thread_count)
        return;
    copy_text(sheet_rename, sizeof(sheet_rename), threads[sheet_thread].title);
    OpenKeyboard("Rename thread", sheet_rename, sizeof(sheet_rename) - 1, 0, rename_done);
}

static int isqrt_int(int v)
{
    int r = 0;
    while ((r + 1) * (r + 1) <= v)
        r++;
    return r;
}

static void draw_hold_circle(int pct)
{
    int r = hold_r;
    int size = 2 * r + 4;
    FillArea(hold_cx - r - 2, hold_cy - r - 2, size, size, COL_BG);
    DrawCircle(hold_cx, hold_cy, r, COL_FG);
    DrawCircle(hold_cx, hold_cy, r - 2, COL_BG);
    int inner = r - 3;
    int fill = (2 * inner) * pct / 100;
    for (int i = 0; i < fill; i++) {
        int dy = inner - i;
        int half = isqrt_int(inner * inner - dy * dy);
        DrawLine(hold_cx - half, hold_cy + dy, hold_cx + half, hold_cy + dy, COL_FG);
    }
    PartialUpdate(hold_cx - r - 4, hold_cy - r - 4, size + 8, size + 8);
}

static void hold_tick(void);

static void start_hold(int action, int index, int cx, int cy, int r, int ox, int oy)
{
    hold_active = 1;
    hold_action = action;
    hold_thread = index;
    hold_cx = cx;
    hold_cy = cy;
    hold_r = r;
    hold_origin_x = ox;
    hold_origin_y = oy;
    hold_start_ms = now_ms();
    draw_hold_circle(0);
    SetWeakTimer("holdtick", hold_tick, 40);
}

static void cancel_hold(void)
{
    if (!hold_active)
        return;
    hold_active = 0;
    int size = 2 * hold_r + 4;
    FillArea(hold_cx - hold_r - 2, hold_cy - hold_r - 2, size, size, COL_BG);
    PartialUpdate(hold_cx - hold_r - 4, hold_cy - hold_r - 4, size + 8, size + 8);
}

static void hold_tick(void)
{
    if (!hold_active)
        return;
    long elapsed = now_ms() - hold_start_ms;
    int pct = (int)(elapsed * 100 / 1500);
    if (pct >= 100) {
        int action = hold_action;
        int index = hold_thread;
        hold_active = 0;
        hold_fired = 1;
        if (action == ACT_SHEET)
            open_actions(index);
        else
            thread_do_action(action, index);
        return;
    }
    draw_hold_circle(pct);
    SetWeakTimer("holdtick", hold_tick, 40);
}

/* Return 1 when this point starts a hold. */
static int touch_hold_start(int x, int y)
{
    if (app.status == ST_CONNECTED && app.threads_loaded) {
        for (int k = 0; k < card_count; k++) {
            int cy = card_y[k];
            int ch = card_h[k];
            if (!inside(x, y, 24, cy, 710, ch))
                continue;
            /* Any hold on the row opens the full action sheet. */
            start_hold(ACT_SHEET, card_thread[k], 710, cy + 80, 16, x, y);
            return 1;
        }
        return 0;
    }
    if (app.status == ST_ACTIONS) {
        for (int i = 0; i < sheet_row_count; i++) {
            if (!inside(x, y, 24, sheet_row_y[i], 710, sheet_row_h[i]))
                continue;
            if (!sheet_row_hold[i])
                return 0;
            start_hold(sheet_row_action[i], sheet_thread, 700, sheet_row_y[i] + 29, 18,
                       x, y);
            return 1;
        }
    }
    return 0;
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

static char question_buf[500];

static void thread_after_command(const char *ok_text, const char *err)
{
    if (err && err[0]) {
        snprintf(chat_status, sizeof(chat_status), "Not sent: %s.", err);
        redraw();
        return;
    }
    copy_text(chat_status, sizeof(chat_status), ok_text);
    fetch_transcript(cur_thread.id);
    copy_text(chat_status, sizeof(chat_status), ok_text);
    redraw();
}

static void thread_respond_approval(const char *request_id, const char *decision)
{
    char cid[40];
    make_uuid(cid);
    char payload[800];
    snprintf(payload, sizeof(payload),
             "{\"type\":\"runtime-request.respond\",\"commandId\":\"%s\","
             "\"threadId\":\"%s\",\"requestId\":\"%s\",\"decision\":\"%s\"}",
             cid, cur_thread.id, request_id, decision);
    char err[220] = "";
    int ok = ws_run_payload(payload, err, sizeof(err));
    thread_after_command(ok ? "Approval sent." : NULL, ok ? NULL : err);
}

static void thread_respond_answer(const char *request_id, const char *question_id,
                                  const char *answer)
{
    char cid[40];
    make_uuid(cid);
    char esc[700];
    json_escape(answer, esc, sizeof(esc));
    char payload[1400];
    snprintf(payload, sizeof(payload),
             "{\"type\":\"runtime-request.respond\",\"commandId\":\"%s\","
             "\"threadId\":\"%s\",\"requestId\":\"%s\",\"answers\":{\"%s\":\"%s\"}}",
             cid, cur_thread.id, request_id, question_id, esc);
    char err[220] = "";
    int ok = ws_run_payload(payload, err, sizeof(err));
    thread_after_command(ok ? "Answer sent." : NULL, ok ? NULL : err);
}

static void thread_retry(const char *run_id)
{
    char cid[40];
    make_uuid(cid);
    char payload[800];
    snprintf(payload, sizeof(payload),
             "{\"type\":\"prepared-run.retry\",\"commandId\":\"%s\","
             "\"threadId\":\"%s\",\"runId\":\"%s\"}",
             cid, cur_thread.id, run_id);
    char err[220] = "";
    int ok = ws_run_payload(payload, err, sizeof(err));
    thread_after_command(ok ? "Retry requested." : NULL, ok ? NULL : err);
}

static void thread_stop(void)
{
    if (!active_run_id[0]) {
        copy_text(chat_status, sizeof(chat_status), "No active run to stop.");
        redraw();
        return;
    }
    char cid[40];
    make_uuid(cid);
    char payload[800];
    snprintf(payload, sizeof(payload),
             "{\"type\":\"run.interrupt\",\"commandId\":\"%s\","
             "\"threadId\":\"%s\",\"runId\":\"%s\",\"holdQueue\":true}",
             cid, cur_thread.id, active_run_id);
    char err[220] = "";
    int ok = ws_run_payload(payload, err, sizeof(err));
    thread_after_command(ok ? "Stop requested." : NULL, ok ? NULL : err);
}

static void answer_done(char *text)
{
    if (!text || !text[0]) {
        redraw();
        return;
    }
    thread_respond_answer(pending_request_id, pending_question_id, text);
}

static void open_answer_keyboard(const char *request_id, const char *question_id)
{
    copy_text(pending_request_id, sizeof(pending_request_id), request_id);
    copy_text(pending_question_id, sizeof(pending_question_id), question_id);
    copy_text(question_buf, sizeof(question_buf), "");
    OpenKeyboard("Type an answer", question_buf, sizeof(question_buf) - 1, 0,
                 answer_done);
}

static void add_chat_zone(chat_zone_kind kind, int x, int y, int w, int h,
                          const char *request, const char *value, const char *qid,
                          const char *run)
{
    if (chat_zone_count >= 48)
        return;
    chat_zone *z = &chat_zones[chat_zone_count++];
    memset(z, 0, sizeof(*z));
    z->kind = kind;
    z->x = x;
    z->y = y;
    z->w = w;
    z->h = h;
    if (request)
        copy_text(z->request_id, sizeof(z->request_id), request);
    if (value)
        copy_text(z->value, sizeof(z->value), value);
    if (qid)
        copy_text(z->question_id, sizeof(z->question_id), qid);
    if (run)
        copy_text(z->run_id, sizeof(z->run_id), run);
}

static void draw_attachment_line(const char *s, int x, int y, int width, int openable)
{
    if (!s || !s[0])
        return;
    draw_icon_soft(IC_PAPERCLIP, x, y + 2, 18);
    int text_w = width - 26 - (openable ? 22 : 0);
    SetFont(font_small, COL_2);
    char fit[420];
    fit_text(s, text_w, fit, sizeof(fit));
    DrawTextRect(x + 26, y, text_w, 22, fit, ALIGN_LEFT | VALIGN_TOP);
    if (openable)
        draw_icon_soft(IC_CHEV_R, x + width - 18, y + 2, 18);
}

static void add_attachment_zone(int x, int y, int w, int h, const chat_item *item)
{
    add_chat_zone(CZ_ATTACHMENT, x, y, w, h, NULL, NULL, NULL, NULL);
    if (chat_zone_count > 0) {
        chat_zone *z = &chat_zones[chat_zone_count - 1];
        copy_text(z->attach_id, sizeof(z->attach_id), item->attach_id);
        copy_text(z->attach_name, sizeof(z->attach_name), item->attach_name);
        copy_text(z->attach_mime, sizeof(z->attach_mime), item->attach_mime);
    }
}

static void draw_chat_content(chat_item *item, int y)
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
        int th = text_height(item->text, font_body, bw - 32, 30);
        int ay = y + 36 + th + 4;
        if (item->thumb) {
            int tw = item->thumb->width, thh = item->thumb->height;
            draw_round_rect(bx + 16, ay, tw + 2, thh + 2, 4);
            StretchBitmap(bx + 17, ay + 1, tw, thh, item->thumb, 0);
            add_attachment_zone(bx + 16, ay, tw + 2, thh + 2, item);
            ay += thh + 10;
        }
        if (item->detail && item->detail[0]) {
            draw_attachment_line(item->detail, bx + 16, ay, bw - 32,
                                 item->attach_id[0] != 0);
            if (item->attach_id[0])
                add_attachment_zone(bx + 16, ay - 2, bw - 32, 26, item);
        }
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
        int th = text_height(item->text, font_body, w - 64, 30);
        int ay = y + 26 + th + 4;
        if (item->thumb) {
            int tw = item->thumb->width, thh = item->thumb->height;
            draw_round_rect(32, ay, tw + 2, thh + 2, 4);
            StretchBitmap(33, ay + 1, tw, thh, item->thumb, 0);
            add_attachment_zone(32, ay, tw + 2, thh + 2, item);
            ay += thh + 10;
        }
        if (item->detail && item->detail[0]) {
            draw_attachment_line(item->detail, 32, ay, w - 64,
                                 item->attach_id[0] != 0);
            if (item->attach_id[0])
                add_attachment_zone(32, ay - 2, w - 64, 26, item);
        }
        return;
    }
    if (item->kind == CK_TOOL) {
        draw_icon_soft(item->running ? IC_CIRCLE_DASHED : IC_TERMINAL, 30, y + 6, 22);
        SetFont(font_small, item->running ? COL_FG : COL_2);
        char fit[400];
        char runlabel[440];
        if (item->running)
            snprintf(runlabel, sizeof(runlabel), "%s %s",
                     item->background ? "Background:" : "Running:", item->text);
        else
            copy_text(runlabel, sizeof(runlabel), item->text);
        fit_text(runlabel, 620, fit, sizeof(fit));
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
        if (item->can_retry) {
            int th = text_height(item->text, font_body, 620, 28);
            int by = y + 38 + th + 8;
            draw_button(76, by, 160, 40, "Retry");
            add_chat_zone(CZ_RETRY, 76, by, 160, 40, NULL, NULL, NULL, item->run_id);
        }
        return;
    }
    if (item->kind == CK_SUBAGENT) {
        draw_round_rect(24, y, 710, item->height, 12);
        draw_icon(item->subagent_working ? IC_CIRCLE_DASHED : IC_HELP, 40, y + 10, 26);
        SetFont(font_small, COL_2);
        DrawTextRect(76, y + 8, 600, 22,
                     item->subagent_working ? "Subagent · running" : "Subagent",
                     ALIGN_LEFT | VALIGN_TOP);
        draw_wrapped(item->text, font_body, COL_FG, 76, y + 32, 630, 28,
                     y + item->height - 8);
        int th = text_height(item->text, font_body, 630, 28);
        if (item->detail && item->detail[0]) {
            SetFont(font_small, COL_2);
            char dfit[240];
            fit_text(item->detail, 600, dfit, sizeof(dfit));
            DrawTextRect(76, y + 32 + th, 600, 22, dfit, ALIGN_LEFT | VALIGN_TOP);
        }
        if (item->child_thread[0]) {
            draw_icon_soft(IC_CHEV_R, 704, y + 10, 22);
            add_chat_zone(CZ_SUBAGENT, 24, y, 710, item->height, NULL, NULL, NULL, NULL);
            chat_zone *z = &chat_zones[chat_zone_count - 1];
            copy_text(z->child_thread, sizeof(z->child_thread), item->child_thread);
            copy_text(z->child_title, sizeof(z->child_title), item->subagent_title);
            z->child_working = item->subagent_working;
        }
        return;
    }
    if (item->kind == CK_PLAN) {
        draw_round_rect(24, y, 710, item->height, 12);
        draw_icon(IC_LIST, 40, y + 10, 26);
        SetFont(font_small, COL_2);
        DrawTextRect(76, y + 8, 620, 22, "Plan", ALIGN_LEFT | VALIGN_TOP);
        draw_wrapped(item->text, font_body, COL_FG, 76, y + 34, 630, 30,
                     y + item->height - 8);
        return;
    }
    if (item->kind == CK_APPROVAL) {
        draw_round_rect(24, y, 710, item->height, 12);
        draw_icon(IC_SHIELD, 40, y + 10, 26);
        SetFont(font_small, COL_2);
        DrawTextRect(76, y + 8, 620, 22, "Approval needed", ALIGN_LEFT | VALIGN_TOP);
        draw_wrapped(item->text, font_small, COL_FG, 76, y + 34, 630, 26,
                     y + item->height - 8);
        int th = text_height(item->text, font_small, 630, 26);
        int by = y + 34 + th + 8;
        for (int i = 0; i < item->option_count; i++) {
            int bx = item->option_count == 1 ? 40 : 40 + (i % 2) * 330;
            int bw = item->option_count == 1 ? 650 : 320;
            draw_round_rect(bx, by, bw, 40, 8);
            char fit[80];
            fit_text(item->options[i], bw - 20, fit, sizeof(fit));
            draw_centered(bx, by, bw, 40, fit, font_small, COL_FG);
            add_chat_zone(CZ_APPROVAL, bx, by, bw, 40, item->request_id,
                          item->option_ids[i], NULL, NULL);
            if (item->option_count > 1 && i % 2 == 0)
                continue;
            by += 48;
        }
        return;
    }
    if (item->kind == CK_QUESTION) {
        draw_round_rect(24, y, 710, item->height, 12);
        draw_icon(IC_HELP, 40, y + 10, 26);
        SetFont(font_small, COL_2);
        DrawTextRect(76, y + 8, 620, 22, "Question", ALIGN_LEFT | VALIGN_TOP);
        draw_wrapped(item->text, font_small, COL_FG, 76, y + 34, 640, 26,
                     y + item->height - 8);
        int th = text_height(item->text, font_small, 640, 26);
        if (item->detail && item->detail[0]) {
            SetFont(font_small, COL_2);
            char dfit[320];
            fit_text(item->detail, 630, dfit, sizeof(dfit));
            DrawTextRect(76, y + 34 + th + 2, 630, 22, dfit, ALIGN_LEFT | VALIGN_TOP);
        }
        int by = y + 34 + th + 8 + (item->detail && item->detail[0] ? 28 : 0);
        for (int i = 0; i < item->option_count; i++) {
            draw_round_rect(40, by, 650, 40, 8);
            char fit[80];
            fit_text(item->options[i], 630, fit, sizeof(fit));
            draw_centered(40, by, 650, 40, fit, font_small, COL_FG);
            add_chat_zone(CZ_QUESTION_OPTION, 40, by, 650, 40, item->request_id,
                          item->option_ids[i], item->question_id, NULL);
            by += 46;
        }
        if (item->allow_custom) {
            draw_round_rect(40, by, 650, 40, 8);
            draw_centered(40, by, 650, 40, "Type an answer", font_small, COL_2);
            add_chat_zone(CZ_QUESTION_CUSTOM, 40, by, 650, 40, item->request_id,
                          NULL, item->question_id, NULL);
        }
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

static void draw_chat_item(chat_item *item, int y)
{
    if (item->skip)
        return;
    if (item->group_head) {
        int head = (int)(item - chat_items);
        draw_icon_soft(item->group_active ? IC_CIRCLE_DASHED : IC_CLOCK, 30, y + 7, 22);
        SetFont(font_small, COL_2);
        char fit[120];
        fit_text(item->group_summary, 610, fit, sizeof(fit));
        DrawTextRect(60, y + 5, 610, 26, fit, ALIGN_LEFT | VALIGN_TOP);
        draw_icon_soft(item->group_expanded ? IC_CHEV_D : IC_CHEV_R, 704, y + 7, 22);
        DrawLine(24, y + 35, 734, y + 35, COL_LINE);
        if (group_zone_count < MAX_CHAT_ITEMS) {
            group_y[group_zone_count] = y;
            group_h[group_zone_count] = 36;
            group_idx[group_zone_count] = head;
            group_zone_count++;
        }
        if (item->group_expanded) {
            int yy = y + 38;
            for (int j = head; j < head + item->group_count; j++) {
                draw_chat_content(&chat_items[j], yy);
                yy += chat_items[j].height + 6;
            }
        }
        return;
    }
    draw_chat_content(item, y);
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
    chat_zone_count = 0;
    reason_count = 0;
    group_zone_count = 0;
    load_more_visible = 0;
    draw_thread_header();

    if (chat_state == 0) {
        draw_icon_soft(IC_REFRESH, (w - 40) / 2, 330, 40);
        draw_centered(0, 390, w, 40, "Loading transcript...", font_body, COL_2);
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
        SetClip(0, CHAT_VIEW_TOP, w, CHAT_VIEW_H);
        load_more_visible = chat_visible_start > 0;
        if (load_more_visible) {
            load_more_y = y;
            draw_round_rect(24, y, 710, 32, 8);
            draw_icon_soft(IC_CHEV_D, 40, y + 6, 20);
            SetFont(font_small, COL_2);
            DrawTextRect(70, y + 5, 600, 22, "Load older messages",
                         ALIGN_LEFT | VALIGN_TOP);
            y += 36;
        }
        for (int i = chat_visible_start; i < chat_count; i++) {
            if (chat_items[i].skip)
                continue;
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

    int show_stop = cur_valid && cur_thread.working && active_run_id[0];
    DrawLine(24, CHAT_VIEW_BOTTOM, 734, CHAT_VIEW_BOTTOM, COL_LINE);
    if (chat_status[0]) {
        SetFont(font_small, COL_2);
        char fit[300];
        fit_text(chat_status, 710, fit, sizeof(fit));
        DrawTextRect(24, 880, 710, 22, fit, ALIGN_LEFT | VALIGN_TOP);
    }

    int composer_w = show_stop ? 570 : 710;
    draw_round_rect(24, COMPOSER_Y, composer_w, COMPOSER_H, 12);
    draw_icon(IC_PEN, 38, COMPOSER_Y + 14, 28);
    const char *hint = chat_sending ? "Sending..."
                        : chat_state == 2 ? "Reply is not available"
                                          : "Write a reply...";
    SetFont(font_body, COL_2);
    DrawTextRect(80, COMPOSER_Y + (COMPOSER_H - font_body->height) / 2,
                 composer_w - 70, font_body->height, hint, ALIGN_LEFT | VALIGN_TOP);

    if (show_stop) {
        draw_round_rect(606, COMPOSER_Y, 128, COMPOSER_H, 12);
        draw_icon(IC_STOP, 618, COMPOSER_Y + 15, 26);
        SetFont(font_body, COL_FG);
        DrawTextRect(650, COMPOSER_Y + (COMPOSER_H - font_body->height) / 2, 80,
                     font_body->height, "Stop", ALIGN_LEFT | VALIGN_TOP);
        add_chat_zone(CZ_STOP, 606, COMPOSER_Y, 128, COMPOSER_H, NULL, NULL, NULL,
                      active_run_id);
    }

    FullUpdate();
}

static void draw_attachment(void)
{
    int w = ScreenWidth();
    clear_canvas();
    draw_icon(IC_ARROW_LEFT, 24, 22, 40);
    SetFont(font_status, COL_FG);
    DrawTextRect(82, 6, 500, 42, "Attachment", ALIGN_LEFT | VALIGN_TOP);
    SetFont(font_small, COL_2);
    char fit[220];
    fit_text(attachment_title[0] ? attachment_title : "Image", 600, fit, sizeof(fit));
    DrawTextRect(84, 50, 620, 22, fit, ALIGN_LEFT | VALIGN_TOP);
    DrawLine(24, 94, 734, 94, COL_LINE);

    if (attachment_state == 0) {
        draw_centered(0, 380, w, 40, "Loading image...", font_body, COL_2);
    } else if (attachment_state == 2) {
        draw_icon(IC_ALERT, (w - 40) / 2, 260, 40);
        draw_wrapped(attachment_error[0] ? attachment_error : "Could not open this image.",
                     font_body, COL_FG, 40, 320, 678, 28, 500);
        draw_centered(0, 520, w, 30, "Tap the back arrow to return.", font_small, COL_2);
    } else if (attachment_bmp) {
        int nat_w = attachment_bmp->width;
        int nat_h = attachment_bmp->height;
        int fit_w = nat_w, fit_h = nat_h;
        if (fit_w > 700 || fit_h > 780) {
            if (fit_w * 780 > fit_h * 700) {
                fit_w = 700;
                fit_h = nat_h * 700 / (nat_w ? nat_w : 1);
            } else {
                fit_h = 780;
                fit_w = nat_w * 780 / (nat_h ? nat_h : 1);
            }
        }
        int dw = fit_w, dh = fit_h;
        if (attachment_zoom) {
            dw = nat_w;
            dh = nat_h;
            if (dw < 758 && dh < 800) {
                dw *= 2;
                dh *= 2;
            }
        }
        int x = (w - dw) / 2;
        int y = 110 + (860 - dh) / 2;
        if (y < 110)
            y = 110;
        StretchBitmap(x, y, dw, dh, attachment_bmp, 0);
        SetFont(font_small, COL_2);
        DrawTextRect(24, 986, 710, 22,
                     attachment_zoom ? "Double tap to fit" : "Double tap to zoom",
                     ALIGN_LEFT | VALIGN_TOP);
    }
    FullUpdate();
}

static void action_row(int y, int action, const char *label, const char *detail,
                       int icon, int hold)
{
    draw_round_rect(24, y, 710, 58, 10);
    draw_icon(icon, 40, y + 15, 28);
    SetFont(font_body, COL_FG);
    char fit[180];
    fit_text(label, 540, fit, sizeof(fit));
    DrawTextRect(84, y + 9, 550, 32, fit, ALIGN_LEFT | VALIGN_TOP);
    if (detail && detail[0]) {
        SetFont(font_small, COL_2);
        fit_text(detail, 540, fit, sizeof(fit));
        DrawTextRect(84, y + 34, 550, 22, fit, ALIGN_LEFT | VALIGN_TOP);
    }
    if (hold)
        DrawCircle(670, y + 29, 8, COL_2);
    else
        draw_icon(IC_CHEV_R, 696, y + 15, 28);
    if (sheet_row_count < 16) {
        sheet_row_action[sheet_row_count] = action;
        sheet_row_y[sheet_row_count] = y;
        sheet_row_h[sheet_row_count] = 58;
        sheet_row_hold[sheet_row_count] = hold;
        sheet_row_count++;
    }
}

static void draw_actions(void)
{
    clear_canvas();
    draw_icon(IC_ARROW_LEFT, 24, 22, 40);
    SetFont(font_status, COL_FG);
    DrawTextRect(82, 6, 500, 42, "Thread actions", ALIGN_LEFT | VALIGN_TOP);

    thread_row *r = NULL;
    sheet_thread = -1;
    for (int i = 0; i < thread_count; i++)
        if (strcmp(threads[i].id, sheet_id) == 0) {
            sheet_thread = i;
            break;
        }
    if (sheet_thread >= 0)
        r = &threads[sheet_thread];
    SetFont(font_small, COL_2);
    char sub[260];
    if (r)
        snprintf(sub, sizeof(sub), "%s  ·  %s", r->title, r->project);
    else
        sub[0] = 0;
    char fit[260];
    fit_text(sub, 620, fit, sizeof(fit));
    DrawTextRect(84, 50, 630, 22, fit, ALIGN_LEFT | VALIGN_TOP);
    DrawLine(24, 94, 734, 94, COL_LINE);

    sheet_row_count = 0;
    int y = 110;
    if (sheet_error[0]) {
        draw_wrapped(sheet_error, font_small, COL_FG, 24, 100, 700, 22, 150);
        y = 154;
    }

    if (!r) {
        draw_centered(0, 300, ScreenWidth(), 40, "This thread is no longer here.",
                      font_body, COL_2);
        FullUpdate();
        return;
    }

    if (sheet_page == 0) {
        if (r->pinned)
            action_row(y, ACT_UNPIN, "Unpin thread", NULL, IC_PIN, 1);
        else
            action_row(y, ACT_PIN, "Pin thread", NULL, IC_PIN, 1);
        y += 66;
        if (r->settled)
            action_row(y, ACT_UNSETTLE, "Un-settle thread", NULL, IC_CHECK, 1);
        else
            action_row(y, ACT_SETTLE, "Settle thread", NULL, IC_CHECK, 1);
        y += 66;
        if (r->snoozed)
            action_row(y, ACT_UNSNOOZE, "Wake thread", NULL, IC_CLOCK, 1);
        else
            action_row(y, ACT_SNOOZE_MENU, "Snooze", "1 hour, tonight, tomorrow, next week",
                       IC_CLOCK, 0);
        y += 66;
        action_row(y, ACT_RENAME, "Rename thread", NULL, IC_PEN, 0);
        y += 66;
        if (!r->working && r->completed_run) {
            action_row(y, ACT_MARK_UNREAD, "Mark unread", NULL, IC_MAIL, 1);
            y += 66;
        }
        if (r->archived)
            action_row(y, ACT_UNARCHIVE, "Unarchive thread", NULL, IC_ARCHIVE, 1);
        else
            action_row(y, ACT_ARCHIVE, "Archive thread", NULL, IC_ARCHIVE, 1);
        y += 66;
        action_row(y, ACT_DELETE_MENU, "Delete thread", "Removes the thread and its history",
                   IC_TRASH, 0);
        SetFont(font_small, COL_2);
        DrawTextRect(24, 960, 710, 22, "Hold the circle for 1.5 seconds to run an action.",
                     ALIGN_LEFT | VALIGN_TOP);
    } else if (sheet_page == 1) {
        action_row(y, ACT_SNOOZE_1H, "1 hour", NULL, IC_CLOCK, 1);
        y += 66;
        action_row(y, ACT_SNOOZE_TONIGHT, "Tonight", "20:00", IC_CLOCK, 1);
        y += 66;
        action_row(y, ACT_SNOOZE_TOMORROW, "Tomorrow", "09:00", IC_CLOCK, 1);
        y += 66;
        action_row(y, ACT_SNOOZE_WEEK, "Next week", "Monday at 09:00", IC_CLOCK, 1);
        y += 66;
        action_row(y, ACT_SNOOZE_BACK, "Back", NULL, IC_ARROW_LEFT, 0);
        SetFont(font_small, COL_2);
        DrawTextRect(24, 960, 710, 22, "Hold the circle for 1.5 seconds to snooze.",
                     ALIGN_LEFT | VALIGN_TOP);
    } else {
        draw_icon(IC_TRASH, 40, 130, 40);
        SetFont(font_status, COL_FG);
        DrawTextRect(92, 120, 600, 44, "Delete this thread?", ALIGN_LEFT | VALIGN_TOP);
        SetFont(font_body, COL_2);
        DrawTextRect(24, 180, 700, 60,
                     "This removes the thread and its history from the server. This cannot be undone.",
                     ALIGN_LEFT | VALIGN_TOP);
        y = 280;
        action_row(y, ACT_DELETE_CONFIRM, "Delete thread", r->title, IC_TRASH, 1);
        y += 66;
        action_row(y, ACT_CANCEL, "Cancel", NULL, IC_ARROW_LEFT, 0);
    }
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
            if (thread_matches(i) && !threads[i].archived && threads[i].working)
                n++;
        y += n * 164;
    }
    y += 54;
    if (sec_open[1]) {
        int n = 0;
        for (int i = 0; i < thread_count; i++)
            if (thread_matches(i) && !threads[i].archived && !threads[i].working && !threads[i].settled && !threads[i].snoozed)
                n++;
        y += n * 164;
    }
    y += 54;
    if (sec_open[2]) {
        int n = 0;
        for (int i = 0; i < thread_count; i++)
            if (thread_matches(i) && !threads[i].archived && !threads[i].working && !threads[i].settled && threads[i].snoozed)
                n++;
        y += n * 60;
    }
    y += 54;
    if (sec_open[3]) {
        int n = 0;
        for (int i = 0; i < thread_count; i++)
            if (thread_matches(i) && !threads[i].archived && threads[i].settled)
                n++;
        y += n * 60;
    }
    y += 54;
    if (sec_open[4]) {
        int n = 0;
        for (int i = 0; i < thread_count; i++)
            if (thread_matches(i) && threads[i].archived)
                n++;
        y += n * 60;
    }
    return 104 + y;
}

static void draw_threads(void)
{
    clear_canvas();
    int working = 0, done = 0, snoozed = 0, settled = 0, archived = 0;
    for (int i = 0; i < thread_count; i++) {
        if (!thread_matches(i))
            continue;
        if (threads[i].archived)
            archived++;
        else if (threads[i].working)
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
            if (thread_matches(i) && !threads[i].archived && threads[i].working) {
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
            if (thread_matches(i) && !threads[i].archived && !threads[i].working &&
                !threads[i].settled && !threads[i].snoozed) {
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
            if (thread_matches(i) && !threads[i].archived && !threads[i].working &&
                !threads[i].settled && threads[i].snoozed) {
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
            if (thread_matches(i) && !threads[i].archived && threads[i].settled) {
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
    sec_y[4] = y;
    y = draw_section("Archived", archived, y, sec_open[4], -1);
    if (sec_open[4]) {
        for (int i = 0; i < thread_count; i++) {
            if (thread_matches(i) && threads[i].archived) {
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
    if (list_toast[0]) {
        FillArea(24, 938, 710, 56, COL_BG);
        draw_round_rect(24, 938, 710, 56, 10);
        SetFont(font_small, list_toast_error ? COL_FG : COL_2);
        char tfit[240];
        fit_text(list_toast, 660, tfit, sizeof(tfit));
        DrawTextRect(44, 938 + (56 - font_small->height) / 2, 660, font_small->height,
                     tfit, ALIGN_LEFT | VALIGN_TOP);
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

static void thread_refresh_tick(void)
{
    int delay = app.refresh_ms > 0 ? app.refresh_ms : 5000;
    SetWeakTimer("threadrefresh", thread_refresh_tick, delay);
    if (app.status != ST_THREAD || !cur_valid || !cur_thread.working)
        return;
    if (chat_sending || hold_active || chat_state == 0 || chat_state == 2)
        return;
    int was_bottom = chat_scroll >= chat_max_scroll() - 8;
    if (was_bottom && chat_latest_window)
        chat_reset_view = 1;
    chat_silent_refresh = 1;
    fetch_transcript(cur_thread.id);
    chat_silent_refresh = 0;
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
    case ST_ACTIONS:
        return "Thread actions";
    case ST_ATTACHMENT:
        return "Attachment";
    case ST_REFRESH:
        return "Fallback refresh";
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

static void refresh_done(char *text)
{
    if (!text || !text[0]) {
        redraw();
        return;
    }
    int ms = atoi(text);
    if (ms < 100)
        ms = 100;
    if (ms > 600000)
        ms = 600000;
    app.refresh_ms = ms;
    config_save();
    SetWeakTimer("threadrefresh", thread_refresh_tick, app.refresh_ms);
    redraw();
}

static void open_refresh_keyboard(void)
{
    snprintf(refresh_buf, sizeof(refresh_buf), "%d",
             app.refresh_ms > 0 ? app.refresh_ms : 5000);
    OpenKeyboard("Fallback refresh (ms)", refresh_buf, sizeof(refresh_buf) - 1, 0,
                 refresh_done);
}

static void draw_refresh(void)
{
    clear_canvas();
    draw_icon(IC_ARROW_LEFT, 24, 24, 40);
    SetFont(font_title, COL_FG);
    DrawTextRect(84, 20, 500, 56, "Fallback refresh", ALIGN_LEFT | VALIGN_TOP);
    SetFont(font_small, COL_2);
    DrawTextRect(30, 92, 700, 30, "Live updates use WebSocket. This poll is a fallback.",
                 ALIGN_LEFT | VALIGN_TOP);

    static const int presets[] = {1000, 2000, 5000, 10000, 30000, 60000};
    static const char *labels[] = {"1 second", "2 seconds", "5 seconds", "10 seconds",
                                   "30 seconds", "1 minute"};
    refresh_row_count = 0;
    int y = 140;
    for (int i = 0; i < 6; i++) {
        draw_round_rect(24, y, 710, 56, 10);
        SetFont(font_body, COL_FG);
        DrawTextRect(44, y + 12, 500, 32, labels[i], ALIGN_LEFT | VALIGN_TOP);
        if (app.refresh_ms == presets[i])
            draw_icon(IC_CHECK, 690, y + 15, 26);
        if (refresh_row_count < 8) {
            refresh_row_y[refresh_row_count] = y;
            refresh_row_ms[refresh_row_count] = presets[i];
            refresh_row_count++;
        }
        y += 66;
    }
    draw_round_rect(24, y, 710, 56, 10);
    char custom[80];
    int is_preset = 0;
    for (int i = 0; i < 6; i++)
        if (app.refresh_ms == presets[i])
            is_preset = 1;
    if (is_preset)
        copy_text(custom, sizeof(custom), "Custom...");
    else
        snprintf(custom, sizeof(custom), "Custom (%d ms)", app.refresh_ms);
    SetFont(font_body, COL_FG);
    DrawTextRect(44, y + 12, 600, 32, custom, ALIGN_LEFT | VALIGN_TOP);
    if (!is_preset)
        draw_icon(IC_CHECK, 690, y + 15, 26);
    if (refresh_row_count < 8) {
        refresh_row_y[refresh_row_count] = y;
        refresh_row_ms[refresh_row_count] = -1;
        refresh_row_count++;
    }
    SetFont(font_small, COL_2);
    DrawTextRect(24, 960, 710, 26, "Custom accepts 100 to 600000 ms.",
                 ALIGN_LEFT | VALIGN_TOP);
    FullUpdate();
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
    char rl[80];
    int rms = app.refresh_ms > 0 ? app.refresh_ms : 5000;
    if (rms % 60000 == 0)
        snprintf(rl, sizeof(rl), "Fallback refresh: %d min", rms / 60000);
    else if (rms % 1000 == 0)
        snprintf(rl, sizeof(rl), "Fallback refresh: %d s", rms / 1000);
    else
        snprintf(rl, sizeof(rl), "Fallback refresh: %d ms", rms);
    draw_button(24, 608, 710, 64, rl);

    SetFont(font_status, COL_2);
    DrawTextRect(30, 686, 400, 40, "Machine", ALIGN_LEFT | VALIGN_TOP);
    draw_round_rect(24, 730, 710, 150, 12);
    settings_row(750, "Machine", app.label[0] ? app.label : "unknown");
    settings_row(794, "Environment",
                 app.environment_id[0] ? app.environment_id : "unknown");
    settings_row(838, "Version", app.version[0] ? app.version : "unknown");

    draw_button(24, 900, 710, 64, "Refresh threads");
    SetFont(font_small, COL_2);
    DrawTextRect(30, 984, w - 60, 24, "Home = exit", ALIGN_LEFT | VALIGN_TOP);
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
    if (app.status == ST_ATTACHMENT) {
        draw_attachment();
        return;
    }
    if (app.status == ST_REFRESH) {
        draw_refresh();
        return;
    }
    if (app.status == ST_ACTIONS) {
        draw_actions();
        return;
    }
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
    if (app.status == ST_ATTACHMENT) {
        if (inside(x, y, 16, 16, 70, 64)) {
            attachment_zoom = 0;
            app.status = ST_THREAD;
            redraw();
            return;
        }
        if (attachment_state == 1 && attachment_bmp) {
            long now = now_ms();
            if (attachment_last_tap && now - attachment_last_tap < 400) {
                attachment_zoom = !attachment_zoom;
                attachment_last_tap = 0;
            } else {
                attachment_last_tap = now;
            }
            redraw();
        }
        return;
    }
    if (app.status == ST_ACTIONS) {
        if (inside(x, y, 16, 16, 70, 64)) {
            if (sheet_page == 0)
                close_actions();
            else {
                sheet_page = 0;
                sheet_error[0] = 0;
                redraw();
            }
            return;
        }
        for (int i = 0; i < sheet_row_count; i++) {
            if (!inside(x, y, 24, sheet_row_y[i], 710, sheet_row_h[i]))
                continue;
            int a = sheet_row_action[i];
            if (a == ACT_SNOOZE_MENU) {
                sheet_page = 1;
                sheet_error[0] = 0;
                redraw();
            } else if (a == ACT_RENAME) {
                open_rename_keyboard();
            } else if (a == ACT_DELETE_MENU) {
                sheet_page = 2;
                sheet_error[0] = 0;
                redraw();
            } else if (a == ACT_SNOOZE_BACK) {
                sheet_page = 0;
                sheet_error[0] = 0;
                redraw();
            } else if (a == ACT_CANCEL) {
                close_actions();
            }
            return;
        }
        return;
    }
    if (app.status == ST_THREAD) {
        if (inside(x, y, 16, 16, 70, 64)) {
            thread_go_back();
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
        for (int i = 0; i < chat_zone_count; i++) {
            chat_zone *z = &chat_zones[i];
            if (!inside(x, y, z->x, z->y, z->w, z->h))
                continue;
            if (z->kind == CZ_APPROVAL)
                thread_respond_approval(z->request_id, z->value);
            else if (z->kind == CZ_QUESTION_OPTION)
                thread_respond_answer(z->request_id, z->question_id, z->value);
            else if (z->kind == CZ_QUESTION_CUSTOM)
                open_answer_keyboard(z->request_id, z->question_id);
            else if (z->kind == CZ_RETRY)
                thread_retry(z->run_id);
            else if (z->kind == CZ_STOP)
                thread_stop();
            else if (z->kind == CZ_ATTACHMENT)
                open_attachment(z->attach_id, z->attach_name, z->attach_mime);
            else if (z->kind == CZ_SUBAGENT)
                open_subagent_thread(z->child_thread, z->child_title, z->child_working);
            return;
        }
        if (load_more_visible && inside(x, y, 24, load_more_y, 710, 32)) {
            chat_visible_start = chat_visible_start > 10 ? chat_visible_start - 10 : 0;
            chat_latest_window = 0;
            chat_recalc();
            chat_scroll = 0;
            redraw();
            return;
        }
        for (int i = 0; i < group_zone_count; i++) {
            if (inside(x, y, 24, group_y[i], 710, group_h[i])) {
                chat_items[group_idx[i]].group_expanded =
                    !chat_items[group_idx[i]].group_expanded;
                chat_recalc();
                redraw();
                return;
            }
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
    if (app.status == ST_REFRESH) {
        if (inside(x, y, 24, 16, 70, 64)) {
            app.status = ST_SETTINGS;
            redraw();
            return;
        }
        for (int i = 0; i < refresh_row_count; i++) {
            if (!inside(x, y, 24, refresh_row_y[i], 710, 56))
                continue;
            if (refresh_row_ms[i] < 0) {
                open_refresh_keyboard();
            } else {
                app.refresh_ms = refresh_row_ms[i];
                config_save();
                SetWeakTimer("threadrefresh", thread_refresh_tick, app.refresh_ms);
                redraw();
            }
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
        if (inside(x, y, 24, 608, 710, 64)) {
            app.status = ST_REFRESH;
            redraw();
            return;
        }
        if (inside(x, y, 24, 900, 710, 64)) {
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
        for (int i = 0; i < 5; i++) {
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
        SetWeakTimer("threadrefresh", thread_refresh_tick, app.refresh_ms > 0 ? app.refresh_ms : 5000);
        SetWeakTimer("notifypoll", notify_poll, 500);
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
            app.status == ST_THREAD) {
            drag_y = par2;
            touch_last_y = par2;
            touch_moved = 0;
        }
        touch_hold_start(par1, par2);
        return 1;

    case EVT_POINTERMOVE:
    case EVT_POINTERDRAG:
        touch_last_y = par2;
        touch_moved = 1;
        if (hold_active) {
            int dx = par1 - hold_origin_x;
            int dy = par2 - hold_origin_y;
            if (dx * dx + dy * dy > 400)
                cancel_hold();
        }
        return 1;

    case EVT_POINTERUP:
        if (hold_fired) {
            hold_fired = 0;
            drag_y = -1;
            return 1;
        }
        if (hold_active) {
            int swallow = hold_action != ACT_SHEET;
            cancel_hold();
            drag_y = -1;
            if (swallow)
                return 1;
        }
        int up_y = touch_moved ? touch_last_y : par2;
        touch_moved = 0;
        if (app.status == ST_THREAD && drag_y >= 0) {
            int dy = drag_y - up_y;
            drag_y = -1;
            if (dy > 24 || dy < -24) {
                chat_scroll_by(dy);
                redraw();
                return 1;
            }
        }
        if (app.status == ST_CONNECTED && app.threads_loaded && drag_y >= 0) {
            int dy = drag_y - up_y;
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
        stream_gen++;
        watch_gen++;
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
