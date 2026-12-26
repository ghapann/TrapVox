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

// ---------- THROW / DELAY ping-pong: eco filtrato e scuro, si abbassa quando parli ----------
struct Echo {
    std::vector<float> bl, br; int w = 0, n = 4; OnePole lpL, lpR, hpL, hpR; float env = 0;
    void prepare(double sr) {
        n = (int)(sr * 6); bl.assign(n, 0.0f); br.assign(n, 0.0f); w = 0; env = 0;
        lpL.set(sr, 3300); lpR.set(sr, 3300); hpL.set(sr, 240); hpR.set(sr, 240); lpL.z = lpR.z = hpL.z = hpR.z = 0;
    }
    void run(float inL, float inR, float send, float amt, float fb, int dt, float duckAmt, float& oL, float& oR) {
        dt = std::clamp(dt, 2, n - 2);
        const int r = (w - dt + n) % n; const float a = bl[r], b = br[r], m = 0.5f * (inL + inR), ai = std::fabs(m);
        env = ai > env ? ai : env * 0.9997f;
        const float duck = 1.0f - duckAmt * std::min(1.0f, env / 0.15f);
        bl[w] = m * send + fb * std::tanh(lpL.low(hpL.high(b)));
        br[w] = fb * std::tanh(lpR.low(hpR.high(a)));
        if (++w >= n) w = 0;
        oL = a * amt * duck; oR = b * amt * duck;
    }
};

// ---------- TAPS: 4 ripetizioni ritmiche alternate destra/sinistra, senza feedback ----------
struct Taps {
    std::vector<float> b; int w = 0, n = 4; OnePole lpL, lpR, hpL, hpR;
    void prepare(double sr) { n = (int)(sr * 8); b.assign(n, 0.0f); w = 0; lpL.set(sr, 4800); lpR.set(sr, 4800); hpL.set(sr, 200); hpR.set(sr, 200); lpL.z = lpR.z = hpL.z = hpR.z = 0; }
    void run(float in, float send, float amt, int base, float& oL, float& oR) {
        base = std::clamp(base, 2, n / 5);
        b[w] = in * send; const float g[4] = { 0.8f, 0.6f, 0.44f, 0.3f }; float t[4];
        for (int k = 0; k < 4; ++k) t[k] = b[((w - base * (k + 1)) % n + n) % n] * g[k];
        if (++w >= n) w = 0;
        oL = lpL.low(hpL.high(t[0] + t[2])) * amt; oR = lpR.low(hpR.high(t[1] + t[3])) * amt;
    }
};

// ---------- PITCH SHIFTER: lettura a velocita' variabile + salti agganciati alla forma d'onda ----------
struct PShift {
    std::vector<float> bl, br, bm; int64_t wc = 0, mk = 0; double rd = 0, rd2 = 0; bool xfa = false; int xfp = 0;
    int D0 = 1200, Lj = 1500, xf = 480, S = 220; float ratio = 1.0f;
    void init(int d0, int lj, int xfl, int s, float r) {
        D0 = d0; Lj = lj; xf = xfl; S = s; ratio = r;
        int n = 1; while (n < D0 + Lj + 4 * xf + 4096) n <<= 1;
        bl.assign(n, 0.0f); br = bl; bm = bl; mk = n - 1; wc = 0; xfa = false; xfp = 0; rd = -(double)(r < 1.0f ? D0 : D0 + Lj);
    }
    float rdh(const std::vector<float>& b, double p) const {   // interpolazione cubica
        const int64_t i = (int64_t) std::floor(p); const float f = (float)(p - (double) i);
        const float y0 = b[(i - 1) & mk], y1 = b[i & mk], y2 = b[(i + 1) & mk], y3 = b[(i + 2) & mk];
        return ((((0.5f * (y3 - y0) + 1.5f * (y1 - y2)) * f + (y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3)) * f) + 0.5f * (y2 - y0)) * f + y1;
    }
    void jump() {
        const double nominal = rd + (ratio < 1.0f ? 1.0 : -1.0) * Lj; const int64_t r0 = (int64_t) std::llround(rd), n0 = (int64_t) std::llround(nominal);
        int best = 0; double bs = -1e30;
        for (int d = -S; d <= S; d += 2) {
            double dot = 0, e2 = 1e-9;
            for (int k = 0; k < xf; k += 2) { const int ka = (int)(k * ratio); const float u = bm[(r0 + ka) & mk], v = bm[(n0 + d + ka) & mk]; dot += u * v; e2 += v * v; }
            const double sc = dot / std::sqrt(e2); if (sc > bs) { bs = sc; best = d; }
        }
        rd2 = nominal + best; xfa = true; xfp = 0;
    }
    void run(float inL, float inR, float& oL, float& oR) {
        bl[wc & mk] = inL; br[wc & mk] = inR; bm[wc & mk] = 0.5f * (inL + inR); ++wc;
        float a = rdh(bl, rd), b = rdh(br, rd);
        if (xfa) {
            const float t = 0.5f - 0.5f * std::cos(kPi * (float) xfp / (float) xf);
            a += t * (rdh(bl, rd2) - a); b += t * (rdh(br, rd2) - b); rd2 += ratio; ++xfp;
        }
        rd += ratio;
        if (xfa && xfp >= xf) { rd = rd2; xfa = false; }
        else if (! xfa) { const double d = (double)(wc - 1) - rd; if ((ratio < 1.0f && d > D0 + Lj) || (ratio > 1.0f && d < D0)) jump(); }
        oL = a; oR = b;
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

enum Fx { THROW, REVERSE, STUTTER, TAPS, DEMON, DOUBLER, DISTORT, PHONE, CHORUS, REVERB, NFX };

struct Params { float mix[NFX] = { 0.85f, 0.9f, 1.0f, 0.75f, 1.0f, 0.6f, 0.45f, 1.0f, 0.6f, 0.5f }; int thDiv = 1, tpDiv = 1, stDiv = 1; float outGain = 1.0f; };
struct Cap { const int16_t* l = nullptr; const int16_t* r = nullptr; int64_t n = 0; };

struct Engine {
    enum { Idle, Armed, Loop, Delayed };
    double sr = 44100; std::vector<float> rL, rR; int rn = 1, w = 0;
    int state = Idle, start = 0, n = 0, D = 0, dn = 0, quiet = 0; bool prevAct = false; float mixS = 0, sm[NFX] = {};
    Dist dist[2]; Phone ph[2]; Chorus ch; Echo ec; Taps tp; Reverb rv; PShift demon, dbl1, dbl2; OnePole dmLp[2];

    void prepare(double s) {
        sr = s; rn = (int)(sr * 10); rL.assign(rn, 0.0f); rR.assign(rn, 0.0f); w = 0;
        state = Idle; D = 0; n = 0; dn = 0; quiet = 0; prevAct = false; mixS = 0; for (auto& v : sm) v = 0;
        for (auto& d : dist) d.prepare(sr);
        for (auto& p : ph) { p.update(sr, 0.65f); p.h1.reset(); p.h2.reset(); p.l1.reset(); p.l2.reset(); }
        ch.prepare(sr); ec.prepare(sr); tp.prepare(sr); rv.prepare(sr);
        const double k = sr / 48000.0;
        demon.init((int)(1500 * k), (int)(1800 * k), (int)(600 * k), (int)(300 * k), std::pow(2.0f, -8.0f / 12.0f));
        dbl1.init((int)(900 * k), (int)(900 * k), (int)(420 * k), (int)(200 * k), 1.0075f);
        dbl2.init((int)(1250 * k), (int)(900 * k), (int)(420 * k), (int)(200 * k), 0.9925f);
        for (auto& l : dmLp) { l.set(sr, 6500); l.z = 0; }
    }

    // mask: bit k = effetto k attivo. stRem: campioni che mancano alla fine della zona STUTTER.
    // revSrc/revG: dove leggere (indice nella registrazione) e con che volume, per la zona REVERSE.
    void process(float* L, float* R, int N, double bpm, const uint16_t* mask, const int* stRem,
                 const int64_t* revSrc, const float* revG, const Cap& cap, const Params& P) {
        const double beat = sr * 60.0 / bpm, sdiv[3] = { 0.5, 0.25, 0.125 }, thm[4] = { 0.5, 1.0, 1.5, 2.0 }, tpm[4] = { 0.25, 0.5, 0.75, 1.0 };
        const int Ls = std::max(64, (int)(beat * sdiv[std::clamp(P.stDiv, 0, 2)]));
        const int dtTh = (int)(beat * thm[std::clamp(P.thDiv, 0, 3)]), dtTp = (int)(beat * tpm[std::clamp(P.tpDiv, 0, 3)]);
        const float drive = 12.6f, ramp = 1.0f / (0.006f * (float) sr);
        const int fade = std::max(8, (int)(sr * 0.003)), pre = (int)(sr * 0.004), qmax = (int)(sr * 0.12), dmax = (int)(sr * 4.0);

        for (int i = 0; i < N; ++i) {
            const uint16_t m = mask ? mask[i] : 0;
            for (int k = 0; k < NFX; ++k) sm[k] += std::clamp((float)((m >> k) & 1) - sm[k], -ramp, ramp);
            float x[2] = { L[i], R[i] };
            rL[w] = x[0]; rR[w] = x[1];

            // --- STUTTER: aspetta l'inizio della parola, ripete la prima sillaba, poi arriva la parola intera
            const bool act = (m >> STUTTER & 1) != 0;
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
                    ++dn; if (std::max(std::fabs(sv[0]), std::fabs(x[0])) < 0.01f) ++quiet; else quiet = 0;
                    if (quiet > qmax || dn > dmax) state = Idle;
                }
            }
            mixS += std::clamp(((state == Loop || state == Delayed) ? P.mix[STUTTER] : 0.0f) - mixS, -ramp, ramp);
            if (mixS > 0.0f) { x[0] += mixS * (sv[0] - x[0]); x[1] += mixS * (sv[1] - x[1]); }

            // --- REVERSE: legge all'indietro l'audio registrato dentro la zona
            if (sm[REVERSE] > 0.0f && revSrc && cap.l) {
                const int64_t s = revSrc[i];
                if (s >= 0 && s < cap.n) {
                    const float g = revG[i] * sm[REVERSE] * P.mix[REVERSE], rl = cap.l[s] * (1.0f / 32768.0f), rr = cap.r[s] * (1.0f / 32768.0f);
                    x[0] += revG[i] > 0 ? g * (rl - x[0]) : 0.0f; x[1] += revG[i] > 0 ? g * (rr - x[1]) : 0.0f;
                }
            }
            // --- DEMON: voce piu' bassa e scura
            float d0, d1; demon.run(x[0], x[1], d0, d1);
            { const float dd[2] = { d0, d1 }; for (int c = 0; c < 2; ++c) { const float wv = std::tanh(1.4f * dmLp[c].low(dd[c])) * 0.78f; x[c] += sm[DEMON] * P.mix[DEMON] * (wv - x[c]); } }
            // --- DOUBLER: due voci appena stonate e in ritardo, una per lato
            { float a0, a1, b0, b1; dbl1.run(x[0], x[1], a0, a1); dbl2.run(x[0], x[1], b0, b1);
              const float g = sm[DOUBLER] * P.mix[DOUBLER] * 0.8f; x[0] += g * (0.75f * a0 + 0.3f * b0); x[1] += g * (0.3f * a1 + 0.75f * b1); }
            // --- DISTORT (in parallelo) e PHONE
            for (int c = 0; c < 2; ++c) {
                x[c] += sm[DISTORT] * P.mix[DISTORT] * (dist[c].run(x[c], drive) - x[c]);
                x[c] += sm[PHONE] * P.mix[PHONE] * (ph[c].run(x[c]) - x[c]);
            }
            float cl, cr, el, er, tl, tr, rl, rr;
            ch.run(x[0], x[1], P.mix[CHORUS] * sm[CHORUS], cl, cr); x[0] += cl; x[1] += cr;
            tp.run(0.5f * (x[0] + x[1]), sm[TAPS], P.mix[TAPS], dtTp, tl, tr); x[0] += tl; x[1] += tr;
            ec.run(x[0], x[1], sm[THROW], P.mix[THROW] * 1.1f, 0.56f, dtTh, 0.35f, el, er); x[0] += el; x[1] += er;
            rv.run(0.5f * (x[0] + x[1]) * sm[REVERB], rl, rr); x[0] += rl * P.mix[REVERB] * 1.3f; x[1] += rr * P.mix[REVERB] * 1.3f;

            for (int c = 0; c < 2; ++c) {   // volume finale e limitatore morbido
                float y = x[c] * P.outGain; const float a = std::fabs(y);
                if (a > 0.9f) y = std::copysign(0.9f + 0.1f * std::tanh((a - 0.9f) / 0.1f), y);
                x[c] = std::isfinite(y) ? y : 0.0f;
            }
            L[i] = x[0]; R[i] = x[1];
            if (++w >= rn) w = 0;
        }
    }
};
} // namespace tv
