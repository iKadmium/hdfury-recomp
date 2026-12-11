/*
 * dynres.cpp -- 1080p's scene width.
 *
 * In its 1080p mode the game renders the scene 1080 high and 1300 to 1920 wide
 * (steps of 20) and stretches it to 1920 before the HUD. Its flip (0x3AC704)
 * flags whether it finished within 29,999 timebase ticks (0.38 ms) of the last
 * vblank, and the main loop (0x6ABAC), which reads the flag through 0x3AC430
 * along with the frame's time, narrows the scene when it was not. Our flips
 * land ~0.7 ms after the vblank, so the game sits at 1300 however idle the
 * machine is. So every flip is reported as having kept up: 1900-1920 (the game
 * still narrows a step when the frame's time runs over). HDFURY_DYNRES=1
 * leaves the game its own answer.
 */
#include <cstdlib>

#include "ppu_recomp.h"

void func_003AC430_lifted(ppu_context* ctx);
void (func_003AC430)(ppu_context* ctx)
{
    static const bool hold = [] { const char* e = getenv("HDFURY_DYNRES"); return !(e && *e == '1'); }();
    func_003AC430_lifted(ctx);
    if (hold) ctx->gpr[3] = 1;
}
