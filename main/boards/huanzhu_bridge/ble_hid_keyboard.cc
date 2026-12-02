#include "ble_hid_keyboard.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"

#include "esp_hidd.h"
#include "esp_hid_common.h"

#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_gap.h"
#include "host/ble_hs_adv.h"
#include "host/ble_sm.h"
#include "services/gap/ble_svc_gap.h"
#define TAG "ble_hid"

// ---------------------------------------------------------------------------
// HID Report Map
//
// 两份键盘集合，缺一不可：
//   集合1 带 Report ID(1)  → report 协议模式（Windows HOGP 走这条）
//   集合2 不带 Report ID   → boot 协议模式
// 为什么两份都要：nimble_hidd.c 的 nimble_hidd_dev_input_set() 里是
//   p_rpt = find_report(id, INPUT, &dev->protocol);  assert(p_rpt != NULL);
// 主机若把 Protocol Mode 特征写成 BOOT(0)，而我们只声明了 report 模式的报告，
// find_report 返回 NULL → assert 直接 abort。两份都声明就没有这条崩溃路径。
//
// 外加一份鼠标集合（Report ID = 2），给"左键抛竿/左键收杆"的玩法用。
// 报告总数 = ID1 输入 + ID1 输出 + boot 键盘输入 + ID2 鼠标输入 = 4，
// config.json 里 CONFIG_BT_NIMBLE_SVC_HID_MAX_RPTS 给 6 留余量。
// ---------------------------------------------------------------------------
static const uint8_t kReportMap[] = {
    // ---- 集合1：report 协议，Report ID = 1 ----
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x01,        //   Report ID (1)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,        //   Usage Minimum (LeftControl)
    0x29, 0xE7,        //   Usage Maximum (RightGUI)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data,Var,Abs) : 修饰键位图
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x03,        //   Input (Const)        : 保留字节
    0x95, 0x05,        //   Report Count (5)
    0x75, 0x01,        //   Report Size (1)
    0x05, 0x08,        //   Usage Page (LED)
    0x19, 0x01,        //   Usage Minimum (Num Lock)
    0x29, 0x05,        //   Usage Maximum (Kana Lock)
    0x91, 0x02,        //   Output (Data,Var,Abs): LED 报告
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x03,        //   Report Size (3)
    0x91, 0x03,        //   Output (Const)       : LED 填充
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0xFF,        //   Logical Maximum (255)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,        //   Usage Minimum (0)
    0x29, 0xFF,        //   Usage Maximum (255)
    0x81, 0x00,        //   Input (Data,Array)   : 6 个按键码
    0xC0,              // End Collection

    // ---- 集合2：boot 协议，无 Report ID（同样的 8 字节布局）----
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x06,        // Usage (Keyboard)
    0xA1, 0x01,        // Collection (Application)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0xE0,        //   Usage Minimum (LeftControl)
    0x29, 0xE7,        //   Usage Maximum (RightGUI)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0x01,        //   Logical Maximum (1)
    0x75, 0x01,        //   Report Size (1)
    0x95, 0x08,        //   Report Count (8)
    0x81, 0x02,        //   Input (Data,Var,Abs)
    0x95, 0x01,        //   Report Count (1)
    0x75, 0x08,        //   Report Size (8)
    0x81, 0x03,        //   Input (Const)
    0x95, 0x06,        //   Report Count (6)
    0x75, 0x08,        //   Report Size (8)
    0x15, 0x00,        //   Logical Minimum (0)
    0x25, 0xFF,        //   Logical Maximum (255)
    0x05, 0x07,        //   Usage Page (Keyboard/Keypad)
    0x19, 0x00,        //   Usage Minimum (0)
    0x29, 0xFF,        //   Usage Maximum (255)
    0x81, 0x00,        //   Input (Data,Array)
    0xC0,              // End Collection

    // ---- 集合3：鼠标（Report ID = 2）----
    // 为什么要鼠标：钓鱼这类"左键抛竿、左键收杆"的玩法，键盘按键根本按不到 ——
    // WoW 收杆是对浮标做一次左键交互。这里只声明按键位 + 相对位移三轴，
    // 点击时位移发 0（不动光标，光标停在哪儿就点哪儿），只翻转按键位。
    // 注意：这个集合没有 boot 变体，所以 BOOT 协议模式下不能发（见 ble_hid_mouse_click）。 
    0x05, 0x01,        // Usage Page (Generic Desktop)
    0x09, 0x02,        // Usage (Mouse)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x02,        //   Report ID (2)
    0x09, 0x01,        //   Usage (Pointer)
    0xA1, 0x00,        //   Collection (Physical)
    0x05, 0x09,        //     Usage Page (Button)
    0x19, 0x01,        //     Usage Minimum (Button 1)
    0x29, 0x03,        //     Usage Maximum (Button 3)
    0x15, 0x00,        //     Logical Minimum (0)
    0x25, 0x01,        //     Logical Maximum (1)
    0x95, 0x03,        //     Report Count (3)
    0x75, 0x01,        //     Report Size (1)
    0x81, 0x02,        //     Input (Data,Var,Abs)  : 左/右/中三键
    0x95, 0x01,        //     Report Count (1)
    0x75, 0x05,        //     Report Size (5)
    0x81, 0x03,        //     Input (Const,Var,Abs) : 5 位填充
    0x05, 0x01,        //     Usage Page (Generic Desktop)
    0x09, 0x30,        //     Usage (X)
    0x09, 0x31,        //     Usage (Y)
    0x09, 0x38,        //     Usage (Wheel)
    0x15, 0x81,        //     Logical Minimum (-127)
    0x25, 0x7F,        //     Logical Maximum (127)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x03,        //     Report Count (3)
    0x81, 0x06,        //     Input (Data,Var,Rel) : X/Y/滚轮相对位移
    0xC0,              //   End Collection
    0xC0,              // End Collection
};

// 键盘输入报告固定 8 字节：修饰键 / 保留 / 6 个 keycode
struct KbdReport {
    uint8_t modifiers;
    uint8_t reserved;
    uint8_t keys[6];
};

// 鼠标输入报告固定 4 字节：按键位 / X / Y / 滚轮
struct MouseReport {
    uint8_t buttons;
    int8_t  x;
    int8_t  y;
    int8_t  wheel;
};

#define HID_REPORT_ID_KBD   1
#define HID_REPORT_ID_MOUSE 2

static esp_hidd_dev_t* s_dev = nullptr;
static bool s_running = false;
static volatile bool s_connected = false;
static volatile uint8_t s_protocol_mode = ESP_HID_PROTOCOL_MODE_REPORT;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static bool s_adv_active = false;

// 广播名：Windows 蓝牙设置里看到的就是这个
#define BLE_HID_DEVICE_NAME "HuanZhu Fishing"

// ---------------------------------------------------------------------------
// 广播
// ---------------------------------------------------------------------------
static int start_advertising() {
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));

    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    // HID 设备必须带 appearance，否则部分主机不把它当键盘
    fields.appearance = ESP_HID_APPEARANCE_KEYBOARD;
    fields.appearance_is_present = 1;
    fields.tx_pwr_lvl_is_present = 1;
    fields.tx_pwr_lvl = BLE_HS_ADV_TX_PWR_LVL_AUTO;

    const uint8_t* name = (const uint8_t*)BLE_HID_DEVICE_NAME;
    fields.name = (uint8_t*)name;
    fields.name_len = (uint8_t)strlen((const char*)name);
    fields.name_is_complete = 1;

    // 广播里不放服务 UUID：BLE_SVC_HID_UUID16 来自 services/hid/ble_svc_hid.h，
    // 该头对 main 组件是否可达我没能在本机证实，而 Windows 识别键盘靠的是
    // appearance=0x03C1（上面已给），HID Service 由 esp_hid 注册进 GATT、主机自行发现。
    // 少一个 include 就少一个编译地雷。

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_fields rc=%d", rc);
        return rc;
    }

    struct ble_gap_adv_params adv;
    memset(&adv, 0, sizeof(adv));
    adv.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv.itvl_min = BLE_GAP_ADV_FAST_INTERVAL1_MIN;
    adv.itvl_max = BLE_GAP_ADV_FAST_INTERVAL1_MAX;

    rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, nullptr, BLE_HS_FOREVER, &adv, nullptr, nullptr);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_start rc=%d", rc);
        return rc;
    }
    s_adv_active = true;
    ESP_LOGI(TAG, "advertising as \"%s\", discoverable now", BLE_HID_DEVICE_NAME);
    return 0;
}

// ---------------------------------------------------------------------------
// HID Device 事件：esp_hid 用它自己的事件环投递
// ---------------------------------------------------------------------------
// IDF 6.1 的 esp_event_handler_t 是 4 个参数（无 size）；kit 原来的
// 5 参数签名（带 size_t size）在 v6.1 下编译不过，且函数体里根本没用 size。
static void hidd_event_cb(void* arg, esp_event_base_t base, int32_t id, void* data) {
    esp_hidd_event_data_t* ev = (esp_hidd_event_data_t*)data;
    switch (id) {
        case ESP_HIDD_START_EVENT:
            ESP_LOGI(TAG, "HID device stack started");
            break;
        case ESP_HIDD_CONNECT_EVENT:
            s_connected = true;
            ESP_LOGI(TAG, "host connected");
            break;
        case ESP_HIDD_DISCONNECT_EVENT:
            s_connected = false;
            s_protocol_mode = ESP_HID_PROTOCOL_MODE_REPORT;
            ESP_LOGW(TAG, "host disconnected (reason=%d), advertising again", ev ? ev->disconnect.reason : 0);
            // 断开后重新可发现，否则电脑下次连不上
            if (s_running) {
                start_advertising();
            }
            break;
        case ESP_HIDD_PROTOCOL_MODE_EVENT:
            if (ev) {
                s_protocol_mode = ev->protocol_mode.protocol_mode;
                ESP_LOGI(TAG, "protocol mode -> %s",
                         s_protocol_mode == ESP_HID_PROTOCOL_MODE_BOOT ? "BOOT" : "REPORT");
            }
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// GAP 事件（esp_hid 自己注册了一个 listener，这里再加一个，互不冲突）
// ---------------------------------------------------------------------------
static int gap_event_cb(struct ble_gap_event* event, void* arg) {
    switch (event->type) {
        case BLE_GAP_EVENT_CONNECT:
            if (event->connect.status == 0) {
                s_conn_handle = event->connect.conn_handle;
                s_adv_active = false;
                // HOGP 要求加密。主动发起配对，Windows 会弹配对框。
                // 失败不致命：主机会自己触发配对，所以只记日志。
                int rc = ble_gap_security_initiate(s_conn_handle);
                if (rc != 0) {
                    ESP_LOGW(TAG, "ble_gap_security_initiate rc=%d", rc);
                }
            } else {
                // 连接失败：重新广播
                if (s_running) {
                    start_advertising();
                }
            }
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            if (s_running) {
                start_advertising();
            }
            break;
        case BLE_GAP_EVENT_ADV_COMPLETE:
            s_adv_active = false;
            break;
        default:
            break;
    }
    return 0;
}

static struct ble_gap_event_listener s_gap_listener;

// ---------------------------------------------------------------------------
// NimBLE host 任务
// ---------------------------------------------------------------------------
static void host_task(void* param) {
    nimble_port_run();               // 返回时说明 nimble_port_stop() 被调用
    nimble_port_freertos_deinit();
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------
bool ble_hid_start() {
    if (s_running) {
        return true;
    }

    int rc = nimble_port_init();
    if (rc != 0) {
        ESP_LOGE(TAG, "nimble_port_init rc=%d", rc);
        return false;
    }

    // 安全参数：绑定 + LE Secure Connections + NO_IO（键盘没屏幕没按键，走 Just Works）
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    esp_hid_device_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.vendor_id = 0x303A;              // Espressif VID
    cfg.product_id = 0x1001;
    cfg.version = 0x0100;
    cfg.device_name = BLE_HID_DEVICE_NAME;
    cfg.manufacturer_name = "HuanZhu";
    cfg.serial_number = "000001";

    esp_hid_raw_report_map_t map;
    map.data = kReportMap;
    map.len = sizeof(kReportMap);
    cfg.report_maps = &map;
    cfg.report_maps_len = 1;

    rc = esp_hidd_dev_init(&cfg, ESP_HID_TRANSPORT_BLE, hidd_event_cb, &s_dev);
    if (rc != ESP_OK) {
        ESP_LOGE(TAG, "esp_hidd_dev_init rc=%d —— 检查 CONFIG_BT_NIMBLE_HID_SERVICE 是否 =y", rc);
        nimble_port_deinit();
        return false;
    }

    rc = ble_gap_event_listener_register(&s_gap_listener, gap_event_cb, nullptr);
    if (rc != 0) {
        ESP_LOGW(TAG, "gap listener rc=%d（连接事件可能收不到）", rc);
    }

    ble_svc_gap_device_name_set(BLE_HID_DEVICE_NAME);

    nimble_port_freertos_init(host_task);

    s_running = true;
    // host 同步完成后 esp_hid 会投递 START_EVENT；给它一点时间再起广播
    vTaskDelay(pdMS_TO_TICKS(300));
    start_advertising();
    ESP_LOGI(TAG, "BLE HID keyboard up. Pair \"%s\" in Windows Bluetooth settings.", BLE_HID_DEVICE_NAME);
    return true;
}

void ble_hid_stop() {
    if (!s_running) {
        return;
    }
    s_running = false;
    s_connected = false;

    ble_gap_adv_stop();
    s_adv_active = false;

    ble_gap_event_listener_unregister(&s_gap_listener);

    if (s_dev) {
        esp_hidd_dev_deinit(s_dev);
        s_dev = nullptr;
    }

    // 顺序固定：先让 nimble_port_run() 退出，再释放端口
    if (nimble_port_stop() == 0) {
        nimble_port_deinit();
    }
    ESP_LOGI(TAG, "BLE HID keyboard stopped");
}

bool ble_hid_connected() {
    return s_connected && s_dev != nullptr;
}

bool ble_hid_send_key(uint8_t keycode, bool down) {
    if (s_dev == nullptr || !s_connected) {
        return false;
    }

    KbdReport rpt;
    memset(&rpt, 0, sizeof(rpt));
    if (down) {
        rpt.keys[0] = keycode;
    }

    // report id 随协议模式走：BOOT 用 0（无 Report ID 的集合），REPORT 用 1
    uint8_t report_id = (s_protocol_mode == ESP_HID_PROTOCOL_MODE_BOOT) ? 0 : HID_REPORT_ID_KBD;

    esp_err_t err = esp_hidd_dev_input_set(s_dev, 0, report_id, (uint8_t*)&rpt, sizeof(rpt));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "input_set rc=%d (mode=%d)", err, (int)s_protocol_mode);
        return false;
    }
    return true;
}

bool ble_hid_tap_key(uint8_t keycode, uint16_t hold_ms) {
    if (!ble_hid_send_key(keycode, true)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(hold_ms > 0 ? hold_ms : 50));
    return ble_hid_send_key(keycode, false);
}

// ---------------------------------------------------------------------------
// 鼠标
// ---------------------------------------------------------------------------
bool ble_hid_mouse_ready() {
    if (s_dev == nullptr || !s_connected) {
        return false;
    }
    // 鼠标集合没有 boot 变体。主机若把协议切到 BOOT，find_report(ID2, INPUT, BOOT)
    // 会返回 NULL → nimble_hidd.c 里 assert 直接 abort。所以这里硬挡一道。
    if (s_protocol_mode != ESP_HID_PROTOCOL_MODE_REPORT) {
        ESP_LOGW(TAG, "protocol mode = BOOT, 鼠标报告发不出去（让主机切回 REPORT）");
        return false;
    }
    return true;
}

static bool mouse_report(uint8_t buttons) {
    MouseReport rpt;
    memset(&rpt, 0, sizeof(rpt));
    rpt.buttons = buttons;   // x/y/wheel 全 0：不动光标，点哪儿算哪儿
    esp_err_t err = esp_hidd_dev_input_set(s_dev, 0, HID_REPORT_ID_MOUSE,
                                           (uint8_t*)&rpt, sizeof(rpt));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mouse input_set rc=%d", err);
        return false;
    }
    return true;
}

bool ble_hid_mouse_click(uint8_t button_mask, uint16_t hold_ms) {
    if (!ble_hid_mouse_ready()) {
        return false;
    }
    if (!mouse_report(button_mask)) {
        return false;
    }
    vTaskDelay(pdMS_TO_TICKS(hold_ms > 0 ? hold_ms : 40));
    return mouse_report(0);   // 一定要发松开，否则主机的键位会卡在按下状态
}
