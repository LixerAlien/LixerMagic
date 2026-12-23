#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>

struct Def { const char* id; const char* name; float lo, hi, start; };
static const Def defs[] = {
    { "magic", "MAGIC %", 0, 100, 50 },
    { "hpf", "Low Cut Hz", 20, 200, 85 },      { "mud", "Mud dB", -9, 3, -2.5f },
    { "pres", "Presence dB", -6, 6, 2 },       { "air", "Air dB", -6, 8, 2.5f },
    { "deess", "De-Ess %", 0, 100, 35 },       { "thresh", "Comp Thr dB", -48, 0, -20 },
    { "ratio", "Ratio", 1, 10, 3.5f },         { "attack", "Attack ms", 0.5f, 50, 8 },
    { "release", "Release ms", 20, 400, 100 }, { "drive", "Warmth %", 0, 100, 15 },
    { "dtime", "Delay ms", 40, 600, 220 },     { "dmix", "Delay %", 0, 50, 8 },
    { "rsize", "Room %", 0, 100, 40 },         { "rmix", "Reverb %", 0, 50, 12 },
    { "out", "Output dB", -18, 12, 0 }
};

using Filter = juce::dsp::ProcessorDuplicator<juce::dsp::IIR::Filter<float>, juce::dsp::IIR::Coefficients<float>>;
using Coeffs = juce::dsp::IIR::ArrayCoefficients<float>;
using APVTS = juce::AudioProcessorValueTreeState;

struct LixerMagic : juce::AudioProcessor
{
    APVTS state { *this, nullptr, "LixerMagic", layout() };
    Filter lowCut, mud, presence, air;
    juce::dsp::LinkwitzRileyFilter<float> split;
    juce::dsp::Compressor<float> deEss, comp;
    juce::dsp::DelayLine<float, juce::dsp::DelayLineInterpolationTypes::Linear> delay;
    juce::dsp::Reverb reverb;
    juce::dsp::Gain<float> output;
    juce::dsp::Limiter<float> limiter;
    juce::SmoothedValue<float> delayTime;
    double rate = 44100.0;

    static APVTS::ParameterLayout layout()
    {
        APVTS::ParameterLayout l;
        for (auto& d : defs)
            l.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { d.id, 1 }, d.name,
                   juce::NormalisableRange<float> (d.lo, d.hi, 0.1f), d.start));
        return l;
    }

    LixerMagic() : AudioProcessor (BusesProperties()
        .withInput ("In", juce::AudioChannelSet::stereo())
        .withOutput ("Out", juce::AudioChannelSet::stereo())) {}

    float get (const char* id) const { return state.getRawParameterValue (id)->load(); }

    bool isBusesLayoutSupported (const BusesLayout& b) const override
    {
        auto out = b.getMainOutputChannelSet();
        return out == b.getMainInputChannelSet()
            && (out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo());
    }

    // Magic at 50% plays the knobs as shown; 0% turns the effects down, 100% doubles them
    void update()
    {
        const float m = get ("magic") / 50.0f;
        auto gain = [m] (float db) { return juce::Decibels::decibelsToGain (db * m); };
        *lowCut.state   = Coeffs::makeHighPass (rate, get ("hpf"));
        *mud.state      = Coeffs::makePeakFilter (rate, 280.0f, 1.1f, gain (get ("mud")));
        *presence.state = Coeffs::makePeakFilter (rate, 3500.0f, 0.8f, gain (get ("pres")));
        *air.state      = Coeffs::makeHighShelf (rate, 11000.0f, 0.707f, gain (get ("air")));
        const float s = get ("deess") * 0.01f;
        deEss.setThreshold (-12.0f - 24.0f * s);
        deEss.setRatio (1.0f + 5.0f * s);
        comp.setThreshold (get ("thresh"));
        comp.setRatio (1.0f + (get ("ratio") - 1.0f) * m);
        comp.setAttack (get ("attack"));
        comp.setRelease (get ("release"));
        delayTime.setTargetValue ((float) (get ("dtime") * 0.001 * rate));
        juce::Reverb::Parameters r;
        r.roomSize = get ("rsize") * 0.01f;
        r.damping = 0.5f;
        r.wetLevel = juce::jmin (0.5f, get ("rmix") * 0.01f * m);
        r.dryLevel = 0.5f; // JUCE doubles the dry level, so 0.5 is unity
        reverb.setParameters (r);
        output.setGainDecibels (get ("out"));
    }

    void prepareToPlay (double sr, int block) override
    {
        rate = sr;
        juce::dsp::ProcessSpec spec { sr, (juce::uint32) block, (juce::uint32) getTotalNumOutputChannels() };
        delayTime.reset (sr, 0.1);
        output.setRampDurationSeconds (0.05);
        delay.setMaximumDelayInSamples ((int) sr);
        update();
        delayTime.setCurrentAndTargetValue (delayTime.getTargetValue());
        lowCut.prepare (spec); mud.prepare (spec); presence.prepare (spec); air.prepare (spec);
        split.prepare (spec); split.setCutoffFrequency (6000.0f);
        deEss.prepare (spec); deEss.setAttack (1.0f); deEss.setRelease (50.0f);
        comp.prepare (spec); delay.prepare (spec); reverb.prepare (spec);
        output.prepare (spec); limiter.prepare (spec);
        limiter.setThreshold (-1.0f);
        limiter.setRelease (80.0f);
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        update();
        juce::dsp::AudioBlock<float> block (buffer);
        juce::dsp::ProcessContextReplacing<float> ctx (block);
        lowCut.process (ctx); mud.process (ctx); presence.process (ctx); air.process (ctx);

        const int channels = buffer.getNumChannels();
        for (int c = 0; c < channels; ++c)
        {
            auto* d = buffer.getWritePointer (c);
            for (int i = 0; i < buffer.getNumSamples(); ++i)
            {
                float low, high;
                split.processSample (c, d[i], low, high);
                d[i] = low + deEss.processSample (c, high);
            }
        }
        comp.process (ctx);

        const float m = get ("magic") / 50.0f;
        const float warm = juce::jmin (1.0f, get ("drive") * 0.01f * m);
        const float mix = juce::jmin (0.5f, get ("dmix") * 0.01f * m);
        for (int i = 0; i < buffer.getNumSamples(); ++i)
        {
            const float time = delayTime.getNextValue();
            for (int c = 0; c < channels; ++c)
            {
                float x = buffer.getSample (c, i);
                x += warm * (std::tanh (2.0f * x) * 0.5f - x);
                const float echo = delay.popSample (c, time);
                delay.pushSample (c, x + echo * 0.3f);
                buffer.setSample (c, i, x + echo * mix);
            }
        }
        reverb.process (ctx);
        output.process (ctx);
        limiter.process (ctx);
    }

    void releaseResources() override {}
    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "LIXER MAGIC"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 4.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}
    void getStateInformation (juce::MemoryBlock& data) override
    {
        if (auto xml = state.copyState().createXml())
            copyXmlToBinary (*xml, data);
    }
    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
            state.replaceState (juce::ValueTree::fromXml (*xml));
    }
};

struct Editor : juce::AudioProcessorEditor
{
    juce::OwnedArray<juce::Slider> knobs;
    juce::OwnedArray<juce::Label> names;
    juce::OwnedArray<APVTS::SliderAttachment> links;

    Editor (LixerMagic& p) : AudioProcessorEditor (p)
    {
        for (auto& d : defs)
        {
            auto* k = knobs.add (new juce::Slider (juce::Slider::RotaryHorizontalVerticalDrag, juce::Slider::TextBoxBelow));
            k->setColour (juce::Slider::rotarySliderFillColourId, juce::Colour (0xffe63946));
            links.add (new APVTS::SliderAttachment (p.state, d.id, *k));
            auto* n = names.add (new juce::Label ({}, d.name));
            n->setJustificationType (juce::Justification::centred);
            addAndMakeVisible (k);
            addAndMakeVisible (n);
        }
        setSize (550, 640);
    }
    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff0d1b2a));
        g.setColour (juce::Colours::white);
        g.setFont (30.0f);
        g.drawText ("LIXER MAGIC", 0, 10, getWidth(), 36, juce::Justification::centred);
    }
    void resized() override
    {
        names[0]->setBounds (185, 50, 180, 20);
        knobs[0]->setBounds (185, 70, 180, 180);
        for (int i = 1; i < knobs.size(); ++i)
        {
            const int x = 10 + ((i - 1) % 5) * 106, y = 265 + ((i - 1) / 5) * 122;
            names[i]->setBounds (x, y, 106, 18);
            knobs[i]->setBounds (x, y + 18, 106, 100);
        }
    }
};

juce::AudioProcessorEditor* LixerMagic::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new LixerMagic(); }
