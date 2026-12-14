/*
 * SomnoBridge — host contract tests for pure-logic modules (spec §14.1)
 * Copyright (C) 2026 Ilya Kruchinin <https://github.com/ilyakruchinin>
 * GPLv3+ — see LICENSE and NOTICE.
 *
 * Runs on the build host with stub ESP headers; no hardware needed.
 * Suites: EZShare parser/path, catalog/date rules, therapy FSM,
 * BLE framing, drift anchors/fit. Synthetic fixtures only.
 */
#include <assert.h>
#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef CAT_HOST_THREADS
#include <pthread.h>
#endif

#include "esp_crc.h"

#include "ezs_parse.h"
#include "ezs_path.h"
#include "catalog.h"
#include "sched.h"
#include "phase.h"
#include "ble_proto.h"
#include "stream_codec.h"
#include "drift.h"
#include "edf_hdr.h"
#include "journal.h"
#include "nvs_flash.h"
#include "settings.h"

int64_t host_now_us;   /* drives esp_timer_get_time() stub */

/* ---------------- fake NVS KV store ---------------- */

#define FKV_MAX 300
static struct { char key[16]; uint8_t *data; size_t len; } s_kv[FKV_MAX];
static int  s_kv_n;
static int  s_fail_writes;

const void *settings_sec_cfg(void)
{
    static int dummy;
    return &dummy;
}
nvs_handle_t settings_nvs_metadata(void) { return 1; }
const char *esp_err_to_name(esp_err_t e) { (void)e; return "ERR"; }

static int kv_find(const char *key)
{
    for (int i = 0; i < s_kv_n; i++)
        if (!strcmp(s_kv[i].key, key)) return i;
    return -1;
}

void nvs_stub_reset(void)
{
    for (int i = 0; i < s_kv_n; i++) free(s_kv[i].data);
    s_kv_n = 0;
    s_fail_writes = 0;
}
void nvs_stub_corrupt(const char *key)
{
    int i = kv_find(key);
    if (i >= 0 && s_kv[i].len) s_kv[i].data[s_kv[i].len - 1] ^= 0xFF;
}
void nvs_stub_fail_writes(int n) { s_fail_writes = n; }

esp_err_t nvs_flash_secure_init_partition(const char *p, void *c)
{
    (void)p; (void)c; return ESP_OK;
}
esp_err_t nvs_open_from_partition(const char *p, const char *ns,
                                  int m, nvs_handle_t *out)
{
    (void)p; (void)ns; (void)m; *out = 1; return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out,
                       size_t *len)
{
    (void)h;
    int i = kv_find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    if (!out) { *len = s_kv[i].len; return ESP_OK; }
    if (*len < s_kv[i].len) { *len = s_kv[i].len;
        return ESP_ERR_NVS_INVALID_LENGTH; }
    memcpy(out, s_kv[i].data, s_kv[i].len);
    *len = s_kv[i].len;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *in,
                       size_t len)
{
    (void)h;
    if (s_fail_writes > 0) { s_fail_writes--; return ESP_FAIL; }
    int i = kv_find(key);
    if (i < 0) {
        if (s_kv_n >= FKV_MAX) return ESP_ERR_NO_MEM;
        i = s_kv_n++;
        memset(s_kv[i].key, 0, sizeof(s_kv[i].key));
        strncpy(s_kv[i].key, key, sizeof(s_kv[i].key) - 1);
        s_kv[i].data = NULL;
    }
    free(s_kv[i].data);
    s_kv[i].data = malloc(len);
    memcpy(s_kv[i].data, in, len);
    s_kv[i].len = len;
    return ESP_OK;
}
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out)
{
    uint32_t v; size_t l = sizeof(v);
    esp_err_t e = nvs_get_blob(h, key, &v, &l);
    if (e == ESP_OK && l == sizeof(v)) { *out = v; return ESP_OK; }
    return ESP_ERR_NVS_NOT_FOUND;
}
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v)
{
    return nvs_set_blob(h, key, &v, sizeof(v));
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    (void)h;
    int i = kv_find(key);
    if (i < 0) return ESP_ERR_NVS_NOT_FOUND;
    free(s_kv[i].data);
    s_kv[i] = s_kv[--s_kv_n];
    return ESP_OK;
}
esp_err_t nvs_erase_all(nvs_handle_t h)
{
    (void)h;
    for (int i = 0; i < s_kv_n; i++) free(s_kv[i].data);
    s_kv_n = 0;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_flash_erase_partition(const char *p)
{
    (void)p;
    for (int i = 0; i < s_kv_n; i++) free(s_kv[i].data);
    s_kv_n = 0;
    return ESP_OK;
}

static int fails;
#define CHECK(cond, msg) do { \
    if (!(cond)) { fails++; \
        printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, msg); } \
} while (0)

/* ---------------- minimal JSON validator ----------------
 * Structural check only: values, escapes, commas, nesting. Enough to
 * catch emitter bugs (misplaced keys, unquoted names, stray commas)
 * that substring greps cannot.                                   */
typedef struct { const char *p; int depth; } jv_t;

static void jv_ws(jv_t *j)
{
    while (*j->p == ' ' || *j->p == '\t' ||
           *j->p == '\n' || *j->p == '\r') j->p++;
}

static int jv_str(jv_t *j)
{
    if (*j->p++ != '"') return 0;
    for (;;) {
        if (!*j->p || *(unsigned char *)j->p < 0x20) return 0;
        if (*j->p == '"') { j->p++; return 1; }
        if (*j->p == '\\') {
            j->p++;
            if (!strchr("\"\\/bfnrtu", *j->p)) return 0;
            if (*j->p == 'u') {
                for (int i = 0; i < 4; i++)
                    if (!isxdigit((unsigned char)j->p[i])) return 0;
                j->p += 4;
            }
            j->p++;
            continue;
        }
        j->p++;
    }
}

static int jv_num(jv_t *j)
{
    const char *s = j->p;
    if (*j->p == '-') j->p++;
    if (*j->p == '0') j->p++;
    else if (!isdigit((unsigned char)*j->p)) return 0;
    else while (isdigit((unsigned char)*j->p)) j->p++;
    if (*j->p == '.') {
        j->p++;
        if (!isdigit((unsigned char)*j->p)) return 0;
        while (isdigit((unsigned char)*j->p)) j->p++;
    }
    if (*j->p == 'e' || *j->p == 'E') {
        j->p++;
        if (*j->p == '+' || *j->p == '-') j->p++;
        if (!isdigit((unsigned char)*j->p)) return 0;
        while (isdigit((unsigned char)*j->p)) j->p++;
    }
    return j->p > s;
}

static int jv_val(jv_t *j)
{
    jv_ws(j);
    if (++j->depth > 64) return 0;
    int ok = 0;
    if (*j->p == '{') {
        j->p++;
        jv_ws(j);
        if (*j->p == '}') { j->p++; ok = 1; goto out; }
        for (;;) {
            jv_ws(j);
            if (!jv_str(j)) goto out;
            jv_ws(j);
            if (*j->p++ != ':') goto out;
            if (!jv_val(j)) goto out;
            jv_ws(j);
            if (*j->p == ',') { j->p++; continue; }
            if (*j->p == '}') { j->p++; ok = 1; }
            goto out;
        }
    }
    if (*j->p == '[') {
        j->p++;
        jv_ws(j);
        if (*j->p == ']') { j->p++; ok = 1; goto out; }
        for (;;) {
            if (!jv_val(j)) goto out;
            jv_ws(j);
            if (*j->p == ',') { j->p++; continue; }
            if (*j->p == ']') { j->p++; ok = 1; }
            goto out;
        }
    }
    if (*j->p == '"') ok = jv_str(j);
    else if (!strncmp(j->p, "true", 4)) { j->p += 4; ok = 1; }
    else if (!strncmp(j->p, "false", 5)) { j->p += 5; ok = 1; }
    else if (!strncmp(j->p, "null", 4)) { j->p += 4; ok = 1; }
    else ok = jv_num(j);
out:
    j->depth--;
    return ok;
}

static int json_valid(const char *s)
{
    jv_t j = { s, 0 };
    if (!jv_val(&j)) return 0;
    jv_ws(&j);
    return *j.p == '\0';
}

/* ---------------- EZShare parser ---------------- */

/* grammar per the live card (see ezs_parse.c):
 *   <ts>  <size|<DIR>>  <a href="...">name</a>
 * timestamp fields are space padded, <DIR> arrives entity-escaped and
 * the link text is padded — all captured from a real EZShare card.   */
static const char *k_listing =
    "<html><body><h1>Directory Index of A:\\DATALOG</h1><pre>\r\n"
    "   2026- 8-14    4: 8:32         &lt;DIR&gt;   "
    "<a href=\"dir?dir=A:%5CDATALOG%5C20240101\"> 20240101</a>\r\n"
    "   2026- 8-14    4: 8:32         &lt;DIR&gt;   "
    "<a href=\"dir?dir=A:\"> ..</a>\r\n"
    "   2024- 1- 2    3: 4: 5             1234   "
    "<a href=\"download?fname=STR.edf&fdir=..\">STR.edf</a>\r\n"
    "   2026- 9-30   13:57:44           1KB   "
    "<a href=\"http://192.168.4.1/download?file=DATALOG%5C20240101%5C202609~1.EDF\">"
    " 20240101_235752_STR.edf</a>\r\n"
    "   2026- 9-30   14: 9:52          72KB   "
    "<a href=\"http://192.168.4.1/download?file=DATALOG%5C20240101%5C202609~5.EDF\">"
    " 20240101_235752_BRP.edf</a>\r\n"
    "Total Entries: 4.Total Size: 73KB.\r\n"
    "</pre></body></html>";

static void test_parser(void)
{
    ezs_entry_t e[8];
    int n = 0;
    CHECK(ezs_parse_dir(k_listing, e, &n) == EZS_OK, "valid listing");
    CHECK(n == 4, "four entries (nav row skipped)");
    if (n == 4) {
        /* row 0 = dir; row 1 = documented ?fname= form (raw bytes);
         * rows 2-3 = the real card: absolute href, ?file=, KB-rounded
         * size and the alias carried in the link text */
        CHECK(e[0].is_dir && !strcmp(e[0].name, "20240101"),
              "dir row + trimmed name");
        CHECK(!strcmp(e[1].name, "STR.edf") && e[1].size == 1234,
              "fname= form keeps raw bytes");
        CHECK(!strcmp(e[2].name, "20240101_235752_STR.edf") && e[2].size == 1024,
              "?file= form: KB size + alias from link text");
        CHECK(!strcmp(e[3].name, "20240101_235752_BRP.edf") &&
              e[3].size == 72 * 1024, "72KB row");
        CHECK(e[2].has_timestamp, "file timestamp kept");
        /* size units: raw bytes -> shift 0; 1KB/72KB -> shift 10     */
        CHECK(e[1].size_unit_shift == 0, "raw byte size unit");
        CHECK(e[2].size_unit_shift == 10 &&
              e[3].size_unit_shift == 10, "KiB size unit");
        /* download aliases: ?file= 8.3 basename retained; the fname=
         * form has none and falls back at download time (U8)         */
        CHECK(!strcmp(e[2].dl_name, "202609~1.EDF") &&
              !strcmp(e[3].dl_name, "202609~5.EDF"),
              "?file= basename captured");
        CHECK(e[1].dl_name[0] == '\0', "fname= row has no dl_name");
    }
    /* ceil-unit envelope (U8): exact <= listed < exact + unit        */
    CHECK(ezs_size_within_listing(2048, 10, 1992), "1992 inside 2KB");
    CHECK(ezs_size_within_listing(2048, 10, 2048), "exact at bound");
    CHECK(!ezs_size_within_listing(2048, 10, 1024), "1024 outside 2KB");
    CHECK(!ezs_size_within_listing(2048, 10, 2049), "over listed");
    CHECK(ezs_size_within_listing(1992, 0, 1992), "raw bytes exact");
    CHECK(!ezs_size_within_listing(1992, 0, 1993), "raw bytes strict");
    char file[256], token[24];
    CHECK(ezs_find_download_file(k_listing, "A:\\DATALOG\\20240101",
              "20240101_235752_BRP.edf", file, sizeof(file), token,
              sizeof(token)), "resolve listing-derived download file");
    CHECK(!strcmp(file, "DATALOG\\20240101\\202609~5.EDF") &&
          !strcmp(token, "72KB"), "short-name path and size token retained");
    CHECK(!ezs_find_download_file(k_listing, "A:\\DATALOG\\20240102",
              "20240101_235752_BRP.edf", file, sizeof(file), token,
              sizeof(token)), "reject download path in another directory");
    CHECK(!ezs_find_download_file(k_listing, "A:\\DATALOG\\20240101",
              "missing.edf", file, sizeof(file), token, sizeof(token)),
              "reject missing download alias");
    const char *traversal =
        "<pre>2024-01-01 00:00:00 1KB "
        "<a href=\"download?file=DATALOG%5C20240101%5C..%5CSTR.edf\">X.edf</a>\n</pre>";
    CHECK(!ezs_find_download_file(traversal, "A:\\DATALOG\\20240101",
              "X.edf", file, sizeof(file), token, sizeof(token)),
              "reject listing-derived traversal");

    const char *root_listing =
        "<html><body><pre>\r\n"
        "   2026- 8-26   17:31:54          1KB   "
        "<a href=\"http://192.168.4.1/download?file=IDENTI~1.TGT\">"
        " Identification.tgt</a>\r\n"
        "   2026-11-27   22:12: 2        110KB   "
        "<a href=\"http://192.168.4.1/download?file=STR.edf\">"
        " STR.edf</a>\r\n"
        "</pre></body></html>";
    CHECK(ezs_find_download_file(root_listing, "A:\\",
              "STR.edf", file, sizeof(file), token, sizeof(token)),
          "resolve root-level download file");
    CHECK(!strcmp(file, "STR.edf") && !strcmp(token, "110KB"),
          "root file path has no leading backslash");
    CHECK(ezs_find_download_file(root_listing, "A:\\",
              "Identification.tgt", file, sizeof(file), token, sizeof(token)),
          "resolve root-level 8.3 alias download file");
    CHECK(!strcmp(file, "IDENTI~1.TGT") && !strcmp(token, "1KB"),
          "root 8.3 alias and size token retained");
    CHECK(!ezs_find_download_file(root_listing, "A:\\DATALOG\\20240101",
              "STR.edf", file, sizeof(file), token, sizeof(token)),
          "reject root entry when querying subdir");
    CHECK(!ezs_find_download_file(k_listing, "A:\\",
              "20240101_235752_BRP.edf", file, sizeof(file), token, sizeof(token)),
          "reject subdir entry when querying root");
    const char *root_traversal =
        "<pre>2024-01-01 00:00:00 1KB "
        "<a href=\"download?file=..%5CSTR.edf\">STR.edf</a>\n</pre>";
    CHECK(!ezs_find_download_file(root_traversal, "A:\\",
              "STR.edf", file, sizeof(file), token, sizeof(token)),
          "reject root traversal download");

    const char *login = "<html><form action=\"/login\"></form></html>";
    CHECK(ezs_parse_dir(login, e, &n) == EZS_ERR_NOT_LISTING,
          "login page rejected");

    static char trunc[200];
    size_t cut = 90;                          /* inside a row         */
    memcpy(trunc, k_listing, cut);
    trunc[cut] = '\0';
    CHECK(ezs_parse_dir(trunc, e, &n) != EZS_OK, "truncated rejected");

    const char *evil =
        "<pre> 2024-01-01 00:00:00 10 "
        "<a href=\"http://evil/x\">x.bin</a></pre>";
    CHECK(ezs_parse_dir(evil, e, &n) != EZS_OK, "external link rejected");

    const char *dup =
        "<pre>2024-01-01 00:00:00 10 "
        "<a href=\"download?fname=STR.edf&fdir=..\">STR.edf</a>\n"
        "2024-01-01 00:00:00 10 "
        "<a href=\"download?fname=str.edf&fdir=..\">str.edf</a></pre>";
    CHECK(ezs_parse_dir(dup, e, &n) == EZS_ERR_MALFORMED,
          "duplicate alias rejected");
}

/* ---------------- path canonicalizer ---------------- */

static void test_paths(void)
{
    char out[280];
    CHECK(ezp_canon_dir("A:\\DATALOG\\20240101", out, sizeof(out)) == EZP_OK,
          "canonical ok");
    CHECK(!strcmp(out, "A:\\DATALOG\\20240101"), "unchanged");
    CHECK(ezp_canon_dir("a:/datalog", out, sizeof(out)) == EZP_OK,
          "slashes normalized");
    /* §11.1: drive uppercases, component case is preserved —
     * ezp_is_datalog() compares case-insensitively                  */
    CHECK(!strcmp(out, "A:\\datalog"), "drive uppercase + backslashes");
    CHECK(ezp_is_datalog(out), "ci datalog match");
    CHECK(ezp_canon_dir("A:\\..\\x", out, sizeof(out)) != EZP_OK,
          "traversal rejected");
    CHECK(ezp_canon_dir("B:\\DATALOG", out, sizeof(out)) != EZP_OK,
          "other drive rejected");
    CHECK(ezp_canon_dir("A:\\a%2fb", out, sizeof(out)) != EZP_OK,
          "encoded input rejected");
    CHECK(ezp_validate_name("20240101_223107_PLD.edf") == EZP_OK,
          "file name ok");
    CHECK(ezp_validate_name("../x") != EZP_OK, "name traversal rejected");
    CHECK(ezp_is_datalog("A:\\DATALOG\\20240101"), "datalog recognized");
    CHECK(ezp_is_datalog("A:\\datalog"), "datalog case-insensitive");
    CHECK(!ezp_is_datalog("A:\\OTHER"), "other dir not datalog");
    char day[CAT_DAY_STR];
    CHECK(ezp_datalog_day("A:\\DATALOG\\20240101", day) &&
          !strcmp(day, "20240101"), "day extracted");
    CHECK(!ezp_datalog_day("A:\\DATALOG", day), "plain datalog has no day");

    /* logical (card-root-relative) API paths -> canonical A:\ */
    CHECK(ezp_logical_to_canon("/DATALOG/20240101", out, sizeof(out))
          == EZP_OK && !strcmp(out, "A:\\DATALOG\\20240101"),
          "posix path canonicalized");
    CHECK(ezp_logical_to_canon("DATALOG\\20240101", out, sizeof(out))
          == EZP_OK && !strcmp(out, "A:\\DATALOG\\20240101"),
          "bare relative canonicalized");
    CHECK(ezp_logical_to_canon("/", out, sizeof(out)) == EZP_OK &&
          !strcmp(out, "A:\\"), "bare root maps to A:\\");
    CHECK(ezp_logical_to_canon("A:\\DATALOG", out, sizeof(out))
          == EZP_OK && !strcmp(out, "A:\\DATALOG"),
          "drived input unchanged");
    CHECK(ezp_logical_to_canon("B:\\DATALOG", out, sizeof(out))
          != EZP_OK, "logical: other drive still rejected");
    CHECK(ezp_logical_to_canon("/../x", out, sizeof(out))
          != EZP_OK, "logical: traversal still rejected");
    CHECK(ezp_logical_to_canon("/a%2fb", out, sizeof(out))
          != EZP_OK, "logical: encoded input still rejected");
    CHECK(ezp_logical_to_canon("DATALOG//20240101", out, sizeof(out))
          != EZP_OK, "logical: empty component rejected");
    CHECK(ezp_logical_to_canon("", out, sizeof(out))
          != EZP_OK, "logical: empty rejected");
    CHECK(ezp_canon_to_logical("A:\\DATALOG\\20240101", out, sizeof(out))
          && !strcmp(out, "/DATALOG/20240101"), "canon -> logical");
    CHECK(ezp_canon_to_logical("A:\\", out, sizeof(out))
          && !strcmp(out, "/"), "canon root -> /");
    CHECK(ezp_canon_to_logical("C:\\x", out, sizeof(out)) == 0,
          "non-canonical input -> empty");
    char url[1152];
    CHECK(ezp_build_card_url(url, sizeof(url), UINT32_C(0xc0a80401),
          "download", "fname", "test.edf", "fdir", "..\\DATALOG") > 0,
          "download URL built");
    CHECK(!strcmp(url,
          "http://192.168.4.1/download?fname=test.edf&fdir=..%5CDATALOG"),
          "download URL includes equals for both query parameters");
    CHECK(ezp_build_card_url(url, sizeof(url), UINT32_C(0xc0a80401),
          "dir", "dir", "A:", NULL, NULL) > 0 &&
          !strcmp(url, "http://192.168.4.1/dir?dir=A%3A"),
          "single-query root URL");
    CHECK(ezp_build_card_url(url, 24, UINT32_C(0xc0a80401),
          "download", "fname", "test.edf", "fdir", "..\\DATALOG") < 0,
          "URL truncation fails closed");
    char long_query[220];
    memset(long_query, ' ', sizeof(long_query) - 2);
    long_query[sizeof(long_query) - 2] = 'x';
    long_query[sizeof(long_query) - 1] = '\0';
    CHECK(ezp_build_card_url(url, sizeof(url), UINT32_C(0xc0a80401),
          "dir", "dir", long_query, NULL, NULL) > 600 &&
          url[strlen(url) - 1] == 'x', "long encoded query is not clipped");

    char rel[128];
    CHECK(ezp_download_relpath("A:\\", "STR.edf", rel, sizeof(rel)) == EZP_OK &&
          !strcmp(rel, "STR.edf"),
          "root download relpath has no leading backslash");
    CHECK(ezp_build_card_url(url, sizeof(url), UINT32_C(0xc0a80401),
          "download", "file", rel, NULL, NULL) > 0 &&
          !strcmp(url, "http://192.168.4.1/download?file=STR.edf"),
          "root download URL has no leading backslash");
    CHECK(ezp_download_relpath("A:\\", "Identification.tgt", rel, sizeof(rel))
          == EZP_OK && !strcmp(rel, "Identification.tgt"),
          "root Identification.tgt relpath");
    CHECK(ezp_download_relpath("A:\\SETTINGS", "CurrentSettings.json",
          rel, sizeof(rel)) == EZP_OK &&
          !strcmp(rel, "SETTINGS\\CurrentSettings.json"),
          "SETTINGS download relpath");
    CHECK(ezp_download_relpath("A:\\DATALOG\\20240101",
          "20240101_220000_BRP.edf", rel, sizeof(rel)) == EZP_OK &&
          !strcmp(rel, "DATALOG\\20240101\\20240101_220000_BRP.edf"),
          "DATALOG download relpath");
    CHECK(ezp_download_relpath("B:\\", "STR.edf", rel, sizeof(rel)) != EZP_OK &&
          ezp_download_relpath("A:\\", "..", rel, sizeof(rel)) != EZP_OK &&
          ezp_download_relpath("A:\\", "a\\b", rel, sizeof(rel)) != EZP_OK &&
          ezp_download_relpath("A:\\", "STR.edf", rel, 4) == EZP_ERR_LEN,
          "download relpath rejects invalid drive/name/buffer");
}

/* ---------------- catalog ---------------- */

static ezs_entry_t mk(const char *name, uint64_t size, const char *ts,
                      bool is_dir)
{
    ezs_entry_t e;
    memset(&e, 0, sizeof e);
    strncpy(e.name, name, sizeof(e.name) - 1);
    e.size = size;
    e.is_dir = is_dir;
    if (ts) {
        e.has_timestamp = true;
        strncpy(e.timestamp_raw, ts, sizeof(e.timestamp_raw) - 1);
    }
    return e;
}

static void test_catalog(void)
{
    cat_init();
    ezs_entry_t p[3] = {
        mk("20240101", 0, "2024-01-01 12:00:00", true),
        mk("20240102", 0, "2024-01-02 12:00:00", true),
        mk("20240103", 0, "2024-01-03 12:00:00", true),
    };
    CHECK(cat_feed_parent(p, 3, 1000) == ESP_OK, "parent feed");
    CHECK(cat_folder_count() == 3, "three folders");

    cat_set_hot_base("20240103", "time");
    CHECK(!cat_catalog_complete(), "incomplete before day scans");

    ezs_entry_t f[2] = {
        mk("20240103_220000_BRP.edf", 4096, "2024-01-03 22:01:00", false),
        mk("20240103_220000_PLD.edf", 8192, "2024-01-03 22:01:00", false),
    };
    CHECK(cat_feed_day("20240103", f, 2, 2000, NULL) == ESP_OK, "day feed");
    CHECK(cat_feed_day("20240102", f, 1, 3000, NULL) == ESP_OK, "older feed");
    CHECK(cat_feed_day("20240101", f, 1, 4000, NULL) == ESP_OK, "oldest feed");
    CHECK(cat_catalog_complete(), "complete after all scanned");

    cat_file_t got;
    CHECK(cat_find_file("20240103", "20240103_220000_PLD.edf", &got) &&
          got.size == 8192, "file lookup");

    /* change detection: identical re-feed -> false; size bump -> true.
     * Events carry old/new (size,stamp) tuples per file (U3).        */
    cat_diff_t d;
    cat_feed_day("20240103", f, 2, 5000, &d);
    CHECK(!d.changed && !d.n_events, "unchanged listing -> no change");
    CHECK(d.prev_scan_us == 2000, "prev scan bound reported");

    f[1].size = 9000;
    cat_feed_day("20240103", f, 2, 6000, &d);
    CHECK(d.changed && d.n_events == 1, "grown file -> one event");
    CHECK(d.n_events && d.ev[0].kind == CAT_EV_GREW &&
          d.ev[0].old_size == 8192 && d.ev[0].new_size == 9000 &&
          !strcmp(d.ev[0].name, "20240103_220000_PLD.edf"),
          "grew event carries both sizes");

    f[1].size = 8192;
    cat_feed_day("20240103", f, 2, 7000, &d);
    CHECK(d.changed && d.ev[0].kind == CAT_EV_SHRUNK,
          "shrunk file -> change (rewrite-suspect)");

    /* timestamp-only flush: same size, new stamp -> STAMP event (U3) */
    strcpy(f[1].timestamp_raw, "2024-01-03 22:02:02");
    cat_feed_day("20240103", f, 2, 8000, &d);
    CHECK(d.changed && d.n_events == 1 &&
          d.ev[0].kind == CAT_EV_STAMP &&
          !strcmp(d.ev[0].old_stamp, "2024-01-03 22:01:00") &&
          !strcmp(d.ev[0].new_stamp, "2024-01-03 22:02:02"),
          "stamp-only change -> STAMP event");

    /* membership: file removed -> GONE; re-added -> NEW               */
    cat_feed_day("20240103", f, 1, 9000, &d);
    CHECK(d.changed && d.n_events == 1 && d.ev[0].kind == CAT_EV_GONE,
          "removed file -> GONE");
    cat_feed_day("20240103", f, 2, 10000, &d);
    CHECK(d.n_events == 1 && d.ev[0].kind == CAT_EV_NEW &&
          d.ev[0].new_stamp_ok, "re-added file -> NEW");

    cat_file_t out[4];
    CHECK(cat_day_entries("20240103", out, 4) == 2, "day entries");

    char days[8][CAT_DAY_STR];
    int nd = cat_list_days(days, 8);
    CHECK(nd == 3 && !strcmp(days[0], "20240103"), "newest first");

    char hot[4][CAT_DAY_STR];
    int nh = cat_hot_days(hot, 4);
    printf("  hot: n=%d base=20240103 -> %s %s %s\n", nh,
           nh > 0 ? hot[0] : "-", nh > 1 ? hot[1] : "-",
           nh > 2 ? hot[2] : "-");
    CHECK(nh >= 2, "hot set nonempty");
}

static void test_catalog_capacity(void)
{
    cat_init();
    ezs_entry_t parent[12];
    for (int i = 0; i < 12; i++) {
        char day[9];
        snprintf(day, sizeof(day), "202401%02d", i + 1);
        parent[i] = mk(day, 0, NULL, true);
    }
    CHECK(cat_feed_parent(parent, 12, 1000) == ESP_OK,
          "capacity parent feed");

    ezs_entry_t *files = calloc(512, sizeof(*files));
    CHECK(files != NULL, "capacity file array");
    if (!files) return;
    for (int i = 0; i < 512; i++) {
        char nm[32];
        snprintf(nm, sizeof(nm), "F%03d.edf", i);
        files[i] = mk(nm, 1000 + (uint64_t)i, "2024-01-01 00:00:00", false);
    }
    for (int d = 0; d < 12; d++) {
        char day[9];
        snprintf(day, sizeof(day), "202401%02d", d + 1);
        CHECK(cat_feed_day(day, files, 512, 2000 + d, NULL) == ESP_OK,
              "capacity day feed");
    }
    CHECK(cat_psram_used() <= CAT_PS_BUDGET,
          "capacity stays within the PSRAM budget");
    CHECK(cat_state() != CAT_READY,
          "capacity pressure is not reported READY");
    CHECK(cat_incomplete_count() > 0,
          "capacity pressure is exposed as incomplete");
    free(files);
    cat_init();
}

static void test_catalog_gone_reconcile(void)
{
    cat_init();
    ezs_entry_t p[1] = { mk("20240101", 0, NULL, true) };
    CHECK(cat_feed_parent(p, 1, 1) == ESP_OK, "gone-reconcile parent");
    CHECK(cat_day_state("20240101") == CAT_FOLDER_UNSCANNED,
          "parent adds an unscanned day");
    CHECK(cat_feed_parent(NULL, 0, 2) == ESP_OK,
          "empty complete parent listing");
    CHECK(cat_day_state("20240101") == CAT_FOLDER_GONE,
          "unscanned disappeared day becomes GONE");
    cat_init();
}

static void test_catalog_reset(void)
{
    ezs_entry_t parent[] = {
        mk("20240101", 0, NULL, true),
        mk("20240102", 0, NULL, true),
        mk("20240103", 0, NULL, true),
    };
    ezs_entry_t files[] = {
        mk("20240103_220000_BRP.edf", 4096, "2024-01-03 22:01:00", false),
        mk("20240103_220000_PLD.edf", 8192, "2024-01-03 22:01:00", false),
        mk("SUBDIR", 0, NULL, true),
    };
    char days[3][CAT_DAY_STR];
    cat_file_t snapshot[2], found;
    cat_init();
    cat_init();
    CHECK(cat_psram_used() == 0 && cat_folder_count() == 0,
          "empty reset is idempotent");
    for (int i = 0; i < 64; i++) {
        CHECK(cat_feed_parent(parent, 3, 1000) == ESP_OK, "reset test parent feed");
        cat_set_hot_base("20240103", "time");
        CHECK(cat_feed_day("20240103", files, 3, 2000, NULL) == ESP_OK &&
              cat_feed_day("20240102", files, 1, 3000, NULL) == ESP_OK &&
              cat_feed_day("20240101", NULL, 0, 4000, NULL) == ESP_OK,
              "resident, directory-filtered, and empty folders populated");
        CHECK(cat_psram_used() == 3 * (int)sizeof(cat_file_t) &&
              cat_catalog_complete(), "file-only resident capacity accounted");
        CHECK(cat_day_entries("20240103", snapshot, 2) == 2,
              "entries copied before reset");
        cat_mark_folder_stale("20240102");
        cat_init();
        CHECK(cat_psram_used() == 0 && cat_folder_count() == 0 &&
              cat_state() == CAT_SCANNING && !cat_catalog_complete(),
              "reset restores empty catalog and zero resident accounting");
        CHECK(cat_list_days(days, 3) == 0 && cat_hot_days(days, 3) == 0 &&
              cat_scan_queue(days, 3) == 0 && cat_incomplete_count() == 0,
              "reset clears folders, hot flags, and pending scans");
        CHECK(!cat_find_file("20240103", files[0].name, &found) &&
              cat_day_entries("20240103", NULL, 0) < 0 &&
              cat_day_last_scan("20240103") == 0,
              "reset removes old file and scan state");
        CHECK(!strcmp(snapshot[0].name, files[0].name) &&
              snapshot[0].size == 4096 && snapshot[1].size == 8192,
              "caller-owned snapshot survives catalog reset");
        cat_init();
    }
}

#ifdef CAT_HOST_THREADS
static void *catalog_feed_thread(void *ctx)
{
    int *errors = ctx;
    ezs_entry_t files[] = {
        mk("20240103_220000_BRP.edf", 4096, "2024-01-03 22:01:00", false),
        mk("20240103_220000_PLD.edf", 8192, "2024-01-03 22:01:00", false),
    };
    for (int i = 0; i < 10000; i++) {
        if (cat_feed_day("20240103", files, 1 + i % 2, i + 1, NULL) != ESP_OK)
            (*errors)++;
        cat_mark_folder_stale("20240103");
    }
    return NULL;
}

static void *catalog_read_thread(void *ctx)
{
    int *errors = ctx;
    cat_file_t files[2], found;
    char days[2][CAT_DAY_STR], newest[CAT_DAY_STR];
    for (int i = 0; i < 10000; i++) {
        int n = cat_day_entries("20240103", files, 2);
        if (n != -99 && (n < 1 || n > 2)) (*errors)++;
        if (n > 0 && n <= 2) {
            if (strcmp(files[0].name, "20240103_220000_BRP.edf") ||
                files[0].size != 4096) (*errors)++;
            if (n == 2 && (strcmp(files[1].name, "20240103_220000_PLD.edf") ||
                           files[1].size != 8192)) (*errors)++;
        }
        if (cat_find_file("20240103", "20240103_220000_BRP.edf", &found) &&
            found.size != 4096) (*errors)++;
        if (cat_newest_day(newest) && strcmp(newest, "20240103")) (*errors)++;
        n = cat_list_days(days, 2);
        if (n < 0 || n > 1 || (n == 1 && strcmp(days[0], "20240103")))
            (*errors)++;
        n = cat_folder_count();
        if (n < 0 || n > 1) (*errors)++;
        n = cat_psram_used();
        if (n < 0 || n > 2 * (int)sizeof(cat_file_t) ||
            n % (int)sizeof(cat_file_t)) (*errors)++;
        cat_state_t state = cat_state();
        if (state != CAT_SCANNING && state != CAT_READY) (*errors)++;
    }
    return NULL;
}

static void test_catalog_concurrent_reset(void)
{
    cat_init();
    int feed_errors = 0, read_errors = 0;
    pthread_t feeder, reader;
    bool feed_started = pthread_create(&feeder, NULL, catalog_feed_thread,
                                       &feed_errors) == 0;
    bool read_started = pthread_create(&reader, NULL, catalog_read_thread,
                                       &read_errors) == 0;
    CHECK(feed_started && read_started, "catalog stress threads started");
    for (int i = 0; i < 10000; i++) {
        cat_init();
        cat_set_hot_base("20240103", "time");
    }
    if (feed_started) CHECK(pthread_join(feeder, NULL) == 0, "catalog feeder joined");
    if (read_started) CHECK(pthread_join(reader, NULL) == 0, "catalog reader joined");
    CHECK(!feed_errors && !read_errors,
          "concurrent rebuild, feed, and snapshot reads preserve valid state");
    cat_init();
    CHECK(cat_psram_used() == 0 && cat_folder_count() == 0,
          "post-stress reset releases all resident allocations");
}
#endif

/* ---------------- therapy FSM ---------------- */

static void test_therapy(void)
{
    host_now_us = 0;
    therapy_init();
    CHECK(therapy_status()->state == THERAPY_UNKNOWN, "boot unknown");
    CHECK(!therapy_status()->transfer_allowed, "no transfer at boot");

    therapy_on_growth(1000000);
    CHECK(therapy_status()->state == THERAPY_IN, "growth -> IN");
    CHECK(!therapy_status()->transfer_allowed, "IN blocks transfers");

    therapy_on_quiet_round(60000000);
    CHECK(therapy_status()->state == THERAPY_IN, "still IN at 59 s");

    therapy_on_quiet_round(130000000);
    CHECK(therapy_status()->state == THERAPY_IN, "first quiet round counts");
    therapy_on_quiet_round(131000000);
    CHECK(therapy_status()->state == THERAPY_OUT, "two rounds -> OUT");
    CHECK(therapy_status()->transfer_allowed, "OUT allows transfers");
    therapy_tick(222000000);
    CHECK(therapy_status()->state == THERAPY_UNKNOWN,
          "stale OUT monitoring returns to UNKNOWN");
    CHECK(!therapy_status()->transfer_allowed, "stale OUT blocks transfers");

    therapy_on_gap();
    CHECK(therapy_status()->state == THERAPY_UNKNOWN, "gap -> UNKNOWN");
    CHECK(!therapy_status()->transfer_allowed, "UNKNOWN blocks");
}

/* ---------------- BLE framing ---------------- */

static size_t stc_test_emit_len;
static bool stc_test_emit(const uint8_t *d, size_t n, void *ctx)
{
    (void)d; (void)ctx;
    stc_test_emit_len += n;
    return true;
}

static void test_framing(void)
{
    uint8_t frame[64];
    const char *msg = "hello";
    uint16_t n = blep_build_frame(frame, sizeof(frame), BLEP_JSON_REQUEST,
                                  0xA5, 0, (const uint8_t *)msg, 5,
                                  true, true);
    CHECK(n == sizeof(blep_hdr_t) + 5, "frame length");
    blep_hdr_t h;
    memcpy(&h, frame, sizeof(h));
    CHECK(h.version == 1 && h.kind == BLEP_JSON_REQUEST, "header fields");
    CHECK((h.flags & (BLEP_FLAG_START | BLEP_FLAG_END)) ==
          (BLEP_FLAG_START | BLEP_FLAG_END), "start|end flags");

    blep_reasm_t r;
    blep_reasm_init(&r);
    uint32_t rid = 0;
    uint8_t f1[64], f2[64];
    blep_build_frame(f1, sizeof(f1), BLEP_JSON_REQUEST, 7, 0,
                     (const uint8_t *)"{\"op\":\"GET_X", 12, true, false);
    blep_build_frame(f2, sizeof(f2), BLEP_JSON_REQUEST, 7, 12,
                     (const uint8_t *)"\"}", 2, false, true);
    CHECK(!blep_reasm_feed(&r, f1, sizeof(blep_hdr_t) + 12, 0, &rid),
          "first fragment not done");
    CHECK(blep_reasm_feed(&r, f2, sizeof(blep_hdr_t) + 2, 0, &rid),
          "second completes");
    CHECK(rid == 7 && r.len == 14, "reassembled length/id");
    CHECK(!memcmp(r.buf, "{\"op\":\"GET_X\"}", 14), "payload intact");

    blep_reasm_init(&r);
    blep_build_frame(f1, sizeof(f1), BLEP_JSON_REQUEST, 8, 0,
                     (const uint8_t *)"ab", 2, true, false);
    blep_reasm_feed(&r, f1, sizeof(blep_hdr_t) + 2, 0, &rid);
    blep_build_frame(f2, sizeof(f2), BLEP_JSON_REQUEST, 8, 5,
                     (const uint8_t *)"zz", 2, false, true);
    CHECK(!blep_reasm_feed(&r, f2, sizeof(blep_hdr_t) + 2, 0, &rid),
          "hole rejected");

    /* Multi-fragment stream at a real ATT budget: the emitted chunk
     * size must match the offset the caller advances by, or bytes go
     * missing between fragments (the whole payload is the budget the
     * builder takes — header included).                              */
    {
        uint8_t src[500];
        for (int i = 0; i < 500; i++) src[i] = (uint8_t)(i * 7 + 3);
        uint16_t budget = 244;                 /* ATT MTU 247 - 3     */
        uint16_t room = budget - sizeof(blep_hdr_t);
        uint8_t f[260];
        size_t off = 0;
        blep_reasm_init(&r);
        bool done = false;
        while (off < sizeof(src)) {
            size_t chunk = sizeof(src) - off;
            if (chunk > room) chunk = room;
            uint16_t fl = blep_build_frame(f, budget, BLEP_JSON_REQUEST, 9,
                                           off, src + off, (uint16_t)chunk,
                                           off == 0,
                                           off + chunk >= sizeof(src));
            CHECK(fl == sizeof(blep_hdr_t) + chunk, "chunk fits budget");
            done = blep_reasm_feed(&r, f, fl, 0, &rid);
            off += chunk;
        }
        CHECK(done, "stream completes");
        CHECK(r.len == sizeof(src) && !memcmp(r.buf, src, sizeof(src)),
              "multi-fragment payload byte-exact");
    }

    /* compact stream-data frames (update7 §10.1): 4-byte header */
    {
        uint8_t f[280];
        uint16_t fl = blep_build_cframe(f, sizeof(f), 0x1234,
                                        (const uint8_t *)"data", 4);
        CHECK(fl == BLEP_CDATA_HDR_LEN + 4, "cframe length");
        CHECK(f[0] == 1 && f[1] == BLEP_STREAM_DATA,
              "cframe ver+kind");
        CHECK(f[2] == 0x34 && f[3] == 0x12, "cframe seq LE");
        CHECK(!memcmp(f + 4, "data", 4), "cframe payload");
        /* clamp: cap smaller than header+payload truncates payload   */
        fl = blep_build_cframe(f, BLEP_CDATA_HDR_LEN + 2, 1,
                               (const uint8_t *)"data", 4);
        CHECK(fl == BLEP_CDATA_HDR_LEN + 2, "cframe clamps payload");
    }

    /* block codec (update7 §10.5): raw pack + delta16 round-trip */
    {
        uint8_t buf[256];
        const uint8_t pl[] = {9, 8, 7, 6, 5};
        size_t n = stc_pack_block(buf, sizeof(buf), STC_RAW,
                                  pl, sizeof(pl), sizeof(pl));
        CHECK(n == STC_BLOCK_HDR_LEN + 5, "block length");
        CHECK(buf[0] == STC_RAW && buf[1] == STC_WIRE_VER,
              "block codec+ver");
        uint32_t raw_len = buf[4] | (buf[5] << 8) |
                           ((uint32_t)buf[6] << 16) |
                           ((uint32_t)buf[7] << 24);
        uint32_t enc_len = buf[8] | (buf[9] << 8) |
                           ((uint32_t)buf[10] << 16) |
                           ((uint32_t)buf[11] << 24);
        CHECK(raw_len == 5 && enc_len == 5, "block lens");
        CHECK(!memcmp(buf + STC_BLOCK_HDR_LEN, pl, 5),
              "block payload");
        CHECK(stc_pack_block(buf, STC_BLOCK_HDR_LEN + 2, STC_RAW,
                             pl, sizeof(pl), sizeof(pl)) == 0,
              "block cap enforced");

        /* delta16: samples {1,5,3,2} -> deltas {1,4,-2,-1}           */
        const uint8_t in[8] = {1,0, 5,0, 3,0, 2,0};
        uint8_t d[8], back[8];
        const uint8_t want[8] = {1,0, 4,0, 0xFE,0xFF, 0xFF,0xFF};
        stc_delta16(in, d, sizeof(in));
        CHECK(!memcmp(d, want, 8), "delta16 transform");
        stc_inv_delta16(d, back, sizeof(in));
        CHECK(!memcmp(back, in, 8), "delta16 inverse");
        /* odd length: trailing byte passes through                   */
        const uint8_t in2[5] = {7,0, 2,0, 0xAB};
        stc_delta16(in2, d, 5);
        stc_inv_delta16(d, back, 5);
        CHECK(!memcmp(back, in2, 5), "delta16 odd-tail round-trip");

        /* raw-mode feed/flush (host build has no deflate)            */
        const uint8_t body[100] = {0};
        stc_test_emit_len = 0;
        CHECK(stc_begin() == 0, "stc begin");
        CHECK(stc_feed(body, sizeof(body), stc_test_emit, NULL),
              "feed ok");
        CHECK(stc_flush(stc_test_emit, NULL), "flush ok");
        CHECK(stc_test_emit_len ==
              STC_BLOCK_HDR_LEN + sizeof(body),
              "wire bytes = hdr + payload");
        stc_end();
    }
}

/* ---------------- drift anchors + stamp estimator ---------------- */

/* dev_s (unix seconds) -> "YYYY-MM-DD HH:MM:SS" for fixture rows. */
static void fmt_stamp(int64_t dev_s, char *out)
{
    long days = dev_s / 86400;
    long rem  = dev_s % 86400;
    if (rem < 0) { rem += 86400; days--; }
    long z   = days + 719468;
    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned doe = (unsigned)(z - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int  y   = (int)yoe + (int)era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp  = (5 * doy + 2) / 153;
    int  d   = (int)(doy - (153 * mp + 2) / 5 + 1);
    int  m   = (int)mp + (mp < 10 ? 3 : -9);
    y += m <= 2;
    if (y < 0) y = 0;
    if (y > 9999) y = 9999;            /* bound %04d for -Wformat-trunc */
    if (m < 1 || m > 12 || d < 1 || d > 31) {
        m = 1; d = 1;                  /* unreachable for real inputs   */
    }
    snprintf(out, 24, "%04d-%02d-%02d %02ld:%02ld:%02ld",
             y, m, d, rem / 3600, (rem / 60) % 60, rem % 60);
}

static void test_drift(void)
{
    drift_reset();
    int64_t lo, hi;
    CHECK(!drift_map_utc(0, &lo, &hi), "no anchors -> unmapped");

    host_now_us = 10000;
    CHECK(drift_time_begin(1, 1000000, 10000, 42, 100) == ESP_OK,
          "exchange begin");
    drift_time_reply_tsp(1, 120);
    uint32_t unc = 0;
    anchor_result_t ar = drift_time_commit(1, 1050000, host_now_us, &unc);
    CHECK(ar == ANCHOR_EPOCH || ar == ANCHOR_OK, "first anchor accepted");
    CHECK(drift_anchor_count() == 1, "anchor stored");

    drift_time_begin(2, 2000000, 10000, 42, 200);
    drift_time_reply_tsp(2, 220);
    ar = drift_time_commit(2, 2400000, host_now_us, &unc); /* 400ms rtt */
    CHECK(ar == ANCHOR_RTT, "big rtt rejected");

    drift_time_begin(3, 3000000, 10000, 43, 300);
    drift_time_reply_tsp(3, 320);
    ar = drift_time_commit(3, 3050000, host_now_us, &unc);
    CHECK(ar == ANCHOR_EPOCH, "epoch change -> new segment");

    /* §10.4 caches a pending exchange for ≤5 s: reusing its id after
     * that must start a fresh exchange, not fail INVALID_STATE.      */
    CHECK(drift_time_begin(4, 4000000, 10000, 43, 1000) == ESP_OK,
          "begin 4");
    CHECK(drift_time_begin(4, 4000000, 10000, 43, 1500) ==
          ESP_ERR_INVALID_STATE, "same id inside window rejected");
    CHECK(drift_time_begin(4, 4000000, 10000, 43,
                           1000 + 6LL * 1000 * 1000) == ESP_OK,
          "expired pending entry does not block id reuse");

    /* A source above the qualified bound is still usable for best-effort
     * mapping; it must carry its honest uncertainty rather than being
     * silently clamped to 100 ms.                                      */
    drift_reset();
    CHECK(drift_time_begin(20, 20000000, 150000, 50, 400) == ESP_OK,
          "best-effort exchange begin");
    drift_time_reply_tsp(20, 420);
    ar = drift_time_commit(20, 20050000, host_now_us, &unc);
    CHECK(ar == ANCHOR_EPOCH || ar == ANCHOR_OK,
          "best-effort anchor accepted");
    CHECK(unc > 150000, "best-effort uncertainty preserved");
    CHECK(drift_map_utc(410, &lo, &hi) && hi - lo > 300000,
          "best-effort anchor maps with widened interval");
    drift_reset();

    /* Decreasing anchor uncertainty (b->uncertainty_us < a->uncertainty_us)
     * must interpolate linearly without uint32_t underflow wrapping.   */
    const int64_t Udec = 1700000000LL * 1000000LL;
    drift_test_anchor(100LL * 1000000, Udec + 100LL * 1000000, 45000, 60);
    drift_test_anchor(400LL * 1000000, Udec + 400LL * 1000000, 25000, 60);
    for (int i = 0; i <= 4; i++) {
        int64_t mono = (100LL + i * 75LL) * 1000000;
        int64_t want_mid = Udec + mono;
        int64_t want_half = 45000 - i * 5000;
        CHECK(drift_map_utc(mono, &lo, &hi) && hi >= lo,
              "decreasing-RTT anchor maps to ordered interval");
        int64_t mid = (lo + hi) / 2;
        int64_t half = (hi - lo) / 2;
        CHECK(mid >= want_mid - 2 && mid <= want_mid + 2,
              "decreasing-RTT anchor midpoint matches linear interp");
        CHECK(half >= want_half - 2 && half <= want_half + 2,
              "decreasing-RTT anchor half-width does not underflow");
    }

    /* Duplicate mono_us pair must not divide by zero in drift_map_utc.  */
    drift_reset();
    drift_test_anchor(500LL * 1000000, Udec + 500LL * 1000000, 30000, 61);
    drift_test_anchor(500LL * 1000000, Udec + 500LL * 1000000, 20000, 61);
    CHECK(drift_map_utc(500LL * 1000000, &lo, &hi) &&
          lo == Udec + 500LL * 1000000 - 30000 &&
          hi == Udec + 500LL * 1000000 + 30000,
          "equal-mono anchor pair returns finite anchor bounds");

    /* Estimator window inside a decreasing-RTT pair stays tight.        */
    drift_reset();
    drift_test_anchor(100LL * 1000000, Udec + 100LL * 1000000, 45000, 62);
    drift_test_anchor(400LL * 1000000, Udec + 400LL * 1000000, 25000, 62);
    {
        char ts_dec[32];
        const int64_t Ddec = 100;
        fmt_stamp((Udec / 1000000) + 140 + Ddec, ts_dec);
        ezs_entry_t dec_fs[1];
        dec_fs[0] = mk("20240103_220000_BRP.edf", 4096, ts_dec, false);
        drift_session_t s_dec;
        drift_sess_begin(&s_dec, 0, 0);
        memcpy(s_dec.day, "20240103", sizeof(s_dec.day));
        cat_init();
        cat_diff_t df_dec;
        cat_feed_day("20240103", dec_fs, 1, 150000000, &df_dec);
        drift_feed_scan(&s_dec, "20240103", dec_fs, 1, &df_dec,
                        150000000, 150050000);
        cat_feed_day("20240103", dec_fs, 1, 200000000, &df_dec);
        drift_feed_scan(&s_dec, "20240103", dec_fs, 1, &df_dec,
                        200000000, 200100000);
        int64_t w_dec = Udec + 200300000LL + Ddec * 1000000LL;
        fmt_stamp(((w_dec / 1000000) / 2) * 2, ts_dec);
        strcpy(dec_fs[0].timestamp_raw, ts_dec);
        dec_fs[0].size = 6144;
        cat_feed_day("20240103", dec_fs, 1, 200550000, &df_dec);
        drift_feed_scan(&s_dec, "20240103", dec_fs, 1, &df_dec,
                        200550000, 200650000);
        drift_sess_eval(&s_dec, 201000000);
        CHECK(s_dec.est_bound_valid,
              "decreasing-RTT transition produces valid bound");
        CHECK(s_dec.off_lo_us <= -Ddec * 1000000LL &&
              s_dec.off_hi_us >= -Ddec * 1000000LL,
              "decreasing-RTT transition bound contains offset");
        CHECK(s_dec.off_hi_us - s_dec.off_lo_us < 4000000LL,
              "decreasing-RTT transition bound stays tight (<4 s)");
    }
    drift_reset();

    /* ---- stamp parsing (U4): card rows are space-padded ---- */
    int64_t ms, ms2;
    CHECK(drift_stamp_parse("2026- 9-30   14: 9:52", &ms), "stamp parse");
    CHECK(drift_stamp_parse("2026-09-30 14:09:54", &ms2) &&
          ms2 - ms == 2, "stamp delta consistent");
    CHECK(!drift_stamp_parse("garbage", &ms), "bad stamp rejected");
    CHECK(!drift_stamp_parse("2026-13-30 14:09:54", &ms),
          "month out of range");
    CHECK(!drift_stamp_parse("2026-09-30 14:09:54x", &ms),
          "trailing junk rejected");

    /* ---- beacon classification (U3): sampled vs annotation ---- */
    CHECK(drift_beacon_class("20240103_220000_BRP.edf") == DRIFT_BC_BRP,
          "BRP beacon");
    CHECK(drift_beacon_class("20240103_220000_PLD.edf") == DRIFT_BC_PLD,
          "PLD beacon");
    CHECK(drift_beacon_class("20240103_220000_SA2.edf") == DRIFT_BC_SA2,
          "SA2 beacon");
    CHECK(drift_beacon_class("20240103_220000_CSL.edf") == DRIFT_BC_ANNOT,
          "CSL is annotation, not a beacon");
    CHECK(drift_beacon_class("20240103_220000_EVE.edf") == DRIFT_BC_ANNOT,
          "EVE is annotation");
    CHECK(drift_beacon_class("STR.edf") == DRIFT_BC_NONE, "none");

    /* ---- interval-intersection estimator (U4) ----
     * Anchors map mono -> utc = mono + U. The device clock is Ddev
     * seconds ahead, so a write at true instant w carries stamp
     * floor((U + w)/2s)*2 + Ddev. Scan bounds come from the catalog
     * diff (prev unchanged scan -> upper bound via changed response). */
    const int64_t U    = 1700000000LL * 1000000LL;   /* anchor utc base */
    const int64_t Ddev = 100;                        /* dev +100 s      */
    drift_test_anchor(0, U, 2000, 7);
    drift_test_anchor(900LL * 1000 * 1000,
                      U + 900LL * 1000 * 1000, 2000, 7);

    char ts[32];
    fmt_stamp((U / 1000000) + 200 + Ddev, ts);   /* stamp M0 visible at
                                                    * the baseline    */
    ezs_entry_t fs[1];
    fs[0] = mk("20240103_220000_BRP.edf", 4096, ts, false);

    drift_session_t s;
    drift_sess_begin(&s, 60000000, 300000);      /* C=60 s, J=0.3 s    */
    memcpy(s.day, "20240103", sizeof(s.day));

    cat_init();
    cat_diff_t df;

    /* baseline feed — folder not yet resident -> baseline, no events */
    cat_feed_day("20240103", fs, 1, 200000, &df);
    CHECK(df.changed && df.n_events == 0, "first feed is a baseline");
    drift_feed_scan(&s, "20240103", fs, 1, &df, 200000, 210000);
    CHECK(s.n_ev == 0 && s.beacon[0], "baseline picks beacon, no ev");

    /* unchanged scan sets the previous-observation bound             */
    cat_feed_day("20240103", fs, 1, 250000, &df);
    CHECK(!df.changed, "quiet listing");
    drift_feed_scan(&s, "20240103", fs, 1, &df, 250000000, 250300000);
    CHECK(s.n_ev == 0, "quiet -> no events");

    /* flush observed: stamp +60 s (write inside (250.3 s, 320.8 s])  */
    int64_t w = U + 300LL * 1000 * 1000 + Ddev * 1000000LL;
    fmt_stamp(((w / 1000000) / 2) * 2, ts);      /* FAT 2 s floor      */
    strcpy(fs[0].timestamp_raw, ts);
    fs[0].size = 6144;
    cat_feed_day("20240103", fs, 1, 320000, &df);
    CHECK(df.n_events == 1 && (df.ev[0].kind == CAT_EV_STAMP ||
          df.ev[0].kind == CAT_EV_GREW), "change produces an event");
    int added = drift_feed_scan(&s, "20240103", fs, 1, &df,
                                320300000LL, 320500000LL);
    CHECK(added == 1, "transition event appended");
    drift_sess_eval(&s, 321000000);
    CHECK(s.est_bound_valid, "one window gives a bound");
    CHECK(s.tier == ACC_APPROXIMATE, "single window -> approximate");
    /* offset must contain -Ddev (true-device, device is ahead)       */
    CHECK(s.off_lo_us / 1000 <= -Ddev * 1000 &&
          s.off_hi_us / 1000 >= -Ddev * 1000, "bound contains offset");
    /* U4.3: the stamp is [M, M+2) — lo subtracts M+2, hi subtracts
     * M. Asymmetry is the quantization term; verify both edges.
     * Expected edges computed from the live profile + session args. */
    {
        const drift_profile_t *p = drift_profile();
        int64_t M = ((w / 1000000) / 2) * 2 * 1000000;   /* stamp µs   */
        int64_t wlo = 250000000 - (int64_t)s.cache_bound_us
                    - (int64_t)p->latency_hi_us - (int64_t)s.jitter_us;
        int64_t whi = 320500000 - (int64_t)p->latency_lo_us
                    + (int64_t)s.jitter_us;
        int64_t elo = (U + wlo) - (M + 2000000);        /* win_lo−M+2 */
        int64_t ehi = (U + whi) - M;                    /* win_hi−M   */
        CHECK(s.off_lo_us <= elo + 50000 &&
              s.off_lo_us >= elo - 50000,
              "lo edge carries the +2 s stamp quant");
        CHECK(s.off_hi_us >= ehi - 50000 &&
              s.off_hi_us <= ehi + 50000,
              "hi edge uses M (not M+2)");
    }

    /* second independent window keeps narrowing the bound            */
    cat_feed_day("20240103", fs, 1, 380000, &df);
    drift_feed_scan(&s, "20240103", fs, 1, &df, 380000000, 380300000);
    w = U + 360LL * 1000 * 1000 + Ddev * 1000000LL;
    fmt_stamp(((w / 1000000) / 2) * 2, ts);
    strcpy(fs[0].timestamp_raw, ts);
    fs[0].size = 8192;
    cat_feed_day("20240103", fs, 1, 440000, &df);
    added = drift_feed_scan(&s, "20240103", fs, 1, &df,
                            440300000LL, 440500000LL);
    CHECK(added == 1 && s.n_ev == 2, "second transition");
    drift_sess_eval(&s, 441000000);
    CHECK(s.n_windows == 2, "two independent windows");
    CHECK(s.est_bound_valid &&
          s.off_lo_us / 1000 <= -Ddev * 1000 &&
          s.off_hi_us / 1000 >= -Ddev * 1000,
          "intersection still contains the true offset");
    int64_t half1 = s.off_hi_us - s.off_lo_us;
    CHECK(half1 > 0, "nonempty interval");

    /* backwards stamp -> segment split, never interpolated through   */
    fmt_stamp((U / 1000000) + 10, ts);           /* wildly old stamp   */
    strcpy(fs[0].timestamp_raw, ts);
    cat_feed_day("20240103", fs, 1, 500000, &df);
    added = drift_feed_scan(&s, "20240103", fs, 1, &df,
                            500300000LL, 500500000LL);
    drift_sess_eval(&s, 501000000);
    CHECK(s.flag_bits & DF_BACKWARD, "backwards stamp flagged");
    CHECK(s.n_splits >= 1 && s.n_segments >= 2, "segment split");

    /* empty intersection -> contradiction -> new segment. Cadence-
     * plausible stamps (small ddev vs dmono) that nevertheless cannot
     * coexist inside one offset bound — needs tight windows, so run
     * it under a characterized profile.                              */
    {
        drift_profile_t saved = *drift_profile();
        drift_profile_t tight = saved;
        tight.latency_lo_us = 0;
        tight.latency_hi_us = 500000;      /* 0.5 s                  */
        tight.stamp_channel_validated = true;
        drift_profile_set(&tight);

        drift_sess_begin(&s, 500000, 100000);   /* C=0.5 s, J=0.1 s  */
        memcpy(s.day, "20240103", sizeof(s.day));

        cat_init();
        fmt_stamp(U / 1000000 + 300, ts);
        strcpy(fs[0].timestamp_raw, ts);
        cat_feed_day("20240103", fs, 1, 200000, &df);
        drift_feed_scan(&s, "20240103", fs, 1, &df, 240000000, 240100000);

        /* quiet scan bound just ahead of event A                     */
        cat_feed_day("20240103", fs, 1, 250000, &df);
        drift_feed_scan(&s, "20240103", fs, 1, &df, 300000000, 300050000);

        /* event A: stamp U_s+400 -> offset ~-100 s, tight bound      */
        fmt_stamp(U / 1000000 + 400, ts);
        strcpy(fs[0].timestamp_raw, ts);
        cat_feed_day("20240103", fs, 1, 320000, &df);
        drift_feed_scan(&s, "20240103", fs, 1, &df, 301000000, 301050000);

        cat_feed_day("20240103", fs, 1, 380000, &df);
        drift_feed_scan(&s, "20240103", fs, 1, &df, 360000000, 360050000);

        /* event B: stamp +55 s over ~60 s mono — plausible cadence
         * but its offset interval sits ~5 s above A's bound          */
        fmt_stamp(U / 1000000 + 455, ts);
        strcpy(fs[0].timestamp_raw, ts);
        cat_feed_day("20240103", fs, 1, 440000, &df);
        drift_feed_scan(&s, "20240103", fs, 1, &df, 361000000, 361050000);

        drift_sess_eval(&s, 362000000);
        CHECK(s.flag_bits & DF_CONTRADICTION, "empty intersection flagged");
        CHECK(s.n_splits >= 1, "contradiction split the segment");
        CHECK(!(s.flag_bits & DF_STEP), "cadence stayed plausible");

        drift_profile_set(&saved);
    }

    /* beacon pick tracks the active session's file: two same-class
     * files in a day folder (stop/restart) -> the latest wins        */
    {
        ezs_entry_t two[2];
        char t1[32], t2[32];
        fmt_stamp(U / 1000000 + 100, t1);
        fmt_stamp(U / 1000000 + 200, t2);
        two[0] = mk("20240103_220000_BRP.edf", 4096, t1, false);
        two[1] = mk("20240103_230000_BRP.edf", 4096, t2, false);
        drift_session_t s2;
        drift_sess_begin(&s2, 60000000, 300000);
        memcpy(s2.day, "20240103", sizeof(s2.day));
        cat_init();
        cat_diff_t d2;
        cat_feed_day("20240103", two, 2, 200000, &d2);
        CHECK(drift_feed_scan(&s2, "20240103", two, 2, &d2,
                              200000, 210000) == 0, "baseline quiet");
        CHECK(!strcmp(s2.beacon, "20240103_230000_BRP.edf"),
              "picks the latest same-class file");
    }

    /* live-session feed on the singleton: two 60 s stamp deltas fit
     * the published cadence (update2 keeps the estimator stamp-first;
     * the polling schedule lives in the phase tracker)              */
    {
        drift_reset();
        drift_test_anchor(0, U, 2000, 7);
        drift_test_anchor(900LL * 1000 * 1000,
                          U + 900LL * 1000 * 1000, 2000, 7);
        drift_live_begin("20240103");
        drift_session_t *ls = drift_live();
        cat_init();
        cat_diff_t d3;
        char ts3[32];
        fmt_stamp(U / 1000000 + 300, ts3);
        ezs_entry_t f3[1] = { mk("20240103_220000_BRP.edf", 4096, ts3,
                                 false) };
        cat_feed_day("20240103", f3, 1, 200000, &d3);
        drift_feed_scan(ls, "20240103", f3, 1, &d3, 200000000, 200100000);
        cat_feed_day("20240103", f3, 1, 250000, &d3);
        drift_feed_scan(ls, "20240103", f3, 1, &d3, 260000000, 260100000);
        fmt_stamp(U / 1000000 + 360, ts3);       /* flush 1           */
        strcpy(f3[0].timestamp_raw, ts3);
        f3[0].size = 6144;
        cat_feed_day("20240103", f3, 1, 320000, &d3);
        drift_feed_scan(ls, "20240103", f3, 1, &d3, 320000000, 320100000);
        cat_feed_day("20240103", f3, 1, 380000, &d3);
        drift_feed_scan(ls, "20240103", f3, 1, &d3, 380000000, 380100000);
        fmt_stamp(U / 1000000 + 420, ts3);       /* flush 2           */
        strcpy(f3[0].timestamp_raw, ts3);
        f3[0].size = 8192;
        cat_feed_day("20240103", f3, 1, 440000, &d3);
        drift_feed_scan(ls, "20240103", f3, 1, &d3, 440000000, 440100000);
        drift_sess_eval(ls, 441000000);
        CHECK(ls->n_ev == 2 && ls->n_deltas == 2 &&
              ls->flush_period_ms == 60000,
              "two events, 60 s cadence fitted");
        drift_live_end(450000000);
        /* resume semantics (update2 §3.5): a closed same-day session
         * reactivates with its evidence; a different day must not    */
        CHECK(drift_last_closed() && !drift_live(),
              "ended session is retained-closed");
        CHECK(!drift_live_resume("20240104"), "different day: no resume");
        CHECK(drift_live_resume("20240103"), "same day resumes");
        CHECK(drift_live() && drift_live()->n_ev == 2 &&
              drift_live()->n_deltas == 2,
              "evidence kept across the gap");
        drift_live_end(460000000);
        CHECK(drift_live_resume("20240103"), "re-closed: resumes again");
        CHECK(drift_live() && drift_live()->n_ev == 2,
              "evidence still intact");
        CHECK(!drift_live_resume("20240103"), "while live: no-op");
        drift_live_end(470000000);
    }
}

/* ---------------- tiers, dense windows, SOT (U5/U6/U9) --------------
 * A *validated* profile shrinks the windows to the certified tier;
 * two independent windows inside the ±2 s gate -> ACCURATE -> the SOT
 * promotes and persists; NVS round-trip + corruption covered.       */
static void test_sot(void)
{
    drift_profile_t base = *drift_profile();   /* restore at the end   */
    drift_profile_t prof = base;
    prof.stamp_channel_validated = true;
    prof.cache_bound_us    = 500000;           /* 0.5 s                */
    prof.latency_lo_us     = 0;
    prof.latency_hi_us     = 500000;
    prof.jitter_us         = 100000;
    prof.accurate_half_us  = 2000000;
    prof.dev_rate_ppm      = 50;
    drift_profile_set(&prof);

    drift_reset();
    nvs_stub_reset();
    cat_init();
    drift_sot_invalidate();

    const int64_t U = 1700000000LL * 1000000LL;
    const int64_t D = 100;                     /* device +100 s ahead  */
    drift_test_anchor(0, U, 2000, 9);
    drift_test_anchor(900LL * 1000 * 1000,
                      U + 900LL * 1000 * 1000, 2000, 9);

    char ts[32];
    fmt_stamp(U / 1000000 + 200 + D, ts);
    ezs_entry_t fs[1] = { mk("20240103_220000_BRP.edf", 4096, ts, false) };
    cat_diff_t df;
    drift_session_t *ls;
    int64_t w;

    /* baseline: resident listing, no session yet                     */
    cat_feed_day("20240103", fs, 1, 200000000, &df);
    CHECK(df.n_events == 0, "baseline feed quiet");

    /* unchanged scan at 219.74 s — then the next flush               */
    cat_feed_day("20240103", fs, 1, 219740000, &df);
    /* mid-session join: the first changed listing opens the session —
     * sched gates on diff.n_events; reproduce that here             */
    w = U + 220LL * 1000 * 1000 + D * 1000000LL;
    fmt_stamp((w / 1000000 / 2) * 2, ts);
    strcpy(fs[0].timestamp_raw, ts);
    fs[0].size = 6144;
    cat_feed_day("20240103", fs, 1, 220240000, &df);
    CHECK(df.n_events == 1, "flush observed as catalog event");
    drift_live_begin("20240103");
    ls = drift_live();
    CHECK(ls != NULL, "live session open");
    /* first feed carries the event; the prev bound comes from the
     * catalog's prev_scan_us (219.74 s baseline scan) — U4.          */
    CHECK(drift_feed_scan(ls, "20240103", fs, 1, &df,
                          220240000, 220480000) == 1, "joined mid-run");
    drift_sess_eval(ls, 220500000);
    CHECK(ls->est_bound_valid, "bound from mid-session join");
    CHECK(ls->tier != ACC_ACCURATE, "one window can't be accurate");
    CHECK(ls->off_lo_us <= -D * 1000000 && ls->off_hi_us >= -D * 1000000,
          "window contains the true -100 s offset");

    /* second flush, same spacing -> two independent windows          */
    cat_feed_day("20240103", fs, 1, 279740000, &df);
    drift_feed_scan(ls, "20240103", fs, 1, &df, 279740000, 279980000);
    w = U + 280LL * 1000 * 1000 + D * 1000000LL;
    fmt_stamp((w / 1000000 / 2) * 2, ts);
    strcpy(fs[0].timestamp_raw, ts);
    fs[0].size = 8192;
    cat_feed_day("20240103", fs, 1, 280240000, &df);
    drift_feed_scan(ls, "20240103", fs, 1, &df, 280240000, 280480000);
    drift_sess_eval(ls, 280500000);
    CHECK(ls->n_windows == 2, "two independent windows");
    CHECK(ls->tier == ACC_ACCURATE, "accurate tier met");
    CHECK(ls->off_hi_us - ls->off_lo_us <= 4000000,
          "half-width <= 2 s gate");
    CHECK(ls->off_lo_us <= -D * 1000000 &&
          ls->off_hi_us >= -D * 1000000, "SOT interval correct");

    /* SOT promoted + persisted                                        */
    drift_sot_t sot;
    CHECK(drift_sot_view(&sot) && sot.valid, "SOT promoted");
    CHECK(sot.origin == DRIFT_SOT_SESSION, "SOT from live session");
    CHECK(sot.accuracy_half_ms <= 2000, "SOT inside gate");

    /* update3: recomputation alone does not displace persisted
     * history. The same slot changes only on a materially tighter or
     * non-overlapping bound, not merely because it is newer.          */
    int64_t comp1 = sot.computed_at_ms;
    drift_sess_eval(ls, 282000000);
    CHECK(drift_sot_view(&sot) && sot.computed_at_ms == comp1,
          "same-width re-eval does not supersede");
    drift_sess_eval(ls, 281500000);          /* older fit instant     */
    CHECK(drift_sot_view(&sot) && sot.computed_at_ms == comp1,
          "older eval never displaces SOT");

    CHECK(drift_sot_dirty(), "SOT dirty before commit");
    CHECK(drift_sot_commit(true, 281000000) == ESP_OK, "SOT persisted");
    CHECK(!drift_sot_dirty(), "clean after commit");

    /* NVS round-trip: reload gives the same value, origin = NVS       */
    CHECK(drift_sot_load() == ESP_OK, "SOT reloads");
    CHECK(drift_sot_view(&sot) && sot.origin == DRIFT_SOT_NVS &&
          sot.clock_drift_ms <= -99000 && sot.clock_drift_ms >= -104000,
          "reloaded SOT matches");

    /* corrupt blob -> rejected, never a fabricated value              */
    nvs_stub_corrupt("drift_sot_q");
    drift_sot_invalidate();
    CHECK(drift_sot_load() != ESP_OK, "corrupt SOT rejected");
    CHECK(!drift_sot_view(&sot), "no SOT after corrupt+invalidate");

    /* freeze outside therapy: a closed session's eval cannot promote —
     * (the live-end eval itself may promote; the frozen SOT survives) */
    drift_live_end(290000000);
    CHECK(drift_live() == NULL, "session closed");
    drift_sot_invalidate();
    drift_sess_eval(drift_last(), 300000000);
    CHECK(!drift_sot_view(&sot), "closed session cannot promote SOT");

    /* GET_DRIFT envelope pieces: the closed session's record stays
     * published (observation_closed), carries the accurate tier and
     * bound; the SOT JSON carries origin + persisted_seq             */
    drift_record_t pub;
    CHECK(drift_pub_get(&pub) && pub.observation_closed,
          "closed record stays published");
    char jb[3072];
    CHECK(drift_estimate_json(&pub, jb, sizeof(jb)) > 0 &&
          json_valid(jb) &&
          strstr(jb, "\"accuracy_tier\":\"accurate\"") &&
          strstr(jb, "\"estimate_state\":\"validated\"") &&
          strstr(jb, "\"clock_drift_ms\":-") &&
          strstr(jb, "\"files\":[{"),
          "estimate JSON carries the accurate bound");
    /* SOT view is empty post-invalidate — simulate the stored value  */
    drift_sot_t sim = { .valid = true, .clock_drift_ms = -100000,
                        .lo_ms = -101900, .hi_ms = -98100,
                        .accuracy_half_ms = 1900,
                        .computed_at_ms = U / 1000 + 280000,
                        .reference_at_ms = U / 1000 + 280200,
                        .persisted_seq = 7, .origin = DRIFT_SOT_NVS };
    CHECK(drift_sot_json(&sim, jb, sizeof(jb)) > 0 &&
          json_valid(jb) &&
          strstr(jb, "\"origin\":\"nvs\"") &&
          strstr(jb, "\"persisted_seq\":7"),
          "SOT JSON carries origin+seq");
    /* empty combo: no session ever -> pub invalid -> estimate null   */
    drift_reset();
    CHECK(!drift_pub_get(NULL), "no session -> estimate null");

    /* Best-effort anchors (>100 ms source bound) may produce a usable
     * provisional SOT, but must not satisfy the qualified tier.       */
    drift_reset();
    nvs_stub_reset();
    cat_init();
    drift_sot_invalidate();
    drift_test_anchor(0, U, 150000, 11);
    drift_test_anchor(900LL * 1000 * 1000,
                      U + 900LL * 1000 * 1000, 150000, 11);
    fmt_stamp(U / 1000000 + 200 + D, ts);
    fs[0] = mk("20240103_220000_BRP.edf", 4096, ts, false);
    cat_feed_day("20240103", fs, 1, 200000000, &df);
    cat_feed_day("20240103", fs, 1, 219740000, &df);
    w = U + 220LL * 1000 * 1000 + D * 1000000LL;
    fmt_stamp((w / 1000000 / 2) * 2, ts);
    strcpy(fs[0].timestamp_raw, ts);
    fs[0].size = 6144;
    cat_feed_day("20240103", fs, 1, 220240000, &df);
    drift_live_begin("20240103");
    ls = drift_live();
    drift_feed_scan(ls, "20240103", fs, 1, &df, 220240000, 220480000);
    cat_feed_day("20240103", fs, 1, 279740000, &df);
    drift_feed_scan(ls, "20240103", fs, 1, &df, 279740000, 279980000);
    w = U + 280LL * 1000 * 1000 + D * 1000000LL;
    fmt_stamp((w / 1000000 / 2) * 2, ts);
    strcpy(fs[0].timestamp_raw, ts);
    fs[0].size = 8192;
    cat_feed_day("20240103", fs, 1, 280240000, &df);
    drift_feed_scan(ls, "20240103", fs, 1, &df, 280240000, 280480000);
    cat_feed_day("20240103", fs, 1, 339740000, &df);
    drift_feed_scan(ls, "20240103", fs, 1, &df, 339740000, 339980000);
    w = U + 340LL * 1000 * 1000 + D * 1000000LL;
    fmt_stamp((w / 1000000 / 2) * 2, ts);
    strcpy(fs[0].timestamp_raw, ts);
    fs[0].size = 10240;
    cat_feed_day("20240103", fs, 1, 340240000, &df);
    drift_feed_scan(ls, "20240103", fs, 1, &df, 340240000, 340480000);
    drift_sess_eval(ls, 340500000);
    CHECK(ls->tier == ACC_APPROXIMATE, "best-effort anchor not accurate");
    CHECK(ls->flag_bits & DF_ANCHOR_BEST, "best-effort anchor flagged");
    CHECK(!drift_sot_view(&sot), "best-effort anchor cannot qualify");
    CHECK(drift_sot_best(&sot) && sot.quality == DRIFT_Q_PROVISIONAL,
          "best-effort provisional SOT available");

    drift_profile_set(&base);        /* restore the build profile     */
}

/* ---------------- update3: filename candidates + SOT tiers -------- */

static void feed_quiet(const char *day, ezs_entry_t *fs, int n,
                       cat_diff_t *df, int64_t req_us, int64_t resp_us,
                       drift_session_t *s)
{
    cat_feed_day(day, fs, n, req_us, df);
    drift_feed_scan(s, day, fs, n, df, req_us, resp_us);
}

static void test_update3(void)
{
    drift_profile_t base = *drift_profile();
    const int64_t F = 1704319200LL * 1000000LL;  /* 2024-01-03 22:00Z */
    char ts[32];
    cat_diff_t df;
    drift_sot_t sot;

    CHECK(drift_filename_local("20240103_220000_BRP.edf",
                               &(int64_t){0}), "filename parses");
    CHECK(!drift_filename_local("20240103_246000_BRP.edf",
                                &(int64_t){0}), "bad filename rejected");

    drift_reset();
    nvs_stub_reset();
    cat_init();
    drift_sot_invalidate();
    drift_profile_t p = base;
    p.cache_bound_us = 0;
    p.jitter_us = 0;
    p.latency_lo_us = 0;
    p.latency_hi_us = 0;
    p.dev_rate_ppm = 100;
    p.stamp_channel_validated = false;
    p.filename_encoding = DRIFT_ENC_TRUNCATED;
    p.filename_origin_bounded = true;
    p.fname_create_lo_us = 0;
    p.fname_create_hi_us = 500000;
    p.filename_periodic_bounded = true;
    p.fname_period_lo_us = 0;
    p.fname_period_hi_us = 500000;
    p.filename_create_validated = false;
    p.filename_periodic_validated = false;
    drift_profile_set(&p);
    drift_timezone_set("UTC0", true);
    drift_test_anchor(0, F, 1000, 21);
    drift_test_anchor(900LL * 1000 * 1000, F + 900LL * 1000 * 1000,
                      1000, 21);

    /* Creation candidate: one bounded file-appearance event supplies a
     * displayable filename-origin estimate, separate from the mtime
     * fallback.                                                        */
    {
        drift_session_t s;
        drift_sess_begin(&s, 0, 0);
        memcpy(s.day, "20240103", sizeof(s.day));
        cat_feed_day("20240103", NULL, 0, 10000000, &df);
        drift_feed_scan(&s, "20240103", NULL, 0, &df,
                        10000000, 10200000);
        fmt_stamp(F / 1000000, ts);
        ezs_entry_t fs[1] = {
            mk("20240103_220000_BRP.edf", 4096, ts, false)
        };
        cat_feed_day("20240103", fs, 1, 10500000, &df);
        CHECK(df.n_events == 1 && df.ev[0].kind == CAT_EV_NEW,
              "appearance is a creation event");
        CHECK(drift_feed_scan(&s, "20240103", fs, 1, &df,
                              10500000, 10700000) == 1,
              "creation evidence appended");
        drift_sess_eval(&s, 10800000);
        CHECK(s.n_create_ev == 1, "creation candidate observed");
        CHECK(s.preferred_source == DRIFT_SRC_FNAME_CREATE,
              "narrower creation source selected");
        drift_record_t rec;
        CHECK(drift_pub_get(&rec) && rec.candidates[1].available,
              "creation candidate published");
        CHECK(!rec.candidates[2].available &&
              strstr(rec.candidates[2].reason, "no_periodic_event"),
              "periodic candidate has explicit reason");
        char jb[4096];
        CHECK(drift_estimate_json(&rec, jb, sizeof(jb)) > 0 &&
              json_valid(jb) &&
              strstr(jb, "\"preferred_source\":\"filename_creation\"") &&
              strstr(jb, "filename_creation_interval_ms"),
              "candidate JSON emitted");
    }

    /* Beacon swaps start a new filename-origin generation. Older create
     * events remain valid mtime history, but must not be re-scored
     * against the new filename. This guards the observed same-day
     * stop/restart case that otherwise produces source_disagreement.   */
    {
        drift_session_t s;
        drift_sess_begin(&s, 0, 0);
        memcpy(s.day, "20240103", sizeof(s.day));
        cat_init();
        cat_feed_day("20240103", NULL, 0, 10000000, &df);
        drift_feed_scan(&s, "20240103", NULL, 0, &df,
                        10000000, 10200000);

        fmt_stamp(F / 1000000, ts);
        ezs_entry_t one[1] = {
            mk("20240103_220000_BRP.edf", 4096, ts, false)
        };
        cat_feed_day("20240103", one, 1, 10500000, &df);
        drift_feed_scan(&s, "20240103", one, 1, &df,
                        10500000, 10700000);

        fmt_stamp(F / 1000000 + 600, ts);
        ezs_entry_t two[2] = {
            mk("20240103_220000_BRP.edf", 4096, ts, false),
            mk("20240103_221000_BRP.edf", 4096, ts, false)
        };
        strcpy(two[0].timestamp_raw, ts);
        cat_feed_day("20240103", two, 2, 20000000, &df);
        drift_feed_scan(&s, "20240103", two, 2, &df,
                        20000000, 20200000);
        drift_sess_eval(&s, 20300000);
        CHECK(s.n_ev == 2 && s.n_create_ev == 1,
              "beacon swap keeps only same-generation filename evidence");
        CHECK(s.ev[0].fname_gen != s.ev[1].fname_gen,
              "events record their filename generation");
        CHECK(!(s.flag_bits & DF_SOURCE_DISAGREE),
              "old filename origin cannot poison new source selection");
        CHECK(s.create_lo_us <= s.create_hi_us,
              "creation candidate remains ordered");
    }

    /* Periodic filename candidate: each transition must resolve to one
     * cycle by intersecting the filename/period model with its mtime
     * bin; an inconsistent stamp makes the candidate unavailable.      */
    {
        drift_session_t s;
        drift_sess_begin(&s, 0, 0);
        memcpy(s.day, "20240103", sizeof(s.day));
        cat_init();
        fmt_stamp(F / 1000000, ts);
        ezs_entry_t fs[1] = {
            mk("20240103_220000_BRP.edf", 4096, ts, false)
        };
        cat_feed_day("20240103", fs, 1, 0, &df);
        drift_feed_scan(&s, "20240103", fs, 1, &df, 0, 200000);
        feed_quiet("20240103", fs, 1, &df, 59000000, 59200000, &s);
        fmt_stamp(F / 1000000 + 60, ts);
        strcpy(fs[0].timestamp_raw, ts);
        fs[0].size = 6144;
        cat_feed_day("20240103", fs, 1, 59800000, &df);
        drift_feed_scan(&s, "20240103", fs, 1, &df,
                        59800000, 60000000);
        feed_quiet("20240103", fs, 1, &df, 119000000, 119200000, &s);
        fmt_stamp(F / 1000000 + 120, ts);
        strcpy(fs[0].timestamp_raw, ts);
        fs[0].size = 8192;
        cat_feed_day("20240103", fs, 1, 119800000, &df);
        drift_feed_scan(&s, "20240103", fs, 1, &df,
                        119800000, 120000000);
        drift_sess_eval(&s, 120100000);
        CHECK(s.n_periodic_ev == 2 && s.periodic_cycle_valid,
              "periodic cycles resolved");
        CHECK(s.preferred_source == DRIFT_SRC_FNAME_PERIODIC,
              "periodic filename source selected");
        CHECK(s.off_lo_us <= 0 && s.off_hi_us >= 0,
              "periodic bound contains true offset");

        fmt_stamp(F / 1000000 + 125, ts);       /* no 60 s cycle match */
        strcpy(fs[0].timestamp_raw, ts);
        cat_feed_day("20240103", fs, 1, 125400000, &df);
        drift_feed_scan(&s, "20240103", fs, 1, &df,
                        125400000, 125600000);
        drift_sess_eval(&s, 125700000);
        CHECK(s.flag_bits & DF_CYCLE_AMBIG,
              "cycle ambiguity flagged");
        CHECK(!s.periodic_cycle_valid &&
              s.preferred_source == DRIFT_SRC_MTIME,
              "ambiguous periodic candidate cannot win");
    }

    /* Provisional SOT: three distinct mtime windows inside ±5 s persist
     * without touching the qualified slot. Failed writes stay dirty.   */
    {
        drift_profile_t q = p;
        q.filename_periodic_bounded = false;
        drift_profile_set(&q);
        drift_reset();
        nvs_stub_reset();
        cat_init();
        drift_sot_invalidate();
        drift_timezone_set("UTC0", true);
        drift_test_anchor(0, F, 1000, 22);
        drift_test_anchor(900LL * 1000 * 1000,
                          F + 900LL * 1000 * 1000, 1000, 22);
        drift_live_begin("20240103");
        drift_session_t *ls = drift_live();
        fmt_stamp(F / 1000000, ts);
        ezs_entry_t fs[1] = {
            mk("20240103_220000_BRP.edf", 4096, ts, false)
        };
        cat_feed_day("20240103", fs, 1, 0, &df);
        drift_feed_scan(ls, "20240103", fs, 1, &df, 0, 200000);
        for (int i = 1; i <= 3; i++) {
            int64_t rq = i * 60000000LL - 200000;
            feed_quiet("20240103", fs, 1, &df, rq, rq + 200000, ls);
            fmt_stamp(F / 1000000 + i * 60, ts);
            strcpy(fs[0].timestamp_raw, ts);
            fs[0].size = 4096 + i * 2048;
            cat_feed_day("20240103", fs, 1, rq + 800000, &df);
            drift_feed_scan(ls, "20240103", fs, 1, &df,
                            rq + 800000, rq + 1000000);
        }
        drift_sess_eval(ls, 181000000);
        CHECK(ls->n_windows >= 3 && ls->n_segments == 1,
              "three distinct provisional windows");
        CHECK(!drift_sot_view(&sot), "qualified SOT absent");
        CHECK(drift_sot_slot_view(DRIFT_SOT_PROVISIONAL, &sot) &&
              sot.quality == DRIFT_Q_PROVISIONAL,
              "provisional SOT offered");
        CHECK(drift_sot_best(&sot) &&
              sot.quality == DRIFT_Q_PROVISIONAL,
              "best view returns provisional explicitly");

        int64_t alo, ahi;
        int64_t w0 = sot.hi_ms - sot.lo_ms;
        CHECK(drift_sot_apply(&sot, sot.ref_mono_us + 8LL * 3600 * 1000000,
                              &alo, &ahi), "SOT can be re-referenced");
        /* 8 h at 100 ppm widens ~2.88 s per edge (+ extrapolation
         * slack), not the arbitrary thousands the old units bug gave  */
        CHECK(ahi - alo >= w0 + 5500 && ahi - alo <= w0 + 6500,
              "rate uncertainty expands persisted bound");

        nvs_stub_fail_writes(1);
        CHECK(drift_sot_commit(true, 182000000) != ESP_OK &&
              drift_sot_dirty(), "failed SOT write remains dirty");
        CHECK(drift_sot_commit(true, 183000000) == ESP_OK &&
              !drift_sot_dirty(), "SOT retry persists");
        CHECK(drift_sot_slot_view(DRIFT_SOT_PROVISIONAL, &sot) &&
              sot.persisted_seq == 1, "persisted seq advances once");
        CHECK(drift_sot_load() == ESP_OK &&
              drift_sot_slot_view(DRIFT_SOT_PROVISIONAL, &sot) &&
              sot.freshness_unknown,
              "restored record starts freshness-unknown");
        CHECK(!drift_sot_apply(&sot, 184000000, &alo, &ahi),
              "restored record not applicable before fresh anchor");

        /* Same session now qualifies: provisional remains separate.    */
        q.stamp_channel_validated = true;
        drift_profile_set(&q);
        drift_sess_eval(ls, 185000000);
        CHECK(drift_sot_view(&sot) &&
              sot.quality == DRIFT_Q_QUALIFIED,
              "qualified SOT is separate");
        CHECK(drift_sot_slot_view(DRIFT_SOT_PROVISIONAL, &sot) &&
              sot.quality == DRIFT_Q_PROVISIONAL,
              "provisional slot retained");
        CHECK(drift_sot_commit(true, 186000000) == ESP_OK,
              "qualified record persists separately");
    }

    /* Legacy v1 migration: the old single accurate blob becomes a
     * freshness-unknown qualified record, then serializes as v2.       */
    {
        typedef struct __attribute__((packed)) {
            uint32_t magic;
            uint8_t version, rsv[3];
            uint32_t seq;
            int64_t drift_ms, lo_ms, hi_ms, half_ms, comp_ms, ref_ms;
            char fw[24];
            uint32_t crc32;
        } old_sot_t;
        old_sot_t old;
        memset(&old, 0, sizeof(old));
        old.magic = 0x534F5431u;
        old.version = 1;
        old.seq = 9;
        old.drift_ms = -100000;
        old.lo_ms = -101000;
        old.hi_ms = -99000;
        old.half_ms = 1000;
        old.comp_ms = F / 1000 + 1000;
        old.ref_ms = F / 1000 + 1000;
        strcpy(old.fw, "ezs-test");
        old.crc32 = esp_crc32_le(0, (const uint8_t *)&old,
                                 offsetof(old_sot_t, crc32));
        drift_sot_invalidate();
        CHECK(nvs_set_blob(settings_nvs_metadata(), "drift_sot",
                           &old, sizeof(old)) == ESP_OK, "seed legacy SOT");
        CHECK(drift_sot_load() == ESP_OK &&
              drift_sot_slot_view(DRIFT_SOT_QUALIFIED, &sot) &&
              sot.quality == DRIFT_Q_QUALIFIED &&
              sot.freshness_unknown && sot.stale && !sot.applicable &&
              (sot.assumptions & DRIFT_A_LEGACY_MODEL),
              "v1 migrates only as stale history");
        CHECK(drift_sot_commit(true, 187000000) == ESP_OK,
              "migrated SOT serializes as v2");
    }

    /* Update-7 default profile: dev_rate_ppm == 100, BRP odd-second
     * filename_periodic intersected with FAT32 mtime beats the ±1 s
     * quantization floor on both AS11 and AS10 (+1 s lag), while
     * non-BRP beacons (PLD) are skipped cleanly with beacon_not_brp.
     * Pinned ev0 creation evidence also survives rolling eviction. */
    drift_profile_set(&base);
    CHECK(base.dev_rate_ppm == 100 && base.model_rev == 6 &&
          base.filename_encoding == DRIFT_ENC_TRUNCATED,
          "default profile reflects update-7 accuracy settings");
    {
        drift_reset();
        drift_timezone_set("UTC0", true);
        drift_test_anchor(0, F, 1000, 23);
        drift_test_anchor(900LL * 1000 * 1000, F + 900LL * 1000 * 1000,
                          1000, 23);

        /* Case A: AS11 odd-second BRP (22:00:03), flush at true 63.3 s
         * -> FAT stamp truncated to even second 62 (22:01:02).       */
        drift_session_t s;
        drift_sess_begin(&s, 0, 0);
        memcpy(s.day, "20240103", sizeof(s.day));
        cat_init();
        fmt_stamp(F / 1000000 + 2, ts);
        ezs_entry_t brp[1] = {
            mk("20240103_220003_BRP.edf", 4096, ts, false)
        };
        cat_feed_day("20240103", brp, 1, 10000000, &df);
        drift_feed_scan(&s, "20240103", brp, 1, &df, 10000000, 10050000);
        feed_quiet("20240103", brp, 1, &df, 63200000, 63250000, &s);
        fmt_stamp(F / 1000000 + 62, ts);
        strcpy(brp[0].timestamp_raw, ts);
        brp[0].size = 6144;
        cat_feed_day("20240103", brp, 1, 63400000, &df);
        drift_feed_scan(&s, "20240103", brp, 1, &df, 63400000, 63450000);
        drift_sess_eval(&s, 63500000);
        CHECK(s.periodic_cycle_valid, "AS11 odd-second BRP periodic valid");
        CHECK(s.preferred_source == DRIFT_SRC_FNAME_PERIODIC,
              "BRP mtime ∩ fname_periodic beats mtime width");
        CHECK(s.off_lo_us <= 0 && s.off_hi_us >= 0,
              "AS11 narrowed BRP bound contains true offset");
        CHECK((s.off_hi_us - s.off_lo_us) / 2000 < 1000,
              "AS11 odd-second BRP breaks the +-1000 ms FAT floor");

        /* Case B: AS10 odd-second BRP (22:00:03) with +1 s flush lag:
         * flush at true 64.2 s -> FAT stamp 64 (22:01:04).           */
        drift_sess_begin(&s, 0, 0);
        memcpy(s.day, "20240103", sizeof(s.day));
        cat_init();
        fmt_stamp(F / 1000000 + 2, ts);
        brp[0] = mk("20240103_220003_BRP.edf", 4096, ts, false);
        cat_feed_day("20240103", brp, 1, 10000000, &df);
        drift_feed_scan(&s, "20240103", brp, 1, &df, 10000000, 10050000);
        feed_quiet("20240103", brp, 1, &df, 64100000, 64150000, &s);
        fmt_stamp(F / 1000000 + 64, ts);
        strcpy(brp[0].timestamp_raw, ts);
        brp[0].size = 6144;
        cat_feed_day("20240103", brp, 1, 64300000, &df);
        drift_feed_scan(&s, "20240103", brp, 1, &df, 64300000, 64350000);
        drift_sess_eval(&s, 64400000);
        CHECK(s.periodic_cycle_valid, "AS10 +1s lag BRP periodic valid");
        CHECK(s.off_lo_us <= 0 && s.off_hi_us >= 0,
              "AS10 narrowed BRP bound contains true offset");
        CHECK((s.off_hi_us - s.off_lo_us) / 2000 < 1000,
              "AS10 odd-second BRP breaks the +-1000 ms FAT floor");

        /* Case C: non-BRP (PLD) beacon does not apply BRP periodic bounds */
        drift_sess_begin(&s, 0, 0);
        memcpy(s.day, "20240103", sizeof(s.day));
        cat_init();
        fmt_stamp(F / 1000000 + 2, ts);
        ezs_entry_t pld[1] = {
            mk("20240103_220003_PLD.edf", 4096, ts, false)
        };
        cat_feed_day("20240103", pld, 1, 10000000, &df);
        drift_feed_scan(&s, "20240103", pld, 1, &df, 10000000, 10050000);
        feed_quiet("20240103", pld, 1, &df, 60000000, 60050000, &s);
        fmt_stamp(F / 1000000 + 60, ts);
        strcpy(pld[0].timestamp_raw, ts);
        cat_feed_day("20240103", pld, 1, 60300000, &df);
        drift_feed_scan(&s, "20240103", pld, 1, &df, 60300000, 60350000);
        drift_sess_eval(&s, 60400000);
        drift_record_t rec_pld;
        CHECK(!s.periodic_cycle_valid && s.preferred_source == DRIFT_SRC_MTIME,
              "non-BRP beacon skips BRP periodic bounds");
        CHECK(drift_pub_get(&rec_pld) && !rec_pld.candidates[2].available &&
              !strcmp(rec_pld.candidates[2].reason, "beacon_not_brp"),
              "non-BRP beacon reports beacon_not_brp reason");

        /* Case D: pinned s->ev0 survives rolling eviction past DRIFT_EV_CAP */
        drift_test_anchor(3600LL * 1000 * 1000,
                          F + 3600LL * 1000 * 1000, 1000, 23);
        drift_sess_begin(&s, 0, 0);
        memcpy(s.day, "20240103", sizeof(s.day));
        cat_init();
        cat_feed_day("20240103", NULL, 0, 100000, &df);
        drift_feed_scan(&s, "20240103", NULL, 0, &df, 100000, 150000);
        fmt_stamp(F / 1000000, ts);
        brp[0] = mk("20240103_220000_BRP.edf", 4096, ts, false);
        cat_feed_day("20240103", brp, 1, 500000, &df);
        CHECK(drift_feed_scan(&s, "20240103", brp, 1, &df, 500000, 550000) == 1,
              "ev0 creation event fed");
        for (int i = 1; i <= DRIFT_EV_CAP + 5; i++) {
            int64_t rq = (int64_t)i * 60000000LL;
            feed_quiet("20240103", brp, 1, &df, rq - 200000, rq, &s);
            fmt_stamp(F / 1000000 + i * 60, ts);
            strcpy(brp[0].timestamp_raw, ts);
            brp[0].size = 4096 + i * 512;
            cat_feed_day("20240103", brp, 1, rq + 200000, &df);
            drift_feed_scan(&s, "20240103", brp, 1, &df,
                            rq + 200000, rq + 250000);
        }
        int64_t eval_t = (int64_t)(DRIFT_EV_CAP + 5) * 60000000LL + 300000LL;
        drift_sess_eval(&s, eval_t);
        drift_record_t rec_ev0;
        CHECK(s.ev_dropped == 6 && s.n_create_ev == 1,
              "pinned ev0 still produces creation candidate after eviction");
        CHECK(s.create_lo_us <= 0 && s.create_hi_us >= 0,
              "post-eviction ev0 creation interval contains true offset");
        CHECK(drift_pub_get(&rec_ev0) && rec_ev0.candidates[1].available,
              "post-eviction creation candidate stays published");
    }

    drift_timezone_set("UTC0", true);
    drift_profile_set(&base);
}

/* ---------------- update4: measured intervals + model identity ----
 * The estimator must expose the actual ESP request endpoints and may
 * widen only for explicit cache/visibility terms — never by subtracting
 * the measured HTTP service time a second time.                     */
static void test_update4(void)
{
    drift_profile_t base = *drift_profile();
    drift_profile_t p = base;
    p.model_rev = 71;
    p.cache_bound_us = 0;
    p.cache_policy = DRIFT_CACHE_ASSUMED_ZERO;
    p.latency_lo_us = 0;
    p.latency_hi_us = 0;
    p.visibility_policy = DRIFT_VIS_ASSUMED_IMMEDIATE;
    p.jitter_us = 0;
    p.dev_rate_ppm = 50;
    p.stamp_channel_validated = false;
    p.filename_origin_bounded = false;
    p.filename_periodic_bounded = false;
    drift_profile_set(&p);

    drift_reset();
    nvs_stub_reset();
    cat_init();
    drift_sot_invalidate();
    const int64_t U = 1700000000LL * 1000000LL;
    const int64_t D = 100;               /* device +100 s             */
    drift_test_anchor(0, U, 1000, 31);
    drift_test_anchor(900LL * 1000 * 1000,
                      U + 900LL * 1000 * 1000, 1000, 31);
    drift_live_begin("20240103");
    drift_session_t *ls = drift_live();

    char ts[32];
    fmt_stamp(U / 1000000 + 300 + D, ts);
    ezs_entry_t fs[1] = {
        mk("20240103_220000_BRP.edf", 4096, ts, false)
    };
    cat_diff_t df;
    cat_feed_day("20240103", fs, 1, 100000, &df);
    CHECK(drift_feed_scan(ls, "20240103", fs, 1, &df,
                          100000, 120000) == 0, "baseline scan");

    cat_feed_day("20240103", fs, 1, 180000, &df);
    CHECK(drift_feed_scan(ls, "20240103", fs, 1, &df,
                          180000, 210000) == 0, "unchanged scan");

    fmt_stamp(U / 1000000 + 360 + D, ts);
    strcpy(fs[0].timestamp_raw, ts);
    fs[0].size = 6144;
    cat_feed_day("20240103", fs, 1, 260000, &df);
    CHECK(drift_feed_scan(ls, "20240103", fs, 1, &df,
                          260000, 300000) == 1, "transition scan");
    drift_sess_eval(ls, 310000);
    CHECK(ls->n_ev == 1 && ls->obs_seq == 1 &&
          ls->obs_diag[0].unch_req_us == 180000 &&
          ls->obs_diag[0].unch_resp_us == 210000 &&
          ls->obs_diag[0].chg_req_us == 260000 &&
          ls->obs_diag[0].chg_resp_us == 300000,
          "raw request endpoints retained");

    /* Zero residual delay: offset edges are the actual [unchanged
     * request start, changed response end] minus the 2 s stamp bin.
     * Neither HTTP duration is subtracted again.                    */
    int64_t M = (U / 1000000 + 360 + D) * 1000000LL;
    int64_t exp_lo = U + 180000 - 1000 - (M + 2000000);
    int64_t exp_hi = U + 300000 + 1000 - M;
    CHECK(ls->off_lo_us == exp_lo && ls->off_hi_us == exp_hi,
          "measured endpoints used without double counting");

    /* Raw events recompute when the timing model changes.            */
    drift_profile_t wider = p;
    wider.model_rev = 72;
    wider.latency_hi_us = 500000;
    wider.visibility_policy = DRIFT_VIS_BOUNDED;
    drift_profile_set(&wider);
    drift_sess_eval(ls, 320000);
    CHECK(ls->off_lo_us == exp_lo - 500000 &&
          ls->off_hi_us == exp_hi,
          "model revision changes recompute raw evidence");

    drift_record_t rec;
    char jb[6144];
    CHECK(drift_pub_get(&rec) && rec.model_rev == 72 &&
          rec.cache_policy == DRIFT_CACHE_ASSUMED_ZERO &&
          rec.visibility_policy == DRIFT_VIS_BOUNDED &&
          rec.n_observations == 1,
          "published model provenance");
    CHECK(drift_estimate_json(&rec, jb, sizeof(jb)) > 0 &&
          json_valid(jb) &&
          strstr(jb, "\"timing_model\"") &&
          strstr(jb, "\"recent_observations\"") &&
          strstr(jb, "\"changed_service_us\":40000") &&
          strstr(jb, "\"visibility_utc_ms\""),
          "observation JSON is replayable");

    /* A persisted record from an incompatible model remains visible as
     * history but is stale/inapplicable — it must not become truth.   */
    typedef struct __attribute__((packed)) {
        uint32_t magic;
        uint8_t version, quality, source, encoding, stale, rsv1[3];
        uint32_t seq, model_rev;
        uint64_t assumptions;
        uint16_t observations, rsv2;
        int64_t drift_ms, lo_ms, hi_ms, half_ms, comp_ms, ref_ms;
        uint32_t cache_us;
        int32_t latency_lo_us, latency_hi_us;
        uint32_t jitter_us, rate_ppm;
        int32_t fname_lo_us, fname_hi_us;
        int64_t period_us;
        char reason[24], fw[24];
        uint32_t crc32;
    } sot_v2_test_t;
    sot_v2_test_t b;
    memset(&b, 0, sizeof(b));
    b.magic = 0x534F5431u;
    b.version = 2;
    b.quality = DRIFT_Q_PROVISIONAL;
    b.source = DRIFT_SRC_MTIME;
    b.seq = 7;
    b.model_rev = 71;              /* active model is now 72         */
    b.rsv1[0] = DRIFT_CACHE_ASSUMED_ZERO;
    b.rsv1[1] = DRIFT_VIS_ASSUMED_IMMEDIATE;
    b.observations = 3;
    b.drift_ms = -100000;
    b.lo_ms = -102000;
    b.hi_ms = -98000;
    b.half_ms = 2000;
    b.comp_ms = U / 1000 + 1000;
    b.ref_ms = U / 1000 + 1000;
    b.latency_hi_us = 0;
    b.rate_ppm = 50;
    b.period_us = 60000000;
    strcpy(b.reason, "test_model");
    strcpy(b.fw, "ezs-test");
    b.crc32 = esp_crc32_le(0, (const uint8_t *)&b,
                           offsetof(sot_v2_test_t, crc32));
    CHECK(nvs_set_blob(settings_nvs_metadata(), "drift_sot_p",
                       &b, sizeof(b)) == ESP_OK, "seed old-model SOT");
    CHECK(drift_sot_load() == ESP_OK, "old-model blob loads");
    drift_sot_t sot;
    CHECK(drift_sot_slot_view(DRIFT_SOT_PROVISIONAL, &sot) &&
          sot.model_rev == 71 && sot.stale && !sot.applicable,
          "model-revision mismatch is inapplicable");
    int64_t alo, ahi;
    CHECK(!drift_sot_apply(&sot, 400000, &alo, &ahi),
          "incompatible persisted model cannot be applied");

    /* Runtime invalidation is semantic, not only a revision-number
     * check: changing the residual bound under the same model_rev
     * still makes an existing SOT inapplicable.                    */
    sot_v2_test_t good = b;
    good.seq = 8;
    good.model_rev = 72;
    good.rsv1[0] = DRIFT_CACHE_ASSUMED_ZERO;
    good.rsv1[1] = DRIFT_VIS_BOUNDED;
    good.stale = 0;
    good.encoding = wider.filename_encoding;
    good.latency_hi_us = 500000;
    good.rate_ppm = 50;
    good.fname_lo_us = (int32_t)wider.fname_create_lo_us;
    good.fname_hi_us = (int32_t)wider.fname_create_hi_us;
    good.crc32 = esp_crc32_le(0, (const uint8_t *)&good,
                              offsetof(sot_v2_test_t, crc32));
    CHECK(nvs_set_blob(settings_nvs_metadata(), "drift_sot_p",
                       &good, sizeof(good)) == ESP_OK,
          "seed compatible SOT");
    CHECK(drift_sot_load() == ESP_OK, "compatible blob loads");
    drift_test_anchor(901LL * 1000 * 1000,
                      U + 901LL * 1000 * 1000, 1000, 31);
    CHECK(drift_sot_slot_view(DRIFT_SOT_PROVISIONAL, &sot) &&
          !sot.stale && sot.applicable,
          "matching model is applicable after an anchor");
    drift_profile_t same_rev = wider;
    same_rev.latency_hi_us = 400000;
    drift_profile_set(&same_rev);
    CHECK(drift_sot_slot_view(DRIFT_SOT_PROVISIONAL, &sot) &&
          sot.stale && !sot.applicable,
          "same-revision semantic change invalidates SOT");

    drift_profile_set(&base);
    drift_timezone_set("UTC0", true);
}

/* ---------------- update6: rolling evidence + fallback ------------
 * Bounded rolling transitions (32), a latest-completed-session NVS
 * fallback, and the read-time current-vs-aged-fallback selector.     */

static void test_update6(void)
{
    drift_profile_t base = *drift_profile();
    drift_profile_t p = base;
    p.stamp_channel_validated = false;
    p.cache_bound_us = 0;
    p.jitter_us = 0;
    p.latency_lo_us = 0;
    p.latency_hi_us = 0;
    p.dev_rate_ppm = 50;
    p.filename_origin_bounded = false;
    p.filename_periodic_bounded = false;
    drift_profile_set(&p);

    const int64_t U = 1700000000LL * 1000000LL;
    const int64_t D = 100;                    /* device +100 s        */
    char ts[32];
    cat_diff_t df;
    drift_sel_t sel;
    drift_sot_t fbr;
    int64_t now = 0;

    /* ---- rolling window: evidence past the old 96-stop behavior --- */
    drift_reset();
    nvs_stub_reset();
    cat_init();
    drift_sot_invalidate();
    drift_timezone_set("UTC0", true);
    drift_test_anchor(0, U, 2000, 41);
    drift_test_anchor(3600LL * 1000 * 1000,
                      U + 3600LL * 1000 * 1000, 2000, 41);
    drift_live_begin("20240103");
    drift_session_t *ls = drift_live();

    /* file appears between scans -> creation event pins session start */
    cat_feed_day("20240103", NULL, 0, 100000, &df);
    drift_feed_scan(ls, "20240103", NULL, 0, &df, 100000, 120000);
    fmt_stamp(U / 1000000 + 200 + D, ts);
    ezs_entry_t fs[1] = { mk("20240103_220000_BRP.edf", 4096, ts, false) };
    cat_feed_day("20240103", fs, 1, 200000, &df);
    CHECK(drift_feed_scan(ls, "20240103", fs, 1, &df,
                          200000, 220000) == 1, "creation event fed");

    /* 150 flush transitions ≈ 2.5 h — well past the old 96-stop and
     * the 32-event rolling window                                   */
    for (int i = 1; i <= 150; i++) {
        int64_t rq = (int64_t)i * 60000000;
        feed_quiet("20240103", fs, 1, &df, rq - 200000, rq, ls);
        fmt_stamp(U / 1000000 + 200 + D + i * 60, ts);
        strcpy(fs[0].timestamp_raw, ts);
        fs[0].size = 4096 + i * 512;
        cat_feed_day("20240103", fs, 1, rq + 600000, &df);
        CHECK(drift_feed_scan(ls, "20240103", fs, 1, &df,
                              rq + 600000, rq + 800000) == 1,
              "transition fed past old cap");
        now = rq + 800000;
    }
    drift_sess_eval(ls, now);
    CHECK(ls->n_ev == DRIFT_EV_CAP, "rolling window saturates, not stop");
    CHECK(ls->ev_total == 151 && ls->ev_dropped == 151 - DRIFT_EV_CAP,
          "planned evictions counted separately");
    CHECK(!(ls->flag_bits & DF_EV_OVERFLOW),
          "planned eviction is not an overflow flag");
    CHECK(ls->have_ev0, "session-start bound survives eviction");
    CHECK(ls->est_bound_valid, "estimate valid after the old cap");
    /* stamps encode device time U_s+300+60i vs true U+60i -> -300 s  */
    CHECK(ls->off_lo_us <= -300000000 && ls->off_hi_us >= -300000000,
          "rolling estimate still contains true offset");

    /* ---- session-end save: usable final -> fallback replaced ------- */
    int64_t fb_half0;
    CHECK(drift_finalize_fallback(now), "good final estimate saved");
    CHECK(drift_fallback_view(&fbr) &&
          fbr.quality == DRIFT_Q_PROVISIONAL &&
          fbr.accuracy_half_ms <= DRIFT_SAVE_GOOD_MS,
          "fallback record retained");
    fb_half0 = fbr.accuracy_half_ms;

    /* fresh current evidence always wins over a stored fallback      */
    CHECK(drift_select(now, &sel) && sel.valid &&
          sel.origin == DRIFT_SEL_CURRENT &&
          !strcmp(sel.reason, "current_good_enough") &&
          sel.fb_present,
          "fresh current estimate selected");

    /* ---- persist + reboot: freshness gate, then usable fallback ---- */
    CHECK(drift_sot_commit(true, now) == ESP_OK, "fallback persisted");
    drift_live_end(now);
    drift_reset();                    /* reboot: anchors + RAM gone    */
    CHECK(drift_sot_load() == ESP_OK &&
          drift_fallback_view(&fbr) && fbr.freshness_unknown &&
          fbr.origin == DRIFT_SOT_NVS,
          "fallback restores freshness-unknown");
    int64_t later = now + 3600LL * 1000 * 1000;   /* +1 h, <36 h TTL   */
    CHECK(drift_select(later, &sel) && sel.fb_present &&
          !sel.fb_eligible,
          "unanchored fallback is not eligible");
    drift_test_anchor(0, U, 2000, 42);
    drift_test_anchor(3600LL * 1000 * 1000,
                      U + 3600LL * 1000 * 1000, 2000, 42);
    CHECK(drift_select(later, &sel) && sel.valid &&
          sel.origin == DRIFT_SEL_FALLBACK &&
          !strcmp(sel.reason, "no_current_candidate") &&
          sel.half_ms == fbr.accuracy_half_ms + DRIFT_FB_ALLOW_MS,
          "aged fallback supplies the correction at adjusted width");
    CHECK(sel.fb_age_ms >= 3000000, "fallback age reported");

    /* a too-old fallback expires: move decision past the 36 h TTL    */
    int64_t past = now + 37LL * 3600 * 1000 * 1000;
    CHECK(drift_select(past, &sel) && !sel.valid &&
          !strcmp(sel.reason, "no_usable_correction"),
          "expired fallback reports no usable correction");

    /* ---- save semantics: wider NEW final still replaces ------------- */
    drift_live_begin("20240103");
    ls = drift_live();
    cat_feed_day("20240103", NULL, 0, past, &df);
    drift_feed_scan(ls, "20240103", NULL, 0, &df, past, past + 200000);
    fmt_stamp(U / 1000000 + 200 + D + past / 1000000, ts);
    fs[0] = mk("20240103_230000_BRP.edf", 4096, ts, false);
    cat_feed_day("20240103", fs, 1, past + 400000, &df);
    drift_feed_scan(ls, "20240103", fs, 1, &df,
                    past + 400000, past + 420000);
    for (int i = 1; i <= 3; i++) {
        int64_t rq = past + (int64_t)i * 60000000;
        feed_quiet("20240103", fs, 1, &df, rq - 200000, rq, ls);
        fmt_stamp(U / 1000000 + 200 + D + past / 1000000 + i * 60, ts);
        strcpy(fs[0].timestamp_raw, ts);
        fs[0].size = 4096 + i * 512;
        cat_feed_day("20240103", fs, 1, rq + 600000, &df);
        drift_feed_scan(ls, "20240103", fs, 1, &df,
                        rq + 600000, rq + 800000);
        now = rq + 800000;
    }
    drift_sess_eval(ls, now);
    CHECK(ls->n_windows >= 3 && ls->est_bound_valid,
          "second session produced usable estimate");
    /* force a wider final width than the stored fallback's            */
    int64_t mid = (ls->off_lo_us + ls->off_hi_us) / 2;
    if (fb_half0 >= 1800) {          /* keep the test width ordered    */
        ls->off_lo_us = mid - (fb_half0 + 400) * 1000;
        ls->off_hi_us = mid + (fb_half0 + 400) * 1000;
    } else {
        ls->off_lo_us = mid - 1900000;
        ls->off_hi_us = mid + 1900000;
    }
    int64_t want_half = (ls->off_hi_us - ls->off_lo_us) / 2000;
    CHECK(drift_finalize_fallback(now + 200000000),
          "session-tail evidence saves inside the OUT envelope");
    CHECK(!drift_finalize_fallback(now + DRIFT_FIN_REF_MAX_US + 10000000),
          "genuinely aged reference is never saved (§12.6)");
    CHECK(drift_finalize_fallback(now),
          "wider final estimate still saves");
    CHECK(drift_fallback_view(&fbr) &&
          fbr.accuracy_half_ms >= want_half - 1,
          "latest completed session replaced regardless of width");
    int64_t fb_ref = fbr.reference_at_ms;
    int64_t saved_lo = ls->off_lo_us, saved_hi = ls->off_hi_us;
    int64_t ref = ls->ref_mono_us, aligned_mid = mid / 1000 * 1000;
    ls->off_lo_us = aligned_mid - 1300000;
    ls->off_hi_us = aligned_mid + 1300000;
    CHECK(drift_finalize_fallback(ref + 295000000),
          "295 s post-beacon OUT delay saves inside 360 s envelope");
    CHECK(drift_fallback_view(&fbr) && fbr.reference_at_ms == fb_ref &&
          fbr.ref_mono_us == ref,
          "295 s finalize preserves the actual measurement reference");
    ls->off_lo_us = aligned_mid - 1800000;
    ls->off_hi_us = aligned_mid + 1800000;
    CHECK(drift_select(ref + DRIFT_CUR_REF_MAX_US, &sel) &&
          sel.cur_fresh, "live reference exactly 180 s old is fresh");
    CHECK(drift_select(ref + DRIFT_CUR_REF_MAX_US + 1, &sel) &&
          !sel.cur_fresh, "finalize allowance does not extend live freshness");
    CHECK(drift_finalize_fallback(ref + DRIFT_FIN_REF_MAX_US),
          "final reference exactly 360 s old is accepted");
    CHECK(drift_fallback_view(&fbr) && fbr.reference_at_ms == fb_ref &&
          fbr.ref_mono_us == ref,
          "delayed finalize preserves the actual measurement reference");
    CHECK(drift_sot_commit(true, now) == ESP_OK, "boundary save committed");
    drift_sot_t saved_fb = fbr;
    CHECK(drift_fallback_view(&saved_fb), "snapshot committed fallback");
    CHECK(!drift_finalize_fallback(ref + DRIFT_FIN_REF_MAX_US + 1),
          "final reference just beyond 360 s is rejected");
    CHECK(!drift_finalize_fallback(ref - 1),
          "future measurement reference is rejected");
    CHECK(drift_fallback_view(&fbr) &&
          !memcmp(&saved_fb, &fbr, sizeof(fbr)) && !drift_sot_dirty(),
          "age rejection leaves committed fallback and dirty state unchanged");
    int64_t widening = (DRIFT_FIN_REF_MAX_US * drift_profile()->dev_rate_ppm +
                        999999999LL) / 1000000000LL;
    ls->off_lo_us = aligned_mid - (DRIFT_SAVE_GOOD_MS - widening) * 1000;
    ls->off_hi_us = aligned_mid + (DRIFT_SAVE_GOOD_MS - widening) * 1000;
    CHECK(drift_finalize_fallback(ref + DRIFT_FIN_REF_MAX_US),
          "effective final half-width exactly 2000 ms is accepted");
    CHECK(drift_fallback_view(&saved_fb), "snapshot width-boundary fallback");
    ls->off_lo_us -= 1000;
    ls->off_hi_us += 1000;
    CHECK(!drift_finalize_fallback(ref + DRIFT_FIN_REF_MAX_US),
          "elapsed-time widening above 2000 ms rejects age-eligible evidence");
    CHECK(drift_fallback_view(&fbr) && !memcmp(&saved_fb, &fbr, sizeof(fbr)),
          "width rejection does not refresh old fallback");
    ls->off_lo_us = saved_lo;
    ls->off_hi_us = saved_hi;
    CHECK(drift_finalize_fallback(now), "restore wider-final test candidate");

    /* ---- commit failure: dirty survives, bounded retry, success ---- */
    CHECK(drift_sot_commit(true, now) == ESP_OK && !drift_sot_dirty(),
          "pre-test commit flushes every slot");
    CHECK(drift_finalize_fallback(now), "candidate accepted again");
    nvs_stub_fail_writes(1);            /* only fb is dirty -> fb fails */
    CHECK(drift_sot_commit(true, now) != ESP_OK,
          "failed fb commit surfaces");
    CHECK(drift_sot_dirty(), "fb record stays dirty after failure");
    CHECK(drift_fallback_view(&fbr) && fbr.dirty &&
          fbr.reference_at_ms == fb_ref,
          "failed commit keeps original reference");
    CHECK(drift_sot_commit(false, now + 5000000) == ESP_OK &&
          drift_sot_dirty(),
          "same-minute retry is deferred, still dirty");
    CHECK(drift_sot_commit(false, now + 61000000) == ESP_OK &&
          !drift_sot_dirty(),
          "bounded retry persists and clears dirty");

    /* ---- card version text is diagnostic-only (TODO.md appendix) --- *
     * s_card_fw keeps 23 chars; a longer stable response previously
     * mismatched every hourly probe and burned persisted records.      */
    const char *xml = "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
                      "<version>9.9.9</version>";        /* >23 chars  */
    char want_fw[24];
    strncpy(want_fw, xml, sizeof(want_fw) - 1);
    want_fw[sizeof(want_fw) - 1] = '\0';
    drift_card_fw_note(xml);
    drift_card_fw_note("<other response/>");             /* differing  */
    drift_card_fw_note(xml);                             /* back again */
    drift_card_fw_note("");
    drift_card_fw_note(NULL);
    CHECK(drift_fallback_view(&fbr) && !fbr.stale && !fbr.dirty &&
          fbr.reference_at_ms == fb_ref,
          "version text never invalidates the fallback");
    CHECK(drift_select(now, &sel) && sel.valid &&
          sel.origin == DRIFT_SEL_CURRENT,
          "version notes leave selection usable");
    CHECK(drift_finalize_fallback(now) &&
          drift_fallback_view(&fbr) &&
          !strcmp(fbr.card_fw, want_fw),
          "non-empty version kept as provenance only");

    /* ---- below the save gate the old record is kept untouched ------ */
    ls->off_lo_us = mid - 2600000;   /* usable provisional, > 2 s gate */
    ls->off_hi_us = mid + 2600000;
    CHECK(!drift_finalize_fallback(now), "below save gate keeps old");
    CHECK(drift_fallback_view(&fbr) &&
          fbr.reference_at_ms == fb_ref,
          "old fallback age is never refreshed");

    /* ---- read-time selector margins --------------------------------- */
    /* fallback adjusted = stored half + 1000 ms                       */
    ls->off_lo_us = mid - 4400000;   /* current ~4.4 s half            */
    ls->off_hi_us = mid + 4400000;
    CHECK(drift_select(now, &sel) && sel.valid &&
          sel.origin == DRIFT_SEL_FALLBACK &&
          !strcmp(sel.reason, "fallback_materially_better"),
          "materially better aged fallback wins");
    ls->off_lo_us = mid - 3300000;   /* current ~3.3 s: comparable     */
    ls->off_hi_us = mid + 3300000;
    CHECK(drift_select(now, &sel) && sel.valid &&
          sel.origin == DRIFT_SEL_CURRENT &&
          !strcmp(sel.reason, "current_fresher_or_comparable"),
          "comparable current preferred over aged fallback");

    /* model incompatibility on restore marks the record ineligible   */
    drift_sot_commit(true, now);
    drift_profile_t bad = p;
    bad.model_rev++;
    drift_profile_set(&bad);
    drift_reset();
    CHECK(drift_sot_load() == ESP_OK &&
          drift_fallback_view(&fbr) && fbr.stale,
          "incompatible model marks fallback stale");
    drift_test_anchor(0, U, 2000, 43);
    CHECK(drift_select(now, &sel) && !sel.fb_eligible,
          "stale fallback is never selected");
    drift_profile_set(&p);

    /* corrupt fallback blob -> ignored, never fabricated             */
    drift_reset();
    nvs_stub_corrupt("drift_fb");
    drift_sot_invalidate();
    drift_sot_load();
    CHECK(!drift_fallback_view(&fbr),
          "corrupt fallback blob rejected");

    drift_live_end(now);
    drift_profile_set(&base);
}

/* ---------------- phase tracker (update2 §3) --------------------
 * Drive the tracker over a synthetic 60 s flush at a fixed phase and
 * a 240 ms service time. A pull "executes" at its due instant; the
 * observation is a transition iff the next pending flush became
 * visible at or before the response end.                            */

static int64_t sim_svc_us  = 240000;
static int64_t sim_fl_next;             /* next flush instant        */
static int64_t sim_period  = 60000000;

static bool sim_pull(phase_t *p, int64_t now)
{
    int64_t due, gap;
    if (!phase_due(p, now, sim_svc_us, &due, &gap) || due > now) {
        return false;
    }
    phase_submitted(p);
    int64_t resp = due + sim_svc_us;
    bool tr = sim_fl_next <= resp;
    if (tr) sim_fl_next += sim_period;
    phase_obs(p, due, resp, tr);
    return true;
}

static void sim_run(phase_t *p, int64_t *now, int64_t until)
{
    int guard = 0;
    while (*now < until && guard++ < 4000) {
        if (sim_pull(p, *now)) continue;
        int64_t due, gap;
        if (phase_due(p, *now, sim_svc_us, &due, &gap) && due > *now) {
            *now = due;                       /* sleep until due     */
        } else {
            *now += 1000000;                  /* idle                */
        }
    }
}

static void test_phase(void)
{
    phase_t p;
    phase_init(&p);
    phase_config(&p, &(phase_cfg_t){ .watch_gap_us = 5000000,
                                     .rate_ppm = 500, .enabled = true,
                                     .refine = false });

    int64_t due, gap;
    CHECK(!phase_due(&p, 0, sim_svc_us, &due, &gap),
          "untracked -> nothing due");

    /* flushes become visible at 13.7 s, then every 60 s            */
    sim_fl_next = 13700000;
    phase_track(&p, "20240103", false);          /* WATCH            */
    int64_t now = 0;

    /* WATCH at 5 s spacing brackets the first flush ~5 s wide      */
    sim_run(&p, &now, 30000000);
    CHECK(p.st == PH_WATCH, "no session -> stays watching");
    CHECK(p.n_brackets == 1, "watch bracket recorded");
    CHECK(p.last_br_hi_us - p.last_br_lo_us <= 6000000 &&
          p.last_br_hi_us - p.last_br_lo_us >= 5000000,
          "watch bracket ~5 s + service");

    /* session opens: the seeded bracket jumps straight to NARROW1  */
    phase_track(&p, "20240103", true);
    CHECK(p.st == PH_NARROW1, "session + bracket -> narrow1");

    /* cycle 2: 2 s grid narrows the bracket, -> NARROW2            */
    sim_run(&p, &now, 105000000);
    CHECK(p.st == PH_NARROW2 && p.n_brackets == 2, "narrow1 -> narrow2");
    CHECK(p.last_br_hi_us - p.last_br_lo_us < 3000000,
          "narrow1 bracket ~2 s + service");

    /* cycle 3: 0.8 s grid -> VERNIER                               */
    sim_run(&p, &now, 170000000);
    CHECK(p.st == PH_VERNIER && p.n_brackets == 3, "narrow2 -> vernier");
    CHECK(p.last_br_hi_us - p.last_br_lo_us < 1600000,
          "narrow2 bracket ~0.8 s + service");

    /* cycle 4: shifted grid -> MAINTAIN (refine disabled)          */
    sim_run(&p, &now, 240000000);
    CHECK(p.st == PH_MAINTAIN && p.n_brackets == 4,
          "vernier -> maintain");

    /* steady maintenance keeps bracketing every cycle              */
    sim_run(&p, &now, 360000000);
    CHECK(p.st == PH_MAINTAIN && p.n_brackets >= 5,
          "maintain brackets each cycle");
    printf("  phase: P=[%lld,%lld] pred=[%lld,%lld] iunc=%lld\n",
           (long long)p.per_lo_us, (long long)p.per_hi_us,
           (long long)p.pred_lo_us, (long long)p.pred_hi_us,
           (long long)p.iunc_us);
    CHECK(p.period_us > 55000000 && p.period_us < 65000000,
          "period bound contains ~60 s");
    CHECK(p.iunc_us < 6000000, "prediction tightened below watch level");
    CHECK(!p.n_misses, "no misses on a stable phase");

    /* flush stops: the next armed window closes quiet -> HUNT      */
    int64_t held = sim_fl_next;
    sim_fl_next = INT64_MAX;
    sim_run(&p, &now, 500000000);
    CHECK(p.st == PH_HUNT && p.n_misses == 1, "miss -> hunt");
    CHECK(!strcmp(phase_reacq_name(p.reacq_reason), "miss"),
          "miss reason remains visible until recovery");

    /* flush resumes shifted +20 s: HUNT brackets it at 5 s and the
     * ladder restarts                                               */
    sim_fl_next = held + 20000000;
    sim_run(&p, &now, 700000000);
    CHECK(p.n_brackets >= 5, "reacquired after the phase jump");
    CHECK(p.st != PH_WATCH && p.st != PH_HUNT,
          "ladder re-entered after reacquire");
    CHECK(!strcmp(phase_reacq_name(p.reacq_reason), "none"),
          "accepted recovery clears the miss reason");

    /* beacon swap must not reuse the old file's phase              */
    phase_reacquire(&p);
    CHECK(p.st == PH_HUNT && !p.n_obs && !p.mark_us,
          "beacon swap resets the fit");
    CHECK(!strcmp(phase_reacq_name(p.reacq_reason), "beacon_swap"),
          "beacon swap reason is visible before a new bracket");
    phase_obs(&p, 710000000, 710240000, false);
    CHECK(!strcmp(phase_reacq_name(p.reacq_reason), "beacon_swap"),
          "unchanged observation does not clear recovery reason");
    phase_obs(&p, 715000000, 715240000, true);
    CHECK(!strcmp(phase_reacq_name(p.reacq_reason), "none"),
          "accepted new-beacon bracket clears recovery reason");

    /* day change resets everything                                 */
    phase_track(&p, "20240104", false);
    CHECK(p.st == PH_WATCH && !p.n_brackets &&
          !strcmp(p.day, "20240104"), "day change resets");

    /* a >15 s bracket is a phase inconsistency, not evidence       */
    phase_track(&p, "20240104", true);
    phase_obs(&p, 1000000, 1240000, false);
    phase_obs(&p, 3000000, 3240000, true);     /* 2 s bracket        */
    CHECK(p.st == PH_NARROW1 && p.n_brackets == 1, "narrow1 armed");
    CHECK(!strcmp(phase_reacq_name(p.reacq_reason), "none"),
          "accepted day-change bracket clears the reason");
    /* consumed bound -> fresh unchanged, then a transition whose
     * bracket spans a whole cycle: the phase model was wrong       */
    phase_obs(&p, 10000000, 10240000, false);  /* unch at 10 s       */
    phase_obs(&p, 75000000, 75240000, true);   /* w=65 s             */
    CHECK(p.st == PH_HUNT && p.n_misses >= 1,
          "oversized bracket -> reacquire");
    CHECK(!strcmp(phase_reacq_name(p.reacq_reason), "wide_bracket"),
          "rejected wide bracket keeps its failure reason");

    /* failed pulls count toward the window: deterministic miss     */
    phase_track(&p, "20240105", true);
    phase_obs(&p, 1000000, 1240000, false);
    phase_obs(&p, 3000000, 3240000, true);
    CHECK(p.st == PH_NARROW1, "ladder armed again");
    /* exhaust the armed window with failures — every due pull is
     * submitted then fails; the last one closes the window         */
    int64_t t2 = 59000000;
    int g2 = 0;
    while (p.st == PH_NARROW1 && t2 < 200000000 && g2++ < 4000) {
        int64_t d2, gp;
        phase_due(&p, t2, sim_svc_us, &d2, &gp);
        if (d2 > t2) { t2 = d2; continue; }
        if (p.armed && p.pull_sent < p.pull_total) {
            phase_submitted(&p);
            phase_fail(&p, t2);
        }
        t2 += 50000;
    }
    CHECK(p.st == PH_HUNT, "all-failed window -> miss -> hunt");

    /* profile kill-switch: tracking disabled pins to fixed polls   */
    phase_track(&p, "20240105", true);
    phase_obs(&p, 1000000, 1240000, false);
    phase_obs(&p, 3000000, 3240000, true);
    phase_config(&p, &(phase_cfg_t){ .watch_gap_us = 5000000,
                                     .enabled = false });
    CHECK(phase_due(&p, 80000000, sim_svc_us, &due, &gap) &&
          gap == 0, "disabled -> fixed watch spacing");
    phase_t disabled;
    phase_init(&disabled);
    phase_track(&disabled, "20240105", true);
    phase_config(&disabled, &(phase_cfg_t){ .watch_gap_us = 5000000,
                                          .enabled = false });
    phase_obs(&disabled, 1000000, 1240000, false);
    phase_obs(&disabled, 3000000, 3240000, true);
    CHECK(!strcmp(phase_reacq_name(disabled.reacq_reason), "disabled"),
          "accepted bracket does not hide the disabled-model reason");
    phase_config(&disabled, &(phase_cfg_t){ .watch_gap_us = 5000000,
                                          .enabled = true });
    phase_obs(&disabled, 61000000, 61240000, false);
    phase_obs(&disabled, 63000000, 63240000, true);
    CHECK(!strcmp(phase_reacq_name(disabled.reacq_reason), "none"),
          "enabled-model recovery clears the disabled reason");

    /* update6: with refinement enabled the ladder ends in sustained
     * REFINE2 — a centered 0.5 s cluster every cycle for the whole
     * therapy duration, never the coarser long-term MAINTAIN.       */
    phase_init(&p);
    phase_config(&p, &(phase_cfg_t){ .watch_gap_us = 5000000,
                                     .rate_ppm = 500, .enabled = true,
                                     .refine = true });
    sim_fl_next = 13700000;
    phase_track(&p, "20240106", true);
    now = 0;
    sim_run(&p, &now, 420000000);
    CHECK(p.st == PH_REFINE2, "ladder ends in sustained refine2");
    CHECK(p.n_brackets >= 5, "ladder + refine brackets collected");
    uint32_t b0 = p.n_brackets;
    sim_run(&p, &now, now + 11LL * 60000000);
    CHECK(p.st == PH_REFINE2, "refine2 persists across many cycles");
    CHECK(p.n_brackets >= b0 + 8,
          "refine2 keeps bracketing every cycle");
    CHECK(!p.n_misses, "no misses under sustained refinement");
    CHECK(p.spacing_us >= 500000,
          "sustained spacing never below the 500 ms floor");
    CHECK(p.pull_total >= 3, "cluster covers >= 3 starts");
    /* the cluster centers on each next-cycle prediction: its arm
     * instant tracks the predicted update, not a frozen offset      */
    int64_t m0 = p.mark_us;
    sim_run(&p, &now, now + 70000000);
    CHECK(p.mark_us > m0, "prediction keeps moving with the card phase");

    /* PH_REFINE2 symmetric vernier shift rotates 0 -> 1 -> 2 -> 0 across
     * consecutive brackets (-160 ms, 0, +160 ms) while covering [pred]. */
    int seen_shifts[3] = {0, 0, 0};
    uint32_t m_before = p.n_misses;
    for (int cyc = 0; cyc < 3; cyc++) {
        uint8_t si = (uint8_t)(p.shift_idx % 3);
        int64_t expected_shift = si == 0 ? -160000 : (si == 1 ? 0 : 160000);
        p.armed = false;
        int64_t pre_arm = p.pred_lo_us - 500000 - sim_svc_us / 2 + expected_shift - 10;
        if (now < pre_arm) {
            sim_run(&p, &now, pre_arm);
        }
        phase_due(&p, now, sim_svc_us, &due, &gap);
        CHECK(due == pre_arm + 10 || p.armed,
              "refine2 arm/grid honors symmetric vernier shift");
        seen_shifts[si]++;
        sim_run(&p, &now, now + 62000000);
    }
    CHECK(seen_shifts[0] && seen_shifts[1] && seen_shifts[2],
          "refine2 rotates through all three vernier offsets");
    CHECK(p.n_misses == m_before, "vernier shift causes zero misses");

    /* coverage needing more than the pull cap falls back explicitly —
     * never a silently truncated edge                                 */
    p.pred_hi_us = p.pred_lo_us + 6000000;   /* widen the declared fit */
    p.armed = false;
    now = p.pred_lo_us + 1;
    phase_due(&p, now, sim_svc_us, &due, &gap);
    CHECK(p.st == PH_HUNT, "over-cap coverage -> reacquire");

    /* flush phase moves: refine2 still tracks, in both directions    */
    phase_init(&p);
    phase_config(&p, &(phase_cfg_t){ .watch_gap_us = 5000000,
                                     .rate_ppm = 500, .enabled = true,
                                     .refine = true });
    sim_fl_next = 13700000;
    phase_track(&p, "20240107", true);
    now = 0;
    sim_run(&p, &now, 420000000);
    CHECK(p.st == PH_REFINE2, "refine2 reached for shift test");
    sim_fl_next += 1500000;            /* card flush moved +1.5 s      */
    uint32_t m0n = p.n_misses;
    sim_run(&p, &now, now + 200000000);
    CHECK(p.st != PH_WATCH,
          "tracker follows the moved phase");
    (void)m0n;
}

static void test_edf(void)
{
    /* synthetic 2-signal EDF header — no patient data, spec fixtures  */
    static uint8_t h[256 * 3];
    memset(h, ' ', sizeof(h));
    memcpy(h, "0       ", 8);
    memcpy(h + 168, "01.02.24", 8);         /* 2024-02-01             */
    memcpy(h + 176, "23.45.56", 8);         /* 23:45:56 local         */
    memcpy(h + 184, "     768", 8);         /* 256*(1+2)              */
    memcpy(h + 236, "      -1", 8);         /* continuous             */
    memcpy(h + 244, "      60", 8);         /* 60 s records           */
    memcpy(h + 252, "   2", 4);
    /* samples-per-record array at 256 + 216*ns = 256+432 = 688       */
    memcpy(h + 688, "    3600", 8);
    memcpy(h + 696, "      60", 8);

    edf_hdr_t e;
    CHECK(edf_hdr_parse(h, sizeof(h), &e), "edf parse");
    CHECK(e.header_bytes == 768, "H=768");
    CHECK(e.record_bytes == (3600 + 60) * 2, "R=7320");
    CHECK(e.record_duration_s == 60, "D=60");
    CHECK(e.n_signals == 2, "ns=2");
    CHECK(e.n_records == -1, "continuous records");
    /* 2024-02-01 23:45:56 as days since 2000-01-01:
     * 24y*365 + 6 leaps + 31 (Jan) = 8797                            */
    CHECK(e.start_local_s == 8797 * 86400 + 23 * 3600 + 45 * 60 + 56,
          "start local seconds");

    edf_hdr_t bad;
    CHECK(!edf_hdr_parse(h, 200, &bad), "truncated rejected");
    h[252] = '9';                            /* ns=9 -> H mismatch    */
    CHECK(!edf_hdr_parse(h, sizeof(h), &bad), "H/ns mismatch rejected");
    h[252] = ' ';
    memcpy(h + 244, "     1.5", 8);          /* fractional duration   */
    CHECK(!edf_hdr_parse(h, sizeof(h), &bad), "non-integer D rejected");
}

/* ---------------- evidence journal (§9/§14.1) ---------------- */

static int s_walk_n;
static bool ev_count(const char *p, uint16_t len, uint32_t seq, void *c)
{
    (void)p; (void)c;
    if (seq == (uint32_t)s_walk_n + 1) s_walk_n = seq;
    (void)len;
    return true;
}

static bool ev_stop(const char *p, uint16_t len, uint32_t seq, void *ctx)
{
    (void)p; (void)len; (void)seq;
    (*(int *)ctx)++;
    return false;
}

static bool ev_replace(const char *p, uint16_t len, uint32_t seq, void *ctx)
{
    (void)p; (void)len; (void)seq;
    if (++(*(int *)ctx) == 1) {
        int i = kv_find("b000");
        CHECK(i >= 0 && nvs_set_blob(1, "b001", s_kv[i].data,
                                    s_kv[i].len) == ESP_OK,
              "replace indexed chunk while replay is in progress");
    }
    return true;
}

static void test_journal(void)
{
    nvs_stub_reset();
    host_now_us = 1000;
    CHECK(jrn_init() == ESP_OK, "journal init");
    CHECK(jrn_health() == JRN_OK, "journal healthy");

    for (int i = 0; i < 5; i++) {
        host_now_us += 1000;
        CHECK(jrn_put("poll", "\"i\":1") == ESP_OK, "put");
    }
    CHECK(jrn_commit() == ESP_OK, "commit");
    CHECK(jrn_seq() == 2, "seq advanced (one chunk)");

    /* replay walks slots in seq order                                */
    uint32_t gaps = 0;
    s_walk_n = 0;
    CHECK(jrn_walk(ev_count, NULL, &gaps) == ESP_OK, "walk ok");
    CHECK(s_walk_n == 1 && gaps == 0, "one contiguous record");

    int stop_calls = 0;
    CHECK(jrn_walk(ev_stop, &stop_calls, &gaps) == ESP_FAIL &&
          stop_calls == 1,
          "interrupted journal replay is not successful completion");
    s_walk_n = 0;
    CHECK(jrn_walk(ev_count, NULL, &gaps) == ESP_OK && s_walk_n == 1,
          "replay succeeds after an interrupted consumer");

    CHECK(jrn_put("poll", "\"i\":3") == ESP_OK && jrn_commit() == ESP_OK,
          "second replay chunk committed");
    uint8_t original_chunk[JRN_PAYLOAD_MAX + 64];
    size_t original_len = sizeof(original_chunk);
    CHECK(nvs_get_blob(1, "b001", original_chunk, &original_len) == ESP_OK,
          "snapshot second chunk");
    int replace_calls = 0;
    CHECK(jrn_walk(ev_replace, &replace_calls, &gaps) == ESP_OK &&
          replace_calls == 1 && gaps == 1,
          "overwritten indexed chunk is a gap, not a duplicate emission");
    CHECK(nvs_set_blob(1, "b001", original_chunk, original_len) == ESP_OK,
          "restore second chunk");

    /* corrupt the slot → CRC gap reported, not silently skipped      */
    nvs_stub_corrupt("b000");
    s_walk_n = 0; gaps = 0;
    CHECK(jrn_walk(ev_count, NULL, &gaps) == ESP_OK, "walk damaged");
    CHECK(gaps == 1, "corrupt slot counted as gap");

    /* write failure -> truncated flag                                */
    nvs_stub_fail_writes(1);
    CHECK(jrn_put("poll", "\"i\":2") == ESP_OK, "queue record");
    esp_err_t e = jrn_commit();
    CHECK(e != ESP_OK, "failed commit surfaces");
    CHECK(jrn_truncated(), "truncated flag set");
}

static void test_as10_local_mtime(void)
{
    drift_profile_t base = *drift_profile();
    const int64_t F = 1704319200LL * 1000000LL;  /* 2024-01-03 22:00:00Z */
    const int64_t DRIFT_US = 36400000LL;         /* +36.4s true RTC slow */
    char ts[32];
    cat_diff_t df;
    drift_session_t s;
    drift_record_t rec;
    char jbuf[4096];

    drift_profile_set(&base);
    drift_reset();
    nvs_stub_reset();
    cat_init();
    drift_sot_invalidate();

    /* 1. AS10 in Chicago CST (UTC+6 = -21600s): both FAT mtime and filename
     *    are AS10 local (16:00:xx). Expect true +36.4s drift, zero +6h bias. */
    drift_clock_set("UTC+6", true, true);
    drift_test_anchor(0, F + DRIFT_US, 1000, 41);
    drift_test_anchor(900LL * 1000 * 1000,
                      F + DRIFT_US + 900LL * 1000 * 1000, 1000, 41);

    drift_sess_begin(&s, 0, 0);
    memcpy(s.day, "20240103", sizeof(s.day));
    cat_feed_day("20240103", NULL, 0, 100000, &df);
    drift_feed_scan(&s, "20240103", NULL, 0, &df, 100000, 150000);
    fmt_stamp(F / 1000000 - 21600, ts);
    ezs_entry_t brp[1] = {
        mk("20240103_160000_BRP.edf", 4096, ts, false)
    };
    cat_feed_day("20240103", brp, 1, 500000, &df);
    drift_feed_scan(&s, "20240103", brp, 1, &df, 500000, 550000);

    feed_quiet("20240103", brp, 1, &df, 60300000, 60350000, &s);
    fmt_stamp(F / 1000000 - 21600 + 60, ts);
    strcpy(brp[0].timestamp_raw, ts);
    brp[0].size = 6144;
    cat_feed_day("20240103", brp, 1, 60500000, &df);
    drift_feed_scan(&s, "20240103", brp, 1, &df, 60500000, 60550000);
    drift_sess_eval(&s, 60600000);

    CHECK(s.est_bound_valid && !(s.flag_bits & (DF_CONTRADICTION | DF_SOURCE_DISAGREE)),
          "AS10 local mtime + filename agree without contradiction");
    CHECK(s.mtime_lo_us <= DRIFT_US && s.mtime_hi_us >= DRIFT_US,
          "AS10 mtime interval contains true +36.4s drift");
    CHECK(s.create_lo_us <= DRIFT_US && s.create_hi_us >= DRIFT_US,
          "AS10 filename creation interval contains true +36.4s drift");
    CHECK(s.periodic_cycle_valid &&
          s.periodic_lo_us <= DRIFT_US && s.periodic_hi_us >= DRIFT_US,
          "AS10 filename periodic interval contains true +36.4s drift");
    CHECK(drift_pub_get(&rec) && rec.has_drift &&
          rec.clock_drift_ms > 35000 && rec.clock_drift_ms < 37500,
          "AS10 published clock_drift_ms is ~+36.4s (not +6h)");
    CHECK(drift_estimate_json(&rec, jbuf, sizeof(jbuf)) > 0 &&
          strstr(jbuf, "\"timezone_rule\":\"UTC+6\"") != NULL &&
          strstr(jbuf, "\"mtime_local\":true") != NULL,
          "AS10 JSON reports timezone_rule=UTC+6 and mtime_local=true");

    /* 2. AS11 regression check in Chicago CST (UTC+6 = -21600s, mtime_local=false):
     *    FAT mtime is UTC (22:00:xx), filename is AS11 local (16:00:xx). */
    drift_sess_begin(&s, 0, 0);
    memcpy(s.day, "20240103", sizeof(s.day));
    cat_init();
    drift_clock_set("UTC+6", true, false);
    CHECK(!drift_host_tz_note(-18000),
          "drift_host_tz_note ignores host TZ updates when mtime_local=false");
    cat_feed_day("20240103", NULL, 0, 100000, &df);
    drift_feed_scan(&s, "20240103", NULL, 0, &df, 100000, 150000);
    fmt_stamp(F / 1000000, ts);
    brp[0] = mk("20240103_160000_BRP.edf", 4096, ts, false);
    cat_feed_day("20240103", brp, 1, 500000, &df);
    drift_feed_scan(&s, "20240103", brp, 1, &df, 500000, 550000);
    feed_quiet("20240103", brp, 1, &df, 60300000, 60350000, &s);
    fmt_stamp(F / 1000000 + 60, ts);
    strcpy(brp[0].timestamp_raw, ts);
    brp[0].size = 6144;
    cat_feed_day("20240103", brp, 1, 60500000, &df);
    drift_feed_scan(&s, "20240103", brp, 1, &df, 60500000, 60550000);
    drift_sess_eval(&s, 60600000);
    CHECK(s.est_bound_valid && !(s.flag_bits & (DF_CONTRADICTION | DF_SOURCE_DISAGREE)) &&
          s.off_lo_us <= DRIFT_US && s.off_hi_us >= DRIFT_US &&
          drift_pub_get(&rec) &&
          drift_estimate_json(&rec, jbuf, sizeof(jbuf)) > 0 &&
          strstr(jbuf, "\"mtime_local\":false") != NULL,
          "AS11 UTC mtime + local filename regression check passes");

    /* 3. drift_host_tz_note validation + DST tracking in mtime_local=true */
    drift_clock_set("UTC0", true, true);
    CHECK(drift_host_tz_note(-18000),
          "host CDT offset (-18000s) updates AS10 rule");
    CHECK(!drift_host_tz_note(-18000),
          "duplicate CDT offset (-18000s) returns false");
    CHECK(drift_host_tz_note(19800),
          "half-hour offset (+19800s -> UTC-5:30) accepted");
    CHECK(drift_timezone_copy(ts, sizeof(ts), NULL) &&
          strcmp(ts, "UTC-5:30") == 0,
          "half-hour POSIX rule formatted as UTC-5:30");
    CHECK(!drift_host_tz_note(20 * 3600) && !drift_host_tz_note(123),
          "invalid out-of-range or non-minute offsets rejected");
    CHECK(drift_host_tz_note(0) && drift_timezone_copy(ts, sizeof(ts), NULL) &&
          strcmp(ts, "UTC0") == 0,
          "zero offset formats as UTC0");

    /* CDT session re-evaluated after starting at UTC0 aligns cleanly */
    drift_clock_set("UTC0", true, true);
    drift_sess_begin(&s, 0, 0);
    memcpy(s.day, "20240103", sizeof(s.day));
    cat_init();
    cat_feed_day("20240103", NULL, 0, 100000, &df);
    drift_feed_scan(&s, "20240103", NULL, 0, &df, 100000, 150000);
    fmt_stamp(F / 1000000 - 18000, ts);
    brp[0] = mk("20240103_170000_BRP.edf", 4096, ts, false);
    cat_feed_day("20240103", brp, 1, 500000, &df);
    drift_feed_scan(&s, "20240103", brp, 1, &df, 500000, 550000);
    CHECK(drift_host_tz_note(-18000), "apply CDT (-18000s) mid-session");
    drift_sess_eval(&s, 600000);
    CHECK(s.est_bound_valid && !(s.flag_bits & DF_SOURCE_DISAGREE) &&
          s.off_lo_us <= DRIFT_US && s.off_hi_us >= DRIFT_US,
          "re-eval after host CDT update shifts both mtime and filename consistently");

    drift_timezone_set("UTC0", true);
}

int main(void)
{
    test_parser();
    test_paths();
    test_catalog();
    test_catalog_capacity();
    test_catalog_gone_reconcile();
    test_catalog_reset();
#ifdef CAT_HOST_THREADS
    test_catalog_concurrent_reset();
#endif
    test_therapy();
    test_framing();
    test_drift();
    test_sot();
    test_update3();
    test_as10_local_mtime();
    test_update4();
    test_update6();
    test_phase();
    test_edf();
    test_journal();
    cat_init();
    if (fails) {
        printf("\n%d FAILURES\n", fails);
        return 1;
    }
    printf("\nALL HOST TESTS PASSED\n");
    return 0;
}
