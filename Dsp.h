// TrapVox - motore audio (nessuna dipendenza da JUCE)
#pragma once
#include <vector>
#include <cmath>
#include <cstdint>
#include <algorithm>

namespace tv {
constexpr float kPi = 3.14159265358979f, k2Pi = 6.28318530717959f;

struct OnePole {
    float a = 0.1f, z = 0.0f;
    void set(double sr, double f) { a = 1.0f - (float) std::exp(-2.0 * kPi * f / sr); }
    float low(float x)  { z += a * (x - z); return z; }
    float high(float x) { z += a * (x - z); return x - z; }
};

struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    void set(double B0, double B1, double B2, double A0, double A1, double A2)
    { b0 = (float)(B0 / A0); b1 = (float)(B1 / A0); b2 = (float)(B2 / A0); a1 = (float)(A1 / A0); a2 = (float)(A2 / A0); }
    void lowpass(double sr, double f, double q)  { double w = 2 * kPi * f / sr, c = std::cos(w), al = std::sin(w) / (2 * q); set((1 - c) / 2, 1 - c, (1 - c) / 2, 1 + al, -2 * c, 1 - al); }
    void highpass(double sr, double f, double q) { double w = 2 * kPi * f / sr, c = std::cos(w), al = std::sin(w) / (2 * q); set((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + al, -2 * c, 1 - al); }
    void peak(double sr, double f, double q, double dB)
    { double A = std::pow(10.0, dB / 40), w = 2 * kPi * f / sr, c = std::cos(w), al = std::sin(w) / (2 * q); set(1 + al * A, -2 * c, 1 - al * A, 1 + al / A, -2 * c, 1 - al / A); }
    float run(float x) { float y = b0 * x + z1; z1 = b1 * x - a1 * y + z2; z2 = b2 * x - a2 * y; return y; }
    void reset() { z1 = z2 = 0; }
};

struct DL {   // linea di ritardo con lettura frazionaria
    std::vector<float> b; int w = 0, n = 4;
    void init(int size) { n = std::max(4, size); b.assign(n, 0.0f); w = 0; }
    void push(float x) { b[w] = x; if (++w >= n) w = 0; }
    float read(float d) const {
        float p = (float) w - d; while (p < 0) p += (float) n;
        int i = (int) p; float f = p - (float) i; if (i >= n) i -= n; int j = i + 1; if (j >= n) j = 0;
        return b[i] + f * (b[j] - b[i]);
    }
};

// ---------- RIVERBERO: 8 linee in feedback (FDN) con diffusione, modulazione e smorzamento ----------
struct Reverb {
    static const int N = 8;
    DL line[N], pre; float len[N], g[N], lz[N], ph[N], inc[N], lk = 0.3f; int preS = 1;
    struct AP { std::vector<float> b; int i = 0; float g = 0.6f;
        void init(int n) { b.assign(std::max(2, n), 0.0f); i = 0; }
        float run(float x) { float d = b[i], w = x + g * d; b[i] = w; if (++i >= (int) b.size()) i = 0; return d - g * w; } } ap[4];
    OnePole hp;
    void prepare(double sr) {
        const double ms[N] = { 29.7, 37.1, 41.1, 43.7, 53.3, 61.9, 67.3, 73.9 }, rt60 = 2.4;
        for (int i = 0; i < N; ++i) {
            len[i] = (float)(ms[i] * sr / 1000.0); line[i].init((int) len[i] + 16);
            g[i] = (float) std::pow(10.0, -3.0 * (ms[i] / 1000.0) / rt60);
            lz[i] = 0; ph[i] = 0.8f * (float) i; inc[i] = (float)(2 * kPi * (0.11 + 0.03 * i) / sr);
        }
        lk = 1.0f - (float) std::exp(-2.0 * kPi * 4500.0 / sr);
        pre.init((int)(sr * 0.06)); preS = (int)(sr * 0.028);
        const int apl[4] = { 142, 107, 379, 277 };
        for (int k = 0; k < 4; ++k) ap[k].init((int)(apl[k] * sr / 44100.0));
        hp.set(sr, 160.0); hp.z = 0;
    }
    void run(float in, float& oL, float& oR) {
        float x = hp.high(in); pre.push(x); x = pre.read((float) preS);
        for (auto& a : ap) x = a.run(x);
        float t[N], sum = 0;
        for (int i = 0; i < N; ++i) {
            const float d = len[i] + 3.0f * std::sin(ph[i]); ph[i] += inc[i]; if (ph[i] > k2Pi) ph[i] -= k2Pi;
            lz[i] += lk * (line[i].read(d) - lz[i]); t[i] = lz[i] * g[i]; sum += t[i];
        }
        const float fb = sum * 0.25f;
        for (int i = 0; i < N; ++i) line[i].push(t[i] - fb + x * 0.354f);
        oL = t[0] - t[1] + t[2] - t[3] + t[4] - t[5] + t[6] - t[7];
        oR = t[0] + t[1] - t[2] - t[3] + t[4] + t[5] - t[6] - t[7];
    }
};

// ---------- DELAY ping-pong: eco filtrato e scuro, si abbassa quando parli (ducking) ----------
struct Echo {
    std::vector<float> bl, br; int w = 0, n = 4; OnePole lpL, lpR, hpL, hpR; float env = 0;
    void prepare(double sr) {
        n = (int)(sr * 4); bl.assign(n, 0.0f); br.assign(n, 0.0f); w = 0; env = 0;
        lpL.set(sr, 3500); lpR.set(sr, 3500); hpL.set(sr, 220); hpR.set(sr, 220); lpL.z = lpR.z = hpL.z = hpR.z = 0;
    }
    void run(float inL, float inR, float send, float amt, int dt, float& oL, float& oR) {
        dt = std::clamp(dt, 2, n - 2);
        const int r = (w - dt + n) % n; const float a = bl[r], b = br[r], m = 0.5f * (inL + inR), ai = std::fabs(m);
        env = ai > env ? ai : env * 0.9997f;
        const float duck = 1.0f - 0.6f * std::min(1.0f, env / 0.15f);
        bl[w] = m * send + 0.42f * std::tanh(lpL.low(hpL.high(b)));
        br[w] = 0.42f * std::tanh(lpR.low(hpR.high(a)));
        if (++w >= n) w = 0;
        oL = a * amt * duck; oR = b * amt * duck;
    }
};

// ---------- CHORUS: 4 voci che ondeggiano, larghe in stereo ----------
struct Chorus {
    std::vector<float> b; int w = 0, n = 4; float ph[4], inc[4]; double sr = 44100;
    void prepare(double s) {
        sr = s; n = (int)(sr * 0.08); b.assign(n, 0.0f); w = 0;
        const double r[4] = { 0.31, 0.43, 0.57, 0.73 };
        for (int i = 0; i < 4; ++i) { ph[i] = 1.57f * (float) i; inc[i] = (float)(2 * kPi * r[i] / sr); }
    }
    void run(float inL, float inR, float amt, float& oL, float& oR) {
        b[w] = 0.5f * (inL + inR);
        const float base[4] = { 0.0120f, 0.0165f, 0.0215f, 0.0270f }, dep = 0.0015f + 0.0015f * amt; float v[4];
        for (int i = 0; i < 4; ++i) {
            const float d = (base[i] + dep * std::sin(ph[i])) * (float) sr; ph[i] += inc[i]; if (ph[i] > k2Pi) ph[i] -= k2Pi;
            float p = (float) w - d; if (p < 0) p += (float) n;
            int i0 = (int) p; float f = p - (float) i0; int i1 = i0 + 1 >= n ? 0 : i0 + 1; v[i] = b[i0] + f * (b[i1] - b[i0]);
        }
        if (++w >= n) w = 0;
        oL = (v[0] + v[2] + 0.5f * (v[1] + v[3])) * 0.33f * amt;
        oR = (v[1] + v[3] + 0.5f * (v[0] + v[2])) * 0.33f * amt;
    }
};

// ---------- DISTORSIONE: saturazione anti-aliasing (ADAA), tono vocale, volume automatico ----------
struct Dist {
    Biquad hp, pre, lp; OnePole dc; float uPrev = 0, enIn = 0, enOut = 0, gn = 1, ke = 0.001f;
    void prepare(double sr) {
        hp.highpass(sr, 110, 0.707); pre.peak(sr, 2500, 0.8, 4.0); lp.lowpass(sr, 8500, 0.707); dc.set(sr, 40);
        hp.reset(); pre.reset(); lp.reset(); dc.z = 0; uPrev = enIn = enOut = 0; gn = 1; ke = 1.0f - (float) std::exp(-1.0 / (0.05 * sr));
    }
    static float lc(float x) { x = std::fabs(x); return x + std::log1p(std::exp(-2.0f * x)) - 0.6931472f; }   // log(cosh)
    float run(float x, float drive) {
        const float u = pre.run(hp.run(x)) * drive + 0.25f, d = u - uPrev;
        float y = std::fabs(d) < 1e-3f ? std::tanh(0.5f * (u + uPrev)) : (lc(u) - lc(uPrev)) / d; uPrev = u;
        y = lp.run(dc.high(y));
        enIn += ke * (x * x - enIn); enOut += ke * (y * y - enOut);
        gn += 0.002f * (std::min(4.0f, std::sqrt((enIn + 1e-7f) / (enOut + 1e-7f))) - gn);
        return y * gn * 0.9f;
    }
};

// ---------- TELEFONO: banda stretta con un po' di grana ----------
struct Phone {
    Biquad h1, h2, l1, l2;
    void update(double sr, float amt) {
        const double fh = 300 + 500 * amt, fl = 5200 - 2400 * amt;
        h1.highpass(sr, fh, 0.7); h2.highpass(sr, fh, 0.7); l1.lowpass(sr, fl, 0.7); l2.lowpass(sr, fl, 0.7);
    }
    float run(float x) { return std::tanh(1.8f * l2.run(l1.run(h2.run(h1.run(x))))) * 0.8f; }
};

struct Params { int stDiv = 1, dlTime = 1; float diAmt = 0.4f, phAmt = 0.7f, chAmt = 0.6f, dlAmt = 0.45f, rvAmt = 0.4f; };

// bit della maschera: 0 stutter, 1 distorsione, 2 telefono, 3 chorus, 4 delay, 5 riverbero
struct Engine {
    enum { Idle, Armed, Loop, Delayed };
    double sr = 44100; std::vector<float> rL, rR; int rn = 1, w = 0;
    int state = Idle, start = 0, n = 0, D = 0, dn = 0, quiet = 0; bool prevAct = false; float mixS = 0, sm[6] = {};
    Dist dist[2]; Phone ph[2]; Chorus ch; Echo ec; Reverb rv;

    void prepare(double s) {
        sr = s; rn = (int)(sr * 10); rL.assign(rn, 0.0f); rR.assign(rn, 0.0f); w = 0;
        state = Idle; D = 0; n = 0; dn = 0; quiet = 0; prevAct = false; mixS = 0; for (auto& v : sm) v = 0;
        for (auto& d : dist) d.prepare(sr);
        for (auto& p : ph) { p.update(sr, 0.7f); p.h1.reset(); p.h2.reset(); p.l1.reset(); p.l2.reset(); }
        ch.prepare(sr); ec.prepare(sr); rv.prepare(sr);
    }

    // stRem[i] = campioni che mancano alla fine della zona stutter attiva (serve per arrotondare le ripetizioni)
    void process(float* L, float* R, int N, double bpm, const uint8_t* mask, const int* stRem, const Params& P) {
        const double beat = sr * 60.0 / bpm, sdiv[3] = { 0.5, 0.25, 0.125 }, tdiv[4] = { 0.5, 0.75, 1.0, 1.5 };
        const int Ls = std::max(64, (int)(beat * sdiv[std::clamp(P.stDiv, 0, 2)]));
        const int dt = (int)(beat * tdiv[std::clamp(P.dlTime, 0, 3)]);
        const float drive = std::pow(10.0f, (4.0f + P.diAmt * 30.0f) / 20.0f), ramp = 1.0f / (0.006f * (float) sr);
        const int fade = std::max(8, (int)(sr * 0.003)), pre = (int)(sr * 0.004), qmax = (int)(sr * 0.12), dmax = (int)(sr * 4.0);
        for (auto& p : ph) p.update(sr, P.phAmt);

        for (int i = 0; i < N; ++i) {
            const uint8_t m = mask ? mask[i] : 0;
            for (int k = 0; k < 6; ++k) sm[k] += std::clamp((float)((m >> k) & 1) - sm[k], -ramp, ramp);
            float x[2] = { L[i], R[i] };
            rL[w] = x[0]; rR[w] = x[1];

            // STUTTER: aspetta l'inizio della parola, ripete la prima sillaba, poi fa arrivare la parola intera
            const bool act = (m & 1) != 0;
            if (act && ! prevAct && (state == Idle || state == Delayed)) state = Armed;
            if (state == Armed) {
                if (! act) state = Idle;
                else if (std::max(std::fabs(x[0]), std::fabs(x[1])) > 0.02f) { start = (w - pre + rn) % rn; n = pre; state = Loop; }
            }
            prevAct = act;
            if (state == Loop && n >= Ls && n % Ls == 0 && (! act || (stRem && stRem[i] < Ls / 2))) { state = Delayed; D = n; dn = 0; quiet = 0; }
            float sv[2] = { 0, 0 };
            if (state == Loop) {
                const int off = n % Ls, idx = (start + off) % rn;
                const float g = std::min(1.0f, (float)(Ls - off) / fade) * (n >= Ls ? std::min(1.0f, (float) off / fade) : 1.0f);
                sv[0] = rL[idx] * g; sv[1] = rR[idx] * g; ++n;
            } else if (mixS > 0.0f || state == Delayed) {
                const int idx = (w - D + rn) % rn; const float g = state == Delayed ? std::min(1.0f, (float) dn / fade) : 1.0f;
                sv[0] = rL[idx] * g; sv[1] = rR[idx] * g;
                if (state == Delayed) {
                    ++dn;
                    if (std::max(std::fabs(sv[0]), std::fabs(x[0])) < 0.01f) ++quiet; else quiet = 0;
                    if (quiet > qmax || dn > dmax) state = Idle;
                }
            }
            mixS += std::clamp(((state == Loop || state == Delayed) ? 1.0f : 0.0f) - mixS, -ramp, ramp);
            if (mixS > 0.0f) { x[0] += mixS * (sv[0] - x[0]); x[1] += mixS * (sv[1] - x[1]); }

            for (int c = 0; c < 2; ++c) {
                x[c] += sm[1] * (dist[c].run(x[c], drive) - x[c]);   // DISTORSIONE
                x[c] += sm[2] * (ph[c].run(x[c]) - x[c]);            // TELEFONO
            }
            float cl, cr, el, er, rl, rr;
            ch.run(x[0], x[1], P.chAmt * sm[3], cl, cr); x[0] += cl; x[1] += cr;                                  // CHORUS
            ec.run(x[0], x[1], sm[4], P.dlAmt, dt, el, er); x[0] += el; x[1] += er;                               // DELAY
            rv.run(0.5f * (x[0] + x[1]) * sm[5], rl, rr); x[0] += rl * P.rvAmt * 1.3f; x[1] += rr * P.rvAmt * 1.3f; // RIVERBERO
            if (! std::isfinite(x[0]) || ! std::isfinite(x[1])) x[0] = x[1] = 0.0f;
            L[i] = x[0]; R[i] = x[1];
            if (++w >= rn) w = 0;
        }
    }
};
} // namespace tv
