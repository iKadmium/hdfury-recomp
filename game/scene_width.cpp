/*
 * scene_width.cpp -- 1080p's scene is always 1920 wide.
 *
 * In its 1080p mode the game renders the scene 1080 high and 1300 to 1920 wide
 * (32 steps of 20) and stretches it to 1920 before the HUD: its own dynamic
 * resolution. Each frame its main loop (0x6ACCC) goes one step narrower when
 * the last flip did not finish within 0.38 ms of the vblank (0x3AC430; ours
 * land ~0.7 ms after it) or the GPU took over 16.1 ms, else one wider when it
 * took under 15.6.
 *
 * It is switched off here. The width moved with every slower frame, and with
 * it whatever is made at the scene's size; and the port is to have a dynamic
 * resolution and upscalers of its own (docs/RENDERER.md), which want the
 * game's picture at one size.
 *
 * 0x3AC430 (did the flip keep up) is asked at that one place, just before the
 * decision, with the GPU's time in r31 (us, used for nothing else) and the
 * object that keeps the step, at +168, in r28.
 */
#include "ppu_recomp.h"

void func_003AC430_lifted(ppu_context* ctx);
void (func_003AC430)(ppu_context* ctx)
{
    func_003AC430_lifted(ctx);
    ctx->gpr[3] = 1;                                  /* it kept up */
    ctx->gpr[31] = 0;                                 /* the GPU took no time */
    vm_write32((uint32_t)ctx->gpr[28] + 168, 0);      /* step 0: 1920 */
}
