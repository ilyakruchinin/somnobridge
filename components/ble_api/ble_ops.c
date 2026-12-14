/*
 * SomnoBridge — BLE ops dispatch + file streaming (spec §10.2–10.4)
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 * GPLv3+ — see LICENSE and NOTICE.
 */
#include <stdio.h>
#include <string.h>
#include <stdatomic.h>

#include "ble_proto.h"
#include "ble_svc.h"
#include "stream_codec.h"
#include "catalog.h"
#include "drift.h"
#include "ezshare.h"
#include "journal.h"
#include "netw.h"
#include "sched.h"
#include "settings.h"

#include "edf_hdr.h"

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "host/ble_att.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* bounded copy that always NUL-terminates; GCC 14 promotes the
 * truncating forms (strncpy cap-1 / snprintf %s) to errors            */
static void copy_bounded(char *dst, size_t cap, const char *src)
{
    const char *e = memchr(src, 0, cap - 1);
    size_t n = e ? (size_t)(e - src) : cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}


/* ---------------- state ---------------- */

static blep_reasm_t s_reasm;
static atomic_uint_least32_t s_resp_id;

/* outbound stream state (one at a time) */
static struct {
    atomic_bool active;
    atomic_bool cancelled;
    bool        http_only;
    uint8_t     http_first_form;
    uint32_t    request_id;
    char        canon_dir[280];
    char        name[EZS_NAME_MAX];
    char        dl_name[16];   /* listing-derived 8.3 ?file= alias   */
    uint64_t    src_size;      /* pre-listing tuple (listed token)   */
    uint8_t     src_unit_shift;/* ceil-unit of the listing display   */
    int64_t     src_clen;      /* exact Content-Length seen (-1 TBD) */
    uint64_t    sent;          /* wire bytes notified               */
    uint64_t    raw_bytes;     /* pre-codec bytes fed               */
    uint64_t    limit;         /* right-edge credit: contig+window  */
    uint32_t    stall_ms;      /* diag: ms spent waiting for credit */
    uint32_t    retry_ms;      /* diag: ms spent in send retries    */
    int64_t     sha_us;
    ezw_obs_t   fetch_obs;
    char        src_stamp[EZS_STAMP_MAX];
    bool        has_src_stamp;
    char        day[CAT_DAY_STR];
    bool        is_evidence;   /* evidence stream: no card checks    */
    bool        is_test;       /* STREAM_TEST: synthetic, no card    */
    bool        v2;            /* peer opted into compact+codec wire */
    uint64_t    test_bytes;    /* STREAM_TEST: synthetic bytes left  */
    bool        test_rand;     /* pattern: PRNG vs slow EDF ramp     */
    uint32_t    test_idx;      /* ramp pattern position              */
    uint32_t    ev_gaps;       /* journal gaps observed while replay */
    uint8_t    *hdr_cap;       /* EDF prefix capture (diagnostic)    */
    size_t      hdr_got;
    mbedtls_sha256_context sha;
} s_stream;

static TaskHandle_t s_ble_task;
static portMUX_TYPE s_stream_mux = portMUX_INITIALIZER_UNLOCKED;

static uint64_t stream_limit(void)
{
    portENTER_CRITICAL(&s_stream_mux);
    uint64_t limit = s_stream.limit;
    portEXIT_CRITICAL(&s_stream_mux);
    return limit;
}

/* Wire bytes accumulate into s_pend until a full notification is
 * ready — the receiver never sees a short frame in the middle of a
 * chunk, and every notify carries the full payload budget.          */
static uint8_t  s_pend[260];
static size_t   s_pend_len;
static uint16_t s_seq;             /* compact frame counter          */
static uint32_t s_frames_sent;     /* device-side notify count       */

/* post-download verification rescan: the JOB_DAY completion callback
 * flips this — no fixed settle delay (update7 §10.3)               */
static atomic_bool s_scan_done;
static atomic_bool s_scan_ok;
static atomic_uint s_scan_epoch;

static void scan_done_cb(const sched_result_t *r, void *ctx)
{
    if ((uint32_t)(uintptr_t)ctx == s_scan_epoch) {
        s_scan_ok = r->err == ESP_OK;
        s_scan_done = true;
    }
}

/* ---------------- JSON helpers ---------------- */

/* Append `in` at *o as a JSON string body, escaping \ and ".
 * Card paths are Windows-style ("A:\DATALOG\20260930") so raw
 * backslashes would otherwise make the response invalid JSON. */
static bool json_append_escaped(char *buf, size_t cap, size_t *o,
                                const char *in)
{
    static const char hex[] = "0123456789abcdef";
    for (; in && *in; in++) {
        unsigned char c = (unsigned char)*in;
        size_t need = (c == '\\' || c == '"') ? 2 : (c < 0x20 ? 6 : 1);
        if (*o + need >= cap) {
            if (*o < cap) buf[*o] = '\0';
            return false;
        }
        if (c == '\\' || c == '"') {
            buf[(*o)++] = '\\';
            buf[(*o)++] = (char)c;
        } else if (c < 0x20) {
            buf[(*o)++] = '\\';
            buf[(*o)++] = 'u';
            buf[(*o)++] = '0';
            buf[(*o)++] = '0';
            buf[(*o)++] = hex[c >> 4];
            buf[(*o)++] = hex[c & 0xf];
        } else {
            buf[(*o)++] = (char)c;
        }
    }
    if (*o < cap) buf[*o] = '\0';
    return true;
}

/* Outbound JSON responses are handed to a worker task rather than sent
 * inline. Every fragment is an ATT indication, and NimBLE will not free
 * its tx buffers until the peer confirms each one — those confirmations
 * are processed by the NimBLE host task's own event loop. Waiting
 * inside the host task (where op handlers run) can therefore never let
 * a confirmation land: vTaskDelay yields the CPU but does not re-enter
 * that loop, so anything past the few fragments that fit in the tx
 * queue is dropped. From a separate task the wait works.            */

typedef struct {
    uint32_t rid;
    size_t   len;
    char    *json;                 /* heap copy                        */
} tx_msg_t;

static QueueHandle_t     s_txq;
static TaskHandle_t      s_tx_task;
static SemaphoreHandle_t s_ctrl_tx_mtx;

/* Fragment + send one JSON message. Serialized on s_ctrl_tx_mtx across
 * ble_tx_task and ble_stream_task so multi-fragment indications never
 * interleave on the Control characteristic. */
static size_t send_json_locked(uint32_t rid, const char *json, size_t len,
                               bool only_if_latest)
{
    uint16_t mtu = ble_svc_att_mtu();
    /* blep_build_frame takes the whole ATT payload budget (header +
     * payload included), so subtract only the 3-byte ATT opcode and
     * handle cost — subtracting the header here too would make the
     * builder clamp each fragment 16 bytes short while the stream
     * offset still advanced by the full chunk (silent data loss).   */
    uint16_t budget = mtu > 3 ? (uint16_t)(mtu - 3) : 0;
    uint16_t room = budget > sizeof(blep_hdr_t)
                      ? (uint16_t)(budget - sizeof(blep_hdr_t)) : 0;
    if (!room || !len || !s_ctrl_tx_mtx) {
        return 0;
    }
    xSemaphoreTake(s_ctrl_tx_mtx, portMAX_DELAY);
    size_t off = 0;
    if (only_if_latest && atomic_load(&s_resp_id) != rid) {
        goto done;
    }
    uint8_t frame[256];
    while (off < len) {
        size_t n = len - off;
        if (n > room) n = room;
        bool first = off == 0, last = off + n >= len;
        uint16_t fl = blep_build_frame(frame, budget, BLEP_JSON_RESPONSE,
                                       rid, off,
                                       (const uint8_t *)json + off, n,
                                       first, last);
        int64_t giveup = esp_timer_get_time() + 15LL * 1000 * 1000;
        while (!ble_svc_control_indicate(frame, fl)) {
            if (!ble_svc_authorized() || !ble_svc_control_subscribed()) {
                goto done;
            }
            /* stream bursts can pin the whole mbuf pool until the
             * controller drains them; the END verdict must outlast
             * that drought (was ~5 s — not enough past the tail)    */
            if (esp_timer_get_time() >= giveup) {            /* ~15 s */
                ESP_LOGW("ble", "indicate stalled at off=%u/%u",
                         (unsigned)off, (unsigned)len);
                goto done;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        off += n;
    }
done:
    xSemaphoreGive(s_ctrl_tx_mtx);
    return off;
}

static size_t send_json_now(uint32_t rid, const char *json, size_t len)
{
    return send_json_locked(rid, json, len, false);
}

/* Queue a JSON response for the BLE worker task. */
static void send_json_response(uint32_t rid, const char *json, size_t len)
{
    if (!s_txq || !json) {
        return;
    }
    tx_msg_t m = { .rid = rid, .len = len, .json = malloc(len + 1) };
    if (!m.json) {
        return;
    }
    memcpy(m.json, json, len);
    m.json[len] = '\0';
    if (xQueueSend(s_txq, &m, 0) != pdTRUE) {
        ESP_LOGW("ble", "tx queue full — response dropped");
        free(m.json);
    }
}

static void ble_tx_task(void *arg)
{
    tx_msg_t m;
    for (;;) {
        if (xQueueReceive(s_txq, &m, portMAX_DELAY) == pdTRUE) {
            size_t sent = send_json_now(m.rid, m.json, m.len);
            /* A short write means the response died mid-fragment — the
             * peer only learns of it via its own timeout.  Say so loudly:
             * silent truncation is indistinguishable from a dropped
             * request in the peer's log. */
            if (sent != m.len) {
                ESP_LOGW("ble", "ctrl response truncated rid=%lu off=%u/%u",
                         (unsigned long)m.rid, (unsigned)sent,
                         (unsigned)m.len);
            }
            free(m.json);
        }
    }
}

static void send_error(uint32_t rid, const char *op, const char *code)
{
    char buf[192];
    int n = snprintf(buf, sizeof(buf),
                     "{\"op\":\"%s\",\"ok\":false,"
                     "\"error\":{\"code\":\"%s\"}}", op, code);
    send_json_response(rid, buf, n);
}

static void send_ok(uint32_t rid, const char *op, const char *inner_json)
{
    /* inner_json is a full {...} result object body */
    char hdr[80];
    int h = snprintf(hdr, sizeof(hdr), "{\"op\":\"%s\",\"ok\":true,"
                     "\"result\":", op);
    size_t il = inner_json ? strlen(inner_json) : 0;
    size_t total = h + il + 1;
    char *msg = malloc(total + 1);
    if (!msg) {
        send_error(rid, op, EC_RESOURCE_LIMIT);
        return;
    }
    memcpy(msg, hdr, h);
    if (inner_json) {
        memcpy(msg + h, inner_json, il);
    }
    msg[h + il] = '}';
    msg[total] = '\0';
    send_json_response(rid, msg, total);    free(msg);
}

/* The final STREAM_END carries the transfer verdict (byte count and
 * SHA-256). It is an ATT indication, and NimBLE refuses a new
 * indication while the previous one is still unconfirmed (EBUSY) —
 * which is easy to hit when the stream follows hard on STREAM_BEGIN.
 * Dropping it would leave the peer without any verdict, so retry.   */
static void send_stream_end(uint32_t rid, const char *op,
                            const char *inner_json)
{
    char hdr[80];
    int h = snprintf(hdr, sizeof(hdr), "{\"op\":\"%s\",\"ok\":true,"
                     "\"result\":", op);
    size_t il = inner_json ? strlen(inner_json) : 0;
    size_t total = (size_t)h + il + 1;
    char *msg = malloc(total + 1);
    if (!msg) {
        return;
    }
    memcpy(msg, hdr, (size_t)h);
    if (inner_json) {
        memcpy(msg + h, inner_json, il);
    }
    msg[h + il] = '}';
    msg[total] = '\0';
    /* runs on the stream task, so the synchronous send (with its
     * confirmation wait) is safe here — see send_json_now */
    int attempt;
    for (attempt = 0; attempt < 3; attempt++) {
        if (send_json_now(rid, msg, total) == total) {
            break;
        }
        if (!ble_svc_authorized() || !ble_svc_control_subscribed()) {
            break;
        }
        ESP_LOGW("ble", "STREAM_END retry %d", attempt + 1);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (attempt == 3) {
        ESP_LOGW("ble", "STREAM_END indication undelivered");
    } else {
        /* Fragments can be lost in flight even when every indicate
         * queued cleanly (host-side ACL RX overrun under notify flood).
         * The receiver drops poisoned state on a fresh FLAG_START, so a
         * redundant second copy heals that loss — but only if the peer
         * has not already moved on to a newer request. */
        for (int i = 0; i < 15; i++) {
            if (atomic_load(&s_resp_id) != rid ||
                !ble_svc_authorized() || !ble_svc_control_subscribed()) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (atomic_load(&s_resp_id) == rid &&
            ble_svc_authorized() && ble_svc_control_subscribed()) {
            send_json_locked(rid, msg, total, true);
        }
    }
    free(msg);
}

/* ---------------- GET_STATUS ---------------- */

static void op_get_status(uint32_t rid, cJSON *args)
{
    const therapy_status_t *t = therapy_status();
    const netw_status_t *n = netw_status();
    char *inner = malloc(2600);
    char *phj = malloc(640);
    char *tj = malloc(640);
    char dj[192];
    if (!inner || !phj || !tj) {
        free(inner); free(phj); free(tj);
        send_error(rid, OP_GET_STATUS, EC_RESOURCE_LIMIT);
        return;
    }
    int pn = sched_phase_json(phj, 640);
    int tn = sched_timing_json(tj, 640);
    int dn = sched_diag_json(dj, sizeof(dj));
    int sn = snprintf(inner, 2600,
        "{\"fw\":\"1\",\"proto\":1,"
        "\"security\":\"%s\","
        "\"mode\":\"%s\",\"sta_connected\":%s,\"rssi\":%d,"
        "\"paired\":%s,\"ble_connected\":%s,"
        "\"therapy\":{\"state\":%d,\"stale\":%s,"
        "\"state_since_us\":\"%lld\",\"last_growth_us\":\"%lld\","
        "\"quiet_since_ms\":%lu,\"expected_append_ms\":%lu,"
        "\"out_timeout_ms\":%lu,\"confidence\":\"%s\","
        "\"reason\":\"%s\",\"transfer_allowed\":%s},"
        "\"budget\":{\"active_8h\":\"%lu\",\"backoff_ms\":%lu},"
        "%s,%s,%s}",
        settings_security_label(),
        n->mode == NETW_MODE_STA ? "STA" :
        n->mode == NETW_MODE_AP ? "AP" : "DOWN",
        n->sta_connected ? "true" : "false", n->rssi,
        ble_svc_peer_bonded() ? "true" : "false",
        ble_svc_connected() ? "true" : "false",
        (int)t->state, t->therapy_stale ? "true" : "false",
        (long long)t->state_since_us,
        (long long)t->last_growth_us,
        (unsigned long)t->quiet_since_ms,
        (unsigned long)t->expected_append_ms,
        (unsigned long)t->out_timeout_ms,
        t->confidence, t->reason,
        t->transfer_allowed ? "true" : "false",
        (unsigned long)sched_active_8h(),
        (unsigned long)sched_backoff_ms(),
        pn > 0 ? phj : "\"phase\":null",
        tn > 0 ? tj : "\"http\":null",
        dn > 0 && dn < (int)sizeof(dj) ? dj : "\"loop\":null");
    if (sn < 0 || sn >= 2600) {
        send_error(rid, OP_GET_STATUS, EC_RESOURCE_LIMIT);
    } else {
        send_ok(rid, OP_GET_STATUS, inner);
    }
    free(inner); free(phj); free(tj);
}

/* ---------------- GET_CATALOG_STATUS ---------------- */

static void op_catalog_status(uint32_t rid, cJSON *args)
{
    char days_buf[40][CAT_DAY_STR];
    int nh = cat_hot_days(days_buf, 8);
    char hot[96] = "[";
    for (int i = 0; i < nh && i < 4; i++) {
        strcat(hot, "\"");
        strcat(hot, days_buf[i]);
        strcat(hot, i + 1 < nh ? "\"," : "\"");
    }
    strcat(hot, "]");
    const char *st = cat_state() == CAT_READY ? "READY" :
                     cat_state() == CAT_INCOMPLETE ? "INCOMPLETE" :
                     cat_state() == CAT_ERROR ? "ERROR" : "SCANNING";
    char inner[512];
    snprintf(inner, sizeof(inner),
        "{\"state\":\"%s\",\"folders_total\":%d,"
        "\"catalog_complete\":%s,\"hot_ready\":%s,"
        "\"incomplete_count\":%d,\"psram_used\":%d,"
        "\"hot_days\":%s}",
        st, cat_folder_count(),
        cat_catalog_complete() ? "true" : "false",
        cat_hot_ready() ? "true" : "false",
        cat_incomplete_count(), cat_psram_used(), hot);
    send_ok(rid, OP_GET_CATALOG_STATUS, inner);
}

/* ---------------- LIST_RECENT_DAYS / LIST_DAY ---------------- */

static void op_list_recent(uint32_t rid, cJSON *args)
{
    cJSON *v = cJSON_GetObjectItem(args, "days");
    int n = v && cJSON_IsNumber(v) ? v->valueint : 14;
    if (n < 1 || n > 36600) {
        send_error(rid, OP_LIST_RECENT_DAYS, EC_BAD_REQUEST);
        return;
    }
    int total = cat_folder_count();
    if (total < 1) total = 1;
    char (*days)[CAT_DAY_STR] = malloc((size_t)total * CAT_DAY_STR);
    if (!days) {
        send_error(rid, OP_LIST_RECENT_DAYS, EC_RESOURCE_LIMIT);
        return;
    }
    int nd = cat_list_days(days, total);
    /* take newest n after the complete set is sorted */
    if (nd > n) nd = n;
    size_t cap = (size_t)total * 11 + 256;
    char *buf = malloc(cap);
    if (!buf) {
        free(days);
        send_error(rid, OP_LIST_RECENT_DAYS, EC_RESOURCE_LIMIT);
        return;
    }
    size_t o = (size_t)snprintf(buf, cap, "{\"days\":[");
    for (int i = 0; i < nd; i++) {
        o += (size_t)snprintf(buf + o, cap - o, "\"%s\"%s", days[i],
                              i + 1 < nd ? "," : "");
    }
    o += (size_t)snprintf(buf + o, cap - o,
             "],\"catalog_complete\":%s,\"hot_ready\":%s}",
             cat_catalog_complete() ? "true" : "false",
             cat_hot_ready() ? "true" : "false");
    if (o + 3 > 8191) {
        free(days);
        free(buf);
        send_error(rid, OP_LIST_RECENT_DAYS, EC_RESOURCE_LIMIT);
        return;
    }
    send_ok(rid, OP_LIST_RECENT_DAYS, buf);
    free(days);
    free(buf);
}

static void op_list_day(uint32_t rid, cJSON *args)
{
    cJSON *v = cJSON_GetObjectItem(args, "day");
    if (!v || !cJSON_IsString(v) || !ezs_is_valid_day(v->valuestring)) {
        send_error(rid, OP_LIST_DAY, EC_BAD_REQUEST);
        return;
    }
    const char *day = v->valuestring;
    cat_folder_state_t st = cat_day_state(day);
    if (st == CAT_FOLDER_GONE) {
        send_error(rid, OP_LIST_DAY, EC_NOT_FOUND);
        return;
    }
    if (st == CAT_FOLDER_UNSCANNED || st == CAT_FOLDER_EVICTED) {
        send_error(rid, OP_LIST_DAY, EC_NOT_SCANNED);
        return;
    }

    int n = cat_day_entries(day, NULL, 0);
    if (n < 0) {
        send_error(rid, OP_LIST_DAY, EC_NOT_SCANNED);
        return;
    }
    /* serialize under a response view (bounded) */
    cat_file_t *files = heap_caps_malloc((size_t)(n ? n : 1) *
                                         sizeof(cat_file_t),
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!files) files = malloc((size_t)(n ? n : 1) * sizeof(cat_file_t));
    if (!files) { send_error(rid, OP_LIST_DAY, EC_RESOURCE_LIMIT); return; }
    int copied = cat_day_entries(day, files, n);
    if (copied < 0 || copied > n) {
        free(files);
        send_error(rid, OP_LIST_DAY, EC_SCANNING);
        return;
    }
    n = copied;

    size_t cap = 1024 + (size_t)n * 700;
    char *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = malloc(cap);
    if (!buf) { free(files); send_error(rid, OP_LIST_DAY, EC_RESOURCE_LIMIT); return; }
    size_t o = (size_t)snprintf(buf, cap,
                     "{\"day\":\"%s\",\"folder_stale\":%s,"
                     "\"scan_age_us\":\"%lld\",\"files\":[",
                     day, cat_day_stale(day) ? "true" : "false",
                     (long long)cat_day_last_scan(day));
    int i = 0;
    for (; i < n && o + 700 < cap; i++) {
        o += (size_t)snprintf(buf + o, cap - o, "{\"name\":\"");
        if (!json_append_escaped(buf, cap, &o, files[i].name)) {
            free(files); free(buf);
            send_error(rid, OP_LIST_DAY, EC_RESOURCE_LIMIT);
            return;
        }
        o += (size_t)snprintf(buf + o, cap - o,
                              "\",\"size\":\"%llu\",\"ts\":",
                              (unsigned long long)files[i].size);
        if (files[i].has_timestamp) {
            o += (size_t)snprintf(buf + o, cap - o, "\"");
            if (!json_append_escaped(buf, cap, &o, files[i].timestamp_raw)) {
                free(files); free(buf);
                send_error(rid, OP_LIST_DAY, EC_RESOURCE_LIMIT);
                return;
            }
            o += (size_t)snprintf(buf + o, cap - o, "\"");
        } else {
            o += (size_t)snprintf(buf + o, cap - o, "null");
        }
        o += (size_t)snprintf(buf + o, cap - o, "}%s",
                              i + 1 < n ? "," : "");
    }
    if (i < n) {
        free(files); free(buf);
        send_error(rid, OP_LIST_DAY, EC_RESOURCE_LIMIT);
        return;
    }
    if (o + 3 > 8191) {
        free(files); free(buf);
        send_error(rid, OP_LIST_DAY, EC_RESOURCE_LIMIT);
        return;
    }
    snprintf(buf + o, cap - o, "]}");
    send_ok(rid, OP_LIST_DAY, buf);
    free(files);
    free(buf);
}

/* ---------------- LIST_DIRECTORY (live) ---------------- */

static void op_list_dir(uint32_t rid, cJSON *args)
{
    cJSON *v = cJSON_GetObjectItem(args, "directory");
    if (!v || !cJSON_IsString(v)) {
        send_error(rid, OP_LIST_DIRECTORY, EC_BAD_REQUEST);
        return;
    }
    if (s_stream.active) {
        send_error(rid, OP_LIST_DIRECTORY, EC_BUSY);
        return;
    }
    if (!therapy_status()->transfer_allowed) {
        send_error(rid, OP_LIST_DIRECTORY,
                   therapy_status()->state == THERAPY_IN
                       ? EC_THERAPY_ACTIVE : EC_THERAPY_UNKNOWN);
        return;
    }
    char canon[260];
    if (ezp_logical_to_canon(v->valuestring, canon, sizeof(canon))
            != EZP_OK) {
        send_error(rid, OP_LIST_DIRECTORY, EC_PATH_INVALID);
        return;
    }
    if (ezp_is_datalog(canon)) {
        send_error(rid, OP_LIST_DIRECTORY, EC_PATH_INVALID);
        return;
    }
    ezs_entry_t *ents = malloc(EZS_ENTRIES_MAX * sizeof(ezs_entry_t));
    if (!ents) { send_error(rid, OP_LIST_DIRECTORY, EC_RESOURCE_LIMIT); return; }
    int n = 0; ezw_obs_t obs;
    esp_err_t err = ezs_list_dir(canon, ents, &n, &obs);
    if (err != ESP_OK) {
        free(ents);
        send_error(rid, OP_LIST_DIRECTORY,
                   obs.http_status >= 400 ? EC_HTTP_ERROR :
                   obs.parse != EZS_OK ? EC_PARSE_ERROR : EC_TIMEOUT);
        return;
    }
    size_t cap = 1024 + (size_t)n * 700;
    char *buf = malloc(cap);
    if (!buf) { free(ents); send_error(rid, OP_LIST_DIRECTORY, EC_RESOURCE_LIMIT); return; }
    size_t o = (size_t)snprintf(buf, cap, "{\"directory\":\"");
    char ldir[280];
    ezp_canon_to_logical(canon, ldir, sizeof(ldir));
    if (!json_append_escaped(buf, cap, &o, ldir)) {
        free(ents); free(buf);
        send_error(rid, OP_LIST_DIRECTORY, EC_RESOURCE_LIMIT);
        return;
    }
    o += (size_t)snprintf(buf + o, cap - o, "\",\"files\":[");
    int i = 0;
    for (; i < n && o + 700 < cap; i++) {
        if (ents[i].is_dir) continue;
        o += (size_t)snprintf(buf + o, cap - o, "{\"name\":\"");
        if (!json_append_escaped(buf, cap, &o, ents[i].name)) {
            free(ents); free(buf);
            send_error(rid, OP_LIST_DIRECTORY, EC_RESOURCE_LIMIT);
            return;
        }
        o += (size_t)snprintf(buf + o, cap - o,
                              "\",\"size\":\"%llu\",\"ts\":",
                              (unsigned long long)ents[i].size);
        if (ents[i].has_timestamp) {
            o += (size_t)snprintf(buf + o, cap - o, "\"");
            if (!json_append_escaped(buf, cap, &o, ents[i].timestamp_raw)) {
                free(ents); free(buf);
                send_error(rid, OP_LIST_DIRECTORY, EC_RESOURCE_LIMIT);
                return;
            }
            o += (size_t)snprintf(buf + o, cap - o, "\"");
        } else {
            o += (size_t)snprintf(buf + o, cap - o, "null");
        }
        o += (size_t)snprintf(buf + o, cap - o, "},");
    }
    if (i < n) {
        free(ents); free(buf);
        send_error(rid, OP_LIST_DIRECTORY, EC_RESOURCE_LIMIT);
        return;
    }
    if (o > 0 && buf[o-1] == ',') o--;      /* trim trailing comma */
    if (o + 3 > 8191) {
        free(ents); free(buf);
        send_error(rid, OP_LIST_DIRECTORY, EC_RESOURCE_LIMIT);
        return;
    }
    snprintf(buf + o, cap - o, "]}");
    send_ok(rid, OP_LIST_DIRECTORY, buf);
    free(ents);
    free(buf);
}

/* ---------------- PREPARE_DAYS (update7 §10.2) ----------------
 * Batch pre-refresh: the client lists the DATALOG days it is about to
 * pull; any day whose resident listing is stale gets a required rescan
 * queued immediately, so the per-file GET_FILE no longer hits the
 * ~90 s freshness guard (~12 s STALE retry per day boundary). The op
 * answers synchronously — refresh completion is observed via LIST_DAY
 * or simply by retrying GET_FILE after eta_ms.                    */

static void op_prepare_days(uint32_t rid, cJSON *args)
{
    cJSON *days = args ? cJSON_GetObjectItem(args, "days") : NULL;
    if (!cJSON_IsArray(days)) {
        send_error(rid, OP_PREPARE_DAYS, EC_BAD_REQUEST);
        return;
    }
    char *inner = malloc(2048);
    if (!inner) {
        send_error(rid, OP_PREPARE_DAYS, EC_RESOURCE_LIMIT);
        return;
    }
    size_t o = (size_t)snprintf(inner, 2048, "{\"days\":[");
    bool queued = false;
    int cnt = 0;
    char seen[16][CAT_DAY_STR];
    cJSON *d;
    cJSON_ArrayForEach(d, days) {
        if (!cJSON_IsString(d) || !d->valuestring ||
            !ezs_is_valid_day(d->valuestring) || cnt >= 16) {
            continue;
        }
        const char *day = d->valuestring;
        bool dup = false;
        for (int i = 0; i < cnt; i++) {
            if (!strcmp(seen[i], day)) { dup = true; break; }
        }
        if (dup) {
            continue;
        }
        memcpy(seen[cnt], day, CAT_DAY_STR);
        cnt++;
        cat_folder_state_t st = cat_day_state(day);
        const char *status;
        if (st == CAT_FOLDER_GONE) {
            status = "gone";
        } else {
            int64_t last = cat_day_last_scan(day);
            bool fresh = st == CAT_FOLDER_RESIDENT &&
                         !cat_day_stale(day) && last &&
                         (esp_timer_get_time() - last) <= 90LL * 1000 * 1000;
            if (fresh) {
                status = "fresh";
            } else {
                sched_job_t j = { .kind = JOB_DAY, .prio = 1,
                                  .deadline_us = esp_timer_get_time() +
                                                20LL * 1000 * 1000,
                                  .required = true };
                strncpy(j.dir, day, CAT_DAY_STR);
                j.dir[CAT_DAY_STR - 1] = '\0';
                esp_err_t se = sched_submit(&j);
                if (se == ESP_OK) {
                    status = "queued";
                    queued = true;
                } else {
                    status = se == ESP_ERR_NO_MEM ? "busy" : "error";
                }
            }
        }
        o += (size_t)snprintf(inner + o, 2048 - o,
                              "{\"day\":\"%s\",\"status\":\"%s\"},",
                              day, status);
    }
    if (o && inner[o - 1] == ',') {
        o--;
    }
    snprintf(inner + o, 2048 - o,
             "],\"eta_ms\":%d,\"transfer_allowed\":%s}",
             queued ? 12000 : 0,
             therapy_status()->transfer_allowed ? "true" : "false");
    send_ok(rid, OP_PREPARE_DAYS, inner);
    free(inner);
}

/* ---------------- GET_FILE streaming ---------------- */

static bool stream_sink(const uint8_t *d, size_t n, void *ctx);

static void op_get_file(uint32_t rid, cJSON *args)
{
    cJSON *dv = cJSON_GetObjectItem(args, "directory");
    cJSON *nv = cJSON_GetObjectItem(args, "name");
    cJSON *ev = cJSON_GetObjectItem(args, "expected_size");
    if (!dv || !nv || !cJSON_IsString(dv) || !cJSON_IsString(nv)) {
        send_error(rid, OP_GET_FILE, EC_BAD_REQUEST);
        return;
    }
    if (s_stream.active) {
        send_error(rid, OP_GET_FILE, EC_BUSY);
        return;
    }
    if (!therapy_status()->transfer_allowed) {
        send_error(rid, OP_GET_FILE,
                   therapy_status()->state == THERAPY_IN
                       ? EC_THERAPY_ACTIVE : EC_THERAPY_UNKNOWN);
        return;
    }

    char canon[280];
    if (ezp_logical_to_canon(dv->valuestring, canon, sizeof(canon))
            != EZP_OK ||
        ezp_validate_name(nv->valuestring) != EZP_OK) {
        send_error(rid, OP_GET_FILE, EC_PATH_INVALID);
        return;
    }

    /* server-side pre-checks (§12.1): therapy already gated; now
     * refresh the source dir and match the tuple BEFORE streaming   */
    bool in_datalog = ezp_is_datalog(canon);
    char day[CAT_DAY_STR] = "";
    if (in_datalog) {
        if (!ezp_is_datalog_day(canon) ||
            !ezp_datalog_day(canon, day)) {
            send_error(rid, OP_GET_FILE, EC_PATH_INVALID);
            return;
        }
        cat_folder_state_t st = cat_day_state(day);
        if (st == CAT_FOLDER_GONE) {
            send_error(rid, OP_GET_FILE, EC_NOT_FOUND);
            return;
        }
        if (st == CAT_FOLDER_UNSCANNED || st == CAT_FOLDER_EVICTED) {
            send_error(rid, OP_GET_FILE, EC_NOT_SCANNED);
            return;
        }
        /* refresh source folder via catalog (the scheduler feeds it);
         * require a non-stale resident listing fresh within 90 s. */
        int64_t last = cat_day_last_scan(day);
        if (cat_day_stale(day) || !last ||
            esp_timer_get_time() - last > 90LL * 1000 * 1000) {
            sched_job_t j = { .kind = JOB_DAY, .prio = 1,
                              .deadline_us = esp_timer_get_time() +
                                            10LL * 1000 * 1000,
                              .required = true };
            strncpy(j.dir, day, CAT_DAY_STR);
            sched_submit(&j);
            send_error(rid, OP_GET_FILE, EC_STALE);
            return;
        }
    } else {
        /* live listing of the outside dir for the pre-tuple         */
        ezs_entry_t *ents = malloc(EZS_ENTRIES_MAX * sizeof(ezs_entry_t));
        if (!ents) { send_error(rid, OP_GET_FILE, EC_RESOURCE_LIMIT); return; }
        int n = 0; ezw_obs_t o;
        esp_err_t e = ezs_list_dir(canon, ents, &n, &o);
        if (e != ESP_OK) {
            free(ents);
            send_error(rid, OP_GET_FILE, EC_HTTP_ERROR);
            return;
        }
        /* verify source tuple exists */
        bool ok = false;
        for (int i = 0; i < n; i++) {
            if (!ents[i].is_dir && !strcmp(ents[i].name, nv->valuestring)) {
                ok = true;
                s_stream.src_size = ents[i].size;
                s_stream.src_unit_shift = ents[i].size_unit_shift;
                s_stream.has_src_stamp = ents[i].has_timestamp;
                copy_bounded(s_stream.src_stamp, sizeof(s_stream.src_stamp),
                     ents[i].timestamp_raw);
                copy_bounded(s_stream.dl_name, sizeof(s_stream.dl_name),
                             ents[i].dl_name);
                break;
            }
        }
        free(ents);
        if (!ok) {
            send_error(rid, OP_GET_FILE, EC_NOT_FOUND);
            return;
        }
    }

    /* resolve catalog tuple for DATALOG files */
    cat_file_t ft;
    if (in_datalog) {
        if (!cat_find_file(day, nv->valuestring, &ft)) {
            send_error(rid, OP_GET_FILE, EC_NOT_FOUND);
            return;
        }
        s_stream.src_size = ft.size;
        s_stream.src_unit_shift = ft.size_unit_shift;
        s_stream.has_src_stamp = ft.has_timestamp;
        copy_bounded(s_stream.src_stamp, sizeof(s_stream.src_stamp),
                     ft.timestamp_raw);
        copy_bounded(s_stream.dl_name, sizeof(s_stream.dl_name),
                     ft.dl_name);
    }
    s_stream.dl_name[sizeof(s_stream.dl_name) - 1] = '\0';
    if (ev && cJSON_IsString(ev)) {
        /* the client pins the LISTED size token it saw — the exact
         * Content-Length check happens inside the envelope (U8)     */
        uint64_t want = strtoull(ev->valuestring, NULL, 10);
        if (want != s_stream.src_size) {
            send_error(rid, OP_GET_FILE, EC_SIZE_MISMATCH);
            return;
        }
    }
    cJSON *et = cJSON_GetObjectItem(args, "expected_timestamp_raw");
    if (et) {
        /* Omitted and explicit null are different contracts: null means
         * "the listing had no timestamp", not "do not compare". */
        bool want_null = cJSON_IsNull(et);
        const char *want = cJSON_GetStringValue(et);
        bool match = want_null
            ? !s_stream.has_src_stamp
            : (want && s_stream.has_src_stamp &&
               strcmp(want, s_stream.src_stamp) == 0);
        if (!match) {
            send_error(rid, OP_GET_FILE, EC_SOURCE_CHANGED);
            return;
        }
    }

    /* STREAM_BEGIN (heap: this runs on the NimBLE host task, whose
     * stack must stay small) */
    /* wire v2 (compact frames + block codec) only when the requester
     * opts in — an unmodified v1 client keeps the legacy stream.
     * Must precede the STREAM_BEGIN payload below, which reports it. */
    s_stream.v2 = cJSON_IsTrue(cJSON_GetObjectItem(args, "v2"));
    char *begin = malloc(2048);
    if (!begin) {
        send_error(rid, OP_GET_FILE, EC_RESOURCE_LIMIT);
        return;
    }
    size_t bo = (size_t)snprintf(begin, 2048,
        "{\"stream_type\":\"file\",\"directory\":\"");
    char ldir[280];
    ezp_canon_to_logical(canon, ldir, sizeof(ldir));
    if (!json_append_escaped(begin, 2048, &bo, ldir)) {
        free(begin);
        send_error(rid, OP_GET_FILE, EC_RESOURCE_LIMIT);
        return;
    }
    bo += (size_t)snprintf(begin + bo, 2048 - bo, "\",\"name\":\"");
    if (!json_append_escaped(begin, 2048, &bo, nv->valuestring)) {
        free(begin);
        send_error(rid, OP_GET_FILE, EC_RESOURCE_LIMIT);
        return;
    }
    bo += (size_t)snprintf(begin + bo, 2048 - bo,
        "\",\"download_name\":\"");
    if (!json_append_escaped(begin, 2048, &bo,
                             s_stream.dl_name[0] ? s_stream.dl_name
                                                 : nv->valuestring)) {
        free(begin);
        send_error(rid, OP_GET_FILE, EC_RESOURCE_LIMIT);
        return;
    }
    bo += (size_t)snprintf(begin + bo, 2048 - bo,
        "\",\"listed_size\":\"%llu\",\"size_unit_shift\":%u,"
        "\"wire\":%d,\"source_before\":{\"size\":\"%llu\",\"ts\":",
        (unsigned long long)s_stream.src_size,
        (unsigned)s_stream.src_unit_shift,
        s_stream.v2 ? 2 : 1,
        (unsigned long long)s_stream.src_size);
    if (s_stream.has_src_stamp) {
        bo += (size_t)snprintf(begin + bo, 2048 - bo, "\"");
        if (!json_append_escaped(begin, 2048, &bo, s_stream.src_stamp)) {
            free(begin);
            send_error(rid, OP_GET_FILE, EC_RESOURCE_LIMIT);
            return;
        }
        bo += (size_t)snprintf(begin + bo, 2048 - bo, "\"");
    } else {
        bo += (size_t)snprintf(begin + bo, 2048 - bo, "null");
    }
    snprintf(begin + bo, 2048 - bo, "}}");
    s_stream.cancelled = false;
    s_stream.http_only = false;
    s_stream.http_first_form = 0;
    s_stream.request_id = rid;
    s_stream.sent = s_stream.raw_bytes = 0;
    s_stream.limit = 0;
    s_stream.stall_ms = s_stream.retry_ms = 0;
    s_pend_len = 0;
    s_seq = 0;
    s_frames_sent = 0;
    s_stream.is_evidence = false;
    s_stream.is_test = false;
    s_stream.test_bytes = 0;
    s_stream.src_clen = -1;
    copy_bounded(s_stream.canon_dir, sizeof(s_stream.canon_dir), canon);
    copy_bounded(s_stream.name, sizeof(s_stream.name), nv->valuestring);
    copy_bounded(s_stream.day, sizeof(s_stream.day), day);
    /* opportunistic EDF prefix capture: the first ≤16 KiB of a DATALOG
     * .edf body feeds the header diagnostic — zero extra card reads  */
    s_stream.hdr_cap = NULL;
    s_stream.hdr_got = 0;
    if (in_datalog && strstr(nv->valuestring, ".edf")) {
        s_stream.hdr_cap = malloc(16 * 1024);
    }
    s_stream.active = true;
    send_ok(rid, "STREAM_BEGIN", begin);   /* piggybacks rid          */
    free(begin);

    /* initial credit comes as the first ACK (offset 0 + window) — the
     * task below waits for it then drives ezs_download.            */
    xTaskNotifyGive(s_ble_task);
}

/* sink: raw bytes -> block codec -> compact frames honoring the
 * receiver's right-edge credit (update7 §10.3/§10.5).
 *
 * A single auth check can flap false on a transient store/conn lookup
 * hiccup; only abandon the stream after the link has been unauthorized
 * (or the stream torn down) for ~500 ms continuously. */
static bool stream_gate_broken(int *miss_ms)
{
    if (!s_stream.active || s_stream.cancelled) {
        *miss_ms += 1000;
        return true;
    }
    if (ble_svc_authorized()) {
        *miss_ms = 0;
        return false;
    }
    *miss_ms += 5;
    return *miss_ms >= 500;
}

/* ---- compact-frame packing ------------------------------------ */

/* payload bytes per compact data frame */
static uint16_t wire_room(void)
{
    uint16_t mtu = ble_svc_att_mtu();
    return mtu > 3 + BLEP_CDATA_HDR_LEN
           ? (uint16_t)(mtu - 3 - BLEP_CDATA_HDR_LEN) : 0;
}

/* shared pacing for one on-air frame: wait for right-edge credit,
 * then retry through transient mbuf-pool drains. `charge` is the
 * number of stream bytes the frame carries (the receiver's window is
 * denominated in stream bytes, not ATT bytes).                      */
static bool wire_tx(const uint8_t *frame, uint16_t flen, size_t charge)
{
    int miss_ms = 0;
    if (stream_gate_broken(&miss_ms)) {
        return false;
    }
    int64_t credit_deadline = esp_timer_get_time() + 10LL * 1000 * 1000;
    /* right-edge credit: send only while sent+charge <= limit        */
    while (s_stream.sent + charge > stream_limit()) {
        vTaskDelay(pdMS_TO_TICKS(2));
        s_stream.stall_ms += 2;
        if (stream_gate_broken(&miss_ms) ||
            esp_timer_get_time() >= credit_deadline) {
            ESP_LOGW("ble", "wire: credit wait aborted, sent=%llu",
                     (unsigned long long)s_stream.sent);
            return false;
        }
    }
    /* ble_svc_send_bytes fails transiently when the NimBLE mbuf pool
     * drains (mbufs free each connection event). Pace with a short
     * yield — a fixed sleep longer than an interval would skip event
     * slots. A sustained outage (>2 s) or lost authorization aborts. */
    int64_t giveup = esp_timer_get_time() + 2LL * 1000 * 1000;
    while (!ble_svc_send_bytes(frame, flen)) {
        if (stream_gate_broken(&miss_ms) ||
            esp_timer_get_time() > giveup) {
            ESP_LOGW("ble", "wire: send failed, sent=%llu",
                     (unsigned long long)s_stream.sent);
            return false;
        }
        int64_t w0 = esp_timer_get_time();
        vTaskDelay(pdMS_TO_TICKS(1));
        s_stream.retry_ms +=
            (uint32_t)((esp_timer_get_time() - w0) / 1000);
    }
    portENTER_CRITICAL(&s_stream_mux);
    s_stream.sent += charge;
    portEXIT_CRITICAL(&s_stream_mux);
    s_frames_sent++;
    return true;
}

static bool wire_send_frame(const uint8_t *pl, size_t plen)
{
    uint8_t frame[BLEP_CDATA_HDR_LEN + 260];
    uint16_t fl = blep_build_cframe(frame, sizeof(frame),
                                    s_seq++, pl, (uint16_t)plen);
    return wire_tx(frame, fl, plen);
}

/* legacy §10.1 wire: 16-byte FILE_BYTES frames, offset = stream
 * position, START/END flags on the chunk boundaries — what an
 * unmodified v1 receiver parses. Used when the requester did not
 * advertise wire v2.                                               */
static bool legacy_emit(const uint8_t *d, size_t n)
{
    uint16_t mtu = ble_svc_att_mtu();
    uint16_t budget = mtu > 3 ? (uint16_t)(mtu - 3) : 0;
    uint16_t room = budget > sizeof(blep_hdr_t)
                      ? (uint16_t)(budget - sizeof(blep_hdr_t)) : 0;
    if (!room) {
        return false;
    }
    size_t off = 0;
    uint8_t frame[16 + 260];
    while (off < n) {
        size_t take = n - off;
        if (take > room) take = room;
        bool last = s_stream.src_clen >= 0 &&
            s_stream.sent + take == (uint64_t)s_stream.src_clen;
        uint16_t fl = blep_build_frame(
            frame, budget,
            s_stream.is_evidence ? BLEP_EVIDENCE_BYTES : BLEP_FILE_BYTES,
            s_stream.request_id,
            s_stream.sent, d + off, (uint16_t)take,
            s_stream.sent == 0, last);
        if (!wire_tx(frame, fl, take)) {
            return false;
        }
        off += take;
    }
    return true;
}

static bool wire_emit(const uint8_t *d, size_t n, void *ctx)
{
    (void)ctx;
    uint16_t room = wire_room();
    if (!room) {
        return false;
    }
    while (n) {
        size_t take = n < room - s_pend_len ? n : room - s_pend_len;
        memcpy(s_pend + s_pend_len, d, take);
        s_pend_len += take;
        d += take; n -= take;
        if (s_pend_len == room) {
            if (!wire_send_frame(s_pend, room)) {
                return false;
            }
            s_pend_len = 0;
        }
    }
    return true;
}

static bool wire_flush(void)
{
    bool ok = true;
    if (s_pend_len) {
        ok = wire_send_frame(s_pend, s_pend_len);
        s_pend_len = 0;
    }
    return ok;
}

static bool stream_sink(const uint8_t *d, size_t n, void *ctx)
{
    /* capture the EDF prefix while it streams past (≤16 KiB, U2 —
     * diagnostics only; never gates the transfer)                  */
    if (s_stream.hdr_cap && s_stream.hdr_got < 16 * 1024) {
        size_t room = 16 * 1024 - s_stream.hdr_got;
        size_t take = n < room ? n : room;
        memcpy(s_stream.hdr_cap + s_stream.hdr_got, d, take);
        s_stream.hdr_got += take;
    }
    if (ctx) {
        s_stream.src_clen = ((ezw_obs_t *)ctx)->content_length;
    }
    /* SHA-256 stays over the raw file bytes (§10.2 verdict)          */
    int64_t t0 = esp_timer_get_time();
    int rc = mbedtls_sha256_update(&s_stream.sha, d, n);
    s_stream.sha_us += esp_timer_get_time() - t0;
    if (rc != 0 || (s_stream.cancelled && !s_stream.http_only)) {
        return false;
    }
    s_stream.raw_bytes += n;
    if (s_stream.http_only) {
        return true;
    }
    /* v2 peers get the block codec over compact frames; v1 peers get
     * the classic 16-byte FILE_BYTES stream unchanged                */
    if (s_stream.v2) {
        return stc_feed(d, n, wire_emit, NULL);
    }
    return legacy_emit(d, n);
}

/* ---------------- GET_EVIDENCE ----------------
 * Streams journal payloads oldest->newest through the same credit +
 * SHA-256 machinery. No card post-checks (§10.2): the source is our
 * own NVS — transport integrity is the only gate.                  */

static bool ev_cb(const char *p, uint16_t len, uint32_t seq, void *ctx)
{
    (void)seq; (void)ctx;
    return stream_sink((const uint8_t *)p, len, NULL);
}

static void op_get_evidence(uint32_t rid, cJSON *args)
{
    if (s_stream.active) {
        send_error(rid, OP_GET_EVIDENCE, EC_BUSY);
        return;
    }
    if (jrn_health() == JRN_OFF) {
        send_error(rid, OP_GET_EVIDENCE, EC_METADATA_UNAVAILABLE);
        return;
    }
    char begin[192];
    bool v2 = args &&
              cJSON_IsTrue(cJSON_GetObjectItem(args, "v2"));
    snprintf(begin, sizeof(begin),
        "{\"stream_type\":\"evidence\",\"journal_seq\":\"%lu\","
        "\"oldest_seq\":\"%lu\",\"truncated\":%s,\"wire\":%d}",
        (unsigned long)jrn_seq(), (unsigned long)jrn_oldest_seq(),
        jrn_truncated() ? "true" : "false", v2 ? 2 : 1);
    s_stream.cancelled = false;
    s_stream.http_only = false;
    s_stream.http_first_form = 0;
    s_stream.request_id = rid;
    s_stream.sent = s_stream.raw_bytes = 0;
    s_stream.limit = 0;
    s_stream.stall_ms = s_stream.retry_ms = 0;
    s_pend_len = 0;
    s_seq = 0;
    s_frames_sent = 0;
    s_stream.is_evidence = true;
    s_stream.is_test = false;
    s_stream.test_bytes = 0;
    s_stream.v2 = v2;
    s_stream.ev_gaps = 0;
    s_stream.src_clen = -1;
    s_stream.hdr_cap = NULL;
    s_stream.hdr_got = 0;
    s_stream.day[0] = '\0';
    s_stream.active = true;
    send_ok(rid, "STREAM_BEGIN", begin);
    xTaskNotifyGive(s_ble_task);
}

/* ---------------- STREAM_TEST (update7 §10.7) ----------------
 * Synthetic bulk source: generates `bytes` patterned data through the
 * same sink/codec/credit path as GET_FILE but touches no card and no
 * NVS — usable while therapy is active because nothing contends with
 * the EZShare poll. Measures the pure BLE wire path.
 *   args: {"bytes": <n up to 32 MiB>, "pattern": "ramp"|"rand",
 *          "v2": true}                                              */
static void op_stream_test(uint32_t rid, cJSON *args)
{
    if (s_stream.active) {
        send_error(rid, OP_STREAM_TEST, EC_BUSY);
        return;
    }
    uint64_t want = 0;
    const char *pat = "ramp";
    if (args) {
        cJSON *b = cJSON_GetObjectItem(args, "bytes");
        if (cJSON_IsNumber(b)) {
            if (!(b->valuedouble > 0 &&
                  b->valuedouble <= 32ULL * 1024 * 1024)) {
                send_error(rid, OP_STREAM_TEST, EC_BAD_REQUEST);
                return;
            }
            want = (uint64_t)b->valuedouble;
            if ((double)want != b->valuedouble) {
                send_error(rid, OP_STREAM_TEST, EC_BAD_REQUEST);
                return;
            }
        } else if (cJSON_IsString(b) && b->valuestring) {
            want = strtoull(b->valuestring, NULL, 10);
        }
        cJSON *p = cJSON_GetObjectItem(args, "pattern");
        if (cJSON_IsString(p) && p->valuestring) {
            pat = p->valuestring;
        }
    }
    if (!want || want > 32ULL * 1024 * 1024 ||
        (strcmp(pat, "ramp") && strcmp(pat, "rand"))) {
        send_error(rid, OP_STREAM_TEST, EC_BAD_REQUEST);
        return;
    }
    char begin[128];
    bool v2 = args && cJSON_IsTrue(cJSON_GetObjectItem(args, "v2"));
    snprintf(begin, sizeof(begin),
             "{\"stream_type\":\"test\",\"bytes\":\"%llu\",\"wire\":%d}",
             (unsigned long long)want, v2 ? 2 : 1);
    s_stream.cancelled = false;
    s_stream.http_only = false;
    s_stream.http_first_form = 0;
    s_stream.request_id = rid;
    s_stream.sent = s_stream.raw_bytes = 0;
    s_stream.limit = 0;
    s_stream.stall_ms = s_stream.retry_ms = 0;
    s_pend_len = 0;
    s_seq = 0;
    s_frames_sent = 0;
    s_stream.is_evidence = false;
    s_stream.is_test = true;
    s_stream.v2 = v2;
    s_stream.test_bytes = want;
    s_stream.test_rand = !strcmp(pat, "rand");
    s_stream.test_idx = 0;
    s_stream.ev_gaps = 0;
    s_stream.src_size = want;
    s_stream.src_clen = (int64_t)want;
    s_stream.hdr_cap = NULL;
    s_stream.hdr_got = 0;
    s_stream.day[0] = '\0';
    s_stream.active = true;
    send_ok(rid, "STREAM_BEGIN", begin);
    xTaskNotifyGive(s_ble_task);
}

/* BLE writer task: runs the download + post-checks + STREAM_END */
static void ble_stream_task(void *arg)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!s_stream.active) {
            continue;
        }

        /* wait for initial credit (ACK with window>0) */
        int64_t deadline = esp_timer_get_time() + 10LL * 1000 * 1000;
        while (stream_limit() == 0 && !s_stream.cancelled &&
               esp_timer_get_time() < deadline) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        if (stream_limit() == 0 || (s_stream.cancelled && !s_stream.http_only)) {
            ESP_LOGW("ble", "stream: no initial credit after 10s");
            send_error(s_stream.request_id, "STREAM_END",
                       s_stream.cancelled ? EC_ABORTED : EC_TIMEOUT);
            goto finish_fail;
        }
        ESP_LOGI("ble", "stream: start limit=%llu test=%d ev=%d v2=%d",
                 (unsigned long long)s_stream.limit,
                 s_stream.is_test, s_stream.is_evidence, s_stream.v2);

        s_stream.sha_us = 0;
        memset(&s_stream.fetch_obs, 0, sizeof(s_stream.fetch_obs));
        mbedtls_sha256_init(&s_stream.sha);
        if (mbedtls_sha256_starts(&s_stream.sha, 0) != 0) {
            mbedtls_sha256_free(&s_stream.sha);
            send_error(s_stream.request_id, "STREAM_END", EC_RESOURCE_LIMIT);
            goto finish_fail;
        }
        if (s_stream.v2) {
            stc_begin();             /* codec staging (PSRAM); raw
                                        passthrough if unavailable    */
        }
        bool transport_ok;
        if (s_stream.is_evidence) {
            /* journal replay — no card I/O, no post-checks (§10.2)   */
            transport_ok =
                jrn_walk(ev_cb, NULL, &s_stream.ev_gaps) == ESP_OK;
        } else if (s_stream.is_test) {
            /* synthetic bulk source: patterned data through the same
             * sink/codec/credit path; no card, no NVS (§10.7)       */
            static uint8_t tbuf[4096];
            uint32_t seed = 0x243F6A88u;
            transport_ok = true;
            while (s_stream.test_bytes && transport_ok) {
                size_t n = s_stream.test_bytes < sizeof(tbuf)
                           ? (size_t)s_stream.test_bytes : sizeof(tbuf);
                if (s_stream.test_rand) {
                    for (size_t i = 0; i + 4 <= n; i += 4) {
                        seed ^= seed << 13; seed ^= seed >> 17;
                        seed ^= seed << 5;
                        memcpy(tbuf + i, &seed, 4);
                    }
                    for (size_t i = n & ~(size_t)3; i < n; i++) {
                        tbuf[i] = (uint8_t)(seed >> (i & 3) * 8);
                    }
                } else {
                    /* EDF-like: 16-bit samples, slow ramp + 2 noise
                     * bits — compresses ~2-3x like BRP waveforms     */
                    uint16_t *w = (uint16_t *)tbuf;
                    for (size_t i = 0; i + 2 <= n; i += 2) {
                        seed ^= seed << 13; seed ^= seed >> 17;
                        seed ^= seed << 5;
                        w[i / 2] = (uint16_t)((s_stream.test_idx >> 4) +
                                              (seed & 3));
                        s_stream.test_idx++;
                    }
                    if (n & 1) {
                        tbuf[n - 1] = (uint8_t)seed;
                    }
                }
                transport_ok = stream_sink(tbuf, n, NULL);
                s_stream.test_bytes -= n;
            }
        } else {
            ezw_obs_t obs;
            if (s_stream.http_only) {
                vTaskDelay(pdMS_TO_TICKS(1000));
            }
            ESP_LOGI("ble", "GET_FILE: fetch start limit=%llu",
                     (unsigned long long)s_stream.limit);
            esp_err_t err =
                ezs_download(s_stream.canon_dir, s_stream.name,
                             s_stream.dl_name, s_stream.src_size,
                             s_stream.src_unit_shift, s_stream.http_first_form,
                             stream_sink, &obs, &obs);
            s_stream.fetch_obs = obs;
            s_stream.src_clen = obs.content_length;
            transport_ok = err == ESP_OK;
            ESP_LOGI("ble", "GET_FILE: fetch done err=%d body=%llu "
                     "status=%d clen=%lld", (int)err,
                     (unsigned long long)obs.body_bytes,
                     obs.http_status, (long long)obs.content_length);
        }
        /* flush the codec's trailing partial block and the residue
         * frame so the wire carries every byte the sink accepted     */
        if (s_stream.v2 && transport_ok &&
            (!stc_flush(wire_emit, NULL) || !wire_flush())) {
            transport_ok = false;
        }
        if (s_stream.v2) {
            stc_end();
        } else if (transport_ok &&
                   (s_stream.src_clen < 0 || !s_stream.raw_bytes)) {
            uint8_t frame[sizeof(blep_hdr_t)];
            uint16_t fl = blep_build_frame(frame, sizeof(frame),
                s_stream.is_evidence ? BLEP_EVIDENCE_BYTES : BLEP_FILE_BYTES,
                s_stream.request_id, s_stream.sent, NULL, 0,
                s_stream.sent == 0, true);
            transport_ok = wire_tx(frame, fl, 0);
        }
        uint8_t hash[32] = {0};
        char hex[65];
        if (transport_ok) {
            transport_ok = mbedtls_sha256_finish(&s_stream.sha, hash) == 0;
        }
        mbedtls_sha256_free(&s_stream.sha);
        for (int i = 0; i < 32; i++) sprintf(hex + 2 * i, "%02x", hash[i]);
        hex[64] = '\0';
        if (s_stream.http_only) {
            ESP_LOGI("ble", "HTTP_TEST ok=%d connected=%d form=%u raw=%llu sha=%s "
                     "header_us=%lld read_us=%lld sink_us=%lld sha_us=%lld",
                     transport_ok, ble_svc_connected(),
                     (unsigned)s_stream.fetch_obs.download_form,
                     (unsigned long long)s_stream.raw_bytes, hex,
                     (long long)s_stream.fetch_obs.header_us,
                     (long long)s_stream.fetch_obs.read_us,
                     (long long)s_stream.fetch_obs.sink_us,
                     (long long)s_stream.sha_us);
        }

        if (s_stream.is_test || s_stream.is_evidence) {
            char end[512];
            snprintf(end, sizeof(end),
                "{\"ok\":%s,\"actual_bytes\":\"%llu\","
                "\"encoded_bytes\":\"%llu\",\"sha256\":\"%s\","
                "\"gaps\":%lu,\"truncated\":%s,"
                "\"stall_ms\":%lu,\"retry_ms\":%lu,\"encode_ms\":%lu,"
                "\"frames\":%lu,"
                "\"blocks\":{\"raw\":%lu,\"def\":%lu,\"d16\":%lu},"
                "\"completion_allowed\":%s,\"error\":\"%s\"}",
                transport_ok ? "true" : "false",
                (unsigned long long)s_stream.raw_bytes,
                (unsigned long long)s_stream.sent, hex,
                (unsigned long)s_stream.ev_gaps,
                jrn_truncated() ? "true" : "false",
                (unsigned long)s_stream.stall_ms,
                (unsigned long)s_stream.retry_ms,
                (unsigned long)(s_stream.v2 ? stc_encode_ms() : 0),
                (unsigned long)s_frames_sent,
                (unsigned long)(s_stream.v2 ? stc_raw_blocks() : 0),
                (unsigned long)(s_stream.v2 ? stc_def_blocks() : 0),
                (unsigned long)(s_stream.v2 ? stc_d16_blocks() : 0),
                transport_ok ? "true" : "false",
                transport_ok ? "ok" : "journal_error");
            uint32_t end_rid = s_stream.request_id;
            /* Release the gate before STREAM_END goes out: the send
             * retries plus the duplicate at +300 ms would otherwise hold
             * the client's next GET_FILE in a BUSY window — and any
             * stream admitted inside that window must not see our
             * flags cleared under it. */
            s_stream.is_evidence = false;
            s_stream.is_test = false;
            s_stream.active = false;
            send_stream_end(end_rid, "STREAM_END", end);
            continue;
        }

        /* post-check: therapy + source tuple refresh (§12.1 step 6-7) */
        bool completion = false;
        bool post_verified = false;
        char reason[40] = "ok";
        if (transport_ok && s_stream.day[0]) {
            /* refresh the source folder, woken by its completion
             * callback — the old fixed 2.5 s settle added ~4 min to a
             * month-scale batch                                       */
            s_scan_done = false;
            s_scan_ok = false;
            uint32_t scan_epoch = ++s_scan_epoch;
            sched_job_t j = { .kind = JOB_DAY, .prio = 0,
                              .deadline_us = esp_timer_get_time() +
                                            5LL * 1000 * 1000,
                              .required = true,
                              .done = scan_done_cb,
                              .ctx = (void *)(uintptr_t)scan_epoch };
            strncpy(j.dir, s_stream.day, CAT_DAY_STR);
            bool submitted = sched_submit(&j) == ESP_OK;
            /* bounded wait: proceed on timeout and let the tuple
             * check judge whatever the catalog holds                */
            int64_t dl = esp_timer_get_time() + 10LL * 1000 * 1000;
            while (submitted && !s_scan_done && !s_stream.cancelled &&
                   esp_timer_get_time() < dl) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            post_verified = submitted && s_scan_done && s_scan_ok;
        }
        if (transport_ok && !s_stream.cancelled) {
            const therapy_status_t *t = therapy_status();
            if (s_stream.day[0] && !post_verified) {
                strncpy(reason, "source_unverified", sizeof(reason));
            } else if (t->state == THERAPY_IN) {
                strncpy(reason, "therapy_active", sizeof(reason));
            } else if (t->state != THERAPY_OUT || t->therapy_stale ||
                       !t->transfer_allowed) {
                strncpy(reason, "therapy_unknown", sizeof(reason));
            } else if (s_stream.day[0]) {
                cat_file_t after;
                if (!cat_find_file(s_stream.day, s_stream.name, &after) ||
                    after.size != s_stream.src_size ||
                    after.size_unit_shift != s_stream.src_unit_shift ||
                    after.has_timestamp != s_stream.has_src_stamp ||
                    (s_stream.has_src_stamp &&
                     strcmp(after.timestamp_raw,
                            s_stream.src_stamp))) {
                    /* tuple moved under us — size *or* stamp (U3)  */
                    strncpy(reason, "source_changed", sizeof(reason));
                } else {
                    completion = true;
                }
            } else {
                /* outside-DATALOG: re-list live                      */
                ezs_entry_t *ents =
                    malloc(EZS_ENTRIES_MAX * sizeof(ezs_entry_t));
                int n = 0; ezw_obs_t o2;
                bool ok2 = ents &&
                    ezs_list_dir(s_stream.canon_dir, ents, &n, &o2) ==
                        ESP_OK;
                bool match = false;
                if (ok2) {
                    for (int i = 0; i < n; i++) {
                        if (!ents[i].is_dir &&
                            !strcmp(ents[i].name, s_stream.name) &&
                            ents[i].size == s_stream.src_size &&
                            ents[i].size_unit_shift == s_stream.src_unit_shift &&
                            ents[i].has_timestamp == s_stream.has_src_stamp &&
                            (!s_stream.has_src_stamp ||
                             !strcmp(ents[i].timestamp_raw,
                                     s_stream.src_stamp))) {
                            match = true;
                        }
                    }
                }
                free(ents);
                post_verified = ok2;
                completion = match;
                if (!match) strncpy(reason, "source_unverified",
                                    sizeof(reason));
            }
        } else {
            strncpy(reason, s_stream.cancelled ? "aborted" : "http_error",
                    sizeof(reason));
        }

        if (s_stream.http_only) {
            completion = false;
            copy_bounded(reason, sizeof(reason), "http_test_only");
        }
        /* opportunistic EDF-header diagnostic — parse the captured
         * prefix; never gates completion (U2)                        */
        if (s_stream.hdr_cap) {
            edf_hdr_t h;
            if (edf_hdr_parse(s_stream.hdr_cap, s_stream.hdr_got, &h)) {
                drift_session_t *ls = drift_last();
                if (ls && s_stream.day[0] &&
                    !strcmp(ls->day, s_stream.day)) {
                    drift_sess_header(ls, h.header_bytes, h.record_bytes,
                                      h.record_duration_s,
                                      h.start_local_s);
                    if (h.record_bytes &&
                        s_stream.raw_bytes > h.header_bytes) {
                        ls->complete_records =
                            (int64_t)((s_stream.raw_bytes - h.header_bytes) /
                                      h.record_bytes);
                    }
                }
            }
            free(s_stream.hdr_cap);
            s_stream.hdr_cap = NULL;
        }

        uint32_t end_rid = s_stream.request_id;
        uint64_t done_raw = s_stream.raw_bytes;
        uint64_t done_sent = s_stream.sent;
        unsigned long done_stall = s_stream.stall_ms;
        unsigned long done_retry = s_stream.retry_ms;
        bool done_v2 = s_stream.v2;
        {
            char end[1024];
            snprintf(end, sizeof(end),
                "{\"ok\":%s,\"actual_bytes\":\"%llu\","
                "\"encoded_bytes\":\"%llu\",\"listed_size\":\"%llu\","
                "\"content_length\":\"%lld\","
                "\"sha256\":\"%s\","
                "\"source_unchanged\":%s,"
                "\"therapy_status\":%d,\"monitoring_checked\":%s,"
                "\"stall_ms\":%lu,\"retry_ms\":%lu,\"encode_ms\":%lu,"
                "\"sha_us\":%lld,\"http_header_us\":%lld,"
                "\"http_read_us\":%lld,\"http_sink_us\":%lld,"
                "\"http_reads\":%lu,\"http_form\":%u,"
                "\"frames\":%lu,"
                "\"blocks\":{\"raw\":%lu,\"def\":%lu,\"d16\":%lu},"
                "\"completion_allowed\":%s,\"error\":\"%s\"}",
                transport_ok ? "true" : "false",
                (unsigned long long)s_stream.raw_bytes,
                (unsigned long long)s_stream.sent,
                (unsigned long long)s_stream.src_size,
                (long long)s_stream.src_clen, hex,
                completion ? "true" : "false",
                (int)therapy_status()->state,
                post_verified ? "true" : "false",
                (unsigned long)s_stream.stall_ms,
                (unsigned long)s_stream.retry_ms,
                (unsigned long)(s_stream.v2 ? stc_encode_ms() : 0),
                (long long)s_stream.sha_us,
                (long long)s_stream.fetch_obs.header_us,
                (long long)s_stream.fetch_obs.read_us,
                (long long)s_stream.fetch_obs.sink_us,
                (unsigned long)s_stream.fetch_obs.read_calls,
                (unsigned)s_stream.fetch_obs.download_form,
                (unsigned long)s_frames_sent,
                (unsigned long)(s_stream.v2 ? stc_raw_blocks() : 0),
                (unsigned long)(s_stream.v2 ? stc_def_blocks() : 0),
                (unsigned long)(s_stream.v2 ? stc_d16_blocks() : 0),
                completion ? "true" : "false", reason);
            /* Release the gate before STREAM_END goes out: the send
             * retries plus the duplicate at +300 ms would otherwise hold
             * the client's next GET_FILE in a BUSY window. */
            s_stream.active = false;
            send_stream_end(end_rid, "STREAM_END", end);
        }
        ESP_LOGI("ble", "stream done raw=%llu wire=%llu stack_hwm=%u "
                 "stall_ms=%lu retry_ms=%lu enc_ms=%lu "
                 "blk r%lu/d%lu/d16%lu",
                 (unsigned long long)done_raw,
                 (unsigned long long)done_sent,
                 (unsigned)uxTaskGetStackHighWaterMark(NULL),
                 done_stall, done_retry,
                 (unsigned long)(done_v2 ? stc_encode_ms() : 0),
                 (unsigned long)(done_v2 ? stc_raw_blocks() : 0),
                 (unsigned long)(done_v2 ? stc_def_blocks() : 0),
                 (unsigned long)(done_v2 ? stc_d16_blocks() : 0));
        continue;

finish_fail:
        free(s_stream.hdr_cap);
        s_stream.hdr_cap = NULL;
        s_stream.active = false;
    }
}

/* called when BLE link drops — abort in-flight stream */
void ble_svc_stream_abort(uint32_t request_id, const char *why)
{
    if (s_stream.active) {
        s_stream.cancelled = true;
    }
}

/* LCD status: percent of the current transfer, -1 when idle. The
 * denominator is the exact Content-Length once known, else the
 * listing-derived size — good enough for an activity indicator. */
int ble_svc_stream_percent(void)
{
    if (!atomic_load(&s_stream.active)) {
        return -1;
    }
    uint64_t total = s_stream.src_clen > 0
        ? (uint64_t)s_stream.src_clen : s_stream.src_size;
    if (total == 0) {
        return 0;
    }
    uint64_t sent = s_stream.sent;
    if (sent >= total) {
        return 100;
    }
    return (int)(sent * 100 / total);
}

/* ---------------- time sync (§8.1 / §10.4) ---------------- */

static void on_time_request(uint32_t rid, const uint8_t *pl, uint16_t n)
{
    if (n < 16) return;
    uint64_t t1; uint32_t unc, epoch;
    memcpy(&t1, pl, 8);
    memcpy(&unc, pl + 8, 4);
    memcpy(&epoch, pl + 12, 4);
    if (n >= 20) {
        int32_t tz_off_s;
        memcpy(&tz_off_s, pl + 16, 4);
        extern volatile bool ble_tz_updated_flag;
        if (drift_host_tz_note(tz_off_s)) {
            ESP_LOGI("ble", "host local tz updated: %+ld s", (long)tz_off_s);
            ble_tz_updated_flag = true;
        }
    }
    int64_t m2 = esp_timer_get_time();   /* complete-request receipt  */
#if !defined(CONFIG_HEAP_POISONING_DISABLED)
    ESP_LOGI("ble", "heap_ck time_req pre-begin: %s",
             heap_caps_check_integrity_all(false) ? "OK" : "CORRUPT");
#endif
    if (drift_time_begin(rid, t1, unc, epoch, m2) != ESP_OK) {
        send_error(rid, "TIME_REQUEST", EC_BAD_REQUEST);
        return;
    }
    /* §10.4: t1:u64, m2:u64, m3:u64, echoed epoch:u32 = 28 bytes.
     * The epoch must follow m3 — writing it at offset 20 (as if the
     * reply were 24 bytes) overwrites m3's high dword and destroys
     * the RTT computation on the peer.                              */
    uint8_t buf[28];
    memcpy(buf, &t1, 8);
    memcpy(buf + 8, &m2, 8);
    int64_t m3 = esp_timer_get_time();   /* just before first fragment */
    memcpy(buf + 16, &m3, 8);
    memcpy(buf + 24, &epoch, 4);
    drift_time_reply_tsp(rid, m3);
    uint8_t frame[64];
    uint16_t fl = blep_build_frame(frame, sizeof(frame),
                                   BLEP_TIME_REPLY, rid, 0,
                                   buf, sizeof(buf), true, true);
#if !defined(CONFIG_HEAP_POISONING_DISABLED)
    ESP_LOGI("ble", "heap_ck time_req pre-indicate: %s",
             heap_caps_check_integrity_all(false) ? "OK" : "CORRUPT");
#endif
    ble_svc_control_indicate(frame, fl);
#if !defined(CONFIG_HEAP_POISONING_DISABLED)
    ESP_LOGI("ble", "heap_ck time_req done: %s",
             heap_caps_check_integrity_all(false) ? "OK" : "CORRUPT");
#endif
}

static void on_time_commit(uint32_t rid, const uint8_t *pl, uint16_t n)
{
    if (n < 20) return;
    uint64_t t1, t4; uint32_t ep;
    memcpy(&t1, pl, 8);
    memcpy(&t4, pl + 8, 8);
    memcpy(&ep, pl + 16, 4);
    (void)t1; (void)ep;   /* drift layer validates exact correlation  */
    uint32_t unc = 0;
    anchor_result_t r = drift_time_commit(rid, t4,
                                          esp_timer_get_time(), &unc);
    static const char *why[] = {
        "ok", "rtt", "uncertainty", "stale", "new_epoch",
        "discontinuity", "bad",
    };
    bool ok = r == ANCHOR_OK || r == ANCHOR_EPOCH;
    char inner[192];
    snprintf(inner, sizeof(inner),
             "{\"accepted\":%s,\"reason\":\"%s\","
             "\"uncertainty_us\":%lu,\"anchors\":%d}",
             ok ? "true" : "false", why[r],
             (unsigned long)unc, drift_anchor_count());
    /* evidence: anchors are the drift record's backbone (§9)          */
    if (ok) {
        char rec[192];
        snprintf(rec, sizeof(rec),
                 "\"u_us\":%lu,\"n\":%d",
                 (unsigned long)unc, drift_anchor_count());
        jrn_put("anchor", rec);
    } else {
        char rec[96];
        snprintf(rec, sizeof(rec), "\"rej\":\"%s\"", why[r]);
        jrn_put("anchor", rec);
    }
    send_ok(rid, "TIME_COMMIT", inner);
}

/* ---------------- GET_DRIFT ----------------
 * U10: takes no file arguments. Returns an envelope with the live (or
 * last closed) session estimate plus the persisted source of truth.
 * Approximate estimates are reported as their true interval; only an
 * accurate-tier value ever appears in source_of_truth — and when no
 * accurate value exists the field is an explicit null, never a guess. */

static void op_get_drift(uint32_t rid, cJSON *args)
{
    /* A day-specific query is only answered when the live/last session
     * actually belongs to that day.  Without per-session history the
     * bridge must return unavailable rather than apply a global record
     * to an unrelated day. */
    cJSON *dv = args ? cJSON_GetObjectItem(args, "day") : NULL;
    if (dv) {
        if (!cJSON_IsString(dv) || !ezs_is_valid_day(dv->valuestring)) {
            send_error(rid, OP_GET_DRIFT, EC_BAD_REQUEST);
            return;
        }
        drift_session_t *ls = drift_last();
        if (!ls || !ls->day[0] || strcmp(ls->day, dv->valuestring) != 0) {
            send_error(rid, OP_GET_DRIFT, EC_METADATA_UNAVAILABLE);
            return;
        }
    }
    /* Legacy readers get the qualified-only source_of_truth. A new
     * reader must explicitly ask for the best-available view before a
     * provisional persisted record is exposed to it.                 */
    bool best_req = false;
    if (args) {
        cJSON *b = cJSON_GetObjectItem(args, "best_available");
        cJSON *p = cJSON_GetObjectItem(args, "include_provisional");
        best_req = cJSON_IsTrue(b) || cJSON_IsTrue(p);
    }
    const size_t dcap = 8192;
    char *buf = malloc(dcap);
    if (!buf) {
        send_error(rid, OP_GET_DRIFT, EC_RESOURCE_LIMIT);
        return;
    }
    /* Checked serializer: every append is bounded, a truncated field
     * pins o at the cap, and an overlong payload is an explicit error
     * rather than a clipped document (update3 §11/update4 §7).      */
    size_t o = 0;
#define DAPP(...)                                                     \
    do {                                                              \
        if (o < dcap) {                                               \
            int w_ = snprintf(buf + o, dcap - o, __VA_ARGS__);        \
            if (w_ >= 0 && (size_t)w_ < dcap - o) o += (size_t)w_;    \
            else o = dcap;                                            \
        }                                                             \
    } while (0)
#define DJSON(fn, arg)                                                \
    do {                                                              \
        int jn_ = fn((arg), buf + (o < dcap ? o : dcap - 1),          \
                     dcap - (o < dcap ? o : dcap - 1));               \
        if (jn_ < 0 || o + (size_t)jn_ >= dcap) o = dcap;             \
        else o += (size_t)jn_;                                        \
    } while (0)
    int64_t now_us = esp_timer_get_time();
    DAPP("{\"schema\":5,\"estimate\":");
    drift_record_t rec;
    if (o < dcap && drift_pub_get(&rec)) {
        DJSON(drift_estimate_json, &rec);
    } else {
        DAPP("null");
    }
    /* update6 §11: current-session vs previous-session fallback       */
    drift_sel_t sel;
    bool have_sel = o < dcap && drift_select(now_us, &sel);
    /* source_of_truth is ONLY a fresh live qualified candidate — a
     * persisted record can never appear here.                        */
    DAPP(",\"source_of_truth\":");
    if (have_sel && sel.valid && sel.origin == DRIFT_SEL_CURRENT &&
        sel.quality == DRIFT_Q_QUALIFIED &&
        sel.half_ms <= DRIFT_SAVE_GOOD_MS) {
        DJSON(drift_sel_json, &sel);
    } else {
        DAPP("null");
    }
    /* Persisted SOT slots are historical diagnostics — they are not
     * used for current-time correction anymore (update6 §11.1).      */
    DAPP(",\"qualified_source_of_truth\":");
    drift_sot_t sot;
    if (o < dcap && drift_sot_slot_view(DRIFT_SOT_QUALIFIED, &sot)) {
        DAPP("{\"historical\":true,\"applicable\":false,\"record\":");
        DJSON(drift_sot_json, &sot);
        DAPP("}");
    } else {
        DAPP("null");
    }
    DAPP(",\"provisional_source_of_truth\":");
    if (o < dcap && drift_sot_slot_view(DRIFT_SOT_PROVISIONAL, &sot)) {
        DAPP("{\"historical\":true,\"applicable\":false,\"record\":");
        DJSON(drift_sot_json, &sot);
        DAPP("}");
    } else {
        DAPP("null");
    }
    DAPP(",\"completed_session_fallback\":");
    if (o < dcap) {
        int fn_ = drift_fallback_json(buf + o, dcap - o, now_us);
        if (fn_ < 0 || o + (size_t)fn_ >= dcap) o = dcap;
        else o += (size_t)fn_;
    }
    DAPP(",\"best_available_opt_in_required\":true,"
         "\"best_available_offset\":");
    bool have_best = o < dcap && best_req && have_sel && sel.valid;
    if (have_best) {
        DJSON(drift_sel_json, &sel);
    } else {
        DAPP("null");
    }
    DAPP(",\"best_available_reason\":\"%s\"",
         !best_req ? "client_opt_in_required" :
         have_sel ? sel.reason : "no_usable_correction");
    if (o >= dcap - 1) {
        send_error(rid, OP_GET_DRIFT, EC_RESOURCE_LIMIT);
        free(buf);
        return;
    }
    snprintf(buf + o, dcap - o, "}");
    send_ok(rid, OP_GET_DRIFT, buf);
    free(buf);
#undef DAPP
#undef DJSON
}

/* ---------------- provisioning ops (§4 over BLE, no AP needed) --------
 * The SomnoTrace portal drives these right after pairing so the card can
 * be configured in the same flow — the setup AP remains as the physical
 * fallback. Authorization is the same gate every op rides (bonded peer),
 * which is strictly stronger than the open-AP portal's CSRF model.      */

/* app_main watches this like portal_saved_flag but outside AP mode: on a
 * BLE-sourced SET_CONFIG it reloads settings and re-enters STA.        */
extern volatile bool ble_cfg_saved_flag;
extern volatile bool ble_tz_updated_flag;

static void op_get_config(uint32_t rid, cJSON *args)
{
    (void)args;
    sp_settings_t s;
    settings_load(&s);
    char inner[448];
    snprintf(inner, sizeof(inner),
             "{\"ezshare_ssid\":\"%s\",\"password_set\":%s,"
             "\"allow_open_wifi\":%s,\"bssid_lock\":%s,"
             "\"as10_tz\":\"%s\",\"timezone_confirmed\":%s,"
             "\"mtime_local\":%s,\"schema\":%u,"
             "\"lcd_brightness\":%u,\"security\":\"%s\"}",
             s.magic_valid ? s.ezshare_ssid : "",
             (s.magic_valid && s.ezshare_password[0]) ? "true" : "false",
             s.allow_open_wifi ? "true" : "false",
             s.bssid_lock ? "true" : "false",
             s.magic_valid ? s.as10_tz : "UTC0",
             s.timezone_confirmed ? "true" : "false",
             s.mtime_local ? "true" : "false",
             (unsigned)s.loaded_schema,
             s.lcd_brightness, settings_security_label());
    send_ok(rid, OP_GET_CONFIG, inner);
}

static void op_set_config(uint32_t rid, cJSON *args)
{
    if (!args) {
        send_error(rid, OP_SET_CONFIG, EC_BAD_REQUEST);
        return;
    }
    sp_settings_t s;
    settings_load(&s);                  /* keep unchanged fields      */
    s.schema = SP_SETTINGS_SCHEMA;
    s.magic_valid = 1;
    cJSON *v;
    if ((v = cJSON_GetObjectItem(args, "ezshare_ssid")) &&
        cJSON_IsString(v)) {
        snprintf(s.ezshare_ssid, sizeof(s.ezshare_ssid), "%s",
                 v->valuestring);
    }
    if ((v = cJSON_GetObjectItem(args, "ezshare_password")) &&
        cJSON_IsString(v)) {
        snprintf(s.ezshare_password, sizeof(s.ezshare_password), "%s",
                 v->valuestring);      /* omitted -> keep old         */
    }
    if (cJSON_IsTrue(cJSON_GetObjectItem(args, "clear_password"))) {
        s.ezshare_password[0] = '\0';
    }
    if ((v = cJSON_GetObjectItem(args, "allow_open_wifi"))) {
        s.allow_open_wifi = cJSON_IsTrue(v);
    }
    if ((v = cJSON_GetObjectItem(args, "as10_tz")) &&
        cJSON_IsString(v)) {
        snprintf(s.as10_tz, sizeof(s.as10_tz), "%s", v->valuestring);
    }
    if ((v = cJSON_GetObjectItem(args, "timezone_confirmed"))) {
        s.timezone_confirmed = cJSON_IsTrue(v);
    }
    if ((v = cJSON_GetObjectItem(args, "mtime_local"))) {
        s.mtime_local = cJSON_IsTrue(v) ? 1 : 0;
    }
    if ((v = cJSON_GetObjectItem(args, "lcd_brightness")) &&
        cJSON_IsNumber(v)) {
        s.lcd_brightness = (uint8_t)v->valueint;
    }
    esp_err_t err = settings_save(&s);
    if (err == ESP_ERR_NOT_SUPPORTED) {
        send_error(rid, OP_SET_CONFIG, EC_SECURITY_NOT_PROVISIONED);
        return;
    }
    if (err != ESP_OK) {
        send_error(rid, OP_SET_CONFIG, EC_BAD_REQUEST);
        return;
    }
    /* A new card invalidates the persisted drift SOT the same way the
     * AP portal path does (U6).                                       */
    drift_sot_invalidate();
    jrn_put("config", "\"e\":\"settings_saved_ble\"");
    ble_cfg_saved_flag = true;          /* app loop re-enters STA      */
    send_ok(rid, OP_SET_CONFIG, "{\"saved\":true}");
}

/* Scan + probe are multi-second jobs — off the NimBLE host task (which
 * also has to service indications). send_ok/send_error are queue-backed,
 * so the worker may reply directly.                                   */
typedef struct {
    uint32_t rid;
    char     op[20];
    bool     try_default;
    char     ssid[33];
    char     path[96];
    long     range_from;
    char     new_pass[64];
    char     admin_pass[17];
} prov_job_t;

static void prov_worker(void *p)
{
    prov_job_t *j = p;

    if (!strcmp(j->op, OP_CARD_GET)) {
        /* Temporary diagnostic: raw GET of a card path while joined —
         * used to capture the undocumented admin form endpoints.      */
        ezw_obs_t obs;
        char *body = malloc(6144);
        if (!body) {
            send_error(j->rid, j->op, EC_RESOURCE_LIMIT);
        } else {
            int status = 0;
            esp_err_t r = ezs_get_raw_range(j->path[0] ? j->path : "/",
                                            j->range_from,
                                            body, 6144, &status, &obs);
            if (r != ESP_OK) {
                send_error(j->rid, j->op, EC_HTTP_ERROR);
            } else {
                char *inner = malloc(7000);
                if (!inner) {
                    send_error(j->rid, j->op, EC_RESOURCE_LIMIT);
                } else {
                    size_t o = (size_t)snprintf(inner, 7000,
                                        "{\"status\":%d,\"body\":\"",
                                        status);
                    json_append_escaped(inner, 7000, &o, body);
                    snprintf(inner + o, 7000 - o, "\"}");
                    send_ok(j->rid, j->op, inner);
                    free(inner);
                }
            }
            free(body);
        }
    } else if (!strcmp(j->op, OP_EZSHARE_ADMIN)) {
        /* Change the card's own Wi-Fi password through its admin form,
         * then adopt the new password locally and rejoin. The bridge
         * must already be joined (the caller just saved+tested creds). */
        sp_settings_t s;
        size_t pl = strlen(j->new_pass);
        if (pl < 8 || pl > 63 ||
            settings_load(&s) != ESP_OK || !s.magic_valid) {
            send_error(j->rid, j->op, EC_BAD_REQUEST);
        } else {
            ESP_LOGI("ble", "EZSHARE_ADMIN: admin flow starting");
            ezs_admin_err_t ar = ezs_admin_change_wifi_pass(
                j->admin_pass[0] ? j->admin_pass : "admin",
                s.ezshare_ssid, j->new_pass);
            ESP_LOGI("ble", "EZSHARE_ADMIN: admin flow -> %d", (int)ar);
            if (ar != EZS_ADMIN_OK) {
                send_error(j->rid, j->op,
                           ar == EZS_ADMIN_BUSY ? "ADMIN_BUSY" :
                           ar == EZS_ADMIN_AUTH ? "AUTH_FAILED" :
                           ar == EZS_ADMIN_ARG  ? "NOT_JOINED" :
                                                  EC_HTTP_ERROR);
            } else {
                /* The card is rebooting its AP; persist the new
                 * password so the app loop rejoins with it, then wait
                 * for STA to come back.                            */
                snprintf(s.ezshare_password, sizeof(s.ezshare_password),
                         "%s", j->new_pass);
                bool saved = settings_save(&s) == ESP_OK;
                if (saved) {
                    jrn_put("config", "\"e\":\"card_pass_changed\"");
                    ble_cfg_saved_flag = true;
                }
                /* The card reboots its AP (~10-15 s). A true rejoin is
                 * drop -> connect, not "still connected from before". */
                vTaskDelay(pdMS_TO_TICKS(3000));   /* AP reboot gap   */
                bool dropped = false, rejoined = false;
                const int64_t end =
                    esp_timer_get_time() + 18LL * 1000 * 1000;
                while (esp_timer_get_time() < end) {
                    bool c = netw_status()->sta_connected;
                    if (!c) {
                        dropped = true;
                    } else if (dropped) {
                        rejoined = true;
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(400));
                }
                ESP_LOGI("ble", "EZSHARE_ADMIN: dropped=%d rejoined=%d",
                         dropped, rejoined);
                char inner[128];
                snprintf(inner, sizeof(inner),
                         "{\"changed\":true,\"saved\":%s,\"rejoined\":%s}",
                         saved ? "true" : "false",
                         rejoined ? "true" : "false");
                send_ok(j->rid, j->op, inner);
            }
        }
    } else if (!strcmp(j->op, OP_WIFI_SCAN)) {
        netw_ap_t aps[12];
        int n = netw_scan_anywhere(aps, 12);
        if (n < 0) {
            send_error(j->rid, j->op, EC_RESOURCE_LIMIT);
        } else {
            char *buf = malloc(1400);
            if (!buf) {
                send_error(j->rid, j->op, EC_RESOURCE_LIMIT);
            } else {
                size_t o = (size_t)snprintf(buf, 1400, "{\"aps\":[");
                for (int i = 0; i < n && o + 96 < 1400; i++) {
                    o += (size_t)snprintf(buf + o, 1400 - o,
                                          "%s{\"ssid\":\"", i ? "," : "");
                    json_append_escaped(buf, 1400, &o, aps[i].ssid);
                    o += (size_t)snprintf(buf + o, 1400 - o,
                                          "\",\"rssi\":%d,\"open\":%s}",
                                          aps[i].rssi,
                                          aps[i].open ? "true" : "false");
                }
                snprintf(buf + o, 1400 - o, "]}");
                send_ok(j->rid, j->op, buf);
                free(buf);
            }
        }
    } else {                            /* OP_EZSHARE_CHECK */
        /* Detect an insecure EZShare: the factory card name is
         * "ez Share" — open AP is directly insecure; a secured one is
         * probed with the factory default password ("88888888") when
         * requested, since joining is the only way to know it works.  */
        const char *target = j->ssid[0] ? j->ssid : "ez Share";
        netw_ap_t aps[16];
        int n = netw_scan_anywhere(aps, 16);
        if (n < 0) {
            /* a failed scan is not "card absent" — say so, or the
             * portal reports a phantom invisible card */
            send_error(j->rid, j->op, EC_RESOURCE_LIMIT);
            free(j);
            vTaskDelete(NULL);
            return;
        }
        const netw_ap_t *hit = NULL;
        for (int i = 0; i < n; i++) {
            if (!strcmp(aps[i].ssid, target)) {
                hit = &aps[i];
                break;
            }
        }
        /* Two independent questions:
         *  - is the card insecure (open, or the factory password works)?
         *  - do the credentials we just SAVED actually join it?
         * The second one is what the user needs after Save & Test —
         * without it a wrong saved password looks like success.       */
        bool joined_default = false;
        bool saved_ok = false, saved_known = false;
        sp_settings_t cfg;
        bool have_saved = settings_load(&cfg) == ESP_OK && cfg.magic_valid &&
                          cfg.ezshare_ssid[0];
        if (hit && !hit->open && have_saved && cfg.ezshare_password[0]) {
            bool ok = false;
            if (netw_probe_creds(cfg.ezshare_ssid, cfg.ezshare_password,
                                 8000, &ok) == ESP_OK) {
                saved_ok = ok;
                saved_known = true;
            }
        }
        if (hit && !hit->open && j->try_default) {
            bool is_default = have_saved &&
                              !strcmp(cfg.ezshare_password, "88888888");
            if (is_default && saved_known) {
                joined_default = saved_ok;   /* same credentials already */
            } else {
                bool ok = false;
                if (netw_probe_creds(target, "88888888", 8000, &ok)
                        == ESP_OK) {
                    joined_default = ok;
                }
            }
        }
        char inner[320];
        snprintf(inner, sizeof(inner),
                 "{\"found\":%s,\"ssid\":\"%.32s\",\"rssi\":%d,"
                 "\"open\":%s,\"default_pass_works\":%s,"
                 "\"saved_pass_works\":%s,\"insecure\":%s}",
                 hit ? "true" : "false",
                 hit ? hit->ssid : target,
                 hit ? hit->rssi : 0,
                 hit && hit->open ? "true" : "false",
                 joined_default ? "true" : "false",
                 saved_known ? (saved_ok ? "true" : "false") : "null",
                 (hit && hit->open) || joined_default ? "true" : "false");
        send_ok(j->rid, j->op, inner);
    }
    free(j);
    vTaskDelete(NULL);
}

static bool prov_op_start(uint32_t rid, const char *op, cJSON *args)
{
    prov_job_t *j = calloc(1, sizeof(*j));
    if (!j) {
        send_error(rid, op, EC_RESOURCE_LIMIT);
        return false;
    }
    j->rid = rid;
    snprintf(j->op, sizeof(j->op), "%s", op);
    if (args) {
        cJSON *v;
        if ((v = cJSON_GetObjectItem(args, "try_default"))) {
            j->try_default = cJSON_IsTrue(v);
        }
        if ((v = cJSON_GetObjectItem(args, "ssid")) && cJSON_IsString(v)) {
            snprintf(j->ssid, sizeof(j->ssid), "%s", v->valuestring);
        }
        if ((v = cJSON_GetObjectItem(args, "path")) && cJSON_IsString(v)) {
            snprintf(j->path, sizeof(j->path), "%s", v->valuestring);
        }
        if ((v = cJSON_GetObjectItem(args, "range_from")) &&
            cJSON_IsNumber(v)) {
            j->range_from = v->valueint;
        }
        if ((v = cJSON_GetObjectItem(args, "wifi_password")) &&
            cJSON_IsString(v)) {
            snprintf(j->new_pass, sizeof(j->new_pass), "%s",
                     v->valuestring);
        }
        if ((v = cJSON_GetObjectItem(args, "admin_password")) &&
            cJSON_IsString(v)) {
            snprintf(j->admin_pass, sizeof(j->admin_pass), "%s",
                     v->valuestring);
        }
    }
    /* Same core as ble_stream: Wi-Fi work must not compete with the
     * NimBLE host + controller on core 0.                             */
    if (xTaskCreatePinnedToCore(prov_worker, "prov_op", 6144, j, 7,
                                NULL, 1) != pdPASS) {
        free(j);
        send_error(rid, op, EC_RESOURCE_LIMIT);
        return false;
    }
    return true;
}

/* ---------------- write dispatch ---------------- */

int ble_ops_on_write(uint16_t conn, const uint8_t *data, uint16_t len)
{
#if !defined(CONFIG_HEAP_POISONING_DISABLED)
    ESP_LOGI("ble", "heap_ck on_write len=%u: %s", (unsigned)len,
             heap_caps_check_integrity_all(false) ? "OK" : "CORRUPT");
#endif
    if (len < sizeof(blep_hdr_t)) {
        return BLE_ATT_ERR_INVALID_PDU;
    }
    blep_hdr_t h;
    memcpy(&h, data, sizeof(h));
    if (h.version != 1 || h.request_id == 0 ||
        (h.flags & ~(BLEP_FLAG_START | BLEP_FLAG_END))) {
        return BLE_ATT_ERR_INVALID_PDU;
    }

    switch (h.kind) {
    case BLEP_JSON_REQUEST: {
        uint32_t rid;
        bool done = blep_reasm_feed(&s_reasm, data, len,
                                    esp_timer_get_time() / 1000, &rid);
        if (!done) {
            return 0;                 /* more fragments coming        */
        }
        atomic_store(&s_resp_id, rid);
        cJSON *j = cJSON_ParseWithLength((const char *)s_reasm.buf,
                                         s_reasm.len);
        if (!j) {
            send_error(rid, "?", EC_BAD_REQUEST);
            return 0;
        }
        cJSON *op = cJSON_GetObjectItem(j, "op");
        cJSON *args = cJSON_GetObjectItem(j, "args");
        const char *opn = cJSON_IsString(op) ? op->valuestring : "";
        if (!strcmp(opn, OP_GET_STATUS)) op_get_status(rid, args);
        else if (!strcmp(opn, OP_GET_CATALOG_STATUS))
            op_catalog_status(rid, args);
        else if (!strcmp(opn, OP_LIST_RECENT_DAYS))
            op_list_recent(rid, args);
        else if (!strcmp(opn, OP_LIST_DAY)) op_list_day(rid, args);
        else if (!strcmp(opn, OP_LIST_DIRECTORY)) op_list_dir(rid, args);
        else if (!strcmp(opn, OP_GET_FILE)) op_get_file(rid, args);
#if defined(SOMNOBRIDGE_HTTP_AUDIT)
        else if (!strcmp(opn, "HTTP_TEST")) {
            bool idle = !s_stream.active;
            op_get_file(rid, args);
            if (idle && s_stream.active && s_stream.request_id == rid) {
                s_stream.http_only = true;
                cJSON *form = cJSON_GetObjectItem(args, "form");
                s_stream.http_first_form = cJSON_IsNumber(form) &&
                    form->valueint == 1 ? 1 : 0;
                s_stream.v2 = false;
            }
        }
#endif
        else if (!strcmp(opn, OP_PREPARE_DAYS)) op_prepare_days(rid, args);
        else if (!strcmp(opn, OP_GET_DRIFT)) op_get_drift(rid, args);
        else if (!strcmp(opn, OP_GET_EVIDENCE)) op_get_evidence(rid, args);
        else if (!strcmp(opn, OP_STREAM_TEST)) op_stream_test(rid, args);
        else if (!strcmp(opn, OP_GET_CONFIG)) op_get_config(rid, args);
        else if (!strcmp(opn, OP_SET_CONFIG)) op_set_config(rid, args);
        else if (!strcmp(opn, OP_WIFI_SCAN) ||
                 !strcmp(opn, OP_EZSHARE_CHECK) ||
                 !strcmp(opn, OP_EZSHARE_ADMIN) ||
                 !strcmp(opn, OP_CARD_GET)) prov_op_start(rid, opn, args);
        else send_error(rid, "?", EC_UNSUPPORTED_OP);
        cJSON_Delete(j);
        return 0;
    }
    case BLEP_ACK: {
        const uint8_t *pl = data + sizeof(h);
        if (len >= sizeof(h) + 4 && s_stream.active &&
            h.request_id == s_stream.request_id) {
            /* right-edge credit (update7 §10.3): offset = contiguous
             * wire bytes received, payload = receiver window. The
             * sender may transmit while sent < offset + window.
             * Stale/replayed ACKs can only widen the edge, never
             * shrink it — so a max() update is race-free.            */
            uint32_t w;
            memcpy(&w, pl, 4);
            portENTER_CRITICAL(&s_stream_mux);
            if (h.offset <= s_stream.sent && w <= 65536 &&
                h.offset <= UINT64_MAX - w) {
                uint64_t edge = h.offset + (w > 11520 ? 11520 : w);
                if (edge > s_stream.limit) {
                    s_stream.limit = edge;
                }
            }
            portEXIT_CRITICAL(&s_stream_mux);
        }
        return 0;
    }
    case BLEP_ABORT:
        if (s_stream.active && h.request_id == s_stream.request_id) {
            s_stream.cancelled = true;
        }
        return 0;
    case BLEP_TIME_REQUEST:
        on_time_request(h.request_id, data + sizeof(h),
                        len - sizeof(h));
        return 0;
    case BLEP_TIME_COMMIT:
        on_time_commit(h.request_id, data + sizeof(h),
                       len - sizeof(h));
        return 0;
    default:
        return BLE_ATT_ERR_REQ_NOT_SUPPORTED;
    }
}

int ble_ops_on_subscribe(uint16_t conn, uint16_t attr, bool sub)
{
    return 0;
}

esp_err_t ble_ops_init(void)
{
    blep_reasm_init(&s_reasm);
    s_ctrl_tx_mtx = xSemaphoreCreateMutex();
    if (!s_ctrl_tx_mtx) {
        return ESP_ERR_NO_MEM;
    }
    s_txq = xQueueCreate(8, sizeof(tx_msg_t));
    if (!s_txq) {
        vSemaphoreDelete(s_ctrl_tx_mtx);
        s_ctrl_tx_mtx = NULL;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(ble_tx_task, "ble_tx", 4096, NULL, 6,
                               &s_tx_task, 1) != pdPASS) {
        vQueueDelete(s_txq);
        s_txq = NULL;
        vSemaphoreDelete(s_ctrl_tx_mtx);
        s_ctrl_tx_mtx = NULL;
        return ESP_ERR_NO_MEM;
    }
    /* ble_stream_task runs ezs_download -> esp_http_client (stack-hungry)
     * plus journal NVS reads on the evidence path and, on wire v2, the
     * ROM tdefl compressor — all in one task frame chain. 6 KiB
     * overflowed and corrupted the heap; 12 KiB overflowed inside
     * esp_http_client_open on the real-file path (the earlier 8.9 KiB
     * "peak" was measured on the synthetic/evidence paths that never
     * enter the HTTP client). 16 KiB is the validated size.
     * Core 1: NimBLE host + controller live on core 0; HTTP/compression
     * work must not compete with them (update7 §3).                  */
    if (xTaskCreatePinnedToCore(ble_stream_task, "ble_stream", 16384,
                               NULL, 8, &s_ble_task, 1) != pdPASS) {
        vTaskDelete(s_tx_task);
        s_tx_task = NULL;
        vQueueDelete(s_txq);
        s_txq = NULL;
        vSemaphoreDelete(s_ctrl_tx_mtx);
        s_ctrl_tx_mtx = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
