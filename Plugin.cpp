#include <juce_audio_utils/juce_audio_utils.h>
#include "Dsp.h"
#include <atomic>
#include <array>
using namespace juce;
using APVTS = AudioProcessorValueTreeState;
using tv::NFX;

static const char* kName[NFX] = { "THROW", "REVERSE", "STUTTER", "TAPE STOP", "DEMON", "DOUBLER", "DISTORT", "PHONE", "CHORUS", "REVERB" };
static const Colour kCol[NFX] = { Colour(0xfff4693a), Colour(0xff4a9df8), Colour(0xff34d399), Colour(0xfffbbf24), Colour(0xff8f7cf6),
                                  Colour(0xff2dd4bf), Colour(0xffef4444), Colour(0xff94a3b8), Colour(0xff84cc16), Colour(0xffe879f9) };
static const float kDefMix[NFX] = { 0.85f, 0.9f, 1.0f, 1.0f, 1.0f, 0.6f, 0.45f, 1.0f, 0.6f, 0.5f };
static const double kDefLen[NFX] = { 1, 1, 0.25, 1, 2, 4, 2, 4, 4, 2 };
static const char* kDivTh[4] = { "1/8", "1/4", "1/4d", "1/2" }; static const char* kRep[4] = { "x1", "x2", "x3", "x4" };
static const int PKMAX = 180224;
struct Region { int type = 0; double s = 0, e = 0; };

struct Preset { const char* name; int cat; float mix[NFX]; int th, rep; };   // cat: 0 CLASSIC 1 SLAP 2 WIDE 3 SPECIAL;  mix: throw reverse stutter tapestop demon doubler distort phone chorus reverb
static const Preset kPresets[] = {
    { "Trap Lead", 0, { .85f, .9f, 1, 1, 1, .6f, .45f, 1, .6f, .5f }, 1, 1 },    { "Ad-lib Throw", 0, { 1, .9f, 1, 1, 1, .5f, .3f, 1, .5f, .55f }, 2, 1 },
    { "Cloud Rap", 0, { .6f, .8f, 1, 1, .9f, .8f, .2f, 1, .8f, .8f }, 1, 1 },     { "Hard Trap", 0, { .7f, .9f, 1, 1, 1, .5f, .7f, 1, .4f, .4f }, 1, 2 },
    { "Slap 1/8", 1, { .7f, .9f, 1, 1, 1, .4f, .3f, 1, .4f, .3f }, 0, 1 },        { "Dark Slap", 1, { .8f, .9f, 1, 1, 1, .3f, .5f, 1, .3f, .35f }, 0, 1 },
    { "Wide Double", 2, { .5f, .9f, 1, 1, 1, 1, .2f, 1, .9f, .4f }, 1, 1 },       { "Stereo Haze", 2, { .6f, .9f, 1, 1, 1, .8f, .1f, 1, 1, .9f }, 2, 1 },
    { "Demon Drop", 3, { .6f, .9f, 1, 1, 1, .4f, .6f, 1, .3f, .6f }, 1, 1 },      { "Telephone", 3, { .4f, .9f, 1, 1, 1, .3f, .4f, 1, .3f, .3f }, 1, 1 },
    { "Reverse Swell", 3, { .5f, 1, 1, 1, 1, .4f, .2f, 1, .4f, .8f }, 1, 1 },     { "Glitch Vox", 3, { .4f, .9f, 1, 1, 1, .5f, .5f, 1, .3f, .3f }, 1, 3 } };
static const int kNPresets = (int)(sizeof(kPresets) / sizeof(kPresets[0]));

static APVTS::ParameterLayout layout()
{
    APVTS::ParameterLayout l;
    for (int k = 0; k < NFX; ++k)
        l.add(std::make_unique<AudioParameterFloat>(ParameterID{ "mix" + String(k), 1 }, String(kName[k]) + " mix", 0.0f, 1.0f, kDefMix[k]));
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{ "thDiv", 1 }, "Throw tempo", StringArray{ "1/8", "1/4", "1/4d", "1/2" }, 1));
    l.add(std::make_unique<AudioParameterChoice>(ParameterID{ "stRep", 1 }, "Stutter ripetizioni", StringArray{ "x1", "x2", "x3", "x4" }, 1));
    l.add(std::make_unique<AudioParameterFloat>(ParameterID{ "out", 1 }, "Output", NormalisableRange<float>(-24.0f, 12.0f, 0.1f), 0.0f));
    return l;
}

struct TrapVox : AudioProcessor
{
    APVTS apvts { *this, nullptr, "STATE", layout() };
    SpinLock lock; std::array<Region, 128> regs, loc; int nRegs = 0, nloc = 0, ver = 1, lver = 0;      // zone disegnate
    std::vector<int16_t> capL, capR; int64_t capN = 0;                                                   // audio registrato (per reverse)
    std::atomic<uint8_t> pk[PKMAX]; std::atomic<int64_t> maxIdx { -1 };                                  // picchi dell'onda (colonne da 256 campioni)
    std::atomic<double> playPpq { 0.0 }, beatS { 24000.0 }; std::atomic<bool> isPlay { false }, hasPos { false }; std::atomic<uint32> lastBlock { 0 };
    tv::Engine eng; std::vector<uint16_t> mask; std::vector<tv::Rd> revA, stuA; std::vector<tv::Ts> tsA;
    std::atomic<float>* pm[NFX]; float favs[8][NFX + 3] {}; int nFavs = 0;

    TrapVox() : AudioProcessor(BusesProperties().withInput("In", AudioChannelSet::stereo()).withOutput("Out", AudioChannelSet::stereo()))
    { for (auto& p : pk) p = 0; for (int k = 0; k < NFX; ++k) pm[k] = apvts.getRawParameterValue("mix" + String(k)); }
    float v(const char* id) const { return apvts.getRawParameterValue(id)->load(); }

    void prepareToPlay(double rate, int block) override
    {
        eng.prepare(rate);
        const int64_t want = (int64_t)(jmin(rate, 96000.0) * 240.0);
        if (want != capN) { capL.assign((size_t) want, 0); capR.assign((size_t) want, 0); capN = want; }
        const size_t n = (size_t) block + 64; mask.assign(n, 0); revA.assign(n, {}); stuA.assign(n, {}); tsA.assign(n, {});
    }
    void releaseResources() override {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override
    { return l.getMainOutputChannelSet() == AudioChannelSet::stereo() && l.getMainInputChannelSet() == AudioChannelSet::stereo(); }

    void processBlock(AudioBuffer<float>& buf, MidiBuffer&) override
    {
        ScopedNoDenormals nd;
        const int N = buf.getNumSamples();
        if (buf.getNumChannels() < 2 || N <= 0) return;
        if ((int) mask.size() < N) { mask.resize((size_t) N); revA.resize((size_t) N); stuA.resize((size_t) N); tsA.resize((size_t) N); }
        double bpm = 140.0, ppq0 = 0.0; bool playing = false, pos = false;
        if (auto* ph = getPlayHead())
            if (auto p = ph->getPosition()) {
                if (auto t = p->getBpm()) bpm = jlimit(40.0, 300.0, *t);
                if (auto q = p->getPpqPosition()) { ppq0 = *q; playing = p->getIsPlaying(); pos = true; }
            }
        { SpinLock::ScopedTryLockType l(lock); if (l.isLocked() && lver != ver) { loc = regs; nloc = nRegs; lver = ver; } }
        playPpq = ppq0; isPlay = playing; hasPos = pos; lastBlock = Time::getMillisecondCounter();

        const double beat = eng.sr * 60.0 / bpm; beatS = beat;
        const int64_t idx0 = playing ? (int64_t) std::llround(ppq0 * beat) : 0; const float fr = (float)(eng.sr * 0.01), fb = (float)(eng.sr * 0.0015), fw = (float)(eng.sr * 0.003);
        const int reps = (int) v("stRep") + 1;
        const float* inL = buf.getReadPointer(0); const float* inR = buf.getReadPointer(1);
        for (int i = 0; i < N; ++i)
        {
            uint16_t m = 0; tv::Rd rv, st; tv::Ts ts;
            if (playing) {
                const double ppq = ppq0 + i / beat; const int64_t idx = idx0 + i;
                for (int r = 0; r < nloc; ++r) {
                    const Region& z = loc[(size_t) r];
                    const int64_t sI = (int64_t) std::llround(z.s * beat), eI = (int64_t) std::llround(z.e * beat), len = jmax<int64_t>(1, eI - sI);
                    if (ppq >= z.s && ppq < z.e) {
                        m |= (uint16_t)(1 << z.type);
                        if (z.type == tv::REVERSE) { const int64_t tau = idx - sI; rv.src = eI - tau; rv.g = 1.0f; rv.w = jmax(0.0f, jmin(1.0f, jmin((float) tau / fr, (float)(len - tau) / fr))); }
                        else if (z.type == tv::TAPESTOP) { ts.tau = (int)(idx - sI); ts.len = (int) len; }
                    }
                    if (z.type == tv::STUTTER) {   // le ripetizioni arrivano PRIMA della zona: copie esatte dell'audio selezionato
                        const int64_t a = sI - (int64_t) reps * len;
                        if (idx >= a && idx < sI) {
                            const int64_t tau = idx - a, o = tau % len; m |= (uint16_t)(1 << tv::STUTTER);
                            st.src = sI + o; st.g = jmin(1.0f, jmin((float) o / fb, (float)(len - o) / fb)); st.w = jmax(0.0f, jmin(1.0f, jmin((float) tau / fw, (float)(sI - idx) / fw)));
                        }
                    }
                }
                if (idx >= 0 && idx < capN) {   // registra l'audio e l'onda mentre il progetto suona
                    capL[(size_t) idx] = (int16_t) std::lrintf(jlimit(-1.0f, 1.0f, inL[i]) * 32767.0f); capR[(size_t) idx] = (int16_t) std::lrintf(jlimit(-1.0f, 1.0f, inR[i]) * 32767.0f);
                    const int64_t col = idx >> 8;
                    if (col < PKMAX) {
                        if ((idx & 255) == 0) pk[col] = 0;
                        const auto q = (uint8_t)(std::sqrt(jmin(1.0f, jmax(std::abs(inL[i]), std::abs(inR[i])))) * 255.0f);
                        if (q > pk[col].load()) pk[col] = q;
                    }
                    if (idx > maxIdx.load()) maxIdx = idx;
                }
            }
            mask[(size_t) i] = m; revA[(size_t) i] = rv; stuA[(size_t) i] = st; tsA[(size_t) i] = ts;
        }
        tv::Params P; for (int k = 0; k < NFX; ++k) P.mix[k] = pm[k]->load();
        P.thDiv = (int) v("thDiv"); P.outGain = Decibels::decibelsToGain(v("out"));
        const tv::Cap cap { capL.data(), capR.data(), capN };
        eng.process(buf.getWritePointer(0), buf.getWritePointer(1), N, bpm, mask.data(), revA.data(), stuA.data(), tsA.data(), cap, P);
    }

    AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const String getName() const override { return "TrapVox"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 6.0; }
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
        const int mx = (int) jlimit<int64_t>(0, PKMAX, (maxIdx.load() >> 8) + 1); o.writeInt(mx); for (int i = 0; i < mx; ++i) o.writeByte((char) pk[i].load());
        o.writeInt(nFavs); for (int i = 0; i < nFavs; ++i) for (int k = 0; k < NFX + 3; ++k) o.writeFloat(favs[i][k]);
    }
    void setStateInformation(const void* d, int s) override
    {
        MemoryInputStream in(d, (size_t) s, false);
        if (auto x = parseXML(in.readString())) apvts.replaceState(ValueTree::fromXml(*x));
        const int cnt = jlimit(0, 128, in.readInt());
        { SpinLock::ScopedLockType l(lock); nRegs = 0;
          for (int i = 0; i < cnt; ++i) { Region r; r.type = in.readInt(); r.s = in.readDouble(); r.e = in.readDouble();
              if (r.type >= 0 && r.type < NFX && r.e > r.s && r.s >= 0.0) regs[(size_t) nRegs++] = r; }
          ++ver; }
        const int mx = jlimit(0, PKMAX, in.readInt()); for (int i = 0; i < mx; ++i) pk[i] = (uint8_t) in.readByte();
        if (mx > 0) maxIdx = ((int64_t) mx << 8) - 1;
        nFavs = jlimit(0, 8, in.readInt()); for (int i = 0; i < nFavs; ++i) for (int k = 0; k < NFX + 3; ++k) favs[i][k] = in.readFloat();
    }
};

// ======================= INTERFACCIA =======================
using R = Rectangle<int>;
static const R WAVE { 28, 122, 716, 168 }, LANES { 28, 296, 716, 40 }, OVER { 28, 346, 716, 48 }, MAINP { 16, 62, 740, 342 }, PRESP { 772, 62, 332, 342 };
static Font bf(float h) { return Font(FontOptions(h, Font::bold)); }
static const char* kTabs[5] = { "CLASSIC", "SLAP", "WIDE", "SPECIAL", "FAVS" };
static const Colour cBg(0xff0a0a0d), cPanel(0xff131318), cLine(0xff23232b), cTxt(0xff8a8a94), cAcc(0xfff4693a), cWave(0xff0e0e12);

static void icon(Graphics& g, int kind, Rectangle<float> r, Colour c)
{
    g.setColour(c); const float cx = r.getCentreX(), cy = r.getCentreY(); Path p; const PathStrokeType st(1.7f, PathStrokeType::curved, PathStrokeType::rounded);
    if (kind == 0) { p.startNewSubPath(cx - 6, cy + 6); p.lineTo(cx - 6, cy + 2); p.lineTo(cx + 3, cy - 7); p.lineTo(cx + 7, cy - 3); p.lineTo(cx - 2, cy + 6); p.closeSubPath(); p.startNewSubPath(cx + 1, cy - 5); p.lineTo(cx + 5, cy - 1); }
    else if (kind == 1) { p.addRoundedRectangle(cx - 8, cy - 4, 16, 9, 2.0f); p.startNewSubPath(cx - 1, cy - 4); p.lineTo(cx - 1, cy + 5); }
    else if (kind == 2) { p.addEllipse(cx - 7, cy + 2, 5, 5); p.addEllipse(cx + 2, cy + 2, 5, 5); p.startNewSubPath(cx - 4, cy + 2); p.lineTo(cx + 5, cy - 7); p.startNewSubPath(cx + 4, cy + 2); p.lineTo(cx - 5, cy - 7); }
    else { p.startNewSubPath(cx - 7, cy + 7); p.lineTo(cx - 1, cy + 1); p.addEllipse(cx - 1, cy - 8, 9, 9); }
    g.strokePath(p, st);
}

struct Editor : AudioProcessorEditor, Timer
{
    TrapVox& p; double view0 = 0.0, ppb = 12.0; int tool = 0, sel = 0, cardOff = 0, tab = 0, curPreset = -1, idx = -1, mode = 0;
    bool snapOn = true, follow = true; double anchor = 0, grab = 0; bool moved = false;
    enum { DNone, DZone, DKnob, DOut, DOver } drag = DNone; int dragK = -1; float dragStart = 0; Point<int> dragPt;
    std::vector<std::vector<Region>> undo, redo;

    Editor(TrapVox& pr) : AudioProcessorEditor(pr), p(pr) { setSize(1120, 592); startTimerHz(30); }
    void timerCallback() override
    {
        if (follow && p.isPlay && drag == DNone) { const double ph = p.playPpq, vis = WAVE.getWidth() / ppb; if (ph < view0 || ph > view0 + vis * 0.92) view0 = jmax(0.0, ph - 1.0); }
        repaint();
    }
    // ---- parametri
    RangedAudioParameter* par(const String& id) { return p.apvts.getParameter(id); }
    float norm(const String& id) { return par(id)->getValue(); }
    void setNorm(const String& id, float n) { auto* q = par(id); q->beginChangeGesture(); q->setValueNotifyingHost(jlimit(0.0f, 1.0f, n)); q->endChangeGesture(); }
    int choice(const char* id) { return (int) p.apvts.getRawParameterValue(id)->load(); }
    void setChoice(const char* id, int i, int n) { setNorm(id, n > 1 ? (float) i / (float)(n - 1) : 0.0f); }
    // ---- zone
    std::vector<Region> getRegs() { SpinLock::ScopedLockType l(p.lock); return std::vector<Region>(p.regs.begin(), p.regs.begin() + p.nRegs); }
    void setRegs(const std::vector<Region>& v) { SpinLock::ScopedLockType l(p.lock); p.nRegs = (int) v.size(); for (size_t i = 0; i < v.size(); ++i) p.regs[i] = v[i]; ++p.ver; }
    void pushUndo() { undo.push_back(getRegs()); if (undo.size() > 60) undo.erase(undo.begin()); redo.clear(); }
    template <class F> void edit(F f) { SpinLock::ScopedLockType l(p.lock); f(p.regs, p.nRegs); ++p.ver; }
    int countOf(int k) { SpinLock::ScopedLockType l(p.lock); int c = 0; for (int i = 0; i < p.nRegs; ++i) c += p.regs[(size_t) i].type == k; return c; }
    double toBeat(float x) const { return view0 + (x - WAVE.getX()) / ppb; }
    double unit() const { return snapOn ? (ppb > 140 ? 0.03125 : ppb > 45 ? 0.125 : 0.25) : 1.0 / 128.0; }
    double snap(double b) const { return std::round(b / unit()) * unit(); }
    int pick(double t, bool any)
    {
        SpinLock::ScopedLockType l(p.lock); const double tol = 5.0 / ppb;
        for (int i = p.nRegs; --i >= 0;) { auto& z = p.regs[(size_t) i]; if (z.type == sel && t >= z.s - tol && t <= z.e + tol) return i; }
        if (any) for (int i = p.nRegs; --i >= 0;) { auto& z = p.regs[(size_t) i]; if (t >= z.s && t <= z.e) return i; }
        return -1;
    }
    // ---- geometri
    R tbtn(int i) const { return { 28 + i * 34, 72, 28, 28 }; }
    R abtn(int i) const { static const int w[5] = { 58, 46, 46, 62, 46 }; int x = MAINP.getRight() - 12; for (int k = 4; k >= i; --k) x -= w[k] + (k < 4 ? 6 : 0); return { x, 76, w[i], 22 }; }
    R card(int s) const { return { 16 + s * 120, 418, 112, 150 }; }
    R arrow() const { return { 734, 470, 22, 44 }; }
    R tabR(int i) const { return { 788 + i * 62, 102, 58, 18 }; }
    R pad(int i) const { return { 788 + (i % 6) * 52, 192 + (i / 6) * 46, 46, 40 }; }
    R saveR() const { return { 880, 378, 150, 18 }; }
    R outR() const { return { 880, 24, 96, 14 }; }
    Point<float> knobC(const R& c) const { return { (float) c.getCentreX(), (float)(c.getY() + 96) }; }
    int presetAt(int slot)   // slot nella scheda corrente -> indice preset (o -(1+fav))
    {
        if (tab == 4) return slot < p.nFavs ? -(1 + slot) : 0x7fffffff;
        int c = 0; for (int i = 0; i < kNPresets; ++i) if (kPresets[i].cat == tab) { if (c == slot) return i; ++c; }
        return 0x7fffffff;
    }
    void applyVals(const float* mix, int th, int rp) { for (int k = 0; k < NFX; ++k) setNorm("mix" + String(k), mix[k]); setChoice("thDiv", th, 4); setChoice("stRep", rp, 4); }
    void loadPreset(int pi)
    {
        if (pi >= 0) { applyVals(kPresets[pi].mix, kPresets[pi].th, kPresets[pi].rep); curPreset = pi; }
        else { const float* f = p.favs[-pi - 1]; applyVals(f, (int) f[NFX], (int) f[NFX + 1]); curPreset = 1000 + (-pi - 1); }
    }
    String presetName() { return curPreset < 0 ? String("NONE") : curPreset >= 1000 ? "FAV " + String(curPreset - 999) : String(kPresets[curPreset].name).toUpperCase(); }

    // ================= DISEGNO =================
    void paint(Graphics& g) override
    {
        g.fillAll(cBg);
        // intestazione
        g.setColour(Colours::white); g.fillRoundedRectangle(18, 30, 4, 10, 2); g.fillRoundedRectangle(25, 22, 4, 18, 2); g.fillRoundedRectangle(32, 27, 4, 13, 2);
        g.setColour(cAcc); { Path s; s.startNewSubPath(38, 40); s.lineTo(46, 20); g.strokePath(s, PathStrokeType(3.0f)); }
        g.setColour(Colours::white); g.setFont(bf(24.0f)); g.drawText("trapvox", 56, 14, 200, 32, Justification::left);
        const bool alive = Time::getMillisecondCounter() - p.lastBlock.load() < 500; String st; Colour sc;
        if (alive && p.hasPos && p.isPlay) { const double b = p.playPpq; st = "PLAY   " + String((int)(b / 4) + 1) + "." + String((int) std::fmod(b, 4.0) + 1); sc = Colour(0xff22c55e); }
        else if (alive && p.hasPos) { st = "FERMO"; sc = cTxt; } else if (alive) { st = "FL NON INVIA LA POSIZIONE: le zone non partono"; sc = Colour(0xffef4444); } else { st = "IN ATTESA DI FL"; sc = cTxt; }
        g.setColour(sc); g.fillEllipse(300, 26, 8, 8); g.setFont(bf(11.0f)); g.drawText(st, 314, 20, 380, 20, Justification::left);
        g.setColour(cTxt); g.setFont(bf(10.0f)); g.drawText("OUT", 836, 22, 40, 18, Justification::right);
        { const R o = outR(); g.setColour(cLine); g.fillRoundedRectangle(o.getX(), 29.0f, (float) o.getWidth(), 4.0f, 2.0f);
          const float n = norm("out"); g.setColour(cAcc); g.fillRoundedRectangle(o.getX(), 29.0f, o.getWidth() * n, 4.0f, 2.0f); g.setColour(Colours::white); g.fillEllipse(o.getX() + o.getWidth() * n - 5, 26.0f, 10, 10);
          g.setColour(Colours::white); g.setFont(bf(11.0f)); g.drawText(String(p.v("out"), 1) + " dB", 984, 22, 70, 18, Justification::left); }
        // pannello principale
        g.setColour(cPanel); g.fillRoundedRectangle(MAINP.toFloat(), 12.0f); g.setColour(cLine); g.drawRoundedRectangle(MAINP.toFloat(), 12.0f, 1.0f);
        for (int i = 0; i < 4; ++i) { const R b = tbtn(i); const bool on = tool == i; g.setColour(on ? cAcc.withAlpha(0.15f) : Colour(0xff1a1a21)); g.fillRoundedRectangle(b.toFloat(), 7.0f);
            g.setColour(on ? cAcc : cLine); g.drawRoundedRectangle(b.toFloat(), 7.0f, on ? 1.6f : 1.0f); icon(g, i, b.toFloat(), on ? cAcc : cTxt); }
        const char* an[5] = { "CLEAR", "UNDO", "REDO", "FOLLOW", "SNAP" };
        for (int i = 0; i < 5; ++i) { const R b = abtn(i); const bool on = (i == 3 && follow) || (i == 4 && snapOn);
            g.setColour(on ? cAcc.withAlpha(0.16f) : Colour(0xff1a1a21)); g.fillRoundedRectangle(b.toFloat(), 6.0f); g.setColour(on ? cAcc : cTxt); g.setFont(bf(9.5f)); g.drawText(an[i], b, Justification::centred); }
        paintRuler(g); paintWave(g); paintLanes(g); paintOver(g);
        // carte effetti
        for (int s = 0; s < 6; ++s) paintCard(g, s);
        { const R a = arrow(); g.setColour(Colour(0xff1a1a21)); g.fillRoundedRectangle(a.toFloat(), 8.0f); g.setColour(cTxt); Path t; const float cx = (float) a.getCentreX(), cy = (float) a.getCentreY(); const float d = cardOff == 0 ? 1.0f : -1.0f;
          t.startNewSubPath(cx - 3 * d, cy - 6); t.lineTo(cx + 3 * d, cy); t.lineTo(cx - 3 * d, cy + 6); g.strokePath(t, PathStrokeType(2.0f)); }
        paintPresets(g);
        g.setColour(cTxt.withAlpha(0.7f)); g.setFont(11.0f);
        g.drawText("Scegli un effetto sotto e trascina sull'onda.  STUTTER: disegna la sillaba da ripetere (le copie arrivano prima).  Rotella = zoom, Shift + rotella = scorri, tasto destro = cancella", 16, 572, 1000, 16, Justification::left);
    }
    void paintRuler(Graphics& g)
    {
        g.setFont(bf(9.5f)); const double bars = WAVE.getWidth() / ppb / 4.0; const int step = bars < 12 ? 1 : bars < 24 ? 2 : bars < 48 ? 4 : bars < 96 ? 8 : 16;
        for (int b = (int)(view0 / 4); b < view0 / 4 + bars + 1; ++b) {
            const float x = WAVE.getX() + (float)((b * 4.0 - view0) * ppb); if (x < WAVE.getX() - 1 || x > WAVE.getRight()) continue;
            g.setColour(cLine); g.fillRect(x, 112.0f, 1.0f, 8.0f);
            if (b % step == 0) { g.setColour(cTxt); g.drawText(String(b + 1), (int) x + 3, 104, 40, 12, Justification::left); }
        }
    }
    void paintWave(Graphics& g)
    {
        const R r = WAVE; g.setColour(cWave); g.fillRoundedRectangle(r.toFloat(), 8.0f); g.setColour(cLine); g.drawRoundedRectangle(r.toFloat(), 8.0f, 1.0f);
        Graphics::ScopedSaveState ss(g); g.reduceClipRegion(r);
        const auto zs = getRegs(); const double bs = p.beatS.load(); const float mid = r.getY() + r.getHeight() * 0.5f;
        for (int b = (int)view0; b < view0 + r.getWidth() / ppb + 1; ++b) { const float x = r.getX() + (float)((b - view0) * ppb); g.setColour(Colours::white.withAlpha(b % 4 == 0 ? 0.07f : 0.025f)); g.fillRect(x, (float) r.getY(), 1.0f, (float) r.getHeight()); }
        for (const auto& z : zs) {
            const float x0 = r.getX() + (float)((z.s - view0) * ppb), x1 = r.getX() + (float)((z.e - view0) * ppb); const bool s = z.type == sel;
            if (z.type == tv::STUTTER) {   // anteprima: dove cadono le ripetizioni (prima della zona)
                const int nr = choice("stRep") + 1; const float wl = x1 - x0;
                for (int q = 1; q <= nr; ++q) { const Rectangle<float> gr(x0 - q * wl, r.getY() + 6.0f, wl, r.getHeight() - 12.0f);
                    g.setColour(kCol[z.type].withAlpha(0.07f)); g.fillRoundedRectangle(gr.reduced(0.5f), 5.0f); g.setColour(kCol[z.type].withAlpha(0.45f)); g.drawRoundedRectangle(gr.reduced(0.5f), 5.0f, 1.0f); }
            }
            const Rectangle<float> zr(x0, r.getY() + 6.0f, x1 - x0, r.getHeight() - 12.0f);
            g.setColour(kCol[z.type].withAlpha(s ? 0.2f : 0.11f)); g.fillRoundedRectangle(zr, 6.0f); g.setColour(kCol[z.type].withAlpha(s ? 1.0f : 0.6f)); g.drawRoundedRectangle(zr, 6.0f, s ? 1.8f : 1.2f);
            if (x1 - x0 > 64 || (z.type == tv::STUTTER && x1 - x0 > 30)) { g.setFont(bf(9.5f)); g.drawText(z.type == tv::STUTTER ? String(kRep[choice("stRep")]) : String(kName[z.type]), (int) x0 + 8, r.getY() + 9, (int)(x1 - x0) - 12, 12, Justification::left); }
        }
        bool any = false;
        for (int x = r.getX() + 2; x < r.getRight(); x += 5) {
            const double t0 = view0 + (x - r.getX()) / ppb, t1 = t0 + 5.0 / ppb; int m = 0;
            const int64_t c0 = (int64_t)(t0 * bs) >> 8, c1 = jmax(c0, (int64_t)(t1 * bs) >> 8);
            for (int64_t c = jmax<int64_t>(0, c0); c <= c1 && c < PKMAX; ++c) m = jmax(m, (int) p.pk[c].load());
            Colour col = Colour(0xff8c8c96); const double tm = 0.5 * (t0 + t1); for (const auto& z : zs) if (tm >= z.s && tm <= z.e) col = kCol[z.type].interpolatedWith(Colours::white, 0.25f);
            if (m == 0) { g.setColour(Colour(0xff3a3a44)); g.fillRoundedRectangle((float) x, mid - 1.0f, 3.0f, 2.0f, 1.0f); continue; }
            any = true; const float h = jmax(2.0f, m / 255.0f * r.getHeight() * 0.44f); g.setColour(col); g.fillRoundedRectangle((float) x, mid - h, 3.0f, h * 2.0f, 1.5f);
        }
        if (! any) { g.setColour(cTxt); g.setFont(bf(13.0f)); g.drawText("FAI PARTIRE IL PROGETTO: QUI APPARE L'ONDA DELLA VOCE", r, Justification::centred); }
        if (p.isPlay) { const float x = r.getX() + (float)((p.playPpq - view0) * ppb); g.setColour(cAcc); g.fillRect(x - 0.5f, (float) r.getY() - 18.0f, 1.5f, r.getHeight() + 18.0f);
            Path t; t.addTriangle(x - 4, r.getY() - 18.0f, x + 5, r.getY() - 18.0f, x, r.getY() - 11.0f); g.fillPath(t); }
    }
    void paintLanes(Graphics& g)
    {
        const R r = LANES; g.setColour(cWave); g.fillRoundedRectangle(r.toFloat(), 6.0f);
        const auto zs = getRegs(); Graphics::ScopedSaveState ss(g); g.reduceClipRegion(r);
        for (int k = 0; k < NFX; ++k) { g.setColour(kCol[k].withAlpha(0.18f)); g.fillRect((float) r.getX() + 4, r.getY() + 2.0f + k * 3.8f + 1.0f, (float) r.getWidth() - 8, 1.0f); }
        for (const auto& z : zs) { const float x0 = r.getX() + (float)((z.s - view0) * ppb), x1 = r.getX() + (float)((z.e - view0) * ppb); g.setColour(kCol[z.type]); g.fillRoundedRectangle(x0, r.getY() + 2.0f + z.type * 3.8f, jmax(2.0f, x1 - x0), 3.0f, 1.5f); }
    }
    void paintOver(Graphics& g)
    {
        const R r = OVER; g.setColour(cWave); g.fillRoundedRectangle(r.toFloat(), 8.0f); const double bs = p.beatS.load();
        const double ext = jmax(64.0, (double)(p.maxIdx.load() + 1) / bs + 8.0), total = jmax(ext, view0 + WAVE.getWidth() / ppb); Graphics::ScopedSaveState ss(g); g.reduceClipRegion(r);
        for (int x = r.getX() + 4; x < r.getRight() - 4; x += 3) {
            const double t0 = (x - r.getX()) / (double) r.getWidth() * total, t1 = t0 + 3.0 / r.getWidth() * total; int m = 0;
            const int64_t c0 = (int64_t)(t0 * bs) >> 8, c1 = jmax(c0, (int64_t)(t1 * bs) >> 8); for (int64_t c = c0; c <= c1 && c < PKMAX; ++c) m = jmax(m, (int) p.pk[c].load());
            const float h = jmax(1.0f, m / 255.0f * r.getHeight() * 0.42f); g.setColour(m ? Colour(0xff6b6b75) : Colour(0xff2a2a32)); g.fillRoundedRectangle((float) x, r.getCentreY() - h, 2.0f, h * 2.0f, 1.0f);
        }
        const float vx = r.getX() + (float)(view0 / total * r.getWidth()), vw = (float)(WAVE.getWidth() / ppb / total * r.getWidth());
        g.setColour(Colours::white.withAlpha(0.07f)); g.fillRoundedRectangle(vx, (float) r.getY() + 3, vw, (float) r.getHeight() - 6, 4.0f); g.setColour(Colours::white.withAlpha(0.65f)); g.drawRoundedRectangle(vx, (float) r.getY() + 3, vw, (float) r.getHeight() - 6, 4.0f, 1.4f);
    }
    void paintCard(Graphics& g, int s)
    {
        const int k = cardOff + s; const R c = card(s); const bool on = k == sel; const int n = countOf(k);
        g.setColour(on ? Colour(0xff191920) : cPanel); g.fillRoundedRectangle(c.toFloat(), 10.0f);
        if (on) { g.setColour(kCol[k].withAlpha(0.25f)); g.drawRoundedRectangle(c.toFloat().expanded(2.0f), 11.0f, 3.0f); }
        g.setColour(on ? kCol[k] : cLine); g.drawRoundedRectangle(c.toFloat(), 10.0f, on ? 1.8f : 1.0f);
        const float dim = n > 0 || on ? 1.0f : 0.6f;
        g.setColour(Colours::white.withAlpha(dim)); g.setFont(bf(11.0f)); g.drawText(kName[k], c.getX() + 12, c.getY() + 11, 80, 14, Justification::left);
        g.setColour(cTxt); g.setFont(bf(8.5f)); g.drawText(n > 0 ? String(n) + (n == 1 ? " AREA" : " AREE") : "OFF", c.getX() + 12, c.getY() + 26, 80, 11, Justification::left);
        g.setColour(n > 0 ? kCol[k] : Colour(0xff34343d)); g.fillEllipse((float) c.getRight() - 22.0f, (float) c.getY() + 12.0f, 10.0f, 10.0f);
        if (k == tv::THROW || k == tv::STUTTER) {
            const String t = k == tv::THROW ? kDivTh[choice("thDiv")] : kRep[choice("stRep")]; const R pr(c.getX() + 12, c.getY() + 44, 36, 15);
            g.setColour(Colour(0xff1c1c24)); g.fillRoundedRectangle(pr.toFloat(), 5.0f); g.setColour(cLine); g.drawRoundedRectangle(pr.toFloat(), 5.0f, 1.0f); g.setColour(Colours::white.withAlpha(0.85f)); g.setFont(bf(9.0f)); g.drawText(t, pr, Justification::centred);
        }
        g.setColour(cTxt); g.setFont(bf(8.5f)); g.drawText("MIX", c.getRight() - 40, c.getY() + 46, 28, 11, Justification::right);
        const auto kc = knobC(c); const float v = p.pm[k]->load(), a0 = -0.75f * MathConstants<float>::pi, a1 = a0 + v * 1.5f * MathConstants<float>::pi;
        Path tr, va; tr.addCentredArc(kc.x, kc.y, 25, 25, 0, a0, 0.75f * MathConstants<float>::pi, true); va.addCentredArc(kc.x, kc.y, 25, 25, 0, a0, jmax(a0 + 0.001f, a1), true);
        g.setColour(Colour(0xff26262e)); g.strokePath(tr, PathStrokeType(3.5f, PathStrokeType::curved, PathStrokeType::rounded));
        g.setColour(kCol[k].withAlpha(dim)); g.strokePath(va, PathStrokeType(3.5f, PathStrokeType::curved, PathStrokeType::rounded));
        g.setColour(Colour(0xff1b1b22)); g.fillEllipse(kc.x - 18, kc.y - 18, 36, 36);
        g.setColour(Colours::white.withAlpha(0.9f)); g.fillEllipse(kc.x + 11.0f * std::sin(a1) - 2.2f, kc.y - 11.0f * std::cos(a1) - 2.2f, 4.4f, 4.4f);
        g.setColour(Colours::white.withAlpha(dim)); g.setFont(bf(12.0f)); g.drawText(String(roundToInt(v * 100)) + "%", c.getX(), c.getY() + 124, c.getWidth(), 16, Justification::centred);
    }
    void paintPresets(Graphics& g)
    {
        g.setColour(cPanel); g.fillRoundedRectangle(PRESP.toFloat(), 12.0f); g.setColour(cLine); g.drawRoundedRectangle(PRESP.toFloat(), 12.0f, 1.0f);
        g.setColour(Colours::white); g.setFont(bf(12.0f)); g.drawText("PRESETS", 788, 74, 100, 18, Justification::left);
        g.setColour(cAcc); g.setFont(bf(9.0f)); g.drawText(curPreset >= 0 ? "ATTIVO" : "", 880, 74, 100, 18, Justification::left);
        for (int i = 0; i < 5; ++i) { const R t = tabR(i); g.setColour(i == tab ? cAcc : cTxt); g.setFont(bf(9.0f)); g.drawText(kTabs[i], t, Justification::centred); if (i == tab) g.fillRect((float) t.getX() + 8, (float) t.getBottom(), (float) t.getWidth() - 16, 2.0f); }
        const R sb(788, 138, 300, 28); g.setColour(Colour(0xff0e0e12)); g.fillRoundedRectangle(sb.toFloat(), 8.0f); g.setColour(cLine); g.drawRoundedRectangle(sb.toFloat(), 8.0f, 1.0f);
        g.setColour(Colours::white.withAlpha(0.85f)); g.setFont(bf(10.0f)); g.drawText(presetName(), sb.withTrimmedLeft(14), Justification::centredLeft);
        for (int i = 0; i < 24; ++i) {
            const R b = pad(i); const int pi = presetAt(i); const bool has = pi != 0x7fffffff; const bool cur = has && ((pi >= 0 && pi == curPreset) || (pi < 0 && curPreset == 1000 + (-pi - 1)));
            g.setColour(cur ? cAcc.withAlpha(0.2f) : Colour(has ? 0xff1d1d25 : 0xff141419)); g.fillRoundedRectangle(b.toFloat(), 8.0f); g.setColour(cur ? cAcc : cLine); g.drawRoundedRectangle(b.toFloat(), 8.0f, cur ? 1.5f : 1.0f);
            if (has) { g.setColour(Colours::white.withAlpha(0.85f)); g.setFont(bf(8.5f)); g.drawFittedText(pi >= 0 ? String(kPresets[pi].name) : "FAV " + String(-pi), b.reduced(3), Justification::centred, 2); }
        }
        g.setColour(cTxt); g.setFont(bf(9.0f)); g.drawText("+  SALVA IMPOSTAZIONI ATTUALI", saveR().withWidth(230).withX(850), Justification::centred);
    }

    // ================= MOUSE =================
    void mouseDown(const MouseEvent& e) override
    {
        const auto pt = e.getPosition(); drag = DNone; idx = -1; moved = false; dragPt = pt;
        for (int s = 0; s < 6; ++s) if (card(s).contains(pt)) {
            const int k = cardOff + s; const R c = card(s); const auto kc = knobC(c); sel = k;
            if (c.getCentreX() > 0 && pt.getDistanceFrom(Point<int>((int) kc.x, (int) kc.y)) < 34) {
                if (e.getNumberOfClicks() >= 2) { setNorm("mix" + String(k), par("mix" + String(k))->getDefaultValue()); return; }
                drag = DKnob; dragK = k; dragStart = norm("mix" + String(k)); par("mix" + String(k))->beginChangeGesture(); }
            else if (R(c.getX() + 12, c.getY() + 44, 36, 15).contains(pt)) {
                if (k == tv::THROW) setChoice("thDiv", (choice("thDiv") + 1) % 4, 4); else if (k == tv::STUTTER) setChoice("stRep", (choice("stRep") + 1) % 4, 4); }
            return;
        }
        if (arrow().contains(pt)) { cardOff = cardOff == 0 ? 4 : 0; return; }
        for (int i = 0; i < 4; ++i) if (tbtn(i).contains(pt)) { tool = i; return; }
        for (int i = 0; i < 5; ++i) if (abtn(i).contains(pt)) {
            if (i == 0) { pushUndo(); setRegs({}); } else if (i == 1 && ! undo.empty()) { redo.push_back(getRegs()); setRegs(undo.back()); undo.pop_back(); }
            else if (i == 2 && ! redo.empty()) { undo.push_back(getRegs()); setRegs(redo.back()); redo.pop_back(); } else if (i == 3) follow = ! follow; else if (i == 4) snapOn = ! snapOn; return; }
        for (int i = 0; i < 5; ++i) if (tabR(i).contains(pt)) { tab = i; return; }
        for (int i = 0; i < 24; ++i) if (pad(i).contains(pt)) { const int pi = presetAt(i); if (pi != 0x7fffffff) loadPreset(pi); return; }
        if (saveR().withWidth(230).withX(850).contains(pt) && p.nFavs < 8) { float* f = p.favs[p.nFavs]; for (int k = 0; k < NFX; ++k) f[k] = p.pm[k]->load(); f[NFX] = (float) choice("thDiv"); f[NFX + 1] = (float) choice("stRep"); f[NFX + 2] = 0.0f; ++p.nFavs; tab = 4; curPreset = 1000 + p.nFavs - 1; return; }
        if (outR().expanded(6).contains(pt)) { if (e.getNumberOfClicks() >= 2) setNorm("out", par("out")->getDefaultValue()); else { drag = DOut; setNorm("out", (float)(pt.x - outR().getX()) / outR().getWidth()); } return; }
        if (OVER.contains(pt)) { drag = DOver; overTo(pt.x); return; }
        if (WAVE.contains(pt)) waveDown(e);
    }
    void overTo(int x)
    {
        const double bs = p.beatS.load(), ext = jmax(64.0, (double)(p.maxIdx.load() + 1) / bs + 8.0), total = jmax(ext, view0 + WAVE.getWidth() / ppb);
        view0 = jmax(0.0, (x - OVER.getX()) / (double) OVER.getWidth() * total - WAVE.getWidth() / ppb * 0.5);
    }
    void waveDown(const MouseEvent& e)
    {
        const double t = toBeat((float) e.x); idx = pick(t, e.mods.isPopupMenu() || tool != 0);
        if (e.mods.isPopupMenu() || tool == 1) { if (idx >= 0) { pushUndo(); edit([&](auto& r, int& n) { for (int i = idx; i < n - 1; ++i) r[(size_t) i] = r[(size_t) i + 1]; --n; }); } idx = -1; return; }
        if (tool == 3) { if (idx >= 0) { SpinLock::ScopedLockType l(p.lock); sel = p.regs[(size_t) idx].type; } tool = 0; idx = -1; return; }
        if (tool == 2) {
            if (idx >= 0) { const double c = snap(t); pushUndo(); edit([&](auto& r, int& n) { auto& z = r[(size_t) idx]; if (c > z.s + unit() * 0.5 && c < z.e - unit() * 0.5 && n < 128) { r[(size_t) n] = z; r[(size_t) n].s = c; z.e = c; ++n; } }); }
            idx = -1; return;
        }
        drag = DZone;
        if (idx >= 0) { Region z; { SpinLock::ScopedLockType l(p.lock); z = p.regs[(size_t) idx]; } pushUndo(); mode = std::abs(t - z.s) * ppb < 7 ? 2 : std::abs(t - z.e) * ppb < 7 ? 3 : 1; grab = t - z.s; }
        else { anchor = snap(t); mode = 0; pushUndo(); const int ty = sel; edit([&](auto& r, int& n) { if (n < 128) { r[(size_t) n].type = ty; r[(size_t) n].s = anchor; r[(size_t) n].e = anchor + kDefLen[ty]; idx = n++; } }); }
    }
    void mouseDrag(const MouseEvent& e) override
    {
        if (drag == DKnob) setNorm("mix" + String(dragK), dragStart + (dragPt.y - e.y) * (e.mods.isShiftDown() ? 0.0015f : 0.006f));
        else if (drag == DOut) setNorm("out", (float)(e.x - outR().getX()) / outR().getWidth());
        else if (drag == DOver) overTo(e.x);
        else if (drag == DZone && idx >= 0) {
            const double t = snap(toBeat((float) e.x)), u = unit(); if (e.getDistanceFromDragStartX() > 4) moved = true;
            edit([&](auto& r, int&) { auto& z = r[(size_t) idx];
                if (mode == 0) { if (moved) { z.s = jmax(0.0, jmin(anchor, t)); z.e = jmax(anchor, t); if (z.e - z.s < u) z.e = z.s + u; } }
                else if (mode == 2) z.s = jlimit(0.0, z.e - u, t); else if (mode == 3) z.e = jmax(z.s + u, t);
                else { const double len = z.e - z.s; z.s = jmax(0.0, snap(toBeat((float) e.x) - grab)); z.e = z.s + len; } });
        }
    }
    void mouseUp(const MouseEvent&) override { if (drag == DKnob) par("mix" + String(dragK))->endChangeGesture(); drag = DNone; }
    void mouseMove(const MouseEvent& e) override
    {
        auto c = MouseCursor::NormalCursor; const auto pt = e.getPosition();
        if (WAVE.contains(pt)) { c = tool == 1 ? MouseCursor::PointingHandCursor : MouseCursor::CrosshairCursor; if (tool == 0) { const double t = toBeat((float) pt.x); const int h = pick(t, false);
            if (h >= 0) { Region z; { SpinLock::ScopedLockType l(p.lock); z = p.regs[(size_t) h]; } c = std::abs(t - z.s) * ppb < 7 || std::abs(t - z.e) * ppb < 7 ? MouseCursor::LeftRightResizeCursor : MouseCursor::DraggingHandCursor; } } }
        else for (int s = 0; s < 6; ++s) if (card(s).contains(pt)) c = MouseCursor::UpDownResizeCursor;
        setMouseCursor(c);
    }
    void mouseWheelMove(const MouseEvent& e, const MouseWheelDetails& d) override
    {
        if (! (WAVE.contains(e.getPosition()) || OVER.contains(e.getPosition()) || LANES.contains(e.getPosition()))) return;
        if (e.mods.isShiftDown() || OVER.contains(e.getPosition())) view0 = jmax(0.0, view0 - (d.deltaX + d.deltaY) * 220.0 / ppb);
        else { const double tb = toBeat((float) e.x); ppb = jlimit(3.0, 900.0, ppb * (1.0 + d.deltaY * 1.2)); view0 = jmax(0.0, tb - (e.x - WAVE.getX()) / ppb); }
    }
};

AudioProcessorEditor* TrapVox::createEditor() { return new Editor(*this); }
AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new TrapVox(); }
