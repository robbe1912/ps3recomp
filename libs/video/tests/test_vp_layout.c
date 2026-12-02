#include "rsx_vp_layout.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
int main(void) {
    float full[16][4], packed[16][4], copied[16][4];
    memset(full, 0x5A, sizeof full);
    for (uint32_t a = 0; a < 16; ++a) full[a][0] = (float)a;
    for (uint32_t mask = 0; mask <= 0xFFFFu; ++mask) {
        rsx_vp_layout layout;
        rsx_vp_layout_init(&layout, mask);
        CHECK(layout.count && layout.stride == layout.count * 16u);
        memset(packed, 0xA5, sizeof packed);
        memset(copied, 0xA5, sizeof copied);
        rsx_vp_layout_pack(&layout, packed, full);
        rsx_vp_layout_copy(&layout, copied, packed);
        CHECK(memcmp(copied, packed, sizeof packed) == 0);
        for (uint32_t k = layout.count; k < 16; ++k) {
            const unsigned char* bytes = (const unsigned char*)&packed[k];
            for (uint32_t i = 0; i < sizeof packed[k]; ++i) CHECK(bytes[i] == 0xA5);
        }
        for (uint32_t a = 0; a < 16; ++a) {
            const int k = layout.index_of[a];
            CHECK((k >= 0) == !!(layout.mask & (1u << a)));
            if (k >= 0) CHECK(layout.slot[k] == a && memcmp(&packed[k], &full[a], 16) == 0);
        }
        uint32_t aligned;
        CHECK(rsx_vp_layout_align(257u, layout.stride, &aligned));
        CHECK(aligned >= 257u && aligned % layout.stride == 0);
    }
    puts("PASS compact layouts: every mask, slot mapping, packed copy and alignment");
    return 0;
}
