#include "fishing_detector.h"

#include <math.h>
#include <string.h>

// 本底收敛速度：每块向当前值靠 1/32。16ms 一块 → 时间常数约 0.5s。
// 太快会被持续的提示音拉高（变成永不触发），太慢则改音量后长时间不跟手。
#define BASE_LEAK_SHIFT 5

// 多频段自动模式的默认频段：覆盖 WoW 各版本咬钩音的主频范围
// （老版本约 800~1200Hz 的"叮"，新版本偏 1500~2500Hz 的"扑通"水花）。
static const float kAutoBands[FISHING_MAX_BANDS] = {
    700.0f, 900.0f, 1200.0f, 1600.0f, 2000.0f, 2600.0f,
};

static float coeff_for(float freq_hz, float sr) {
    return 2.0f * cosf(2.0f * (float)M_PI * freq_hz / sr);
}

FishingDetector::FishingDetector() {
    memset(&cfg_, 0, sizeof(cfg_));
    cfg_.sample_rate_hz = 16000.0f;
    cfg_.block_samples = 256;
    cfg_.target_hz = 0.0f;          // 默认多频段自动模式
    cfg_.tone_floor = 0.002f;
    cfg_.rms_floor = 0.0015f;
    cfg_.k_tone = 4.0f;
    cfg_.k_rms = 3.0f;
    cfg_.hold_blocks = 2;
    cfg_.cooldown_ms = 700;
    cfg_.scan_bands_hz = 0;
    memset(&stats_, 0, sizeof(stats_));
    n_bands_ = 1;
    band_hz_[0] = 1000.0f;
    coeff_target_ = coeff_for(1000.0f, cfg_.sample_rate_hz);
    cooldown_left_ms_ = 0.0f;
}

void FishingDetector::Configure(const FishingDetectorConfig& cfg) {
    cfg_ = cfg;
    if (cfg_.sample_rate_hz <= 0) cfg_.sample_rate_hz = 16000.0f;
    if (cfg_.block_samples <= 0) cfg_.block_samples = 256;
    if (cfg_.hold_blocks < 1) cfg_.hold_blocks = 1;

    // 频段表：target_hz > 0 就是单频点，<= 0 用内置多频段表
    if (cfg_.target_hz > 0.0f) {
        n_bands_ = 1;
        band_hz_[0] = cfg_.target_hz;
    } else {
        n_bands_ = FISHING_MAX_BANDS;
        for (int i = 0; i < n_bands_; i++) band_hz_[i] = kAutoBands[i];
    }
    // 超过奈奎斯特的频段直接砍掉（不改采样率的前提下）
    float nyq = cfg_.sample_rate_hz * 0.5f;
    int n = 0;
    for (int i = 0; i < n_bands_; i++) {
        if (band_hz_[i] > 100.0f && band_hz_[i] < nyq - 100.0f) {
            band_hz_[n] = band_hz_[i];
            n++;
        }
    }
    n_bands_ = n > 0 ? n : 1;
    if (n == 0) band_hz_[0] = 1000.0f;

    for (int i = 0; i < n_bands_; i++) {
        band_coeff_[i] = coeff_for(band_hz_[i], cfg_.sample_rate_hz);
        band_base_[i] = 0.0f;
        band_tone_[i] = 0.0f;
    }
    coeff_target_ = band_coeff_[0];
    ResetBaseline();
}

void FishingDetector::ResetBaseline() {
    stats_.tone_base = 0.0f;
    stats_.rms_base = 0.0f;
    stats_.consecutive = 0;
    stats_.armed = false;
    for (int i = 0; i < FISHING_MAX_BANDS; i++) band_base_[i] = 0.0f;
}

float FishingDetector::Goertzel(const int16_t* pcm, size_t n, float freq_hz) const {
    if (n == 0) {
        return 0.0f;
    }
    float coeff = coeff_for(freq_hz, cfg_.sample_rate_hz);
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

float FishingDetector::BandTone(const int16_t* pcm, size_t n, int band) const {
    const float coeff = band_coeff_[band];
    float s1 = 0.0f, s2 = 0.0f;
    for (size_t i = 0; i < n; i++) {
        float x = (float)pcm[i] / 32768.0f;
        float s = x + coeff * s1 - s2;
        s2 = s1;
        s1 = s;
    }
    float power = s1 * s1 + s2 * s2 - coeff * s1 * s2;
    if (power < 0.0f) power = 0.0f;
    return sqrtf(power) / (float)n;
}

void FishingDetector::UpdateBaseline(float rms, bool triggered) {
    if (triggered) {
        return;  // 触发期间冻结，否则一声"叮"会把本底抬上去导致后续漏检
    }
    float d_rms = rms - stats_.rms_base;
    stats_.rms_base += d_rms / (float)(1 << BASE_LEAK_SHIFT);
    if (stats_.rms_base < 0.0f) stats_.rms_base = 0.0f;

    for (int i = 0; i < n_bands_; i++) {
        float d = band_tone_[i] - band_base_[i];
        band_base_[i] += d / (float)(1 << BASE_LEAK_SHIFT);
        if (band_base_[i] < 0.0f) band_base_[i] = 0.0f;
    }
    // stats_ 里对外暴露的是一路"代表频段"（突起最强的那路）
    if (n_bands_ > 0) {
        int best = 0;
        for (int i = 1; i < n_bands_; i++) {
            if (band_tone_[i] > band_tone_[best]) best = i;
        }
        stats_.tone_base = band_base_[best];
    }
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

    // 各频段能量
    for (int i = 0; i < n_bands_; i++) {
        band_tone_[i] = BandTone(pcm, count, i);
    }

    // 找"相对本底突起最多"的那一路：比值高说明这一路明显超出它自己的安静水平
    int hot = 0;
    float hot_ratio = 0.0f;
    bool over = false;
    for (int i = 0; i < n_bands_; i++) {
        float base = band_base_[i] > cfg_.tone_floor ? band_base_[i] : cfg_.tone_floor;
        float ratio = band_tone_[i] / base;
        if (ratio > hot_ratio) { hot_ratio = ratio; hot = i; }
        if (band_tone_[i] > cfg_.tone_floor &&
            band_tone_[i] > cfg_.k_tone * band_base_[i]) {
            over = true;
        }
    }

    stats_.rms = rms;
    stats_.tone = band_tone_[hot];
    stats_.tone_base = band_base_[hot];
    stats_.hot_hz = band_hz_[hot];

    // 冷却计时：按块数折算，块时长固定所以不需要外部时钟。
    float block_ms = (float)count * 1000.0f / cfg_.sample_rate_hz;
    if (cooldown_left_ms_ > 0.0f) {
        cooldown_left_ms_ -= block_ms;
        stats_.armed = true;
    } else {
        cooldown_left_ms_ = 0.0f;
        stats_.armed = false;
    }

    // 总能量也要抬起来，避免"频点抖但整体很安静"的误触
    over = over && (rms > cfg_.rms_floor) && (rms > cfg_.k_rms * stats_.rms_base);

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

    UpdateBaseline(rms, fired);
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
