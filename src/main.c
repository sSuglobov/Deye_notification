#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_crt_bundle.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

#include "deye.h"
#include "secrets.h" // WIFI_SSID, WIFI_PASSWORD, SLACK_BOT_TOKEN, SLACK_CHANNEL

static const char *TAG = "deye";

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_MAX_RETRY     10

static EventGroupHandle_t s_wifi_events;
static int s_retry_count;

/* ---------------------------------------------------------------- Wi-Fi */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        if (s_retry_count < WIFI_MAX_RETRY) {
            s_retry_count++;
            ESP_LOGW(TAG, "Wi-Fi disconnected, retry %d/%d", s_retry_count, WIFI_MAX_RETRY);
        } else {
            ESP_LOGW(TAG, "Wi-Fi still down, retrying every 10 s");
            vTaskDelay(pdMS_TO_TICKS(10000));
        }
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        s_retry_count = 0;
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    s_wifi_events = xEventGroupCreate();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {0};
    strncpy((char *)wifi_config.sta.ssid, WIFI_SSID, sizeof(wifi_config.sta.ssid));
    strncpy((char *)wifi_config.sta.password, WIFI_PASSWORD, sizeof(wifi_config.sta.password));
    wifi_config.sta.threshold.authmode =
        strlen(WIFI_PASSWORD) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Connecting to Wi-Fi \"%s\"...", WIFI_SSID);
}

static bool wifi_wait_connected(TickType_t timeout)
{
    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdTRUE, timeout);
    return bits & WIFI_CONNECTED_BIT;
}

/* ---------------------------------------------------------------- Slack */

/* Copy `src` into `dst` as a JSON string body (without the quotes). */
static bool json_escape(const char *src, char *dst, size_t dst_len)
{
    size_t o = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; p++) {
        char esc[7] = {0};
        switch (*p) {
        case '"':  strcpy(esc, "\\\""); break;
        case '\\': strcpy(esc, "\\\\"); break;
        case '\n': strcpy(esc, "\\n");  break;
        case '\r': strcpy(esc, "\\r");  break;
        case '\t': strcpy(esc, "\\t");  break;
        default:
            if (*p < 0x20) snprintf(esc, sizeof(esc), "\\u%04x", *p);
            else { esc[0] = (char)*p; }
        }
        size_t n = strlen(esc);
        if (o + n >= dst_len) return false;
        memcpy(dst + o, esc, n);
        o += n;
    }
    dst[o] = '\0';
    return true;
}

/* Post a message to SLACK_CHANNEL via chat.postMessage. Returns ESP_OK if Slack replied ok:true. */
static esp_err_t slack_post_message(const char *text)
{
    char escaped[1024];
    if (!json_escape(text, escaped, sizeof(escaped))) {
        ESP_LOGE(TAG, "Message too long");
        return ESP_ERR_INVALID_SIZE;
    }

    char body[1200];
    int body_len = snprintf(body, sizeof(body),
                            "{\"channel\":\"%s\",\"text\":\"%s\"}", SLACK_CHANNEL, escaped);
    if (body_len < 0 || body_len >= (int)sizeof(body)) return ESP_ERR_INVALID_SIZE;

    esp_http_client_config_t config = {
        .url = "https://slack.com/api/chat.postMessage",
        .method = HTTP_METHOD_POST,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 10000,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return ESP_FAIL;

    esp_http_client_set_header(client, "Content-Type", "application/json; charset=utf-8");
    esp_http_client_set_header(client, "Authorization", "Bearer " SLACK_BOT_TOKEN);

    esp_err_t err = esp_http_client_open(client, body_len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP open failed: %s", esp_err_to_name(err));
        goto done;
    }
    if (esp_http_client_write(client, body, body_len) != body_len) {
        ESP_LOGE(TAG, "HTTP write failed");
        err = ESP_FAIL;
        goto done;
    }
    esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);

    char resp[512] = {0};
    int total = 0, r;
    while (total < (int)sizeof(resp) - 1 &&
           (r = esp_http_client_read(client, resp + total, sizeof(resp) - 1 - total)) > 0) {
        total += r;
    }
    resp[total] = '\0';

    // Slack returns HTTP 200 even for API errors; the real result is the "ok" field.
    if (status == 200 && strstr(resp, "\"ok\":true")) {
        ESP_LOGI(TAG, "Slack message sent");
        err = ESP_OK;
    } else {
        ESP_LOGE(TAG, "Slack error (HTTP %d): %s", status, resp);
        err = ESP_FAIL;
    }

done:
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return err;
}

/* ---------------------------------------------------------------- main */

// HTTPS (TLS handshake) needs far more stack than the default 3.5 KB main task has.
#define MONITOR_TASK_STACK 12288
#define CHECK_PERIOD_MS    30000

/* Slack alerts:
 *   1/2. SOC drops below LOW_SOC_THRESHOLD   -> one alert (with charging/discharging state)
 *        SOC back at/above LOW_SOC_THRESHOLD -> one "recovered" message
 *   3.   While SOC is below the threshold, the battery switches charging <-> discharging
 *        -> one message per switch.
 * Nothing is repeated while the situation stays the same. */
#define LOW_SOC_THRESHOLD    40  // %; "low" = SOC below this
#define LOW_SOC_HYSTERESIS   0   // %; e.g. 2 = must reach 42% to count as recovered
#define IDLE_POWER_W         50  // |battery power| <= this counts as idle (not reported)
#define STATE_CONFIRM_CHECKS 2   // new charging/discharging state must hold this many checks
#define OFFLINE_ALERT_MS     (20 * 60 * 1000) // battery reads failing this long -> one Slack alert

typedef enum { BAT_IDLE, BAT_CHARGING, BAT_DISCHARGING } bat_state_t;

static bat_state_t battery_state(const deye_battery_t *bat)
{
    if (bat->power > IDLE_POWER_W) return BAT_DISCHARGING;
    if (bat->power < -IDLE_POWER_W) return BAT_CHARGING;
    return BAT_IDLE;
}

static const char *state_name(bat_state_t s)
{
    return s == BAT_CHARGING ? "charging" : s == BAT_DISCHARGING ? "discharging" : "idle";
}

static void monitor_task(void *arg)
{
    bool low = false;                    // "at/below threshold" already reported to Slack
    bat_state_t reported = BAT_IDLE;     // charging/discharging state last reported
    bat_state_t candidate = BAT_IDLE;    // last non-idle state seen, for confirmation
    int candidate_checks = 0;
    bool failing = false;                // battery reads currently failing
    bool offline_reported = false;       // "can't reach inverter" already posted
    TickType_t fail_since = 0;
    TickType_t last_wake = xTaskGetTickCount();

    while (true) {
        wifi_wait_connected(portMAX_DELAY);

        deye_battery_t bat;
        if (deye_read_battery(&bat) != ESP_OK) {
            ESP_LOGE(TAG, "Battery read failed, will retry in %d s", CHECK_PERIOD_MS / 1000);
            if (!failing) {
                failing = true;
                fail_since = xTaskGetTickCount();
            }
            // One alert after OFFLINE_ALERT_MS of continuous failures; retried if the post fails.
            if (!offline_reported && xTaskGetTickCount() - fail_since >= pdMS_TO_TICKS(OFFLINE_ALERT_MS)) {
                char alert[160];
                snprintf(alert, sizeof(alert),
                         ":black_circle: :x: *Inverter unreachable* for %d minutes (Wi-Fi dongle %s)",
                         OFFLINE_ALERT_MS / 60000, DONGLE_IP);
                offline_reported = slack_post_message(alert) == ESP_OK;
            }
            goto next;
        }

        if (offline_reported) {
            int down_min = (int)((uint64_t)(xTaskGetTickCount() - fail_since) * portTICK_PERIOD_MS / 60000);
            char alert[160];
            snprintf(alert, sizeof(alert),
                     ":large_green_circle: :link: *Inverter reachable again* (was down ~%d min) | battery *%d%%*",
                     down_min, bat.soc);
            offline_reported = slack_post_message(alert) != ESP_OK; // keep flag to retry on failure
        }
        if (!offline_reported) failing = false;

        bat_state_t now = battery_state(&bat);
        if (now != BAT_IDLE) {
            if (now == candidate) {
                candidate_checks++;
            } else {
                candidate = now;
                candidate_checks = 1;
            }
        }
        bat_state_t confirmed = candidate_checks >= STATE_CONFIRM_CHECKS ? candidate : BAT_IDLE;

        ESP_LOGI(TAG, "Battery %d%% | %d W (%s) | low=%d reported=%s",
                 bat.soc, abs(bat.power), state_name(now), low, state_name(reported));

        // Each status is only remembered once Slack accepted the message, so a failed post is retried.
        char msg[200];

        // Charging <-> discharging switch: always tracked, but only reported while the battery is low.
        if (confirmed != BAT_IDLE && confirmed != reported) {
            if (low && reported != BAT_IDLE) {
                if (confirmed == BAT_CHARGING) {
                    snprintf(msg, sizeof(msg),
                             ":large_yellow_circle: :zap: *Charging started* | battery *%d%%* | %d W",
                             bat.soc, abs(bat.power));
                } else {
                    snprintf(msg, sizeof(msg),
                             ":red_circle: :arrow_down: *Discharging started* | battery *%d%%* | %d W",
                             bat.soc, abs(bat.power));
                }
                if (slack_post_message(msg) == ESP_OK) reported = confirmed;
            } else {
                reported = confirmed; // not low (or first state after boot) - track silently
            }
        }

        // Threshold: one alert when the SOC drops below it, one when it is back at/above it.
        bat_state_t shown = reported != BAT_IDLE ? reported : now;
        if (!low && bat.soc < LOW_SOC_THRESHOLD) {
            snprintf(msg, sizeof(msg), "%s *Battery low: %d%%* | %s %d W",
                     shown == BAT_CHARGING ? ":large_yellow_circle: :zap:" : ":red_circle: :arrow_down:",
                     bat.soc, state_name(shown), abs(bat.power));
            if (slack_post_message(msg) == ESP_OK) low = true;
        } else if (low && bat.soc >= LOW_SOC_THRESHOLD + LOW_SOC_HYSTERESIS) {
            snprintf(msg, sizeof(msg),
                     ":large_green_circle: :white_check_mark: *Battery recovered: %d%%* | %s %d W",
                     bat.soc, state_name(shown), abs(bat.power));
            if (slack_post_message(msg) == ESP_OK) low = false;
        }

    next:
        xTaskDelayUntil(&last_wake, pdMS_TO_TICKS(CHECK_PERIOD_MS));
    }
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    wifi_init_sta();

    xTaskCreate(monitor_task, "monitor", MONITOR_TASK_STACK, NULL, 5, NULL);
}
