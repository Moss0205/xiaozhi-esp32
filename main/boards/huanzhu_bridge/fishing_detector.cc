#include "fishing_detector.h"

#include <math.h>
#include <string.h>

// 本底收敛速度：每块向当前值靠 1/32。16ms 一块 → 时间常数约 0.5s。
// 太快会被持续的提示音拉高（变成永不触发），太慢则改音量后长时间不跟手。
#define BASE_LEAK_SHIFT 5

FishingDetector::FishingDetector() {
    memset(&cfg_, 0, sizeof(cfg_));
    cfg_.sample_rate_hz = 16000.0f;
    cfg_.block_samples = 256;
    cfg_.target_hz = 1000.0f;
    cfg_.tone_floor = 0.002f;
    cfg_.k_tone = 4.0f;
    cfg_.k_rms = 3.0f;
    cfg_.hold_blocks = 2;
    cfg_.cooldown_ms = 700;
    cfg_.scan_bands_hz = 0;
    memset(&stats_, 0, sizeof(stats_));
    coeff_target_ = 2.0f * cosf(2.0f * (float)M_PI * cfg_.target_hz / cfg_.sample_rate_hz);
    cooldown_left_ms_ = 0.0f;
}

void FishingDetector::Configure(const FishingDetectorConfig& cfg) {
    cfg_ = cfg;
    if (cfg_.sample_rate_hz <= 0) cfg_.sample_rate_hz = 16000.0f;
    if (cfg_.block_samples <= 0) cfg_.block_samples = 256;
    if (cfg_.hold_blocks < 1) cfg_.hold_blocks = 1;
    if (cfg_.target_hz <= 0) cfg_.target_hz = 1000.0f;
    coeff_target_ = 2.0f * cosf(2.0f * (float)M_PI * cfg_.target_hz / cfg_.sample_rate_hz);
    ResetBaseline();
}

void FishingDetector::ResetBaseline() {
    stats_.tone_base = 0.0f;
    stats_.rms_base = 0.0f;
    stats_.consecutive = 0;
    stats_.armed = false;
}

float FishingDetector::Goertzel(const int16_t* pcm, size_t n, float freq_hz) const {
    if (n == 0) {
        return 0.0f;
    }
    // 用 coeff 递推形式，避免逐样本算三角函数
    float omega = 2.0f * (float)M_PI * freq_hz / cfg_.sample_rate_hz;
    float coeff = 2.0f * cosf(omega);
    float s1 = 0.0f, s2 = 0.0f;
    for (size_t i = 0; i < n; i++) {
        float x = (float)pcm[i] / 32768.0f;
        float s = x + coeff * s1 - s2;
        s2 = s1;
        s1 = s;
    }
    float power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    if (power < 0.0f) power = 0.0f;
    // 归一化到 0~1 量级：与块长无关，方便阈值跨 block_samples 复用
    return sqrtf(power) / (float)n;
}

void FishingDetector::UpdateBaseline(float tone, float rms, bool triggered) {
    if (triggered) {
        return;  // 触发期间冻结，否则一声"叮"会把本底抬上去导致后续漏检
    }
    float d_tone = tone - stats_.tone_base;
    float d_rms = rms - stats_.rms_base;
    stats_.tone_base += d_tone / (float)(1 << BASE_LEAK_SHIFT);
    stats_.rms_base += d_rms / (float)(1 << BASE_LEAK_SHIFT);
    if (stats_.tone_base < 0.0f) stats_.tone_base = 0.0f;
    if (stats_.rms_base < 0.0f) stats_.rms_base = 0.0f;
}

bool FishingDetector::Detect(const int16_t* pcm, size_t count) {
    if (pcm == nullptr || count < 32) {
        return false;
    }

    // 总能量
    double acc = 0.0;
    for (size_t i = 0; i < count; i++) {
        float x = (float)pcm[i] / 32768.0f;
        acc += (double)(x * x);
    }
    float rms = sqrtf((float)(acc / (double)count));

    // 目标频点能量（target 固定，用缓存的 coeff 走快路径）
    float tone;
    {
        float s1 = 0.0f, s2 = 0.0f;
        for (size_t i = 0; i < count; i++) {
            float x = (float)pcm[i] / 32768.0f;
            float s = x + coeff_target_ * s1 - s2;
            s2 = s1;
            s1 = s;
        }
        float power = s1 * s1 + s2 * s2 - coeff_target_ * s1 * s2;
        if (power < 0.0f) power = 0.0f;
        tone = sqrtf(power) / (float)count;
    }

    stats_.rms = rms;
    stats_.tone = tone;

    // 冷却计时：按块数折算，块时长固定所以不需要外部时钟。
    // 注意剩余量必须是成员变量 —— 写成 static 局部会让多个实例共享冷却状态。
    float block_ms = (float)count * 1000.0f / cfg_.sample_rate_hz;
    if (cooldown_left_ms_ > 0.0f) {
        cooldown_left_ms_ -= block_ms;
        stats_.armed = true;
    } else {
        cooldown_left_ms_ = 0.0f;
        stats_.armed = false;
    }

    bool over = (tone > cfg_.tone_floor) &&
                (tone > cfg_.k_tone * stats_.tone_base) &&
                (rms > cfg_.k_rms * stats_.rms_base);

    if (over) {
        stats_.consecutive++;
    } else {
        stats_.consecutive = 0;
    }

    bool fired = over && (stats_.consecutive >= cfg_.hold_blocks) && !stats_.armed;
    if (fired) {
        stats_.hits++;
        stats_.armed = true;
        cooldown_left_ms_ = (float)cfg_.cooldown_ms;
        stats_.consecutive = 0;
    }

    UpdateBaseline(tone, rms, fired);
    return fired;
}

int FishingDetector::SpectrumTop(const int16_t* pcm, size_t count,
                                 float* out_hz, float* out_mag, int max_out) {
    if (pcm == nullptr || count < 32 || out_hz == nullptr || out_mag == nullptr || max_out <= 0) {
        return 0;
    }
    int n_out = max_out > 5 ? 5 : max_out;
    for (int i = 0; i < n_out; i++) {
        out_hz[i] = 0.0f;
        out_mag[i] = 0.0f;
    }

    // 200Hz ~ min(4000Hz, 奈奎斯特-1) 每 50Hz 一格；16k 下约 77 格 × 256 样本
    float hi = cfg_.sample_rate_hz * 0.5f - 100.0f;
    if (hi > 4000.0f) hi = 4000.0f;
    for (float f = 200.0f; f <= hi; f += 50.0f) {
        float m = Goertzel(pcm, count, f);
        for (int i = 0; i < n_out; i++) {
            if (m > out_mag[i]) {
                for (int j = n_out - 1; j > i; j--) {
                    out_hz[j] = out_hz[j - 1];
                    out_mag[j] = out_mag[j - 1];
                }
                out_hz[i] = f;
                out_mag[i] = m;
                break;
            }
        }
    }
    return n_out;
}
