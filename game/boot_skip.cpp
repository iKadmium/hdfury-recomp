/*
 * boot_skip.cpp -- skip the boot intro: the PSN connection screen
 * ("PreFMVConnect", ~2 s: a check that moves on after a 1.5 s failure
 * timeout either way) and the Studio Liverpool logo movie (9.3 s:
 * StudioLiverpool_fury.bik, 558 frames at 60 fps). Main menu at ~7 s from
 * launch instead of ~18 s.
 *
 * On by default during development; HDFURY_SKIP_INTRO=0 plays the intro.
 * For an end-user build, turn the default off or make it a setting
 * (docs/PLAN.md, packaging).
 *
 * The front end is data-driven (data/plugins/frontend/gui/skin.xml): its
 * "Studio Logo" screen is an FMV screen whose own redirects send any of
 * Start, Cross, Circle, Square or Triangle to "EpilepsyWarning" ("so we can
 * skip the movie with these buttons"). Those presses do not reach it here
 * (pad input is not acted on during the movie; not looked into), so the
 * option takes the same route at the screen switch instead: the port owns
 * the front end's switch_screen(fe, target, flag) at guest 0x000932D8,
 * whose target is a plain C string, and hands it "EpilepsyWarning" (a
 * constant in the executable) in place of "PreFMVConnect" or "Studio Logo".
 * The logo screen runs a PSN connection check too; skipping both leaves the
 * game offline, as it is here anyway.
 *
 * Nothing is set up during the movie that the game misses: no files are
 * read; the autosave's existence check runs there and again on the screens
 * after. The "Save Warning" screen that follows (the PS3 autosave notice,
 * 5 s) is left alone: the profile loads during it.
 *
 * HDFURY_SCREEN_LOG=1 logs every switch's arguments.
 */
#include "game_screen.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ppu_recomp.h"

extern uint8_t* vm_base;

void func_000932D8_lifted(ppu_context* ctx);

namespace {
constexpr uint32_t kEpilepsyWarning = 0x00628D98u;   /* "EpilepsyWarning\0" in the executable's constants */

bool guest_str_is(uint32_t ea, const char* s)
{
    if (!ea || ea >= 0x40000000u) return false;
    const size_t n = strlen(s) + 1;
    return memcmp(vm_base + ea, s, n) == 0;
}
}  // namespace

void (func_000932D8)(ppu_context* ctx)
{
    static const bool skip = [] {
        const char* e = getenv("HDFURY_SKIP_INTRO");
        const bool on = !(e && *e == '0');   /* on by default during development */
        if (on) fprintf(stderr, "[boot] skipping the intro (PSN check, logo movie); HDFURY_SKIP_INTRO=0 plays it\n");
        return on;
    }();
    static const bool log = getenv("HDFURY_SCREEN_LOG") != nullptr;
    const uint32_t target = (uint32_t)ctx->gpr[4];
    if (log) {
        char b[48] = "-";
        if (target && target < 0x40000000u) {
            int i = 0;
            for (; i < 40 && vm_base[target + i] >= 0x20 && vm_base[target + i] < 0x7F; i++) b[i] = (char)vm_base[target + i];
            b[i] = 0;
        }
        fprintf(stderr, "[screen] switch fe=0x%08X target=0x%08X '%s' flag=0x%X\n", (uint32_t)ctx->gpr[3], target, b,
                (uint32_t)ctx->gpr[5]);
    }
    if (target && target < 0x40000000u) hdfury_screen_switch((const char*)vm_base + target);   /* which screen is up (game_screen.cpp) */
    if (skip && (guest_str_is(target, "Studio Logo") || guest_str_is(target, "PreFMVConnect")) &&
        guest_str_is(kEpilepsyWarning, "EpilepsyWarning"))
        ctx->gpr[4] = kEpilepsyWarning;
    func_000932D8_lifted(ctx);
}
