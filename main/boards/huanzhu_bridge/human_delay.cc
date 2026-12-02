#include "human_delay.h"

#include <stdlib.h>
#include <cmath>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_random.h"   // IDF 硬件 RNG（wifi/bt 使能时自动加熵）

namespace fishing {

// 与上次抽样的最小差值：避免出现"998, 1000, 999"这种来回贴着的假随机
static constexpr int MIN_GAP_BETWEEN_MS = 120;

static HumanDelayConfig s_cfg = {
    .min_ms = 350,
    .max_ms = 900,
    .long_tail_extra_max = 500,
    .long_tail_prob = 0.10f,
};
static int s_last = -1;          // 上次抽样值（用于强制间隔）
static bool s_seeded = false;

bool ValidateDelayConfig(HumanDelayConfig& cfg) {
    bool ok = true;
    if (cfg.min_ms < 0)   { cfg.min_ms = 0;     ok = false; }
    if (cfg.max_ms > 8000){ cfg.max_ms = 8000;  ok = false; }   // 8s 封顶
    if (cfg.max_ms < cfg.min_ms) { cfg.max_ms = cfg.min_ms; ok = false; }
    if (cfg.long_tail_extra_max < 0) { cfg.long_tail_extra_max = 0; ok = false; }
    if (cfg.long_tail_prob < 0.0f) { cfg.long_tail_prob = 0.0f; ok = false; }
    if (cfg.long_tail_prob > 0.5f) { cfg.long_tail_prob = 0.5f; ok = false; }
    return ok;
}

static uint32_t rand_u32() {
    // esp_random 在 wifi/bt 打开时由射频噪声供熵；纯蓝牙/纯无射频场景
    // 也会退化为基于内部振荡器的好种子，够用。
    return esp_random();
}

// [lo, hi] 均匀整数
static int rand_range(int lo, int hi) {
    if (hi <= lo) return lo;
    uint32_t span = (uint32_t)(hi - lo + 1);
    return lo + (int)(rand_u32() % span);
}

// 抽一个"三角分布 + 峰偏快侧"的基值（不含长尾）
static int draw_base(const HumanDelayConfig& cfg) {
    // 三角分布抽样：中点权重高。做法——抽两次均匀值取平均，
    // 两次均值分布就是三角（Irwin–Hall n=2），峰在区间中点。
    int half = (cfg.max_ms - cfg.min_ms) / 2;
    int a = rand_range(cfg.min_ms, cfg.max_ms);
    int b = rand_range(cfg.min_ms, cfg.max_ms);
    int base = (a + b) / 2;

    // 把峰值从"中点"挪得稍偏快侧：人类反应时直方图右拖（长尾在慢侧），
    // 峰值通常落在中点偏左（快侧）。做法：向 min 方向推约 14% 幅度。
    base -= half / 7;
    if (base < cfg.min_ms) base = cfg.min_ms;
    return base;
}

int SampleDelay(const HumanDelayConfig& cfg) {
    if (!s_seeded) {
        srand((unsigned)rand_u32());
        s_seeded = true;
    }

    int base = draw_base(cfg);

    // 与上次间隔强制 ≥ MIN_GAP_BETWEEN_MS：先拒抽（保持三角形状），
    // 6 次都抽不到合规值再沿"远离上次"的方向平移；平移也出界就认了。
    // 区间本身比 MIN_GAP 还窄时直接跳过这一步。
    if (s_last >= 0 && (cfg.max_ms - cfg.min_ms) >= MIN_GAP_BETWEEN_MS) {
        bool ok = false;
        for (int tries = 0; tries < 6; tries++) {
            int diff = base - s_last;
            if (diff < 0) diff = -diff;
            if (diff >= MIN_GAP_BETWEEN_MS) { ok = true; break; }
            base = draw_base(cfg);
        }
        if (!ok) {
            int diff = base - s_last;
            bool backward = diff < 0;
            if (diff < 0) diff = -diff;
            int shift = MIN_GAP_BETWEEN_MS - diff;
            if (backward) {
                if (base - shift >= cfg.min_ms) base -= shift;
            } else {
                if (base + shift <= cfg.max_ms) base += shift;
            }
        }
    }

    int total = base;

    // 长尾：小概率追加，模拟走神/手滑后的二次反应
    if (cfg.long_tail_extra_max > 0 &&
        ((float)rand_u32() / (float)UINT32_MAX) < cfg.long_tail_prob) {
        int extra = rand_range(cfg.long_tail_extra_max / 3, cfg.long_tail_extra_max);
        total += extra;
        if (total > cfg.max_ms + cfg.long_tail_extra_max) {
            total = cfg.max_ms + cfg.long_tail_extra_max;
        }
    }

    // 长尾有可能把 total 拉回到"上次值附近"：上次 800，这次 base 600（间隔 200 合规）
    // 再追加 150 长尾 → 750，间隔只剩 50 —— 又贴脸了。这种情况把总时长推到
    // 上次值 + MIN_GAP 以上（长尾只会变长，往上推是最自然的修正）。
    if (s_last >= 0) {
        int d = total - s_last;
        if (d < 0) d = -d;
        if (d < MIN_GAP_BETWEEN_MS) {
            int cap = cfg.max_ms + (cfg.long_tail_extra_max > 0 ? cfg.long_tail_extra_max : 0);
            total = s_last + MIN_GAP_BETWEEN_MS;
            if (total > cap) total = cap;
        }
    }

    s_last = total;
    return total;
}

void WaitSampled(int total_ms) {
    if (total_ms <= 0) return;

    // 分两段睡：主体 + 剩余。两段之间再"白噪声"抖一下（±30ms），
    // 让实际时长不是单次 sleep 的单一值，而是抽样+抖动的合成——
    // 若有人统计"抽样值 vs 实际建间隔"，这条能对不上账。
    // 抖动上限 30ms 远小于真人反应时本身的离散度，不会破坏区间语义。
    int main_part = (total_ms * 2) / 3;
    int rest_part = total_ms - main_part;
    int wiggle = rand_range(0, 60) - 30;      // -30..+30
    rest_part += wiggle;
    if (rest_part < 0) { main_part += rest_part; rest_part = 0; }
    if (main_part < 0) main_part = 0;

    if (main_part > 0) vTaskDelay(pdMS_TO_TICKS(main_part));
    if (rest_part > 0) vTaskDelay(pdMS_TO_TICKS(rest_part));
}

void WaitHumanLike(const HumanDelayConfig& cfg) {
    WaitSampled(SampleDelay(cfg));
}

void ResetDelayState() {
    s_last = -1;
    s_seeded = false;
}

}  // namespace fishing
