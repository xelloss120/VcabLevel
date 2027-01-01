#include "Engine.h"

#include <algorithm>
#include <cmath>

namespace vcab::level
{

namespace
{
constexpr double kMixSeconds = 0.010;   // オン/オフとバイパスの切り替え（VcabDenoise と同じ 10ms）
constexpr double kGainSeconds = 0.020;  // ゲインのつまみのならし（5 章）
constexpr double kFrameSeconds = 0.010; // 画面用の区切り
float toDb (float lin, float floorDb = -120.0f) { return lin > 0.0f ? std::max (floorDb, 20.0f * std::log10 (lin)) : floorDb; }
float target (bool on) { return on ? 1.0f : 0.0f; }
float ramp (float v, float t, float step) { return v + std::clamp (t - v, -step, step); }
// 段のつなぎ: 倍率 gain を、mix の割合だけ効かせる（0 で素通し）
float mixGain (float gain, float mix) { return 1.0f + (gain - 1.0f) * mix; }
// a から b へ移る（両端では、計算の丸めを入れずにそのままの値を返す）
float blend (float a, float b, float mix) { return mix <= 0.0f ? a : mix >= 1.0f ? b : a + (b - a) * mix; }
// 削り量（dB）を倍率にする。1e-7dB より小さいと倍率は float で 1 に丸まるので、pow を呼ばない（負荷を減らす。値は同じ）
float reductionToGain (float db) { return db < 1.0e-7f ? 1.0f : std::pow (10.0f, -db / 20.0f); }
} // namespace

void Engine::prepare (double sampleRate, int block)
{
    fs = sampleRate;
    maxBlock = std::max (block, 16);
    gate.prepare (fs);
    comp.prepare (fs);
    limiter.prepare (fs);
    reverb.prepare (fs);
    reverbIdle = true;
    dryRing.assign (static_cast<size_t> (limiter.latency() + 1), 0.0f);
    dryPos = 0;
    mixStep = static_cast<float> (1.0 / (kMixSeconds * fs));
    gainCoef = static_cast<float> (std::exp (-1.0 / (kGainSeconds * fs)));
    frameLength = std::max (1, static_cast<int> (std::lround (kFrameSeconds * fs)));
    frameFill = 0;
    frameInPeak = frameOutPeak = frameDetectPeak = 0.0f;
    frameGateMin = frameLimiterMin = 1.0f;
    frameComp = 0.0f;
    setSettings (settings);
    gateMix = target (settings.gate.on);
    compMix = target (settings.comp.on);
    reverbMix = target (settings.reverb.on);
    reverbLin = std::pow (10.0f, settings.reverb.levelDb / 20.0f);
    limiterMix = target (settings.limiter.on);
    lookaheadMix = target (settings.limiter.lookahead);
    bypassMix = target (settings.bypass);
    gainLin = settings.gain.on ? std::pow (10.0f, settings.gain.db / 20.0f) : 1.0f;
}

void Engine::setSettings (const Settings& s)
{
    settings = s;
    gate.setSettings (s.gate);
    comp.setSettings (s.comp);
    reverb.setSettings (s.reverb);
    limiter.setSettings (s.limiter);
}

void Engine::process (float* data, int n, const float* detect)
{
    // 準備した大きさより大きな塊は区切って処理する（ほかの 3 つと同じ形）
    for (int done = 0; done < n;)
    {
        const int len = std::min (n - done, maxBlock);
        processChunk (data + done, len, detect != nullptr ? detect + done : data + done);
        done += len;
    }
}

void Engine::processChunk (float* data, int n, const float* detect)
{
    const float gateTarget = target (settings.gate.on), compTarget = target (settings.comp.on);
    const float limiterTarget = target (settings.limiter.on), bypassTarget = target (settings.bypass);
    const float reverbTarget = target (settings.reverb.on), lookaheadTarget = target (settings.limiter.lookahead);
    const float gainTarget = settings.gain.on ? std::pow (10.0f, settings.gain.db / 20.0f) : 1.0f;
    const float reverbLevelTarget = std::pow (10.0f, settings.reverb.levelDb / 20.0f);

    // リバーブは、オフで鳴り終わったら止める（負荷を減らす）。次にオンにしたときは、止める前の響きを消してから始める
    if (reverbTarget > 0.0f && reverbIdle)
    {
        reverb.reset();
        reverbIdle = false;
    }
    const float ceilingLin = std::pow (10.0f, settings.limiter.ceiling / 20.0f);
    const int dryLen = static_cast<int> (dryRing.size());

    for (int i = 0; i < n; ++i)
    {
        const float x = data[i];
        gateMix = ramp (gateMix, gateTarget, mixStep);
        compMix = ramp (compMix, compTarget, mixStep);
        reverbMix = ramp (reverbMix, reverbTarget, mixStep);
        limiterMix = ramp (limiterMix, limiterTarget, mixStep);
        lookaheadMix = ramp (lookaheadMix, lookaheadTarget, mixStep);
        bypassMix = ramp (bypassMix, bypassTarget, mixStep);
        gainLin = gainTarget + (gainLin - gainTarget) * gainCoef;
        reverbLin = reverbLevelTarget + (reverbLin - reverbLevelTarget) * gainCoef;

        // 元の音（バイパス用）を遅延の分だけ遅らせる（先読みなしなら遅らせない）
        dryRing[static_cast<size_t> (dryPos)] = x;
        dryPos = dryPos + 1 == dryLen ? 0 : dryPos + 1;
        const float dry = blend (x, dryRing[static_cast<size_t> (dryPos)], lookaheadMix); // 輪のいちばん古い = L 標本前

        // ゲートの判定（入口の音。VcabOne の先読みのときは、別に渡された音）
        const float gateGain = mixGain (gate.next (detect[i]), gateMix);

        // コンプ → ゲイン → ゲートの開け閉め
        const float compDb = comp.next (x) * compMix;
        float y = x * reductionToGain (compDb) * gainLin * gateGain;

        // リバーブ（ゲートを通った声から響きを作って足す）
        if (! reverbIdle)
        {
            y += reverb.next (y) * reverbLin * reverbMix;
            if (reverbTarget == 0.0f && reverbMix == 0.0f)
                reverbIdle = true;
        }

        // リミッター。先読みあり（遅らせた音と、それにかける倍率）となし（遅らせない音と、その倍率）を、つなぎの割合で混ぜる
        const auto limited = limiter.next (y);
        const float gainAhead = mixGain (limited.gainAhead, limiterMix), gainNow = mixGain (limited.gainNow, limiterMix);
        y = blend (y * gainNow, limited.delayed * gainAhead, lookaheadMix);
        const float limiterGain = blend (gainNow, gainAhead, lookaheadMix); // 画面用
        if (settings.limiter.on) // 念のための頭打ち（ふつうは効かない）
            y = std::clamp (y, -ceilingLin, ceilingLin);

        // バイパス
        const float out = y + (dry - y) * bypassMix;
        data[i] = out;

        // 画面用
        frameInPeak = std::max (frameInPeak, std::abs (x));
        frameDetectPeak = std::max (frameDetectPeak, std::abs (detect[i]));
        frameOutPeak = std::max (frameOutPeak, std::abs (out));
        frameComp = std::max (frameComp, compDb);
        frameLimiterMin = std::min (frameLimiterMin, limiterGain);
        frameGateMin = std::min (frameGateMin, gateGain);
        if (++frameFill >= frameLength)
            finishFrame (comp.levelDb());
    }
}

void Engine::finishFrame (float rmsDb)
{
    MeterFrame f;
    f.inDb = toDb (frameInPeak);
    f.outDb = toDb (frameOutPeak);
    f.detectDb = toDb (frameDetectPeak);
    f.rmsDb = std::max (-120.0f, rmsDb);
    f.compDb = frameComp;
    f.limiterDb = -toDb (frameLimiterMin);
    f.gateDb = toDb (frameGateMin);
    meters.push (f);
    if (frameLog != nullptr)
        frameLog->push_back (f);
    frameFill = 0;
    frameInPeak = frameOutPeak = frameDetectPeak = 0.0f;
    frameGateMin = frameLimiterMin = 1.0f;
    frameComp = 0.0f;
}

} // namespace vcab::level
