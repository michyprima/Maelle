// How the Wii U's GPU rounds, for each step where it can differ from exact math; see README.md for what was checked how
// Copyright 2026 michyprima
#pragma once

#include <array>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

struct Rules {
    // LATTE_RULES=name=value,... changes a rule for a run, to try others against a console's results
    int snapMode = 0; // 0 cuts positions down to 1/256 of a pixel, 1 rounds them to the nearest
    int mantissaBits = 12; // Of colors for 8-bit targets, 0 for all of them
    int quadSplit = 1; // Which corners a quad's diagonal joins: 0 the first and third, 1 the second and fourth

    // Where the 4 samples of a pixel are, in 1/16 of a pixel from its center
    int sample4[4][2] = { { -2, -6 }, { 6, -2 }, { -6, 2 }, { 2, 6 } };
    int sample2[2][2] = { { 4, 4 }, { -4, -4 } }; // Or the 2

    int readsDrawn = 0; // Whether a draw reads what it already drew, when it reads what it draws to
    int dropOutside = 1; // Whether shapes all beyond one side of the view are dropped

    void init() {
        const char *text = getenv("LATTE_RULES");
        auto option = [&](const char *name, int &value) {
            const char *at = text ? strstr(text, name) : nullptr;
            if (at && at[strlen(name)] == '=') value = atoi(at + strlen(name) + 1);
        };
        option("snap", snapMode);
        option("mantissa", mantissaBits);
        option("quads", quadSplit);
        option("drop", dropOutside);
        option("reads", readsDrawn);
    }

    int32_t snap(double v) const { return int32_t(floor(v * 256 + (snapMode == 1 ? 0.5 : 0))); }
    // What RECIP gives is the exact reciprocal cut to 24 bits or one step more, and which one depends only on the mantissa but
    // follows no rule that was found. So there's a bit for each mantissa, measured on the console, that tells whether it's
    // unlike rounding up from 0.7 of the last bit
    static const int MANTISSAS = 1 << 23;
    std::vector<uint8_t> recipUp;
    float recip(float v) const {
        uint32_t bits;
        memcpy(&bits, &v, 4);
        int e = (bits >> 23) & 0xFF, n = bits & (MANTISSAS - 1);
        if (e < 1 || e > 252) return 1.0f / v; // Zero, infinity and results too small for a normal float
        uint64_t m = MANTISSAS + n, one = uint64_t(1) << 47, cut = one / m, left = one % m;
        bool up = (left * 100 >= 70 * m) != ((recipUp[n / 8] >> (7 - n % 8)) & 1);
        float r = float((cut + up) * power(103 - e)); // 2^-24 for the step, and 127 - e for the size
        return (bits >> 31) ? -r : r;
    }
    // A vertex's 1/W, right for all mantissas: a line for each 64th of the mantissa gives 14 bits, and one step gets closer. The
    // mantissa's bits that the lines don't use count as a half when any of them is set
    static float recipW(float w) {
        uint32_t bits;
        memcpy(&bits, &w, 4);
        int e = (bits >> 23) & 0xFF;
        if (e < 1 || e > 252) return 1.0f / w; // Zero, infinity and results too small for a normal float
        int64_t m = MANTISSAS + (bits & (MANTISSAS - 1)), x = 64 + ((m >> 17) & 63), part = ((m >> 10) & 127) * 2 + ((m & 1023) != 0);
        int64_t first = ((1 << 21) / x * 128 - (1 << 20) / (x * (x + 1)) * part) >> 8;
        float r = float(((first * ((1 << 27) - (first * m >> 11)) + 0x8000) >> 16) * power(103 - e));
        return (bits >> 31) ? -r : r;
    }
    // The place on the screen, and the depth. The first product is cut 25 bits below its factors' exponents: fits which pixels
    // every shape in the check covers, and all 278 vertices' depths the console's results tell
    static double toScreen(float v, float rw, float scale, float offset) {
        double scaled = (v == 0 || scale == 0) ? 0 : cutTo(double(v) * scale, exponent(v) + exponent(scale) - 25);
        return add(cut(scaled * rw, 24), offset);
    }

    // How values between vertices are worked out, found from the console's results in check.cpp's shapes. The weights of two
    // vertices count from a third: the one with the largest 1/W, then the corner of a right triangle along the axes if all three
    // have the same, then the leftmost, then the highest. Everything is cut instead of rounded, and pixels go in blocks of 2x2:
    // the first one's sum has the slopes added for the others
    static int exponent(double v) {
        uint64_t bits;
        memcpy(&bits, &v, 8);
        int e = (bits >> 52) & 0x7FF;
        return e ? e - 1022 : -4000;
    }
    static double power(int e) { uint64_t bits = uint64_t(e + 1023) << 52; double v; memcpy(&v, &bits, 8); return v; }
    static double cutTo(double v, int grid) { return trunc(v * power(-grid)) * power(grid); }
    static double cut(double v, int bits) { return v == 0 ? 0 : cutTo(v, exponent(v) - bits); }
    // An operand too small to reach the other one's last bits is left out, instead of making the sum a bit smaller
    static double add(double a, double b) {
        const int apart = exponent(a) - exponent(b);
        return cut(apart > 25 ? a : apart < -25 ? b : a + b, 24);
    }
    static double sum3(double a, double b, double c) {
        int grid = std::max(std::max(exponent(a), exponent(b)), exponent(c)) - 24;
        return (grid < -1000) ? 0 : cutTo(a, grid) + cutTo(b, grid) + cutTo(c, grid);
    }

    struct Slopes { double x, y; };
    // 1 / area, found from the console's depths. Like a vertex's 1/W, it starts from a line for each piece of the mantissa, which
    // gives 18 bits, and then gets closer in one step, with the product and the result cut to 32 bits. The mantissa's bits that
    // the lines don't use count as a half when any of them is set
    static double overArea(int64_t area) {
        uint64_t size = std::abs(area), m = size;
        if (!m) return 0;
        int bits = 64 - __builtin_clzll(m);
        m = bits > 32 ? m >> (bits - 32) : m << (32 - bits);
        uint64_t x = 256 + ((m >> 23) & 0xFF), part = ((m >> 14) & 0x1FF) * 2 + ((m & 0x3FFF) != 0 || (bits > 32 && size << (96 - bits)));
        uint64_t first = (((1 << 27) / x << 9) - ((1 << 25) / (x * (x + 1)) * 2 + lineSlope(x)) * part) >> 10;
        double over = double((first * ((uint64_t(2) << 32) - (first * m >> 17))) >> 18) * power(-15 - bits); // Of 1/256 pixels squared
        return area < 0 ? -over : over;
    }
    // How many halves of a step each line's slope is from the formula's. These follow no rule that was found, but the console's
    // depths of 12,288 triangles, 48 for each line, leave one answer for all 256
    static int lineSlope(int x) {
        static const char *halves =
            "-00--00-00-0-0+-00--0000----+0000-+0-+0-0000+-0-00-0+-000-0-0000"
            "++++0++0000-+000-++0-+0-+0-0-00+0+0+0+0+-0-0+0000+-00+00+-00++-0"
            "0++-000+0+++-00000000000000000--0+++0+000--+++0--++00-+000-+000+"
            "000++0000-+00++0+00+00+00+0000+0-+0+0000+0-+-+0+0+0-00+-00+-0-00";
        return halves[x - 256] == '+' ? 1 : halves[x - 256] == '-' ? -1 : 0;
    }
    static double plane(double start, const Slopes &s, double x, double y, bool right, bool below) {
        double first = sum3(start, cut(s.x * x, 24), cut(s.y * y, 24));
        return cut(sum3(first, right ? s.x : 0, below ? s.y : 0), 24);
    }
    // Weights keep 21 bits, and none below 2^-25. They stop right below 1024, where a line that's cut thousands of pixels away has
    // two that would cancel out
    static double weight(double v) {
        const double most = 1024 - 0x1p-11;
        return v == 0 ? 0 : std::min(std::max(cutTo(v, std::max(exponent(v) - 21, -25)), -most), most);
    }
    // With perspective: over 1/W, which the unit for the vertices' 1/W divides too. The product of the two mantissas gets 2^-26
    // before it's cut to 24 bits, so it's rounded from halfway or a quarter depending on its size
    double weight(double v, double w) const {
        if (v == 0) return 0;
        double over = recipW(float(w)), product = fabs(v * over) + power(exponent(v) + exponent(over) - 26);
        return weight(copysign(cut(product, 24), v * over));
    }

    // How much a value changes from one vertex to another, to the nearest that the larger one's last bit tells, halves to zero.
    // With opposite signs, where the two sizes add up, it's cut to its own 24 bits instead
    static double difference(float to, float from) {
        double d = double(to) - from;
        if (d == 0 || !std::isfinite(d)) return d;
        if ((to < 0) != (from < 0) && to != 0 && from != 0) return cut(d, 24);
        int grid = std::max(exponent(to), exponent(from)) - 24;
        return copysign(ceil(ldexp(fabs(d), -grid) - 0.5) * power(grid), d);
    }
    // With the weights of the second and third vertices, given how much the value changes to them from the first
    static float interpolate(float p0, double d1, double d2, double w1, double w2) {
        double sign = p0 < 0 ? -1 : 1, a = w1 * d1 * sign, b = w2 * d2 * sign, c = p0 * sign;
        if (a == 0 && b == 0) return p0;
        // Weights have no exponent under 2^-4, since they don't go finer than 2^-25
        auto size = [](double w, double d) { return w == 0 ? -4000 : std::max(exponent(w), -4) + exponent(d); };
        int grid = std::max(std::max(size(w1, d1), size(w2, d2)), exponent(c)) - 25;
        return float(sign * cut(ldexp(floor(ldexp(a, -grid)) + floor(ldexp(b, -grid)) + floor(ldexp(c, -grid)), grid), 24));
    }
    uint32_t depth24(double z) const { return uint32_t(std::min(std::max(z, 0.0), 1.0) * 0xFFFFFF + 0.5); }
    // Of polygons, in steps of 2^-24. The depth is worked out at the center of each tile of 8x8 pixels, and from there with slopes
    // of their own. The center's depth and the slopes are cut down to 30 bits below the largest of that depth and 8 times each
    // slope. The way from the center is in halves of a pixel, so the sum has one bit more. As in other sums, slopes under a quarter
    // of the last bit are left out, or the ones below 0 would become a whole one
    struct DepthSlopes { Slopes tiles, inTile; };
    static double depthSlope(double change, double over, int bits) { return cut(cut(change, 24) * over, bits) * 0x1000000; }
    static double polygonDepth(double start, const DepthSlopes &s, double tileX, double tileY, double x, double y) {
        double at = start * 0x1000000 + s.tiles.x * tileX + s.tiles.y * tileY;
        double grid = power(std::max(exponent(at), std::max(exponent(s.tiles.x), exponent(s.tiles.y)) + 3) - 30);
        auto slope = [&](double v) { return fabs(v) < grid / 4 ? 0 : floor(v / grid); };
        return (floor(at / grid) + slope(s.inTile.x) * x + slope(s.inTile.y) * y) * grid;
    }
    static uint32_t polygonDepth24(double at, double least, double most) {
        at = std::min(std::max(at, least * 0x1000000), most * 0x1000000);
        // A float times 2^24 - 1, cut to a float again and then rounded. From a half up that's always one less
        return uint32_t(std::min(floor(cut(cut(at, 24) * (1 - power(-24)), 24) + 0.5), double(0xFFFFFF)));
    }
    // Colors on their way to targets with less than 16 bits a channel: a sign, 6 bits of exponent and 11 below it
    static uint32_t float18(float v) {
        const uint32_t bits = floatBits(v), sign = bits >> 31 << 17;
        const int e = int((bits >> 23) & 0xFF) - 127;
        if (v != v) return 0x1F800 | 1;
        if (e < -30) return sign;
        return sign | (e > 31 ? 0x1F7FF : uint32_t(e + 31) << 11 | ((bits >> 12) & 0x7FF));
    }
    static float fromFloat18(uint32_t v) {
        const uint32_t sign = v >> 17 << 31, e = (v >> 11) & 63, below = (v & 0x7FF) << 12;
        const uint32_t bits = sign | (!e ? 0 : e == 63 ? 0x7F800000 | below : (e + 96) << 23 | below);
        float f;
        memcpy(&f, &bits, 4);
        return f;
    }
    // Other depth buffers, by their format: of 16 bits, 32 as a float, or 24 as one with 4 bits of exponent and 20 below it.
    // 16 bits go like 24, and floats are cut
    static uint32_t depthFloat24(double v) {
        const double z = std::min(std::max(v, 0.0), 2 - 0x1p-20);
        const int e = exponent(z) - 1;
        if (e < -14) return uint32_t(ldexp(z, 34));
        return uint32_t(e + 15) << 20 | (uint32_t(ldexp(z, 20 - e)) & 0xFFFFF);
    }
    static float fromDepthFloat24(uint32_t v) { return float(v >> 20 ? ldexp(0x100000 | (v & 0xFFFFF), int(v >> 20) - 35) : ldexp(v, -34)); }
    static uint32_t floatBits(float v) { uint32_t b; memcpy(&b, &v, 4); return b; }
    static uint32_t polygonDepthOf(uint32_t format, double at, double least, double most) {
        if (format == 0x11) return polygonDepth24(at, least, most);
        at = cut(std::min(std::max(at, least * 0x1000000), most * 0x1000000), 24);
        if (format == 0x05) return uint32_t(std::min(floor(double(float(at * 0x1p-8 * (1 - power(-16)))) + 0.5), 65535.0));
        return format == 0x811 ? depthFloat24(at * 0x1p-24) : floatBits(float(at * 0x1p-24));
    }
    uint32_t depthOf(uint32_t format, float z) const {
        // What a shader gives, or what it's cleared to
        if (format == 0x11) return depth24(z);
        if (format == 0x05) return uint32_t(double(float(std::min(std::max(double(z), 0.0), 1.0) * 0xFFFF)) + 0.5);
        return format == 0x811 ? depthFloat24(z) : floatBits(z);
    }

    float mulAdd(float a, float b, float c, bool zeroWins) const {
        // Fits all 195,584 of the console's. The product keeps 26 bits, and the sum is rounded once
        double p = double(a) * b, sum = p + c;
        if ((zeroWins && (a == 0 || b == 0)) || p == 0 || !std::isfinite(sum)) {
            volatile float product = (zeroWins && (a == 0 || b == 0)) ? 0.0f : a * b;
            return std::isinf(c) && std::isfinite(a) && std::isfinite(b) ? c : product + c; // Even when the product is too large
        }
        int ep, ec, es;
        frexp(p, &ep);
        frexp(double(c), &ec);
        if (c != 0 && (p < 0) != (c < 0) && ec > ep) {
            // A product taken from something larger is rounded to 26 bits below its factors' exponents, or cut there if those add
            // up to the larger one's. What's left is only rounded when less than two bits cancel out, and halves go up unless
            // nothing was lost before, when they go to the even one: only one of the console's values is such a half
            int raw = exponent(a) + exponent(b);
            double grid = power(raw - 26), bits = fabs(p) / grid, kept = raw == ec ? floor(bits) : floor(bits + 0.5);
            double left = fabs(double(c)) - kept * grid;
            int lost = ec - exponent(left);
            double step = power(std::max(ec - lost - 24, ec - 26)), steps = left / step, whole = floor(steps);
            if (lost < 2 && (steps - whole > 0.5 || (steps - whole == 0.5 && (kept != bits || fmod(whole, 2) == 1)))) whole++;
            return float(copysign(whole * step, c));
        }
        // Otherwise halves go to the even side, or up if anything was cut before, like when blending
        double exact = p;
        p = ldexp(trunc(ldexp(p, 26 - ep)), ep - 26);
        int grid = std::max(ep, c == 0 ? ep : ec) - 27;
        double sign = sum < 0 ? -1 : 1, first = ldexp(p * sign, -grid), second = ldexp(c * sign, -grid);
        bool lost = p != exact || first != floor(first) || second != floor(second);
        sum = ldexp(floor(first) + floor(second), grid);
        if (sum == 0) return 0.0f;
        frexp(sum, &es);
        double steps = ldexp(sum, 24 - es), whole = floor(steps);
        if (steps - whole > 0.5 || (steps - whole == 0.5 && (lost || fmod(whole, 2) == 1))) whole++;
        return float(sign * ldexp(whole, es - 24));
    }
    // Right for all 8,388,608 mantissas
    // LOG and EXP, found from the console's results, which this gives all of: 16,777,216 mantissas each, and other sizes. The
    // mantissa's or the fraction's first 5 bits choose a cubic for the other 18, worked out in steps of 2^-25. Its square and cube
    // use fewer bits: x and x*x are cut, and get a bit that tells whether something was lost. For x*x and the cube's product
    // with its coefficient that bit only looks at the first two that are left out
    struct Cubic { int32_t c0, c1, c2, c3; };
    static int64_t kept(int64_t v, int drop) { return (v >> drop << 1) | ((v & ((int64_t(1) << drop) - 1)) != 0); }
    static int64_t keptTwo(int64_t v, int drop) { return (v >> drop << 1) | (((v >> (drop - 2)) & 3) != 0); }
    static int64_t cubic(const Cubic &c, int64_t x, int bits, int squareBits, int cubeBits) {
        int64_t cut = kept(x, 18 - bits), square = cut * cut;
        int64_t third = keptTwo(c.c3 * kept(x, 18 - cubeBits), cubeBits + 2) * keptTwo(square, bits * 2 + 2 - cubeBits);
        return c.c0 + ((c.c1 * x) >> 17) + ((c.c2 * keptTwo(square, bits * 2 + 2 - squareBits) +
            (third << (squareBits - cubeBits))) >> (squareBits + 1));
    }
    float log(float v) const {
        static const Cubic segments[] = {
            { 0, 756386, -23623, 470 }, { 1489619, 733466, -22213, 430 }, { 2934765, 711894, -20926, 394 },
            { 4338018, 691554, -19748, 361 }, { 5701736, 672344, -18666, 332 }, { 7028088, 654173, -17671, 307 },
            { 8319066, 636958, -16754, 283 }, { 9576509, 620626, -15906, 262 }, { 10802114, 605110, -15121, 243 },
            { 11997454, 590351, -14392, 226 }, { 13163988, 576295, -13715, 211 }, { 14303071, 562893, -13085, 197 },
            { 15415967, 550100, -12497, 184 }, { 16503851, 537876, -11948, 172 }, { 17567824, 526183, -11434, 161 },
            { 18608913, 514988, -10953, 151 }, { 19628084, 504259, -10501, 142 }, { 20626239, 493967, -10078, 133 },
            { 21604228, 484088, -9678, 126 }, { 22562850, 474596, -9303, 118 }, { 23502856, 465469, -8949, 111 },
            { 24424957, 456686, -8614, 105 }, { 25329821, 448230, -8297, 100 }, { 26218081, 440080, -7998, 95 },
            { 27090335, 432222, -7715, 90 }, { 27947151, 424639, -7447, 85 }, { 28789064, 417318, -7192, 81 },
            { 29616586, 410245, -6951, 77 }, { 30430198, 403407, -6721, 73 }, { 31230362, 396794, -6502, 70 },
            { 32017515, 390393, -6295, 66 }, { 32792072, 384197, -6096, 64 }
        };
        if (!(v >= 0x1p-126f) || std::isinf(v)) return log2f(v);
        uint32_t bits;
        memcpy(&bits, &v, 4);
        int64_t whole = int64_t(bits >> 23) - 127, m = bits & 0x7FFFFF;
        // Negative results are the bits of positive ones inverted, so 0.5 gives one step less than 1
        int64_t steps = whole * 0x2000000 + cubic(segments[m >> 18], m & 0x3FFFF, 14, 14, 8);
        return float(cut(double(steps < 0 ? steps + 1 : steps) * 0x1p-25, 24));
    }
    float exp(float v) const {
        static const Cubic segments[] = {
            { 0, 363410, 7872, 58 }, { 734746, 371367, 8045, 60 }, { 1485581, 379499, 8221, 61 },
            { 2252858, 387809, 8401, 62 }, { 3036935, 396301, 8585, 64 }, { 3838182, 404979, 8773, 65 },
            { 4656973, 413847, 8965, 66 }, { 5493694, 422909, 9161, 68 }, { 6348737, 432169, 9362, 69 },
            { 7222502, 441633, 9567, 71 }, { 8115401, 451303, 9776, 72 }, { 9027852, 461185, 9990, 74 },
            { 9960282, 471284, 10209, 76 }, { 10913130, 481604, 10432, 77 }, { 11886843, 492149, 10661, 79 },
            { 12881878, 502926, 10894, 81 }, { 13898700, 513939, 11133, 82 }, { 14937789, 525192, 11377, 84 },
            { 15999630, 536693, 11626, 85 }, { 17084723, 548445, 11880, 87 }, { 18193576, 560454, 12140, 90 },
            { 19326710, 572726, 12406, 92 }, { 20484656, 585267, 12678, 94 }, { 21667958, 598083, 12955, 96 },
            { 22877171, 611179, 13239, 98 }, { 24112862, 624562, 13529, 100 }, { 25375611, 638238, 13825, 102 },
            { 26666011, 652214, 14128, 104 }, { 27984667, 666496, 14437, 106 }, { 29332198, 681090, 14753, 109 },
            { 30709236, 696004, 15076, 111 }, { 32116427, 711244, 15406, 113 }
        };
        if (!(fabsf(v) < 256)) return exp2f(v);
        // Only 23 bits after the point count. Negative ones are inverted instead of negated, unless they're whole
        int64_t fixed = int64_t(fabs(double(v)) * 0x800000);
        if (v < 0) fixed = (fixed & 0x7FFFFF) ? ~fixed : -fixed;
        int64_t whole = fixed >> 23, m = fixed & 0x7FFFFF;
        if (whole < -126) return 0;
        return float(ldexp(double((0x2000000 + cubic(segments[m >> 18], m & 0x3FFFF, 13, 13, 6)) >> 2), int(whole) - 23));
    }

    // A color between 0 and 1 as the shader hands it over for an 8-bit target, cut to 12 bits of mantissa: fits all of the
    // console's 1,048,576; the blend constant is cut the same way
    float exportColor(float v) const {
        if (!mantissaBits) return v;
        int e = 0;
        frexpf(v, &e);
        return ldexpf(floorf(ldexpf(v, mantissaBits - e)), e - mantissaBits);
    }

    // Levels come from logarithms, here in steps of 1/512, of how far apart places are and of the texture's size. The mantissa has
    // 1/256 added and is cut to 1/64, and each of those has the logarithm of its middle, cut to 1/128
    static const int noLog = -1000000; // Of 0
    static int logOf(double v) {
        v = fabs(v);
        if (!(v > 0)) return noLog;
        if (std::isinf(v)) return 128 * 512;
        int e = 0;
        const int step = int(floor((frexp(v, &e) * 2 - 1 + 1 / 256.0) * 64));
        if (step > 63) return e * 512;
        static const std::array<uint16_t, 64> steps = [] {
            std::array<uint16_t, 64> made;
            for (int i = 0; i < 64; i++) made[i] = uint16_t(floor(128 * log2(1 + (4 * i + 1) / 256.0) + 1 / 64.0)) * 4;
            made[3] = 32; // These three are a step away from that
            made[55] = 460;
            made[63] = 508;
            return made;
        }();
        return (e - 1) * 512 + steps[step];
    }
    static int logOfSize(uint32_t size) { return logOf(std::max(size, 1u)); }
    // The length of up to three sides, from their logarithms: what's added to the longest halves with each level that another is below
    // it, in straight lines between, by the 1/64 that both are in. The shortest of three adds half as much. With the longer of the
    // pixels to the right and below, fits all of the console's levels, 1,048,576 for textures of 14 sizes and 246,000 with three sides
    static int lengthOf(int a, int b, int c = noLog) {
        const int most = std::max({ a, b, c }), least = std::min({ a, b, c }), middle = a + b + c - most - least;
        auto adds = [&](int other) {
            const int below = std::min((most >> 3) - (other >> 3), 511), k = below >> 6;
            return std::max((32 >> k) - (((below & 63) * 16 + (64 << k) - 1) >> (6 + k)), 0);
        };
        return most + (adds(middle) + adds(least) / 2) * 8;
    }

    // Anisotropic filters keep the ways as floats of 16 bits, cut toward 0. What's below the smallest normal one is 0
    static double cutWay(double v) {
        if (fabs(v) < 1.0 / 16384) return 0;
        int e;
        v = frexp(v, &e);
        return ldexp(trunc(ldexp(v, 11)), e - 11);
    }
    // The area between two ways, a * b - c * d. Products are cut to 10 bits by the larger one's size: fits all of the console's 65,536
    static double areaOf(double a, double b, double c, double d) {
        int sizes[4];
        double *const all[4] = { &a, &b, &c, &d };
        for (int i = 0; i < 4; i++) {
            *all[i] = cutWay(*all[i]);
            if (*all[i]) { frexp(*all[i], &sizes[i]); sizes[i]--; }
            else sizes[i] = -10000;
        }
        const int most = std::max(sizes[0] + sizes[1], sizes[2] + sizes[3]);
        if (most < -5000) return 0;
        return ldexp(fabs(trunc(ldexp(a * b, 10 - most)) - trunc(ldexp(c * d, 10 - most))), most - 10);
    }
    // Where anisotropic filters read, from 0 at the pixel to 1 at the next one, and the 1/16 each counts. Longer is the logarithm of
    // how many times longer one side is, in 1/64. That many places, up to an even number, are around the pixel. The ones in the
    // middle count twice, for a total of 2, 4, 8 or 16
    struct Along {
        int count;
        double places[16]; // In steps from the pixel
        int weights[16];
        double step; // From one to the next
        double at(int i, double way) const { return cutWay(cutWay(way) * cutWay(step)) * places[i]; }
    };
    // Added to where the pixel is, what's below the last bit of the larger one is cut from the other first, toward 0. The sum goes down to a
    // float, not toward 0. Of 17 ways to cut and round these it's the only one that fits all of the console's five runs
    static float placeOf(double from, double way) {
        const int least = std::max(from ? exponent(from) : -999, way ? exponent(way) : -999) - 24;
        const double sum = from && way ? cutTo(from, least) + cutTo(way, least) : from + way;
        if (!sum) return 0;
        const int last = exponent(sum) - 24;
        return float(floor(sum * power(-last)) * power(last));
    }
    static Along alongOf(int longer) {
        Along along = { 1, { 0 }, { 16 }, 0 };
        if (longer <= 0) return along;
        const int times = longer & 63 ? int(ceil(exp2(longer / 64.0))) : 1 << (longer >> 6), all = longer <= 64 ? 2 : longer <= 128 ? 4 : longer <= 192 ? 8 : 16;
        const int count = along.count = times + (times & 1), twice = all - count;
        // Two are closer together when one side isn't much longer
        along.step = longer >= 32 ? 1.0 / count : longer >= 16 ? 1 / 4.0 : longer >= 8 ? 1 / 8.0 : longer >= 4 ? 1 / 16.0 : 1 / 64.0;
        for (int i = 0; i < count; i++) {
            along.places[i] = i - (count - 1) / 2.0;
            along.weights[i] = 16 / all * (fabs(along.places[i]) * 2 < twice ? 2 : 1);
        }
        return along;
    }

    // Where a coordinate is in the texture, in steps of 1/64 of a texel, with halves going to the even one. Its fraction is
    // taken first, as a float. The ways that repeat only use that, or one minus that in every other repeat when mirrored, rounded to
    // a float too: fits all of the console's 1,572,864 lookups for sizes from 8 to 1024, and all in 30 others
    int steps(float coordinate, uint32_t size, int mode, bool truncates, bool &turned) const {
        double c = coordinate, whole = floor(c);
        turned = false;
        if (!(fabs(c) <= 1e30)) c = whole = (c > 0) ? 1e30 : (c < 0) ? -1e30 : 0;
        float f = float(c - whole);
        if (mode < 2) {
            turned = mode == 1 && fmod(whole, 2) != 0;
            if (turned) f = 1 - f;
            c = double(f) * size;
        }
        else c = (whole + f) * size;
        // The ways that have half of the border's color stop at the edge, which is where it's half
        if (mode == 4 || mode == 5) c = std::min(std::max(c, mode == 4 ? 0.0 : -double(size)), double(size));
        c = std::min(std::max(c, -1e6), 1e6) * 64;
        return int(truncates ? (turned ? ceil(c) : floor(c)) : nearbyint(c));
    }
    int texel(float coordinate, uint32_t size, int mode, bool truncates) const {
        // A place exactly between two texels is in the second one, which is the first of the two when mirrored
        bool turned;
        int step = steps(coordinate, size, mode, truncates, turned);
        return (step - turned) >> 6;
    }
    // Filtering reads the two texels a coordinate is between, along each side, and mixes them by how close it is
    int between(float coordinate, uint32_t size, int mode, bool truncates, int &first) const {
        bool turned;
        int step = steps(coordinate, size, mode, truncates, turned) - 32;
        first = step >> 6;
        return step & 63;
    }
    // The four 8-bit values by their weights, which add up to 4096, are cut to 1/64 and then go up to 1/8. That's the nearest
    // float but for the smallest, the only one of the 2,041 there are that comes out a step lower
    // Across the edge of a repeated texture whose size isn't a power of 2, the sides are added up and cut apart, at the corner all
    // four: a sum's parts, each cut by the function that's given. Fits all of the console's in 21 sizes and 8 formats
    template <typename T, typename Cut> static T addApart(const T (&v)[4], int apart, Cut cut) {
        if (apart == 1 || apart == 4) return cut(v[0] + v[2]) + cut(v[1] + v[3]);
        if (apart == 2 || apart == 5) return cut(v[0] + v[1]) + cut(v[2] + v[3]);
        if (apart == 3) return cut(v[0]) + cut(v[1]) + cut(v[2]) + cut(v[3]);
        return cut(v[0] + v[1] + v[2] + v[3]);
    }
    float filter(int a, int b, int c, int d, int x, int y, int apart = 0) const {
        const int parts[4] = { a * (64 - x) * (64 - y), b * x * (64 - y), c * (64 - x) * y, d * x * y };
        int eighths = (addApart(parts, apart, [](int v) { return v >> 6; }) + 7) >> 3;
        return eighths == 1 ? 0x1.0101p-11f : float(eighths / 2040.0);
    }

    // The same for formats of 16 and 24 bits, given the texels' values as they are: the sum is cut to 1/32 and goes up or down to 1/4
    static uint32_t filterSum(int64_t a, int64_t b, int64_t c, int64_t d, int x, int y, int apart = 0) {
        const int64_t parts[4] = { a * (64 - x) * (64 - y), b * x * (64 - y), c * (64 - x) * y, d * x * y };
        return uint32_t((addApart(parts, apart, [](int64_t v) { return v >> 7; }) + 7) >> 3);
    }
    static float filter16(int a, int b, int c, int d, int x, int y, int apart) { return float(filterSum(a, b, c, d, x, y, apart) / 262140.0); }
    static float filter24(int a, int b, int c, int d, int x, int y, int apart = 0) {
        const int64_t parts[4] = { int64_t(a) * (64 - x) * (64 - y), int64_t(b) * x * (64 - y), int64_t(c) * (64 - x) * y, int64_t(d) * x * y };
        return whole24(addApart(parts, apart, [](int64_t v) { return v >> 7; }));
    }
    static float whole24(int64_t sum) {
        // Goes up to 24 bits: fits all of the console's 131,072
        const double exact = double((sum + 7) >> 3) / 67108860.0;
        if (!exact) return 0;
        const int grid = exponent(exact) - 24;
        return float(ceil(exact * power(-grid)) * power(grid));
    }
    // Filtering texels that are all 0, or any that are infinite or not a number: added up as they are, but only a single one
    // leaves -0. Fits all of the console's in 6 formats, of 16 and 32 bits
    static float withoutSize(const float (&texels)[4], const int (&weights)[4]) {
        float sum = 0;
        for (int k = 0; k < 4; k++) if (weights[k] == 4096) return result(texels[k]);
        for (int k = 0; k < 4; k++) if (weights[k] && !std::isfinite(texels[k])) sum += texels[k];
        return result(sum);
    }
    // And for floats. The texels are cut so many bits below the largest one that's used, and their sum to some more than the result
    // has. Positive ones then go to the nearest, halves down, and negative ones lose what's left, as the console does: fits all of
    // its 1,835,008. The colors of sRGB have 11 bits and always go up, which fits all of its 393,216. For those, a border counts as
    // twice as large when finding the largest one
    // Across the edge of a repeated texture whose size isn't a power of 2, each side is a sum of its own that's cut, from the last to
    // the first, and so is the total after each: fits all of the console's 1,048,576 with 32 bits and of sRGB
    struct FloatSum {
        int bits, below; // Of the result, and the steps in its last one
        double total = 0;
        double cut(double v) const {
            if (!v) return 0;
            const double size = power(bits - exponent(v)) * below;
            return floor(v * size) / size;
        }
        void add(double v) { total = cut(total + cut(v)); }
        float result() const {
            if (!total) return 0;
            const double size = power(bits - exponent(total)), steps = floor(total * size * below);
            return float((steps < 0 ? ceil(steps / below) : floor((steps + 15) / below)) / size);
        }
    };
    // With several slices or levels, what each gives is added like that too, multiplied by how much of it there is before it's cut
    static bool addFloats(FloatSum &all, const float (&texels)[4], const int (&weights)[4], double part, int kept, int borders, int apart) {
        // Which texels are added up together. A cube's have the other face first: 4 and 5 are 1 and 2 the other way around
        static const uint8_t sides[6][4] = { { 15 }, { 10, 5 }, { 12, 3 }, { 8, 4, 2, 1 }, { 5, 10 }, { 3, 12 } };
        int sizes[4], most = -4000;
        for (int k = 0; k < 4; k++) most = std::max(most, sizes[k] = weights[k] ? exponent(texels[k]) + ((borders >> k) & 1) : -4000);
        if (most <= -3999 || most > 1000) return false;
        for (uint32_t side : sides[apart]) {
            int grid = -4000;
            for (int k = 0; k < 4; k++) if ((side >> k) & 1) grid = std::max(grid, sizes[k]);
            if (grid <= -3999) continue;
            grid -= kept;
            int64_t sum = 0;
            for (int k = 0; k < 4; k++) if ((side >> k) & 1 && weights[k]) sum += int64_t(texels[k] * power(-grid)) * weights[k];
            all.add(double(sum) * power(grid - 12) * part);
        }
        return true;
    }
    static float filterFloats(const float (&texels)[4], int x, int y, int bits, int below, int kept, int borders, int apart) {
        const int weights[4] = { (64 - x) * (64 - y), x * (64 - y), (64 - x) * y, x * y };
        FloatSum all = { bits, below };
        return addFloats(all, texels, weights, 1, kept, borders, apart) ? all.result() : withoutSize(texels, weights);
    }
    static float filterFloat(const float (&texels)[4], int x, int y, bool srgb, int borders = 0, int apart = 0) {
        return srgb ? filterFloats(texels, x, y, 11, 16, 12, borders, apart) : filterFloats(texels, x, y, 24, 32, 35, 0, apart);
    }
    // And for floats of 10, 11 and 16 bits, which always go up like sRGB: fits all of the console's 393,216 and 196,608
    static float filterSmall(const float (&texels)[4], int x, int y, bool half, int apart = 0) {
        return filterFloats(texels, x, y, half ? 17 : 11, 16, half ? 23 : 12, 0, apart);
    }
    // Any whole numbers that go up to the most a format has, with a sign or not, from sums that are cut already
    static float filterEighths(int64_t sum, int most) {
        const int64_t eighths = (sum + 7) >> 3;
        return most == 255 && eighths == 1 ? 0x1.0101p-11f : float(eighths / (most * 8.0));
    }
    static float filterQuarters(int64_t sum, int most) { return float(((sum + 7) >> 3) / (most * 4.0)); }
    // Of a border, or what a depth is compared with: the product is a float, so right below a half it already goes up
    static int toWhole(float v, int most) { return int(double(float(double(v) * most)) + 0.5); }
    static float srgb8(uint8_t v) {
        // The standard's curve, to the nearest float with 8 bits: fits all 256
        static const std::array<float, 256> values = [] {
            std::array<float, 256> t = {};
            for (int i = 1; i < 256; i++) {
                const double at = i / 255.0, exact = at <= 0.04045 ? at / 12.92 : pow((at + 0.055) / 1.055, 2.4);
                int e;
                const double m = frexp(exact, &e);
                t[i] = float(ldexp(rint(ldexp(m, 8)), e - 8));
            }
            return t;
        }();
        return values[v];
    }

    // Which samples a pixel's alpha leaves, the more of them the higher it is. The register has an offset for where it
    // is in 2x2 pixels, which is in eighths here
    static uint32_t alphaSamples(float alpha, int offset, int samples) {
        const int count = int(floor(std::min(std::max(alpha, 0.0f), 1.0f) * samples + offset / 8.0));
        return (1u << std::min(count, samples)) - 1;
    }

    uint8_t unorm8(float v) const { return uint8_t(double(v) * 255 + 0.5); }
    uint16_t unorm16(float v) const { return uint16_t(std::min(std::max(v, 0.0f), 1.0f) * 65535 + 0.5f); }
    // Stored colors are read back for blending and averaging as floats rounded to 12 bits of mantissa: fits all 16,384 of the
    // console's averages of 4 samples
    static float stored8(uint8_t v) {
        static const std::array<float, 256> values = [] {
            std::array<float, 256> t = {};
            for (int i = 1; i < 256; i++) {
                int e;
                double m = frexp(i / 255.0, &e);
                t[i] = float(ldexp(rint(ldexp(m, 12)), e - 12));
            }
            return t;
        }();
        return values[v];
    }
    static uint8_t blended8(double v) { return uint8_t(floor(float(std::min(std::max(v, 0.0), 1.0) * 255) + 0.5)); }
    // Floats too small to have all their bits count as 0, and what isn't a number always comes out as the same one
    static float flushed(float v) { return fabsf(v) < 0x1p-126f ? copysignf(0, v) : v; }
    static float result(float v) {
        if (v == v) return flushed(v);
        const uint32_t bits = 0xFFC00000;
        memcpy(&v, &bits, 4);
        return v;
    }
    // A number that a color is multiplied by. The modes that take it from 1 work differently from the others, and so does just 1
    struct Factor {
        double value, from; // What's taken from 1
        bool inverse, one;
        static Factor plain(float v) { return { flushed(v), 0, false, false }; }
        static Factor minus(float v) { v = flushed(v); return { 1 - double(v), v, true, false }; }
        bool split() const { return inverse && (value > 0.5 || value <= -2); }
        int size() const { return one ? 0 : inverse ? std::max(split() ? (from ? exponent(from) : 0) : exponent(value), 0) : exponent(value); }
    };
    // Both products are cut to one grid, some bits below the larger of their exponents. Those are their factors' added, as before
    // the product is brought back to between a half and 1. With a factor that's one minus another, and over a half or -2 and less,
    // the part is v - v * the other with both cut, so it ends up rounded up, and it's the other's exponent that counts. One minus
    // another never counts as less than 1. If anything was cut, the sum is a bit further from 0 when it's rounded to a float. The
    // grid is 24 bits below for the formats that get 12 bits of the shader's colors, and 36 for
    // the others: fits all that the console blended in 22 formats in any way, with the signs of zeros, and all 6,291,456 channels
    // of the two ways the renderer blends
    static float blendSum(double src, const Factor &srcFactor, double dst, const Factor &dstFactor, bool full) {
        const double source = src * srcFactor.value, kept = dst * dstFactor.value;
        if (!std::isfinite(source) || !std::isfinite(kept)) return float(source + kept);
        const int grid = std::max(source ? exponent(src) + srcFactor.size() : -4000, kept ? exponent(dst) + dstFactor.size() : -4000) - (full ? 36 : 24);
        bool cut = false;
        auto cutOff = [&](double v) {
            const double left = grid < -1000 ? v : cutTo(v, grid);
            cut |= left != v;
            return left;
        };
        auto part = [&](double v, const Factor &f, double product) {
            if (f.one && v == 0) return 0.0; // Even of -0
            return f.split() ? cutOff(v) - cutOff(v * f.from) : cutOff(product);
        };
        const double a = part(src, srcFactor, source), b = part(dst, dstFactor, kept), all = a + b;
        const float sum = float(cut ? nextafter(all, all >= 0 ? INFINITY : -INFINITY) : all);
        return !full && std::isinf(sum) ? copysignf(0x1.fffffep127f, sum) : sum; // Only infinite with 32 bits
    }
    static float blend(int op, float src, const Factor &srcFactor, float dst, const Factor &dstFactor, bool full) {
        src = flushed(src);
        dst = flushed(dst);
        switch (op) {
            case 0: return result(blendSum(src, srcFactor, dst, dstFactor, full));
            case 1: return result(blendSum(src, srcFactor, -dst, dstFactor, full));
            // The target's if they're the same, as are 0 and -0, or if neither is a number
            case 2: return src < dst || (dst != dst && src == src) ? src : dst;
            case 3: return src > dst || (dst != dst && src == src) ? src : dst;
            default: return result(blendSum(-src, srcFactor, dst, dstFactor, full)); // 4
        }
    }
    // The average of samples. Floats are added one color after the other, in the order they're given and each
    // times the samples that have it, on a grid below the largest exponent there was so far: what there is
    // already is cut downwards, and the next one towards 0. What's too far below a new one is left out. With 32 bits the sum is then
    // a bit further from 0 if anything was cut, as in blending. Fits all that the console averaged in three runs, where any other
    // distance doesn't
    static float average(const float *v, const uint8_t *counts, int colors, int samples, bool floats, bool full) {
        if (!floats) {
            double all = 0;
            for (int i = 0; i < colors; i++) all += v[i] * counts[i];
            return float(all / samples);
        }
        const int below = (full ? 33 : 21) + (samples == 2), far = full ? 35 : 23;
        double all = flushed(v[0]);
        int most = all && std::isfinite(all) ? exponent(all) : -4000;
        all *= counts[0];
        bool cut = false;
        for (int i = 1; i < colors; i++) {
            const double one = flushed(v[i]), next = one * counts[i];
            if (!std::isfinite(all) || !std::isfinite(next)) { all += next; continue; }
            const int size = one ? exponent(one) : -4000, grid = std::max(most, size) - below;
            if (grid < -1000) { all += next; continue; }
            const double before = size - most > far ? 0 : floor(all * power(-grid)) * power(grid), part = cutTo(next, grid);
            cut |= before != all || part != next;
            all = before + part;
            most = std::max(most, size);
        }
        if (full && cut && std::isfinite(all)) all = nextafter(all, all >= 0 ? INFINITY : -INFINITY);
        return result(float(all / samples));
    }
    // To a whole number of steps up to a format's most, with halves going away from 0
    static int stored(double v, int most) {
        const double all = double(float(v * most));
        return int(all < 0 ? -floor(0.5 - all) : floor(all + 0.5));
    }
    // And back, for blending and averaging: 12 bits like the 8-bit ones above, or a float for 16 bits
    static float readBack(int v, int most) { return float(most < 0x7FFF ? nearTo(double(v) / most, 12) : double(v) / most); }
    static double nearTo(double v, int bits) { return v == 0 ? 0 : rint(v * power(bits - exponent(v))) * power(exponent(v) - bits); }
    // Colors of sRGB. Each level starts at a whole number of 1/32768: fits all 1,769,472 that were drawn, blended and averaged on
    // the console. They're read back with 11 bits
    static uint8_t toSrgb(double v) {
        static const uint16_t starts[] = {
            5, 15, 24, 34, 44, 54, 64, 74, 84, 94, 104, 115, 126, 138, 150, 164, 176, 192, 206, 220, 236, 254, 272, 290, 308,
            328, 348, 368, 392, 412, 436, 460, 484, 512, 536, 564, 592, 620, 648, 680, 712, 744, 776, 808, 840, 880, 912,
            952, 988, 1024, 1064, 1104, 1144, 1184, 1232, 1272, 1320, 1360, 1408, 1456, 1504, 1552, 1600, 1656, 1704, 1760,
            1808, 1864, 1920, 1976, 2032, 2096, 2152, 2216, 2272, 2336, 2400, 2464, 2528, 2592, 2664, 2736, 2800, 2864, 2944,
            3008, 3088, 3160, 3232, 3312, 3392, 3472, 3552, 3632, 3712, 3792, 3872, 3960, 4048, 4128, 4224, 4304, 4400, 4496,
            4576, 4672, 4768, 4864, 4960, 5056, 5152, 5264, 5360, 5456, 5568, 5664, 5776, 5888, 5984, 6096, 6208, 6320, 6432,
            6544, 6656, 6784, 6896, 7008, 7136, 7264, 7376, 7504, 7616, 7744, 7872, 8000, 8128, 8256, 8384, 8528, 8672, 8800,
            8928, 9072, 9216, 9344, 9488, 9632, 9776, 9920, 10064, 10208, 10368, 10512, 10656, 10816, 10976, 11136, 11280,
            11440, 11600, 11760, 11920, 12096, 12256, 12416, 12576, 12736, 12928, 13088, 13248, 13440, 13600, 13792, 13952,
            14144, 14304, 14496, 14688, 14848, 15040, 15232, 15424, 15616, 15808, 16000, 16192, 16384, 16576, 16768, 16960,
            17184, 17376, 17568, 17792, 17984, 18176, 18400, 18624, 18816, 19040, 19264, 19456, 19680, 19904, 20096, 20352,
            20544, 20800, 20992, 21248, 21440, 21696, 21920, 22144, 22400, 22624, 22848, 23104, 23328, 23552, 23808, 24064,
            24320, 24544, 24800, 25024, 25280, 25536, 25792, 26048, 26304, 26560, 26816, 27072, 27360, 27616, 27904, 28160,
            28416, 28672, 28960, 29248, 29504, 29760, 30080, 30336, 30624, 30912, 31168, 31488, 31744, 32064, 32320, 32640 };
        return uint8_t(std::upper_bound(starts, starts + 255, v * 32768, [](double a, uint16_t b) { return a < b; }) - starts);
    }
    static float fromSrgb(uint8_t v) {
        static const std::array<float, 256> values = [] {
            std::array<float, 256> t = {};
            for (int i = 1; i < 256; i++) {
                const double at = i / 255.0;
                t[i] = float(nearTo(at <= 0.04045 ? at / 12.92 : pow((at + 0.055) / 1.055, 2.4), 11));
            }
            return t;
        }();
        return values[v];
    }
    static uint8_t resolve2(int a, int b) { return blended8((double(stored8(a)) + stored8(b)) / 2); }
    static uint8_t resolve4(int a, int b, int c, int d) {
        return blended8((double(stored8(a)) + stored8(b) + stored8(c) + stored8(d)) / 4);
    }
};
