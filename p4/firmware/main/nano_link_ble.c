// P4 board: the small board's Bluetooth link (its main/nano_link.c), behind nano_link.c: the Nano over Bluetooth
// only while its USB cable is out (nano_ble_allow_nano), and NimBLE for the other clients (MIDI controller, phone,
// app bridge) all the time. NimBLE runs here, its controller in the ESP32-C6 (esp_hosted, VHCI over SDIO).
// Differences to the small board: the nano_ble_* names, the allow switch, the start through esp_hosted.
#include "nano_link.h"
#include "nano_link_transport.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "nimble/ble.h"
#include "nimble/hci_common.h"
#include "os/endian.h"
#include "esp_timer.h"
#include "esp_hosted.h"
#include "app_link.h"
#include "p4_c6_update.h"
#ifdef NANO_P4
#include "p4_audio.h"   // (p4_audio_streaming)
#endif

static const char *TAG = "nano_ble";

#define SVC_A002 0xA002
#define SVC_A003 0xA003
#define CHR_C304 0xC304
#define CHR_C305 0xC305
#define DSC_CCCD 0x2902

#define MAX_MESSAGE (256 * 1024)  // the capture/IR library is the largest reply; the buffer lives in PSRAM
#define MAX_PACKET 520

// Not exported by a public header in ESP-IDF; the NimBLE examples declare it the same way.
void ble_store_config_init(void);

typedef struct {
    char label[40];
    uint32_t len;
    uint8_t *data;                      // NULL: send the newest value of s_values[value]
    uint32_t type;                      // packets: the message type (it is at the end of the last packet)
    uint8_t owner;                      // NANO_OWNER_BOARD / NANO_OWNER_APP
    int8_t value;                       // index in s_values, -1 = none
    bool packets;                       // data holds several packets of one long message (from the app)
} write_job_t;

// Replies carry no request id. The Nano answers in order, so every request with a known reply type is noted
// with its sender; a reply goes to the sender of the oldest open request of its type. Messages the Nano sends
// on its own (preset changed on the pedal, tuner, ...) go to both.
typedef struct {
    uint32_t reply;
    uint8_t owner;
    uint8_t kind;   // state requests: STATE_FULL (with the preset list, 11-18 KB) or STATE_CURRENT - both answered with 2
    int64_t at_us;
} pending_t;
#define STATE_FULL 1
#define STATE_CURRENT 2
#define PENDING_MAX 24
#define PENDING_TIMEOUT_US (5 * 1000 * 1000)
#define PENDING_MAX_US (12 * 1000 * 1000)   // ... and never longer than this: a request the Nano did not answer must
                                            // not take the replies of later ones while messages keep coming
static pending_t s_pending[PENDING_MAX];
static int s_pending_count;
static int64_t s_last_reply_us;   // the Nano's last message: a request waits from then on (it answers in order)
static SemaphoreHandle_t s_pending_lock;
static nano_forward_cb s_forward;

// Values of a control (FX parameter 99, value message 26, cab setting 94) arrive faster than the Nano takes them
// (every write waits for its response). A value still waiting in the queue is replaced by a newer one for the same
// control, so a slider never builds up a backlog; the write keeps its place among the other messages.
#define VALUE_SLOTS 12
static struct {
    bool queued;                        // its job waits in the queue
    uint32_t key;                       // message type << 16 | control
    uint8_t owner, len;
    uint8_t data[32];
    char label[40];
} s_values[VALUE_SLOTS];
static SemaphoreHandle_t s_values_lock;

// Connection interval 15 ms (NimBLE's default is 30-50 ms; with a range the Nano takes the slow end). Every write
// waits for the Nano's response (C304 takes no writes without response), so the interval sets how fast values
// follow a slider and how fast a preset changes.
static const struct ble_gap_conn_params NANO_CONN_PARAMS = {
    .scan_itvl = 0x0010,
    .scan_window = 0x0010,
    .itvl_min = 0x000C,               // units of 1.25 ms
    .itvl_max = 0x000C,
    .latency = 0,
    .supervision_timeout = 0x0190,    // units of 10 ms: 4 s - a short radio dropout on stage is not a lost link
    .min_ce_len = 0,
    .max_ce_len = 0,
};

static nano_message_cb s_on_message;
static nano_link_cb s_on_link;
static uint8_t s_own_addr_type;

static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_svc_start[2], s_svc_end[2];   // [0] = A002, [1] = A003
static int s_svc_index;
static uint16_t s_c304, s_c305, s_c305_cccd;
static bool s_c304_no_rsp;   // C304 takes writes without response: values are sent that way (no round trip)
static volatile bool s_ready;
static bool s_security_tried;

// Scanning is shared: it runs while the Nano is not connected or another client (MIDI) asks for it.
static bool s_synced;
static volatile bool s_connecting;                 // a GAP connect procedure is running (Nano or other)
static volatile bool s_scan_other, s_scan_other_fast;
static int s_scan_mode;                            // running scan: 0 none, 1 fast, 2 slow, 3 the start's (see s_boost)
static volatile bool s_boost;                      // the start: the slow scan at full radio time (ble_start_task)
static nano_link_adv_cb s_adv_hook;

// The controller's writes go first: the app's (mostly reads after a change) wait while the controller has something
// to send, so footswitches stay as quick as without the app.
static QueueHandle_t s_write_queue, s_app_queue;
static SemaphoreHandle_t s_write_ready;   // one count per queued job
static SemaphoreHandle_t s_write_done;
static volatile int s_write_status;

static uint8_t *s_rx;
static size_t s_rx_len;
static bool s_rx_active;

// From "connected" to "notifications on" the Nano has SETUP_US; a setup that hangs (an MTU exchange or a discovery
// without an answer would only give up after 30 s) is cut off and tried again.
#define SETUP_US (8 * 1000 * 1000)
static esp_timer_handle_t s_setup_timer;
static volatile bool s_nano_allowed;   // the Nano may be connected over Bluetooth (no USB cable)
static nano_link_stats_t s_stats;   // (written by the host task, read by the app task: plain numbers for a status page)

static int gap_event(struct ble_gap_event *event, void *arg);
static void discover_characteristics(void);
static void scan_update(void);

// ---- helpers ----

// True for a 16-bit UUID or its 128-bit Bluetooth base form (0000xxxx-0000-1000-8000-00805f9b34fb).
static bool uuid_is(const ble_uuid_t *u, uint16_t v)
{
    if (u->type == BLE_UUID_TYPE_16) return ble_uuid_u16(u) == v;
    if (u->type == BLE_UUID_TYPE_128) {
        static const uint8_t base[12] = { 0xfb, 0x34, 0x9b, 0x5f, 0x80, 0x00, 0x00, 0x80, 0x00, 0x10, 0x00, 0x00 };
        const uint8_t *b = ((const ble_uuid128_t *)u)->value;
        return memcmp(b, base, sizeof(base)) == 0 && b[12] == (v & 0xff) && b[13] == (v >> 8) && b[14] == 0 && b[15] == 0;
    }
    return false;
}

static void log_hex(const char *prefix, const uint8_t *d, size_t n)
{
    char line[3 * 48 + 8];
    size_t shown = n < 48 ? n : 48, pos = 0;
    for (size_t i = 0; i < shown; i++) pos += snprintf(line + pos, sizeof(line) - pos, "%02X ", d[i]);
    if (shown < n) snprintf(line + pos, sizeof(line) - pos, "...");
    ESP_LOGI(TAG, "%s (%u bytes): %s", prefix, (unsigned)n, line);
}

static void setup_overdue(void *arg)
{
    if (s_conn == BLE_HS_CONN_HANDLE_NONE || s_ready) return;
    ESP_LOGE(TAG, "Link setup takes too long - disconnecting and trying again");
    ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
}

// Development: end the connection properly and stay away for a while - to see how long the Nano can still be found
// after the controller has gone (it was not found any more after the controller had been away for half a minute
// without saying goodbye).
static int64_t s_hold_until_us;

void nano_ble_pause(int seconds)
{
    s_hold_until_us = esp_timer_get_time() + (int64_t)seconds * 1000000;
    ESP_LOGW(TAG, "Disconnecting properly and staying away for %d s", seconds);
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
}

void nano_ble_restart(void)
{
    if (s_conn == BLE_HS_CONN_HANDLE_NONE) return;
    ESP_LOGW(TAG, "Disconnecting to connect afresh");
    ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
}

static void fail_link(const char *why, int rc)
{
    ESP_LOGE(TAG, "%s (%d) - disconnecting", why, rc);
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
}

// ---- scanning ----

// Starts, stops or changes the scan to what is needed now: fast while the Nano is missing or a device list is
// shown, slow (10 % of the radio time) while another client only waits for its stored device.
static void scan_update(void)
{
    if (!s_synced) return;
    int want = 0;
    if (!s_connecting) {
        // While the Nano link is being set up (connect, MTU, discovery) the radio belongs to it.
        bool nano_busy = s_conn != BLE_HS_CONN_HANDLE_NONE && !s_ready;
        if ((s_nano_allowed && s_conn == BLE_HS_CONN_HANDLE_NONE) || (s_scan_other && s_scan_other_fast && !nano_busy)) want = 1;
        else if (s_scan_other && !nano_busy) want = s_boost ? 3 : 2;
    }
    if (want == s_scan_mode && (want == 0) == !ble_gap_disc_active()) return;
    if (ble_gap_disc_active()) ble_gap_disc_cancel();
    s_scan_mode = 0;
    if (!want) return;
    struct ble_gap_disc_params params = { 0 };
    params.filter_duplicates = 1;
    params.passive = 0;   // active scan: the name may only be in the scan response
    if (want == 2) {
        params.itvl = 0x00A0;     // 100 ms
        params.window = 0x0010;   // 10 ms
    } else if (want == 3) {
        params.itvl = 0x0030;     // 30 ms
        params.window = 0x0030;   // all of it
    }
    int rc = ble_gap_disc(s_own_addr_type, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Scan start failed: %d", rc);
        return;
    }
    s_scan_mode = want;
    if (s_nano_allowed && s_conn == BLE_HS_CONN_HANDLE_NONE) ESP_LOGI(TAG, "Scanning for the Nano Cortex (Bluetooth on, Cortex Cloud and the editor disconnected)...");
}

static void start_scan(void)
{
    scan_update();
}

bool nano_link_bluetooth_ready(void)
{
    return s_synced;
}

void nano_link_set_adv_hook(nano_link_adv_cb cb)
{
    s_adv_hook = cb;
}

void nano_link_scan_request(bool on, bool fast)
{
    s_scan_other = on;
    s_scan_other_fast = fast;
    scan_update();
}

bool nano_link_connect_other(const ble_addr_t *addr, ble_gap_event_fn *cb, void *arg)
{
    if (s_connecting || !s_synced) return false;
    if (ble_gap_disc_active()) ble_gap_disc_cancel();
    s_scan_mode = 0;
    s_connecting = true;
    int rc = ble_gap_connect(s_own_addr_type, addr, 10000, NULL, cb, arg);
    if (rc != 0) {
        ESP_LOGE(TAG, "Connect not started: %d", rc);
        s_connecting = false;
        scan_update();
        return false;
    }
    return true;
}

void nano_link_other_connect_done(void)
{
    s_connecting = false;
    scan_update();
}

static bool is_nano(const struct ble_hs_adv_fields *f)
{
    for (int i = 0; i < f->num_uuids16; i++) {
        uint16_t u = ble_uuid_u16(&f->uuids16[i].u);
        if (u == SVC_A002 || u == SVC_A003) return true;
    }
    if (f->name && f->name_len) {
        char name[32];
        size_t n = f->name_len < sizeof(name) - 1 ? f->name_len : sizeof(name) - 1;
        for (size_t i = 0; i < n; i++) name[i] = (char)tolower(f->name[i]);
        name[n] = 0;
        if (strstr(name, "nano cortex")) return true;   // "Mini Board Nano Cortex" (not other "nano" devices)
    }
    return false;
}

// Logs every named device once, so a Nano with an unexpected name can still be identified.
// The Nano's manufacturer data as it advertises it (Cortex Cloud takes the device's identity from it): kept for the
// app bridge's "Cortex Cloud" mode, which advertises the same.
static uint8_t s_nano_mfg[27];
static uint8_t s_nano_mfg_len;

size_t nano_ble_nano_mfg(uint8_t *out, size_t max)
{
    size_t n = s_nano_mfg_len < max ? s_nano_mfg_len : max;
    memcpy(out, s_nano_mfg, n);
    return n;
}

static void keep_nano_mfg(const struct ble_hs_adv_fields *f)
{
    if (!f->mfg_data || !f->mfg_data_len || f->mfg_data_len > sizeof(s_nano_mfg)) return;
    if (f->mfg_data_len == s_nano_mfg_len && !memcmp(f->mfg_data, s_nano_mfg, s_nano_mfg_len)) return;
    memcpy(s_nano_mfg, f->mfg_data, f->mfg_data_len);
    s_nano_mfg_len = f->mfg_data_len;
    char hex[3 * sizeof(s_nano_mfg) + 1] = "";
    for (int i = 0; i < s_nano_mfg_len; i++) snprintf(hex + 3 * i, 4, "%02X ", s_nano_mfg[i]);
    ESP_LOGI(TAG, "Nano's manufacturer data (%u bytes): %s", (unsigned)s_nano_mfg_len, hex);
}

static void log_seen(const struct ble_hs_adv_fields *f, const ble_addr_t *addr, int8_t rssi)
{
    static ble_addr_t seen[24];
    static int count;
    if (!f->name || !f->name_len) return;
    for (int i = 0; i < count; i++) if (ble_addr_cmp(&seen[i], addr) == 0) return;
    if (count < (int)(sizeof(seen) / sizeof(seen[0]))) seen[count++] = *addr;
    ESP_LOGI(TAG, "Seen: \"%.*s\" (RSSI %d)", f->name_len, (const char *)f->name, rssi);
}

// ---- GATT discovery and subscription ----

static int on_subscribed(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    if (err->status == 0) {
        s_ready = true;
        s_stats.ready_us = esp_timer_get_time();
        esp_timer_stop(s_setup_timer);
        ESP_LOGI(TAG, "Notifications on - link ready");
        if (s_on_link) s_on_link(true);
        scan_update();
        return 0;
    }
    if ((err->status == BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_AUTHEN) ||
         err->status == BLE_HS_ATT_ERR(BLE_ATT_ERR_INSUFFICIENT_ENC)) && !s_security_tried) {
        s_security_tried = true;
        ESP_LOGW(TAG, "The Nano asks for pairing - starting pairing");
        ble_gap_security_initiate(conn);
        return 0;
    }
    fail_link("Enabling notifications failed", err->status);
    return 0;
}

static void subscribe(void)
{
    static const uint8_t on[2] = { 0x01, 0x00 };
    int rc = ble_gattc_write_flat(s_conn, s_c305_cccd, on, sizeof(on), on_subscribed, NULL);
    if (rc != 0) fail_link("Subscribe write not started", rc);
}

static int on_descriptor(uint16_t conn, const struct ble_gatt_error *err, uint16_t chr_val_handle,
                         const struct ble_gatt_dsc *dsc, void *arg)
{
    if (err->status == 0) {
        if (!s_c305_cccd && dsc->handle > s_c305 && uuid_is(&dsc->uuid.u, DSC_CCCD)) s_c305_cccd = dsc->handle;
        return 0;
    }
    if (err->status == BLE_HS_EDONE) {
        if (!s_c305_cccd) {
            s_c305_cccd = s_c305 + 1;   // the usual layout
            ESP_LOGW(TAG, "No CCCD found for C305, trying handle %u", s_c305_cccd);
        }
        subscribe();
        return 0;
    }
    fail_link("Descriptor discovery failed", err->status);
    return 0;
}

static int on_characteristic(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_chr *chr, void *arg)
{
    if (err->status == 0) {
        if (uuid_is(&chr->uuid.u, CHR_C304)) {
            s_c304 = chr->val_handle;
            s_c304_no_rsp = (chr->properties & BLE_GATT_CHR_PROP_WRITE_NO_RSP) != 0;
            ESP_LOGI(TAG, "C304 properties 0x%02X (write without response %s)", chr->properties, s_c304_no_rsp ? "yes" : "no");
        }
        if (uuid_is(&chr->uuid.u, CHR_C305)) s_c305 = chr->val_handle;
        return 0;
    }
    if (err->status == BLE_HS_EDONE) {
        if (s_c304 && s_c305) {
            ESP_LOGI(TAG, "Found C304 (handle %u) and C305 (handle %u) in service %s", s_c304, s_c305, s_svc_index ? "A003" : "A002");
            int rc = ble_gattc_disc_all_dscs(s_conn, s_c305, s_svc_end[s_svc_index], on_descriptor, NULL);
            if (rc != 0) fail_link("Descriptor discovery not started", rc);
        } else if (s_svc_index == 0 && s_svc_start[1]) {
            s_svc_index = 1;
            discover_characteristics();
        } else {
            fail_link("C304/C305 not found", 0);
        }
        return 0;
    }
    fail_link("Characteristic discovery failed", err->status);
    return 0;
}

static void discover_characteristics(void)
{
    int rc = ble_gattc_disc_all_chrs(s_conn, s_svc_start[s_svc_index], s_svc_end[s_svc_index], on_characteristic, NULL);
    if (rc != 0) fail_link("Characteristic discovery not started", rc);
}

static int on_service(uint16_t conn, const struct ble_gatt_error *err, const struct ble_gatt_svc *svc, void *arg)
{
    if (err->status == 0) {
        for (int i = 0; i < 2; i++) {
            if (uuid_is(&svc->uuid.u, i ? SVC_A003 : SVC_A002)) {
                s_svc_start[i] = svc->start_handle;
                s_svc_end[i] = svc->end_handle;
            }
        }
        return 0;
    }
    if (err->status == BLE_HS_EDONE) {
        if (!s_svc_start[0] && !s_svc_start[1]) { fail_link("Service A002/A003 not found", 0); return 0; }
        s_svc_index = s_svc_start[0] ? 0 : 1;
        discover_characteristics();
        return 0;
    }
    fail_link("Service discovery failed", err->status);
    return 0;
}

static int on_mtu(uint16_t conn, const struct ble_gatt_error *err, uint16_t mtu, void *arg)
{
    if (err->status == 0) ESP_LOGI(TAG, "MTU %u", mtu);
    else ESP_LOGW(TAG, "MTU exchange failed (%d), continuing with the default", err->status);
    int rc = ble_gattc_disc_all_svcs(s_conn, on_service, NULL);
    if (rc != 0) fail_link("Service discovery not started", rc);
    return 0;
}

// ---- incoming packets ----

static uint32_t reply_type(uint32_t request)
{
    switch (request) {
    case 1: return 2;      // state
    case 29: return 30;    // preset change
    case 60: return 61;    // expression assignments
    case 65: return 66;    // settings
    case 67: return 68;    // update settings
    case 76: return 77;    // library
    case 78: return 79;    // load IR
    case 80: return 81;    // load capture
    case 95: return 96;    // cab settings
    case 111: return 112;  // rename
    case 137: return 138;  // FX parameters
    default: return 0;
    }
}

static void note_request(uint32_t request, uint8_t owner, const uint8_t *data, size_t len)
{
    uint32_t reply = reply_type(request);
    if (!reply) return;
    // (the full state request is READ alone, 08 03; the current one asks for more fields - see nano_state.c)
    uint8_t kind = request == 1 && len >= 6 ? (len - 6 <= 2 ? STATE_FULL : STATE_CURRENT) : 0;
    xSemaphoreTake(s_pending_lock, portMAX_DELAY);
    if (s_pending_count == PENDING_MAX) {
        memmove(s_pending, s_pending + 1, sizeof(s_pending[0]) * (PENDING_MAX - 1));
        s_pending_count--;
    }
    s_pending[s_pending_count++] = (pending_t){ .reply = reply, .owner = owner, .kind = kind, .at_us = esp_timer_get_time() };
    xSemaphoreGive(s_pending_lock);
}

// Owner of a reply (and the open request is closed), or NANO_OWNER_BOTH for messages nobody asked for.
static int route(uint32_t type)
{
    int owner = NANO_OWNER_BOTH;
    int64_t now = esp_timer_get_time();
    xSemaphoreTake(s_pending_lock, portMAX_DELAY);
    int keep = 0;
    for (int i = 0; i < s_pending_count; i++) {   // drop requests that never got an answer
        // (counted from the Nano's last message, not from the request: a request behind a long reply - the library,
        // 3 s - would else expire while the Nano is still busy, and its reply would go to the wrong side)
        int64_t since = s_pending[i].at_us > s_last_reply_us ? s_pending[i].at_us : s_last_reply_us;
        if (now - since < PENDING_TIMEOUT_US && now - s_pending[i].at_us < PENDING_MAX_US) s_pending[keep++] = s_pending[i];
    }
    s_pending_count = keep;
    // The state (reply 2) is the same for whoever asked: while both sides wait for one of the same kind, it goes to
    // both and closes the oldest request of each. (The Nano sometimes leaves a state request unanswered - during a
    // preset change - and the replies after it would else go to the wrong side: the editor kept showing the preset
    // before.) Not for different kinds: the board's full state (after a save from the editor) went to the editor as
    // its current preset too, and the editor stalled for half a minute.
    if (type == 2) {
        int board = -1, app = -1;
        for (int i = 0; i < s_pending_count; i++) {
            if (s_pending[i].reply != type) continue;
            if (s_pending[i].owner == NANO_OWNER_APP && app < 0) app = i;
            if (s_pending[i].owner != NANO_OWNER_APP && board < 0) board = i;
        }
        if (board >= 0 && app >= 0 && s_pending[board].kind == s_pending[app].kind) {
            int first = board < app ? board : app, second = board < app ? app : board;
            memmove(s_pending + second, s_pending + second + 1, sizeof(s_pending[0]) * (size_t)(s_pending_count - second - 1));
            memmove(s_pending + first, s_pending + first + 1, sizeof(s_pending[0]) * (size_t)(s_pending_count - first - 2));
            s_pending_count -= 2;
            s_last_reply_us = now;
            xSemaphoreGive(s_pending_lock);
            return NANO_OWNER_BOTH;
        }
    }
    for (int i = 0; i < s_pending_count; i++) {
        if (s_pending[i].reply != type) continue;
        owner = s_pending[i].owner;
        memmove(s_pending + i, s_pending + i + 1, sizeof(s_pending[0]) * (size_t)(s_pending_count - i - 1));
        s_pending_count--;
        break;
    }
    s_last_reply_us = now;
    xSemaphoreGive(s_pending_lock);
    return owner;
}

static void deliver(const uint8_t *body, size_t n)
{
    if (n < 4) return;
    uint32_t type = body[n - 4] | (body[n - 3] << 8) | (body[n - 2] << 16) | ((uint32_t)body[n - 1] << 24);
    int owner = route(type);
    if (owner != NANO_OWNER_APP && s_on_message) s_on_message(type, body, n - 4);
    if (owner != NANO_OWNER_BOARD && s_forward) s_forward(body, n);
}

static void on_packet(const uint8_t *d, size_t n)
{
    if (n < 2) return;
    uint8_t flags = d[1];
    if (flags == 0xC0) {   // complete single-packet message
        deliver(d + 2, n - 2);
        return;
    }
    static int64_t started_us;
    if (flags & 0x40) {    // first packet of a longer message
        s_rx_len = 0;
        s_rx_active = true;
        started_us = esp_timer_get_time();
    }
    if (!s_rx_active) {
        ESP_LOGW(TAG, "Packet without start ignored (flags %02X)", flags);
        return;
    }
    if (s_rx_len + n - 2 > MAX_MESSAGE) {
        ESP_LOGE(TAG, "Message larger than %d bytes dropped", MAX_MESSAGE);
        s_rx_active = false;
        return;
    }
    memcpy(s_rx + s_rx_len, d + 2, n - 2);
    s_rx_len += n - 2;
    if (flags & 0x80) {    // last packet
        s_rx_active = false;
        // How long a long reply takes to come in (the preset list, the library): the app gets it only then
        if (s_rx_len >= 4096) ESP_LOGI(TAG, "Long message from the Nano: %u bytes in %lld ms", (unsigned)s_rx_len, (esp_timer_get_time() - started_us) / 1000);
        deliver(s_rx, s_rx_len);
    }
}

// ---- writes ----

static int on_written(uint16_t conn, const struct ble_gatt_error *err, struct ble_gatt_attr *attr, void *arg)
{
    s_write_status = err->status;
    xSemaphoreGive(s_write_done);
    return 0;
}

static uint32_t frame_type(const uint8_t *d, size_t n)
{
    return n < 6 ? 0 : d[n - 4] | (d[n - 3] << 8) | (d[n - 2] << 16) | ((uint32_t)d[n - 1] << 24);
}

// One packet with response. request: the message type it completes (0 = none, a middle packet of a long message).
static bool write_packet(const char *label, const uint8_t *data, size_t len, uint8_t owner, bool log, uint32_t request)
{
    if (!s_ready) {
        ESP_LOGW(TAG, "Not connected - dropped: %s", label);
        return false;
    }
    xSemaphoreTake(s_write_done, 0);
    if (log) log_hex(label, data, len);
    // The host can be out of buffers for a moment (a long reply is coming in, or going on to the app): the write is
    // tried again for up to half a second. Before, such a write was dropped - a footswitch press that never arrived.
    int rc, tries = 0;
    while ((rc = ble_gattc_write_flat(s_conn, s_c304, data, len, on_written, NULL)) == BLE_HS_ENOMEM && ++tries < 100 && s_ready) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    if (tries) ESP_LOGW(TAG, "%s: sent after %d ms (the host was out of buffers)", label, tries * 5);
    if (rc == 0) note_request(request, owner, data, len);   // (only a request that went out waits for a reply)
    if (rc != 0) ESP_LOGE(TAG, "Write not started (%d): %s", rc, label);
    else if (xSemaphoreTake(s_write_done, pdMS_TO_TICKS(3000)) != pdTRUE) ESP_LOGW(TAG, "No write response: %s", label);
    else if (s_write_status != 0) ESP_LOGW(TAG, "Write failed (%d): %s", s_write_status, label);
    else return true;
    return false;
}

static void write_frame(const char *label, const uint8_t *data, size_t len, uint8_t owner, bool log)
{
    write_packet(label, data, len, owner, log, frame_type(data, len));
}

// A long message from the app (a capture or IR for the Nano's library), its packets one after the other as the app
// cut them (in data: each packet's size in 2 bytes, then the packet). Nothing else goes to the Nano in between: the Nano puts the
// packets together and a foreign message in the middle would spoil the message.
static void write_packets(const write_job_t *job)
{
    int64_t start = esp_timer_get_time();
    size_t count = 0;
    for (size_t off = 0; off + 2 <= job->len;) {
        size_t n = (size_t)(job->data[off] | job->data[off + 1] << 8);
        off += 2;
        if (n == 0 || off + n > job->len) break;
        bool last = off + n >= job->len;
        if (!write_packet(job->label, job->data + off, n, job->owner, false, last ? job->type : 0)) {
            ESP_LOGW(TAG, "%s: stopped after %u of its packets", job->label, (unsigned)count);
            return;
        }
        count++;
        off += n;
    }
    ESP_LOGI(TAG, "%s: %u packets sent in %lld ms", job->label, (unsigned)count, (esp_timer_get_time() - start) / 1000);
}

// A value without waiting for the Nano's response (if C304 allows it): the next one can follow at once.
// The host may be out of buffers for a moment; then it is tried again shortly.
static void write_value(const char *label, const uint8_t *data, size_t len)
{
    if (!s_ready) return;
    if (!s_c304_no_rsp) {
        write_frame(label, data, len, NANO_OWNER_BOARD, false);
        return;
    }
    int rc, tries = 0;
    while ((rc = ble_gattc_write_no_rsp_flat(s_conn, s_c304, data, len)) == BLE_HS_ENOMEM && ++tries < 50) vTaskDelay(pdMS_TO_TICKS(4));
    if (rc != 0) ESP_LOGW(TAG, "Value not sent (%d): %s", rc, label);
}

// The control a value frame sets (type << 16 | control), or -1 for frames that are not values.
static int32_t value_key(const uint8_t *frame, size_t len)
{
    uint32_t type = frame_type(frame, len);
    if (type == 99 && len >= 10 && frame[2] == 0x08 && frame[4] == 0x18 && frame[6] == 0x20) {   // 08 01 18 slot 20 param
        return (int32_t)(type << 16 | frame[5] << 8 | frame[7]);
    }
    if (type == 26 && len >= 8 && frame[2] == 0x18) return (int32_t)(type << 16 | frame[3]);       // 18 id 20 value
    if (type == 94 && len >= 11) return (int32_t)(type << 16 | frame[2]);                           // field tag, float
    return -1;
}

static bool enqueue(const write_job_t *job)
{
    if (xQueueSend(job->owner == NANO_OWNER_APP ? s_app_queue : s_write_queue, job, 0) != pdTRUE) return false;
    xSemaphoreGive(s_write_ready);
    return true;
}

// Queues a value frame, or replaces the value of the same control that still waits.
// 1 = queued or replaced, 0 = not a value (queue it as a message), -1 = the queue is full.
static int queue_value(const uint8_t *frame, size_t len, const char *label, uint8_t owner)
{
    int32_t key = value_key(frame, len);
    if (key < 0 || len > sizeof(s_values[0].data)) return 0;
    int index = -1, free_index = -1;
    xSemaphoreTake(s_values_lock, portMAX_DELAY);
    for (int i = 0; i < VALUE_SLOTS; i++) {
        if (s_values[i].queued && s_values[i].key == (uint32_t)key) index = i;
        else if (!s_values[i].queued && free_index < 0) free_index = i;
    }
    bool replace = index >= 0;
    if (!replace) index = free_index;
    if (index >= 0) {
        s_values[index].queued = true;
        s_values[index].key = (uint32_t)key;
        s_values[index].owner = owner;
        s_values[index].len = (uint8_t)len;
        memcpy(s_values[index].data, frame, len);
        strlcpy(s_values[index].label, label, sizeof(s_values[index].label));
    }
    xSemaphoreGive(s_values_lock);
    if (index < 0) return 0;   // all slots busy: an ordinary message
    if (replace) return 1;
    write_job_t job = { .data = NULL, .owner = owner, .value = (int8_t)index };
    if (enqueue(&job)) return 1;
    xSemaphoreTake(s_values_lock, portMAX_DELAY);
    s_values[index].queued = false;
    xSemaphoreGive(s_values_lock);
    return -1;
}

static void writer_task(void *arg)
{
    write_job_t job;
    uint8_t value[32], value_len;
    char label[40];
    for (;;) {
        xSemaphoreTake(s_write_ready, portMAX_DELAY);
        if (xQueueReceive(s_write_queue, &job, 0) != pdTRUE && xQueueReceive(s_app_queue, &job, 0) != pdTRUE) continue;
        if (job.value >= 0) {   // the newest value of this control
            xSemaphoreTake(s_values_lock, portMAX_DELAY);
            value_len = s_values[job.value].len;
            memcpy(value, s_values[job.value].data, value_len);
            strlcpy(label, s_values[job.value].label, sizeof(label));
            s_values[job.value].queued = false;
            xSemaphoreGive(s_values_lock);
            write_value(label, value, value_len);   // values are not logged (there are many of them)
            continue;
        }
        if (job.packets) write_packets(&job);
        else write_frame(job.label, job.data, job.len, job.owner, job.owner == NANO_OWNER_BOARD);
        free(job.data);
    }
}

bool nano_ble_send(const char *label, uint32_t type, const uint8_t *payload, size_t len)
{
    if (len + 6 > 257) return false;   // the length byte covers everything after the first two bytes
    write_job_t job = { .len = (uint32_t)(len + 6), .value = -1 };
    job.data = malloc(job.len);
    if (!job.data) return false;
    job.data[0] = (uint8_t)(job.len - 2);
    job.data[1] = 0xC0;
    memcpy(job.data + 2, payload, len);
    for (int i = 0; i < 4; i++) job.data[2 + len + i] = (uint8_t)(type >> (8 * i));
    strlcpy(job.label, label, sizeof(job.label));
    job.owner = NANO_OWNER_BOARD;
    int queued = queue_value(job.data, job.len, label, NANO_OWNER_BOARD);
    if (queued) {
        free(job.data);
        return queued > 0;
    }
    if (!enqueue(&job)) {
        free(job.data);
        return false;
    }
    return true;
}

bool nano_ble_send_frame(const uint8_t *frame, size_t len)
{
    if (len < 6 || len > MAX_PACKET) return false;
    uint32_t type = frame_type(frame, len);
    char label[40];
    snprintf(label, sizeof(label), "App message %lu", (unsigned long)type);
    int queued = queue_value(frame, len, label, NANO_OWNER_APP);   // values: only the newest per control
    if (queued) return queued > 0;
    write_job_t job = { .len = (uint32_t)len, .owner = NANO_OWNER_APP, .value = -1 };
    job.data = malloc(len);
    if (!job.data) return false;
    memcpy(job.data, frame, len);
    snprintf(job.label, sizeof(job.label), "App message %lu", (unsigned long)type);
    if (!enqueue(&job)) {
        free(job.data);
        ESP_LOGW(TAG, "Write queue full - app message %lu dropped", (unsigned long)type);
        return false;
    }
    return true;
}

bool nano_ble_send_packets(uint8_t *packets, size_t len, uint32_t type)
{
    write_job_t job = { .len = (uint32_t)len, .data = packets, .type = type, .owner = NANO_OWNER_APP, .value = -1,
                        .packets = true };
    snprintf(job.label, sizeof(job.label), "App message %lu (%u bytes)", (unsigned long)type, (unsigned)len);
    if (!enqueue(&job)) {
        free(packets);
        ESP_LOGW(TAG, "Write queue full - long app message %lu dropped", (unsigned long)type);
        return false;
    }
    return true;
}

void nano_ble_set_forward(nano_forward_cb cb)
{
    s_forward = cb;
}

uint8_t nano_link_own_addr_type(void)
{
    return s_own_addr_type;
}

bool nano_ble_ready(void)
{
    return s_ready;
}

// ---- GAP ----

static void reset_link(void)
{
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    s_svc_start[0] = s_svc_start[1] = s_svc_end[0] = s_svc_end[1] = 0;
    s_c304 = s_c305 = s_c305_cccd = 0;
    s_c304_no_rsp = false;
    s_ready = false;
    s_security_tried = false;
    s_rx_active = false;
}

// No scan response from the Nano within the wait: scan anew (see BLE_GAP_EVENT_DISC)
static void rescan_for_nano(void *arg)
{
    if (s_conn != BLE_HS_CONN_HANDLE_NONE || s_connecting) return;
    ble_gap_disc_cancel();
    start_scan();
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_DISC: {
        struct ble_hs_adv_fields fields;
        if (ble_hs_adv_parse_fields(&fields, event->disc.data, event->disc.length_data) != 0) return 0;
        log_seen(&fields, &event->disc.addr, event->disc.rssi);
        if (is_nano(&fields)) keep_nano_mfg(&fields);
        // The Nano sends its identity (manufacturer data, for the Cortex Cloud mode of the app bridge) in the scan
        // response, which comes a moment after its advertisement: until it is known, wait for it - at most 300 ms -
        // before connecting.
        static ble_addr_t wait_addr;
        static int64_t wait_until_us;
        // (the scan response carries no name and no service: it is the Nano's by its address)
        bool nano_rsp = event->disc.event_type == BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP && wait_until_us &&
                        ble_addr_cmp(&wait_addr, &event->disc.addr) == 0;
        if (nano_rsp) keep_nano_mfg(&fields);
        if (s_nano_allowed && !s_nano_mfg_len && s_conn == BLE_HS_CONN_HANDLE_NONE && !s_connecting && is_nano(&fields) &&
            event->disc.event_type != BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP) {
            if (!wait_until_us || ble_addr_cmp(&wait_addr, &event->disc.addr) != 0) {
                wait_addr = event->disc.addr;
                wait_until_us = esp_timer_get_time() + 300 * 1000;
                // (the scan filters repeated advertisements: if no response comes, a new scan brings the
                // advertisement back after the wait, and it connects then)
                static esp_timer_handle_t rescan;
                if (!rescan) {
                    const esp_timer_create_args_t args = { .callback = rescan_for_nano, .name = "rescan" };
                    esp_timer_create(&args, &rescan);
                }
                esp_timer_stop(rescan);
                esp_timer_start_once(rescan, 400 * 1000);
            }
            if (esp_timer_get_time() < wait_until_us) return 0;
        }
        if (s_nano_allowed && s_conn == BLE_HS_CONN_HANDLE_NONE && !s_connecting && (is_nano(&fields) || nano_rsp) && esp_timer_get_time() < s_hold_until_us) {
            static int64_t said_us;   // (seen, but the pause is not over: the Nano is still advertising)
            if (esp_timer_get_time() - said_us > 5000000) {
                said_us = esp_timer_get_time();
                ESP_LOGI(TAG, "Nano seen during the pause (%d s left)", (int)((s_hold_until_us - esp_timer_get_time()) / 1000000));
            }
            return 0;
        }
        if (s_nano_allowed && s_conn == BLE_HS_CONN_HANDLE_NONE && !s_connecting && (is_nano(&fields) || nano_rsp)) {
            ESP_LOGI(TAG, "Nano Cortex found - connecting");
            ble_gap_disc_cancel();
            s_scan_mode = 0;
            s_connecting = true;
            int rc = ble_gap_connect(s_own_addr_type, &event->disc.addr, 10000, &NANO_CONN_PARAMS, gap_event, NULL);
            if (rc != 0) {
                ESP_LOGE(TAG, "Connect not started: %d", rc);
                s_connecting = false;
                start_scan();
            }
            return 0;
        }
        if (s_adv_hook) s_adv_hook(&event->disc.addr, event->disc.rssi, &fields);
        return 0;
    }
    case BLE_GAP_EVENT_DISC_COMPLETE:
        s_scan_mode = 0;
        start_scan();
        return 0;
    case BLE_GAP_EVENT_CONNECT:
        s_connecting = false;
        if (event->connect.status != 0) {
            ESP_LOGW(TAG, "Connection failed: %d", event->connect.status);
            start_scan();
            return 0;
        }
        reset_link();
        s_conn = event->connect.conn_handle;
        if (!s_nano_allowed) {   // the cable came in meanwhile: the Nano is on USB
            ESP_LOGI(TAG, "Nano connected over Bluetooth, but its USB cable is in - disconnecting");
            ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(s_conn, &desc) == 0) ESP_LOGI(TAG, "Connection interval %.2f ms", desc.conn_itvl * 1.25f);
        ESP_LOGI(TAG, "Connected - exchanging MTU");
        esp_timer_stop(s_setup_timer);
        esp_timer_start_once(s_setup_timer, SETUP_US);
        int rc = ble_gattc_exchange_mtu(s_conn, on_mtu, NULL);
        if (rc != 0) fail_link("MTU exchange not started", rc);
        start_scan();   // continues only if another client needs it
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGW(TAG, "Disconnected (reason 0x%X)", event->disconnect.reason);
        if (s_ready) {   // a link that was up (not a setup that failed)
            s_stats.drops++;
            s_stats.last_reason = event->disconnect.reason;
            s_stats.last_drop_us = esp_timer_get_time();
        }
        s_stats.ready_us = 0;
        esp_timer_stop(s_setup_timer);
        reset_link();
        xSemaphoreTake(s_pending_lock, portMAX_DELAY);   // no reply of the old link is waited for any more
        s_pending_count = 0;
        xSemaphoreGive(s_pending_lock);
        s_write_status = BLE_HS_ENOTCONN;
        xSemaphoreGive(s_write_done);
        if (s_on_link) s_on_link(false);
        start_scan();
        return 0;
    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.status == 0) {
            ESP_LOGI(TAG, "Paired / encrypted - enabling notifications again");
            subscribe();
        } else {
            fail_link("Pairing failed", event->enc_change.status);
        }
        return 0;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        // The Nano forgot an old bond: delete ours and pair again.
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) ble_store_util_delete_peer(&desc.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU now %u", event->mtu.value);
        return 0;
    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc desc;
        if (event->conn_update.status == 0 && ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0) {
            ESP_LOGI(TAG, "Connection interval now %.2f ms", desc.conn_itvl * 1.25f);
        }
        return 0;
    }
    case BLE_GAP_EVENT_NOTIFY_RX: {
        if (event->notify_rx.attr_handle != s_c305) return 0;
        static uint8_t packet[MAX_PACKET];
        uint16_t n = OS_MBUF_PKTLEN(event->notify_rx.om);
        if (n > sizeof(packet)) {
            ESP_LOGE(TAG, "Packet of %u bytes too large", n);
            return 0;
        }
        os_mbuf_copydata(event->notify_rx.om, 0, n, packet);
        on_packet(packet, n);
        return 0;
    }
    default:
        return 0;
    }
}

// ---- host ----

// The size of the pieces NimBLE cuts a long packet into for the controller. The C6's controller takes pieces of up to
// 517 bytes (LE Read Buffer Size) and NimBLE cuts to that size - but its one buffer for a piece holds 255 bytes
// (BLE_ACL_MAX_PKT_SIZE; ble_hs_hci.c: "one-element mbuf pool", and mem_split_frag fails when the piece does not fit
// into it). A packet of 518 bytes or more - a full packet to the editor at MTU 517 is 519 - was then never cut and
// never sent, and everything behind it waited until the other side gave up (the editor through the 7" board loaded
// for ever, 2026-11-27; shorter packets go out whole and never showed it). On the 4.3" board NimBLE cuts to 255 for
// its own controller; here the host is told the same size. The two functions are NimBLE's own
// (host/src/ble_hs_hci_priv.h), not in its public headers. At the sync nothing is connected, so setting the count
// of free controller buffers anew is right. on_sync runs after every host reset too, after the start-up has set the
// controller's size again. Checked against ESP-IDF 6.0.2 (2026-11-27): look again after an ESP-IDF update
// (ble_hs_hci.c's fragment pool and split, ble_hs_startup.c setting the size).
int ble_hs_hci_cmd_tx(uint16_t opcode, const void *cmd, uint8_t cmd_len, void *rsp, uint8_t rsp_len);
int ble_hs_hci_set_buf_sz(uint16_t pktlen, uint16_t max_pkts);

static void limit_piece_size(void)
{
    struct ble_hci_le_rd_buf_size_rp rp = { 0 };
    int rc = ble_hs_hci_cmd_tx(BLE_HCI_OP(BLE_HCI_OGF_LE, BLE_HCI_OCF_LE_RD_BUF_SIZE), NULL, 0, &rp, sizeof(rp));
    unsigned len = le16toh(rp.data_len), count = rp.data_packets;
    if (rc != 0 || !count || !len) {
        ESP_LOGE(TAG, "Bluetooth: the controller's packet size not read (%d) - long Bluetooth packets will hang", rc);
        return;
    }
    if (len <= BLE_ACL_MAX_PKT_SIZE) {
        ESP_LOGI(TAG, "Bluetooth: the controller takes %u packets of up to %u bytes", count, len);
        return;
    }
    rc = ble_hs_hci_set_buf_sz(BLE_ACL_MAX_PKT_SIZE, (uint16_t)count);
    if (rc != 0) ESP_LOGE(TAG, "Bluetooth: packet size not set (%d) - long Bluetooth packets will hang", rc);
    else ESP_LOGI(TAG, "Bluetooth: the controller takes %u packets of up to %u bytes - long packets are cut to %d bytes",
                  count, len, BLE_ACL_MAX_PKT_SIZE);
}

static void on_sync(void)
{
    limit_piece_size();
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    s_synced = true;
    ESP_LOGI(TAG, "Bluetooth ready");
    start_scan();
    app_link_refresh();   // (what main.c allowed before Bluetooth was up: the app bridge, the phone)
}

void nano_ble_stats(nano_link_stats_t *out)
{
    *out = s_stats;
}

void nano_ble_log_status(void)
{
    ESP_LOGI(TAG, "Status: Bluetooth %s, scan %d (%s), Nano %s%s", s_synced ? "ready" : "NOT READY", s_scan_mode,
             ble_gap_disc_active() ? "running" : "off", s_conn == BLE_HS_CONN_HANDLE_NONE ? "not connected" : "connected",
             s_connecting ? ", connecting" : "");
}

static void on_reset(int reason)
{
    ESP_LOGE(TAG, "Bluetooth host reset: %d", reason);
}

static void host_task(void *param)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

#define HOSTED_PRIORITY 15   // below the USB audio tasks (19-21), above the screen

// The C6's Bluetooth controller through esp_hosted, then NimBLE. In a task of its own: the C6 may take a moment
// (or not answer at all - then Bluetooth stays off and everything else goes on).
static void ble_start_task(void *arg)
{
    (void)arg;
    if (esp_hosted_connect_to_slave() != ESP_OK) {
        ESP_LOGE(TAG, "Bluetooth: the ESP32-C6 does not answer - Bluetooth off");
        vTaskDelete(NULL);
    }
    // esp_hosted's own tasks run at priority 23 on either core - above the USB audio (20-21, core 0): a burst of
    // Bluetooth traffic then held the sound back (frames missing in the loop: clicks, 2026-11-19). Below it now; the
    // NimBLE host runs on core 1 (sdkconfig).
    static const char *const HOSTED_TASKS[] = { "sdio_rx_buf", "sdio_read", "sdio_process_rx", "sdio_write", "rpc_rx", "rpc_tx", "rpc_supp_cb" };
    int lowered = 0;
    for (size_t i = 0; i < sizeof(HOSTED_TASKS) / sizeof(HOSTED_TASKS[0]); i++) {
        TaskHandle_t task = xTaskGetHandle(HOSTED_TASKS[i]);
        if (task) {
            vTaskPrioritySet(task, HOSTED_PRIORITY);
            lowered++;
        }
    }
    ESP_LOGI(TAG, "esp_hosted: %d tasks to priority %d (below the USB audio)", lowered, HOSTED_PRIORITY);
    esp_hosted_coprocessor_fwver_t fw = { 0 };
    bool versioned = esp_hosted_get_coprocessor_fwversion(&fw) == ESP_OK && (fw.major1 || fw.minor1 || fw.patch1);
    if (versioned) ESP_LOGI(TAG, "ESP32-C6 firmware (esp_hosted) %u.%u.%u", (unsigned)fw.major1, (unsigned)fw.minor1, (unsigned)fw.patch1);
    else ESP_LOGI(TAG, "ESP32-C6 firmware without a version (as it came on the board) - its controller runs from its start");
    {   // a new C6 firmware placed into ota_1: sent once, then the board starts again (p4_c6_update.c)
        char running[24] = "";
        if (versioned) snprintf(running, sizeof(running), "%u.%u.%u", (unsigned)fw.major1, (unsigned)fw.minor1, (unsigned)fw.patch1);
        p4_c6_update_if_staged(running);
    }
    // (The C6's firmware as it came on the board, 2026-11-19: esp_hosted without a version (0.0.0), "HCI over SDIO,
    // BLE only" - it does not know these two requests, its controller runs from its start. So a failure here only
    // says so; NimBLE is tried anyway.)
    if (versioned && (esp_hosted_bt_controller_init() != ESP_OK || esp_hosted_bt_controller_enable() != ESP_OK)) {
        ESP_LOGW(TAG, "Bluetooth: the C6 did not take the controller requests (older firmware) - trying NimBLE anyway");
    }
    if (!versioned) vTaskDelay(pdMS_TO_TICKS(3000));   // (its HCI answers a few seconds after the link: before, NimBLE's reset fails again and again)
    if (nimble_port_init() != ESP_OK) {
        ESP_LOGE(TAG, "Bluetooth: NimBLE did not start - Bluetooth off");
        vTaskDelete(NULL);
    }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
    app_link_register();   // GATT server for the app bridge (before the host starts)
    xTaskCreatePinnedToCore(writer_task, "nano_tx", 4096, NULL, 5, NULL, 1);   // (core 1: see REALTIME.md)
    nimble_port_freertos_init(host_task);
    for (int i = 0; i < 100 && !s_synced; i++) vTaskDelay(pdMS_TO_TICKS(100));
    if (!s_synced) ESP_LOGE(TAG, "Bluetooth: NimBLE is not in sync with the C6 after 10 s - Bluetooth does not work");
#ifdef NANO_P4
    // A stored MIDI controller looked for at full radio time until the USB audio runs (at most 20 s), then the slow
    // scan (10 %) again (2026-12-11, from the QC board: the slow window catches only every tenth advert; the audio is
    // not running yet, so the full scan costs it nothing. The QC measured no gain after a reset - the MC8 advertises
    // again only ~15 s after a lost link - it may help at a cold start.)
    if (s_synced) {
        s_boost = true;
        scan_update();
        for (int i = 0; i < 200 && !p4_audio_streaming(); i++) vTaskDelay(pdMS_TO_TICKS(100));
        s_boost = false;
        scan_update();
    }
#endif
    vTaskDelete(NULL);
}

void nano_ble_start(nano_message_cb on_message, nano_link_cb on_link)
{
    s_on_message = on_message;
    s_on_link = on_link;
    s_rx = heap_caps_malloc(MAX_MESSAGE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    s_write_queue = xQueueCreate(32, sizeof(write_job_t));
    s_app_queue = xQueueCreate(32, sizeof(write_job_t));
    s_write_ready = xSemaphoreCreateCounting(64, 0);
    s_write_done = xSemaphoreCreateBinary();
    s_pending_lock = xSemaphoreCreateMutex();
    s_values_lock = xSemaphoreCreateMutex();
    configASSERT(s_rx && s_write_queue && s_app_queue && s_write_ready && s_write_done && s_pending_lock && s_values_lock);
    const esp_timer_create_args_t setup_timer = { .callback = setup_overdue, .name = "nano_setup" };
    ESP_ERROR_CHECK(esp_timer_create(&setup_timer, &s_setup_timer));
    xTaskCreatePinnedToCore(ble_start_task, "ble_start", 4096, NULL, 5, NULL, 1);
}

void nano_ble_allow_nano(bool allowed)
{
    if (allowed == s_nano_allowed) return;
    s_nano_allowed = allowed;
    ESP_LOGI(TAG, "Nano over Bluetooth %s", allowed ? "allowed (no USB cable)" : "off (the Nano is on USB)");
    if (!s_synced) return;
    if (!allowed && s_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    scan_update();
}

bool nano_ble_available(void)
{
    return s_synced;
}
