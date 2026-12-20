#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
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
#include "esp_system.h"

#define DEV_MODE 0 // If set to 1, the device will not go to deep sleep and will print logs to the console for debugging.
#define SIMULATE_SENSOR 0 // If set to 1, the device will simulate sensor readings instead of reading from the actual sensor, for testing without hardware.

#if SIMULATE_SENSOR
#include "esp_random.h"
#endif

#define SLEEP_INTERVAL (10*60*1000*1000) // 10 minutes = 10 * 60 * 1000 * 1000 microseconds

RTC_DATA_ATTR static char starttime_str[64] = "UNKNOWN";
RTC_DATA_ATTR static int boot_count = 0;

// Diagnostics carried across deep sleep (reset on power-on): the previous cycle's
// awake time and HTTP result can only be known after its payload was sent.
RTC_DATA_ATTR static int32_t prev_awake_ms = -1;
RTC_DATA_ATTR static int32_t prev_http_ms = -1;
RTC_DATA_ATTR static int32_t prev_http_status = -1;
RTC_DATA_ATTR static int32_t wifi_fail_count = 0;   // wake cycles that gave up on WiFi since power-on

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

    prev_awake_ms = (int32_t)(esp_timer_get_time() / 1000);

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
    cJSON_AddStringToObject(node, "starttime", starttime_str);
    cJSON_AddStringToObject(node, "mac", macstr);
    cJSON_AddNumberToObject(node, "boot_count", boot_count);
    cJSON_AddStringToObject(node, "location", LOCATION_STR);
    cJSON_AddNumberToObject(node, "sample_interval_us", SLEEP_INTERVAL);
    cJSON_AddItemToObject(root, "node", node);

    cJSON *d = cJSON_CreateObject();
    cJSON_AddStringToObject(d, "reset_reason", diag.reset_reason);
    cJSON_AddNumberToObject(d, "wifi_ms", diag.wifi_ms);
    if (diag.wifi.ap_ok) {
        cJSON_AddNumberToObject(d, "rssi", diag.wifi.rssi);
        cJSON_AddNumberToObject(d, "channel", diag.wifi.channel);
        cJSON_AddStringToObject(d, "bssid", diag.wifi.bssid);
    }
    cJSON_AddNumberToObject(d, "wifi_disconnects", diag.wifi.disconnects);
    cJSON_AddNumberToObject(d, "wifi_last_reason", diag.wifi.last_disc_reason);
    cJSON_AddNumberToObject(d, "wifi_fail_count", wifi_fail_count);
    if (prev_awake_ms >= 0)    cJSON_AddNumberToObject(d, "prev_awake_ms", prev_awake_ms);
    if (prev_http_ms >= 0)     cJSON_AddNumberToObject(d, "prev_http_ms", prev_http_ms);
    if (prev_http_status >= 0) cJSON_AddNumberToObject(d, "prev_http_status", prev_http_status);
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

static void send_to_server(void)
{   
    char *post_data = make_post_json();

    if (post_data != NULL) {
        esp_http_client_config_t config = {
            .url = SERVER_URL,
            .method = HTTP_METHOD_POST,
            .timeout_ms = 10000,
            .keep_alive_enable = false,
            .crt_bundle_attach = esp_crt_bundle_attach,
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
        prev_http_ms = (int32_t)((esp_timer_get_time() - t_http) / 1000);
        prev_http_status = (err == ESP_OK) ? esp_http_client_get_status_code(client) : 0;

        if (err == ESP_OK) {
            add_log("HTTP POST Status = %d, content_length = %" PRId64,
                    esp_http_client_get_status_code(client),
                    esp_http_client_get_content_length(client));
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

/* ---------------- TIME ---------------- */

static void obtain_time(void)
{
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();

    // Set timezone (Sweden)
    setenv("TZ", "CET-1CEST,M3.5.0/2,M10.5.0/3", 1);
    tzset();

    time_t now = 0;
    struct tm timeinfo = { 0 };

    while (timeinfo.tm_year < (2020 - 1900)) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        time(&now);
        localtime_r(&now, &timeinfo);
    }

    if (strcmp(starttime_str, "UNKNOWN") == 0) {
        // Only set starttime_str on the first boot after flashing, not on every deep sleep wakeup
        strftime(starttime_str, sizeof(starttime_str), "%Y-%m-%d %H:%M:%S", &timeinfo);
    }
    
}

/* ---------------- MAIN ---------------- */

void app_main(void)
{
    boot_count++;
    diag.reset_reason = reset_reason_str(esp_reset_reason());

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
        wifi_fail_count++;
        add_log("WiFi/IP timeout (disconnects %d, reason %d)",
                diag.wifi.disconnects, diag.wifi.last_disc_reason);
        go_to_deep_sleep();
    }

    if ((boot_count % 24) == 1) {
        // Only obtain time from NTP every 24 boots to save time and power, since we only need an approximate time for the timestamp.
        // For 1 minute sampling interval, use: if ((boot_count % 60) == 1). 
        obtain_time();
        add_log("System time obtained: %s", starttime_str);
    }
  
    add_log("%s ready (boot: %d, %s) wifi %dms rssi %d ch %d",
            hostname, boot_count, diag.reset_reason, (int)diag.wifi_ms,
            diag.wifi.rssi, diag.wifi.channel);

    read_battery_loaded();
    sensors_shutdown();

    post_sample();

    vTaskDelay(pdMS_TO_TICKS(500));

#if DEV_MODE
    ESP_LOGI(TAG, "DEV_MODE: no sleep");
#else
    go_to_deep_sleep();
#endif

}
