/*
 * SomnoBridge — EZShare HTTP adapter (spec §11)
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 * GPLv3+ — see LICENSE and NOTICE.
 */
#include <stdio.h>
#include <string.h>

#include "ezshare.h"

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define HTTP_CONNECT_TIMEOUT_MS 2000
#define HTTP_TOTAL_MS           5000   /* listings; GET uses its own   */
#define BODY_CHUNK_CAP          4096

static const char *TAG = "ezshare";

static uint32_t      s_card_ip;

/* ---------------- plumbing ---------------- */

void ezs_client_set_host(uint32_t card_ip) { s_card_ip = card_ip; }

/* Build "http://a.b.c.d/dir?dir=A%3A%5C..." — caller passes canonical
 * inputs only; both path and query are produced here, never elsewhere. */
static int build_url(char *out, size_t cap, const char *endpoint,
                     const char *q1_name, const char *q1_val,
                     const char *q2_name, const char *q2_val)
{
    return ezp_build_card_url(out, cap, s_card_ip, endpoint,
                              q1_name, q1_val, q2_name, q2_val);
}

/* Map the canonical dir to the card's fdir spelling (spec §11.1):
 *   A:\            -> ".."
 *   A:\X\Y         -> "..\X\Y"
 */
static void canon_to_fdir(const char *canon, char *out, size_t cap)
{
    if (!strcmp(canon, "A:\\")) {
        snprintf(out, cap, "..");
    } else {
        snprintf(out, cap, "..%s", canon + 2);  /* keep \components   */
    }
}

static esp_http_client_handle_t open_get(const char *url, bool is_file,
                                         const char *range,
                                         ezw_obs_t *obs)
{
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_GET,
        .timeout_ms = is_file ? 30000 : HTTP_TOTAL_MS,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .disable_auto_redirect = true,
        .keep_alive_enable = true,
    };
    /* DIAG: temporary instrumentation for the boot-time init crash   */
#if !defined(CONFIG_HEAP_POISONING_DISABLED)
    heap_caps_check_integrity_all(false);
    ESP_LOGI("ezs", "init cfg=%p url=%p:%.32s stack_hwm=%u heap=%u",
             (void *)&cfg, (void *)url, url,
             (unsigned)uxTaskGetStackHighWaterMark(NULL),
             (unsigned)esp_get_free_heap_size());
#endif
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
#if !defined(CONFIG_HEAP_POISONING_DISABLED)
    ESP_LOGI("ezs", "init ok c=%p", (void *)c);
#endif
    if (!c) {
        ESP_LOGW(TAG, "init failed url=%.96s", url);
        obs->transport = ESP_FAIL;
        return NULL;
    }
    /* Request freshness; card may ignore — we never rely on it (§11.2). */
    esp_http_client_set_header(c, "Cache-Control", "no-cache");
    esp_http_client_set_header(c, "Pragma", "no-cache");
    if (range) {
        esp_http_client_set_header(c, "Range", range);
    }
    if (esp_http_client_open(c, 0) != ESP_OK) {
        ESP_LOGW(TAG, "open failed url=%.96s", url);
        esp_http_client_cleanup(c);
        obs->transport = ESP_FAIL;
        return NULL;
    }
    /* esp_http_client_open() only *sends* the request: response->
     * status_code stays 0 until the response headers are read, and
     * esp_http_client_get_status_code() merely returns that field. Not
     * reading them here makes every request look like a transport
     * failure (status 0), so the card is never usable — the real status
     * is what §11.2 decisions are built on.                          */
    int64_t hdr = esp_http_client_fetch_headers(c);
    obs->http_status = esp_http_client_get_status_code(c);
    if (hdr < 0 || obs->http_status <= 0) {
        ESP_LOGW(TAG, "hdr fail hdr=%lld status=%d url=%.96s",
                 (long long)hdr, obs->http_status, url);
        obs->transport = hdr < 0 ? ESP_FAIL : ESP_OK;
        esp_http_client_cleanup(c);
        return NULL;
    }
    return c;
}

/* ---------------- /dir ---------------- */

esp_err_t ezs_list_dir(const char *canon_dir,
                       ezs_entry_t *entries, int *n_out,
                       ezw_obs_t *obs)
{
    memset(obs, 0, sizeof(*obs));
    *n_out = 0;
    if (!entries || !canon_dir) {
        return ESP_ERR_INVALID_ARG;
    }

    char url[1152];
    if (build_url(url, sizeof(url), "dir", "dir",
                  !strcmp(canon_dir, "A:\\") ? "A:" : canon_dir,
                  NULL, NULL) < 0) {
        obs->transport = ESP_ERR_INVALID_ARG;
        return ESP_ERR_INVALID_ARG;
    }

    obs->req_start_us = esp_timer_get_time();
    esp_http_client_handle_t c = open_get(url, false, NULL, obs);
    if (!c) {
        obs->resp_end_us = esp_timer_get_time();
        obs->transport = ESP_FAIL;
        return ESP_FAIL;
    }
    obs->http_status = esp_http_client_get_status_code(c);
    int64_t clen = esp_http_client_get_content_length(c);

    if (obs->http_status != 200) {
        obs->transport = ESP_OK;
        obs->resp_end_us = esp_timer_get_time();
        esp_http_client_cleanup(c);
        return ESP_ERR_HTTP_BASE + obs->http_status;
    }

    /* bounded body: <=192 KiB listing cap (spec §11.2) */
    const size_t cap = 192 * 1024;
    char *body = malloc(cap);
    if (!body) {
        esp_http_client_cleanup(c);
        obs->resp_end_us = esp_timer_get_time();
        return ESP_ERR_NO_MEM;
    }
    size_t got = 0;
    int r = 0;
    while ((r = esp_http_client_read(c, body + got,
                                     cap - 1 - got)) > 0) {
        got += r;
        if (got >= cap - 1) {
            break;                    /* over cap -> LIMIT below       */
        }
    }
    body[got] = '\0';
    obs->resp_end_us = esp_timer_get_time();
    obs->body_bytes = got;
    esp_http_client_cleanup(c);

    if (r < 0) {
        free(body);
        obs->transport = ESP_FAIL;
        return ESP_FAIL;
    }
    if (got >= cap - 1 || (clen > 0 && (int64_t)got != clen)) {
        free(body);
        obs->parse = EZS_ERR_LIMIT;
        return ESP_ERR_INVALID_SIZE;
    }
    obs->transport = ESP_OK;
    obs->parse = ezs_parse_dir(body, entries, n_out);
    if (obs->parse != EZS_OK) {
        /* Real card firmware varies; the body is the only way to see
         * what grammar was actually returned (metadata only, no data). */
        char snip[201];
        for (size_t base = 0; base < got; base += sizeof(snip) - 1) {
            size_t n = got - base < sizeof(snip) - 1 ? got - base
                                                     : sizeof(snip) - 1;
            for (size_t i = 0; i < n; i++) {
                unsigned char ch = (unsigned char)body[base + i];
                snip[i] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '.';
            }
            snip[n] = '\0';
            ESP_LOGW(TAG, "body[%lu]: %s", (unsigned long)base, snip);
        }
        ESP_LOGW(TAG, "parse err=%d (%lu B)", obs->parse,
                 (unsigned long)got);
    }
    free(body);
    return obs->parse == EZS_OK ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

/* ---------------- /client?command=version ---------------- */

esp_err_t ezs_client_version(char *buf, size_t cap, ezw_obs_t *obs)
{
    memset(obs, 0, sizeof(*obs));
    char url[160];
    snprintf(url, sizeof(url),
             "http://%lu.%lu.%lu.%lu/client?command=version",
             (unsigned long)(s_card_ip >> 24),
             (unsigned long)(s_card_ip >> 16) & 255,
             (unsigned long)(s_card_ip >> 8) & 255,
             (unsigned long)s_card_ip & 255);

    obs->req_start_us = esp_timer_get_time();
    esp_http_client_handle_t c = open_get(url, false, NULL, obs);
    if (!c) {
        obs->resp_end_us = esp_timer_get_time();
        return ESP_FAIL;
    }
    obs->http_status = esp_http_client_get_status_code(c);
    int r = esp_http_client_read(c, buf, cap - 1);
    obs->resp_end_us = esp_timer_get_time();
    obs->transport = ESP_OK;
    if (r > 0) {
        buf[r] = '\0';
        obs->body_bytes = r;
    } else {
        buf[0] = '\0';
    }
    esp_http_client_cleanup(c);
    return obs->http_status == 200 ? ESP_OK : ESP_FAIL;
}

/* ---------------- raw path GET (diagnostics/admin) ---------------- */

esp_err_t ezs_get_raw_range(const char *path, long range_from,
                            char *buf, size_t cap,
                            int *status_out, ezw_obs_t *obs)
{
    memset(obs, 0, sizeof(*obs));
    if (!path || path[0] != '/' || !buf || cap < 2)
        return ESP_ERR_INVALID_ARG;
    char url[224];
    snprintf(url, sizeof(url), "http://%lu.%lu.%lu.%lu%s",
             (unsigned long)(s_card_ip >> 24),
             (unsigned long)(s_card_ip >> 16) & 255,
             (unsigned long)(s_card_ip >> 8) & 255,
             (unsigned long)s_card_ip & 255, path);

    char rg[32];
    const char *rp = NULL;
    if (range_from > 0) {
        snprintf(rg, sizeof(rg), "bytes=%ld-", range_from);
        rp = rg;
    }
    obs->req_start_us = esp_timer_get_time();
    esp_http_client_handle_t c = open_get(url, false, rp, obs);
    if (!c) {
        obs->resp_end_us = esp_timer_get_time();
        return ESP_FAIL;
    }
    obs->http_status = esp_http_client_get_status_code(c);
    if (status_out) *status_out = obs->http_status;
    size_t got = 0;
    int r = 0;
    while ((r = esp_http_client_read(c, buf + got, cap - 1 - got)) > 0) {
        got += (size_t)r;
        if (got >= cap - 1) break;         /* truncation is reported   */
    }
    buf[got] = '\0';
    obs->resp_end_us = esp_timer_get_time();
    obs->body_bytes = got;
    obs->transport = r < 0 ? ESP_FAIL : ESP_OK;
    esp_http_client_cleanup(c);
    return r < 0 ? ESP_FAIL : ESP_OK;
}

esp_err_t ezs_get_raw(const char *path, char *buf, size_t cap,
                      int *status_out, ezw_obs_t *obs)
{
    return ezs_get_raw_range(path, 0, buf, cap, status_out, obs);
}

/* ---------------- admin form ---------------- */

/* Extract value="..." for the hidden input whose id= is `id_attr`
 * (the config page echoes the current values as oldAuth/oldNick/
 * oldChannel hidden inputs). */
static bool admin_field_value(const char *page, const char *id_attr,
                              char *out, size_t cap)
{
    const char *p = strstr(page, id_attr);
    if (!p) return false;
    p = strstr(p, "value=\"");
    if (!p) return false;
    p += 7;
    const char *e = strchr(p, '"');
    if (!e || (size_t)(e - p) >= cap) return false;
    memcpy(out, p, (size_t)(e - p));
    out[e - p] = '\0';
    return true;
}

ezs_admin_err_t ezs_admin_change_wifi_pass(const char *admin_pass,
                                           const char *ssid,
                                           const char *new_wifi_pass)
{
    if (!s_card_ip || !admin_pass || !ssid || !ssid[0] ||
        !new_wifi_pass || strlen(new_wifi_pass) < 8) {
        return EZS_ADMIN_ARG;
    }
    /* The body buffer is heap — this runs on the small prov_op stack. */
    char *buf = malloc(4096);
    if (!buf) return EZS_ADMIN_TRANSPORT;

    int  status = 0;
    ezw_obs_t obs;
    char path[384];
    char enc[3][72];
    ezs_admin_err_t ret = EZS_ADMIN_TRANSPORT;

    /* Verified against the real card UI (config.js):
     *   sendurl login -> /config?password= arm -> /config?auth=.. stage
     *   -> /config?reset=1 commit. The stage call alone returns
     *   "config_success" but does nothing — reset=1 applies.         */
    ezp_urlencode(admin_pass, enc[0], sizeof(enc[0]));
    snprintf(path, sizeof(path),
             "/publicdir/sendurl?client=1&password=%s&time=%lld",
             enc[0], esp_timer_get_time() / 1000);
    if (ezs_get_raw(path, buf, 4096, &status, &obs) != ESP_OK ||
        status != 200) {
        goto out;
    }
    if (strstr(buf, "<clientLogin>-2") || strstr(buf, "<clientlogin>-2")) {
        ret = EZS_ADMIN_BUSY;
        goto out;
    }
    if (!strstr(buf, "<clientLogin>1") && !strstr(buf, "<clientlogin>1")) {
        ret = EZS_ADMIN_AUTH;
        goto out;
    }

    /* Arm the write session exactly like the browser's login-form
     * navigation (GET /config with the form fields). The reply is the
     * config page itself — mine its hidden inputs so unchanged fields
     * are echoed back verbatim on the stage call.                    */
    snprintf(path, sizeof(path), "/config?password=%s&back_href=&vtype=1",
             enc[0]);
    if (ezs_get_raw(path, buf, 4096, &status, &obs) != ESP_OK ||
        status != 200) {
        goto out;
    }
    {
        char auth[40], nick[40], chan[8];
        snprintf(auth, sizeof(auth), "%s", admin_pass);
        snprintf(nick, sizeof(nick), "%s", ssid);
        snprintf(chan, sizeof(chan), "1");
        admin_field_value(buf, "id=oldAuth", auth, sizeof(auth));
        admin_field_value(buf, "id=oldNick", nick, sizeof(nick));
        admin_field_value(buf, "id=oldChannel", chan, sizeof(chan));

        ezp_urlencode(auth, enc[0], sizeof(enc[0]));
        ezp_urlencode(nick, enc[1], sizeof(enc[1]));
        ezp_urlencode(new_wifi_pass, enc[2], sizeof(enc[2]));
        snprintf(path, sizeof(path),
                 "/config?auth=%s&ssid=%s&pass=%s&channel=%s&time=%lld",
                 enc[0], enc[1], enc[2], chan,
                 esp_timer_get_time() / 1000);
        if (ezs_get_raw(path, buf, 4096, &status, &obs) != ESP_OK ||
            status != 200) {
            ret = EZS_ADMIN_REJECTED;
            goto out;
        }
        /* Commit — the card reboots its AP and drops every client, so
         * a mid-read transport error still means "applied".           */
        snprintf(path, sizeof(path), "/config?reset=1&time=%lld",
                 esp_timer_get_time() / 1000);
        ezs_get_raw(path, buf, 4096, &status, &obs);
        ret = EZS_ADMIN_OK;
    }
out:
    free(buf);
    return ret;
}

/* ---------------- /download ---------------- */

/* Download-handle reuse (update7 §4): the card pays TCP connect +
 * request setup on every file otherwise (~0.2–0.4 s each). The handle
 * survives between calls while it stays fresh; after 60 s idle, or any
 * failed/aborted transfer, it is torn down and re-initialised so a
 * half-consumed response can never poison the next request.         */
static esp_http_client_handle_t s_dl_client;
static int64_t                  s_dl_last_us;
#define DL_KEEPALIVE_US  (60LL * 1000 * 1000)

static esp_http_client_handle_t dl_get(const char *url, ezw_obs_t *obs)
{
    if (s_dl_client &&
        esp_timer_get_time() - s_dl_last_us > DL_KEEPALIVE_US) {
        esp_http_client_cleanup(s_dl_client);
        s_dl_client = NULL;
    }
    if (s_dl_client) {
        /* keep-alive reuse; esp_http_client_open() reconnects the
         * transport itself if the card closed the connection         */
        esp_http_client_set_url(s_dl_client, url);
        if (esp_http_client_open(s_dl_client, 0) == ESP_OK &&
            esp_http_client_fetch_headers(s_dl_client) >= 0 &&
            esp_http_client_get_status_code(s_dl_client) > 0) {
            obs->http_status =
                esp_http_client_get_status_code(s_dl_client);
            return s_dl_client;
        }
        esp_http_client_cleanup(s_dl_client);
        s_dl_client = NULL;
    }
    s_dl_client = open_get(url, true, NULL, obs);
    return s_dl_client;
}

esp_err_t ezs_download(const char *canon_dir, const char *name,
                       const char *dl_name, uint64_t listed_size,
                       uint8_t size_unit_shift, uint8_t first_form,
                       ezs_sink_t sink, void *ctx, ezw_obs_t *obs)
{
    memset(obs, 0, sizeof(*obs));
    obs->content_length = -1;
    /* dl_name (the listing's own ?file= token) is the last-resort form */
    if (!sink || !name || first_form > 1) {
        return ESP_ERR_INVALID_ARG;
    }
    if (ezp_validate_name(name) != EZP_OK) {
        return ESP_ERR_INVALID_ARG;
    }

    /* The card abbreviates long names in its ?file= listing hrefs
     * (e.g. 202610~1.EDF) but that token does NOT resolve — dl_name is
     * retained only as a diagnostic. Address by the long name: first
     * the card's own ?file=<dir>\<name> form, then the documented
     * ?fname=<name>&fdir=<dir> fallback.                            */
    char url[1152];
    esp_http_client_handle_t c = NULL;
    obs->req_start_us = esp_timer_get_time();
    for (int attempt = 0; attempt < 3 && !c; attempt++) {
        int form = attempt < 2 ? (attempt ^ first_form) : 2;
        if (form == 2) {
            /* card's own listing href verbatim: file=<dir>\<dl_name> —
             * kept as last resort; EZShare may only accept the alias
             * it issued even though the long name is canonical       */
            if (!dl_name || !dl_name[0] || !strcmp(dl_name, name)) {
                continue;
            }
            char fpath[368];
            if (ezp_download_relpath(canon_dir, dl_name,
                                     fpath, sizeof(fpath)) != EZP_OK ||
                build_url(url, sizeof(url), "download", "file", fpath,
                          NULL, NULL) < 0) {
                return ESP_ERR_INVALID_ARG;
            }
        } else if (form == 0) {
            char fpath[368];
            /* card expects a root-relative path without leading '\':
             * STR.edf at root, DATALOG\...\name in subdirectories     */
            if (ezp_download_relpath(canon_dir, name,
                                     fpath, sizeof(fpath)) != EZP_OK ||
                build_url(url, sizeof(url), "download", "file", fpath,
                          NULL, NULL) < 0) {
                return ESP_ERR_INVALID_ARG;
            }
        } else {
            char fdir[320];
            canon_to_fdir(canon_dir, fdir, sizeof(fdir));
            if (build_url(url, sizeof(url), "download",
                          "fname", name, "fdir", fdir) < 0) {
                return ESP_ERR_INVALID_ARG;
            }
        }
        obs->download_form = (uint8_t)form;
        c = dl_get(url, obs);
        if (c && esp_http_client_get_status_code(c) != 200) {
            ESP_LOGW(TAG, "form %d status=%d url=%.96s", form,
                     esp_http_client_get_status_code(c), url);
            /* a non-200 body was never drained — do not reuse        */
            esp_http_client_cleanup(c);
            s_dl_client = NULL;
            c = NULL;
        }
    }
    if (!c) {
        obs->resp_end_us = esp_timer_get_time();
        return obs->http_status > 0
                   ? ESP_ERR_HTTP_BASE + obs->http_status : ESP_FAIL;
    }
    obs->header_us = esp_timer_get_time() - obs->req_start_us;
    obs->http_status = esp_http_client_get_status_code(c);
    int64_t clen = esp_http_client_get_content_length(c);
    obs->content_length = clen;
    if (listed_size && clen >= 0 &&
        !ezs_size_within_listing(listed_size, size_unit_shift,
                                 (uint64_t)clen)) {
        /* announced length outside the ceil-unit envelope -> the
         * catalog tuple no longer describes this file (U8)          */
        obs->resp_end_us = esp_timer_get_time();
        /* body unread — the response cannot be drained cleanly       */
        esp_http_client_cleanup(c);
        s_dl_client = NULL;
        return ESP_ERR_INVALID_SIZE;
    }

    uint8_t *chunk = heap_caps_malloc(BODY_CHUNK_CAP, MALLOC_CAP_SPIRAM);
    if (!chunk) {
        esp_http_client_cleanup(c);
        s_dl_client = NULL;
        obs->resp_end_us = esp_timer_get_time();
        return ESP_ERR_NO_MEM;
    }
    uint64_t sent = 0;
    uint64_t bound = clen >= 0 ? (uint64_t)clen : listed_size;
    bool ok = true;
    for (;;) {
        int64_t t0 = esp_timer_get_time();
        int r = esp_http_client_read(c, (char *)chunk, BODY_CHUNK_CAP);
        obs->read_us += esp_timer_get_time() - t0;
        obs->read_calls++;
        if (r < 0) {
            ok = false;
            break;
        }
        if (r == 0) {
            if (!esp_http_client_is_complete_data_received(c)) {
                ok = false;           /* premature EOF               */
            }
            break;
        }
        if (bound && sent + (uint64_t)r > bound) {
            ok = false;               /* grew mid-transfer           */
            break;
        }
        t0 = esp_timer_get_time();
        bool accepted = sink(chunk, r, ctx);
        obs->sink_us += esp_timer_get_time() - t0;
        if (!accepted) {
            ok = false;
            break;                    /* client aborted              */
        }
        sent += r;
    }
    obs->resp_end_us = esp_timer_get_time();
    obs->body_bytes = sent;
    heap_caps_free(chunk);
    if (ok) {
        /* fully consumed response: keep the handle for keep-alive
         * reuse by the next ezs_download()                          */
        s_dl_last_us = esp_timer_get_time();
    } else {
        esp_http_client_cleanup(c);
        s_dl_client = NULL;
    }

    if (!ok) {
        return ESP_FAIL;
    }
    if (clen >= 0) {
        if (sent != (uint64_t)clen) {
            return ESP_ERR_INVALID_SIZE;
        }
    } else if (listed_size &&
               !ezs_size_within_listing(listed_size, size_unit_shift,
                                        sent)) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}
