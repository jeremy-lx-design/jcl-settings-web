/*
 * jcl-settings-web: a settings page for the browser, generated from the
 * jcl-settings table.
 *
 *   GET  /      the page (one gzipped file, served from flash)
 *   GET  /api   {"name", "lock", "info", "s": [settings with their values]}
 *   POST /api   key=value&... (form encoded): one transaction, {"reboot": bool}
 *
 * The page builds its form from /api: toggles, choices, numbers with units and
 * ranges, text, write-only secrets. Only what you change is sent.
 *
 * Access: with a password (cfg->password returns a non-empty string) every
 * route asks for it (HTTP Basic, any user name). Without one, the page is
 * read-only except for settings flagged JCL_SETF_LAN, like OSC. POSTs must
 * carry an "X-Jcl" header, so other sites can't submit forms to the device.
 *
 * Memory: the page lives in flash; RAM is a few static buffers (see Kconfig)
 * plus the esp_http_server task and sockets, allocated once at start.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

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

/* Call after jcl_settings_init(). cfg must stay valid. */
bool jcl_settings_web_start(const jcl_settings_web_cfg_t *cfg);
void jcl_settings_web_stop(void);

#ifdef __cplusplus
}
#endif
