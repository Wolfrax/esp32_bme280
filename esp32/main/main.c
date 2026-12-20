#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "cJSON.h"
#include "esp_http_client.h"
#include "esp_sntp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_sleep.h"
#include "esp_log.h"
#include "driver/gpio.h"
#include "globals.h"
#include "i2c_reader.h"
#include "max17048.h"
#include "wifi.h"
#include "esp_wifi.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_rom_crc.h"
#include <stddef.h>
#include "esp_system.h"
#include "esp_app_desc.h"
#include "esp_ota_ops.h"
#include "esp_https_ota.h"

#define DEV_MODE 0 // If set to 1, the device will not go to deep sleep and will print logs to the console for debugging.
#define SIMULATE_SENSOR 0 // If set to 1, the device will simulate sensor readings instead of reading from the actual sensor, for testing without hardware.

#if SIMULATE_SENSOR
#include "esp_random.h"
#endif

#define SLEEP_INTERVAL (10*60*1000*1000) // 10 minutes = 10 * 60 * 1000 * 1000 microseconds

RTC_DATA_ATTR static bool time_synced = false; // reset with RTC_DATA on any non-deep-sleep reset

/* ---------------- PERSISTENT COUNTERS ----------------
 * RTC_DATA_ATTR only survives deep-sleep wakes: ESP-IDF re-initialises it on every
 * other reset (brownout, BUT1/EN, USB, esp_restart after OTA, panic/watchdog), which
 * is why plugging in a power bank (supply dip -> brownout) used to zero boot_count.
 * RTC_NOINIT memory is left alone on those resets; a magic + CRC tells real data from
 * the garbage found after a true power loss, which is the only time we start over.
 */
#define PERSIST_MAGIC 0xB0071E55u

typedef struct {
    uint32_t magic;
    int32_t boot_count;
    int32_t wifi_fail_count;     // wake cycles that gave up on WiFi
    int32_t prev_awake_ms;       // previous cycle; only known after its payload was sent
    int32_t prev_http_ms;
    int32_t prev_http_status;
    char starttime_str[64];      // local time of the first NTP sync since counting started
    uint32_t crc;                // over everything above
} persist_t;

RTC_NOINIT_ATTR static persist_t P;

static uint32_t persist_crc(void)
{
    return esp_rom_crc32_le(0, (const uint8_t *)&P, offsetof(persist_t, crc));
}

static void persist_commit(void)
{
    P.magic = PERSIST_MAGIC;
    P.crc = persist_crc();
}

// Returns true if the counters were kept, false if they were (re)initialised.
static bool persist_load(esp_reset_reason_t reason)
{
    if (reason != ESP_RST_POWERON && P.magic == PERSIST_MAGIC && P.crc == persist_crc()) {
        P.starttime_str[sizeof(P.starttime_str) - 1] = '\0';
        return true;
    }
    memset(&P, 0, sizeof(P));
    P.prev_awake_ms = -1;
    P.prev_http_ms = -1;
    P.prev_http_status = -1;
    strcpy(P.starttime_str, "UNKNOWN");
    persist_commit();
    return false;
}

/* ---------------- OTA ----------------
 * Pull-based: the server answers each POST with {"ota": {"path", "sha"}} when it holds an
 * image for this node whose ELF sha differs from ours. We then download it with
 * esp_https_ota and restart. The new image stays PENDING_VERIFY until its first successful
 * POST; if it never gets there, the next boot (deep-sleep wake included) rolls back.
 */
#define OTA_MAX_ATTEMPTS     3     // per offered image (sha), to protect the battery
#define OTA_MIN_BATT_PCT     20.0f // skip OTA below this state of charge

// RTC_NOINIT (not RTC_DATA): must survive the esp_restart() after an OTA, which
// re-initialises RTC_DATA_ATTR variables. Validated by a magic, garbage after power-on.
#define OTA_STATE_MAGIC 0x07A5AFE1u
RTC_NOINIT_ATTR static uint32_t ota_state_magic;
RTC_NOINIT_ATTR static char ota_last_sha[20];
RTC_NOINIT_ATTR static int32_t ota_attempts;

static char ota_path[128] = "";
static char ota_sha[20] = "";
static char fw_sha[17] = "";

#define LOG_LINES      16
#define LOG_LINE_LEN   128

RTC_DATA_ATTR static char log_buffer[LOG_LINES][LOG_LINE_LEN];
RTC_DATA_ATTR static int log_index = 0;

typedef struct {
    char ts[32];
    float t, h, p;
    float batt_v, batt_pct;      // read with WiFi connected (radio on), as before
    bool batt_ok;
    float batt_v_idle;           // read before WiFi starts; batt_v_idle - batt_v = sag under radio load
    bool batt_idle_ok;
    float batt_crate;            // gauge-measured rate, %/h, negative = discharging
    bool crate_ok;
} sample_t;

typedef struct {
    const char *reset_reason;
    const char *fw_part;         // running app partition label
    int32_t wifi_ms;             // wifi_start_sta() -> got IP
    wifi_diag_t wifi;
} diag_t;

static sample_t latest_sample = {0};
static diag_t diag = {0};
static bool gauge_ok = false;
static bool sensors_powered = false;

static const char *reset_reason_str(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:    return "poweron";
    case ESP_RST_EXT:        return "ext";
    case ESP_RST_SW:         return "sw";
    case ESP_RST_PANIC:      return "panic";
    case ESP_RST_INT_WDT:    return "int_wdt";
    case ESP_RST_TASK_WDT:   return "task_wdt";
    case ESP_RST_WDT:        return "wdt";
    case ESP_RST_DEEPSLEEP:  return "deepsleep";
    case ESP_RST_BROWNOUT:   return "brownout";
    case ESP_RST_USB:        return "usb";
    case ESP_RST_JTAG:       return "jtag";
    case ESP_RST_PWR_GLITCH: return "pwr_glitch";
    case ESP_RST_CPU_LOCKUP: return "cpu_lockup";
    default:                 return "other";
    }
}

static void sensors_shutdown(void)
{
#if !SIMULATE_SENSOR
    if (!sensors_powered) {
        return;
    }
    if (gauge_ok) {
        max17048_set_hibernate(true); // restore default so the gauge can hibernate while we sleep
    }
    sensor_power_off();
    sensors_powered = false;
#endif
}

static void utc_timestamp_now(char *buf, size_t len)
{
    time_t now;
    time(&now);

    struct tm tinfo;
    gmtime_r(&now, &tinfo);

    strftime(
        buf,
        len,
        "%Y-%m-%dT%H:%M:%SZ",
        &tinfo
    );
}

void add_log(const char *fmt, ...)
{
    char msg[96];
    char ts[32];

    utc_timestamp_now(ts, sizeof(ts));

    va_list args;
    va_start(args, fmt);

    vsnprintf(msg, sizeof(msg), fmt, args);

    va_end(args);

    snprintf(
        log_buffer[log_index],
        LOG_LINE_LEN,
        "%s %s",
        ts,
        msg
    );

    log_index = (log_index + 1) % LOG_LINES;
}

static void go_to_deep_sleep(void)
{
    add_log("Stopping WiFi before deep sleep");

    esp_wifi_disconnect();
    esp_wifi_stop();

    sensors_shutdown();
#if !SIMULATE_SENSOR
    sensor_prepare_deep_sleep();
#endif

    P.prev_awake_ms = (int32_t)(esp_timer_get_time() / 1000);
    persist_commit();

    esp_sleep_enable_timer_wakeup(SLEEP_INTERVAL);
    add_log("Entering deep sleep for %" PRIu64 " us", (uint64_t)SLEEP_INTERVAL);
    
    esp_deep_sleep_start();
}

char *make_post_json(void)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *sample = cJSON_CreateObject();
    cJSON *node = cJSON_CreateObject();

    cJSON_AddStringToObject(sample, "ts", latest_sample.ts);
    cJSON_AddNumberToObject(sample, "t", latest_sample.t);
    cJSON_AddNumberToObject(sample, "h", latest_sample.h);
    cJSON_AddNumberToObject(sample, "p", latest_sample.p);

    if (latest_sample.batt_ok) {
        cJSON_AddNumberToObject(sample, "batt_v", latest_sample.batt_v);
        cJSON_AddNumberToObject(sample, "batt_pct", latest_sample.batt_pct);
    }
    if (latest_sample.batt_idle_ok) {
        cJSON_AddNumberToObject(sample, "batt_v_idle", latest_sample.batt_v_idle);
    }
    if (latest_sample.crate_ok) {
        cJSON_AddNumberToObject(sample, "batt_crate", latest_sample.batt_crate);
    }

    cJSON_AddItemToObject(root, "sample", sample);

    cJSON_AddStringToObject(node, "name", hostname);
    cJSON_AddStringToObject(node, "ip", ip_str);
    cJSON_AddStringToObject(node, "ssid", current_ssid);
    cJSON_AddStringToObject(node, "starttime", P.starttime_str);
    cJSON_AddStringToObject(node, "mac", macstr);
    cJSON_AddNumberToObject(node, "boot_count", P.boot_count);
    cJSON_AddStringToObject(node, "location", LOCATION_STR);
    cJSON_AddNumberToObject(node, "sample_interval_us", SLEEP_INTERVAL);
    cJSON_AddItemToObject(root, "node", node);

    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "reset_reason", diag.reset_reason);
    cJSON_AddStringToObject(d, "fw_version", esp_app_get_description()->version);
    cJSON_AddStringToObject(d, "fw_sha", fw_sha);
    cJSON_AddStringToObject(d, "fw_part", diag.fw_part);
    cJSON_AddNumberToObject(d, "wifi_ms", diag.wifi_ms);
    if (diag.wifi.ap_ok) {
        cJSON_AddNumberToObject(d, "rssi", diag.wifi.rssi);
        cJSON_AddNumberToObject(d, "channel", diag.wifi.channel);
        cJSON_AddStringToObject(d, "bssid", diag.wifi.bssid);
    }
    cJSON_AddNumberToObject(d, "wifi_disconnects", diag.wifi.disconnects);
    cJSON_AddNumberToObject(d, "wifi_last_reason", diag.wifi.last_disc_reason);
    cJSON_AddNumberToObject(d, "wifi_fail_count", P.wifi_fail_count);
    if (P.prev_awake_ms >= 0)    cJSON_AddNumberToObject(d, "prev_awake_ms", P.prev_awake_ms);
    if (P.prev_http_ms >= 0)     cJSON_AddNumberToObject(d, "prev_http_ms", P.prev_http_ms);
    if (P.prev_http_status >= 0) cJSON_AddNumberToObject(d, "prev_http_status", P.prev_http_status);
    cJSON_AddItemToObject(root, "diag", d);

    cJSON *logs = cJSON_CreateArray();

    for (int i = 0; i < LOG_LINES; i++) {
        int idx = (log_index + i) % LOG_LINES;

        if (strlen(log_buffer[idx]) > 0) {
            cJSON_AddItemToArray(
                logs,
                cJSON_CreateString(log_buffer[idx])
            );
        }
    }

    cJSON_AddItemToObject(root, "logs", logs);

    char *json = cJSON_PrintUnformatted(root);

    cJSON_Delete(root);

    return json;
}

typedef struct {
    char buf[512];
    int len;
} resp_buf_t;

static esp_err_t http_event_handler(esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data != NULL) {
        resp_buf_t *r = (resp_buf_t *) evt->user_data;
        int room = (int)sizeof(r->buf) - 1 - r->len;
        int n = evt->data_len < room ? evt->data_len : room;
        if (n > 0) {
            memcpy(r->buf + r->len, evt->data, n);
            r->len += n;
            r->buf[r->len] = '\0';
        }
    }
    return ESP_OK;
}

static void parse_server_response(const char *body)
{
    cJSON *root = cJSON_Parse(body);
    if (root == NULL) {
        return;
    }
    cJSON *ota = cJSON_GetObjectItem(root, "ota");
    if (cJSON_IsObject(ota)) {
        cJSON *path = cJSON_GetObjectItem(ota, "path");
        cJSON *sha = cJSON_GetObjectItem(ota, "sha");
        if (cJSON_IsString(path) && cJSON_IsString(sha) && path->valuestring[0] == '/') {
            strlcpy(ota_path, path->valuestring, sizeof(ota_path));
            strlcpy(ota_sha, sha->valuestring, sizeof(ota_sha));
        }
    }
    cJSON_Delete(root);
}

static void confirm_running_image(void)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        esp_ota_mark_app_valid_cancel_rollback();
        add_log("OTA image %s confirmed valid", fw_sha);
    }
}

static void send_to_server(void)
{   
    char *post_data = make_post_json();
    static resp_buf_t resp;
    resp.len = 0;
    resp.buf[0] = '\0';

    if (post_data != NULL) {
        esp_http_client_config_t config = {
            .url = SERVER_URL,
            .method = HTTP_METHOD_POST,
            .timeout_ms = 10000,
            .keep_alive_enable = false,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .event_handler = http_event_handler,
            .user_data = &resp,
        };

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (client == NULL) {
            add_log("Failed to initialize HTTP client");
            free(post_data);
            return;
        }   

        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, post_data, strlen(post_data));
        int64_t t_http = esp_timer_get_time();
        esp_err_t err = esp_http_client_perform(client);
        P.prev_http_ms = (int32_t)((esp_timer_get_time() - t_http) / 1000);
        P.prev_http_status = (err == ESP_OK) ? esp_http_client_get_status_code(client) : 0;
        persist_commit();

        if (err == ESP_OK) {
            add_log("HTTP POST Status = %d, content_length = %" PRId64,
                    esp_http_client_get_status_code(client),
                    esp_http_client_get_content_length(client));
            if (P.prev_http_status == 200) {
                confirm_running_image();
                parse_server_response(resp.buf);
            }
        } else {
            add_log("HTTP POST request failed: %s", esp_err_to_name(err));
        }

        esp_http_client_cleanup(client);
        free(post_data);
    }
    else {
        add_log("Failed to create JSON payload");
    }
}

#if SIMULATE_SENSOR
static float get_temperature() { return 20 + (esp_random() % 100) / 10.0; }
static float get_humidity()    { return 40 + (esp_random() % 200) / 10.0; }
static float get_pressure()    { return 1000 + (esp_random() % 100); }
#endif

static sample_t cur = {0};
static esp_err_t sensor_err = ESP_FAIL;

// Before WiFi: BME280 (board not yet heated by the radio) and idle battery voltage.
static void read_sensors_idle(void)
{
#if SIMULATE_SENSOR
    cur.t = get_temperature();
    cur.h = get_humidity();
    cur.p = get_pressure();
    sensor_err = ESP_OK;
#else
    sensor_err = i2c_reader_read(&cur.t, &cur.h, &cur.p);
    if (sensor_err != ESP_OK) {
        add_log("Read failed: %s", esp_err_to_name(sensor_err));
    }

    if (gauge_ok) {
        // Hibernate was just disabled; give the gauge time for a fresh VCELL conversion (250 ms).
        vTaskDelay(pdMS_TO_TICKS(300));
        cur.batt_idle_ok = (max17048_read_vcell(&cur.batt_v_idle) == ESP_OK);
    }
#endif
}

// After WiFi is up (radio active): battery voltage/SOC and the gauge's discharge rate.
static void read_battery_loaded(void)
{
#if !SIMULATE_SENSOR
    if (!gauge_ok) {
        return;
    }
    cur.batt_ok = (max17048_read(&cur.batt_v, &cur.batt_pct) == ESP_OK);
    cur.crate_ok = (max17048_read_crate(&cur.batt_crate) == ESP_OK);
    if (cur.batt_ok) {
        add_log("Battery: %.1f%% %.2fV idle %.2fV rate %.2f%%/h",
                cur.batt_pct, cur.batt_v, cur.batt_v_idle, cur.batt_crate);
    }
#endif
}

static void post_sample(void)
{
    if (sensor_err != ESP_OK) {
        return;
    }

    time_t now;
    time(&now);
    struct tm tinfo;
    gmtime_r(&now, &tinfo);
    strftime(cur.ts, sizeof(cur.ts), "%Y-%m-%dT%H:%M:%SZ", &tinfo); // after NTP, so valid on first boot

    latest_sample = cur;
    send_to_server();
}

static void maybe_ota(void)
{
    if (ota_path[0] == '\0') {
        return;
    }

    if (ota_state_magic != OTA_STATE_MAGIC) {
        memset(ota_last_sha, 0, sizeof(ota_last_sha));
        ota_attempts = 0;
        ota_state_magic = OTA_STATE_MAGIC;
    }
    ota_last_sha[sizeof(ota_last_sha) - 1] = '\0';

    // Never re-install the image we are running (we only know a prefix of our own sha)
    if (strncasecmp(ota_sha, fw_sha, strlen(fw_sha)) == 0) {
        add_log("OTA %s skipped: already running", ota_sha);
        return;
    }

    if (strcmp(ota_sha, ota_last_sha) != 0) {
        strlcpy(ota_last_sha, ota_sha, sizeof(ota_last_sha));
        ota_attempts = 0;
    }
    if (ota_attempts >= OTA_MAX_ATTEMPTS) {
        add_log("OTA %s skipped: %d attempts failed", ota_sha, (int)ota_attempts);
        return;
    }
    if (latest_sample.batt_ok && latest_sample.batt_pct < OTA_MIN_BATT_PCT) {
        add_log("OTA %s skipped: battery %.1f%%", ota_sha, latest_sample.batt_pct);
        return;
    }
    ota_attempts++;

    char url[192];
    snprintf(url, sizeof(url), "%s%s", SERVER_URL, ota_path);
    add_log("OTA %s -> %s (try %d)", fw_sha, ota_sha, (int)ota_attempts);

    esp_http_client_config_t http_cfg = {
        .url = url,
        .timeout_ms = 15000,
        .keep_alive_enable = true,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };

    int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_https_ota(&ota_cfg);
    int ms = (int)((esp_timer_get_time() - t0) / 1000);

    if (err == ESP_OK) {
        add_log("OTA done in %d ms, restarting", ms);
        esp_wifi_disconnect();
        esp_wifi_stop();
        esp_restart();
    }
    add_log("OTA failed after %d ms: %s", ms, esp_err_to_name(err));
}

/* ---------------- TIME ---------------- */

#define SNTP_TIMEOUT_MS 10000

// Returns true when an SNTP response actually set the clock. The previous version only
// waited for "year >= 2020", which is already true after any reset that keeps the RTC
// (USB flash, esp_restart after OTA), so it returned before the first NTP reply and the
// node kept a drifted clock until the next sync 24 wakes later.
static bool obtain_time(int *elapsed_ms)
{
    // Set timezone (Sweden)
    setenv("TZ", "CET-1CEST,M3.5.0/2,M10.5.0/3", 1);
    tzset();

    if (esp_sntp_enabled()) {
        esp_sntp_stop();
    }
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    sntp_set_sync_mode(SNTP_SYNC_MODE_IMMED);   // step the clock, no slow adjtime slew
    sntp_set_sync_status(SNTP_SYNC_STATUS_RESET);
    esp_sntp_init();

    int waited = 0;
    bool synced = false;
    while (waited < SNTP_TIMEOUT_MS) {
        if (esp_sntp_get_sync_status() == SNTP_SYNC_STATUS_COMPLETED) {
            synced = true;
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        waited += 100;
    }
    esp_sntp_stop();
    *elapsed_ms = waited;

    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);

    if (synced && strcmp(P.starttime_str, "UNKNOWN") == 0) {
        // Only set P.starttime_str on the first synced boot after power-on, not on every wakeup
        strftime(P.starttime_str, sizeof(P.starttime_str), "%Y-%m-%d %H:%M:%S", &timeinfo);
        persist_commit();
    }
    return synced;
}

/* ---------------- MAIN ---------------- */

void app_main(void)
{
    esp_reset_reason_t reset_reason = esp_reset_reason();
    bool counters_kept = persist_load(reset_reason);
    P.boot_count++;
    persist_commit();
    diag.reset_reason = reset_reason_str(reset_reason);
    if (reset_reason != ESP_RST_DEEPSLEEP) {
        add_log("Reset (%s): counters %s, boot %d", diag.reset_reason,
                counters_kept ? "kept" : "restarted", (int)P.boot_count);
    }
    diag.fw_part = esp_ota_get_running_partition()->label;
    esp_app_get_elf_sha256(fw_sha, sizeof(fw_sha));

    ESP_ERROR_CHECK(nvs_flash_init());

#if !SIMULATE_SENSOR
    sensor_power_on();
    sensors_powered = true;

    esp_err_t err = i2c_reader_init();
    if (err != ESP_OK) {
        add_log("Sensor init failed: %s", esp_err_to_name(err));
        go_to_deep_sleep();
    }

    err = max17048_init();
    gauge_ok = (err == ESP_OK);
    if (!gauge_ok) {
        add_log("Battery gauge not available: %s", esp_err_to_name(err));
    } else if (max17048_set_hibernate(false) != ESP_OK) {
        add_log("Gauge: failed to disable hibernate");
    }
#endif

    read_sensors_idle();

    wifi_init_base();
    int64_t t_wifi = esp_timer_get_time();
    wifi_start_sta();

    esp_err_t wifi_err = wifi_wait_connected(10000);
    diag.wifi_ms = (int32_t)((esp_timer_get_time() - t_wifi) / 1000);
    wifi_get_diag(&diag.wifi);

    if (wifi_err != ESP_OK) {
        P.wifi_fail_count++;
        persist_commit();
        add_log("WiFi/IP timeout (disconnects %d, reason %d)",
                diag.wifi.disconnects, diag.wifi.last_disc_reason);
        go_to_deep_sleep();
    }

    // NTP on the first boot after any non-deep-sleep reset, then every 24 wakes (~4 h).
    // Retried on the next wake if it times out, instead of waiting another 24 boots.
    if ((P.boot_count % 24) == 1 || !time_synced) {
        int ntp_ms = 0;
        time_synced = obtain_time(&ntp_ms);
        if (time_synced) {
            add_log("NTP synced in %d ms", ntp_ms);
        } else {
            add_log("NTP timeout after %d ms", ntp_ms);
        }
    }
  
    add_log("%s ready (boot: %d, %s) wifi %dms rssi %d ch %d",
            hostname, P.boot_count, diag.reset_reason, (int)diag.wifi_ms,
            diag.wifi.rssi, diag.wifi.channel);

    read_battery_loaded();
    sensors_shutdown();

    post_sample();
    maybe_ota();

    vTaskDelay(pdMS_TO_TICKS(500));

#if DEV_MODE
    ESP_LOGI(TAG, "DEV_MODE: no sleep");
#else
    go_to_deep_sleep();
#endif

}
