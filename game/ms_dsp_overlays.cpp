// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * MultiStream DSP plugins as lifted overlays.
 *
 * The audio mixer SPU (MultiStream) runs its effect chain from plugins
 * (mstream_dsp_*.pic, embedded in the EBOOT): it copies each to the heap and
 * DMAs its code into one slot at LS 0x37000 when it is that plugin's turn.
 * Code loaded at run time isn't in the ahead-of-time lift, so it ran in the
 * SPU interpreter. The build lifts the plugin bodies at that base
 * (HDFURY_MS_DSP_BLOBS in CMakeLists.txt) and passes their image ids and
 * first 16 bytes here; registering each as a signature overlay lets the
 * runtime recognise the DMA that loads it and dispatch into the lifted code.
 *
 * PS3RECOMP_MS_DSP_OVERLAYS=0 leaves them interpreted.
 */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" void spu_overlay_register_sig(const uint8_t sig[16], int image_id);

#ifndef HDFURY_MS_DSP_IDS
#define HDFURY_MS_DSP_IDS ""
#endif

namespace {
int hexval(char c) { return c >= '0' && c <= '9' ? c - '0' : (c | 0x20) >= 'a' && (c | 0x20) <= 'f' ? (c | 0x20) - 'a' + 10 : -1; }

struct Register {
    Register()
    {
        const char* off = getenv("PS3RECOMP_MS_DSP_OVERLAYS");
        if (off && strcmp(off, "0") == 0) return;
        /* "<vaddr>:<image id>:<32 hex digits>,..." */
        const char* p = HDFURY_MS_DSP_IDS;
        int n = 0;
        while (*p) {
            unsigned vaddr = 0; int id = 0; char hex[33] = { 0 };
            if (sscanf(p, "%x:%d:%32[0-9a-fA-F]", &vaddr, &id, hex) == 3 && strlen(hex) == 32) {
                uint8_t sig[16];
                for (int i = 0; i < 16; i++) sig[i] = (uint8_t)(hexval(hex[2 * i]) << 4 | hexval(hex[2 * i + 1]));
                spu_overlay_register_sig(sig, id);
                n++;
            }
            const char* c = strchr(p, ',');
            if (!c) break;
            p = c + 1;
        }
        if (n) fprintf(stderr, "[ms-dsp] %d MultiStream DSP plugins registered as lifted overlays\n", n);
    }
} g_register;
}  // namespace
