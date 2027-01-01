// リミッター（6 章）。先読み 1ms（なしも選べる。下の「先読みなし」）。点と点の間の山（4 倍に補間して探す）も含めて、上限を超えないように下げる。
//
// 作り（標本の番号 n は、いま入った音）:
//   1. 点と点の間の山: k = n − D の標本のまわりを 4 倍に補間して山 p[k] を求める（補間に k + 16 まで使うので D = 16）。
//   2. 必要な倍率 r[k] = min(1, 上限 / p[k])。
//   3. 直近 W 個の r の最小値 h を取り、戻りだけをリリースでならす（下げるのは即座）。
//   4. それを W 個の移動平均でならした値 g を、L = D + W − 1 だけ遅らせた音にかける。
//      g[n] は r[n − L] 以下になる（移動平均の W 個のどれもが、r[n − L] を含む窓の最小値なので）。
//      なので、山は必ず上限に収まり、その手前の W 個（約 1ms）で直線的に下がる。
// 補間の省略: 補間に使う 32 標本がどれも「上限 ÷ 補間の係数の絶対値の和」より小さいとき、補間した山も上限より小さいことが
//   決まっているので、補間を計算しない（r = 1 は変わらない。出る音は省略しないときとビット単位で同じ）。
//   声は上限に届かない時間がほとんどなので、重い補間（1 標本あたり 96 回の掛けて足す）の大半を省ける。
//
// 先読みなし（遅延 0。6 章）: 上の処理と並べていつも動かし、どちらを使うかは Engine が選ぶ（切り替えですぐに効くように）。
//   いま入った標本の倍率 min(1, 上限 / |x|) まで即座に下げ、戻りをリリースでならす。標本は必ず上限に収まる。
//   点と点の間の山は 16 標本あとにしか分からないので、分かった時点の r（上の 2）まで下げる。
//   続く音の山はこれで収まるが、出だしの山は上限を越えうる。
#pragma once

#include "../Params.h"

#include <cstdint>
#include <vector>

namespace vcab::level
{

class Limiter
{
public:
    static constexpr int kDetectDelay = 16;  // D: 補間に使う先の標本の数（= kTaps / 2）
    static constexpr int kTaps = 32;         // 補間のタップ数（1 つの位相あたり。48kHz のとき、20kHz まで誤差 0.01dB 以下）
    static constexpr int kPhases = 3;        // 点と点の間の 3 か所（1/4、2/4、3/4）

    // 1 標本分の結果。先読みあり（delayed × gainAhead）と、先読みなし（入れた音 × gainNow）の両方を返す
    struct Output
    {
        float delayed;   // L だけ遅れた音
        float gainAhead; // delayed にかける倍率（0〜1）
        float gainNow;   // 入れた音（遅らせない）にかける倍率（0〜1）
    };

    // 準備（音の処理のスレッドの外で呼ぶ）
    void prepare (double fs);
    void setSettings (const LimiterSettings& s);
    void reset();
    int latency() const { return lookaheadSamples; } // 先読みありのときの遅延 L（先読みなしは 0）

    // ゲイン後の音を 1 標本入れる
    Output next (float x);

private:
    double fs = 48000.0;
    LimiterSettings settings;
    float ceilingLin = 0.7f;
    float releaseCoef = 0.99f;

    int lookaheadSamples = 48; // L
    int window = 33;           // W

    // 音の輪（遅延と補間の両方に使う）。補間の 32 標本を折り返さずに読めるよう、頭の kTaps 個を末尾にも書く
    std::vector<float> ring;
    int ringMask = 0;
    int64_t pos = 0;

    float coeffs[kPhases][kTaps] {};
    float coeffsAbsSum = 1.0f; // 3 つの位置の係数の絶対値の和の最大
    float prevInterval = 0.0f; // 1 つ前の区間（k − 1 と k の間）の山

    // 補間の省略（先頭の説明）。quietLin 以下の標本が kTaps 個続いたら省く
    float quietLin = 0.0f;
    int64_t lastLoud = 0; // quietLin を超えた最後の標本の番号

    // 直近 W 個の最小値（単調な列。番号と値）
    std::vector<int64_t> dqIndex;
    std::vector<float> dqValue;
    int dqHead = 0, dqSize = 0;

    float held = 1.0f;    // 3 の値（戻りをならしたもの）
    float heldNow = 1.0f; // 先読みなしの倍率

    // 移動平均
    std::vector<float> box;
    int boxPos = 0;
    double boxSum = 0.0;

    // 山を上限に収める倍率
    float requiredGain (float peak) const { return peak > ceilingLin ? ceilingLin / peak : 1.0f; }
    // 下げるのは即座、戻すのはリリースでならす（need 以下に保つ）
    float follow (float current, float need) const { return need < current ? need : need + (current - need) * releaseCoef; }
    float sampleAt (int64_t index) const { return ring[static_cast<size_t> (index & ringMask)]; }
};

} // namespace vcab::level
