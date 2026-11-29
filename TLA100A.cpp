// ============================================================================
// TLA100A.cpp — Summit Audio / Softube TLA-100A VST3 Plugin (Studio Reference)
// Features:
//  - 8x Oversampling (juce::dsp::Oversampling, Faktor 2^3 = 8)
//  - Phasenkohärenter Parallel-Mix (DelayLine gleicht Oversampling-Latenz aus)
//  - 100 % Realtime-Safe (keine Speicherallokationen in processBlock)
//  - Hybrid-Röhrentopologie: Pre-Opto Transienten-Sättigung + Post-Opto 12AX7 (Gain vor der Röhre)
//  - Opto-HF-Pre-Emphasis (+2.5 dB High-Shelf im Sidechain ab 3.2 kHz)
//  - Übertrager-Kontur (Subsonic-HP + LF-Kernsättigung + 19 kHz Sättigungs-Seidigkeit)
//  - Analoges Stereo-Cross-Linking (85% Link / 15% Dual-Mono + Toleranz)
//  - Fotorealistisches Custom-LookAndFeel (Bakelit-Knöpfe, Kippschalter,
//    VU-Skala -20..+3 dB, klickbare Skalenwerte 0..10, Presets, Power-Juwel)
// ============================================================================

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_dsp/juce_dsp.h>
#include <cmath>
#include <atomic>
#include <array>
#include <vector>

class TLA100AAudioProcessor : public juce::AudioProcessor
{
public:
    TLA100AAudioProcessor()
        : AudioProcessor(BusesProperties()
              .withInput("Input", juce::AudioChannelSet::stereo(), true)
              .withOutput("Output", juce::AudioChannelSet::stereo(), true)
              .withInput("Sidechain", juce::AudioChannelSet::stereo(), false)),
          apvts(*this, nullptr, "PARAMETERS", createParameterLayout()),
          oversampler(2, 3, juce::dsp::Oversampling<float>::filterHalfBandPolyphaseIIR, true),
          dryLatencyCompensation(256)
    {}

    bool isBusesLayoutSupported(const BusesLayout& layouts) const override
    {
        if (layouts.getMainOutputChannelSet() != juce::AudioChannelSet::mono()
            && layouts.getMainOutputChannelSet() != juce::AudioChannelSet::stereo())
            return false;

        if (layouts.getMainOutputChannelSet() != layouts.getMainInputChannelSet())
            return false;

        const auto& sc = layouts.getChannelSet(true, 1);
        if (!sc.isDisabled() && sc != juce::AudioChannelSet::mono() && sc != juce::AudioChannelSet::stereo())
            return false;

        return true;
    }

    static juce::AudioProcessorValueTreeState::ParameterLayout createParameterLayout()
    {
        std::vector<std::unique_ptr<juce::RangedAudioParameter>> p;
        p.push_back(std::make_unique<juce::AudioParameterFloat>("gainReduction", "Gain Reduction", juce::NormalisableRange<float>(0.0f, 10.0f, 0.01f), 5.2f));
        p.push_back(std::make_unique<juce::AudioParameterFloat>("gainScale", "Gain", juce::NormalisableRange<float>(0.0f, 10.0f, 0.01f), 2.5f));
        p.push_back(std::make_unique<juce::AudioParameterChoice>("attack", "Attack", juce::StringArray{ "Fast (180 us)", "Medium (15 ms)", "Slow (100 ms)" }, 1));
        p.push_back(std::make_unique<juce::AudioParameterChoice>("release", "Release", juce::StringArray{ "Fast (32 ms)", "Medium (300 ms)", "Slow (1.5 s)" }, 1));
        p.push_back(std::make_unique<juce::AudioParameterChoice>("meterMode", "Meter", juce::StringArray{ "Input", "Gain Reduction", "Output" }, 1));
        p.push_back(std::make_unique<juce::AudioParameterFloat>("saturation", "Saturation", juce::NormalisableRange<float>(0.0f, 100.0f, 0.5f), 35.0f));
        p.push_back(std::make_unique<juce::AudioParameterFloat>("mix", "Parallel Mix", juce::NormalisableRange<float>(0.0f, 100.0f, 0.5f), 100.0f));
        p.push_back(std::make_unique<juce::AudioParameterFloat>("lowCutHz", "Low-Cut Freq", juce::NormalisableRange<float>(0.0f, 600.0f, 1.0f, 0.55f), 0.0f));
        p.push_back(std::make_unique<juce::AudioParameterChoice>("lowCutTarget", "Low-Cut Target", juce::StringArray{ "Detector", "Input" }, 0));
        p.push_back(std::make_unique<juce::AudioParameterChoice>("scSource", "Sidechain Source", juce::StringArray{ "Internal", "External" }, 0));
        p.push_back(std::make_unique<juce::AudioParameterBool>("bypass", "Bypass", false));
        return { p.begin(), p.end() };
    }

    static float gainScaleToDb(float scaleVal) noexcept
    {
        // Laut Softube Manual: Position 2.5 entspricht exakt 0.0 dB Unity Gain (-6 dB bis +18 dB)
        if (scaleVal <= 2.5f)
            return ((scaleVal - 2.5f) / 2.5f) * 6.0f;
        return ((scaleVal - 2.5f) / 7.5f) * 18.0f;
    }

    void prepareToPlay(double sampleRate, int samplesPerBlock) override
    {
        baseSampleRate = sampleRate;
        const int osFactor = static_cast<int>(oversampler.getOversamplingFactor()); // 8
        oversampledRate = sampleRate * static_cast<double>(osFactor);

        oversampler.initProcessing(static_cast<size_t>(samplesPerBlock));
        oversampler.reset();

        const float exactLatency = oversampler.getLatencyInSamples();
        setLatencySamples(static_cast<int>(std::round(exactLatency)));

        // Phasenkohärenter Latenz-Ausgleich für den Dry-Pfad im Parallel-Mix (Mono & Stereo sicher)
        const auto activeChannels = static_cast<juce::uint32>(juce::jlimit(1, 2, getMainBusNumInputChannels()));
        juce::dsp::ProcessSpec spec { sampleRate, static_cast<juce::uint32>(samplesPerBlock), activeChannels };
        dryLatencyCompensation.prepare(spec);
        dryLatencyCompensation.reset();
        dryLatencyCompensation.setDelay(exactLatency);

        // Pre-Allokation aller Echtzeit-Puffer (100 % allocation-free in processBlock)
        const int maxBlock = juce::jmax(samplesPerBlock, 4096);
        preAllocatedDryBuffer.setSize(2, maxBlock, false, false, true);
        preAllocatedExtScOversampled.resize(static_cast<size_t>(maxBlock * osFactor), 0.0f);

        // Parameter-Smoothing (15 ms bei 8x Rate) gegen Zipper-Noise
        const double smoothSec = 0.015;
        smoothedThresholdDb.reset(oversampledRate, smoothSec);
        smoothedBaseRatio.reset(oversampledRate, smoothSec);
        smoothedMakeupLin.reset(oversampledRate, smoothSec);
        smoothedSatNorm.reset(oversampledRate, smoothSec);
        smoothedWetMix.reset(baseSampleRate, smoothSec);

        fastOptoEnvDb.fill(0.0f);
        slowOptoMemoryDb.fill(0.0f);
        rmsDetectorSq.fill(0.0f);
        dcBlockerX1.fill(0.0f);
        dcBlockerY1.fill(0.0f);
        hpLowPassState.fill(0.0f);
        scHpLowPassState.fill(0.0f);
        scHfShelfState.fill(0.0f);
        subTightLpState.fill(0.0f);
        subLfState.fill(0.0f);
        transformerAirLpState.fill(0.0f);
    }

    void releaseResources() override
    {
        oversampler.reset();
        dryLatencyCompensation.reset();
    }

    void processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;

        auto mainInOut = getBusBuffer(buffer, true, 0);
        auto sidechainIn = getBusBuffer(buffer, true, 1);

        const int numSamples = mainInOut.getNumSamples();
        const int numChannels = juce::jmin(2, mainInOut.getNumChannels());

        const float grControl    = apvts.getRawParameterValue("gainReduction")->load();
        const float gainScale    = apvts.getRawParameterValue("gainScale")->load();
        const int   attackIdx    = static_cast<int>(apvts.getRawParameterValue("attack")->load());
        const int   releaseIdx   = static_cast<int>(apvts.getRawParameterValue("release")->load());
        const float satPercent   = apvts.getRawParameterValue("saturation")->load();
        const float mixPercent   = apvts.getRawParameterValue("mix")->load();
        const float lowCutHz     = apvts.getRawParameterValue("lowCutHz")->load();
        const bool  lowCutInput  = apvts.getRawParameterValue("lowCutTarget")->load() > 0.5f;
        const bool  useExtSc     = (apvts.getRawParameterValue("scSource")->load() > 0.5f) && (sidechainIn.getNumChannels() > 0);
        const bool  isBypassed   = apvts.getRawParameterValue("bypass")->load() > 0.5f;

        smoothedThresholdDb.setTargetValue(-3.0f - (grControl * 3.1f));
        smoothedBaseRatio.setTargetValue(2.0f + (grControl * 0.26f));
        smoothedMakeupLin.setTargetValue(juce::Decibels::decibelsToGain(gainScaleToDb(gainScale)));
        smoothedSatNorm.setTargetValue(satPercent * 0.01f);
        smoothedWetMix.setTargetValue(mixPercent * 0.01f);

        float inSumSq = 0.0f;
        for (int ch = 0; ch < numChannels; ++ch)
        {
            const float* r = mainInOut.getReadPointer(ch);
            for (int i = 0; i < numSamples; ++i)
                inSumSq += r[i] * r[i];
        }
        const float inRms = std::sqrt(inSumSq / static_cast<float>(juce::jmax(1, numSamples * numChannels)));
        currentInputRms.store(inRms);

        if (isBypassed)
        {
            currentGainReductionDb.store(0.0f);
            currentSaturationDrive.store(0.0f);
            currentOutputRms.store(inRms);
            return;
        }

        // Dry-Kopie mit exakt angepasster Oversampling-Latenz für phasenkohärenten Parallel-Mix
        const int safeSamples = juce::jmin(numSamples, preAllocatedDryBuffer.getNumSamples());
        for (int ch = 0; ch < numChannels; ++ch)
        {
            const float* src = mainInOut.getReadPointer(ch);
            float* dst = preAllocatedDryBuffer.getWritePointer(ch);
            for (int i = 0; i < safeSamples; ++i)
            {
                dryLatencyCompensation.pushSample(ch, src[i]);
                dst[i] = dryLatencyCompensation.popSample(ch);
            }
        }

        // Externen Sidechain-Puffer lock-free auf 8x interpolieren
        const int osFactor = static_cast<int>(oversampler.getOversamplingFactor()); // 8
        const int osNumSamples = safeSamples * osFactor;
        if (useExtSc && static_cast<int>(preAllocatedExtScOversampled.size()) >= osNumSamples)
        {
            const int scChans = sidechainIn.getNumChannels();
            for (int i = 0; i < safeSamples; ++i)
            {
                const float s0 = (scChans > 1)
                    ? 0.5f * (sidechainIn.getSample(0, i) + sidechainIn.getSample(1, i))
                    : sidechainIn.getSample(0, i);
                const float s1 = (i + 1 < safeSamples)
                    ? ((scChans > 1) ? 0.5f * (sidechainIn.getSample(0, i + 1) + sidechainIn.getSample(1, i + 1)) : sidechainIn.getSample(0, i + 1))
                    : s0;
                for (int k = 0; k < osFactor; ++k)
                {
                    const float frac = static_cast<float>(k) / static_cast<float>(osFactor);
                    preAllocatedExtScOversampled[static_cast<size_t>(i * osFactor + k)] = s0 + (s1 - s0) * frac;
                }
            }
        }

        // 1. 8-FACHES UPSAMPLING
        juce::dsp::AudioBlock<float> inputBlock(mainInOut);
        juce::dsp::AudioBlock<float> osBlock = oversampler.processSamplesUp(inputBlock);

        // Exakte Zeitkonstanten aus dem Summit Audio TLA-100A Manual
        const float attackTimes[3]       = { 0.00018f, 0.0150f, 0.1000f }; // 180 µs / 15 ms / 100 ms
        const float releaseTimes[3]      = { 0.03200f, 0.3000f, 1.5000f }; // 32 ms / 300 ms / 1.5 s
        const float progDepWeights[3]    = { 0.10f,    0.25f,   0.45f   };

        const int safeAtkIdx = juce::jlimit(0, 2, attackIdx);
        const int safeRelIdx = juce::jlimit(0, 2, releaseIdx);

        const float atkCoeff = std::exp(-1.0f / (static_cast<float>(oversampledRate) * attackTimes[safeAtkIdx]));
        const float baseRelSec = releaseTimes[safeRelIdx];
        const float progWeight = progDepWeights[safeRelIdx];

        const float rmsCoeff = std::exp(-1.0f / (static_cast<float>(oversampledRate) * 0.0045f));
        const float slowMemAttack  = std::exp(-1.0f / (static_cast<float>(oversampledRate) * 0.420f));
        const float slowMemRelease = std::exp(-1.0f / (static_cast<float>(oversampledRate) * 2.900f));
        const float kneeWidthDb    = 16.0f;

        const float dcAlpha        = 1.0f - (2.0f * juce::MathConstants<float>::pi * 7.0f / static_cast<float>(oversampledRate));
        const float subTightAlpha  = std::exp(-2.0f * juce::MathConstants<float>::pi * 18.0f / static_cast<float>(oversampledRate));
        const float subLfAlpha     = std::exp(-2.0f * juce::MathConstants<float>::pi * 55.0f / static_cast<float>(oversampledRate));
        const float scShelfAlpha   = std::exp(-2.0f * juce::MathConstants<float>::pi * 3200.0f / static_cast<float>(oversampledRate));
        const float airLpAlpha     = std::exp(-2.0f * juce::MathConstants<float>::pi * 19000.0f / static_cast<float>(oversampledRate));
        const float channelDrift[2] = { 1.0f, 1.015f };

        const bool  lcActive = lowCutHz >= 15.0f;
        const float lcAlpha  = lcActive ? std::exp(-2.0f * juce::MathConstants<float>::pi * lowCutHz / static_cast<float>(oversampledRate)) : 0.0f;

        float maxGr = 0.0f;
        float maxSatDrive = 0.0f;
        const bool canUseExt = useExtSc && (static_cast<int>(preAllocatedExtScOversampled.size()) >= osNumSamples);

        // 2. DUAL-STAGE OPTO-KOMPRESSION + HYBRID-12AX7 RÖHRENSTUFE BEI 8x RATE
        for (int i = 0; i < osNumSamples; ++i)
        {
            const float thresholdDb  = smoothedThresholdDb.getNextValue();
            const float baseRatio    = smoothedBaseRatio.getNextValue();
            const float makeupLin    = smoothedMakeupLin.getNextValue();
            const float satNorm      = smoothedSatNorm.getNextValue();

            const float preDrive     = 1.0f + satNorm * 1.15f;
            const float postDrive    = 1.0f + satNorm * 3.85f;
            const float headroomTrim = 1.0f / (1.0f + satNorm * 0.68f);

            float sig[2] = { 0.0f, 0.0f };
            float det[2] = { 0.0f, 0.0f };

            for (int ch = 0; ch < numChannels; ++ch)
            {
                float s = osBlock.getSample(ch, i);
                float d = canUseExt ? preAllocatedExtScOversampled[static_cast<size_t>(i)] : s;

                subTightLpState[ch] = subTightAlpha * subTightLpState[ch] + (1.0f - subTightAlpha) * s;
                subLfState[ch]      = subLfAlpha * subLfState[ch] + (1.0f - subLfAlpha) * s;

                const float lfBand  = subLfState[ch] - subTightLpState[ch];
                const float lfDrive = 1.6f + satNorm * 2.0f;
                const float lfY     = lfBand * lfDrive + 0.22f * lfDrive * lfBand * lfBand;
                s = (s - subTightLpState[ch]) + (std::tanh(lfY) / lfDrive - lfBand);

                if (lcActive)
                {
                    if (lowCutInput)
                    {
                        hpLowPassState[ch] = lcAlpha * hpLowPassState[ch] + (1.0f - lcAlpha) * s;
                        s -= hpLowPassState[ch];
                    }
                    scHpLowPassState[ch] = lcAlpha * scHpLowPassState[ch] + (1.0f - lcAlpha) * d;
                    d -= scHpLowPassState[ch];
                }

                if (satNorm > 0.005f)
                {
                    const float pd = s * preDrive;
                    s = std::tanh(pd + 0.08f * pd * pd) / std::tanh(preDrive);
                    if (!canUseExt)
                        d = s;
                }

                scHfShelfState[ch] = scShelfAlpha * scHfShelfState[ch] + (1.0f - scShelfAlpha) * d;
                d += 0.33f * (d - scHfShelfState[ch]);

                sig[ch] = s;
                det[ch] = d;
            }

            float chanDetLin[2] = { 0.0f, 0.0f };
            for (int ch = 0; ch < numChannels; ++ch)
            {
                const float sq = det[ch] * det[ch];
                rmsDetectorSq[ch] = rmsCoeff * rmsDetectorSq[ch] + (1.0f - rmsCoeff) * sq;
                chanDetLin[ch] = 0.70f * std::sqrt(rmsDetectorSq[ch] + 1e-12f) + 0.30f * std::abs(det[ch]);
            }

            const float sharedStereoDet = (numChannels > 1)
                ? 0.5f * (chanDetLin[0] + chanDetLin[1])
                : chanDetLin[0];

            for (int ch = 0; ch < numChannels; ++ch)
            {
                const float linkedDet = (numChannels > 1)
                    ? (0.85f * sharedStereoDet + 0.15f * chanDetLin[ch])
                    : chanDetLin[0];

                const float inputDb = juce::Decibels::gainToDecibels(linkedDet, -96.0f);
                const float overshoot = inputDb - thresholdDb;
                const float effectiveRatio = baseRatio + juce::jlimit(0.0f, 1.8f, overshoot * 0.06f);
                const float slope = (1.0f / effectiveRatio) - 1.0f;

                float targetGrDb = 0.0f;
                if (overshoot > -kneeWidthDb * 0.5f && overshoot < kneeWidthDb * 0.5f)
                {
                    const float x = overshoot + kneeWidthDb * 0.5f;
                    targetGrDb = slope * (x * x) / (2.0f * kneeWidthDb);
                }
                else if (overshoot >= kneeWidthDb * 0.5f)
                {
                    targetGrDb = slope * overshoot;
                }

                const float desiredReductionDb = -targetGrDb;
                const float memCoeff = (desiredReductionDb > slowOptoMemoryDb[ch]) ? slowMemAttack : slowMemRelease;
                slowOptoMemoryDb[ch] = memCoeff * slowOptoMemoryDb[ch] + (1.0f - memCoeff) * desiredReductionDb;

                const float sCurveHold = 1.0f + 0.18f * std::tanh(fastOptoEnvDb[ch] * 0.15f);
                const float dynamicRelSec = baseRelSec * channelDrift[ch] * sCurveHold * (1.0f + progWeight * slowOptoMemoryDb[ch]);
                const float relCoeff = std::exp(-1.0f / (static_cast<float>(oversampledRate) * dynamicRelSec));
                const float envCoeff = (desiredReductionDb > fastOptoEnvDb[ch]) ? atkCoeff : relCoeff;
                fastOptoEnvDb[ch] = desiredReductionDb + envCoeff * (fastOptoEnvDb[ch] - desiredReductionDb);

                maxGr = std::max(maxGr, fastOptoEnvDb[ch]);
                const float grGain = juce::Decibels::decibelsToGain(-fastOptoEnvDb[ch]);
                float x = sig[ch] * grGain;

                if (satNorm > 0.005f)
                {
                    const float drive = postDrive * makeupLin;
                    const float d = x * drive;
                    maxSatDrive = std::max(maxSatDrive, std::abs(d));

                    const float asym = d + 0.14f * (d * d) - 0.03f * (d * d * d);
                    const float norm = std::tanh(drive);
                    const float saturated = (std::tanh(asym) / (norm > 0.001f ? norm : 1.0f)) * headroomTrim;

                    transformerAirLpState[ch] = airLpAlpha * transformerAirLpState[ch] + (1.0f - airLpAlpha) * saturated;
                    const float airTamed = saturated + satNorm * 0.25f * (transformerAirLpState[ch] - saturated);

                    const float dcClean = airTamed - dcBlockerX1[ch] + dcAlpha * dcBlockerY1[ch];
                    dcBlockerX1[ch] = airTamed;
                    dcBlockerY1[ch] = dcClean;
                    x = dcClean;
                }
                else
                {
                    x *= makeupLin;
                }

                osBlock.setSample(ch, i, x);
            }
        }

        // 3. 8-FACHES DOWNSAMPLING
        oversampler.processSamplesDown(inputBlock);

        // Phasenkohärenter Parallel-Mix (Dry/Wet) & Ausgangs-RMS
        float outSumSq = 0.0f;
        for (int i = 0; i < safeSamples; ++i)
        {
            const float wetMix = smoothedWetMix.getNextValue();
            const float dryMix = 1.0f - wetMix;

            for (int ch = 0; ch < numChannels; ++ch)
            {
                float* outPtr = mainInOut.getWritePointer(ch);
                const float* dryPtr = preAllocatedDryBuffer.getReadPointer(ch);
                const float y = dryMix * dryPtr[i] + wetMix * outPtr[i];
                outPtr[i] = y;
                outSumSq += y * y;
            }
        }

        currentGainReductionDb.store(maxGr);
        currentSaturationDrive.store(maxSatDrive);
        currentOutputRms.store(std::sqrt(outSumSq / static_cast<float>(juce::jmax(1, safeSamples * numChannels))));
    }

    // Studio-Presets direkt im Plugin anwendbar
    void applyStudioPreset(int presetIndex)
    {
        auto setParam = [this](const juce::String& id, float plainVal)
        {
            if (auto* param = apvts.getParameter(id))
                param->setValueNotifyingHost(param->convertTo0to1(plainVal));
        };

        switch (presetIndex)
        {
            case 1: // Vocal Leveling
                setParam("gainReduction", 5.6f); setParam("gainScale", 4.4f);
                setParam("attack", 1.0f); setParam("release", 1.0f);
                setParam("saturation", 30.0f); setParam("mix", 100.0f);
                setParam("lowCutHz", 90.0f); setParam("lowCutTarget", 0.0f);
                break;
            case 2: // Bass Glue
                setParam("gainReduction", 6.2f); setParam("gainScale", 4.6f);
                setParam("attack", 1.0f); setParam("release", 0.0f);
                setParam("saturation", 48.0f); setParam("mix", 100.0f);
                setParam("lowCutHz", 0.0f); setParam("lowCutTarget", 0.0f);
                break;
            case 3: // Drum Bus Smash
                setParam("gainReduction", 7.8f); setParam("gainScale", 5.2f);
                setParam("attack", 2.0f); setParam("release", 0.0f);
                setParam("saturation", 65.0f); setParam("mix", 55.0f);
                setParam("lowCutHz", 120.0f); setParam("lowCutTarget", 0.0f);
                break;
            case 4: // Warm Tube Preamp Only
                setParam("gainReduction", 0.0f); setParam("gainScale", 2.5f);
                setParam("attack", 1.0f); setParam("release", 1.0f);
                setParam("saturation", 75.0f); setParam("mix", 100.0f);
                setParam("lowCutHz", 0.0f); setParam("lowCutTarget", 0.0f);
                break;
            default: // Init / Default
                setParam("gainReduction", 5.2f); setParam("gainScale", 2.5f);
                setParam("attack", 1.0f); setParam("release", 1.0f);
                setParam("saturation", 35.0f); setParam("mix", 100.0f);
                setParam("lowCutHz", 0.0f); setParam("lowCutTarget", 0.0f);
                break;
        }
    }

    const juce::String getName() const override { return "Summit Audio TLA-100A"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0.0; }
    int getNumPrograms() override { return 5; }
    int getCurrentProgram() override { return currentProgramIdx; }
    void setCurrentProgram(int index) override { currentProgramIdx = index; applyStudioPreset(index); }
    const juce::String getProgramName(int index) override
    {
        static const char* names[] = { "Default Studio", "Vocal Leveling", "Bass Glue", "Drum Bus Smash", "Warm Tube Preamp" };
        return names[juce::jlimit(0, 4, index)];
    }
    void changeProgramName(int, const juce::String&) override {}
    void getStateInformation(juce::MemoryBlock& destData) override { if (auto xml = apvts.copyState().createXml()) copyXmlToBinary(*xml, destData); }
    void setStateInformation(const void* data, int sizeInBytes) override { if (auto xml = getXmlFromBinary(data, sizeInBytes)) apvts.replaceState(juce::ValueTree::fromXml(*xml)); }
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;

    juce::AudioProcessorValueTreeState apvts;
    std::atomic<float> currentGainReductionDb { 0.0f };
    std::atomic<float> currentInputRms        { 0.0f };
    std::atomic<float> currentOutputRms       { 0.0f };
    std::atomic<float> currentSaturationDrive { 0.0f };

private:
    int currentProgramIdx = 0;
    double baseSampleRate = 44100.0;
    double oversampledRate = 352800.0;
    juce::dsp::Oversampling<float> oversampler;
    juce::dsp::DelayLine<float, juce::dsp::DelayLineInterpolationTypes::Linear> dryLatencyCompensation;
    juce::AudioBuffer<float> preAllocatedDryBuffer;
    std::vector<float> preAllocatedExtScOversampled;

    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> smoothedThresholdDb;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> smoothedBaseRatio;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> smoothedMakeupLin;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> smoothedSatNorm;
    juce::SmoothedValue<float, juce::ValueSmoothingTypes::Linear> smoothedWetMix;

    std::array<float, 2> fastOptoEnvDb { 0.0f, 0.0f };
    std::array<float, 2> slowOptoMemoryDb { 0.0f, 0.0f };
    std::array<float, 2> rmsDetectorSq { 0.0f, 0.0f };
    std::array<float, 2> dcBlockerX1 { 0.0f, 0.0f };
    std::array<float, 2> dcBlockerY1 { 0.0f, 0.0f };
    std::array<float, 2> hpLowPassState { 0.0f, 0.0f };
    std::array<float, 2> scHpLowPassState { 0.0f, 0.0f };
    std::array<float, 2> scHfShelfState { 0.0f, 0.0f };
    std::array<float, 2> subTightLpState { 0.0f, 0.0f };
    std::array<float, 2> subLfState { 0.0f, 0.0f };
    std::array<float, 2> transformerAirLpState { 0.0f, 0.0f };
};

// ============================================================================
// FOTOREALISTISCHES LOOK & FEEL (BAKELIT-KNÖPFE & VERCHROMTE KIPPSCHALTER)
// ============================================================================
class TLA100ALookAndFeel : public juce::LookAndFeel_V4
{
public:
    void drawRotarySlider(juce::Graphics& g, int x, int y, int width, int height,
                          float sliderPosProportional, float rotaryStartAngle,
                          float rotaryEndAngle, juce::Slider&) override
    {
        const auto bounds = juce::Rectangle<float>(static_cast<float>(x), static_cast<float>(y),
                                                   static_cast<float>(width), static_cast<float>(height)).reduced(4.0f);
        const float radius = juce::jmin(bounds.getWidth(), bounds.getHeight()) * 0.5f;
        const auto centre = bounds.getCentre();
        const float angle = rotaryStartAngle + sliderPosProportional * (rotaryEndAngle - rotaryStartAngle);
        const bool isLargeKnob = radius > 42.0f;

        // 3D-Schlagschatten
        g.setColour(juce::Colours::black.withAlpha(0.50f));
        g.fillEllipse(centre.x - radius + 2.0f, centre.y - radius + 5.0f, radius * 2.0f, radius * 2.0f);

        // Äußerer geriffelter Bakelit-Körper
        juce::ColourGradient outerGrad(juce::Colour(0xff4a4f59), centre.x - radius * 0.4f, centre.y - radius * 0.5f,
                                       juce::Colour(0xff0b0c0f), centre.x + radius * 0.5f, centre.y + radius * 0.6f, true);
        g.setGradientFill(outerGrad);
        g.fillEllipse(centre.x - radius, centre.y - radius, radius * 2.0f, radius * 2.0f);

        // Feine Riffelung auf dem äußeren Ring
        g.setColour(juce::Colours::white.withAlpha(0.08f));
        const int numFlutes = isLargeKnob ? 24 : 16;
        for (int i = 0; i < numFlutes; ++i)
        {
            const float a = angle + (static_cast<float>(i) / static_cast<float>(numFlutes)) * juce::MathConstants<float>::twoPi;
            g.drawLine(centre.x + std::sin(a) * (radius * 0.76f), centre.y - std::cos(a) * (radius * 0.76f),
                       centre.x + std::sin(a) * (radius * 0.96f), centre.y - std::cos(a) * (radius * 0.96f), 1.2f);
        }

        // Innere Drehregler-Kappe
        const float capR = radius * 0.70f;
        juce::ColourGradient capGrad(juce::Colour(0xff383c45), centre.x - capR * 0.4f, centre.y - capR * 0.4f,
                                     juce::Colour(0xff14161b), centre.x + capR * 0.5f, centre.y + capR * 0.5f, true);
        g.setGradientFill(capGrad);
        g.fillEllipse(centre.x - capR, centre.y - capR, capR * 2.0f, capR * 2.0f);

        g.setColour(juce::Colours::white.withAlpha(0.22f));
        g.drawEllipse(centre.x - capR, centre.y - capR, capR * 2.0f, capR * 2.0f, 1.0f);

        // Zeigerstrich (weiß bei großen Reglern, gold bei Studio-Reglern)
        juce::Path pointer;
        const float pWidth = isLargeKnob ? 3.2f : 2.2f;
        const float pLen = radius * 0.86f;
        pointer.addRoundedRectangle(-pWidth * 0.5f, -pLen, pWidth, pLen * 0.65f, 1.2f);
        pointer.applyTransform(juce::AffineTransform::rotation(angle).translated(centre.x, centre.y));
        g.setColour(isLargeKnob ? juce::Colours::white : juce::Colour(0xfffbbf24));
        g.fillPath(pointer);
    }

    // Verchromter 3-Wege / 2-Wege Kippschalter statt ComboBox-Dropdown
    void drawComboBox(juce::Graphics& g, int width, int height, bool, int, int, int, int, juce::ComboBox& box) override
    {
        const auto area = juce::Rectangle<float>(0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height));
        const int numItems = juce::jmax(2, box.getNumItems());
        const int selIdx = juce::jmax(0, box.getSelectedItemIndex());

        // Wenn es ein Kippschalter auf der Frontplatte ist (2 oder 3 Stufen)
        if (numItems <= 3 && box.getName() != "PRESET_BOX")
        {
            const juce::Point<float> nutCenter(18.0f, area.getCentreY());
            const float nutR = 11.5f;

            // Sechskant-Überwurfmutter
            g.setColour(juce::Colours::black.withAlpha(0.45f));
            g.fillEllipse(nutCenter.x - nutR + 1.0f, nutCenter.y - nutR + 2.0f, nutR * 2.0f, nutR * 2.0f);
            juce::ColourGradient hexGrad(juce::Colour(0xfff3f4f6), nutCenter.x - nutR, nutCenter.y - nutR,
                                         juce::Colour(0xff4b5563), nutCenter.x + nutR, nutCenter.y + nutR, false);
            g.setGradientFill(hexGrad);
            g.fillEllipse(nutCenter.x - nutR, nutCenter.y - nutR, nutR * 2.0f, nutR * 2.0f);

            g.setColour(juce::Colour(0xff181a20));
            g.fillEllipse(nutCenter.x - 5.5f, nutCenter.y - 5.5f, 11.0f, 11.0f);

            // Verchromter Kippschalter-Hebel
            float batAngleDeg = 0.0f;
            if (numItems == 3)
                batAngleDeg = (selIdx == 0) ? -28.0f : (selIdx == 2 ? 28.0f : 0.0f);
            else
                batAngleDeg = (selIdx == 0) ? -24.0f : 24.0f;

            juce::Path bat;
            bat.addRoundedRectangle(-3.2f, -15.0f, 6.4f, 16.0f, 2.5f);
            bat.applyTransform(juce::AffineTransform::rotation(juce::degreesToRadians(batAngleDeg)).translated(nutCenter.x, nutCenter.y));

            juce::ColourGradient chromeGrad(juce::Colours::white, nutCenter.x - 6.0f, nutCenter.y - 14.0f,
                                            juce::Colour(0xff6b7280), nutCenter.x + 6.0f, nutCenter.y, false);
            g.setGradientFill(chromeGrad);
            g.fillPath(bat);

            // Stufen-Beschriftungen rechts daneben zeichnen
            const bool isDarkBg = box.getProperties().getWithDefault("darkBg", false);
            const float stepH = area.getHeight() / static_cast<float>(numItems);
            for (int i = 0; i < numItems; ++i)
            {
                const bool active = (i == selIdx);
                g.setFont(juce::Font(10.5f, active ? juce::Font::bold : juce::Font::plain));
                if (isDarkBg)
                    g.setColour(active ? juce::Colour(0xfffbbf24) : juce::Colours::grey);
                else
                    g.setColour(active ? juce::Colour(0xff78350f) : juce::Colour(0xff1f2329).withAlpha(0.55f));

                g.drawText(box.getItemText(i), 36, juce::roundToInt(i * stepH), width - 38, juce::roundToInt(stepH),
                           juce::Justification::centredLeft, true);
            }
            return;
        }

        // Preset-Box im Header
        g.setColour(juce::Colour(0xff1f232b));
        g.fillRoundedRectangle(area, 5.0f);
        g.setColour(juce::Colour(0xffd49b1a).withAlpha(0.6f));
        g.drawRoundedRectangle(area.reduced(0.5f), 5.0f, 1.0f);
    }

    void positionComboBoxText(juce::ComboBox& box, juce::Label& label) override
    {
        if (box.getName() == "PRESET_BOX")
        {
            label.setBounds(6, 0, box.getWidth() - 22, box.getHeight());
            label.setFont(juce::Font(11.5f, juce::Font::bold));
            label.setColour(juce::Label::textColourId, juce::Colour(0xfffbbf24));
        }
        else
        {
            label.setBounds(0, 0, 0, 0); // Text wird direkt im Kippschalter gerendert
        }
    }
};

// ============================================================================
// FOTOREALISTISCHER, PROPORTIONAL SKALIERBARER VST3 EDITOR (RECHTS UNTEN)
// ============================================================================
class TLA100AEditor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    static constexpr int kBaseWidth  = 1020;
    static constexpr int kBaseHeight = 390;

    explicit TLA100AEditor(TLA100AAudioProcessor& p)
        : AudioProcessorEditor(&p), processor(p)
    {
        setLookAndFeel(&customLnf);
        setResizable(true, true);
        setResizeLimits(static_cast<int>(kBaseWidth * 0.55), static_cast<int>(kBaseHeight * 0.55),
                        static_cast<int>(kBaseWidth * 1.65), static_cast<int>(kBaseHeight * 1.65));
        if (auto* constrainer = getConstrainer())
            constrainer->setFixedAspectRatio(static_cast<double>(kBaseWidth) / static_cast<double>(kBaseHeight));

        setupRotary(grSlider, 5.2);
        setupRotary(gainSlider, 2.5);
        setupRotary(satSlider, 35.0);
        setupRotary(mixSlider, 100.0);
        setupRotary(lowCutSlider, 0.0);

        addAndMakeVisible(attackBox);
        attackBox.addItemList({ "Fast (180 us)", "Med (15 ms)", "Slow (100 ms)" }, 1);
        addAndMakeVisible(releaseBox);
        releaseBox.addItemList({ "Fast (32 ms)", "Med (300 ms)", "Slow (1.5 s)" }, 1);
        addAndMakeVisible(meterBox);
        meterBox.addItemList({ "Input", "Gain Red.", "Output" }, 1);

        addAndMakeVisible(lowCutTargetBox);
        lowCutTargetBox.addItemList({ "Detector", "Input" }, 1);
        lowCutTargetBox.getProperties().set("darkBg", true);

        addAndMakeVisible(scSourceBox);
        scSourceBox.addItemList({ "SC: Int", "SC: Ext" }, 1);
        scSourceBox.getProperties().set("darkBg", true);

        addAndMakeVisible(presetBox);
        presetBox.setName("PRESET_BOX");
        presetBox.addItemList({ "Preset: Studio Init", "Preset: Vocal Leveling", "Preset: Bass Glue", "Preset: Drum Bus Smash", "Preset: Warm Tube Only" }, 1);
        presetBox.setSelectedId(1, juce::dontSendNotification);
        presetBox.onChange = [this]
        {
            const int idx = presetBox.getSelectedItemIndex();
            if (idx >= 0) processor.applyStudioPreset(idx);
        };

        grAttach     = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(processor.apvts, "gainReduction", grSlider);
        gainAttach   = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(processor.apvts, "gainScale", gainSlider);
        satAttach    = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(processor.apvts, "saturation", satSlider);
        mixAttach    = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(processor.apvts, "mix", mixSlider);
        lowCutAttach = std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(processor.apvts, "lowCutHz", lowCutSlider);

        atkAttach    = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(processor.apvts, "attack", attackBox);
        relAttach    = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(processor.apvts, "release", releaseBox);
        meterAttach  = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(processor.apvts, "meterMode", meterBox);
        lcTgtAttach  = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(processor.apvts, "lowCutTarget", lowCutTargetBox);
        scSrcAttach  = std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(processor.apvts, "scSource", scSourceBox);

        setSize(kBaseWidth, kBaseHeight);
        startTimerHz(60);
    }

    ~TLA100AEditor() override
    {
        setLookAndFeel(nullptr);
    }

    void mouseDown(const juce::MouseEvent& e) override
    {
        const float scale = static_cast<float>(getWidth()) / static_cast<float>(kBaseWidth);
        const juce::Point<float> p(e.x / scale, e.y / scale);

        // Klick auf Power-Juwel / Bypass-Schalter unten rechts auf der Frontplatte
        if (juce::Rectangle<float>(835.0f, 234.0f, 125.0f, 32.0f).contains(p))
        {
            if (auto* param = processor.apvts.getParameter("bypass"))
            {
                const bool current = param->getValue() > 0.5f;
                param->setValueNotifyingHost(current ? 0.0f : 1.0f);
            }
            return;
        }

        // Klickbare Skalenwerte (0..10) um Gain Reduction & Gain
        checkScaleRingClick(p, juce::Point<float>(405.0f, 118.0f), 78.0f, "gainReduction");
        checkScaleRingClick(p, juce::Point<float>(825.0f, 118.0f), 78.0f, "gainScale");
    }

    void paint(juce::Graphics& g) override
    {
        const float scale = static_cast<float>(getWidth()) / static_cast<float>(kBaseWidth);
        g.addTransform(juce::AffineTransform::scale(scale));

        // 1. Gebürstetes Aluminium-Chassis + 19"-Rack-Ohren
        juce::ColourGradient metalGrad(juce::Colour(0xffdce0e7), 0.0f, 0.0f,
                                       juce::Colour(0xff949ba7), 0.0f, 290.0f, false);
        g.setGradientFill(metalGrad);
        g.fillRect(0, 0, kBaseWidth, 290);

        drawRackEar(g, 0.0f, 34.0f);
        drawRackEar(g, kBaseWidth - 34.0f, 34.0f);

        // Charakteristische gold-gelbe Summit Audio Zierlinie
        g.setColour(juce::Colour(0xffd49b1a));
        g.fillRect(46, 15, kBaseWidth - 92, 3);

        // 2. Beleuchtetes VU-Meter (-20 bis +3 dB Skala + Glas-Reflexion)
        drawPhotorealisticVuMeter(g, juce::Rectangle<float>(50.0f, 34.0f, 260.0f, 162.0f));

        // 3. Regler-Beschriftungen & Skalenwerte (0 bis 10)
        g.setColour(juce::Colour(0xff181b20));
        g.setFont(juce::Font(12.5f, juce::Font::bold));
        g.drawText("GAIN REDUCTION", 330, 19, 150, 18, juce::Justification::centred);
        g.drawText("GAIN (2.5 = 0 dB)", 740, 19, 170, 18, juce::Justification::centred);

        drawScaleNumbers(g, juce::Point<float>(405.0f, 118.0f), 78.0f, false);
        drawScaleNumbers(g, juce::Point<float>(825.0f, 118.0f), 78.0f, true);

        // Live-Parameterwerte unter den großen Knöpfen
        const float grVal = processor.apvts.getRawParameterValue("gainReduction")->load();
        const float gVal  = processor.apvts.getRawParameterValue("gainScale")->load();
        const float gDb   = TLA100AAudioProcessor::gainScaleToDb(gVal);
        g.setFont(juce::Font(11.5f, juce::Font::bold));
        g.drawText(juce::String(grVal, 1), 375, 200, 60, 16, juce::Justification::centred);
        g.drawText(juce::String(gVal, 1) + " (" + (gDb >= 0.0f ? "+" : "") + juce::String(gDb, 1) + " dB)",
                   765, 200, 120, 16, juce::Justification::centred);

        // Kippschalter-Überschriften
        g.setFont(juce::Font(10.5f, juce::Font::bold));
        g.drawText("ATTACK", 535, 25, 130, 15, juce::Justification::left);
        g.drawText("RELEASE", 535, 95, 130, 15, juce::Justification::left);
        g.drawText("METER", 535, 165, 130, 15, juce::Justification::left);

        // Trennlinie & Summit Audio Typografie + Power-Juwel
        g.setColour(juce::Colours::black.withAlpha(0.18f));
        g.fillRect(48, 224, kBaseWidth - 96, 1);

        g.setColour(juce::Colour(0xff181b20));
        g.setFont(juce::Font(20.0f, juce::Font::bold));
        g.drawText("Summit Audio Inc.", 52, 237, 210, 26, juce::Justification::left);
        g.setColour(juce::Colour(0xff7a5808));
        g.setFont(juce::Font(14.0f, juce::Font::bold));
        g.drawText("TLA-100A TUBE LEVELING AMPLIFIER", 245, 241, 340, 22, juce::Justification::left);

        // Power-Juwel & Bypass-Button
        const bool isBypassed = processor.apvts.getRawParameterValue("bypass")->load() > 0.5f;
        g.setColour(juce::Colours::black.withAlpha(0.12f));
        g.fillRoundedRectangle(835.0f, 234.0f, 125.0f, 32.0f, 16.0f);
        if (!isBypassed)
        {
            g.setColour(juce::Colour(0xffff2222).withAlpha(0.45f));
            g.fillEllipse(843.0f, 238.0f, 24.0f, 24.0f);
            g.setColour(juce::Colour(0xffff3b3b));
        }
        else
        {
            g.setColour(juce::Colour(0xff4a1515));
        }
        g.fillEllipse(847.0f, 242.0f, 16.0f, 16.0f);
        g.setColour(juce::Colour(0xff181b20));
        g.setFont(juce::Font(11.5f, juce::Font::bold));
        g.drawText(isBypassed ? "BYPASS" : "POWER ON", 868, 240, 84, 20, juce::Justification::centredLeft);

        // 4. Untere Studio-Erweiterungsleiste
        g.setColour(juce::Colour(0xff181a20));
        g.fillRect(0, 290, kBaseWidth, 100);

        g.setColour(juce::Colour(0xfffbbf24));
        g.setFont(juce::Font(11.0f, juce::Font::bold));
        g.drawText("STUDIO EXTENSION", 46, 304, 150, 16, juce::Justification::left);
        g.setColour(juce::Colours::grey);
        g.setFont(juce::Font(10.5f, juce::Font::plain));
        g.drawText("8x Oversampled DSP", 46, 322, 150, 16, juce::Justification::left);

        g.setColour(juce::Colours::lightgrey);
        g.setFont(juce::Font(11.0f, juce::Font::bold));
        g.drawText("SATURATION", 215, 298, 105, 15, juce::Justification::centred);
        g.drawText("PARALLEL MIX", 355, 298, 105, 15, juce::Justification::centred);
        g.drawText("LOW-CUT (0-600Hz)", 495, 298, 130, 15, juce::Justification::centred);

        const float satVal = processor.apvts.getRawParameterValue("saturation")->load();
        const float mixVal = processor.apvts.getRawParameterValue("mix")->load();
        const float lcVal  = processor.apvts.getRawParameterValue("lowCutHz")->load();
        g.setColour(juce::Colour(0xfffbbf24));
        g.drawText(juce::String(juce::roundToInt(satVal)) + " %", 215, 370, 105, 14, juce::Justification::centred);
        g.drawText(juce::String(juce::roundToInt(mixVal)) + " %", 355, 370, 105, 14, juce::Justification::centred);
        g.drawText(lcVal < 15.0f ? "Off" : (juce::String(juce::roundToInt(lcVal)) + " Hz"), 495, 370, 130, 14, juce::Justification::centred);

        // Leuchtende Saturation-LED
        const float satDrive = processor.currentSaturationDrive.load();
        const bool satLit = !isBypassed && satDrive > 0.35f && satVal > 1.0f;
        if (satLit)
        {
            g.setColour(juce::Colour(0xfff59e0b).withAlpha(0.45f));
            g.fillEllipse(308.0f, 297.0f, 16.0f, 16.0f);
        }
        g.setColour(satLit ? juce::Colour(0xfffbbf24) : juce::Colour(0xff3a2a0c));
        g.fillEllipse(311.0f, 300.0f, 10.0f, 10.0f);
    }

    void resized() override
    {
        const float s = static_cast<float>(getWidth()) / static_cast<float>(kBaseWidth);
        auto b = [s](int x, int y, int w, int h)
        {
            return juce::Rectangle<int>(juce::roundToInt(x * s), juce::roundToInt(y * s),
                                        juce::roundToInt(w * s), juce::roundToInt(h * s));
        };

        grSlider.setBounds(b(345, 58, 120, 120));
        attackBox.setBounds(b(535, 42, 165, 46));
        releaseBox.setBounds(b(535, 112, 165, 46));
        meterBox.setBounds(b(535, 182, 165, 46));
        gainSlider.setBounds(b(765, 58, 120, 120));
        presetBox.setBounds(b(610, 237, 200, 26));

        satSlider.setBounds(b(240, 315, 54, 54));
        mixSlider.setBounds(b(380, 315, 54, 54));
        lowCutSlider.setBounds(b(533, 315, 54, 54));
        lowCutTargetBox.setBounds(b(665, 318, 130, 44));
        scSourceBox.setBounds(b(810, 318, 130, 44));
    }

private:
    void setupRotary(juce::Slider& s, double defaultVal)
    {
        s.setSliderStyle(juce::Slider::RotaryHorizontalVerticalDrag);
        s.setTextBoxStyle(juce::Slider::NoTextBox, false, 0, 0);
        s.setDoubleClickReturnValue(true, defaultVal);
        addAndMakeVisible(s);
    }

    void drawRackEar(juce::Graphics& g, float x, float w)
    {
        juce::ColourGradient earGrad(juce::Colour(0xffb8bec8), x, 0.0f, juce::Colour(0xff7f8691), x, 290.0f, false);
        g.setGradientFill(earGrad);
        g.fillRect(x, 0.0f, w, 290.0f);

        for (float sy : { 24.0f, 250.0f })
        {
            g.setColour(juce::Colour(0xff4b5563));
            g.fillEllipse(x + 8.0f, sy, 18.0f, 18.0f);
            g.setColour(juce::Colour(0xffd1d5db));
            g.fillEllipse(x + 9.0f, sy + 1.0f, 16.0f, 16.0f);
            g.setColour(juce::Colour(0xff1f2937));
            g.drawLine(x + 12.0f, sy + 5.0f, x + 22.0f, sy + 13.0f, 1.6f);
            g.drawLine(x + 22.0f, sy + 5.0f, x + 12.0f, sy + 13.0f, 1.6f);
        }
    }

    void drawPhotorealisticVuMeter(juce::Graphics& g, juce::Rectangle<float> vuRect)
    {
        g.setColour(juce::Colour(0xff121317));
        g.fillRoundedRectangle(vuRect, 10.0f);

        const auto inner = vuRect.reduced(8.0f);
        juce::ColourGradient dialGrad(juce::Colour(0xfffff6d6), inner.getCentreX(), inner.getBottom(),
                                      juce::Colour(0xffd8aa54), inner.getX(), inner.getY(), true);
        g.setGradientFill(dialGrad);
        g.fillRoundedRectangle(inner, 6.0f);

        // Skalen-Bogen (-20 bis +3 dB)
        const juce::Point<float> pivot(inner.getCentreX(), inner.getBottom() + 14.0f);
        const float arcR = 112.0f;

        juce::Path blackArc;
        blackArc.addCentredArc(pivot.x, pivot.y, arcR, arcR, 0.0f,
                               juce::degreesToRadians(-42.0f), juce::degreesToRadians(16.0f), true);
        g.setColour(juce::Colour(0xff1f1a14));
        g.strokePath(blackArc, juce::PathStrokeType(2.2f));

        juce::Path redArc;
        redArc.addCentredArc(pivot.x, pivot.y, arcR, arcR, 0.0f,
                             juce::degreesToRadians(16.0f), juce::degreesToRadians(34.0f), true);
        g.setColour(juce::Colour(0xffb91c1c));
        g.strokePath(redArc, juce::PathStrokeType(3.2f));

        const struct { float deg; const char* txt; bool red; } ticks[] = {
            { -42.0f, "-20", false }, { -26.0f, "-10", false }, { -14.0f, "-7", false },
            {  -3.0f, "-5",  false }, {   7.0f, "-3",  false }, {  16.0f, "0",  true  },
            {  25.0f, "+1",  true  }, {  34.0f, "+3",  true  }
        };

        g.setFont(juce::Font(9.5f, juce::Font::bold));
        for (const auto& t : ticks)
        {
            const float rad = juce::degreesToRadians(t.deg);
            g.setColour(t.red ? juce::Colour(0xffb91c1c) : juce::Colour(0xff1f1a14));
            g.drawLine(pivot.x + std::sin(rad) * (arcR - 5.0f), pivot.y - std::cos(rad) * (arcR - 5.0f),
                       pivot.x + std::sin(rad) * (arcR + 3.0f), pivot.y - std::cos(rad) * (arcR + 3.0f), 1.6f);
            g.drawText(t.txt,
                       juce::roundToInt(pivot.x + std::sin(rad) * (arcR + 13.0f) - 14.0f),
                       juce::roundToInt(pivot.y - std::cos(rad) * (arcR + 13.0f) - 7.0f),
                       28, 14, juce::Justification::centred);
        }

        g.setColour(juce::Colour(0xff292118));
        g.setFont(juce::Font(13.0f, juce::Font::bold));
        g.drawText("VU", juce::roundToInt(inner.getCentreX() - 20.0f), juce::roundToInt(inner.getY() + 62.0f), 40, 16, juce::Justification::centred);

        const int mode = static_cast<int>(processor.apvts.getRawParameterValue("meterMode")->load());
        const char* modeStr = (mode == 0) ? "INPUT LEVEL" : (mode == 2 ? "OUTPUT LEVEL" : "GAIN REDUCTION");
        g.setFont(juce::Font(8.5f, juce::Font::bold));
        g.drawText(modeStr, juce::roundToInt(inner.getCentreX() - 55.0f), juce::roundToInt(inner.getY() + 78.0f), 110, 14, juce::Justification::centred);

        // Nadelschatten & Nadel
        const float nRad = juce::degreesToRadians(smoothedNeedleDeg);
        const float sRad = juce::degreesToRadians(smoothedNeedleDeg + 1.8f);
        g.setColour(juce::Colour(0xff2d1905).withAlpha(0.28f));
        g.drawLine(pivot.x, pivot.y, pivot.x + std::sin(sRad) * (arcR + 4.0f), pivot.y - std::cos(sRad) * (arcR + 4.0f), 2.4f);

        g.setColour(juce::Colour(0xff14110e));
        g.drawLine(pivot.x, pivot.y, pivot.x + std::sin(nRad) * (arcR + 6.0f), pivot.y - std::cos(nRad) * (arcR + 6.0f), 2.0f);

        // Untere Nadelkappe & Glas-Reflexion
        g.setColour(juce::Colour(0xff18181b));
        g.fillEllipse(inner.getCentreX() - 16.0f, inner.getBottom() - 12.0f, 32.0f, 24.0f);

        juce::ColourGradient glassGrad(juce::Colours::white.withAlpha(0.35f), inner.getX(), inner.getY(),
                                       juce::Colours::transparentWhite, inner.getCentreX(), inner.getCentreY(), false);
        g.setGradientFill(glassGrad);
        g.fillRoundedRectangle(inner, 6.0f);
    }

    void drawScaleNumbers(juce::Graphics& g, juce::Point<float> centre, float radius, bool highlightUnity)
    {
        g.setFont(juce::Font(10.0f, juce::Font::bold));
        for (int i = 0; i <= 10; ++i)
        {
            const float val = (highlightUnity && i == 2) ? 2.5f : static_cast<float>(i);
            const float norm = val / 10.0f;
            const float angle = juce::degreesToRadians(-135.0f + norm * 270.0f);
            const float tx = centre.x + std::sin(angle) * radius;
            const float ty = centre.y - std::cos(angle) * radius;

            g.setColour((highlightUnity && i == 2) ? juce::Colour(0xff92400e) : juce::Colour(0xff1f2329));
            g.drawText((highlightUnity && i == 2) ? "2.5" : juce::String(i),
                       juce::roundToInt(tx - 12.0f), juce::roundToInt(ty - 7.0f), 24, 14, juce::Justification::centred);
        }
    }

    void checkScaleRingClick(juce::Point<float> clickPos, juce::Point<float> centre, float radius, const juce::String& paramId)
    {
        for (int i = 0; i <= 10; ++i)
        {
            const float val = (paramId == "gainScale" && i == 2) ? 2.5f : static_cast<float>(i);
            const float norm = val / 10.0f;
            const float angle = juce::degreesToRadians(-135.0f + norm * 270.0f);
            const juce::Point<float> tickPt(centre.x + std::sin(angle) * radius, centre.y - std::cos(angle) * radius);

            if (clickPos.getDistanceFrom(tickPt) < 13.0f)
            {
                if (auto* param = processor.apvts.getParameter(paramId))
                    param->setValueNotifyingHost(param->convertTo0to1(val));
                return;
            }
        }
    }

    void timerCallback() override
    {
        const int mode = static_cast<int>(processor.apvts.getRawParameterValue("meterMode")->load());
        float targetDeg = -42.0f;
        if (mode == 1)
        {
            const float grRatio = juce::jlimit(0.0f, 1.0f, processor.currentGainReductionDb.load() / 20.0f);
            targetDeg = 16.0f - grRatio * 58.0f;
        }
        else if (mode == 0)
        {
            const float inVu = juce::jlimit(0.0f, 1.0f, processor.currentInputRms.load() * 3.4f);
            targetDeg = -42.0f + inVu * 72.0f;
        }
        else
        {
            const float outVu = juce::jlimit(0.0f, 1.0f, processor.currentOutputRms.load() * 3.4f);
            targetDeg = -42.0f + outVu * 76.0f;
        }

        smoothedNeedleDeg += (targetDeg - smoothedNeedleDeg) * 0.24f;
        repaint();
    }

    TLA100AAudioProcessor& processor;
    TLA100ALookAndFeel customLnf;
    float smoothedNeedleDeg = -42.0f;

    juce::Slider grSlider, gainSlider, satSlider, mixSlider, lowCutSlider;
    juce::ComboBox attackBox, releaseBox, meterBox, lowCutTargetBox, scSourceBox, presetBox;

    std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment> grAttach, gainAttach, satAttach, mixAttach, lowCutAttach;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> atkAttach, relAttach, meterAttach, lcTgtAttach, scSrcAttach;
};

juce::AudioProcessorEditor* TLA100AAudioProcessor::createEditor() { return new TLA100AEditor(*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new TLA100AAudioProcessor(); }
