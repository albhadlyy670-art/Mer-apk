#include "gameplay/coop.h"

#include <stddef.h>
#include <string.h>

#include "game/creature.h"
#include "game/gametypes.h"
#include "nups2/ps2ctl.h"
#include "platform/log.h"

extern s32 Level;
extern s32 VEHICLECONTROL;
extern s32 PLAYERCOUNT;
extern struct nupad_s *Pad[];

/* Distance the other player's Crash may wander from this phone's before it is
 * brought back (the camera is the game's own, on this phone's Crash) and how
 * long it may stay there. */
#define NW_COOP_LEASH 34.0f
#define NW_COOP_LEASH_FRAMES 90
/* Frames between spawns the level refused (a character whose model is missing). */
#define NW_COOP_SPAWN_DELAY 60
/* The highest level id the game plays as a level (0x23 on are the title, the hub,
 * the game over screen and the space hub). */
#define NW_COOP_LAST_LEVEL 0x22

static bool nw_coop_wanted_on;
static bool nw_coop_have_input;
static NwPadInput nw_coop_pad_in;
static struct nupad_s nw_coop_pad; /* player 2's controller, in the game's shape */
static bool nw_coop_pad_made;
static u32 nw_coop_pad_buttons;
static s32 nw_coop_blocked;
static s32 nw_coop_away;
static bool nw_coop_live;

static struct creature_s *nw_coop_p1(void)
{
    return &Character[0];
}

static struct creature_s *nw_coop_p2(void)
{
    return &Character[NW_COOP_SLOT];
}

/* Two Crash only on foot in a level: the camera, the level's events and every
 * vehicle belong to this phone's own Crash. */
static bool nw_coop_level_ok(void)
{
    struct creature_s *p = nw_coop_p1();
    if (player == NULL || PLAYERCOUNT == 0) {
        return false;
    }
    if (Level < 0 || Level > NW_COOP_LAST_LEVEL) {
        return false;
    }
    if (VEHICLECONTROL != 0) {
        return false;
    }
    if (p->used == 0 || p->on == 0 || p->obj.dead != 0) {
        return false;
    }
    return true;
}

static void nw_coop_place(struct creature_s *c)
{
    struct creature_s *p = nw_coop_p1();
    memset(&c->obj.mom, 0, sizeof(c->obj.mom));
    c->obj.pos = p->obj.pos;
    c->obj.pos.y += 2.0f;
    c->obj.oldpos = c->obj.pos;
    c->obj.startpos = c->obj.pos;
    c->obj.dead = 0;
    c->obj.die_time = 0.0f;
    c->obj.scale = 1.0f;
    c->obj.SCALE = CData[c->obj.character].scale;
    c->obj.ground = 0;
    c->obj.shadow = 2000000.0f; /* no ground yet: the move finds it */
    c->obj.xz_distance = 0.0f;
    ResetPlayerMoves(c);
    c->obj.anim.action = 0x22;
    c->obj.anim.oldaction = 0x22;
    c->obj.anim.newaction = 0x22;
    c->obj.anim.anim_time = 0.0f;
}

static bool nw_coop_spawn(void)
{
    struct creature_s *c = nw_coop_p2(), *p = nw_coop_p1();
    /* The same character this phone's player is: Crash, or Coco in her levels,
     * so the model and its animation bank are the ones the level loaded. The
     * level only loads one, so both players are that character. */
    if (AddCreature(p->obj.character, NW_COOP_SLOT, -1) == 0) {
        return false;
    }
    if (c->obj.model == NULL) {
        RemoveCreature(c);
        return false;
    }
    nw_coop_place(c);
    nw_log_info(NW_LOG_GAME, "coop: the other player in creature slot %d, character %d", NW_COOP_SLOT,
                (int)p->obj.character);
    return true;
}

static void nw_coop_pad_from(const NwPadInput *in)
{
    if (!nw_coop_pad_made) {
        /* Start from player 1's pad: it carries the game's calibration (stick
         * scales, deadzone), which this one keeps. */
        if (Pad[0] != NULL) {
            nw_coop_pad = *Pad[0];
        } else {
            memset(&nw_coop_pad, 0, sizeof(nw_coop_pad));
        }
        nw_coop_pad.port = 1;
        nw_coop_pad.slot = 0;
        nw_coop_pad_made = true;
    }
    u32 buttons = in != NULL ? in->buttons : 0u;
    u8 lx = in != NULL ? in->lx : 0x80, ly = in != NULL ? in->ly : 0x80;
    u8 rx = in != NULL ? in->rx : 0x80, ry = in != NULL ? in->ry : 0x80;
    nw_coop_pad.paddata_db = buttons & (buttons ^ nw_coop_pad_buttons);
    nw_coop_pad.oldpaddata = nw_coop_pad_buttons;
    nw_coop_pad.paddata = buttons;
    nw_coop_pad_buttons = buttons;
    nw_coop_pad.valid = 1;
    nw_coop_pad.analogue_sticks = 1;
    nw_coop_pad.analogue_buttons = 1;
    nw_coop_pad.rdata.l_alg_x = lx;
    nw_coop_pad.rdata.l_alg_y = ly;
    nw_coop_pad.rdata.r_alg_x = rx;
    nw_coop_pad.rdata.r_alg_y = ry;
    nw_coop_pad.rdata.l_algpad_u = buttons & NW_PAD_UP ? 0xFF : 0;
    nw_coop_pad.rdata.l_algpad_d = buttons & NW_PAD_DOWN ? 0xFF : 0;
    nw_coop_pad.rdata.l_algpad_l = buttons & NW_PAD_LEFT ? 0xFF : 0;
    nw_coop_pad.rdata.l_algpad_r = buttons & NW_PAD_RIGHT ? 0xFF : 0;
    nw_coop_pad.rdata.r_algpad_u = buttons & NW_PAD_TRIANGLE ? 0xFF : 0;
    nw_coop_pad.rdata.r_algpad_d = buttons & NW_PAD_CROSS ? 0xFF : 0;
    nw_coop_pad.rdata.r_algpad_l = buttons & NW_PAD_SQUARE ? 0xFF : 0;
    nw_coop_pad.rdata.r_algpad_r = buttons & NW_PAD_CIRCLE ? 0xFF : 0;
    nw_coop_pad.rdata.l1_alg = buttons & NW_PAD_L1 ? 0xFF : 0;
    nw_coop_pad.rdata.r1_alg = buttons & NW_PAD_R1 ? 0xFF : 0;
    nw_coop_pad.rdata.l2_alg = in != NULL ? in->l2 : 0;
    nw_coop_pad.rdata.r2_alg = in != NULL ? in->r2 : 0;
    nw_coop_pad.ldx = (s32)lx - 0x80;
    nw_coop_pad.ldy = 0x80 - (s32)ly;
    nw_coop_pad.rdx = (s32)rx - 0x80;
    nw_coop_pad.rdy = 0x80 - (s32)ry;
}

void nw_coop_want(bool on)
{
    nw_coop_wanted_on = on;
    if (!on) {
        nw_coop_away = 0;
        nw_coop_blocked = 0;
    }
}

bool nw_coop_wanted(void)
{
    return nw_coop_wanted_on;
}

void nw_coop_set_input(const NwPadInput *in)
{
    nw_coop_have_input = in != NULL;
    if (in != NULL) {
        nw_coop_pad_in = *in;
    }
}

const NwPadInput *nw_coop_input(void)
{
    return nw_coop_have_input ? &nw_coop_pad_in : NULL;
}

bool nw_coop_running(void)
{
    return nw_coop_live;
}

int nw_coop_slot(int slot)
{
    /* Claimed whether or not player 2 exists right now, so the AI never takes
     * the slot and then leaves it mid-level. */
    return nw_coop_wanted_on && slot == NW_COOP_SLOT;
}

void nw_coop_frame(void)
{
    struct creature_s *c = nw_coop_p2();

    if (!nw_coop_wanted_on || !nw_coop_have_input || !nw_coop_level_ok()) {
        if (c->used != 0) {
            RemoveCreature(c);
            nw_log_info(NW_LOG_GAME, "coop: the other player gone (level %d, vehicle %d, pad %d)", (int)Level,
                        (int)VEHICLECONTROL, nw_coop_have_input ? 1 : 0);
        }
        nw_coop_live = false;
        nw_coop_away = 0;
        nw_coop_blocked = NW_COOP_SPAWN_DELAY;
        return;
    }
    if (c->used == 0) {
        if (nw_coop_blocked > 0) {
            nw_coop_blocked--;
            nw_coop_live = false;
            return;
        }
        if (!nw_coop_spawn()) {
            nw_coop_blocked = NW_COOP_SPAWN_DELAY;
            nw_coop_live = false;
            return;
        }
    }
    nw_coop_live = true;
    nw_coop_pad_from(&nw_coop_pad_in);

    c->obj.pos_adjusted = 0;
    c->obj.got_shadow = 0;
    c->obj.old_SCALE = c->obj.SCALE;
    MovePlayer(c, &nw_coop_pad);

    if (c->obj.dead == 1) {
        c->obj.scale = 1.0f - c->obj.die_time / c->obj.die_duration;
    } else {
        c->obj.scale = 1.0f;
    }
    c->obj.SCALE = c->obj.scale * CData[c->obj.character].scale;
    c->obj.RADIUS = c->obj.radius * c->obj.SCALE;

    if (c->obj.dead != 0) {
        /* Its death is its own: player 1's lives and the level's restart are
         * untouched, it stands up again at player 1. */
        c->obj.die_time += 0.02f;
        if (c->obj.die_time >= c->obj.die_duration) {
            nw_coop_place(c);
        }
        nw_coop_away = 0;
        return;
    }

    {
        struct nuvec_s d;
        d.x = c->obj.pos.x - player->obj.pos.x;
        d.z = c->obj.pos.z - player->obj.pos.z;
        if (d.x * d.x + d.z * d.z > NW_COOP_LEASH * NW_COOP_LEASH) {
            if (++nw_coop_away >= NW_COOP_LEASH_FRAMES) {
                nw_coop_place(c);
                nw_coop_away = 0;
                nw_log_debug(NW_LOG_GAME, "coop: the other player leashed back");
            }
        } else {
            nw_coop_away = 0;
        }
    }
}
