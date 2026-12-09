/*
 * debug_weapons.cpp -- give a chosen weapon at every weapon pad (testing aid).
 *
 * HDFURY_FORCE_WEAPON=quake: every weapon-pad pickup, for every racer, is a
 * Quake, without touching the game's data. Off (the default), the pickup
 * rolls run as the game wrote them.
 *
 * The port owns the two pickup rolls, both (obj, racer, ...): 0x00291798 for
 * the AI and 0x00292224 for the player. They read the pickup odds for the
 * racer's class (the player's through three columns: normal, last place,
 * leading), drop weapons the event does not allow (0x00013830) and draw one.
 * Quake carries an extra rule: its weight is left out while a quake is
 * already in progress. Forcing skips the roll and calls the weapon's give
 * function the way the AI roll's own branch for it does: for Quake (weapon
 * id 2), 0x0028742C(*(obj + 0x74), slot) with slot = obj + racer * 560 + 144.
 */
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ppu_recomp.h"

extern uint8_t* vm_base;

void func_00291798_lifted(ppu_context* ctx);
void func_00292224_lifted(ppu_context* ctx);
void func_0028742C(ppu_context* ctx);

namespace {

uint32_t be32(uint32_t ea) { const uint8_t* p = vm_base + ea; return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* 0 = off; otherwise the weapon to give. Only Quake is mapped so far. */
int force_mode()
{
    static int m = -1;
    if (m < 0) {
        const char* e = getenv("HDFURY_FORCE_WEAPON");
        m = (e && !strcmp(e, "quake")) ? 1 : 0;
        if (e && *e && !m) fprintf(stderr, "[force-weapon] unknown weapon '%s' (known: quake); pickups left alone\n", e);
        if (m) fprintf(stderr, "[force-weapon] every weapon pad gives: quake\n");
    }
    return m;
}

void give_forced(ppu_context* ctx, const char* who)
{
    const uint32_t obj = (uint32_t)ctx->gpr[3];
    const uint32_t racer = (uint32_t)ctx->gpr[4];
    const uint32_t slot = obj + racer * 560u + 144u;
    /* The rolls are called with the caller's TOC in r2, as the give function
     * expects; set its two arguments and call it directly. */
    ctx->gpr[3] = be32(obj + 0x74);
    ctx->gpr[4] = slot;
    func_0028742C(ctx);
    static int n = 0;
    if (n++ < 40) fprintf(stderr, "[force-weapon] %s racer %u: quake\n", who, racer);
}

}  // namespace

void (func_00291798)(ppu_context* ctx) { if (force_mode()) give_forced(ctx, "ai"); else func_00291798_lifted(ctx); }
void (func_00292224)(ppu_context* ctx) { if (force_mode()) give_forced(ctx, "player"); else func_00292224_lifted(ctx); }
