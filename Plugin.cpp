#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
#include <atomic>
#include <array>
using namespace juce;
using APVTS = AudioProcessorValueTreeState;

static const int MAXC = 32768;   // colonne dell'onda: 32 per battuta (1/32 di beat)
static const char* kName[6] = { "STUTTER", "DISTORSIONE", "TELEFONO", "CHORUS", "DELAY", "RIVERBERO" };
static const Colour kCol[6] = { Colour(0xff3b82f6), Colour(0xffef4444), Colour(0xfffb923c),
                                Colour(0xff22c55e), Colour(0xffa855f7), Colour(0xfffacc15) };

struct Region { int type = 0; double s = 0, e = 0; };

static APVTS::ParameterLayout layout()
{
    APVTS::ParameterLayout l;
    auto f = [&](const char* id, const char* n, float d) { l.add(std::make_unique<AudioParameterFloat>(ParameterID{id,1}, n, 0.0f, 1.0f, d)); };
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{"stDiv",1}, "Durata sillaba", StringArray{"1/16","1/8","1/4"}, 1));
    l.add(std::make_unique<AudioParameterInt>(ParameterID{"stRep",1}, "Ripetizioni", 1, 4, 2));
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{"dlTime",1}, "Tempo delay", StringArray{"1/8","1/4","3/8"}, 1));
    f("diAmt","Quantita distorsione",0.4f); f("chAmt","Quantita chorus",0.6f); f("dlAmt","Quantita delay",0.4f); f("rvAmt","Quantita riverbero",0.35f);
    return l;
}

struct TrapVox : AudioProcessor
{
    APVTS apvts { *this, nullptr, "STATE", layout() };
    // zone disegnate (condivise tra interfaccia e audio)
    SpinLock lock; std::array<Region, 128> regs, loc; int nRegs = 0, nloc = 0, ver = 1, lver = 0;
    std::atomic<uint8_t> peaks[MAXC];
    std::atomic<double> playPpq { 0.0 }; std::atomic<bool> isPlay { false };

    AudioBuffer<float> ring, echo, rv;
    dsp::Chorus<float> chorus;
    Reverb reverb;
    IIRFilter hpD[2], lpD[2], hpP[2], lpP[2], lpE[2], hpR[2], lpR[2];
    double sr = 44100.0;
    float sm[6] {};
    int w = 0, e = 0, start = 0, n = 0, len = 1, reps = 2, lastCol = -1;
    bool wasSt = false;

    TrapVox() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo()).withOutput("Out", AudioChannelSet::stereo()))
    { for (auto& p : peaks) p = 0; }
    float v(const char* id) const { return apvts.getRawParameterValue(id)->load(); }

    void prepareToPlay(double rate, int block) override
    {
        sr = rate;
        ring.setSize(2, (int)(sr * 10)); echo.setSize(2, (int)(sr * 4)); rv.setSize(2, block);
        ring.clear(); echo.clear(); w = e = n = 0; wasSt = false; lastCol = -1;
        for (auto& s : sm) s = 0.0f;
        chorus.prepare({ sr, (uint32)block, 2 });
        chorus.setRate(0.9f); chorus.setDepth(0.3f); chorus.setCentreDelay(14.0f); chorus.setFeedback(0.0f);
        reverb.setSampleRate(sr); reverb.reset();
        for (int c = 0; c < 2; ++c) {
            hpD[c].setCoefficients(IIRCoefficients::makeHighPass(sr, 120.0)); lpD[c].setCoefficients(IIRCoefficients::makeLowPass(sr, 7000.0));
            hpP[c].setCoefficients(IIRCoefficients::makeHighPass(sr, 500.0));  lpP[c].setCoefficients(IIRCoefficients::makeLowPass(sr, 3200.0));
            lpE[c].setCoefficients(IIRCoefficients::makeLowPass(sr, 3800.0));
            hpR[c].setCoefficients(IIRCoefficients::makeHighPass(sr, 250.0));  lpR[c].setCoefficients(IIRCoefficients::makeLowPass(sr, 6500.0));
            hpD[c].reset(); lpD[c].reset(); hpP[c].reset(); lpP[c].reset(); lpE[c].reset(); hpR[c].reset(); lpR[c].reset();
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
        double bpm = 140.0, ppq0 = 0.0; bool playing = false;
        if (auto* ph = getPlayHead())
            if (auto pos = ph->getPosition()) {
                if (auto t = pos->getBpm()) bpm = jlimit(60.0, 300.0, *t);
                if (auto q = pos->getPpqPosition()) { ppq0 = *q; playing = pos->getIsPlaying(); }
            }
        { SpinLock::ScopedTryLockType l(lock); if (l.isLocked() && lver != ver) { loc = regs; nloc = nRegs; lver = ver; } }
        playPpq = ppq0; isPlay = playing;

        const double beat = sr * 60.0 / bpm;
        rv.setSize(2, N, false, false, true); rv.clear();
        const double sdiv[] { 0.25, 0.5, 1.0 }, tdiv[] { 0.5, 1.0, 1.5 };
        const int es = echo.getNumSamples(), dt = jmin(es - 1, (int)(beat * tdiv[(int)v("dlTime")]));
        const float drive = 1.0f + v("diAmt") * 25.0f, dlAmt = v("dlAmt"), ramp = 1.0f / (0.01f * (float)sr);
        const int fade = jmax(1, (int)(sr * 0.004));

        for (int i = 0; i < N; ++i)
        {
            const double ppq = ppq0 + i / beat;
            bool act[6] {};
            if (playing) for (int r = 0; r < nloc; ++r) if (ppq >= loc[r].s && ppq < loc[r].e) act[loc[r].type] = true;
            for (int k = 0; k < 6; ++k) sm[k] += jlimit(-ramp, ramp, (act[k] ? 1.0f : 0.0f) - sm[k]);

            float x[2] { 0.0f, 0.0f };
            for (int c = 0; c < ch; ++c) x[c] = buf.getSample(c, i);

            if (playing) {   // registra l'onda mentre il progetto suona
                const int col = (int)(ppq * 32.0);
                if (col >= 0 && col < MAXC) {
                    if (col != lastCol) { peaks[col] = 0; lastCol = col; }
                    const auto q = (uint8_t)(std::sqrt(jmin(1.0f, jmax(std::abs(x[0]), std::abs(x[1])))) * 255.0f);
                    if (q > peaks[col].load()) peaks[col] = q;
                }
            } else lastCol = -1;

            for (int c = 0; c < ch; ++c) ring.setSample(c, w, x[c]);

            // STUTTER: ripete l'inizio, poi la parola intera arriva leggermente in ritardo
            if (act[0] && ! wasSt) { len = jmax(1, (int)(beat * sdiv[(int)v("stDiv")])); reps = (int)v("stRep"); start = w; n = 0; }
            wasSt = act[0];
            if (act[0] || sm[0] > 0.0f) {
                const bool looping = n < len * reps;
                const int off = looping ? n % len : n - len * reps;
                const float g = looping ? jmin(1.0f, (float)off / fade, (float)(len - off) / fade) : 1.0f;
                for (int c = 0; c < ch; ++c) x[c] += sm[0] * (g * ring.getSample(c, (start + off) % size) - x[c]);
                ++n;
            }
            // DISTORSIONE: taglia i bassi, satura, poi toglie la grana acuta
            if (sm[1] > 0.0f)
                for (int c = 0; c < ch; ++c) {
                    const float d = lpD[c].processSingleSampleRaw(0.7f * std::tanh(drive * hpD[c].processSingleSampleRaw(x[c])));
                    x[c] += sm[1] * (d - x[c]);
                }
            // TELEFONO: voce stretta in banda
            if (sm[2] > 0.0f)
                for (int c = 0; c < ch; ++c) {
                    const float p = lpP[c].processSingleSampleRaw(hpP[c].processSingleSampleRaw(x[c]));
                    x[c] += sm[2] * (1.4f * p - x[c]);
                }
            // DELAY ping-pong, eco piu scuro a ogni rimbalzo
            {
                const int r = (e - dt + es) % es;
                const float a = echo.getSample(0, r), b = echo.getSample(1, r);
                const float snd = (ch > 1 ? 0.5f * (x[0] + x[1]) : x[0]) * sm[4];
                echo.setSample(0, e, snd + lpE[0].processSingleSampleRaw(b) * 0.5f);
                echo.setSample(1, e, lpE[1].processSingleSampleRaw(a) * 0.5f);
                x[0] += a * dlAmt; if (ch > 1) x[1] += b * dlAmt;
                e = (e + 1) % es;
            }
            for (int c = 0; c < ch; ++c) { buf.setSample(c, i, x[c]); rv.setSample(c, i, x[c] * sm[5]); }
            w = (w + 1) % size;
        }

        if (ch == 2) {
            chorus.setMix(sm[3] * v("chAmt") * 0.5f);
            dsp::AudioBlock<float> block(buf);
            chorus.process(dsp::ProcessContextReplacing<float>(block));
        }
        // RIVERBERO: solo la parte "bagnata", filtrata per non impastare la voce
        Reverb::Parameters rp; rp.roomSize = 0.78f; rp.damping = 0.55f; rp.width = 1.0f; rp.wetLevel = 0.35f; rp.dryLevel = 0.0f;
        reverb.setParameters(rp);
        if (ch > 1) reverb.processStereo(rv.getWritePointer(0), rv.getWritePointer(1), N); else reverb.processMono(rv.getWritePointer(0), N);
        for (int c = 0; c < ch; ++c) {
            hpR[c].processSamples(rv.getWritePointer(c), N); lpR[c].processSamples(rv.getWritePointer(c), N);
            buf.addFrom(c, 0, rv, c, 0, N, v("rvAmt") * 1.5f);
        }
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

    void getStateInformation(MemoryBlock& m) override
    {
        MemoryOutputStream o(m, false);
        if (auto x = apvts.copyState().createXml()) o.writeString(x->toString()); else o.writeString({});
        { SpinLock::ScopedLockType l(lock); o.writeInt(nRegs); for (int i = 0; i < nRegs; ++i) { o.writeInt(regs[i].type); o.writeDouble(regs[i].s); o.writeDouble(regs[i].e); } }
        int mx = 0; for (int i = 0; i < MAXC; ++i) if (peaks[i].load()) mx = i + 1;
        o.writeInt(mx); for (int i = 0; i < mx; ++i) o.writeByte((char)peaks[i].load());
    }
    void setStateInformation(const void* d, int s) override
    {
        MemoryInputStream in(d, (size_t)s, false);
        if (auto x = parseXML(in.readString())) apvts.replaceState(ValueTree::fromXml(*x));
        const int cnt = jlimit(0, 128, in.readInt());
        { SpinLock::ScopedLockType l(lock); nRegs = 0;
          for (int i = 0; i < cnt; ++i) { Region r; r.type = in.readInt(); r.s = in.readDouble(); r.e = in.readDouble();
              if (r.type >= 0 && r.type < 6 && r.e > r.s && r.s >= 0.0) regs[nRegs++] = r; }
          ++ver; }
        const int mx = jlimit(0, MAXC, in.readInt()); for (int i = 0; i < mx; ++i) peaks[i] = (uint8_t)in.readByte();
    }
};

// ----- Area dell'onda: qui si disegnano le zone -----
struct Wave : Component, Timer
{
    TrapVox& p; double view0 = 0.0, ppb = 12.0; int tool = 0, idx = -1, mode = 0; double anchor = 0, grab = 0;   // mode: 0 crea, 1 sposta, 2 sinistra, 3 destra
    Wave(TrapVox& pr) : p(pr) { startTimerHz(30); }
    double toBeat(float x) const { return view0 + x / ppb; }
    static double snap(double b) { return std::round(b * 4.0) / 4.0; }
    template <class F> void edit(F f) { SpinLock::ScopedLockType l(p.lock); f(p.regs, p.nRegs); ++p.ver; }
    int hit(double t) { SpinLock::ScopedLockType l(p.lock); for (int i = p.nRegs; --i >= 0;) if (t >= p.regs[i].s - 4 / ppb && t <= p.regs[i].e + 4 / ppb) return i; return -1; }

    void timerCallback() override
    {
        if (p.isPlay && ! isMouseButtonDown()) { const double ph = p.playPpq; if (ph < view0 || ph > view0 + getWidth() / ppb) view0 = jmax(0.0, ph - 1.0); }
        repaint();
    }
    void paint(Graphics& g) override
    {
        const auto b = getLocalBounds().toFloat(); const float h = b.getHeight(), mid = h * 0.5f;
        g.setColour(Colour(0xff0d0a16)); g.fillRoundedRectangle(b, 10.0f);
        g.reduceClipRegion(getLocalBounds()); 
        g.setFont(11.0f);
        for (int bt = (int)view0; bt < view0 + getWidth() / ppb + 1; ++bt) {
            const float x = (float)((bt - view0) * ppb); const bool bar = bt % 4 == 0;
            g.setColour(Colours::white.withAlpha(bar ? 0.16f : 0.05f)); g.drawVerticalLine((int)x, 0.0f, h);
            if (bar && ppb * 4 > 26) { g.setColour(Colours::white.withAlpha(0.4f)); g.drawText(String(bt / 4 + 1), (int)x + 3, 2, 30, 14, Justification::left); }
        }
        std::array<Region, 128> r; int nr; { SpinLock::ScopedLockType l(p.lock); r = p.regs; nr = p.nRegs; }
        for (int i = 0; i < nr; ++i) {
            const float x0 = (float)((r[i].s - view0) * ppb), x1 = (float)((r[i].e - view0) * ppb);
            g.setColour(kCol[r[i].type].withAlpha(0.22f)); g.fillRoundedRectangle(x0, 2, x1 - x0, h - 4, 5.0f);
            g.setColour(kCol[r[i].type]); g.drawRoundedRectangle(x0, 2, x1 - x0, h - 4, 5.0f, 1.5f);
            g.fillRect(x0, 2.0f, x1 - x0, 4.0f);
            if (x1 - x0 > 70) { g.setColour(Colours::white); g.drawText(kName[r[i].type], (int)x0 + 5, 8, (int)(x1 - x0) - 8, 14, Justification::left); }
        }
        g.setColour(Colours::white.withAlpha(0.85f));
        for (int x = 0; x < getWidth(); ++x) {
            const int c0 = (int)(toBeat((float)x) * 32.0), c1 = jmax(c0, (int)(toBeat((float)x + 1) * 32.0));
            int m = 0; for (int c = jmax(0, c0); c <= c1 && c < MAXC; ++c) m = jmax(m, (int)p.peaks[c].load());
            const float a = jmax(1.0f, m / 255.0f * h * 0.42f); g.drawVerticalLine(x, mid - a, mid + a);
        }
        if (p.isPlay) { g.setColour(Colours::white); const float x = (float)((p.playPpq - view0) * ppb); g.drawVerticalLine((int)x, 0.0f, h); }
        if (p.nRegs == 0 && p.peaks[0].load() == 0) {
            g.setColour(Colours::white.withAlpha(0.45f)); g.setFont(15.0f);
            g.drawText("Fai partire il progetto: l'onda della voce appare qui", getLocalBounds(), Justification::centred);
        }
    }
    void mouseDown(const MouseEvent& e) override
    {
        const double t = toBeat((float)e.x); idx = hit(t);
        if (e.mods.isPopupMenu()) { if (idx >= 0) edit([&](auto& r, int& n) { for (int i = idx; i < n - 1; ++i) r[i] = r[i + 1]; --n; }); idx = -1; return; }
        if (idx >= 0) {
            Region r; { SpinLock::ScopedLockType l(p.lock); r = p.regs[idx]; }
            mode = std::abs(t - r.s) * ppb < 7 ? 2 : std::abs(t - r.e) * ppb < 7 ? 3 : 1; grab = t - r.s;
        } else {
            anchor = snap(t); mode = 0;
            edit([&](auto& r, int& n) { if (n < 128) { r[n].type = tool; r[n].s = anchor; r[n].e = anchor + 0.25; idx = n++; } });
        }
    }
    void mouseDrag(const MouseEvent& e) override
    {
        if (idx < 0) return; const double t = snap(toBeat((float)e.x));
        edit([&](auto& r, int&) { auto& g = r[idx];
            if (mode == 0) { g.s = jmax(0.0, jmin(anchor, t)); g.e = jmax(anchor, t); if (g.e - g.s < 0.25) g.e = g.s + 0.25; }
            else if (mode == 2) g.s = jlimit(0.0, g.e - 0.25, t);
            else if (mode == 3) g.e = jmax(g.s + 0.25, t);
            else { const double l = g.e - g.s; g.s = jmax(0.0, snap(toBeat((float)e.x) - grab)); g.e = g.s + l; } });
    }
    void mouseWheelMove(const MouseEvent& e, const MouseWheelDetails& d) override
    {
        if (e.mods.isCtrlDown()) { const double tb = toBeat((float)e.x); ppb = jlimit(2.0, 200.0, ppb * (1.0 + d.deltaY)); view0 = jmax(0.0, tb - e.x / ppb); }
        else view0 = jmax(0.0, view0 - (d.deltaX + d.deltaY) * 250.0 / ppb);
    }
};

struct Editor : AudioProcessorEditor
{
    TrapVox& proc; Wave wave; TextButton tool[6]; TextButton clear { "Cancella zone" };
    Slider knob[5]; ComboBox stDiv, dlTime;
    std::unique_ptr<APVTS::SliderAttachment> sa[5]; std::unique_ptr<APVTS::ComboBoxAttachment> c1, c2;
    static int colX(int c) { return 6 + c * 128; }

    Editor(TrapVox& p) : AudioProcessorEditor(p), proc(p), wave(p)
    {
        addAndMakeVisible(wave);
        for (int i = 0; i < 6; ++i) {
            tool[i].setButtonText(kName[i]); tool[i].setClickingTogglesState(true); tool[i].setRadioGroupId(1);
            tool[i].setColour(TextButton::buttonColourId, Colour(0xff241a38)); tool[i].setColour(TextButton::buttonOnColourId, kCol[i]);
            tool[i].setColour(TextButton::textColourOffId, Colours::white); tool[i].setColour(TextButton::textColourOnId, Colours::black);
            tool[i].onClick = [this, i] { wave.tool = i; };
            addAndMakeVisible(tool[i]);
        }
        tool[0].setToggleState(true, dontSendNotification);
        clear.onClick = [this] { SpinLock::ScopedLockType l(proc.lock); proc.nRegs = 0; ++proc.ver; };
        addAndMakeVisible(clear);
        const char* ids[] { "stRep", "diAmt", "chAmt", "dlAmt", "rvAmt" }; const int type[] { 0, 1, 3, 4, 5 };
        for (int i = 0; i < 5; ++i) {
            knob[i].setSliderStyle(Slider::RotaryHorizontalVerticalDrag); knob[i].setTextBoxStyle(Slider::TextBoxBelow, false, 70, 18);
            knob[i].setColour(Slider::rotarySliderFillColourId, kCol[type[i]]); knob[i].setColour(Slider::thumbColourId, Colours::white);
            knob[i].setColour(Slider::textBoxTextColourId, Colours::white); knob[i].setColour(Slider::textBoxOutlineColourId, Colours::transparentBlack);
            addAndMakeVisible(knob[i]); sa[i] = std::make_unique<APVTS::SliderAttachment>(p.apvts, ids[i], knob[i]);
        }
        stDiv.addItemList({"1/16","1/8","1/4"}, 1); dlTime.addItemList({"1/8","1/4","3/8"}, 1);
        addAndMakeVisible(stDiv); addAndMakeVisible(dlTime);
        c1 = std::make_unique<APVTS::ComboBoxAttachment>(p.apvts, "stDiv", stDiv);
        c2 = std::make_unique<APVTS::ComboBoxAttachment>(p.apvts, "dlTime", dlTime);
        setSize(780, 495);
    }
    void paint(Graphics& g) override
    {
        g.setGradientFill(ColourGradient(Colour(0xff211238), 0, 0, Colour(0xff0a0710), 0, (float)getHeight(), false)); g.fillAll();
        g.setColour(Colour(0xffc084fc)); g.setFont(Font(FontOptions(30.0f, Font::bold))); g.drawText("TRAPVOX", 14, 8, 220, 38, Justification::left);
        g.setColour(Colours::white.withAlpha(0.5f)); g.setFont(12.0f);
        g.drawFittedText("1) scegli l'effetto   2) trascina sull'onda per disegnare la zona   3) tasto destro = cancella   Ctrl+rotella = zoom",
                         260, 8, 508, 40, Justification::centredRight, 2);
        const int type[] { 0, 1, 2, 3, 4, 5 };
        for (int c = 0; c < 6; ++c) {
            g.setColour(kCol[type[c]]); g.fillRoundedRectangle((float)colX(c) + 8, 322, 112, 3, 1.5f);
            g.setFont(Font(FontOptions(13.0f, Font::bold))); g.drawText(kName[c], colX(c), 328, 128, 18, Justification::centred);
        }
        g.setColour(Colours::white.withAlpha(0.4f)); g.setFont(12.0f); g.drawText("filtro fisso", colX(2), 380, 128, 18, Justification::centred);
    }
    void resized() override
    {
        wave.setBounds(12, 100, 756, 210);
        for (int i = 0; i < 6; ++i) tool[i].setBounds(12 + i * 108, 58, 100, 30);
        clear.setBounds(660, 58, 108, 30);
        const int col[] { 0, 1, 3, 4, 5 };
        for (int i = 0; i < 5; ++i) knob[i].setBounds(colX(col[i]) + 14, 352, 100, 100);
        stDiv.setBounds(colX(0) + 20, 460, 88, 24); dlTime.setBounds(colX(4) + 20, 460, 88, 24);
    }
};

AudioProcessorEditor* TrapVox::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new TrapVox(); }
