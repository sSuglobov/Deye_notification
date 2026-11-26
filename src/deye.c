/* Deye inverter access over the Solarman V5 protocol (Wi-Fi logger, TCP 8899).
 * Same protocol as tools/deye_battery.py:
 *   A5 | len(2,LE) | 10 45 | seq(2) | logger serial(4,LE) | 02 00 00 + 12x00 | Modbus RTU | checksum | 15
 * The response carries the Modbus RTU reply at byte 25. */

#include "deye.h"

#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "lwip/sockets.h"

#include "secrets.h" // DONGLE_IP, DONGLE_SERIAL

#ifndef DONGLE_PORT
#define DONGLE_PORT 8899
#endif
#ifndef DEYE_MODBUS_SLAVE
#define DEYE_MODBUS_SLAVE 1
#endif

/* Battery register block. Single-phase hybrid (SUN-xK-SG01/03/05LP1) by default;
 * define DEYE_THREE_PHASE in secrets.h for SUN-xK-SG04LP3 / SG01HP3. */
#ifdef DEYE_THREE_PHASE
#define BAT_REG_START 586
#define BAT_REG_COUNT 6
#define OFF_TEMP 0
#define OFF_VOLT 1
#define OFF_SOC  2
#define OFF_POW  4
#define OFF_CUR  5
#else
#define BAT_REG_START 182
#define BAT_REG_COUNT 10
#define OFF_TEMP 0
#define OFF_VOLT 1
#define OFF_SOC  2
#define OFF_POW  8
#define OFF_CUR  9
#endif

#define V5_START       0xA5
#define V5_END         0x15
#define V5_HEADER_LEN  11
#define V5_MODBUS_OFF  25    // Modbus RTU frame start in a response
#define V5_TIMEOUT_S   10
#define MAX_REGS       60

static const char *TAG = "deye";

static int s_sock = -1;
static uint8_t s_seq;

/* ------------------------------------------------------------------ helpers */

static uint16_t modbus_crc(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int b = 0; b < 8; b++) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
        }
    }
    return crc;
}

static uint8_t v5_checksum(const uint8_t *frame, size_t len)
{
    uint8_t sum = 0;
    for (size_t i = 1; i < len - 2; i++) sum += frame[i];
    return sum;
}

static void put_le16(uint8_t *p, uint16_t v) { p[0] = v & 0xFF; p[1] = v >> 8; }
static void put_le32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (v >> (8 * i)) & 0xFF; }
static uint16_t get_le16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static uint32_t get_le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

/* ------------------------------------------------------------------ socket */

static void dongle_close(void)
{
    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
}

static esp_err_t dongle_connect(void)
{
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DONGLE_PORT),
    };
    if (inet_pton(AF_INET, DONGLE_IP, &addr.sin_addr) != 1) {
        ESP_LOGE(TAG, "Invalid DONGLE_IP \"%s\"", DONGLE_IP);
        return ESP_ERR_INVALID_ARG;
    }

    s_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s_sock < 0) return ESP_FAIL;

    struct timeval tv = {.tv_sec = V5_TIMEOUT_S};
    setsockopt(s_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s_sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(s_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "Connect to %s:%d failed (errno %d)", DONGLE_IP, DONGLE_PORT, errno);
        dongle_close();
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Connected to logger %s:%d", DONGLE_IP, DONGLE_PORT);
    return ESP_OK;
}

static esp_err_t recv_exact(uint8_t *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        int r = recv(s_sock, buf + got, n - got, 0);
        if (r <= 0) {
            ESP_LOGE(TAG, "%s", r == 0 ? "Logger closed connection" : "Receive timeout/error");
            return ESP_FAIL;
        }
        got += r;
    }
    return ESP_OK;
}

/* Read one V5 frame (resyncs on the start byte). */
static esp_err_t recv_frame(uint8_t *buf, size_t cap, size_t *out_len)
{
    do {
        if (recv_exact(buf, 1) != ESP_OK) return ESP_FAIL;
    } while (buf[0] != V5_START);

    if (recv_exact(buf + 1, 2) != ESP_OK) return ESP_FAIL;
    size_t total = 13 + get_le16(buf + 1);
    if (total > cap) {
        ESP_LOGE(TAG, "V5 frame too large (%u bytes)", (unsigned)total);
        return ESP_FAIL;
    }
    if (recv_exact(buf + 3, total - 3) != ESP_OK) return ESP_FAIL;
    *out_len = total;
    return ESP_OK;
}

/* ------------------------------------------------------------------ modbus over V5 */

static esp_err_t read_holding_once(uint16_t start, uint16_t count, uint16_t *regs)
{
    // ---- build request: header(11) + payload(15) + modbus(8) + checksum + end
    uint8_t req[V5_HEADER_LEN + 15 + 8 + 2] = {0};
    if (++s_seq == 0) s_seq = 1;

    req[0] = V5_START;
    put_le16(req + 1, 15 + 8);
    put_le16(req + 3, 0x4510);           // request control code
    req[5] = s_seq;
    req[6] = 0;
    put_le32(req + 7, DONGLE_SERIAL);
    req[11] = 0x02;                      // frame type: inverter; rest of payload header is zeros

    uint8_t *mb = req + 26;
    mb[0] = DEYE_MODBUS_SLAVE;
    mb[1] = 0x03;                        // read holding registers
    mb[2] = start >> 8; mb[3] = start & 0xFF;
    mb[4] = count >> 8; mb[5] = count & 0xFF;
    uint16_t crc = modbus_crc(mb, 6);
    mb[6] = crc & 0xFF; mb[7] = crc >> 8;

    req[sizeof(req) - 1] = V5_END;
    req[sizeof(req) - 2] = v5_checksum(req, sizeof(req));

    if (send(s_sock, req, sizeof(req), 0) != sizeof(req)) {
        ESP_LOGE(TAG, "Send failed (errno %d)", errno);
        return ESP_FAIL;
    }

    // ---- receive, skipping heartbeats / unrelated frames
    uint8_t resp[V5_MODBUS_OFF + 5 + 2 * MAX_REGS + 2 + 2 + 16];
    for (int attempt = 0; attempt < 5; attempt++) {
        size_t len;
        if (recv_frame(resp, sizeof(resp), &len) != ESP_OK) return ESP_FAIL;

        if (resp[len - 1] != V5_END || resp[len - 2] != v5_checksum(resp, len)) {
            ESP_LOGW(TAG, "Bad V5 frame (end/checksum), skipping");
            continue;
        }
        uint32_t reply_serial = get_le32(resp + 7);
        if (reply_serial != DONGLE_SERIAL) {
            ESP_LOGE(TAG, "Wrong DONGLE_SERIAL: sent %lu, logger says %lu",
                     (unsigned long)DONGLE_SERIAL, (unsigned long)reply_serial);
            return ESP_ERR_INVALID_ARG;
        }
        if (get_le16(resp + 3) != 0x1510 || resp[11] != 0x02 || resp[5] != s_seq) {
            ESP_LOGD(TAG, "Skipping non-inverter frame");
            continue;
        }

        // ---- Modbus RTU reply: slave, fn, byte count, data..., crc (+ optional 00 00)
        const uint8_t *m = resp + V5_MODBUS_OFF;
        size_t mlen = len - V5_MODBUS_OFF - 2;
        if (mlen < 5) {
            ESP_LOGE(TAG, "No Modbus data in reply (%u bytes)", (unsigned)mlen);
            return ESP_FAIL;
        }
        if (m[1] == 0x83) {
            ESP_LOGE(TAG, "Modbus exception %d", m[2]);
            return ESP_FAIL;
        }
        uint8_t bc = m[2];
        if (m[0] != DEYE_MODBUS_SLAVE || m[1] != 0x03 || bc != count * 2 || mlen < 5u + bc) {
            ESP_LOGE(TAG, "Unexpected Modbus reply");
            return ESP_FAIL;
        }
        uint16_t got_crc = m[3 + bc] | (m[4 + bc] << 8);
        if (modbus_crc(m, 3 + bc) != got_crc) {
            ESP_LOGE(TAG, "Modbus CRC mismatch");
            return ESP_FAIL;
        }
        for (int i = 0; i < count; i++) regs[i] = (m[3 + 2 * i] << 8) | m[4 + 2 * i];
        return ESP_OK;
    }
    ESP_LOGE(TAG, "No matching reply from logger");
    return ESP_FAIL;
}

static esp_err_t read_holding(uint16_t start, uint16_t count, uint16_t *regs)
{
    if (count == 0 || count > MAX_REGS) return ESP_ERR_INVALID_ARG;
    if (s_seq == 0) s_seq = (uint8_t)esp_random();

    if (s_sock < 0 && dongle_connect() != ESP_OK) return ESP_FAIL;
    esp_err_t err = read_holding_once(start, count, regs);
    if (err != ESP_OK) dongle_close(); // fresh connection next time
    return err;
}

/* ------------------------------------------------------------------ battery */

esp_err_t deye_read_battery(deye_battery_t *out)
{
    uint16_t r[BAT_REG_COUNT];
    esp_err_t err = read_holding(BAT_REG_START, BAT_REG_COUNT, r);
    if (err != ESP_OK) return err;

    out->temperature = ((int)r[OFF_TEMP] - 1000) / 10.0f; // raw 1000 = 0 °C
    out->voltage = r[OFF_VOLT] / 100.0f;
    out->soc = r[OFF_SOC];
    out->power = (int16_t)r[OFF_POW];
    out->current = (int16_t)r[OFF_CUR] / 100.0f;
    return ESP_OK;
}
