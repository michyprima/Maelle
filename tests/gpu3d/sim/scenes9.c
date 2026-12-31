// Draws made-up 3D scenes that use every feature of the DS's 3D engine between them, one after another, for the check in
// check.cpp to compare between the console and the simulator; it isn't made to be compared with a real DS
// Copyright 2026 michyprima
#include "../../rom/rom.h"
#include "../scene.h"

#define SCENE REG32(0x021FFFF0) // Which scene is being drawn, plus 1, for check.cpp
#define START REG32(0x021FFFF4) // The first scene to draw, or past the last to draw nothing, from check.cpp
#define HOLD(which) ((which) < 19 ? 4 : 8) // Times each scene is drawn, more for the later ones, which can take longer than a frame
#define SCENES 47

#define BYTE(a) (*(volatile unsigned char*)(a))
enum { OPAQUE = 31 << 16, BOTH = 0xC0, NEWDEPTH = 1 << 11, EQUAL = 1 << 14, FOG = 1 << 15 };
#define ID(n) ((n) << 24)
#define MODE(n) ((n) << 4)
#define ALPHA(n) ((n) << 16)

static unsigned seed;
static unsigned rnd(unsigned n) {
    seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
    return (seed >> 3) % n;
}

static void waitVblank(void) {
    while (REG16(0x04000006) == 192);
    while (REG16(0x04000006) != 192);
}

// A vertex at the origin takes the matrix's last row as its clip coordinates, with no rounding
static void vertex(int x, int y, int z, int w, unsigned color, int s, int t) {
    static const int identity[12] = { 0x1000, 0, 0, 0, 0, 0x1000, 0, 0, 0, 0, 0x1000, 0 };
    REG32(0x04000480) = color;
    REG32(0x04000488) = (s & 0xFFFF) | ((unsigned)t << 16);
    for (int i = 0; i < 12; i++) REG32(0x04000458) = identity[i];
    REG32(0x04000458) = x; REG32(0x04000458) = y; REG32(0x04000458) = z; REG32(0x04000458) = w;
    REG32(0x0400048C) = 0; REG32(0x0400048C) = 0;
}

// A vertex by its place on the screen in 1/16 of a pixel, its W, and its depth from -0x1000 to 0x1000
static void at(int x, int y, int depth, int w, unsigned color, int s, int t) {
    vertex((x - 2048) * w / 2048, (1536 - y) * w / 1536, (int)((long long)depth * w >> 12), w, color, s, t);
}

static void begin(unsigned attr, unsigned texture, unsigned palette, int quads) {
    REG32(0x040004A4) = attr;
    REG32(0x040004A8) = texture;
    REG32(0x040004AC) = palette;
    REG32(0x04000500) = quads;
}
static void end(void) { REG32(0x04000504) = 0; }

// The textures, one of each format, with their sizes; see makeTextures
enum { NONE, A3I5, PAL4, PAL16, PAL256, TEX4X4, A5I3, DIRECT, MASKED };
static const struct { unsigned param, palette; int width, height; } textures[] = {
    { 0, 0, 0, 0 },
    { (1 << 26) | (3 << 20) | (3 << 23) | (0x00000 >> 3), 0, 64, 64 },
    { (2 << 26) | (3 << 20) | (2 << 23) | (0x01000 >> 3), 0x200 >> 3, 64, 32 },
    { (3 << 26) | (2 << 20) | (3 << 23) | (0x01800 >> 3), 0x300 >> 4, 32, 64 },
    { (4 << 26) | (4 << 20) | (3 << 23) | (0x02000 >> 3), 0x400 >> 4, 128, 64 },
    { (5 << 26) | (3 << 20) | (3 << 23) | (0x04000 >> 3), 0x800 >> 4, 64, 64 },
    { (6 << 26) | (3 << 20) | (3 << 23) | (0x06000 >> 3), 0xC00 >> 4, 64, 64 },
    { (7u << 26) | (3 << 20) | (3 << 23) | (0x08000 >> 3), 0, 64, 64 },
    { (4 << 26) | (4 << 20) | (3 << 23) | (1 << 29) | (0x02000 >> 3), 0x400 >> 4, 128, 64 },
};

static void makeTextures(void) {
    volatile unsigned short *texels = (volatile unsigned short*)0x06800000; // VRAM A, then B for the rest of the 4x4's
    volatile unsigned short *colors = (volatile unsigned short*)0x06880000; // VRAM E
    seed = 0x1234567;
    // Patterns with flat parts, slopes and noise, so both edges and exact texels show
    for (int i = 0; i < 0x8000; i++) {
        int x = i & 31, y = i >> 5;
        unsigned v = ((x >> 3) ^ (y >> 3)) & 1 ? rnd(0x10000) : (x * 0x0801 + y * 0x0110);
        if (i >= 0x4000 && i < 0x8000) v |= 0x8000; // Direct colors, mostly solid
        if (i >= 0x4000 && !(rnd(5))) v &= 0x7FFF;
        texels[i] = v;
    }
    for (int i = 0; i < 0x1000; i++) texels[0x10000 + i] = ((i & 3) << 14) | rnd(0x80); // 4x4 blocks' palettes and modes
    for (int i = 0; i < 0x2000; i++) colors[i] = (i & 31) < 16 ? rnd(0x8000) : (i & 31) * 0x0421;
    // The clear image: colors in slot 2 and depths in slot 3
    volatile unsigned short *image = (volatile unsigned short*)0x06840000, *depth = (volatile unsigned short*)0x06860000;
    for (int i = 0; i < 0x10000; i++) {
        int x = i & 255, y = i >> 8;
        image[i] = ((x >> 3) & 31) | (((y >> 3) & 31) << 5) | ((((x ^ y) >> 4) & 15) << 10) | ((x ^ y) & 32 ? 0x8000 : 0);
        depth[i] = ((x & 64) ? 0x7FFF : 0x3000 + y * 32) | ((x + y) & 16 ? 0x8000 : 0);
    }
}

static unsigned color(void) { return rnd(0x8000); }

// Any triangles or quads, some reaching out of the screen, with depths and Ws of their own at each vertex
static void shapes(int count, int size, unsigned attr, int texture, int perspective, int ids) {
    for (int i = 0; i < count; i++) {
        int quad = rnd(2), n = quad ? 4 : 3, cx = rnd(4400) - 150, cy = rnd(3300) - 110, r = 40 + rnd(size);
        int depth = rnd(0x1E00) - 0xF00;
        unsigned t = textures[texture].param;
        int w = textures[texture].width, h = textures[texture].height;
        t |= rnd(16) << 16; // Repeats and flips
        begin(attr | (ids ? ID(rnd(ids)) : 0), t, textures[texture].palette, quad);
        static const signed char places[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
        for (int k = 0; k < n; k++) {
            int x = cx + places[k][0] * r + (int)rnd(r + 1) - r / 2, y = cy + places[k][1] * r + (int)rnd(r + 1) - r / 2;
            int vw = perspective ? 0x800 + rnd(0x4000) : 0x1000;
            at(x, y, depth + (int)rnd(0x200) - 0x100, vw, color(), (int)rnd(w * 32 + 1) - w * 8, (int)rnd(h * 32 + 1) - h * 8);
        }
        end();
    }
}

static void rectangle(int x, int y, int w, int h, int depth, unsigned attr, int texture, unsigned c) {
    // On whole pixels, with a texel to each, as games draw 2D pictures with 3D
    begin(attr, textures[texture].param | (3 << 16), textures[texture].palette, 1);
    at(x * 16, y * 16, depth, 0x1000, c, 0, 0);
    at((x + w) * 16, y * 16, depth, 0x1000, c, w * 16, 0);
    at((x + w) * 16, (y + h) * 16, depth, 0x1000, c, w * 16, h * 16);
    at(x * 16, (y + h) * 16, depth, 0x1000, c, 0, h * 16);
    end();
}

static void ground(unsigned attr, int texture, unsigned c) {
    // A floor towards the horizon, the hardest case for textures in perspective
    begin(attr, textures[texture].param | (3 << 16), textures[texture].palette, 1);
    vertex(-0x9000, -0x3000, 0x0000, 0x1000, c, -0x1000, 0);
    vertex(0x9000, -0x3000, 0x0000, 0x1000, c, 0x1000, 0);
    vertex(0x9000, -0x3000, 0x16000, 0x18000, c, 0x1000, 0x3000);
    vertex(-0x9000, -0x3000, 0x16000, 0x18000, c, -0x1000, 0x3000);
    end();
}

static void mixed(int count, int size, unsigned attr, int perspective) {
    // Any texture, way of coloring and transparency for each one
    for (int i = 0; i < count; i++) {
        unsigned kind = rnd(8), a = kind < 5 ? OPAQUE : ALPHA(1 + rnd(30));
        if (rnd(3)) a |= FOG;
        if (kind > 5) a |= NEWDEPTH;
        shapes(1, size, attr | a | BOTH | MODE(rnd(3)), rnd(MASKED + 1), perspective && rnd(4), 63);
    }
}

static void shadow(unsigned attr, int size, int texture, int perspective, int id) {
    // A mask that isn't drawn and then the shadow, from the same shape
    unsigned first = seed;
    shapes(1, size, attr | BOTH | MODE(3), texture, perspective, 0);
    seed = first;
    shapes(1, size, attr | BOTH | MODE(3) | ID(id), texture, perspective, 0);
}

// A vertex by its place in the world, in 1/4096, seen from the middle; W is the distance, so things at the same distance share it
static void world(int x, int y, int z, unsigned color, int s, int t) {
    vertex(x, y * 4 / 3, (int)(((long long)(z - 0x800) * 0x1040) >> 12), z, color, s, t);
}

static void wall(int x0, int z0, int x1, int z1, int low, int high, unsigned attr, int texture, unsigned c) {
    // Upright, so each side's two corners are at one distance
    int s = textures[texture].width * 16 << rnd(2), t = textures[texture].height * 16 << rnd(2);
    begin(attr, textures[texture].param | (rnd(16) << 16), textures[texture].palette, 1);
    world(x0, high, z0, c, 0, 0); world(x1, high, z1, c, s, 0); world(x1, low, z1, c, s, t); world(x0, low, z0, c, 0, t);
    end();
}

static void box(int x, int y, int z, int size, unsigned attr, int texture) {
    // The sides that can be seen, the front one straight ahead
    unsigned c = color();
    wall(x, z, x + size, z, y, y + size, attr, texture, c);
    if (x > 0) wall(x, z, x, z + size, y, y + size, attr, texture, c >> 1 & 0x3DEF);
    else wall(x + size, z, x + size, z + size, y, y + size, attr, texture, c >> 1 & 0x3DEF);
    int high = y + size, top = y > 0 ? y : high, w = textures[texture].width * 16, h = textures[texture].height * 16;
    begin(attr, textures[texture].param | (3 << 16), textures[texture].palette, 1); // The top, or the bottom if it's above
    world(x, top, z, 0x7FFF, 0, h); world(x + size, top, z, 0x7FFF, w, h);
    world(x + size, top, z + size, 0x7FFF, w, 0); world(x, top, z + size, 0x7FFF, 0, 0);
    end();
}

static void boxes(int count, unsigned attr, int texture, int ids) {
    for (int i = 0; i < count; i++) {
        int z = 0x1400 + rnd(0x9000), x = (int)rnd(z * 2) - z, y = (int)rnd(z) - z * 2 / 3;
        box(x, y, z, 0x300 + rnd(0x1400), attr | ID(1 + rnd(ids)), texture < 0 ? (int)rnd(MASKED + 1) : texture);
    }
}

static void signs(int count, unsigned attr, int texture, int ids) {
    // Pictures that face the view at any distance, some with other colors at each corner
    for (int i = 0; i < count; i++) {
        int k = texture < 0 ? 1 + (int)rnd(MASKED) : texture, z = 0x1200 + rnd(0x7000), x = (int)rnd(z * 2) - z, y = (int)rnd(z) - z / 2;
        int w = 0x200 + rnd(0x1800), h = 0x200 + rnd(0x1800), s = textures[k].width * 16, t = textures[k].height * 16, plain = rnd(3);
        begin(attr | ID(1 + rnd(ids)), textures[k].param | (rnd(16) << 16), textures[k].palette, 1);
        world(x, y + h, z, plain ? 0x7FFF : color(), 0, 0); world(x + w, y + h, z, plain ? 0x7FFF : color(), s, 0);
        world(x + w, y, z, plain ? 0x7FFF : color(), s, t); world(x, y, z, plain ? 0x7FFF : color(), 0, t);
        end();
    }
}

static void corridor(unsigned attr, int texture, int from, int to) {
    // Floor, ceiling and two walls in pieces, each starting where the last one ends
    for (int z = from; z < to; z += 0x1000) {
        int t = texture < 0 ? 1 + (int)rnd(MASKED) : texture, w = textures[t].width * 16, h = textures[t].height * 16;
        wall(-0x1800, z, -0x1800, z + 0x1000, -0x1000, 0x1200, attr | ID(1), t, 0x7FFF);
        wall(0x1800, z, 0x1800, z + 0x1000, -0x1000, 0x1200, attr | ID(2), t, 0x6318);
        for (int y = -0x1000; y <= 0x1200; y += 0x2200) {
            begin(attr | ID(3), textures[t].param | (3 << 16), textures[t].palette, 1);
            world(-0x1800, y, z, 0x7FFF, 0, 0); world(0x1800, y, z, 0x7FFF, w, 0);
            world(0x1800, y, z + 0x1000, 0x7FFF, w, h); world(-0x1800, y, z + 0x1000, 0x7FFF, 0, h);
            end();
        }
    }
}

static void replay(void) {
    // The polygons of a frame of Zelda: Spirit Tracks, as arm9.c draws them
    for (int i = 0; i < SCENE_POLYGONS; i++) {
        begin((scene[i].attr & ~0x3F) | BOTH, 0, 0, scene[i].size != 3);
        for (int j = 0; j < (int)scene[i].size; j++) {
            const unsigned *v = &scene[i].v[j * 5], c = v[4];
            vertex(v[0], v[1], v[2], v[3], ((c & 0x3F) >> 1) | (((c >> 6) & 0x3F) >> 1) << 5 | (((c >> 12) & 0x3F) >> 1) << 10, 0, 0);
        }
        end();
    }
}

static void drawScene(int which) {
    enum { TEXTURES = 1, HIGHLIGHT = 2, ALPHATEST = 4, BLEND = 8, AA = 16, EDGES = 32, FOGALPHA = 64, FOGON = 128, IMAGE = 1 << 14 };
    unsigned control = TEXTURES | BLEND | AA, clear = 0x3F1F0000 | 0x2108, swap = 0;
    seed = 0x9E3779B9 * (which + 1) | 1;
    for (int i = 0; i < 32; i++) REG16(0x04000380 + i * 2) = (i * 0x0400) | ((31 - i) << 5) | (i * i / 31); // Toon colors
    for (int i = 0; i < 32; i++) BYTE(0x04000360 + i) = i * 4 + (i & 3);
    for (int i = 0; i < 8; i++) REG16(0x04000330 + i * 2) = 0x1111 * i & 0x7FFF;
    BYTE(0x04000340) = 0;
    REG32(0x04000358) = 0x001F4210 | (which << 5);
    REG16(0x0400035C) = 0x2000;
    REG32(0x04000354) = 0x7FFF;
    REG32(0x04000580) = (191 << 24) | (255 << 16);
    REG32(0x04000440) = 0; REG32(0x04000454) = 0; REG32(0x04000440) = 1;

    switch (which) {
        case 0: shapes(120, 500, OPAQUE | BOTH, NONE, 0, 64); break; // Colors and depths alone
        case 1: for (int t = PAL4; t <= MASKED; t++) if (t != A5I3) shapes(18, 700, OPAQUE | BOTH, t, 1, 64); break; // Solid textures
        case 2: ground(OPAQUE | BOTH | ID(1), PAL16, 0x7FFF); shapes(30, 400, OPAQUE | BOTH, DIRECT, 1, 64); break;
        case 3: // Translucent colors and textures, sorted by the DS
            shapes(20, 900, OPAQUE | BOTH, NONE, 0, 8);
            for (int a = 1; a < 31; a += 3) shapes(4, 700, ALPHA(a) | BOTH, a & 1 ? NONE : PAL16, 1, 63);
            shapes(16, 700, OPAQUE | BOTH, A3I5, 1, 63); shapes(16, 700, ALPHA(20) | BOTH, A5I3, 1, 63);
            break;
        case 4: // The same in the order given, some writing depths, on a clear color that's see-through
            swap = 1; clear = 0x3F0A0000 | 0x7C10;
            for (int i = 0; i < 12; i++) {
                shapes(3, 900, ALPHA(4 + i * 2) | BOTH | (i & 1 ? NEWDEPTH : 0), i % 3 ? A5I3 : NONE, 0, 63);
                shapes(2, 600, OPAQUE | BOTH, PAL256, 0, 63);
            }
            break;
        case 5: shapes(40, 600, OPAQUE | BOTH | MODE(2), NONE, 0, 64); shapes(30, 600, OPAQUE | BOTH | MODE(2), PAL16, 1, 64);
            shapes(20, 600, ALPHA(16) | BOTH | MODE(2), A5I3, 1, 63); break; // Toon
        case 6: control |= HIGHLIGHT; shapes(40, 600, OPAQUE | BOTH | MODE(2), NONE, 0, 64);
            shapes(30, 600, OPAQUE | BOTH | MODE(2), PAL16, 1, 64); shapes(20, 600, ALPHA(16) | BOTH | MODE(2), A3I5, 1, 63); break;
        case 7: shapes(30, 700, OPAQUE | BOTH | MODE(1), DIRECT, 1, 64); shapes(30, 700, OPAQUE | BOTH | MODE(1), A5I3, 1, 63);
            shapes(20, 700, ALPHA(14) | BOTH | MODE(1), A3I5, 1, 63); break; // Decals
        case 8: // Shadows: a mask that isn't drawn, then the shadow where the mask was behind something
            ground(OPAQUE | BOTH | ID(1), PAL256, 0x7FFF); shapes(12, 700, OPAQUE | BOTH, NONE, 0, 8);
            for (int i = 0; i < 10; i++) {
                unsigned at = seed;
                shapes(1, 900, ALPHA(16) | BOTH | MODE(3), NONE, 0, 0);
                seed = at;
                shapes(1, 900, ALPHA(16) | BOTH | MODE(3) | ID(40 + i), NONE, 0, 0);
            }
            break;
        case 9: control |= FOGON | (5 << 8); REG16(0x0400035C) = 0x1000; ground(OPAQUE | BOTH | FOG | ID(1), PAL16, 0x7FFF);
            shapes(40, 600, OPAQUE | BOTH | FOG, NONE, 1, 64); shapes(16, 600, ALPHA(12) | BOTH | FOG, NONE, 0, 63);
            shapes(10, 600, OPAQUE | BOTH, NONE, 0, 64); break; // Fog, with some left out of it
        case 10: control |= EDGES; shapes(90, 500, OPAQUE | BOTH, NONE, 0, 64); shapes(12, 600, ALPHA(15) | BOTH, NONE, 0, 63); break;
        case 11: control |= EDGES | FOGON | FOGALPHA | (4 << 8); control &= ~AA; swap = 2; // Everything by W
            ground(OPAQUE | BOTH | FOG | ID(1), DIRECT, 0x7FFF); shapes(50, 600, OPAQUE | BOTH | FOG, PAL4, 1, 64);
            shapes(20, 600, ALPHA(18) | BOTH | FOG, A5I3, 1, 63); break;
        case 12: shapes(60, 700, BOTH, NONE, 0, 64); shapes(20, 500, OPAQUE | BOTH, NONE, 0, 64); break; // Wireframes
        case 13: control |= IMAGE; REG16(0x04000356) = 0x0503; shapes(40, 600, OPAQUE | BOTH, NONE, 0, 64);
            shapes(20, 600, ALPHA(13) | BOTH, NONE, 0, 63); break; // The clear image, moved a little
        case 18: REG32(0x04000354) = 0x4400; shapes(60, 600, OPAQUE | BOTH, NONE, 0, 64);
            shapes(20, 600, ALPHA(13) | BOTH, NONE, 0, 63); break; // A clear depth in the middle of the polygons'
        case 14: // 2D pictures: rows of rectangles that touch, over a background, some of them see-through
            rectangle(0, 0, 256, 192, 0xF00, OPAQUE | BOTH | ID(1), DIRECT, 0x7FFF);
            for (int i = 0; i < 40; i++) rectangle((i % 8) * 32 + 1, (i / 8) * 36 + 3, 32, 36, 0x400 - i, OPAQUE | BOTH | ID(2), PAL256 + (i % 3) * 2, 0x7FFF);
            for (int i = 0; i < 12; i++) rectangle(i * 20, i * 13, 48, 40, -i * 16, ALPHA(8 + i) | BOTH | ID(3 + i), i & 1 ? MASKED : NONE, 0x7FFF - i * 0x421);
            break;
        case 15: control |= ALPHATEST | EDGES | FOGON | (6 << 8); BYTE(0x04000340) = 9; swap = 2; // All of it together
            ground(OPAQUE | BOTH | FOG | ID(1), PAL256, 0x7FFF); shapes(20, 700, OPAQUE | BOTH | FOG, MASKED, 1, 64);
            shapes(20, 700, OPAQUE | BOTH | MODE(2), PAL16, 1, 64); shapes(20, 700, ALPHA(20) | BOTH | EQUAL, A3I5, 1, 63);
            shapes(20, 700, OPAQUE | BOTH | FOG, A5I3, 1, 63); shapes(10, 500, BOTH, NONE, 0, 64); break;

        // These were made after the simulator's rules, to test them with scenes they weren't found from
        case 19: control |= EDGES | FOGON | (5 << 8); REG16(0x0400035C) = 0x1800; // Shadows in fog, on marked edges
            ground(OPAQUE | BOTH | FOG | ID(1), TEX4X4, 0x7FFF); shapes(24, 700, OPAQUE | BOTH | FOG, PAL4, 1, 12);
            for (int i = 0; i < 12; i++) shadow(ALPHA(6 + i * 2) | (i & 1 ? FOG : 0), 1100, NONE, i & 2, 30 + i);
            break;
        case 20: control |= IMAGE; REG16(0x04000356) = 0x4321; // Shadows over the clear image, toon and see-through shapes
            shapes(24, 700, OPAQUE | BOTH | MODE(2), DIRECT, 1, 12); shapes(12, 600, ALPHA(17) | BOTH | NEWDEPTH, A5I3, 1, 20);
            for (int i = 0; i < 12; i++) shadow(ALPHA(9 + i), 1200, i % 3 ? NONE : PAL16, 0, 21 + i % 3);
            break;
        case 21: control |= FOGON | ALPHATEST | (6 << 8); BYTE(0x04000340) = 5; swap = 1; // Toon with transparency and fog
            for (int i = 0; i < 14; i++) shapes(4, 800, ALPHA(3 + i * 2) | BOTH | MODE(2) | FOG, i % 9, 1, 63);
            shapes(20, 500, OPAQUE | BOTH | MODE(2) | FOG, MASKED, 1, 64); break;
        case 22: control |= HIGHLIGHT | EDGES | FOGON | FOGALPHA | (3 << 8); swap = 2; clear = 0x3F0C0000 | 0x1CE7; // Highlights by W
            ground(OPAQUE | BOTH | MODE(2) | FOG | ID(1), A5I3, 0x56B5); shapes(40, 700, OPAQUE | BOTH | MODE(2) | FOG, PAL256, 1, 64);
            shapes(24, 700, ALPHA(21) | BOTH | MODE(2), TEX4X4, 1, 63); break;
        case 23: // Decals on the same places as what they're on, where the depth has to be equal
            for (int i = 0; i < 24; i++) {
                unsigned first = seed;
                shapes(1, 900, OPAQUE | BOTH, NONE, i & 1, 64);
                unsigned next = seed;
                seed = first; shapes(1, 900, OPAQUE | BOTH | MODE(1) | EQUAL, NONE, i & 1, 64);
                seed = first; shapes(1, 900, ALPHA(5 + i) | BOTH | EQUAL, NONE, i & 1, 63);
                seed = next;
            }
            shapes(20, 700, OPAQUE | BOTH | MODE(1), MASKED, 1, 64); break;
        case 24: control |= EDGES | FOGON | (5 << 8); mixed(110, 700, 0, 1); break; // Any mix, by Z
        case 25: control |= EDGES | FOGON | (5 << 8); swap = 2; mixed(110, 700, 0, 1); break; // By W
        case 26: control |= FOGON | FOGALPHA | ALPHATEST | (4 << 8); BYTE(0x04000340) = 13; swap = 1; clear = 0x3F100000 | 0x03E0;
            mixed(450, 130, 0, 1); break; // Many small ones, in the order given
        case 27: control |= EDGES | FOGON | (6 << 8); // Wireframes with textures
            for (int t = NONE; t <= MASKED; t++) shapes(8, 800, BOTH | FOG, t, 1, 64);
            shapes(16, 700, ALPHA(11) | BOTH | FOG, PAL16, 1, 63); shapes(20, 500, OPAQUE | BOTH, TEX4X4, 1, 64); break;
        case 28: control &= ~AA; swap = 3; // Everything large, without anti-aliasing
            ground(OPAQUE | BOTH | ID(1), DIRECT, 0x7FFF); shapes(30, 2600, OPAQUE | BOTH, TEX4X4, 1, 64);
            shapes(16, 2600, ALPHA(9) | BOTH, A3I5, 1, 63); shapes(8, 3000, ALPHA(24) | BOTH | NEWDEPTH, NONE, 0, 63); break;
        case 29: // Pictures at places and sizes between pixels, as games scale sprites
            rectangle(0, 0, 256, 192, 0xF00, OPAQUE | BOTH | ID(1), PAL256, 0x7FFF);
            for (int i = 0; i < 70; i++) {
                int t = 1 + rnd(MASKED), x = rnd(3900) - 100, y = rnd(2900) - 100, sw = 90 + rnd(900), sh = 90 + rnd(900), d = 0x700 - i * 16;
                int right = textures[t].width * 16, bottom = textures[t].height * 16;
                begin((rnd(3) ? OPAQUE : ALPHA(1 + rnd(30))) | BOTH | ID(2 + rnd(60)), textures[t].param | (rnd(16) << 16), textures[t].palette, 1);
                at(x, y, d, 0x1000, 0x7FFF, 0, 0); at(x + sw, y, d, 0x1000, 0x7FFF, right, 0);
                at(x + sw, y + sh, d, 0x1000, 0x7FFF, right, bottom); at(x, y + sh, d, 0x1000, 0x7FFF, 0, bottom);
                end();
            }
            break;
        case 30: control |= IMAGE | EDGES | FOGON | ALPHATEST | (4 << 8); BYTE(0x04000340) = 3; REG16(0x04000356) = 0xC0A5;
            mixed(60, 800, 0, 1); for (int i = 0; i < 6; i++) shadow(ALPHA(15) | FOG, 1300, NONE, 1, 50 + i); break;
        case 31: control |= EDGES; // Slivers, which are where coverage is hardest to get right
            for (int i = 0; i < 260; i++) {
                int x = rnd(4000), y = rnd(3000), dx = rnd(1600) - 800, dy = rnd(1600) - 800, t = rnd(4) ? NONE : PAL16, w = 0x900 + rnd(0x3000);
                begin((rnd(4) ? OPAQUE : ALPHA(16)) | BOTH | ID(rnd(63)), textures[t].param | (3 << 16), textures[t].palette, 0);
                at(x, y, rnd(0x1800) - 0xC00, 0x1000, color(), 0, 0);
                at(x + dx, y + dy, rnd(0x1800) - 0xC00, w, color(), 0x400, 0x100);
                at(x + dx + rnd(40) - 20, y + dy + rnd(40) - 20, rnd(0x1800) - 0xC00, w, color(), 0, 0x400);
                end();
            }
            break;
        case 32: control |= EDGES | FOGON | (5 << 8); swap = 2; // In a part of the screen, as for split screens
            REG32(0x04000580) = (140 << 24) | (211 << 16) | (21 << 8) | 37;
            ground(OPAQUE | BOTH | FOG | ID(1), PAL16, 0x7FFF); mixed(60, 700, 0, 1); break;

        // And these after the rules found from the ones before, with much that stands upright or faces the view
        case 33: control |= EDGES | FOGON | (5 << 8); REG16(0x0400035C) = 0x7A00; // A corridor with things in it
            corridor(OPAQUE | BOTH | FOG, -1, 0x1000, 0xA000); boxes(14, OPAQUE | BOTH | FOG, -1, 60); break;
        case 34: ground(OPAQUE | BOTH | ID(1), PAL16, 0x7FFF); signs(40, OPAQUE | BOTH, -1, 62); signs(30, ALPHA(16) | BOTH, -1, 62); break;
        case 35: control |= EDGES; swap = 2; // Decals and toon by W
            boxes(20, OPAQUE | BOTH | MODE(1), -1, 60); boxes(16, OPAQUE | BOTH | MODE(2), -1, 60); break;
        case 36: control |= EDGES | FOGON | (4 << 8); REG16(0x0400035C) = 0x0C00; mixed(100, 900, 0, 1); boxes(10, OPAQUE | BOTH | FOG, NONE, 60); break;
        case 37: control |= FOGON | FOGALPHA | (6 << 8); swap = 3; clear = 0x3F0F0000 | 0x4631; mixed(120, 600, 0, 1); break;
        case 38: control |= EDGES; boxes(64, OPAQUE | BOTH, NONE, 8); break; // Flat colors, whose edges mix two of them
        case 39: ground(OPAQUE | BOTH | ID(1), DIRECT, 0x7FFF); boxes(16, OPAQUE | BOTH, PAL256, 12); // Shadows on boxes
            for (int i = 0; i < 12; i++) shadow(ALPHA(15 + (i & 1)), 1300, NONE, i & 1, 30 + i);
            break;
        case 40: control |= FOGON | FOGALPHA | (3 << 8); clear = 0x3F100000 | 0x2D6B; // See-through things in fog, half of each
            for (int i = 0; i < 32; i++) BYTE(0x04000360 + i) = i < 8 ? i * 8 : 64;
            corridor(ALPHA(15) | BOTH | FOG, PAL4, 0x1800, 0x7800); signs(30, ALPHA(16) | BOTH | FOG | NEWDEPTH, A5I3, 62); break;
        case 41: // Large flat ones over each other, where anti-aliasing mixes two colors on every edge
            shapes(50, 1800, OPAQUE | BOTH, NONE, 0, 64); boxes(20, OPAQUE | BOTH, NONE, 60); signs(20, OPAQUE | BOTH, NONE, 62); break;
        case 42: control |= HIGHLIGHT | ALPHATEST | EDGES; BYTE(0x04000340) = 11;
            boxes(12, OPAQUE | BOTH | MODE(2), -1, 60); signs(36, OPAQUE | BOTH | MODE(2), A3I5, 62); signs(16, ALPHA(24) | BOTH | MODE(2), A5I3, 62); break;
        case 43: control |= FOGON | (5 << 8); boxes(24, BOTH | FOG, NONE, 60); signs(24, BOTH, PAL16, 62); corridor(BOTH, NONE, 0x1000, 0x6000); break;
        case 44: control |= IMAGE | FOGON | (5 << 8); REG16(0x04000356) = 0x1C38; // Over the clear image
            boxes(16, OPAQUE | BOTH | FOG, -1, 60); boxes(12, ALPHA(16) | BOTH | FOG, TEX4X4, 60); signs(16, ALPHA(9) | BOTH, -1, 62); break;
        case 45: swap = 1; // Pictures right on what's behind them, where the depths have to be equal
            for (int i = 0; i < 26; i++) {
                unsigned first = seed;
                boxes(1, OPAQUE | BOTH, NONE, 60);
                unsigned next = seed;
                seed = first; boxes(1, OPAQUE | BOTH | EQUAL | MODE(1), i & 1 ? A5I3 : MASKED, 60);
                seed = next;
            }
            signs(20, ALPHA(16) | BOTH | NEWDEPTH, NONE, 62); break;
        case 46: control |= EDGES | FOGON | (5 << 8); swap = 2; REG32(0x04000580) = (170 << 24) | (255 << 16) | (64 << 8) | 90;
            corridor(OPAQUE | BOTH | FOG, TEX4X4, 0x1000, 0x8000); boxes(16, OPAQUE | BOTH | FOG, -1, 60); mixed(20, 600, 0, 1); break;
    }
    if (which == 16 || which == 17) {
        // A real game's frame, with all of its effects and then only anti-aliasing
        control = which == 16 ? SCENE_DISP3DCNT : (SCENE_DISP3DCNT & 0xF) | AA; clear = SCENE_CLEAR_COLOR; swap = 2;
        REG32(0x04000354) = SCENE_CLEAR_DEPTH; REG32(0x04000358) = SCENE_FOG_COLOR; REG16(0x0400035C) = SCENE_FOG_OFFSET;
        for (int i = 0; i < 32; i++) BYTE(0x04000360 + i) = sceneFog[i];
        for (int i = 0; i < 8; i++) REG16(0x04000330 + i * 2) = sceneEdge[i];
        replay();
    }
    REG16(0x04000060) = control;
    REG32(0x04000350) = clear;
    REG32(0x04000540) = swap;
}

void cpuMain(void) {
    SCENE = 0;
    REG32(0x04000304) = 0x820F;
    REG32(0x04000240) = 0x80808080; REG32(0x04000244) = 0x80; // VRAM A to E to the CPU
    makeTextures();
    BYTE(0x04000240) = 0x83; BYTE(0x04000241) = 0x8B; // Textures in slots 0 and 1, the clear image in 2 and 3
    BYTE(0x04000242) = 0x93; BYTE(0x04000243) = 0x9B; BYTE(0x04000244) = 0x83; // and the palettes
    REG32(0x04000000) = 0x10108; // Just the 3D layer
    REG32(0x04000600) = 1 << 15;
    int start = START;
    if (start >= SCENES) { SCENE = start + 1; while (1) waitVblank(); }
    for (int which = start; ; which = (which + 1) % SCENES) {
        for (int i = 0; i < HOLD(which); i++) {
            waitVblank();
            SCENE = which + 1;
            drawScene(which);
        }
    }
}
