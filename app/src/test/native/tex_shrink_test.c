// Unit test for the texture-shrink size gate (tex_shrink.h).
// Build: cc -std=c11 -Wall -Wextra -Werror app/src/test/native/tex_shrink_test.c -o /tmp/tex_shrink_test
#include <stdio.h>

#include "../../main/cpp/vulkan_wrapper/tex_shrink.h"

static int failures;

static void expect(int got, int want, const char* what) {
    if (got != want) {
        printf("FAIL: %s: got %d, want %d\n", what, got, want);
        failures++;
    }
}

int main(void) {
    // Historical either-side rule (tiers: 2048 / 1024 / 512).
    expect(rd_tex_shrinkable_size(8192, 512, 2048, 0), 1, "atlas page either-side");
    expect(rd_tex_shrinkable_size(512, 512, 512, 0), 1, "square at ultra min");
    expect(rd_tex_shrinkable_size(256, 256, 512, 0), 0, "square below ultra min");
    expect(rd_tex_shrinkable_size(2048, 64, 512, 0), 1, "thin strip either-side");

    // Low-RAM mode: from 256, but both sides.
    expect(rd_tex_shrinkable_size(256, 256, 256, 1), 1, "square at low-ram min");
    expect(rd_tex_shrinkable_size(8000, 5000, 256, 1), 1, "menu background both-sides");
    expect(rd_tex_shrinkable_size(2048, 64, 256, 1), 0, "thin strip spared in low-ram");
    expect(rd_tex_shrinkable_size(128, 1024, 256, 1), 0, "narrow texture spared in low-ram");
    expect(rd_tex_shrinkable_size(255, 255, 256, 1), 0, "just below low-ram min");

    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("tex_shrink_test: all passed\n");
    return 0;
}
