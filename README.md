# jcl-settings-web

A settings page in the browser, generated from your jcl-settings table.

Point a browser at the device and get every setting, grouped and labelled: toggles, choices, numbers with their unit and range, text, and write-only secrets. Only what you change is sent, as one jcl-settings transaction (validated, merged, persisted, applied). Changes that need a restart say so, and the page waits for the device to come back. Light and dark themes, works at phone width.

Made to be light on the device: the page is one 4 KB gzipped file served from flash, settings are streamed in chunks from one static buffer, and nothing is allocated after start. Static RAM is about 1.7 KB, plus the esp_http_server task and sockets (see Kconfig).

Part of the jcl libraries (category: Device management). Built for [ble-tracking](https://github.com/jeremy-lx-design/ble-tracking).

## API

- `jcl_settings_web.h`

```c
static const char *web_password(void) { return my_config()->web_pass; }

static const jcl_settings_web_cfg_t k_web = {
    .name     = device_name,  /* page title */
    .password = web_password, /* NULL or "": read-only but for JCL_SETF_LAN settings */
};
jcl_settings_web_start(&k_web); /* after jcl_settings_init() */
```

| Route       | |
|-------------|-|
| `GET /`     | the page |
| `GET /api`  | name, info, every available setting with its value (secrets: whether set) |
| `POST /api` | `key=value&...`, one transaction; `{"reboot": bool}` or 400 with the reason |

## Access

With a password, every route asks for it (HTTP Basic, any user name). Without one, the page shows everything but only settings flagged `JCL_SETF_LAN` can be changed, the same rule as OSC. POSTs need an `X-Jcl` header, so a page on another site can't submit changes through your browser. Plain HTTP: the password crosses the LAN in the clear.

## Editing the page

`web/index.html` is gzipped when CMake runs. To work on it without a device:

```
node web/preview.mjs        # http://localhost:8080, fake settings
LOCK=1 node web/preview.mjs # no-password mode
```

## Dependencies

- [jcl-settings](https://github.com/jeremy-lx-design/jcl-settings), [jcl-json](https://github.com/jeremy-lx-design/jcl-json), [jcl-esp-base](https://github.com/jeremy-lx-design/jcl-esp-base)
- ESP-IDF esp_http_server

jcl libraries don't include their dependencies as submodules: the project
using them adds every jcl library it needs, once, side by side.

## Use

```
git submodule add https://github.com/jeremy-lx-design/jcl-settings-web libs/jcl-settings-web
```

ESP-IDF: add the folder to `EXTRA_COMPONENT_DIRS` in your project's CMakeLists.txt and
`REQUIRES jcl-settings-web` in your component.

## License

MIT, see LICENSE.
