#include "fishing_mode.h"
#include "human_delay.h"

#include "fishing_detector.h"
#include "ble_hid_keyboard.h"

#include "bridge_hal.h"
#include "bridge_config.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstring>
#include <cstdio>
#include <cmath>

#define TAG "fishing_mode"

namespace fishing {

// ---------------------------------------------------------------------------
// 状态
// ---------------------------------------------------------------------------
static Mode s_mode = Mode::kOff;
static FishingDetector s_det;
static HumanDelayConfig s_delay_cfg;
static int s_hits = 0;
static int16_t s_pcm[256];
static bool s_detector_ready = false;

// 触发后锁存：延迟等待期间不再读检测（避免等待期间又命中一次重复排队）
static bool s_waiting_reel = false;

// ---------------------------------------------------------------------------
// 配置（来自 bridge_config.h 的 BRIDGE_REEL_* 宏；都有默认值）
// ---------------------------------------------------------------------------
static void LoadConfig() {
    FishingDetectorConfig d;
    d.sample_rate_hz = (float)AUDIO_INPUT_SAMPLE_RATE;   // 幻珠麦是 ADC 16k（bridge_config.h）
    d.block_samples = 256;
    d.target_hz = (float)BRIDGE_REEL_TARGET_HZ;
    d.tone_floor = 0.0008f;
    d.k_tone = 3.5f;
    d.k_rms = 2.2f;
    d.hold_blocks = 2;
    d.cooldown_ms = BRIDGE_REEL_COOLDOWN_MS;
    d.scan_bands_hz = 0;
    s_det.Configure(d);
    s_detector_ready = true;

    s_delay_cfg.min_ms = BRIDGE_REEL_MIN_MS;
    s_delay_cfg.max_ms = BRIDGE_REEL_MAX_MS;
    s_delay_cfg.long_tail_extra_max = BRIDGE_REEL_LONG_TAIL_MAX;
    s_delay_cfg.long_tail_prob = BRIDGE_REEL_LONG_TAIL_PROB;
    ValidateDelayConfig(s_delay_cfg);
    ResetDelayState();

    ESP_LOGI(TAG, "config: target=%.0fHz delay=[%d..%d]ms longtail(max=%d p=%.2f) cooldown=%dms",
             d.target_hz, s_delay_cfg.min_ms, s_delay_cfg.max_ms,
             s_delay_cfg.long_tail_extra_max, s_delay_cfg.long_tail_prob,
             d.cooldown_ms);
}

// ---------------------------------------------------------------------------
// 对外接口
// ---------------------------------------------------------------------------
bool Enter(Mode mode) {
    if (Active()) {
        if (mode != s_mode) s_mode = mode;   // On <-> Calibrating 直接切换
        return true;
    }
    // 标定模式只扫频、不发按键，不需要蓝牙（这样 BLE 挂了也能标定）。
    if (mode == Mode::kOn && !ble_hid_start()) {
        ESP_LOGE(TAG, "BLE HID 启动失败 —— 检查 CONFIG_BT_NIMBLE_HID_SERVICE=y / MAX_RPTS>=4");
        bridge_hal_set_status("BLE失败");
        bridge_hal_show_text("蓝牙键盘启动失败，看日志");
        return false;
    }
    if (!s_detector_ready) {
        LoadConfig();
    }
    ResetDelayState();
    ResetCount();
    s_mode = mode;
    s_waiting_reel = false;
    ESP_LOGI(TAG, "钓鱼模式 ON (%s)", mode == Mode::kCalibrating ? "calibrating" : "active");
    bridge_hal_set_status("钓鱼ON");
    bridge_hal_show_text("钓鱼模式：等咬钩…");
    return true;
}

void Exit() {
    if (!Active()) return;
    s_mode = Mode::kOff;
    // 故意不调 ble_hid_stop()：NimBLE 的 deinit/reinit 来回切有翻车案例
    // （第二次 nimble_port_init + esp_hidd_dev_init 可能失败，配对关系也会丢）。
    // 第一次进钓鱼模式时把 BLE 起起来，之后一直留着；不触发就不发任何按键。
    ESP_LOGI(TAG, "钓鱼模式 OFF, 本轮收杆 %d 次 (BLE 保持运行)", s_hits);
    char msg[40];
    snprintf(msg, sizeof(msg), "钓鱼结束，收杆 %d 次", s_hits);
    bridge_hal_set_status("你好MOSS");
    bridge_hal_show_text(msg);
}

bool Active() { return s_mode != Mode::kOff; }
int  HitCount() { return s_hits; }
void ResetCount() { s_hits = 0; }

// ---------------------------------------------------------------------------
// 主轮询
// ---------------------------------------------------------------------------
// 标定模式：每约 5 秒音频打一次扫频 TOP5（用户照日志把最强的填进
// bridge_config.h 的 BRIDGE_REEL_TARGET_HZ）。
static void MaybeLogSpectrum(int n) {
    static int blocks = 0;
    if (++blocks < 300) return;   // 300 块 × 16ms ≈ 5 秒
    blocks = 0;
    float hz[5], mag[5];
    int cnt = s_det.SpectrumTop(s_pcm, n, hz, mag, 5);
    char line[160];
    int off = 0;
    for (int i = 0; i < cnt && off < (int)sizeof(line) - 1; i++) {
        int w = snprintf(line + off, sizeof(line) - (size_t)off, "%.0fHz:%.4f ", hz[i], mag[i]);
        if (w <= 0) break;
        off += w;
    }
    if (off == 0) return;
    ESP_LOGW(TAG, "[spectrum] %s", line);
}

void Poll() {
    if (s_mode != Mode::kOn && s_mode != Mode::kCalibrating) return;

    // 延迟等待中：不读检测，只等 human_delay 内部的分段睡眠结束
    if (s_waiting_reel) return;

    // 一次把约一个轮询周期（3 × 256 样本 @16k ≈ 48ms）的音频都喂给检测器。
    // ReadPcm 是"凑够 samples 才返回"（30ms 兜底），每轮只读一块的话，
    // 50ms 里只听到 16ms —— 短促咬钩音的前沿会被整段跳过。
    // 命中就提前跳出，不再读剩下的块。
    bool hit = false;
    for (int i = 0; i < 3; i++) {
        int n = bridge_hal_mic_read(s_pcm, 256);
        if (n < 32) break;

        if (s_mode == Mode::kCalibrating) {
            MaybeLogSpectrum(n);
            continue;
        }
        if (s_det.Detect(s_pcm, n)) { hit = true; break; }
    }

    if (s_mode == Mode::kCalibrating) return;   // 标定模式不发按键
    if (!hit) return;

    // ---- 命中 ----
    s_hits++;
    int wait_ms = SampleDelay(s_delay_cfg);   // 先抽，便于显示
    ESP_LOGW(TAG, "[bite #%d] rms=%.4f tone=%.4f -> 等 %dms 收杆",
             s_hits, s_det.stats().rms, s_det.stats().tone, wait_ms);
    bridge_hal_set_status("咬钩!");
    char msg[48];
    snprintf(msg, sizeof(msg), "第 %d 杆，%d ms 后收", s_hits, wait_ms);
    bridge_hal_show_text(msg);

    s_waiting_reel = true;
    WaitSampled(wait_ms);                     // 睡的就是刚抽到的那个值（屏幕显示=实际）
    s_waiting_reel = false;

    // 等待期间用户可能已经退出钓鱼模式 —— 退出后不再放杆
    if (!Active()) {
        ESP_LOGI(TAG, "[bite #%d] 等待期间已退出，跳过放杆", s_hits);
        return;
    }
    if (!ble_hid_connected()) {
        ESP_LOGE(TAG, "BLE 未连接，这次不放杆");
        bridge_hal_set_status("未连蓝牙");
        return;
    }
    ble_hid_tap_key((uint8_t)BRIDGE_REEL_KEY_CODE, (uint16_t)BRIDGE_REEL_KEY_HOLD_MS);
    ESP_LOGI(TAG, "[bite #%d] 按键 0x%02X 已发", s_hits, (unsigned)BRIDGE_REEL_KEY_CODE);
    bridge_hal_set_status("钓鱼ON");
}

}  // namespace fishing
