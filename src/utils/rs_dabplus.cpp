// The Reed-Solomon code of the DAB+ audio super frame (ETSI TS 102 563 clause 6)

#include "rs_dabplus.hpp"

#include <array>
#include <cstring>

namespace dvbdab {

namespace {

constexpr int N = 120;       // code word
constexpr int K = 110;       // data
constexpr int NROOTS = 10;   // parity bytes: 2t
constexpr int T = 5;

// GF(2^8) with x^8 + x^4 + x^3 + x^2 + 1 (0x11D), alpha = 2
struct Gf {
    std::array<uint8_t, 512> exp{};
    std::array<int, 256> log{};
    std::array<uint8_t, NROOTS + 1> gen{};   // G(x), gen[0] the coefficient of x^NROOTS

    Gf() {
        int x = 1;
        for (int i = 0; i < 255; i++) {
            exp[i] = static_cast<uint8_t>(x);
            log[x] = i;
            x <<= 1;
            if (x & 0x100) x ^= 0x11D;
        }
        for (int i = 255; i < 512; i++) exp[i] = exp[i - 255];
        log[0] = -1;
        // G(x) = prod (x + alpha^i), i = 0 .. 9; coefficients highest first
        gen.fill(0);
        gen[0] = 1;
        int deg = 0;
        for (int i = 0; i < NROOTS; i++) {
            // multiply by (x + alpha^i)
            std::array<uint8_t, NROOTS + 1> next{};
            for (int k = 0; k <= deg; k++) {
                next[k] ^= gen[k];                                   // * x
                next[k + 1] ^= mul(gen[k], exp[i]);                  // * alpha^i
            }
            gen = next;
            deg++;
        }
    }
    uint8_t mul(uint8_t a, uint8_t b) const {
        if (!a || !b) return 0;
        return exp[log[a] + log[b]];
    }
    uint8_t div(uint8_t a, uint8_t b) const {   // b != 0
        if (!a) return 0;
        return exp[(log[a] - log[b] + 255) % 255];
    }
    uint8_t pow_alpha(int e) const { return exp[((e % 255) + 255) % 255]; }
};

const Gf& gf() {
    static const Gf g;
    return g;
}

} // namespace

void rsDabPlusEncode(const uint8_t* data, uint8_t* parity) {
    const Gf& g = gf();
    // the remainder of data(x) * x^10 divided by G(x) (the 135 leading
    // zeros of the shortened code change nothing in it)
    std::array<uint8_t, NROOTS> r{};
    for (int i = 0; i < K; i++) {
        uint8_t fb = data[i] ^ r[0];
        for (int k = 0; k < NROOTS - 1; k++) r[k] = r[k + 1] ^ g.mul(fb, g.gen[k + 1]);
        r[NROOTS - 1] = g.mul(fb, g.gen[NROOTS]);
    }
    std::memcpy(parity, r.data(), NROOTS);
}

int rsDabPlusDecode(uint8_t* cw) {
    const Gf& g = gf();
    // byte k of the code word is the coefficient of x^(N - 1 - k)
    // syndromes S_j = c(alpha^j), j = 0 .. 9
    std::array<uint8_t, NROOTS> S{};
    bool clean = true;
    for (int j = 0; j < NROOTS; j++) {
        uint8_t a = g.pow_alpha(j), v = 0;
        for (int k = 0; k < N; k++) v = static_cast<uint8_t>(g.mul(v, a) ^ cw[k]);
        S[j] = v;
        if (v) clean = false;
    }
    if (clean) return 0;

    // Berlekamp-Massey: the error locator Lambda(x) = 1 + L1 x + ...
    std::array<uint8_t, NROOTS + 1> L{}, B{}, Tmp{};
    L[0] = 1;
    B[0] = 1;
    int len = 0, m = 1;
    uint8_t b = 1;
    for (int n = 0; n < NROOTS; n++) {
        uint8_t d = S[n];
        for (int i = 1; i <= len; i++) d ^= g.mul(L[i], S[n - i]);
        if (!d) {
            m++;
            continue;
        }
        Tmp = L;
        uint8_t coef = g.div(d, b);
        for (int i = 0; i + m <= NROOTS; i++) L[i + m] ^= g.mul(coef, B[i]);
        if (2 * len <= n) {
            len = n + 1 - len;
            B = Tmp;
            b = d;
            m = 1;
        } else {
            m++;
        }
    }
    if (len > T) return -1;

    // Chien search over the positions of the code word: an error at byte k
    // has the locator X = alpha^(N - 1 - k), a root of Lambda at X^-1
    std::array<int, T> pos{};
    int found = 0;
    for (int k = 0; k < N; k++) {
        int e = N - 1 - k;
        uint8_t xinv = g.pow_alpha(-e), v = 0, p = 1;
        for (int i = 0; i <= len; i++) {
            v ^= g.mul(L[i], p);
            p = g.mul(p, xinv);
        }
        if (!v) {
            if (found == T) return -1;
            pos[found++] = k;
        }
    }
    if (found != len) return -1;   // roots outside the shortened code word: too many errors

    // Omega(x) = S(x) Lambda(x) mod x^10
    std::array<uint8_t, NROOTS> O{};
    for (int i = 0; i < NROOTS; i++) {
        uint8_t v = 0;
        for (int j = 0; j <= i && j <= len; j++) v ^= g.mul(L[j], S[i - j]);
        O[i] = v;
    }
    // Forney, the first root alpha^0: e = X * Omega(X^-1) / Lambda'(X^-1)
    std::array<uint8_t, T> val{};
    for (int f = 0; f < found; f++) {
        int e = N - 1 - pos[f];
        uint8_t x = g.pow_alpha(e), xinv = g.pow_alpha(-e);
        uint8_t om = 0, p = 1;
        for (int i = 0; i < NROOTS; i++) {
            om ^= g.mul(O[i], p);
            p = g.mul(p, xinv);
        }
        // Lambda'(x): the odd terms, i L_i x^(i-1) = L_i x^(i-1) for odd i in GF(2^m)
        uint8_t dl = 0;
        p = 1;   // xinv^(i-1)
        for (int i = 1; i <= len; i++) {
            if (i & 1) dl ^= g.mul(L[i], p);
            p = g.mul(p, xinv);
        }
        if (!dl) return -1;
        val[f] = g.mul(x, g.div(om, dl));
    }
    for (int f = 0; f < found; f++) cw[pos[f]] ^= val[f];
    // (a word that still has syndromes is one the code could not correct)
    for (int j = 0; j < NROOTS; j++) {
        uint8_t a = g.pow_alpha(j), v = 0;
        for (int k = 0; k < N; k++) v = static_cast<uint8_t>(g.mul(v, a) ^ cw[k]);
        if (v) {
            for (int f = 0; f < found; f++) cw[pos[f]] ^= val[f];
            return -1;
        }
    }
    return found;
}

RsSuperframeResult rsDabPlusSuperframe(uint8_t* sf, size_t s) {
    RsSuperframeResult r;
    std::array<uint8_t, N> cw{};
    for (size_t i = 0; i < s; i++) {
        for (int j = 0; j < N; j++) cw[j] = sf[i + j * s];
        int n = rsDabPlusDecode(cw.data());
        if (n < 0) {
            r.failed++;
        } else if (n > 0) {
            r.corrected += static_cast<size_t>(n);
            for (int j = 0; j < N; j++) sf[i + j * s] = cw[j];
        }
    }
    return r;
}

} // namespace dvbdab
