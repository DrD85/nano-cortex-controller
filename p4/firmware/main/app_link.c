#include "app_link.h"

#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "os/os_mbuf.h"
#include "os/os_mempool.h"
#include "nano_link.h"
#include "phone_midi.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "app_link";

#define NAME "Nano Cortex Controller"
#define MAX_PACKET_DATA 510   // the Nano's packets carry at most 510 bytes after the 2-byte header
// Bluetooth buffers (msys blocks) kept free while sending to the app. Without a reserve a long reply (the preset
// list, 18 KB) took all of them, and the app's next request was dropped for lack of memory ("ble_att_svr_pkt rc=6").
#define TX_RESERVE_BLOCKS 12   // (of the small ones, msys_1: a 512-byte packet takes three)
// The longest wait for buffers before a packet is given up. A sent packet's blocks come back when the C6 reports it
// sent, at the air rate: the longest wait measured was 19 ms with the 13 KB preset list, 29 ms with a 22 KB reply
// (2026-11-27), so a wait of seconds means a real stall - better the "not sent" line soon than the editor's own
// time-out first.
#define WAIT_MS 3000

// The small buffers ("msys_1", 256 bytes): every packet and every short answer is made of them, and NimBLE never takes
// a block of the larger pool ("msys_2") in their place - os_msys_num_free() counts both and said "96 free" while
// msys_1 was empty (2026-11-27). Both looked up once in NimBLE's list of pools: they live as long as NimBLE, which the
// board never stops. (tx_task only, and only while the app is subscribed - NimBLE runs then.)
static struct os_mempool *s_msys1, *s_msys2;

static void find_pools(void)
{
    static bool looked_up;
    if (looked_up) return;
    looked_up = true;
    struct os_mempool_info info;
    for (struct os_mempool *mp = NULL; (mp = os_mempool_info_get_next(mp, &info)) != NULL;) {
        if (!strcmp(info.omi_name, "msys_1")) s_msys1 = mp;
        else if (!strcmp(info.omi_name, "msys_2")) s_msys2 = mp;
    }
    if (!s_msys1) ESP_LOGW(TAG, "Bluetooth buffer pool msys_1 not found - counting all pools");
}

static int msys1_free(void)
{
    return s_msys1 ? s_msys1->mp_num_free : os_msys_num_free();
}

typedef struct {
    uint8_t *data;
    size_t len;
} tx_message_t;

// Incoming connections: the app (it subscribes to C305) and a phone (it subscribes to the MIDI characteristic).
// Until a connection subscribes it is a guest; one that stays a guest is dropped after a while.
#define PEERS 2
#define GUEST_MS 20000
static volatile uint16_t s_peer[PEERS] = { BLE_HS_CONN_HANDLE_NONE, BLE_HS_CONN_HANDLE_NONE };
static int64_t s_peer_since[PEERS];
static esp_timer_handle_t s_guest_timer;
static volatile bool s_phone_allowed;
static bool s_adv_app, s_adv_phone, s_adv_cloud;   // what the running advertisement offers
// Cortex Cloud mode: the app finds a Nano by the service A002 *and* reads its identity from the manufacturer data
// (Cortex Cloud 2.8.3, BluePlusAdapter.startScan) - the board then advertises the Nano's own manufacturer data, so
// the app sees "its" Nano and connects through the board. Both do not fit into one advertisement with Bluetooth
// MIDI for a phone (the looper): while both are wanted the board offers them in turns, TURN_MS each - the phone found
// the board no more while the Cortex Cloud setting was on.
static volatile bool s_cloud;
#define TURN_MS 2000
static struct ble_npl_callout s_turn;   // the change of turn runs in the host task, as the Bluetooth events
static bool s_turn_ready, s_turn_running, s_phone_turn, s_turn_quiet;

static app_write_cb s_on_write;
static app_state_cb s_on_state;
static volatile bool s_enabled;
static volatile uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;   // the app's connection
static volatile bool s_subscribed;
static volatile uint16_t s_mtu = 23;
static uint16_t s_c305_handle;
static QueueHandle_t s_tx_queue;

static int gap_event(struct ble_gap_event *event, void *arg);

// ---- GATT service (as on the Nano) ----

// A long message from the app (Cortex Cloud saving a capture or IR into the Nano's library: SaveCaptureRequest 13
// with the file, tens of KB) comes in packets of up to 512 bytes. They are collected as they are (headers kept) in
// PSRAM, each behind its size, and go on to the Nano together, once the last one is here.
#define LONG_MESSAGE_MAX (2 * 1024 * 1024)
static uint8_t *s_long;
static size_t s_long_len, s_long_cap;
static uint8_t s_long_tail[4];   // the last 4 data bytes so far: the message type once the last packet is in
static size_t s_long_data;

static void long_reset(void)
{
    free(s_long);
    s_long = NULL;
    s_long_len = s_long_cap = s_long_data = 0;
    memset(s_long_tail, 0, sizeof(s_long_tail));
}

static void long_packet(const uint8_t *packet, uint16_t n)
{
    uint8_t flags = packet[1] & 0xC0;
    if (flags & 0x40) long_reset();          // the first packet of a message
    else if (!s_long) return;                // a middle / last packet without its start: ignored
    if (s_long_len + 2 + n > LONG_MESSAGE_MAX) {
        ESP_LOGW(TAG, "Message from the app larger than %d bytes - dropped", LONG_MESSAGE_MAX);
        long_reset();
        return;
    }
    if (s_long_len + 2 + n > s_long_cap) {
        size_t cap = s_long_cap ? s_long_cap * 2 : 64 * 1024;
        while (cap < s_long_len + 2 + n) cap *= 2;
        if (cap > LONG_MESSAGE_MAX) cap = LONG_MESSAGE_MAX;
        uint8_t *grown = heap_caps_realloc(s_long, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!grown) {
            ESP_LOGW(TAG, "No memory for a long message from the app (%u bytes) - dropped", (unsigned)(s_long_len + 2 + n));
            long_reset();
            return;
        }
        s_long = grown;
        s_long_cap = cap;
    }
    s_long[s_long_len] = (uint8_t)n;          // each packet: its size (2 bytes), then the packet as the app sent it
    s_long[s_long_len + 1] = (uint8_t)(n >> 8);
    memcpy(s_long + s_long_len + 2, packet, n);
    s_long_len += 2 + n;
    size_t in_packet = (size_t)(packet[0] | (packet[1] & 0x3F) << 8);   // the data length in the packet's header
    if (in_packet > (size_t)n - 2) in_packet = n - 2;                     // (the app may pad a packet; never past its end)
    for (size_t i = 2; i < 2 + in_packet; i++) {
        memmove(s_long_tail, s_long_tail + 1, 3);
        s_long_tail[3] = packet[i];
    }
    s_long_data += in_packet;
    if (!(flags & 0x80)) return;             // more to come
    uint32_t type = s_long_tail[0] | (s_long_tail[1] << 8) | (s_long_tail[2] << 16) | ((uint32_t)s_long_tail[3] << 24);
    ESP_LOGI(TAG, "App -> Nano: long message type %lu (%u bytes, last packet %u bytes, header %02X %02X)",
             (unsigned long)type, (unsigned)s_long_data, n, packet[0], packet[1]);
    uint8_t *packets = s_long;
    size_t len = s_long_len, data = s_long_data;
    s_long = NULL;                           // handed over to the writer
    long_reset();
    if (data < 4 || type >= APP_LINK_CONTROLLER_TYPE) {
        free(packets);
        return;
    }
    nano_link_send_packets(packets, len, type);
    if (s_on_write) s_on_write(type, NULL, 0);
}

static int chr_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) return 0;
    static uint8_t frame[MAX_PACKET_DATA + 2];   // (the NimBLE host task only)
    uint16_t n = 0;
    if (OS_MBUF_PKTLEN(ctxt->om) > sizeof(frame)) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    if (ble_hs_mbuf_to_flat(ctxt->om, frame, sizeof(frame), &n) != 0) return BLE_ATT_ERR_UNLIKELY;
    if (n < 2) return 0;
    if ((frame[1] & 0xC0) != 0xC0) {             // part of a longer message
        long_packet(frame, n);
        return 0;
    }
    if (n < 6) return 0;
    uint32_t type = frame[n - 4] | (frame[n - 3] << 8) | (frame[n - 2] << 16) | ((uint32_t)frame[n - 1] << 24);
    if (type == 30) return 0;   // preset change acknowledgement: the controller answers the Nano itself
    if (type >= APP_LINK_CONTROLLER_TYPE) {   // for the controller itself: the Nano never sees it
        if (s_on_write) s_on_write(type, frame + 2, n - 6);
        return 0;
    }
    if (type != 99) ESP_LOGD(TAG, "App -> Nano: type %lu (%u bytes)", (unsigned long)type, n);
    nano_link_send_frame(frame, n);
    if (s_on_write) s_on_write(type, frame + 2, n - 6);
    return 0;
}

static const struct ble_gatt_svc_def SERVICES[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(0xA002),
        .characteristics = (struct ble_gatt_chr_def[]){
            // C303 as on the Nano (write without response): Cortex Cloud never writes to it, but counts a device as
            // connected only when it found C303 and C305 (BluePlusDevice.isConnected) - without it the app stays
            // at "connecting" and never asks for the state.
            { .uuid = BLE_UUID16_DECLARE(0xC303), .access_cb = chr_access, .flags = BLE_GATT_CHR_F_WRITE_NO_RSP },
            { .uuid = BLE_UUID16_DECLARE(0xC304), .access_cb = chr_access,
              .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP },
            { .uuid = BLE_UUID16_DECLARE(0xC305), .access_cb = chr_access, .val_handle = &s_c305_handle,
              .flags = BLE_GATT_CHR_F_NOTIFY },
            { 0 },
        },
    },
    { 0 },
};

void app_link_register(void)
{
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set(NAME);
    ESP_ERROR_CHECK(ble_gatts_count_cfg(SERVICES));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(SERVICES));
    phone_midi_register();   // Bluetooth MIDI for a phone, in the same GATT server
}

// ---- advertising ----

static int peer_slot(uint16_t conn)
{
    for (int i = 0; i < PEERS; i++) if (s_peer[i] == conn) return i;
    return -1;
}

// One advertisement for both: the Nano's service for the app (only while the Nano is connected) and Bluetooth MIDI
// for a phone, each as long as nobody has taken it. The name is in the scan response (it does not fit next to the
// MIDI service's long UUID).
static void advertise(void);

static void turn_event(struct ble_npl_event *ev)
{
    (void)ev;
    s_turn_running = false;
    s_phone_turn = !s_phone_turn;
    s_turn_quiet = true;   // (not logged every two seconds)
    advertise();
    s_turn_quiet = false;
}

static void advertise(void)
{
    if (!nano_link_bluetooth_ready()) return;   // (Bluetooth not up yet, or not at all: nothing to advertise with)
    bool app = s_enabled && s_conn == BLE_HS_CONN_HANDLE_NONE;
    bool phone = s_phone_allowed && phone_midi_conn() == BLE_HS_CONN_HANDLE_NONE;
    if (peer_slot(BLE_HS_CONN_HANDLE_NONE) < 0) app = phone = false;   // no room for another connection
    static uint8_t mfg[27];
    size_t mfg_len = s_cloud && app ? nano_link_nano_mfg(mfg, sizeof(mfg)) : 0;
    bool cloud = mfg_len > 0;
    // Cortex Cloud and the phone both wanted: in turns (the phone's turn without the manufacturer data)
    bool turns = cloud && phone;
    if (turns) {
        if (!s_turn_ready) {
            ble_npl_callout_init(&s_turn, nimble_port_get_dflt_eventq(), turn_event, NULL);
            s_turn_ready = true;
        }
        if (!s_turn_running) {
            ble_npl_callout_reset(&s_turn, ble_npl_time_ms_to_ticks32(TURN_MS));
            s_turn_running = true;
        }
        if (s_phone_turn) cloud = false;
        else phone = false;
    } else {
        if (s_turn_running) ble_npl_callout_stop(&s_turn);
        s_turn_running = false;
        s_phone_turn = false;
        if (cloud) phone = false;
    }
    if (ble_gap_adv_active()) {
        if (app == s_adv_app && phone == s_adv_phone && cloud == s_adv_cloud) return;
        ble_gap_adv_stop();
    }
    if (!app && !phone) return;
    struct ble_hs_adv_fields fields = { 0 }, rsp = { 0 };
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    static const ble_uuid16_t service = BLE_UUID16_INIT(0xA002);
    if (app) {
        fields.uuids16 = &service;
        fields.num_uuids16 = 1;
        fields.uuids16_is_complete = 1;
    }
    if (cloud) {
        fields.mfg_data = mfg;
        fields.mfg_data_len = (uint8_t)mfg_len;
    }
    if (phone) {
        fields.uuids128 = &PHONE_MIDI_SERVICE_UUID;
        fields.num_uuids128 = 1;
        fields.uuids128_is_complete = 1;
    }
    rsp.name = (const uint8_t *)NAME;
    rsp.name_len = strlen(NAME);
    rsp.name_is_complete = 1;
    int rc = ble_gap_adv_set_fields(&fields);
    if (rc == 0) rc = ble_gap_adv_rsp_set_fields(&rsp);
    if (rc != 0) {
        ESP_LOGE(TAG, "Advertising data not set: %d", rc);
        return;
    }
    struct ble_gap_adv_params params = { 0 };
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = 0x00A0;   // 100 ms
    params.itvl_max = 0x00F0;   // 150 ms
    rc = ble_gap_adv_start(nano_link_own_addr_type(), NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0) {
        ESP_LOGE(TAG, "Advertising not started: %d", rc);
        return;
    }
    s_adv_app = app;
    s_adv_phone = phone;
    s_adv_cloud = cloud;
    if (s_turn_quiet) return;
    ESP_LOGI(TAG, "Offered as \"%s\" to%s%s%s%s", NAME, app ? " the app" : "", app && phone ? " and" : "", phone ? " a phone (MIDI)" : "",
             turns ? " (Cortex Cloud and the phone in turns)" : cloud ? " (Cortex Cloud)" : "");
}

// A connection that never said what it is (no subscription) gives its place back.
static void guest_check(void *arg)
{
    for (int i = 0; i < PEERS; i++) {
        uint16_t conn = s_peer[i];
        if (conn == BLE_HS_CONN_HANDLE_NONE || conn == s_conn || conn == phone_midi_conn()) continue;
        int64_t since_us = esp_timer_get_time() - s_peer_since[i];
        if (since_us < (GUEST_MS - 1000) * 1000LL) continue;
        // (MTU 23: the guest never even exchanged the MTU; 517 only says it did - the board's own preferred MTU)
        ESP_LOGI(TAG, "Connection %u did not subscribe in %lld s (MTU %u) - dropped", conn, since_us / 1000000, ble_att_mtu(conn));
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
}

static int gap_event(struct ble_gap_event *event, void *arg)
{
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT: {
        if (event->connect.status != 0) {
            advertise();
            return 0;
        }
        uint16_t conn = event->connect.conn_handle;
        int slot = peer_slot(BLE_HS_CONN_HANDLE_NONE);
        if (slot < 0) {
            ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
            return 0;
        }
        s_peer[slot] = conn;
        s_peer_since[slot] = esp_timer_get_time();
        // Who it is, to match a guest against the editor's log (2026-11-27). Without bonding a Mac or phone changes
        // its private address now and then, so it only tells the connections of one session apart.
        struct ble_gap_conn_desc d;
        if (ble_gap_conn_find(conn, &d) == 0) {
            const uint8_t *a = d.peer_id_addr.val;
            ESP_LOGI(TAG, "Connection %u came in from %02X:%02X:%02X:%02X:%02X:%02X (address type %u)", conn, a[5], a[4], a[3],
                     a[2], a[1], a[0], d.peer_id_addr.type);
        } else {
            ESP_LOGI(TAG, "Connection %u came in", conn);
        }
        // A shorter connection interval (Apple's limits: min >= 15 ms, max >= min + 15 ms, timeout 2-6 s): long
        // replies such as the preset list reach the app sooner. The other side may keep its own choice; a phone
        // gets an even shorter one once it listens to MIDI (phone_midi).
        struct ble_gap_upd_params params = { .itvl_min = 0x000C, .itvl_max = 0x0018, .latency = 0,
                                             .supervision_timeout = 0x01F4, .min_ce_len = 0, .max_ce_len = 0 };
        int rc = ble_gap_update_params(conn, &params);
        if (rc != 0) ESP_LOGW(TAG, "Connection interval request not sent (%d)", rc);
        esp_timer_stop(s_guest_timer);
        esp_timer_start_once(s_guest_timer, GUEST_MS * 1000LL);
        advertise();   // for the other one, if its place is free
        return 0;
    }
    case BLE_GAP_EVENT_DISCONNECT: {
        uint16_t conn = event->disconnect.conn.conn_handle;
        int slot = peer_slot(conn);
        if (slot >= 0) s_peer[slot] = BLE_HS_CONN_HANDLE_NONE;
        if (conn == s_conn) {
            ESP_LOGI(TAG, "App disconnected (reason 0x%X)", event->disconnect.reason);
            s_conn = BLE_HS_CONN_HANDLE_NONE;
            s_subscribed = false;
            long_reset();   // a long message cut off by the disconnect
            if (s_on_state) s_on_state(false);
        }
        phone_midi_disconnected(conn);
        advertise();
        return 0;
    }
    case BLE_GAP_EVENT_SUBSCRIBE: {
        uint16_t conn = event->subscribe.conn_handle;
        if (event->subscribe.attr_handle == s_c305_handle) {
            if (event->subscribe.cur_notify && s_conn != conn) {   // this connection is the app
                if (!s_enabled || s_conn != BLE_HS_CONN_HANDLE_NONE) {
                    ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
                    return 0;
                }
                s_conn = conn;
                s_mtu = ble_att_mtu(conn);
                s_subscribed = false;
            }
            if (conn != s_conn) return 0;
            bool was = s_subscribed;
            s_subscribed = event->subscribe.cur_notify;
            ESP_LOGI(TAG, "App notifications %s (MTU %u)", s_subscribed ? "on" : "off", s_mtu);
            if (s_subscribed != was && s_on_state) s_on_state(s_subscribed);
            advertise();
        } else if (phone_midi_subscribe(conn, event->subscribe.attr_handle, event->subscribe.cur_notify)) {
            advertise();
        }
        return 0;
    }
    case BLE_GAP_EVENT_MTU:
        if (event->mtu.conn_handle == s_conn) s_mtu = event->mtu.value;
        return 0;
    case BLE_GAP_EVENT_CONN_UPDATE: {
        struct ble_gap_conn_desc desc;
        uint16_t conn = event->conn_update.conn_handle;
        if (conn == s_conn && event->conn_update.status == 0 && ble_gap_conn_find(conn, &desc) == 0) {
            ESP_LOGI(TAG, "App connection interval %.2f ms", desc.conn_itvl * 1.25f);
        }
        phone_midi_conn_updated(conn, event->conn_update.status);
        return 0;
    }
    case BLE_GAP_EVENT_ADV_COMPLETE:
        advertise();
        return 0;
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) ble_store_util_delete_peer(&desc.peer_id_addr);
        return BLE_GAP_REPEAT_PAIRING_RETRY;
    }
    default:
        return 0;
    }
}

// ---- messages to the app ----

// Packets as the Nano sends them: [length low] [0x40 first | 0x80 last | length high] data.
static void tx_task(void *arg)
{
    tx_message_t m;
    uint8_t packet[MAX_PACKET_DATA + 2];
    for (;;) {
        xQueueReceive(s_tx_queue, &m, portMAX_DELAY);
        find_pools();
        int64_t started_us = esp_timer_get_time(), longest_wait_ms = 0;   // (for the log line of a long message)
        size_t max = s_mtu > 10 ? s_mtu - 7 : 16;
        if (max > MAX_PACKET_DATA) max = MAX_PACKET_DATA;
        for (size_t off = 0; off < m.len && s_subscribed;) {
            size_t chunk = m.len - off < max ? m.len - off : max;
            packet[0] = (uint8_t)chunk;
            packet[1] = (uint8_t)((off == 0 ? 0x40 : 0) | (off + chunk >= m.len ? 0x80 : 0) | ((chunk >> 8) & 0x3F));
            memcpy(packet + 2, m.data + off, chunk);
            // Wait until the host has sent enough of the earlier packets. A packet left out breaks the whole message
            // (the editor waits for the rest and connects again), so wait as long as the app is there, up to WAIT_MS.
            int64_t wait_from = esp_timer_get_time();
            while (msys1_free() < TX_RESERVE_BLOCKS && s_subscribed && esp_timer_get_time() - wait_from < WAIT_MS * 1000LL) {
                vTaskDelay(pdMS_TO_TICKS(5));
            }
            int rc;
            do {   // the host may still be out of buffers for a moment
                struct os_mbuf *om = ble_hs_mbuf_from_flat(packet, (uint16_t)(chunk + 2));
                rc = om ? ble_gatts_notify_custom(s_conn, s_c305_handle, om) : BLE_HS_ENOMEM;
                if (rc == BLE_HS_ENOMEM) vTaskDelay(pdMS_TO_TICKS(5));
            } while (rc == BLE_HS_ENOMEM && s_subscribed && esp_timer_get_time() - wait_from < WAIT_MS * 1000LL);
            int64_t waited_ms = (esp_timer_get_time() - wait_from) / 1000;
            if (waited_ms > longest_wait_ms) longest_wait_ms = waited_ms;
            if (rc != 0) {
                ESP_LOGW(TAG, "Packet to the app not sent (%d) after %lld ms, %d of %d small Bluetooth buffers free, %u of %u bytes sent",
                         rc, waited_ms, msys1_free(), s_msys1 ? s_msys1->mp_num_blocks : 0, (unsigned)off, (unsigned)m.len);
                break;
            }
            off += chunk;
        }
        // (how long a long reply takes to go on to the app - beside the Nano link's "Long message from the Nano"; and
        // the fewest free blocks each pool has had since the start, to size CONFIG_BT_NIMBLE_MSYS_1/2_BLOCK_COUNT by)
        if (m.len >= 4096) ESP_LOGI(TAG, "Long message to the app: %u bytes in %lld ms (longest wait for buffers %lld ms; fewest free "
                                    "buffers so far: %d of %d small, %d of %d large)", (unsigned)m.len,
                                    (esp_timer_get_time() - started_us) / 1000, longest_wait_ms,
                                    s_msys1 ? s_msys1->mp_min_free : -1, s_msys1 ? s_msys1->mp_num_blocks : 0,
                                    s_msys2 ? s_msys2->mp_min_free : -1, s_msys2 ? s_msys2->mp_num_blocks : 0);
        free(m.data);
    }
}

void app_link_send_message(const uint8_t *message, size_t len)
{
    if (!s_subscribed || s_conn == BLE_HS_CONN_HANDLE_NONE || !len) return;
    tx_message_t m = { .data = malloc(len), .len = len };
    if (!m.data) {
        ESP_LOGW(TAG, "No memory for a message to the app (%u bytes) - dropped", (unsigned)len);
        return;
    }
    uint32_t type = len >= 4 ? message[len - 4] | (message[len - 3] << 8) | (message[len - 2] << 16) | ((uint32_t)message[len - 1] << 24) : 0;
    if (type != 128 && type != 138) ESP_LOGD(TAG, "Nano -> app: type %lu (%u bytes)", (unsigned long)type, (unsigned)len);
    memcpy(m.data, message, len);
    if (xQueueSend(s_tx_queue, &m, 0) != pdTRUE) {
        free(m.data);
        ESP_LOGW(TAG, "Queue to the app full - message dropped");
    }
}

void app_link_send(uint32_t type, const uint8_t *payload, size_t len)
{
    uint8_t message[300];
    if (len + 4 > sizeof(message)) return;
    memcpy(message, payload, len);
    for (int i = 0; i < 4; i++) message[len + i] = (uint8_t)(type >> (8 * i));
    app_link_send_message(message, len + 4);
}

// ---- control ----

void app_link_start(app_write_cb on_write, app_state_cb on_state)
{
    s_on_write = on_write;
    s_on_state = on_state;
    s_tx_queue = xQueueCreate(24, sizeof(tx_message_t));
    configASSERT(s_tx_queue);
    xTaskCreatePinnedToCore(tx_task, "app_tx", 3072, NULL, 5, NULL, 1);   // (core 1: see REALTIME.md)
    nano_link_set_forward(app_link_send_message);
    const esp_timer_create_args_t timer = { .callback = guest_check, .name = "guest" };
    ESP_ERROR_CHECK(esp_timer_create(&timer, &s_guest_timer));
}

void app_link_enable(bool enabled)
{
    s_enabled = enabled;
    if (!enabled && s_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    advertise();
}

void app_link_refresh(void)
{
    advertise();
}

void app_link_allow_phone(bool allowed)
{
    s_phone_allowed = allowed;
    advertise();
}

void app_link_set_cloud(bool on)
{
    s_cloud = on;
    // Only while something is offered (the host is running then); at the start only the flag is set - the
    // advertisement takes it when the Nano is connected (app_link_enable) or the phone is allowed.
    if (s_enabled || s_phone_allowed) advertise();
}

bool app_link_connected(void)
{
    return s_conn != BLE_HS_CONN_HANDLE_NONE && s_subscribed;
}
