#include "PluginProcessor.h"
#include "PluginEditor.h"

namespace
{
juce::String u8 (const char* s) { return juce::String (juce::CharPointer_UTF8 (s)); }
} // namespace

juce::AudioProcessorValueTreeState::ParameterLayout VcabLevelProcessor::createLayout()
{
    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    for (const auto& p : vcab::level::paramTable())
    {
        const juce::ParameterID id { p.key, 1 };
        const bool automatable = vcab::level::isAutomatable (p.id);
        switch (p.type)
        {
            case vcab::level::ParamType::real:
            {
                juce::NormalisableRange<float> range (p.minValue, p.maxValue, p.step);
                if (p.skewCentre > 0.0f)
                    range.setSkewForCentre (p.skewCentre);
                const auto unit = u8 (p.unit);
                const int decimals = p.step >= 1.0f ? 0 : (p.step < 0.1f ? 2 : 1);
                const bool hz = juce::String (p.unit) == "Hz";
                const bool ratio = juce::String (p.unit) == ":1";
                const bool signedValue = p.minValue < 0.0f && p.maxValue > 0.0f; // ゲインは + を付ける
                layout.add (std::make_unique<juce::AudioParameterFloat> (
                    id, u8 (p.name), range, p.defaultValue,
                    juce::AudioParameterFloatAttributes().withAutomatable (automatable).withLabel (unit).withStringFromValueFunction (
                        [decimals, unit, hz, ratio, signedValue] (float v, int)
                        {
                            if (ratio)
                                return juce::String (v, decimals) + ":1";
                            // 1kHz 以上は kHz で出す（打ち込みは Hz の数で読む）
                            if (hz && v >= 1000.0f)
                                return juce::String (v / 1000.0f, 2) + " kHz";
                            const auto number = juce::String (v, decimals);
                            return ((v > 0.0f && signedValue) ? "+" : "") + number + " " + unit;
                        })
                        .withValueFromStringFunction ([hz] (const juce::String& text)
                        {
                            const float v = text.getFloatValue();
                            return hz && text.containsIgnoreCase ("k") ? v * 1000.0f : v;
                        })));
                break;
            }
            case vcab::level::ParamType::toggle:
                layout.add (std::make_unique<juce::AudioParameterBool> (
                    id, u8 (p.name), p.defaultValue >= 0.5f, juce::AudioParameterBoolAttributes().withAutomatable (automatable)));
                break;
            case vcab::level::ParamType::choice:
            {
                juce::StringArray choices;
                for (const auto* c : p.choices)
                    choices.add (u8 (c));
                layout.add (std::make_unique<juce::AudioParameterChoice> (
                    id, u8 (p.name), choices, static_cast<int> (p.defaultValue), juce::AudioParameterChoiceAttributes().withAutomatable (automatable)));
                break;
            }
        }
    }
    return layout;
}

VcabLevelProcessor::VcabLevelProcessor()
    : AudioProcessor (BusesProperties()
                          .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                          .withOutput ("Output", juce::AudioChannelSet::stereo(), true)),
      apvts (*this, nullptr, "VcabLevel", createLayout())
{
    for (const auto& p : vcab::level::paramTable())
        params[static_cast<size_t> (p.id)] = apvts.getParameter (p.key);
    startTimerHz (20);
}

VcabLevelProcessor::~VcabLevelProcessor()
{
    stopTimer();
}

void VcabLevelProcessor::timerCallback()
{
    // 先読みを切り替えると遅延が変わるので、ホストに伝え直す
    const int latency = engineLatency.load();
    if (latency != getLatencySamples())
        setLatencySamples (latency);
}

bool VcabLevelProcessor::isBusesLayoutSupported (const BusesLayout& layouts) const
{
    const auto in = layouts.getMainInputChannelSet();
    const auto out = layouts.getMainOutputChannelSet();
    const auto ok = [] (const juce::AudioChannelSet& s) { return s == juce::AudioChannelSet::mono() || s == juce::AudioChannelSet::stereo(); };
    return ok (in) && ok (out);
}

double VcabLevelProcessor::getTailLengthSeconds() const
{
    constexpr double kLatencyTail = 0.01;
    if (value (vcab::level::P::reverbOn) < 0.5f)
        return kLatencyTail;
    return kLatencyTail + 0.001 * value (vcab::level::P::reverbPredelay) + value (vcab::level::P::reverbTime);
}

vcab::level::Settings VcabLevelProcessor::currentSettings() const
{
    std::array<float, vcab::level::kNumParams> v {};
    for (int i = 0; i < vcab::level::kNumParams; ++i)
        v[static_cast<size_t> (i)] = value (static_cast<vcab::level::P> (i));
    return vcab::level::Settings::fromValues (v);
}

void VcabLevelProcessor::prepareToPlay (double sampleRate, int samplesPerBlock)
{
    currentSampleRate.store (sampleRate);
    const int block = juce::jmax (samplesPerBlock, 16);
    engine.setSettings (currentSettings());
    engine.prepare (sampleRate, block);
    mono.assign (static_cast<size_t> (block), 0.0f);
    engineLatency.store (engine.latency());
    setLatencySamples (engine.latency()); // リミッターの先読みがオンなら 1ms、オフなら 0（2 章）
}

void VcabLevelProcessor::processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;
    const int total = buffer.getNumSamples();
    if (total == 0 || mono.empty())
        return;

    const auto settings = currentSettings();
    engine.setSettings (settings);
    engineLatency.store (engine.latency());

    // prepareToPlay で申告されたより大きな塊が来たときは、mono の大きさごとに区切る（音の処理のスレッドで確保しないように）
    const int step = static_cast<int> (mono.size());
    for (int start = 0; start < total; start += step)
    {
        const int n = std::min (step, total - start);
        mixToMono (buffer, start, n, static_cast<int> (settings.inputChannel));
        engine.process (mono.data(), n);
        for (int ch = 0; ch < buffer.getNumChannels(); ++ch)
            buffer.copyFrom (ch, start, mono.data(), n);
    }
}

void VcabLevelProcessor::mixToMono (const juce::AudioBuffer<float>& buffer, int start, int n, int choice)
{
    // 入力チャンネルを選ぶ（マイクが 2ch 側に入っているオーディオインターフェースもあるため。VcabDenoise 1.2.5 と同じ）
    // choice: 0 = 自動、1 = 1ch、2 = 2ch、3 = 平均
    const int numIn = getTotalNumInputChannels();
    auto* out = mono.data();
    if (numIn <= 0)
    {
        std::fill (out, out + n, 0.0f);
        return;
    }
    const float* in[2] = { buffer.getReadPointer (0, start), buffer.getReadPointer (numIn >= 2 ? 1 : 0, start) };
    if (numIn < 2 || choice == 1)
    {
        std::copy (in[0], in[0] + n, out);
        return;
    }
    if (choice == 2)
    {
        std::copy (in[1], in[1] + n, out);
        return;
    }
    if (choice == 3)
    {
        for (int i = 0; i < n; ++i)
            out[i] = 0.5f * (in[0][i] + in[1][i]);
        return;
    }

    // 自動: 大きいほうを使う。各チャンネルの音量を 0.3 秒でならし、もう片方が 2 秒続けて 6dB 以上大きいと、10ms でつないで切り替える
    // （VcabDenoise・VcabShift と同じ形）
    const double fs = getSampleRate();
    const float a = static_cast<float> (std::exp (-n / (kAutoSmoothSeconds * fs)));
    for (int c = 0; c < 2; ++c)
    {
        double e = 0.0;
        for (int i = 0; i < n; ++i)
            e += static_cast<double> (in[c][i]) * in[c][i];
        autoPower[c] = a * autoPower[c] + (1.0f - a) * static_cast<float> (e / n);
    }
    const int other = 1 - autoChannel;
    if (autoPower[other] > autoPower[autoChannel] * kAutoSwitchRatio && autoPower[other] > 1.0e-10f)
    {
        otherLouderFor += n;
        if (otherLouderFor >= kAutoSwitchSeconds * fs)
        {
            autoPrev = autoChannel;
            autoChannel = other;
            autoFade = 0.0f;
            otherLouderFor = 0;
        }
    }
    else
        otherLouderFor = 0;

    const float fadeStep = static_cast<float> (1.0 / (kAutoFadeSeconds * fs));
    for (int i = 0; i < n; ++i)
    {
        if (autoFade < 1.0f)
        {
            out[i] = autoFade * in[autoChannel][i] + (1.0f - autoFade) * in[autoPrev][i];
            autoFade = std::min (1.0f, autoFade + fadeStep);
        }
        else
            out[i] = in[autoChannel][i];
    }
    usedInputChannel.store (autoChannel);
}

juce::AudioProcessorEditor* VcabLevelProcessor::createEditor()
{
    return new VcabLevelEditor (*this);
}

void VcabLevelProcessor::resetAllParameters()
{
    // 入力チャンネルは環境（オーディオインターフェース）に合わせた設定なので、戻さない
    for (const auto& p : vcab::level::paramTable())
    {
        if (vcab::level::isUiSetting (p.id))
            continue;
        // ホストに 1 回の操作として伝える（オートメーションの書き込みや元に戻すで、値が飛ばないように）
        auto* ranged = param (p.id);
        ranged->beginChangeGesture();
        ranged->setValueNotifyingHost (ranged->getDefaultValue());
        ranged->endChangeGesture();
    }
}

void VcabLevelProcessor::getStateInformation (juce::MemoryBlock& destData)
{
    if (auto xml = apvts.copyState().createXml())
        copyXmlToBinary (*xml, destData);
}

void VcabLevelProcessor::setStateInformation (const void* data, int sizeInBytes)
{
    if (auto xml = getXmlFromBinary (data, sizeInBytes))
        if (xml->hasTagName (apvts.state.getType()))
            apvts.replaceState (juce::ValueTree::fromXml (*xml));
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new VcabLevelProcessor();
}
