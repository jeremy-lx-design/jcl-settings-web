/*
 * jcl-settings-web: a settings page for the browser, generated from the
 * jcl-settings table.
 *
 *   GET  /            the page (one gzipped file, served from flash)
 *   GET  /api         {"node", "name", "lock", "info", "s": [settings with their values]}
 *   POST /api         key=value&... (form encoded): one transaction, {"reboot": bool}
 *   GET  /api/nodes   this node and the other nodes of its system (jcl_peers)
 *   ...?n=<id>        the same for another node of the system, relayed as
 *                     signed RPC (settings.page / settings.text, registered
 *                     by jcl_settings_web_register_rpc on every node)
 *
 * The page builds its form from /api: toggles, choices, numbers with units and
 * ranges, text, write-only secrets. Only what you change is sent.
 *
 * Access: with a password (cfg->password returns a non-empty string) every
 * route asks for it (HTTP Basic, any user name). Without one, the page is
 * read-only except for settings flagged JCL_SETF_LAN, like OSC. POSTs must
 * carry an "X-Jcl" header, so other sites can't submit forms to the device.
 * Other nodes are only reachable with a password: the relay signs with the
 * system key, which can change anything there.
 *
 * Memory: the page lives in flash; RAM is a few static buffers (see Kconfig)
 * plus the esp_http_server task and sockets, allocated once at start.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#if defined(__has_include)
#if __has_include("jcl_config.h") /* the project's overrides */
#include "jcl_config.h"
#endif
#endif

/* Overridable in the project's jcl_config.h. */
/*
 * One static buffer for a POST body (all changes sent at once) and for
 * building responses (sent in chunks). One setting, with its value and option
 * names, must fit. 256..8192.
 */
#ifndef JCL_SETTINGS_WEB_BUF
#define JCL_SETTINGS_WEB_BUF 1024
#endif
/* Server task stack: saving runs your jcl-settings apply hook in this task. */
#ifndef JCL_SETTINGS_WEB_STACK
#define JCL_SETTINGS_WEB_STACK 4096 /* bytes */
#endif
/* Open connections, 1..7. Each costs an lwIP socket; browsers open several
 * and the oldest is closed when they're all in use. */
#ifndef JCL_SETTINGS_WEB_SOCKETS
#define JCL_SETTINGS_WEB_SOCKETS 3
#endif

#ifdef __cplusplus
extern "C" {
#endif

struct jw;

typedef struct {
    uint16_t port;                 /* 0: 80 */
    const char *(*name)(void);     /* page title, e.g. the device name */
    const char *(*password)(void); /* NULL or "": no password, read-only but for JCL_SETF_LAN */
    void (*info)(struct jw *w);    /* optional: read-only lines as string members ("Firmware": "1.4.2") */
} jcl_settings_web_cfg_t;

/* Answer other nodes' pages (settings.page, settings.text), with jcl_rpc_register. Every node, even without a
 * server of its own. cfg must stay valid (name and info are used). */
void jcl_settings_web_register_rpc(const jcl_settings_web_cfg_t *cfg);

/* Call after jcl_settings_init(). cfg must stay valid. */
bool jcl_settings_web_start(const jcl_settings_web_cfg_t *cfg);
void jcl_settings_web_stop(void);

#ifdef __cplusplus
}
#endif
