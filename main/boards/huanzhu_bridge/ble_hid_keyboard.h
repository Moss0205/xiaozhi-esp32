// BLE HID 键盘 + 鼠标（幻珠 → 电脑，走蓝牙，不碰 USB 口）
//
// 为什么用 BLE 而不是 USB HID：幻珠只有一个 USB 口（GPIO19/20）。
// 小智 IDF 固件用它做 USB-Serial-JTAG，这是我们能抓日志、能免按键烧录的前提。
// 一旦 TinyUSB 抢占成 HID 设备，那个接口就没了 —— WorkBuddy 那版 Arduino 固件
// 现在就把幻珠锁在这个状态（枚举成 303A:1001 HID Keyboard，零 COM 口）。
// BLE 走另一条射频通道，USB 保持 Serial/JTAG，日志和烧录都不受影响。
//
// 依赖（IDF v6.1，已逐个核实）：
//   components/esp_hid/src/nimble_hidd.c   ← 整份被 #if CONFIG_BT_NIMBLE_HID_SERVICE 包住
//   components/bt/host/nimble/Kconfig.in   ← BT_NIMBLE_HID_SERVICE 默认 n，必须显式开
//   启动序列按 examples/bluetooth/nimble/bleprph/main.c：
//     nimble_port_init() -> 配 ble_hs_cfg -> nimble_port_freertos_init(host_task)
//     host_task 里 nimble_port_run()
//   v6.1 不再需要 esp_nimble_hci_and_controller_init()（5.x 写法，别照抄老例子）。
#pragma once

#include <stdint.h>

// 启动 NimBLE + HID Device + 广播。幂等：已启动则直接返回 true。
// 内部会创建 NimBLE host 任务、esp_hid 的事件环任务（各约 4KB 栈）。
// 只在进入钓鱼模式时调用；退出时**故意不调 ble_hid_stop()**，
// 避开 NimBLE deinit/reinit 与重配对丢绑定那类翻车（详见 fishing_mode.cc 注释）。
bool ble_hid_start();

// 关闭并释放。会先断开与主机的连接。
void ble_hid_stop();

// 主机（电脑）是否已连上。未连接时按键发不出去。
bool ble_hid_connected();

// 发一个按键：down=true 按下，false 松开。keycode 是 HID Usage ID
// （空格 = 0x2C，见 KEY_SPACE 定义）。
bool ble_hid_send_key(uint8_t keycode, bool down);

// 按下保持 hold_ms 再松开，模拟一次真实敲击。
// 注意：本函数内部会 vTaskDelay，只能在普通任务里调用，不能在 ISR 里。
bool ble_hid_tap_key(uint8_t keycode, uint16_t hold_ms);

// ---------------------------------------------------------------------------
// 鼠标（Report ID 2）—— 钓鱼这类"左键抛竿/左键收杆"的玩法用它
// ---------------------------------------------------------------------------
// 主机已连、且协议模式是 REPORT 时返回 true。BOOT 模式下鼠标集合不可用
// （没有 boot 变体，硬发会触发 nimble_hidd.c 的 assert）。
bool ble_hid_mouse_ready();

// 按一下鼠标键：button_mask 用 BLE_HID_MOUSE_LEFT/RIGHT/MIDDLE，
// 内部 = 报告(buttons=mask, 位移全 0) → 等 hold_ms → 报告(buttons=0)。
// 位移恒为 0：光标在哪儿就点哪儿，不会把光标推跑。
bool ble_hid_mouse_click(uint8_t button_mask, uint16_t hold_ms);

#define BLE_HID_KEY_SPACE  0x2C
#define BLE_HID_MOUSE_LEFT   0x01
#define BLE_HID_MOUSE_RIGHT  0x02
#define BLE_HID_MOUSE_MIDDLE 0x04
