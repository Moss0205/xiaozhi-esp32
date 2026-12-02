#include "fishing_mode.h"
#include "human_delay.h"

#include "fishing_detector.h"
#include "ble_hid_keyboard.h"

#include "bridge_hal.h"
#include "bridge_config.h"

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sys/time.h>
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

// 收杆动作：运行时可在"鼠标左键"和"键盘按键"之间切（钓鱼中短按上拨）
static bool s_use_mouse = (BRIDGE_REEL_USE_MOUSE != 0);

// 抛竿循环状态
static int64_t s_cast_at_ms = 0;     // 最近一次抛竿（或进模式）的时刻
static bool s_first_cast_pending = false;

// 拟人重抛间隔（收杆 → 下一竿），复用 human_delay 的抽样逻辑
static HumanDelayConfig s_recast_cfg;

// 前置声明：定义在文件后部（Poll 附近）；Enter() 在前面先用。
static int64_t now_ms();

// ---------------------------------------------------------------------------
// 配置（来自 bridge_config.h 的 BRIDGE_REEL_* 宏；都有默认值）
// ---------------------------------------------------------------------------
static void LoadConfig() {
    FishingDetectorConfig d;
    d.sample_rate_hz = (float)AUDIO_INPUT_SAMPLE_RATE;   // 幻珠麦是 ADC 16k（bridge_config.h）
    d.block_samples = 256;
    d.target_hz = (float)BRIDGE_REEL_TARGET_HZ;   // 0 = 多频段自动模式
    d.tone_floor = 0.0008f;   // 麦增益 24，静音本底约 1e-4 量级，留一档余量
    d.rms_floor = 0.0012f;    // 约 40 LSB rms，低于这个就当"什么都没发生"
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

    // 重抛间隔：复用同一套三角分布 + 长尾，但关掉长尾（抛竿本身节奏慢，
    // 不需要再加"走神"尾）。上限 3.5s 给自动拾取动画和读条留余量。
    s_recast_cfg.min_ms = BRIDGE_REEL_RECAST_MIN_MS;
    s_recast_cfg.max_ms = BRIDGE_REEL_RECAST_MAX_MS;
    s_recast_cfg.long_tail_extra_max = 0;
    s_recast_cfg.long_tail_prob = 0.0f;
    ValidateDelayConfig(s_recast_cfg);

    ESP_LOGI(TAG, "config: bands=%d(%s) delay=[%d..%d]ms longtail(max=%d p=%.2f) cooldown=%dms action=%s",
             s_det.band_count(),
             s_det.band_count() == 1 ? "single" : "auto",
             s_delay_cfg.min_ms, s_delay_cfg.max_ms,
             s_delay_cfg.long_tail_extra_max, s_delay_cfg.long_tail_prob,
             d.cooldown_ms,
             s_use_mouse ? "mouse-left-click" : "key");
    for (int i = 0; i < s_det.band_count(); i++) {
        ESP_LOGI(TAG, "  band[%d] = %.0f Hz", i, s_det.band_hz(i));
    }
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
    // 自动抛竿：进模式后先等 BRIDGE_REEL_FIRST_CAST_MS（切窗口/摆好光标的
    // 时间），然后自动抛第一竿（默认左键点水面，CAST_USE_MOUSE=0 时按动作条格位）。
    s_first_cast_pending = (mode == Mode::kOn && BRIDGE_REEL_AUTO_CAST);
    s_cast_at_ms = now_ms();
    if (s_first_cast_pending) {
#if BRIDGE_REEL_CAST_USE_MOUSE
        ESP_LOGI(TAG, "第一竿将在 %d ms 后自动抛出（左键点水面），请切回游戏、确认光标在水面上",
                 (int)BRIDGE_REEL_FIRST_CAST_MS);
#else
        ESP_LOGI(TAG, "第一竿将在 %d ms 后自动抛出（动作条 1 号格 / CAST_KEY=0x%02X），请切回游戏",
                 (int)BRIDGE_REEL_FIRST_CAST_MS, (unsigned)BRIDGE_REEL_CAST_KEY);
#endif
    }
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
// 收杆动作（鼠标左键 / 键盘键），Poll 与 TestAction 共用
// ---------------------------------------------------------------------------
static bool SendAction(const char* why) {
    if (!ble_hid_connected()) {
        ESP_LOGE(TAG, "[%s] BLE 未连接，动作没发出去", why);
        bridge_hal_set_status("未连蓝牙");
        return false;
    }

    bool ok;
    if (s_use_mouse) {
        // 左键单击：位移恒 0，光标停在哪儿就点哪儿（挂机前把光标停在浮标上）。
        ok = ble_hid_mouse_click(BLE_HID_MOUSE_LEFT, (uint16_t)BRIDGE_REEL_CLICK_HOLD_MS);
        ESP_LOGI(TAG, "[%s] 左键单击 %s", why, ok ? "已发" : "失败");
    } else {
        ok = ble_hid_tap_key((uint8_t)BRIDGE_REEL_KEY_CODE, (uint16_t)BRIDGE_REEL_KEY_HOLD_MS);
        ESP_LOGI(TAG, "[%s] 按键 0x%02X %s", why,
                 (unsigned)BRIDGE_REEL_KEY_CODE, ok ? "已发" : "失败");
    }

    if (!ok) {
        // 鼠标在 BOOT 协议模式下会被 ble_hid_mouse_ready() 挡住，落这里
        ESP_LOGE(TAG, "[%s] 主机拒绝了报告（协议模式不支持 / 未完成配对）", why);
        bridge_hal_set_status("发送失败");
        return false;
    }
    return true;
}

bool TestAction() {
    if (!Active()) {
        ESP_LOGW(TAG, "不在钓鱼模式，忽略测试动作");
        return false;
    }
    ESP_LOGW(TAG, "手动测试：立刻发一次收杆动作");
    return SendAction("test");
}

void ToggleCalibration() {
    if (!Active()) return;
    if (s_mode == Mode::kCalibrating) {
        s_mode = Mode::kOn;
        s_det.ResetBaseline();   // 标定期间本底可能被拉高，切回来要重收敛
        ESP_LOGW(TAG, "切回挂机模式，开始检测咬钩");
        bridge_hal_set_status("钓鱼ON");
    } else {
        s_mode = Mode::kCalibrating;
        ESP_LOGW(TAG, "切到标定模式：只扫频不发动作，抛竿后看 [spectrum] 的 TOP5");
        bridge_hal_set_status("标定中");
    }
}

void ToggleAction() {
    s_use_mouse = !s_use_mouse;
    if (s_use_mouse) {
        ESP_LOGW(TAG, "收杆动作 -> 鼠标左键（光标停在浮标上；幻珠不移动光标）");
        bridge_hal_set_status("左键收杆");
    } else {
        ESP_LOGW(TAG, "收杆动作 -> 键盘 0x%02X（游戏里把交互键绑到这个键）",
                 (unsigned)BRIDGE_REEL_KEY_CODE);
        bridge_hal_set_status("按键收杆");
    }
}

bool UsingMouse() { return s_use_mouse; }

// ---------------------------------------------------------------------------
// 抛竿（自动循环 / 手动代抛）
// ---------------------------------------------------------------------------
// 发一次抛竿。默认走鼠标左键单击（插件把左键绑成抛竿快捷键，点水面抛竿）；
// CAST_USE_MOUSE=0 时走键盘键位（动作条格位）。两种都不移动光标 ——
// 光标停在哪儿就点/按哪儿，收杆如果是左键，光标要一直停在浮标附近水面上。
static bool SendCast(const char* why) {
    if (!ble_hid_connected()) {
        ESP_LOGE(TAG, "[%s] BLE 未连接，抛不出去", why);
        return false;
    }
#if BRIDGE_REEL_CAST_USE_MOUSE
    bool ok = ble_hid_mouse_click(BLE_HID_MOUSE_LEFT, (uint16_t)BRIDGE_REEL_CLICK_HOLD_MS);
    ESP_LOGI(TAG, "[%s] 抛竿左键单击 %s", why, ok ? "已发" : "失败");
#else
    bool ok = ble_hid_tap_key((uint8_t)BRIDGE_REEL_CAST_KEY, (uint16_t)BRIDGE_REEL_CAST_HOLD_MS);
    ESP_LOGI(TAG, "[%s] 抛竿键 0x%02X %s", why,
             (unsigned)BRIDGE_REEL_CAST_KEY, ok ? "已发" : "失败");
#endif
    return ok;
}

// 挂机循环状态机：
//   ST_FISHING   等咬钩（正常）
//   ST_RECASTING 咬钩收杆后 → 拟人间隔 → 再抛一竿
//   ST_TIMED_OUT 抛竿后 35s 没咬钩 → 强制重抛
// 用的是微秒级时间戳，跨 49 天才回绕，挂一下午没压力。
static int64_t now_ms() {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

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

    // ---- 自动抛竿调度（挂机循环） ----
    // 两种触发：进模式后的第一竿（等用户切回游戏）；上一竿超时没咬钩的重抛。
    // 注意这里不动检测状态：抛竿是"额外动作"，检测器继续跑。
    if (s_mode == Mode::kOn && BRIDGE_REEL_AUTO_CAST && !s_waiting_reel) {
        int64_t now = now_ms();
        int64_t due = s_cast_at_ms +
                      (s_first_cast_pending ? (int64_t)BRIDGE_REEL_FIRST_CAST_MS : 0);
        if (s_first_cast_pending && now >= due) {
            if (SendCast("first")) {
                s_first_cast_pending = false;
                s_cast_at_ms = now;
            } else {
                s_cast_at_ms = now + 2000;   // BLE 没连上，2s 后再试
            }
        } else if (!s_first_cast_pending && now - s_cast_at_ms >= BRIDGE_REEL_CAST_TIMEOUT_MS) {
            ESP_LOGW(TAG, "抛竿后 %d s 没听到咬钩音，自动重抛", (int)(BRIDGE_REEL_CAST_TIMEOUT_MS / 1000));
            if (SendCast("timeout")) {
                s_cast_at_ms = now;
            } else {
                s_cast_at_ms = now + 2000;
            }
        }
    }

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
    ESP_LOGW(TAG, "[bite #%d] rms=%.4f tone=%.4f@%.0fHz base=%.4f -> 等 %dms 收杆",
             s_hits, s_det.stats().rms, s_det.stats().tone, s_det.stats().hot_hz,
             s_det.stats().tone_base, wait_ms);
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

    char why[16];
    snprintf(why, sizeof(why), "bite #%d", s_hits);
    if (SendAction(why)) {
        bridge_hal_set_status("钓鱼ON");
    }

    // ---- 自动抛下一竿 ----
    if (BRIDGE_REEL_AUTO_CAST) {
        int recast = SampleDelay(s_recast_cfg);   // 拟人间隔，拟"顺手再抛"的节奏
        s_cast_at_ms = now_ms() + recast;
        s_first_cast_pending = false;             // 已在循环里，走超时重抛逻辑
        ESP_LOGI(TAG, "下一竿 %d ms 后自动抛出", recast);
        bridge_hal_show_text("已收，稍后自动续竿");
    }
}

// 钓鱼中短按下拨 = 让板子代抛一竿（AUTO_CAST=0 的半自动用法 / 补抛）
void CastNow() {
    if (!Active()) {
        ESP_LOGW(TAG, "不在钓鱼模式，忽略抛竿");
        return;
    }
    if (SendCast("manual")) {
        s_cast_at_ms = now_ms();
        s_first_cast_pending = false;
    }
}

}  // namespace fishing
