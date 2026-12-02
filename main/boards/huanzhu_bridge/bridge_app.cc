// 桥接应用状态机实现 —— 见 bridge_app.h 的状态图。
// 录音与播报缓冲都放在 PSRAM（8MB 板子够用）：录音 30s×16k×2B=960KB，
// 播报 20s×24k×2B=960KB；两块不同时满，峰值约 1.9MB。
#include "bridge_app.h"
#include "bridge_client.h"
#include "bridge_config.h"
#include "bridge_hal.h"
#include "fishing_mode.h"  // 钓鱼模式（2026-12-02）：咬钩检测 + BLE HID 自动收杆

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <driver/gpio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

#define TAG "bridge_app"

typedef enum {
    ST_IDLE = 0,
    ST_RECORDING,
    ST_UPLOADING,
    ST_WAITING,
    ST_PLAYING,
} bridge_state_t;

static volatile bridge_state_t g_state = ST_IDLE;
static volatile bool g_stop_playback = false;
static volatile int g_volume = BRIDGE_VOLUME_DEFAULT;
static int g_last_reply_id = 0;

// ---------------- 表情 + 自动睡眠（2026-11-09） ----------------
// 表情映射（名字见 assets 分区 index.json；精简包 5 个大脸：
   // delicious、silly、funny、sleepy、confused）：
static const char* emotion_for_state(bridge_state_t s) {
    switch (s) {
        case ST_RECORDING: return "funny";     // 在听
        case ST_UPLOADING: return "confused";  // 上传中（短暂）
        case ST_WAITING:   return "confused";  // 等 MOSS 回
        case ST_PLAYING:   return "silly";     // 在说
        case ST_IDLE:
        default:           return "sleepy";    // 待机
    }
}

static TickType_t g_last_activity_tick = 0;
static bool g_screen_off = false;

// 字幕停留（2026-11-09）：回复播完后字幕保留几分钟再消失；新对话开始直接替换。
static bool g_reply_shown = false;
static TickType_t g_reply_shown_tick = 0;
// 上条回复字幕正文（信息屏改动新增）：切到信息屏再切回聊天时，若字幕还在
// 停留期内，恢复这条字幕而不是“你好MOSS”。
static char g_last_subtitle[1024];

// 记一次活动：刷新空闲计时；若屏幕已关则重新点亮。
static void touch_activity(void) {
    g_last_activity_tick = xTaskGetTickCount();
    if (g_screen_off) {
        g_screen_off = false;
        bridge_hal_set_backlight(true);
        ESP_LOGI(TAG, "wake: backlight on");
    }
}

// ---------------- 时钟（2026-11-17）：空闲时状态栏显示时间+日期 ----------------
// 取代一直卡住的“正在初始化...”。时间由 SNTP 对时（bridge_main.cc，ntp.aliyun.com），
// 时区 CST-8（Asia/Shanghai，UTC+8）。只在 ST_IDLE 且时间已对上时显示时钟；
// 时间还没对上（SNTP 未完成）时显示“待命”，绝不显示 1970 年的错误时间。
// 刷新：进 IDLE 时立即刷一次（bridge_set_state）；IDLE 循环里每分钟变了就刷
// （main_task 末尾的 IDLE 分支，每 50ms 检查一次，分钟没变直接返回）。
// 对话中（RECORDING/UPLOADING/WAITING/PLAYING）不显示时钟，状态栏改显示当前阶段；
// 表情 + 字幕不受影响（仍由 bridge_set_state / bridge_hal_show_text 控制）。
static const char* const kWeekdayZh[7] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
// 上次显示的分钟（HH*60+MM）；-1=尚未显示/需立即刷新；-2=时间未对上，正显示“待命”。
static int g_last_clock_min = -1;

static void bridge_clock_refresh(bool force) {
    if (g_state != ST_IDLE) return;  // 只在空闲显示时钟
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    if (tm_now.tm_year < 2025 - 1900) {
        // 时间还没对上（SNTP 未完成）：显示“待命”，不再是“正在初始化”。
        if (force || g_last_clock_min != -2) {
            g_last_clock_min = -2;
            bridge_hal_set_status("待命");
        }
        return;
    }
    int cur_min = tm_now.tm_hour * 60 + tm_now.tm_min;
    // 分钟没变不重复刷；但刚从“待命”切过来时（g_last_clock_min==-2，
    // 时间刚对上），cur_min != -2，一定会刷，时钟在对时后 50ms 内即出现。
    if (!force && cur_min == g_last_clock_min) return;
    g_last_clock_min = cur_min;
    char time_str[16];
    char date_str[32];
    strftime(time_str, sizeof(time_str), "%H:%M", &tm_now);
    strftime(date_str, sizeof(date_str), "%m月%d日", &tm_now);
    char buf[64];
    // 例："14:35 11月17日 周二"。状态栏宽 270px，这串约 170px，单行放得下，不滚动。
    snprintf(buf, sizeof(buf), "%s %s %s", time_str, date_str, kWeekdayZh[tm_now.tm_wday]);
    bridge_hal_set_status(buf);
}

// ---------------- 信息屏（2026-11-18）：中键切屏 + 桥接取数 ----------------
// 三个功能各占一屏，简洁大字。数据由 Mac 桥接的 /esp/info 一次返回，
// 板子只在切到信息屏时问一次（不轮询）。表情和字幕只在聊天界面，
// 信息屏不显示对话表情/字幕（状态栏改显示屏名，正文区显示信息内容）。
// 注意：上游 Display 没有“隐藏表情”的公开方法，信息屏上表情会停留在
// 上一次的 IDLE 表情（sleepy）。若要彻底隐藏表情，需在幻珠圆屏显示层
// 另加隐藏表情的方法（见 README 的“已知限制”），不在本次桥接层改动里。
typedef enum {
    SCR_CHAT = 0,       // 聊天/时钟（默认）
    SCR_MY_USAGE,       // 我的用量（Muse 每周限额 + Claude Code）
    SCR_MENG_USAGE,     // mengapi 用量
    SCR_WEATHER,        // 天气（近 3 天）
    SCR_COUNT,          // 屏数（循环用）
} info_screen_t;

static volatile info_screen_t g_screen = SCR_CHAT;
static bridge_info_t g_info;            // 上次 /esp/info 的缓存（0=未取过）
static volatile bool g_info_dirty = false;  // 切屏后置位，主任务取数后清零

// 各屏在状态栏显示的屏名。
static const char* screen_title(info_screen_t s) {
    switch (s) {
        case SCR_MY_USAGE:   return "我的用量";
        case SCR_MENG_USAGE: return "mengapi 用量";
        case SCR_WEATHER:    return "天气";
        case SCR_CHAT:
        default:             return NULL;  // 聊天屏状态栏由时钟/阶段控制，不用屏名
    }
}

// 渲染当前信息屏：状态栏=屏名，正文区=信息内容（多行）。
// 用缓存数据立即渲染（切屏瞬间就有内容）；取数成功后主任务会再调一次刷新。
static void bridge_render_info_screen(void) {
    if (g_screen == SCR_CHAT) return;
    const char* title = screen_title(g_screen);
    if (title != NULL) bridge_hal_set_status(title);
    char buf[1024];
    buf[0] = '\0';
    if (g_screen == SCR_MY_USAGE) {
        // 屏面 5 行：Muse 免费版每周限额（subscription-status）+ Claude Code 累计/花费。
        // 今日那行省了，给 Muse 两行腾地方；两路取数互相独立，各自显示“未同步”。
        int n = snprintf(buf, sizeof(buf), "我的用量\n");
        if (g_info.muse_ok) {
            n += snprintf(buf + n, sizeof(buf) - n,
                          "Muse 免费版已用 %d%%\n%s重置\n",
                          g_info.muse_weekly_pct, g_info.muse_reset_date);
        } else {
            n += snprintf(buf + n, sizeof(buf) - n, "Muse 免费版未同步\n");
        }
        if (g_info.my_ok) {
            // 花费是官方价估算，中转实际扣得更少。
            n += snprintf(buf + n, sizeof(buf) - n,
                          "累计 %ld token\n花费约 $%.2f",
                          g_info.my_tokens_total, g_info.my_cost_usd);
        } else {
            n += snprintf(buf + n, sizeof(buf) - n, "Claude Code 未同步");
        }
        (void)n;
    } else if (g_screen == SCR_MENG_USAGE) {
        if (!g_info.meng_configured) {
            snprintf(buf, sizeof(buf), "mengapi 用量\n未配置\n\n把访问令牌和\n用户 ID 放进\n桥接 config.json");
        } else if (!g_info.meng_ok) {
            snprintf(buf, sizeof(buf), "mengapi 用量\n取数失败\n\n令牌可能过期，\n检查桥接配置");
        } else {
            snprintf(buf, sizeof(buf),
                     "mengapi 用量\n剩余 $%.2f\n累计已用 $%.2f",
                     g_info.meng_balance_usd, g_info.meng_used_usd);
        }
    } else if (g_screen == SCR_WEATHER) {
        if (!g_info.wx_ok) {
            snprintf(buf, sizeof(buf), "天气\n取数失败\n\n桥接连不上\nOpen-Meteo");
        } else {
            // 每天一行：日期 天气 低~高温。只显示状况+温度，简洁大字。
            snprintf(buf, sizeof(buf),
                     "天气·海安\n%s %s %d~%d°C\n%s %s %d~%d°C\n%s %s %d~%d°C",
                     g_info.wx_date[0], g_info.wx_cond[0],
                     g_info.wx_low[0], g_info.wx_high[0],
                     g_info.wx_date[1], g_info.wx_cond[1],
                     g_info.wx_low[1], g_info.wx_high[1],
                     g_info.wx_date[2], g_info.wx_cond[2],
                     g_info.wx_low[2], g_info.wx_high[2]);
        }
    }
    bridge_hal_show_text(buf);
}

// 切到某屏：先按缓存立即渲染（有内容），再置 dirty 让主任务取新数刷新。
static void bridge_switch_screen(info_screen_t s) {
    g_screen = s;
    if (s == SCR_CHAT) {
        // 回聊天：恢复时钟 + 待机表情；正文区：上条回复字幕若还在停留期内
        // （BRIDGE_SUBTITLE_HOLD_MINUTES 分钟内，或停留设为 0=一直保留），
        // 恢复字幕正文，否则回问候。
        // 无牙仔眼睛（2026-11-23）：回聊天屏时把眼睛显示出来。
        bridge_hal_set_eyes_visible(true);
        g_last_clock_min = -1;
        bridge_clock_refresh(true);
        TickType_t shown_ms =
            (xTaskGetTickCount() - g_reply_shown_tick) * portTICK_PERIOD_MS;
        if (g_reply_shown && g_last_subtitle[0] != '\0' &&
            (BRIDGE_SUBTITLE_HOLD_MINUTES <= 0 ||
             shown_ms < (TickType_t)BRIDGE_SUBTITLE_HOLD_MINUTES * 60 * 1000)) {
            bridge_hal_show_text(g_last_subtitle);
        } else {
            g_reply_shown = false;
            bridge_hal_show_text("你好MOSS");
        }
        bridge_hal_set_emotion("sleepy");
        g_info_dirty = false;
    } else {
        // 无牙仔眼睛（2026-11-23）：信息屏（用量/天气）上眼睛会挡住文字，
        // 切屏时先藏起；切回聊天屏时上面那支再显示。
        bridge_hal_set_eyes_visible(false);
        bridge_render_info_screen();
        g_info_dirty = true;  // 主任务 IDLE 分支取 /esp/info 后重渲染
    }
    touch_activity();
    ESP_LOGI(TAG, "screen -> %d", (int)s);
}

// 统一改状态：换表情 + 记一次活动 + 更新状态栏。
static void bridge_set_state(bridge_state_t s) {
    g_state = s;
    if (s == ST_RECORDING) g_reply_shown = false;  // 新对话：旧回复字幕不再停留
    bridge_hal_set_emotion(emotion_for_state(s));
    // 状态栏：空闲显示时钟，对话中显示当前阶段。替代卡住的“正在初始化”。
    // 注意：这里只改顶部状态条；表情（上）和字幕（下）由各自的调用负责，不受影响。
    // 信息屏改动：状态栏只在聊天屏更新；信息屏的状态栏是屏名（由
    // bridge_render_info_screen 负责），对话进行时用户不在信息屏上
    // （中键切屏只在 IDLE 生效，上拨开始对话时已强制切回聊天），
    // 所以这里按 g_screen == SCR_CHAT 守门即可。
    if (g_screen == SCR_CHAT) {
        switch (s) {
            case ST_IDLE:
                g_last_clock_min = -1;  // 强制立即刷新时钟
                bridge_clock_refresh(true);
                break;
            case ST_RECORDING:
                bridge_hal_set_status("聆听中");
                break;
            case ST_UPLOADING:
                bridge_hal_set_status("上传中");
                break;
            case ST_WAITING:
                bridge_hal_set_status("等待回复");
                break;
            case ST_PLAYING:
                bridge_hal_set_status("播放中");
                break;
        }
    }
    touch_activity();
}

// ---------------- 按键：GPIO 轮询 + 消抖 + 短/长按 ----------------
typedef struct {
    gpio_num_t gpio;
    const char* name;
    int last_level;       // 上次稳定电平（1=松开，0=按下，低有效）
    int debounce_count;   // 连续同电平计数
    TickType_t press_tick;  // 按下时刻
    bool long_fired;      // 长按已触发过（松开时不再发短按）
    bool very_long_fired; // 中间 3 秒已触发过重启（信息屏改动新增）
    // “在听”卡住修复（2026-11-18）：录音中按中键，按下即停（不等松开）。
    // 按下时若正在录音，置位此标志并立即切到 UPLOADING；松开时看到此标志
    // 就什么都不做（尤其不进配网），防止“按住超 800ms 被当长按进配网”。
    bool rec_stop_armed;
} bridge_key_t;

static bridge_key_t g_keys[3] = {
    {KEY_UP_GPIO, "UP", 1, 0, 0, false, false, false},
    {KEY_PRESS_GPIO, "PRESS", 1, 0, 0, false, false, false},
    {KEY_DOWN_GPIO, "DOWN", 1, 0, 0, false, false, false},
};

static void log_raw_levels(const char* why) {
    ESP_LOGI(TAG, "KEY RAW %s: GPIO3=%d GPIO4=%d GPIO5=%d",
             why, gpio_get_level(GPIO_NUM_3), gpio_get_level(GPIO_NUM_4),
             gpio_get_level(GPIO_NUM_5));
}

static void on_key_short(int idx);
static void on_key_long(int idx);
static void on_key_very_long(int idx);

static void key_task(void* arg) {
    (void)arg;
    gpio_config_t io_conf = {};
    io_conf.pin_bit_mask = (1ULL << KEY_UP_GPIO) | (1ULL << KEY_PRESS_GPIO) |
                           (1ULL << KEY_DOWN_GPIO);
    io_conf.mode = GPIO_MODE_INPUT;
    io_conf.pull_up_en = GPIO_PULLUP_ENABLE;  // 原理图已有 10k 上拉，这里再开内部上拉无害
    io_conf.pull_down_en = GPIO_PULLDOWN_DISABLE;
    io_conf.intr_type = GPIO_INTR_DISABLE;
    gpio_config(&io_conf);
    log_raw_levels("boot");

    const int debounce_ticks = KEY_DEBOUNCE_MS / KEY_POLL_MS;
    for (;;) {
        for (int i = 0; i < 3; i++) {
            bridge_key_t* k = &g_keys[i];
            int level = gpio_get_level(k->gpio);
            if (level != k->last_level) {
                // 电平变了：先消抖，连续 debounce_ticks 次同电平才认。
                // 简化实现：本次先记数，下次循环再确认（见下方计数逻辑）。
            }
            // 用「连续计数」做消抖：level 与 last_level 不同时计数，否则清零。
            // 为保持代码短，这里用一个静态的 pending 计数存在 debounce_count 里：
            // last_level 是「已确认电平」，debounce_count 是「新电平连续次数」。
            static int pending_level[3] = {1, 1, 1};
            if (level != k->last_level) {
                if (level != pending_level[i]) {
                    pending_level[i] = level;
                    k->debounce_count = 1;
                } else {
                    k->debounce_count++;
                }
                if (k->debounce_count >= debounce_ticks) {
                    // 确认一次电平翻转
                    int old = k->last_level;
                    k->last_level = level;
                    k->debounce_count = 0;
                    if (old == 1 && level == 0) {
                        // 按下
                        k->press_tick = xTaskGetTickCount();
                        k->long_fired = false;
                        k->very_long_fired = false;
                        k->rec_stop_armed = false;
                        // “在听”卡住修复（2026-11-18）：录音中按中键，按下即停，
                        // 不等松开。否则按住超 800ms 会被当成长按进配网，录音停不掉。
                        // 停的动作就是 on_key_short(1) 在 ST_RECORDING 时做的事
                        // （切到 UPLOADING，主任务随后上传并进“想”）。
                        if (i == 1 && g_state == ST_RECORDING) {
                            k->rec_stop_armed = true;
                            bridge_set_state(ST_UPLOADING);
                            ESP_LOGI(TAG, "key PRESS down during recording: stop now");
                        }
                        touch_activity();  // 睡眠中按下的第一下先唤醒屏幕，再走正常语义
                        log_raw_levels(k->name);
#if BRIDGE_KEY_LOG_ONLY
                        ESP_LOGI(TAG, "KEY_LOG_ONLY: %s pressed, no action", k->name);
#endif
                    } else if (old == 0 && level == 1) {
                        // 松开：若长按没触发过，按住时长 < 阈值 = 短按
                        TickType_t held_ms =
                            (xTaskGetTickCount() - k->press_tick) * portTICK_PERIOD_MS;
                        if (k->rec_stop_armed) {
                            // 本次按下已在录音中直接停了录音（按下即停），松开时
                            // 什么都不做——尤其不进配网（否则按住超 800ms 再松开
                            // 会先停录音又进配网）。3 秒重启若已触发，松开也不重复。
                            k->rec_stop_armed = false;
                        } else if (!k->long_fired && held_ms < KEY_LONG_PRESS_MS) {
#if !BRIDGE_KEY_LOG_ONLY
                            on_key_short(i);
#endif
                        } else if (i == 1 && k->long_fired && !k->very_long_fired &&
                                   held_ms >= KEY_LONG_PRESS_MS) {
                            // 中间长按（0.8s~3s 之间松开）：配网。3 秒已触发重启的
                            // 不再进配网（very_long_fired 已置位）。配网故意在松开
                            // 时触发，这样按到 3 秒时不会先误进配网再重启。
#if !BRIDGE_KEY_LOG_ONLY
                            on_key_long(i);
#endif
                        }
                    }
                }
            } else {
                pending_level[i] = level;
                k->debounce_count = 0;
                // 按住中：到阈值且未触发过 = 长按（只触发一次）
                if (level == 0) {
                    TickType_t held_ms =
                        (xTaskGetTickCount() - k->press_tick) * portTICK_PERIOD_MS;
                    if (i == 1) {
                        // 中间键两段长按（信息屏改动）：0.8s 只记位不触发，
                        // 配网等松开时再触发；3s 立即触发重启（不用松开）。
                        if (held_ms >= KEY_RESTART_HOLD_MS && !k->very_long_fired) {
                            k->very_long_fired = true;
                            k->long_fired = true;
                            log_raw_levels(k->name);
#if !BRIDGE_KEY_LOG_ONLY
                            on_key_very_long(i);
#endif
                        } else if (held_ms >= KEY_LONG_PRESS_MS && !k->long_fired) {
                            k->long_fired = true;
                            log_raw_levels(k->name);
                            // 注意：这里不调 on_key_long(1)，配网在松开分支里触发，
                            // 否则按到 3 秒会先误进配网。
                        }
                    } else if (!k->long_fired && held_ms >= KEY_LONG_PRESS_MS) {
                        // 上/下拨长按：音量，0.8s 立即触发（原有行为不动）。
                        k->long_fired = true;
                        log_raw_levels(k->name);
#if !BRIDGE_KEY_LOG_ONLY
                        on_key_long(i);
#endif
                    }
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(KEY_POLL_MS));
    }
}

// 按键语义（bridge_config.h 的最终表；方向映射只由 KEY_*_GPIO 三行决定）。
// 2026-11-18 按键重分配：上/下拨短按切屏（只在 IDLE），中键短按“听/想”切换。
// 2026-12-02 钓鱼模式：挂机时中间短按退出、上拨短按无动作（键盘收杆模式已删除）、
// 下拨短按代抛一竿，其余全部忽略，防止误触把对话状态机搅乱。
static void on_key_short(int idx) {
    if (fishing::Active()) {
        if (idx == 1) {
            ESP_LOGI(TAG, "key PRESS short: exit fishing");
            fishing::Exit();
        } else if (idx == 0) {
            // 钓鱼中短按上拨：无动作（2026-12-02 round 4：键盘收杆模式已删除，
            // 收杆只走鼠标左键，不再切换；误触也不会切错模式）
            ESP_LOGI(TAG, "key UP short in fishing: ignored");
        } else if (idx == 2) {
            // 钓鱼中短按下拨 = 代抛一竿（自动循环关闭时的手动补抛）
            ESP_LOGI(TAG, "key DOWN short: manual cast");
            fishing::CastNow();
        }
        return;
    }
    if (idx == 0) {  // 上拨短按：下一个屏（只在 IDLE；对话中忽略）
        if (g_state == ST_IDLE) {
            info_screen_t next = (info_screen_t)((g_screen + 1) % SCR_COUNT);
            ESP_LOGI(TAG, "key UP short: screen %d -> %d", (int)g_screen, (int)next);
            bridge_switch_screen(next);
        } else {
            ESP_LOGI(TAG, "key UP short: ignored during conversation");
        }
    } else if (idx == 2) {  // 下拨短按：上一个屏（反向循环；只在 IDLE）
        if (g_state == ST_IDLE) {
            info_screen_t prev =
                (info_screen_t)((g_screen + SCR_COUNT - 1) % SCR_COUNT);
            ESP_LOGI(TAG, "key DOWN short: screen %d -> %d", (int)g_screen, (int)prev);
            bridge_switch_screen(prev);
        } else {
            ESP_LOGI(TAG, "key DOWN short: ignored during conversation");
        }
    } else {  // 中间短按：“听/想”切换
        if (g_state == ST_IDLE) {
            // 开始听：对话开始自动切回聊天界面（复位屏号、取消未取完的信息取数）。
            if (g_screen != SCR_CHAT) {
                g_screen = SCR_CHAT;
                g_info_dirty = false;
            }
            bridge_set_state(ST_RECORDING);
            bridge_hal_show_text("在听…");
            ESP_LOGI(TAG, "key PRESS short: start recording");
        } else if (g_state == ST_RECORDING) {
            // 结束录音、上传并进入“想”（主任务检测到后上传并进 WAITING）。
            // 注意：正常情况下停已经在“按下”时就发生了（key_task 的
            // rec_stop_armed，按下即停，不等松开），这里是兜底——万一按下时
            // 状态还没变到 ST_RECORDING，松开时再补一次停。
            bridge_set_state(ST_UPLOADING);
            ESP_LOGI(TAG, "key PRESS short: stop recording, upload");
        } else {
            // 上传中 / 等回 / 播放中：忽略。
            // 注意：和 #17 不同，播放中按中键不再打断重录，等回时按中键也不再取消。
            ESP_LOGI(TAG, "key PRESS short: ignored during conversation");
        }
    }
}

static void on_key_long(int idx) {
    // 2026-12-02 钓鱼开关绑在“下拨长按”：
    // 钓鱼中下拨长按 = 退出（也可中间短按退出）；空闲时下拨长按 = 进钓鱼挂机。
    // 钓鱼中上拨长按 = 立刻试一次收杆动作；中间长按 = 挂机 <-> 标定 切换。
    // 对话中（非 IDLE）下拨长按仍是音量 -10（v5 行为）。
    if (fishing::Active()) {
        if (idx == 2) {
            ESP_LOGI(TAG, "key DOWN long: exit fishing");
            fishing::Exit();
        } else if (idx == 0) {
            // 钓鱼中长按上拨 = 立刻试一次收杆动作（不等咬钩），确认点击进游戏。
            ESP_LOGI(TAG, "key UP long: fire test reel action");
            fishing::TestAction();
        } else if (idx == 1) {
            // 钓鱼中长按中间 = 挂机 <-> 标定 切换（看咬钩音主频用）。
            ESP_LOGI(TAG, "key PRESS long: toggle calibration");
            fishing::ToggleCalibration();
        }
        return;
    }
    if (idx == 2 && g_state == ST_IDLE) {
#if BRIDGE_REEL_CALIBRATE
        ESP_LOGI(TAG, "key DOWN long: enter fishing (calibrating)");
        if (!fishing::Enter(fishing::Mode::kCalibrating)) {
            ESP_LOGE(TAG, "fishing enter failed (BLE), keep normal mode");
        }
#else
        ESP_LOGI(TAG, "key DOWN long: enter fishing");
        if (!fishing::Enter(fishing::Mode::kOn)) {
            ESP_LOGE(TAG, "fishing enter failed (BLE), keep normal mode");
        }
#endif
        return;
    }
    if (idx == 0) {
        if (g_volume + BRIDGE_VOLUME_STEP <= 100) g_volume += BRIDGE_VOLUME_STEP;
        ESP_LOGI(TAG, "key UP long: volume %d", g_volume);
    } else if (idx == 2) {
        if (g_volume - BRIDGE_VOLUME_STEP >= 0) g_volume -= BRIDGE_VOLUME_STEP;
        ESP_LOGI(TAG, "key DOWN long: volume %d", g_volume);
    } else {
        // 中间长按（0.8s~3s 之间松开时触发）：配网（fallback 保留）。
        // 注意：这个分支由 key_task 的松开分支调用，不是按住中调用。
        ESP_LOGI(TAG, "key PRESS long: enter wifi config");
        bridge_hal_enter_wifi_config();
    }
}

// 中间按住 3 秒：重启（按住中立即触发，不用松开）。上/下拨没有 3 秒语义。
// 钓鱼挂机时忽略（先中间短按退出钓鱼，再按 3 秒重启）。
static void on_key_very_long(int idx) {
    if (fishing::Active()) return;
    if (idx == 1) {
        ESP_LOGI(TAG, "key PRESS very long (3s): restart");
        bridge_hal_restart();
    }
}

// ---------------- 主状态机 ----------------
static void play_pcm_with_gain(const int16_t* pcm, int samples) {
    // 软件音量：逐样本乘 volume%，避免动 codec 的音量曲线。
    const int chunk = 480;  // 24k 下 20ms 一 chunk
    int16_t buf[chunk];
    for (int off = 0; off < samples && !g_stop_playback; off += chunk) {
        int n = samples - off < chunk ? samples - off : chunk;
        for (int i = 0; i < n; i++) {
            int32_t v = (int32_t)pcm[off + i] * g_volume / 100;
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            buf[i] = (int16_t)v;
        }
        bridge_hal_spk_write(buf, n);
    }
}

static void main_task(void* arg) {
    (void)arg;
    // 录音缓冲：30s × 16k，PSRAM
    const size_t rec_max = BRIDGE_RECORD_MAX_S * AUDIO_INPUT_SAMPLE_RATE;
    int16_t* rec = (int16_t*)heap_caps_malloc(rec_max * 2,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    // 播报缓冲：20s × 24k，PSRAM
    const size_t play_max = 20 * AUDIO_OUTPUT_SAMPLE_RATE;
    int16_t* play = (int16_t*)heap_caps_malloc(play_max * 2,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rec == NULL || play == NULL) {
        ESP_LOGE(TAG, "PSRAM alloc failed, bridge app cannot run");
        vTaskDelete(NULL);
        return;
    }
    bridge_hal_show_text("你好MOSS");
    bridge_hal_set_emotion("sleepy");
    g_last_activity_tick = xTaskGetTickCount();
    ESP_LOGI(TAG, "bridge app ready, state=IDLE");

    for (;;) {
        if (g_state == ST_RECORDING) {
            g_stop_playback = false;  // 上次播报若被打断，标志必须清掉，否则下次播报会立刻停
            // 录音循环：每次读 320 样本（16k 下 20ms），直到中键按下切到 UPLOADING、
            // 或 30 秒上限。注意：录音时主任务独占，轮询按键靠 key_task 并行跑。
            size_t got = 0;
            int16_t tmp[320];
            // “在听”卡住修复（2026-11-18）：墙钟超时起点。原来的 30 秒上限是
            // “采样数”上限（got 涨到 rec_max 才停），麦克风一旦不给数据
            // （Read 恒返 0），got 永远涨不到上限，循环永不退出。加墙钟计时：
            // 从开始录音起算，到 BRIDGE_RECORD_TIMEOUT_MS（30 秒，与采样上限一致）
            // 还没出来就强制结束上传，绝不在“聆听中”卡死。
            TickType_t rec_start_tick = xTaskGetTickCount();
            while (g_state == ST_RECORDING && got < rec_max) {
                TickType_t elapsed_ms =
                    (xTaskGetTickCount() - rec_start_tick) * portTICK_PERIOD_MS;
                if (elapsed_ms >= (TickType_t)BRIDGE_RECORD_TIMEOUT_MS) {
                    ESP_LOGW(TAG, "record timeout %d ms (got %u samples), force upload",
                             BRIDGE_RECORD_TIMEOUT_MS, (unsigned)got);
                    break;
                }
                int n = bridge_hal_mic_read(tmp, 320);
                if (n > 0) {
                    if (got + (size_t)n > rec_max) n = (int)(rec_max - got);
                    memcpy(rec + got, tmp, n * 2);
                    got += n;
                } else {
                    vTaskDelay(pdMS_TO_TICKS(5));
                }
            }
            if (g_state == ST_RECORDING) {
                // 30 秒上限到（采样数上限或墙钟超时），同样走上传
                bridge_set_state(ST_UPLOADING);
            }
            // UPLOADING：上传录音，拿听写文本（服务端已入队，MOSS 轮询后会回）
            bridge_hal_show_text("在想…");
            int voice_id = -1;
            char heard[512];
            heard[0] = '\0';
            if (got == 0) {
                // 录到了 0 样本（麦克风没给数据，常见于墙钟超时把空录音顶出来）：
                // 不是桥接连不上，是没听到声音，别误报成网络问题。
                bridge_hal_show_text("没听到声音，再说一次");
                bridge_set_state(ST_IDLE);
            } else if (bridge_post_voice(rec, got, &voice_id, heard, sizeof(heard))) {
                if (voice_id < 0 || heard[0] == '\0') {
                    bridge_hal_show_text("没听清，再说一次");
                    bridge_set_state(ST_IDLE);
                } else {
                    ESP_LOGI(TAG, "heard id=%d text=%s", voice_id, heard);
                    g_last_reply_id = voice_id;
                    bridge_set_state(ST_WAITING);
                }
            } else {
                bridge_hal_show_text("没连上桥接服务");
                bridge_set_state(ST_IDLE);
            }
        } else if (g_state == ST_WAITING) {
            // 等 MOSS 回复：每秒轮询一次，最长 120 秒；超时回 IDLE，不卡死。
            int waited_ms = 0;
            bool got_reply = false;
            while (g_state == ST_WAITING && waited_ms < 120000) {
                int rid = 0;
                char reply[1024];
                reply[0] = '\0';
                bool has_audio = false;
                if (bridge_poll_reply(g_last_reply_id, &rid, reply, sizeof(reply),
                                      &has_audio)) {
                    ESP_LOGI(TAG, "reply id=%d has_audio=%d text=%s",
                             rid, (int)has_audio, reply);
                    bridge_hal_show_text(reply);
                    g_reply_shown = true;
                    g_reply_shown_tick = xTaskGetTickCount();
                    // 存一份字幕正文：切到信息屏再切回聊天时恢复用（信息屏改动）。
                    strncpy(g_last_subtitle, reply, sizeof(g_last_subtitle) - 1);
                    g_last_subtitle[sizeof(g_last_subtitle) - 1] = '\0';
                    if (has_audio) {
                        int samples = bridge_download_audio(rid, play, play_max);
                        if (samples > 0) {
                            bridge_set_state(ST_PLAYING);
                            g_stop_playback = false;
                            play_pcm_with_gain(play, samples);
                        }
                    }
                    g_last_reply_id = rid;
                    got_reply = true;
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(BRIDGE_POLL_INTERVAL_MS));
                waited_ms += BRIDGE_POLL_INTERVAL_MS;
            }
            if (g_state == ST_WAITING) {
                if (!got_reply) bridge_hal_show_text("MOSS 没回，看看桥接服务");
                bridge_set_state(ST_IDLE);
            } else if (g_state == ST_PLAYING) {
                // 播完（或被上拨打断）：若打断时 g_state 已被按键改成 RECORDING，
                // 这里不要覆盖回 IDLE。
                if (!g_stop_playback) {
                    // 播完不立刻清字幕：回复保留 BRIDGE_SUBTITLE_HOLD_MINUTES 分钟，
                    // 到时由 IDLE 分支清回"你好MOSS"；新对话会直接替换。
                    bridge_set_state(ST_IDLE);
                }
                g_stop_playback = false;
            }
            // 若按键在 WAITING/PLAYING 期间把状态改成了 RECORDING/IDLE，上面分支
            // 已按 g_state 现值处理，不再强制覆盖。
        } else {
            // IDLE / UPLOADING（上传在 RECORDING 分支里同步做完，不会停留）
            if (g_state == ST_IDLE) {
                // 钓鱼模式轮询（2026-12-02）：挂机时每帧喂 PCM 给检测器；
                // 命中时 Poll 内部阻塞做拟人延迟，按键任务继续跑
                // （中间短按 / 下拨长按退出都能响应）。
                if (fishing::Active()) {
                    fishing::Poll();
                }
                if (g_screen == SCR_CHAT) {
                    // 聊天屏：字幕停留（回复播完后保留几分钟再消失，回"你好MOSS"；
                    // 新对话会替换它）。
                    if (BRIDGE_SUBTITLE_HOLD_MINUTES > 0 && g_reply_shown) {
                        TickType_t shown_ms =
                            (xTaskGetTickCount() - g_reply_shown_tick) * portTICK_PERIOD_MS;
                        if (shown_ms >= (TickType_t)BRIDGE_SUBTITLE_HOLD_MINUTES * 60 * 1000) {
                            g_reply_shown = false;
                            bridge_hal_show_text("你好MOSS");
                            ESP_LOGI(TAG, "subtitle hold %d min expired, back to greeting",
                                     BRIDGE_SUBTITLE_HOLD_MINUTES);
                        }
                    }
                    // 空闲时钟：分钟变了就刷新状态栏（bridge_clock_refresh 内部判分钟，
                    // 未变直接返回，开销只是一次 time()）。屏幕已关（自动睡眠）时也照常
                    // 更新 label，唤醒后即是当前时间，无需额外处理。
                    bridge_clock_refresh(false);
                } else if (g_info_dirty) {
                    // 信息屏且刚切屏：问桥接要一次 /esp/info，成功后重渲染当前屏。
                    // 只取一次（不轮询）；失败保留缓存继续显示，下次切屏再取。
                    // 注意：取数是同步阻塞 HTTP（最长 10 秒），期间按键仍由 key_task
                    // 处理（切屏会再次置 dirty，取完后主任务会再取一次——多取一次
                    // 无害）。对话开始（上拨短按）会清 g_info_dirty 并切回聊天。
                    g_info_dirty = false;
                    bridge_info_t info;
                    if (bridge_fetch_info(&info)) {
                        g_info = info;
                        bridge_render_info_screen();
                    } else {
                        ESP_LOGW(TAG, "info fetch failed, keep cached data");
                    }
                }
            }
            // 自动睡眠：IDLE 下无操作超过 BRIDGE_IDLE_SLEEP_MINUTES 分钟就关背光，
            // 任意按键（key_task 按下时 touch_activity）会重新点亮。
            // 信息屏也照常睡眠（看完天气/用量后 5 分钟不动就关屏）。
            if (BRIDGE_IDLE_SLEEP_MINUTES > 0 && g_state == ST_IDLE && !g_screen_off) {
                TickType_t idle_ms =
                    (xTaskGetTickCount() - g_last_activity_tick) * portTICK_PERIOD_MS;
                if (idle_ms >= (TickType_t)BRIDGE_IDLE_SLEEP_MINUTES * 60 * 1000) {
                    g_screen_off = true;
                    bridge_hal_set_backlight(false);
                    ESP_LOGI(TAG, "idle %d min: backlight off", BRIDGE_IDLE_SLEEP_MINUTES);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}

void bridge_app_start(void) {
    xTaskCreate(key_task, "bridge_keys", 8192, NULL, 5, NULL);  // 栈加深：中键长按会在本任务里同步开配网 AP
    xTaskCreate(main_task, "bridge_main", 8192, NULL, 5, NULL);
}

int bridge_app_volume(void) {
    return g_volume;
}
