#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
using namespace juce;
using APVTS = AudioProcessorValueTreeState;

static APVTS::ParameterLayout layout()
{
    APVTS::ParameterLayout l;
    auto b = [&](const char* id, const char* n) { l.add(std::make_unique<AudioParameterBool>(ParameterID{id,1}, n, false)); };
    auto f = [&](const char* id, const char* n, float d) { l.add(std::make_unique<AudioParameterFloat>(ParameterID{id,1}, n, 0.0f, 1.0f, d)); };
    b("stOn","Stutter"); b("diOn","Distorsione"); b("phOn","Telefono"); b("chOn","Chorus"); b("dlOn","Delay"); b("rvOn","Riverbero");
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{"stDiv",1}, "Durata sillaba", StringArray{"1/16","1/8","1/4"}, 1));
    l.add(std::make_unique<AudioParameterInt>(ParameterID{"stRep",1}, "Ripetizioni", 1, 4, 2));
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{"dlTime",1}, "Tempo delay", StringArray{"1/8","1/4","3/8"}, 1));
    f("diAmt","Quantita distorsione",0.4f); f("chAmt","Quantita chorus",0.5f); f("dlAmt","Quantita delay",0.35f); f("rvAmt","Quantita riverbero",0.25f);
    return l;
}

struct TrapVox : AudioProcessor
{
    APVTS apvts { *this, nullptr, "STATE", layout() };
    AudioBuffer<float> ring, echo;
    dsp::Chorus<float> chorus;
    Reverb reverb;
    IIRFilter hp[2], lp[2];
    double sr = 44100.0;
    int w = 0, e = 0, start = 0, n = 0, len = 1, reps = 2;
    bool stutter = false;

    TrapVox() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo()).withOutput("Out", AudioChannelSet::stereo())) {}
    float v(const char* id) const { return apvts.getRawParameterValue(id)->load(); }

    void prepareToPlay(double rate, int block) override
    {
        sr = rate;
        ring.setSize(2, (int)(sr * 10)); echo.setSize(2, (int)(sr * 4));
        ring.clear(); echo.clear(); w = e = 0; stutter = false;
        chorus.prepare({ sr, (uint32)block, 2 });
        chorus.setRate(1.2f); chorus.setDepth(0.25f); chorus.setCentreDelay(12.0f); chorus.setFeedback(0.0f);
        reverb.setSampleRate(sr); reverb.reset();
        for (int c = 0; c < 2; ++c) {
            hp[c].setCoefficients(IIRCoefficients::makeHighPass(sr, 450.0));
            lp[c].setCoefficients(IIRCoefficients::makeLowPass(sr, 3000.0));
            hp[c].reset(); lp[c].reset();
        }
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override
    {
        auto o = l.getMainOutputChannelSet();
        return o == l.getMainInputChannelSet() && (o == AudioChannelSet::mono() || o == AudioChannelSet::stereo());
    }

    void processBlock(AudioBuffer<float>& buf, MidiBuffer&) override
    {
        ScopedNoDenormals nd;
        const int ch = jmin(2, buf.getNumChannels()), N = buf.getNumSamples(), size = ring.getNumSamples();
        double bpm = 140.0;
        if (auto* ph = getPlayHead())
            if (auto pos = ph->getPosition())
                if (auto t = pos->getBpm()) bpm = jlimit(60.0, 300.0, *t);
        const double beat = sr * 60.0 / bpm;

        // STUTTER: ripete la prima sillaba, poi fa sentire la parola intera
        const bool on = v("stOn") > 0.5f;
        if (on && ! stutter) {
            const double d[] { 0.25, 0.5, 1.0 };
            len = (int)(beat * d[(int)v("stDiv")]); reps = (int)v("stRep"); start = w; n = 0;
        }
        stutter = on;
        const int fade = (int)(sr * 0.004);
        for (int i = 0; i < N; ++i) {
            for (int c = 0; c < ch; ++c) ring.setSample(c, w, buf.getSample(c, i));
            if (stutter) {
                const bool looping = n < len * reps;
                const int off = looping ? n % len : n - len * reps;
                float g = 1.0f;
                if (looping) g = jmin(1.0f, (float)off / fade, (float)(len - off) / fade);
                for (int c = 0; c < ch; ++c) buf.setSample(c, i, g * ring.getSample(c, (start + off) % size));
                ++n;
            }
            w = (w + 1) % size;
        }

        if (v("diOn") > 0.5f) {
            const float drive = 1.0f + v("diAmt") * 30.0f, comp = 1.0f / std::sqrt(drive);
            for (int c = 0; c < ch; ++c)
                for (int i = 0; i < N; ++i) buf.setSample(c, i, comp * std::tanh(drive * buf.getSample(c, i)));
        }
        if (v("phOn") > 0.5f)
            for (int c = 0; c < ch; ++c) { hp[c].processSamples(buf.getWritePointer(c), N); lp[c].processSamples(buf.getWritePointer(c), N); }

        chorus.setMix(v("chOn") > 0.5f ? v("chAmt") * 0.5f : 0.0f);
        dsp::AudioBlock<float> block(buf);
        chorus.process(dsp::ProcessContextReplacing<float>(block));

        // DELAY ping-pong a tempo
        const double t[] { 0.5, 1.0, 1.5 };
        const int es = echo.getNumSamples(), dt = jmin(es - 1, (int)(beat * t[(int)v("dlTime")]));
        const bool dl = v("dlOn") > 0.5f;
        const float amt = v("dlAmt");
        for (int i = 0; i < N; ++i) {
            const int r = (e - dt + es) % es;
            const float a = echo.getSample(0, r), b = echo.getSample(1, r);
            float in = 0.0f;
            for (int c = 0; c < ch; ++c) in += buf.getSample(c, i) / (float)ch;
            echo.setSample(0, e, (dl ? in : 0.0f) + b * 0.45f);
            echo.setSample(1, e, a * 0.45f);
            buf.addSample(0, i, a * amt);
            if (ch > 1) buf.addSample(1, i, b * amt);
            e = (e + 1) % es;
        }

        Reverb::Parameters p;
        p.roomSize = 0.7f; p.damping = 0.4f; p.width = 1.0f; p.dryLevel = 0.5f;
        p.wetLevel = v("rvOn") > 0.5f ? v("rvAmt") * 0.6f : 0.0f;
        reverb.setParameters(p);
        if (ch > 1) reverb.processStereo(buf.getWritePointer(0), buf.getWritePointer(1), N);
        else reverb.processMono(buf.getWritePointer(0), N);
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "TrapVox"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 4.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}
    void getStateInformation(MemoryBlock& m) override { if (auto x = apvts.copyState().createXml()) copyXmlToBinary(*x, m); }
    void setStateInformation(const void* d, int s) override { if (auto x = getXmlFromBinary(d, s)) apvts.replaceState(ValueTree::fromXml(*x)); }
};

struct Editor : AudioProcessorEditor
{
    TrapVox& proc;
    ComboBox preset, stDiv, dlTime;
    ToggleButton on[6];
    Slider knob[5];
    std::unique_ptr<APVTS::ButtonAttachment> ba[6];
    std::unique_ptr<APVTS::SliderAttachment> sa[5];
    std::unique_ptr<APVTS::ComboBoxAttachment> c1, c2;

    Editor(TrapVox& p) : AudioProcessorEditor(p), proc(p)
    {
        const char* ids[] { "stOn","diOn","phOn","chOn","dlOn","rvOn" };
        const char* names[] { "STUTTER","DISTORSIONE","TELEFONO","CHORUS","DELAY","RIVERBERO" };
        const char* amts[] { "stRep","diAmt","chAmt","dlAmt","rvAmt" };
        for (int i = 0; i < 6; ++i) {
            on[i].setButtonText(names[i]); addAndMakeVisible(on[i]);
            ba[i] = std::make_unique<APVTS::ButtonAttachment>(p.apvts, ids[i], on[i]);
        }
        for (int i = 0; i < 5; ++i) {
            knob[i].setSliderStyle(Slider::RotaryHorizontalVerticalDrag);
            knob[i].setTextBoxStyle(Slider::TextBoxBelow, false, 60, 18);
            addAndMakeVisible(knob[i]);
            sa[i] = std::make_unique<APVTS::SliderAttachment>(p.apvts, amts[i], knob[i]);
        }
        stDiv.addItemList({"1/16","1/8","1/4"}, 1); dlTime.addItemList({"1/8","1/4","3/8"}, 1);
        addAndMakeVisible(stDiv); addAndMakeVisible(dlTime);
        c1 = std::make_unique<APVTS::ComboBoxAttachment>(p.apvts, "stDiv", stDiv);
        c2 = std::make_unique<APVTS::ComboBoxAttachment>(p.apvts, "dlTime", dlTime);
        preset.addItemList({"Pulito","Trap lead","Telefono intro","Aggressiva","Ad-lib spaziale"}, 1);
        preset.setTextWhenNothingSelected("Scegli un preset...");
        preset.onChange = [this] { load(preset.getSelectedItemIndex()); };
        addAndMakeVisible(preset);
        setSize(660, 260);
    }
    void set(const char* id, float val)
    {
        auto* p = proc.apvts.getParameter(id);
        p->beginChangeGesture(); p->setValueNotifyingHost(p->convertTo0to1(val)); p->endChangeGesture();
    }
    void load(int i)
    {
        if (i < 0) return;
        const char* ids[] { "diOn","diAmt","phOn","chOn","chAmt","dlOn","dlAmt","rvOn","rvAmt" };
        const float t[5][9] {
            { 0,0.4f, 0, 0,0.5f, 0,0.35f, 0,0.25f },
            { 1,0.1f, 0, 1,0.4f, 1,0.25f, 1,0.25f },
            { 1,0.2f, 1, 0,0.5f, 0,0.35f, 1,0.15f },
            { 1,0.8f, 0, 0,0.5f, 1,0.2f,  1,0.15f },
            { 0,0.4f, 0, 1,0.8f, 1,0.55f, 1,0.6f } };
        for (int k = 0; k < 9; ++k) set(ids[k], t[i][k]);
    }
    void paint(Graphics& g) override
    {
        g.fillAll(Colour(0xff17121f));
        g.setColour(Colour(0xffc084fc)); g.setFont(26.0f);
        g.drawText("TRAPVOX", 16, 10, 200, 32, Justification::centredLeft);
    }
    void resized() override
    {
        preset.setBounds(440, 12, 204, 28);
        for (int i = 0; i < 6; ++i) on[i].setBounds(6 + i * 109, 60, 108, 28);
        const int col[] { 0, 1, 3, 4, 5 };
        for (int i = 0; i < 5; ++i) knob[i].setBounds(10 + col[i] * 109, 96, 100, 100);
        stDiv.setBounds(16, 206, 88, 26); dlTime.setBounds(452, 206, 88, 26);
    }
};

AudioProcessorEditor* TrapVox::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new TrapVox(); }
