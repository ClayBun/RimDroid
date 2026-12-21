// Texture-shrink size gate for vulkan_wrapper.c, split out so it can be unit-tested without
// Vulkan (app/src/test/native/tex_shrink_test.c).
//
// Normally a texture qualifies when EITHER side reaches the minimum (the tiers' historical
// rule: an 8192x512 atlas page is worth halving). Low-RAM mode lowers the minimum to 256 and
// asks for BOTH sides instead: at that size the either-side rule would also halve long thin
// strips (2048x64 UI rows, gradients), whose short side is where shrink artefacts show first
// and which save little memory.
#ifndef RIMDROID_TEX_SHRINK_H
#define RIMDROID_TEX_SHRINK_H

static inline int rd_tex_shrinkable_size(unsigned width, unsigned height,
                                         unsigned min_side, int both_sides) {
    if (both_sides) return width >= min_side && height >= min_side;
    return width >= min_side || height >= min_side;
}

#endif
