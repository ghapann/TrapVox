#include <juce_audio_utils/juce_audio_utils.h>
#include "Dsp.h"
#include <atomic>
#include <array>
using namespace juce;
using APVTS = AudioProcessorValueTreeState;

static const int MAXC = 32768;   // colonne dell'onda: 32 per beat
static const char* kName[6] = { "STUTTER", "DISTORSIONE", "TELEFONO", "CHORUS", "DELAY", "RIVERBERO" };
static const Colour kCol[6] = { Colour(0xff3b82f6), Colour(0xffef4444), Colour(0xfffb923c),
                                Colour(0xff22c55e), Colour(0xffa855f7), Colour(0xfffacc15) };
struct Region { int type = 0; double s = 0, e = 0; };

static APVTS::ParameterLayout layout()
{
    APVTS::ParameterLayout l;
    auto f = [&](const char* id, const char* n, float d) { l.add(std::make_unique<AudioParameterFloat>(ParameterID{id,1}, n, 0.0f, 1.0f, d)); };
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{"stDiv",1}, "Durata sillaba", StringArray{"1/8","1/16","1/32"}, 1));
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{"dlTime",1}, "Tempo delay", StringArray{"1/8","1/8d","1/4","1/4d"}, 1));
    f("diAmt","Distorsione",0.4f); f("phAmt","Telefono",0.7f); f("chAmt","Chorus",0.6f); f("dlAmt","Delay",0.45f); f("rvAmt","Riverbero",0.4f);
    return l;
}

struct TrapVox : AudioProcessor
{
    APVTS apvts { *this, nullptr, "STATE", layout() };
    SpinLock lock; std::array<Region, 128> regs, loc; int nRegs = 0, nloc = 0, ver = 1, lver = 0;   // zone disegnate
    std::atomic<uint8_t> peaks[MAXC];
    std::atomic<double> playPpq { 0.0 }; std::atomic<bool> isPlay { false }, hasPos { false }; std::atomic<uint32> lastBlock { 0 };
    tv::Engine eng; std::vector<uint8_t> mask; std::vector<int> rem; int lastCol = -1;

    TrapVox() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo()).withOutput("Out", AudioChannelSet::stereo()))
    { for (auto& p : peaks) p = 0; }
    float v(const char* id) const { return apvts.getRawParameterValue(id)->load(); }

    void prepareToPlay(double rate, int block) override { eng.prepare(rate); mask.assign((size_t) block + 64, 0); rem.assign((size_t) block + 64, 0); lastCol = -1; }
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override
    { return l.getMainOutputChannelSet() == AudioChannelSet::stereo() && l.getMainInputChannelSet() == AudioChannelSet::stereo(); }

    void processBlock(AudioBuffer<float>& buf, MidiBuffer&) override
    {
        ScopedNoDenormals nd;
        const int N = buf.getNumSamples();
        if (buf.getNumChannels() < 2 || N <= 0) return;
        if ((int) mask.size() < N) { mask.resize((size_t) N); rem.resize((size_t) N); }
        double bpm = 140.0, ppq0 = 0.0; bool playing = false, pos = false;
        if (auto* ph = getPlayHead())
            if (auto p = ph->getPosition()) {
                if (auto t = p->getBpm()) bpm = jlimit(40.0, 300.0, *t);
                if (auto q = p->getPpqPosition()) { ppq0 = *q; playing = p->getIsPlaying(); pos = true; }
            }
        { SpinLock::ScopedTryLockType l(lock); if (l.isLocked() && lver != ver) { loc = regs; nloc = nRegs; lver = ver; } }
        playPpq = ppq0; isPlay = playing; hasPos = pos; lastBlock = Time::getMillisecondCounter();

        const double beat = eng.sr * 60.0 / bpm;
        const float* inL = buf.getReadPointer(0); const float* inR = buf.getReadPointer(1);
        for (int i = 0; i < N; ++i)
        {
            uint8_t m = 0; int rm = 0;
            if (playing) {
                const double ppq = ppq0 + i / beat;
                for (int r = 0; r < nloc; ++r)
                    if (ppq >= loc[(size_t) r].s && ppq < loc[(size_t) r].e) {
                        m |= (uint8_t)(1 << loc[(size_t) r].type);
                        if (loc[(size_t) r].type == 0) rm = jmax(rm, (int)((loc[(size_t) r].e - ppq) * beat));
                    }
                const int col = (int)(ppq * 32.0);   // registra l'onda mentre il progetto suona
                if (col >= 0 && col < MAXC) {
                    if (col != lastCol) { peaks[col] = 0; lastCol = col; }
                    const auto q = (uint8_t)(std::sqrt(jmin(1.0f, jmax(std::abs(inL[i]), std::abs(inR[i])))) * 255.0f);
                    if (q > peaks[col].load()) peaks[col] = q;
                }
            } else lastCol = -1;
            mask[(size_t) i] = m; rem[(size_t) i] = rm;
        }
        tv::Params P; P.stDiv = (int) v("stDiv"); P.dlTime = (int) v("dlTime"); P.diAmt = v("diAmt"); P.phAmt = v("phAmt");
        P.chAmt = v("chAmt"); P.dlAmt = v("dlAmt"); P.rvAmt = v("rvAmt");
        eng.process(buf.getWritePointer(0), buf.getWritePointer(1), N, bpm, mask.data(), rem.data(), P);
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "TrapVox"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 5.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const String getProgramName(int) override { return {}; }
    void changeProgramName(int, const String&) override {}

    void getStateInformation(MemoryBlock& m) override
    {
        MemoryOutputStream o(m, false);
        if (auto x = apvts.copyState().createXml()) o.writeString(x->toString()); else o.writeString({});
        { SpinLock::ScopedLockType l(lock); o.writeInt(nRegs); for (int i = 0; i < nRegs; ++i) { o.writeInt(regs[(size_t) i].type); o.writeDouble(regs[(size_t) i].s); o.writeDouble(regs[(size_t) i].e); } }
        int mx = 0; for (int i = 0; i < MAXC; ++i) if (peaks[i].load()) mx = i + 1;
        o.writeInt(mx); for (int i = 0; i < mx; ++i) o.writeByte((char) peaks[i].load());
    }
    void setStateInformation(const void* d, int s) override
    {
        MemoryInputStream in(d, (size_t) s, false);
        if (auto x = parseXML(in.readString())) apvts.replaceState(ValueTree::fromXml(*x));
        const int cnt = jlimit(0, 128, in.readInt());
        { SpinLock::ScopedLockType l(lock); nRegs = 0;
          for (int i = 0; i < cnt; ++i) { Region r; r.type = in.readInt(); r.s = in.readDouble(); r.e = in.readDouble();
              if (r.type >= 0 && r.type < 6 && r.e > r.s && r.s >= 0.0) regs[(size_t) nRegs++] = r; }
          ++ver; }
        const int mx = jlimit(0, MAXC, in.readInt()); for (int i = 0; i < mx; ++i) peaks[i] = (uint8_t) in.readByte();
    }
};

// ======================= INTERFACCIA =======================
static const int HEADER = 64, WAVEH = 150, LANEH = 44, LEFTW = 210;
static int laneY(int i) { return WAVEH + 8 + i * (LANEH + 4); }
static const int TLH = WAVEH + 8 + 6 * (LANEH + 4);

struct Timeline : Component, Timer
{
    TrapVox& p; double view0 = 0.0, ppb = 14.0; int idx = -1, mode = 0, lane = -1; double anchor = 0, grab = 0; bool moved = false;   // mode: 0 crea, 1 sposta, 2 bordo sx, 3 bordo dx
    Timeline(TrapVox& pr) : p(pr) { startTimerHz(30); setMouseCursor(MouseCursor::CrosshairCursor); }
    double toBeat(float x) const { return view0 + x / ppb; }
    double unit() const { return ppb > 45 ? 0.125 : 0.25; }
    double snap(double b) const { return std::round(b / unit()) * unit(); }
    int laneAt(int y) const { for (int i = 0; i < 6; ++i) if (y >= laneY(i) && y < laneY(i) + LANEH) return i; return -1; }
    template <class F> void edit(F f) { SpinLock::ScopedLockType l(p.lock); f(p.regs, p.nRegs); ++p.ver; }
    int hit(double t, int type) { SpinLock::ScopedLockType l(p.lock); for (int i = p.nRegs; --i >= 0;) if (p.regs[(size_t) i].type == type && t >= p.regs[(size_t) i].s - 4 / ppb && t <= p.regs[(size_t) i].e + 4 / ppb) return i; return -1; }
    void zoomBy(double f) { const double c = view0 + getWidth() / ppb * 0.5; ppb = jlimit(3.0, 240.0, ppb * f); view0 = jmax(0.0, c - getWidth() / ppb * 0.5); }

    void timerCallback() override
    {
        if (p.isPlay && ! isMouseButtonDown()) { const double ph = p.playPpq; if (ph < view0 || ph > view0 + getWidth() / ppb * 0.92) view0 = jmax(0.0, ph - 0.5); }
        repaint();
    }
    void paint(Graphics& g) override
    {
        const float W = (float) getWidth();
        g.setColour(Colour(0xff0c0914)); g.fillRoundedRectangle(0, 0, W, (float) WAVEH, 10.0f);
        for (int i = 0; i < 6; ++i) { g.setColour(Colour(0xff150f22)); g.fillRoundedRectangle(0, (float) laneY(i), W, (float) LANEH, 8.0f); }
        g.setFont(11.0f);
        for (int bt = (int) view0; bt < view0 + W / ppb + 1; ++bt) {
            const int x = (int)((bt - view0) * ppb); const bool bar = bt % 4 == 0;
            g.setColour(Colours::white.withAlpha(bar ? 0.14f : 0.045f)); g.drawVerticalLine(x, 0.0f, (float) TLH);
            if (bar && ppb * 4 > 28) { g.setColour(Colours::white.withAlpha(0.4f)); g.drawText(String(bt / 4 + 1), x + 3, 3, 30, 14, Justification::left); }
        }
        std::array<Region, 128> r; int nr; { SpinLock::ScopedLockType l(p.lock); r = p.regs; nr = p.nRegs; }
        for (int i = 0; i < nr; ++i) {
            const auto& z = r[(size_t) i]; const float x0 = (float)((z.s - view0) * ppb), x1 = (float)((z.e - view0) * ppb), ly = (float) laneY(z.type);
            g.setColour(kCol[z.type].withAlpha(0.15f)); g.fillRect(x0, 0.0f, x1 - x0, (float) WAVEH);
            g.setColour(kCol[z.type].withAlpha(0.8f)); g.fillRect(x0, 0.0f, x1 - x0, 3.0f);
            g.setColour(kCol[z.type]); g.fillRoundedRectangle(x0, ly + 2, x1 - x0, (float) LANEH - 4, 6.0f);
            g.setColour(Colours::white.withAlpha(0.55f)); g.fillRoundedRectangle(x0 + 3, ly + 8, 3, (float) LANEH - 16, 1.5f); g.fillRoundedRectangle(x1 - 6, ly + 8, 3, (float) LANEH - 16, 1.5f);
            if (x1 - x0 > 90) { g.setColour(Colour(0xff0b0812)); g.setFont(Font(FontOptions(12.0f, Font::bold))); g.drawText(kName[z.type], (int) x0 + 12, (int) ly, (int)(x1 - x0) - 24, LANEH, Justification::centredLeft); }
        }
        const float mid = WAVEH * 0.5f + 6.0f;
        for (int x = 0; x < (int) W; ++x) {
            const int c0 = (int)(toBeat((float) x) * 32.0), c1 = jmax(c0, (int)(toBeat((float) x + 1) * 32.0));
            int m = 0; for (int c = jmax(0, c0); c <= c1 && c < MAXC; ++c) m = jmax(m, (int) p.peaks[c].load());
            if (m == 0) { g.setColour(Colours::white.withAlpha(0.12f)); g.drawVerticalLine(x, mid - 1, mid + 1); continue; }
            const float a = jmax(1.0f, m / 255.0f * (WAVEH - 28) * 0.5f);
            g.setColour(Colour(0xffe9ddff).withAlpha(0.9f)); g.drawVerticalLine(x, mid - a, mid + a);
        }
        if (p.isPlay) { const float x = (float)((p.playPpq - view0) * ppb); g.setColour(Colours::white); g.drawVerticalLine((int) x, 0.0f, (float) TLH); }
        if (p.peaks[0].load() == 0 && p.nRegs == 0) {
            g.setColour(Colours::white.withAlpha(0.5f)); g.setFont(15.0f);
            g.drawText("Fai partire il progetto: qui appare l'onda della voce", 0, 0, (int) W, WAVEH, Justification::centred);
        }
    }
    void mouseMove(const MouseEvent& e) override
    {
        const int l = laneAt(e.y); setMouseCursor(MouseCursor::CrosshairCursor); if (l < 0) return;
        const double t = toBeat((float) e.x); const int h = hit(t, l); if (h < 0) return;
        Region z; { SpinLock::ScopedLockType lk(p.lock); z = p.regs[(size_t) h]; }
        setMouseCursor(std::abs(t - z.s) * ppb < 7 || std::abs(t - z.e) * ppb < 7 ? MouseCursor::LeftRightResizeCursor : MouseCursor::DraggingHandCursor);
    }
    void mouseDown(const MouseEvent& e) override
    {
        lane = laneAt(e.y); idx = -1; moved = false; if (lane < 0) return;
        const double t = toBeat((float) e.x); idx = hit(t, lane);
        if (e.mods.isPopupMenu() || e.getNumberOfClicks() >= 2) { if (idx >= 0) edit([&](auto& r, int& n) { for (int i = idx; i < n - 1; ++i) r[(size_t) i] = r[(size_t) i + 1]; --n; }); idx = -1; return; }
        if (idx >= 0) {
            Region z; { SpinLock::ScopedLockType l(p.lock); z = p.regs[(size_t) idx]; }
            mode = std::abs(t - z.s) * ppb < 7 ? 2 : std::abs(t - z.e) * ppb < 7 ? 3 : 1; grab = t - z.s;
        } else {
            anchor = snap(t); mode = 0;
            edit([&](auto& r, int& n) { if (n < 128) { r[(size_t) n].type = lane; r[(size_t) n].s = anchor; r[(size_t) n].e = anchor + (lane == 0 ? 0.5 : 2.0); idx = n++; } });
        }
    }
    void mouseDrag(const MouseEvent& e) override
    {
        if (idx < 0) return; const double t = snap(toBeat((float) e.x)), u = unit(); if (e.getDistanceFromDragStartX() > 4) moved = true;
        edit([&](auto& r, int&) { auto& z = r[(size_t) idx];
            if (mode == 0) { if (moved) { z.s = jmax(0.0, jmin(anchor, t)); z.e = jmax(anchor, t); if (z.e - z.s < u) z.e = z.s + u; } }
            else if (mode == 2) z.s = jlimit(0.0, z.e - u, t);
            else if (mode == 3) z.e = jmax(z.s + u, t);
            else { const double len = z.e - z.s; z.s = jmax(0.0, snap(toBeat((float) e.x) - grab)); z.e = z.s + len; } });
    }
    void mouseWheelMove(const MouseEvent& e, const MouseWheelDetails& d) override
    {
        if (e.mods.isCtrlDown()) { const double tb = toBeat((float) e.x); ppb = jlimit(3.0, 240.0, ppb * (1.0 + d.deltaY)); view0 = jmax(0.0, tb - e.x / ppb); }
        else view0 = jmax(0.0, view0 - (d.deltaX + d.deltaY) * 250.0 / ppb);
    }
};

struct Editor : AudioProcessorEditor, Timer
{
    TrapVox& proc; Timeline tl; TextButton zin { "+" }, zout { "-" }, clear { "Cancella zone" };
    Slider knob[5]; ComboBox stDiv, dlTime;
    std::unique_ptr<APVTS::SliderAttachment> sa[5]; std::unique_ptr<APVTS::ComboBoxAttachment> c1, c2;

    Editor(TrapVox& p) : AudioProcessorEditor(p), proc(p), tl(p)
    {
        addAndMakeVisible(tl);
        const char* ids[] { "diAmt", "phAmt", "chAmt", "dlAmt", "rvAmt" };
        for (int i = 0; i < 5; ++i) {
            knob[i].setSliderStyle(Slider::RotaryHorizontalVerticalDrag); knob[i].setTextBoxStyle(Slider::NoTextBox, false, 0, 0);
            knob[i].setColour(Slider::rotarySliderFillColourId, kCol[i + 1]); knob[i].setColour(Slider::thumbColourId, Colours::white);
            knob[i].setColour(Slider::rotarySliderOutlineColourId, Colour(0xff2a2040)); knob[i].setPopupDisplayEnabled(true, true, this);
            addAndMakeVisible(knob[i]); sa[i] = std::make_unique<APVTS::SliderAttachment>(p.apvts, ids[i], knob[i]);
        }
        stDiv.addItemList({"1/8","1/16","1/32"}, 1); dlTime.addItemList({"1/8","1/8d","1/4","1/4d"}, 1);
        addAndMakeVisible(stDiv); addAndMakeVisible(dlTime);
        c1 = std::make_unique<APVTS::ComboBoxAttachment>(p.apvts, "stDiv", stDiv); c2 = std::make_unique<APVTS::ComboBoxAttachment>(p.apvts, "dlTime", dlTime);
        zin.onClick = [this] { tl.zoomBy(1.4); }; zout.onClick = [this] { tl.zoomBy(1.0 / 1.4); };
        clear.onClick = [this] { SpinLock::ScopedLockType l(proc.lock); proc.nRegs = 0; ++proc.ver; };
        addAndMakeVisible(zin); addAndMakeVisible(zout); addAndMakeVisible(clear);
        setSize(980, 534); startTimerHz(8);
    }
    void timerCallback() override { repaint(0, 0, getWidth(), HEADER); }
    void paint(Graphics& g) override
    {
        g.setGradientFill(ColourGradient(Colour(0xff211238), 0, 0, Colour(0xff09060f), 0, (float) getHeight(), false)); g.fillAll();
        g.setColour(Colour(0xffc084fc)); g.setFont(Font(FontOptions(32.0f, Font::bold))); g.drawText("TRAPVOX", 14, 8, 200, 40, Justification::left);
        g.setColour(Colours::white.withAlpha(0.4f)); g.setFont(12.0f); g.drawText("vocal fx", 16, 40, 100, 16, Justification::left);
        const bool alive = Time::getMillisecondCounter() - proc.lastBlock.load() < 500;
        String s; Colour c;
        if (alive && proc.hasPos && proc.isPlay) { const double b = proc.playPpq; s = "PLAY   battuta " + String((int)(b / 4) + 1) + "." + String((int) std::fmod(b, 4.0) + 1); c = Colour(0xff22c55e); }
        else if (alive && proc.hasPos) { s = "FERMO"; c = Colours::grey; }
        else if (alive) { s = "FL non invia la posizione: le zone non partono"; c = Colour(0xffef4444); }
        else { s = "in attesa di FL"; c = Colours::grey; }
        g.setColour(c); g.fillEllipse(260.0f, 26.0f, 10.0f, 10.0f); g.setColour(Colours::white.withAlpha(0.85f)); g.setFont(14.0f); g.drawText(s, 278, 18, 380, 26, Justification::left);
        g.setColour(Colours::white.withAlpha(0.45f)); g.setFont(12.0f);
        g.drawFittedText("Trascina nella corsia colorata per disegnare una zona   -   doppio clic o tasto destro = cancella", 600, 8, 368, 34, Justification::centredRight, 2);
        for (int i = 0; i < 6; ++i) {
            const int y = HEADER + laneY(i);
            g.setColour(Colour(0xff150f22)); g.fillRoundedRectangle(12.0f, (float) y, (float) LEFTW, (float) LANEH, 8.0f);
            g.setColour(kCol[i]); g.fillRoundedRectangle(12.0f, (float) y, 5.0f, (float) LANEH, 2.5f);
            g.setColour(Colours::white); g.setFont(Font(FontOptions(12.5f, Font::bold))); g.drawText(kName[i], 26, y, 100, LANEH, Justification::centredLeft);
        }
        g.setColour(Colours::white.withAlpha(0.5f)); g.setFont(12.0f); g.drawText("ONDA", 26, HEADER + 10, 80, 16, Justification::left);
        g.drawFittedText("Ctrl + rotella = zoom, rotella = scorri", 22, HEADER + WAVEH - 44, LEFTW - 20, 32, Justification::left, 2);
    }
    void resized() override
    {
        const int x0 = 12 + LEFTW + 8; tl.setBounds(x0, HEADER, getWidth() - x0 - 12, TLH);
        zout.setBounds(22, HEADER + 40, 40, 28); zin.setBounds(66, HEADER + 40, 40, 28); clear.setBounds(22, HEADER + 76, 120, 28);
        for (int i = 0; i < 5; ++i) knob[i].setBounds(12 + 124, HEADER + laneY(i + 1) + 2, 40, 40);
        stDiv.setBounds(12 + 124, HEADER + laneY(0) + 8, 72, 28); dlTime.setBounds(12 + 168, HEADER + laneY(4) + 8, 40, 28);
    }
};

AudioProcessorEditor* TrapVox::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new TrapVox(); }
