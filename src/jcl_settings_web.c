/* Browser settings page over esp_http_server. See jcl_settings_web.h. */
#include "jcl_settings_web.h"

#include <stdio.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "sdkconfig.h"
#include "jcl_esp_base.h"
#include "jcl_json.h"
#include "jcl_settings.h"
#include "jcl_no_heap.h"

static const char   *TAG = "web";

/* web/index.html, gzipped by CMakeLists.txt */
extern const uint8_t k_page[] asm("_binary_index_html_gz_start");
extern const uint8_t k_page_end[] asm("_binary_index_html_gz_end");

/* f bits in /api items */
#define F_SECRET   1
#define F_REBOOT   2
#define F_READONLY 4

/*
 * Every handler runs in the one httpd task, so these are its own. s_buf holds
 * a POST body or the response being built, never both.
 */
static httpd_handle_t                s_server;
static const jcl_settings_web_cfg_t *s_cfg;
static char                          s_etag[12];
static char                          s_buf[CONFIG_JCL_SETTINGS_WEB_BUF + 1];
static jw_t                          s_w;
static httpd_req_t                  *s_req;
static jcl_settings_txn_t            s_txn;
static char                          s_err[96];

/* ---- access ------------------------------------------------------ */

static const char                   *password(void) {
    const char *p = s_cfg->password ? s_cfg->password() : NULL;
    return p && *p ? p : NULL;
}

static bool writable(const jcl_setting_t *s) { return password() || (s->flags & JCL_SETF_LAN); }

static int  b64(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return c == '+' ? 62 : c == '/' ? 63 : -1;
}

/* Decodes into out (NUL terminated); false if malformed or too long. */
static bool b64_decode(const char *in, char *out, size_t cap) {
    uint32_t acc  = 0;
    int      bits = 0;
    size_t   n    = 0;
    for (; *in && *in != '='; in++) {
        int v = b64(*in);
        if (v < 0 || n + 1 >= cap) return false;
        acc = acc << 6 | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[n++] = (char)(acc >> bits);
        }
    }
    out[n] = 0;
    return true;
}

static bool same(const char *a, const char *b) {
    size_t  la = strlen(a), lb = strlen(b);
    uint8_t d = la != lb;
    for (size_t i = 0; i < la && i < lb; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return !d;
}

/* HTTP Basic, any user name. Sends the 401 itself. */
static bool authorized(httpd_req_t *req) {
    const char *pw = password();
    if (!pw) return true;
    char h[128], up[96];
    if (httpd_req_get_hdr_value_str(req, "Authorization", h, sizeof(h)) == ESP_OK && !strncmp(h, "Basic ", 6) &&
        b64_decode(h + 6, up, sizeof(up))) {
        const char *colon = strchr(up, ':');
        if (colon && same(colon + 1, pw)) return true;
    }
    httpd_resp_set_status(req, "401 Unauthorized");
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Basic realm=\"settings\", charset=\"UTF-8\"");
    httpd_resp_send(req, NULL, 0);
    return false;
}

static esp_err_t fail(httpd_req_t *req, const char *status, const char *msg) {
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, msg);
}

/* ---- GET / ------------------------------------------------------- */

static esp_err_t h_page(httpd_req_t *req) {
    if (!authorized(req)) return ESP_OK;
    char inm[16];
    httpd_resp_set_hdr(req, "ETag", s_etag);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK && !strcmp(inm, s_etag)) {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)k_page, k_page_end - k_page);
}

/* ---- GET /api ---------------------------------------------------- */

/* Sends what's in s_buf as a chunk and starts over. */
static bool flush(void) {
    if (jw_failed(&s_w)) return false;
    if (s_w.len && httpd_resp_send_chunk(s_req, s_buf, s_w.len) != ESP_OK) return false;
    s_w.len  = 0;
    s_buf[0] = 0;
    return true;
}

static void put_setting(jw_t *w, const jcl_setting_t *s) {
    int f = (s->flags & JCL_SETF_SECRET ? F_SECRET : 0) | (s->apply & JCL_SETA_REBOOT ? F_REBOOT : 0) |
            (writable(s) ? 0 : F_READONLY);
    jw_obj(w);
    jw_kstr(w, "k", s->key);
    jw_kstr(w, "l", s->label);
    jw_kstr(w, "g", s->group ? s->group : "");
    jw_kint(w, "t", s->type);
    if (f) jw_kint(w, "f", f);
    if (s->unit) jw_kstr(w, "u", s->unit);
    if (s->zero_label) jw_kstr(w, "z", s->zero_label);
    if (s->type == JCL_SET_INT) {
        jw_kfixed(w, "n", s->min, s->decimals);
        jw_kfixed(w, "x", s->max, s->decimals);
        if (s->decimals) jw_kint(w, "d", s->decimals);
    }
    if (s->type == JCL_SET_STR) jw_kint(w, "m", s->size - 1);
    if (s->type == JCL_SET_ENUM) {
        jw_kint(w, "n", s->min);
        jw_key(w, "o");
        jw_arr(w);
        for (int32_t k = 0; k <= s->max - s->min; k++) jw_str(w, s->names ? s->names[k] : "");
        jw_arr_end(w);
    }
    if (s->n_presets && s->type == JCL_SET_INT) {
        jw_key(w, "p");
        jw_arr(w);
        for (int k = 0; k < s->n_presets; k++) jw_fixed(w, s->presets[k], s->decimals);
        jw_arr_end(w);
    }
    jw_key(w, "v");
    if (s->type == JCL_SET_STR && (s->flags & JCL_SETF_SECRET)) jw_bool(w, jcl_settings_is_set(s));
    else if (s->type == JCL_SET_STR) jw_str(w, jcl_settings_get_str(s));
    else if (s->type == JCL_SET_BOOL) jw_bool(w, jcl_settings_get_int(s) != 0);
    else jw_fixed(w, jcl_settings_get_int(s), s->decimals);
    jw_obj_end(w);
}

static esp_err_t h_get(httpd_req_t *req) {
    if (!authorized(req)) return ESP_OK;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    s_req = req;
    jw_init(&s_w, s_buf, sizeof(s_buf));
    jw_obj(&s_w);
    jw_kstr(&s_w, "name", s_cfg->name ? s_cfg->name() : "Settings");
    jw_kbool(&s_w, "lock", !password());
    if (s_cfg->info) {
        jw_key(&s_w, "info");
        jw_obj(&s_w);
        s_cfg->info(&s_w);
        jw_obj_end(&s_w);
    }
    jw_key(&s_w, "s");
    jw_arr(&s_w);
    bool ok = flush();
    for (int i = 0; ok && i < jcl_settings_count(); i++) {
        const jcl_setting_t *s = jcl_settings_at(i);
        if (!jcl_settings_available(s)) continue;
        /* Fill s_buf; when a setting doesn't fit, take it back, send the rest and write it again. */
        uint16_t len = s_w.len;
        uint8_t  fl  = s_w.flags;
        put_setting(&s_w, s);
        if (jw_failed(&s_w)) {
            s_w.len    = len;
            s_w.flags  = fl;
            s_buf[len] = 0;
            ok         = flush();
            if (ok) put_setting(&s_w, s);
            if (ok && jw_failed(&s_w)) {
                ESP_LOGE(TAG, "%s doesn't fit in CONFIG_JCL_SETTINGS_WEB_BUF", s->key);
                ok = false;
            }
        }
    }
    jw_arr_end(&s_w);
    jw_obj_end(&s_w);
    if (!ok || !flush()) return ESP_FAIL; /* closes the connection: the page shows an error */
    return httpd_resp_send_chunk(req, NULL, 0);
}

/* ---- POST /api --------------------------------------------------- */

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(char *s) {
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') {
            *o++ = ' ';
        } else if (*s == '%' && hexv(s[1]) >= 0 && hexv(s[2]) >= 0) {
            *o++ = (char)(hexv(s[1]) << 4 | hexv(s[2]));
            s += 2;
        } else {
            *o++ = *s;
        }
    }
    *o = 0;
}

/* "-1.25" with 3 decimals -> -1250. Extra digits round. */
static bool parse_fixed(const char *p, int dec, int32_t *out) {
    bool neg = *p == '-';
    if (*p == '-' || *p == '+') p++;
    int64_t v    = 0;
    int     frac = -1, round = 0;
    bool    digits = false;
    for (; *p; p++) {
        if (*p == '.' && frac < 0) {
            frac = 0;
            continue;
        }
        if (*p < '0' || *p > '9') return false;
        digits = true;
        if (frac >= dec) {
            if (frac++ == dec) round = *p >= '5';
            continue;
        }
        v = v * 10 + (*p - '0');
        if (frac >= 0) frac++;
        if (v > INT32_MAX) return false;
    }
    if (!digits) return false;
    for (int f = frac < 0 ? 0 : frac; f < dec; f++) {
        v *= 10;
        if (v > INT32_MAX) return false;
    }
    v += round;
    if (v > INT32_MAX) return false;
    *out = (int32_t)(neg ? -v : v);
    return true;
}

static const char *set_one(const jcl_setting_t *s, const char *val) {
    if (!writable(s)) return "read-only without a web password";
    if (s->type == JCL_SET_STR) return jcl_settings_set_str(&s_txn, s, val) ? NULL : s_txn.error;
    int32_t v;
    if (s->type == JCL_SET_BOOL && (!strcmp(val, "true") || !strcmp(val, "on"))) v = 1;
    else if (s->type == JCL_SET_BOOL && !strcmp(val, "false")) v = 0;
    else if (!parse_fixed(val, s->decimals, &v)) return "number expected";
    return jcl_settings_set_int(&s_txn, s, v) ? NULL : s_txn.error;
}

static esp_err_t h_set(httpd_req_t *req) {
    if (!authorized(req)) return ESP_OK;
    if (!httpd_req_get_hdr_value_len(req, "X-Jcl")) {
        return fail(req, "403 Forbidden", "X-Jcl header expected");
    }
    if (req->content_len > CONFIG_JCL_SETTINGS_WEB_BUF) {
        return fail(req, "413 Payload Too Large", "Too many changes at once");
    }
    size_t n = 0;
    while (n < req->content_len) {
        int r = httpd_req_recv(req, s_buf + n, req->content_len - n);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (r <= 0) return ESP_FAIL;
        n += (size_t)r;
    }
    s_buf[n] = 0;

    jcl_settings_begin(&s_txn);
    for (char *p = s_buf, *next; p && *p; p = next) {
        next = strchr(p, '&');
        if (next) *next++ = 0;
        char *val = strchr(p, '=');
        if (val) *val++ = 0;
        else val = p + strlen(p);
        url_decode(p);
        url_decode(val);
        if (!*p) continue;
        const jcl_setting_t *s   = jcl_settings_find(p);
        const char          *err = !s || !jcl_settings_available(s) ? "unknown setting" : set_one(s, val);
        if (err) {
            snprintf(s_err, sizeof(s_err), "%.40s: %.50s", s ? s->label : p, err);
            return fail(req, "400 Bad Request", s_err);
        }
    }
    bool reboot = false;
    if (!jcl_settings_commit(&s_txn, JCL_SRC_WEB, &reboot)) {
        return fail(req, "400 Bad Request", s_txn.error ? s_txn.error : "Not saved");
    }
    httpd_resp_set_type(req, "application/json");
    esp_err_t e = httpd_resp_sendstr(req, reboot ? "{\"reboot\":true}" : "{\"reboot\":false}");
    if (reboot) jcl_reboot_later(1000);
    return e;
}

/* ---- start / stop ------------------------------------------------ */

bool jcl_settings_web_start(const jcl_settings_web_cfg_t *cfg) {
    if (s_server) return true;
    s_cfg = cfg;
    snprintf(s_etag, sizeof(s_etag), "\"%08lx\"",
             (unsigned long)esp_rom_crc32_le(0, k_page, (uint32_t)(k_page_end - k_page)));

    httpd_config_t c   = HTTPD_DEFAULT_CONFIG();
    c.server_port      = cfg->port ? cfg->port : 80;
    c.ctrl_port        = c.server_port + 32000; /* default 32768 clashes with a second server */
    c.stack_size       = CONFIG_JCL_SETTINGS_WEB_STACK;
    c.task_priority    = 3;
    c.max_open_sockets = CONFIG_JCL_SETTINGS_WEB_SOCKETS;
    c.max_uri_handlers = 3;
    c.backlog_conn     = 2;
    c.lru_purge_enable = true;
    if (httpd_start(&s_server, &c) != ESP_OK) {
        ESP_LOGE(TAG, "can't start on port %u", c.server_port);
        s_server = NULL;
        return false;
    }
    static const httpd_uri_t k_uris[] = {
        {.uri = "/",    .method = HTTP_GET,  .handler = h_page},
        {.uri = "/api", .method = HTTP_GET,  .handler = h_get },
        {.uri = "/api", .method = HTTP_POST, .handler = h_set },
    };
    for (size_t i = 0; i < sizeof(k_uris) / sizeof(k_uris[0]); i++) httpd_register_uri_handler(s_server, &k_uris[i]);
    ESP_LOGI(TAG, "settings page on port %u (%u bytes)%s", c.server_port, (unsigned)(k_page_end - k_page),
             password() ? "" : ", read-only: no password");
    return true;
}

void jcl_settings_web_stop(void) {
    if (!s_server) return;
    httpd_stop(s_server);
    s_server = NULL;
}
