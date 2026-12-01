/* Browser settings page over esp_http_server, and the same pages of other nodes. See jcl_settings_web.h. */
#include "jcl_settings_web.h"

#include <stdio.h>
#include <string.h>

#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "jcl_esp_base.h"
#include "jcl_json.h"
#include "jcl_peers.h"
#include "jcl_rpc.h"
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

#define PAGE_MAX   1000 /* bytes of items per settings.page answer (fits jcl_peers' buffer) */

/*
 * Handlers run in the one httpd task, so these are its own. s_buf holds a
 * POST body or the response being built, never both. s_txn is shared with
 * the RPC task (settings.text), under s_txn_lock.
 */
static httpd_handle_t                s_server;
static const jcl_settings_web_cfg_t *s_cfg;
static char                          s_etag[12];
static char                          s_buf[CONFIG_JCL_SETTINGS_WEB_BUF + 1];
static jw_t                          s_w;
static httpd_req_t                  *s_req;
static jcl_settings_txn_t            s_txn;
static SemaphoreHandle_t             s_txn_lock;
static StaticSemaphore_t             s_txn_lock_buf;
static char                          s_err[96];

/* ---- access ------------------------------------------------------ */

static const char                   *password(void) {
    const char *p = s_cfg && s_cfg->password ? s_cfg->password() : NULL;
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

/* ?n=<node id>: another node, or "" for this one. False (and the response sent) if it can't be reached. */
static bool target(httpd_req_t *req, char id[13]) {
    char q[40];
    id[0] = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) httpd_query_key_value(q, "n", id, 13);
    if (!strcmp(id, jcl_device_id())) id[0] = 0;
    for (const char *c = id; *c; c++) { /* a device id: 12 hex chars, nothing a topic would read as a wildcard */
        if (strlen(id) != 12 || !((*c >= '0' && *c <= '9') || (*c >= 'a' && *c <= 'f'))) {
            fail(req, "400 Bad Request", "Bad node id");
            return false;
        }
    }
    if (id[0] && !password()) {
        fail(req, "403 Forbidden", "Set a web password on this node to reach the others");
        return false;
    }
    return true;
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

/* ---- settings as JSON (this node's /api, and settings.page for others) ---- */

/* One setting: description and value, or only {"k","v"} (brief). */
static void put_setting(jw_t *w, const jcl_setting_t *s, bool can_write, bool brief) {
    jw_obj(w);
    jw_kstr(w, "k", s->key);
    if (!brief) {
        int f = (s->flags & JCL_SETF_SECRET ? F_SECRET : 0) | (s->apply & JCL_SETA_REBOOT ? F_REBOOT : 0) |
                (can_write ? 0 : F_READONLY);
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
    }
    jw_key(w, "v");
    if (s->type == JCL_SET_STR && (s->flags & JCL_SETF_SECRET)) jw_bool(w, jcl_settings_is_set(s));
    else if (s->type == JCL_SET_STR) jw_str(w, jcl_settings_get_str(s));
    else if (s->type == JCL_SET_BOOL) jw_bool(w, jcl_settings_get_int(s) != 0);
    else jw_fixed(w, jcl_settings_get_int(s), s->decimals);
    jw_obj_end(w);
}

/* "name" and "info" members */
static void put_head(jw_t *w) {
    jw_kstr(w, "name", s_cfg->name ? s_cfg->name() : "Settings");
    if (s_cfg->info) {
        jw_key(w, "info");
        jw_obj(w);
        s_cfg->info(w);
        jw_obj_end(w);
    }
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

static bool      send_raw(const char *p, size_t n) { return !n || httpd_resp_send_chunk(s_req, p, n) == ESP_OK; }

static esp_err_t get_local(httpd_req_t *req) {
    jw_init(&s_w, s_buf, sizeof(s_buf));
    jw_obj(&s_w);
    jw_kstr(&s_w, "node", jcl_device_id());
    jw_kbool(&s_w, "lock", !password());
    put_head(&s_w);
    jw_key(&s_w, "s");
    jw_arr(&s_w);
    bool ok = flush();
    for (int i = 0; ok && i < jcl_settings_count(); i++) {
        const jcl_setting_t *s = jcl_settings_at(i);
        if (!jcl_settings_available(s)) continue;
        /* Fill s_buf; when a setting doesn't fit, take it back, send the rest and write it again. */
        jw_t mark = s_w;
        put_setting(&s_w, s, writable(s), false);
        if (jw_failed(&s_w)) {
            s_w            = mark;
            s_buf[s_w.len] = 0;
            ok             = flush();
            if (ok) put_setting(&s_w, s, writable(s), false);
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

/* End of the JSON value starting at p ('[' or '{'), or NULL. */
static const char *skip_value(const char *p, const char *end) {
    int  depth = 0;
    bool str   = false;
    for (; p < end; p++) {
        if (str) {
            if (*p == '\\') p++;
            else if (*p == '"') str = false;
        } else if (*p == '"') {
            str = true;
        } else if (*p == '[' || *p == '{') {
            depth++;
        } else if ((*p == ']' || *p == '}') && --depth == 0) {
            return p + 1;
        }
    }
    return NULL;
}

/*
 * settings.page result: {"s":[ITEMS],"next":K<,"name":..,"info":{..}>}
 * Splits it into the items (inside the brackets), next, and the head members.
 */
static bool split_page(const char *r, size_t len, const char **items, size_t *ilen, int *next, const char **head,
                       size_t *hlen) {
    const char *end = r + len;
    if (len < 16 || memcmp(r, "{\"s\":[", 6)) return false;
    const char *a = skip_value(r + 5, end);
    if (!a || end - a < 9 || memcmp(a, ",\"next\":", 8)) return false;
    *items          = r + 6;
    *ilen           = (size_t)(a - 1 - *items);
    const char *p   = a + 8;
    int         n   = 0;
    bool        neg = *p == '-';
    if (neg) p++;
    while (p < end && *p >= '0' && *p <= '9') n = n * 10 + (*p++ - '0');
    *next = neg ? -n : n;
    *head = p;
    *hlen = (size_t)(end - 1 - p); /* without the closing } */
    return end[-1] == '}';
}

static void page_params(jw_t *w, void *ctx) {
    jw_kint(w, "o", *(int *)ctx);
    jw_kint(w, "max", PAGE_MAX);
}

/* Another node's settings, page by page through jcl_peers. */
static esp_err_t get_remote(httpd_req_t *req, const char *id) {
    int  off     = 0;
    bool started = false, first = true;
    while (off >= 0) {
        const char *rsp;
        size_t      len;
        const char *err = jcl_peer_start(id, "settings.page", page_params, &off, 3000);
        if (err) {
            snprintf(s_err, sizeof(s_err), "%s", err);
        } else if (jcl_peer_wait(&rsp, &len) != JCL_PEER_DONE) {
            snprintf(s_err, sizeof(s_err), "%.*s", (int)len, rsp);
            jcl_peer_end();
            err = s_err;
        }
        const char *items, *head;
        size_t      ilen, hlen;
        int         next;
        if (!err && !split_page(rsp, len, &items, &ilen, &next, &head, &hlen)) {
            jcl_peer_end();
            err = "That node answered something unexpected (older firmware?)";
        }
        if (err) {
            if (started) return ESP_FAIL;
            return fail(req, "502 Bad Gateway", err);
        }
        bool ok = true;
        if (!started) {
            started = true;
            char pre[48];
            int  n = snprintf(pre, sizeof(pre), "{\"node\":\"%s\",\"lock\":false", id);
            ok     = send_raw(pre, n) && send_raw(head, hlen) && send_raw(",\"s\":[", 6);
        }
        if (ok && ilen && !first) ok = send_raw(",", 1);
        if (ok && ilen) {
            ok    = send_raw(items, ilen);
            first = false;
        }
        jcl_peer_end();
        if (!ok) return ESP_FAIL;
        off = next > off ? next : -1;
    }
    if (!send_raw("]}", 2)) return ESP_FAIL;
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_get(httpd_req_t *req) {
    char id[13];
    if (!authorized(req) || !target(req, id)) return ESP_OK;
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    s_req = req;
    return id[0] ? get_remote(req, id) : get_local(req);
}

/* ---- GET /api/nodes ---------------------------------------------- */

static esp_err_t h_nodes(httpd_req_t *req) {
    if (!authorized(req)) return ESP_OK;
    bool remote = password() != NULL;
    if (remote) {
        jcl_peers_watch();
        for (int i = 0; i < 80 && jcl_peers_settling(); i++) vTaskDelay(pdMS_TO_TICKS(10));
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    s_req = req;
    jw_init(&s_w, s_buf, sizeof(s_buf));
    jw_obj(&s_w);
    jw_kstr(&s_w, "self", jcl_device_id());
    jw_kstr(&s_w, "name", s_cfg->name ? s_cfg->name() : "");
    jw_kbool(&s_w, "remote", remote);
    jw_key(&s_w, "peers");
    jw_arr(&s_w);
    jcl_peer_t p;
    for (int i = 0; remote && jcl_peers_get(i, &p); i++) {
        jw_obj(&s_w);
        jw_kstr(&s_w, "id", p.id);
        jw_kstr(&s_w, "name", p.name);
        jw_obj_end(&s_w);
    }
    jw_arr_end(&s_w);
    jw_obj_end(&s_w);
    if (jw_failed(&s_w)) return ESP_FAIL;
    return httpd_resp_send(req, s_buf, s_w.len);
}

/* ---- POST /api --------------------------------------------------- */

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/*
 * "a=1&b=x%20y" -> "a\0" "1\0" "b\0" "x y\0", in place: decoding only
 * shrinks, and pieces without '=' are dropped, so the output never passes
 * the input. Returns the number of pairs.
 */
static int unpack_form(char *s) {
    char *o = s, *key = s;
    int   n   = 0;
    bool  val = false;
    for (;; s++) {
        char c = *s;
        if (c == '&' || c == 0) {
            if (val) {
                *o++ = 0;
                n++;
            } else {
                o = key; /* no value: drop */
            }
            key = o;
            val = false;
            if (!c) break;
        } else if (c == '=' && !val) {
            *o++ = 0;
            val  = true;
        } else if (c == '+') {
            *o++ = ' ';
        } else if (c == '%' && hexv(s[1]) >= 0 && hexv(s[2]) >= 0) {
            *o++ = (char)(hexv(s[1]) << 4 | hexv(s[2]));
            s += 2;
        } else {
            *o++ = c;
        }
    }
    return n;
}

static const char *pair_next(const char *p) { return p + strlen(p) + 1; }

static void        text_params(jw_t *w, void *ctx) {
    const char *p = s_buf;
    for (int i = 0, n = *(int *)ctx; i < n; i++) {
        const char *v = pair_next(p);
        if (*p) jw_kstr(w, p, v);
        p = pair_next(v);
    }
}

static esp_err_t h_set(httpd_req_t *req) {
    char id[13];
    if (!authorized(req) || !target(req, id)) return ESP_OK;
    if (!httpd_req_get_hdr_value_len(req, "X-Jcl")) return fail(req, "403 Forbidden", "X-Jcl header expected");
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
    s_buf[n]  = 0;
    int pairs = unpack_form(s_buf);

    if (id[0]) { /* another node: settings.text there */
        const char *rsp, *err = jcl_peer_start(id, "settings.text", text_params, &pairs, 3000);
        size_t      len;
        if (err) return fail(req, "502 Bad Gateway", err);
        jcl_peer_state_t st = jcl_peer_wait(&rsp, &len);
        esp_err_t        e;
        if (st == JCL_PEER_DONE) {
            httpd_resp_set_type(req, "application/json");
            e = httpd_resp_send(req, rsp, len);
        } else {
            snprintf(s_err, sizeof(s_err), "%.*s", (int)len, rsp);
            e = fail(req, "400 Bad Request", s_err);
        }
        jcl_peer_end();
        return e;
    }

    xSemaphoreTake(s_txn_lock, portMAX_DELAY);
    jcl_settings_begin(&s_txn);
    const char *p   = s_buf;
    const char *err = NULL;
    for (int i = 0; i < pairs && !err; i++) {
        const char          *v = pair_next(p);
        const jcl_setting_t *s = *p ? jcl_settings_find(p) : NULL;
        if (*p) {
            err = !s || !jcl_settings_available(s)       ? "unknown setting"
                  : !writable(s)                         ? "read-only without a web password"
                  : !jcl_settings_set_text(&s_txn, s, v) ? s_txn.error
                                                         : NULL;
            if (err) snprintf(s_err, sizeof(s_err), "%.40s: %.50s", s ? s->label : p, err);
        }
        p = pair_next(v);
    }
    bool reboot = false;
    if (!err && !jcl_settings_commit(&s_txn, JCL_SRC_WEB, &reboot)) {
        snprintf(s_err, sizeof(s_err), "%s", s_txn.error ? s_txn.error : "Not saved");
        err = s_err;
    }
    xSemaphoreGive(s_txn_lock);
    if (err) return fail(req, "400 Bad Request", s_err);
    httpd_resp_set_type(req, "application/json");
    esp_err_t e = httpd_resp_sendstr(req, reboot ? "{\"reboot\":true}" : "{\"reboot\":false}");
    if (reboot) jcl_reboot_later(1000);
    return e;
}

/* ---- RPC: what other nodes' pages ask this one ------------------- */

#define RPC_FAIL(code, msg) JCL_RPC_FAIL(ctx, code, msg)

/*
 * settings.page {"o": offset, "max": bytes, "v": values only}
 *   -> {"s":[items],"next":N or -1, "name","info" on the first page}
 * Items as in /api; everything is writable (the request was signed).
 */
static bool m_page(jcl_rpc_ctx_t *ctx, const jr_t *r, int p, jw_t *w) {
    int32_t off = 0, max = PAGE_MAX;
    bool    bad = false, brief = false;
    jcl_rpc_get_int(r, p, "o", 0, JCL_SETTINGS_MAX, &off, &bad);
    jcl_rpc_get_int(r, p, "max", 200, JCL_RPC_MAX_RESP - 200, &max, &bad);
    if (p >= 0 && jr_find(r, p, "v") >= 0) jr_bool(r, jr_find(r, p, "v"), &brief);
    if (bad) RPC_FAIL(JCL_RPC_ERR_PARAM, "o, max");
    uint16_t start = w->len;
    int      i = off, written = 0;
    jw_key(w, "s");
    jw_arr(w);
    for (; i < jcl_settings_count(); i++) {
        const jcl_setting_t *s = jcl_settings_at(i);
        if (!jcl_settings_available(s)) continue;
        jw_t mark = *w;
        put_setting(w, s, true, brief);
        if (written && (jw_failed(w) || w->len - start > max)) {
            *w             = mark; /* next page */
            w->buf[w->len] = 0;
            break;
        }
        written++;
    }
    jw_arr_end(w);
    jw_kint(w, "next", i < jcl_settings_count() ? i : -1);
    if (off == 0 && !brief) put_head(w);
    return true;
}

/* settings.text {"key": "text", ...} -> {"reboot": bool}: one transaction, values as the form sends them. */
static bool m_text(jcl_rpc_ctx_t *ctx, const jr_t *r, int p, jw_t *w) {
    static char err[96]; /* RPC task only */
    if (p < 0 || !jr_is_obj(r, p)) RPC_FAIL(JCL_RPC_ERR_PARAM, "object expected");
    xSemaphoreTake(s_txn_lock, portMAX_DELAY);
    jcl_settings_begin(&s_txn);
    bool ok = true;
    for (int k = p + 1, n = 0; ok && n < r->t[p].size; n++) {
        char                 key[40], val[256];
        int                  v = k + 1;
        const jcl_setting_t *s = NULL;
        ok                     = false;
        if (!jr_str(r, k, key, sizeof(key)) || !jr_str(r, v, val, sizeof(val))) {
            snprintf(err, sizeof(err), "text values expected");
        } else if (!(s = jcl_settings_find(key)) || !jcl_settings_available(s)) {
            snprintf(err, sizeof(err), "%.30s: unknown setting", key);
        } else if (!jcl_settings_set_text(&s_txn, s, val)) {
            snprintf(err, sizeof(err), "%.40s: %.50s", s->label, s_txn.error);
        } else {
            ok = true;
        }
        k = jr_skip(r, v);
    }
    bool reboot = false;
    if (ok && !jcl_settings_commit(&s_txn, JCL_SRC_PEER, &reboot)) {
        snprintf(err, sizeof(err), "%s", s_txn.error ? s_txn.error : "Not saved");
        ok = false;
    }
    xSemaphoreGive(s_txn_lock);
    if (!ok) RPC_FAIL(JCL_RPC_ERR_PARAM, err);
    ctx->reboot = reboot;
    jw_kbool(w, "reboot", reboot);
    return true;
}

static const jcl_rpc_method_t k_methods[] = {
    {"settings.page", true, m_page},
    {"settings.text", true, m_text},
};

static void init_once(void) {
    if (!s_txn_lock) s_txn_lock = xSemaphoreCreateMutexStatic(&s_txn_lock_buf);
}

void jcl_settings_web_register_rpc(const jcl_settings_web_cfg_t *cfg) {
    s_cfg = cfg;
    init_once();
    jcl_rpc_register(k_methods, sizeof(k_methods) / sizeof(k_methods[0]));
}

/* ---- start / stop ------------------------------------------------ */

bool jcl_settings_web_start(const jcl_settings_web_cfg_t *cfg) {
    if (s_server) return true;
    s_cfg = cfg;
    init_once();
    snprintf(s_etag, sizeof(s_etag), "\"%08lx\"",
             (unsigned long)esp_rom_crc32_le(0, k_page, (uint32_t)(k_page_end - k_page)));

    httpd_config_t c   = HTTPD_DEFAULT_CONFIG();
    c.server_port      = cfg->port ? cfg->port : 80;
    c.ctrl_port        = c.server_port + 32000; /* default 32768 clashes with a second server */
    c.stack_size       = CONFIG_JCL_SETTINGS_WEB_STACK;
    c.task_priority    = 3;
    c.max_open_sockets = CONFIG_JCL_SETTINGS_WEB_SOCKETS;
    c.max_uri_handlers = 4;
    c.backlog_conn     = 2;
    c.lru_purge_enable = true;
    if (httpd_start(&s_server, &c) != ESP_OK) {
        ESP_LOGE(TAG, "can't start on port %u", c.server_port);
        s_server = NULL;
        return false;
    }
    static const httpd_uri_t k_uris[] = {
        {.uri = "/",          .method = HTTP_GET,  .handler = h_page },
        {.uri = "/api",       .method = HTTP_GET,  .handler = h_get  },
        {.uri = "/api",       .method = HTTP_POST, .handler = h_set  },
        {.uri = "/api/nodes", .method = HTTP_GET,  .handler = h_nodes},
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
