/* Player 2: a second Crash on the same screen (Wi-Fi LAN co-op).
 *
 * The retail game drives one Crash: Character[0], moved by MovePlayer with
 * Pad[0]. This gives the port a second one in a free creature slot, moved by
 * the same MovePlayer with a pad the port fills, so the game's own movement,
 * jumping, spinning, collisions and animations all apply to it. The camera
 * stays the game's (it follows player 1): player 2 is leashed, and warped
 * back to player 1 when it falls too far behind or dies, like Tails.
 *
 * Off while no second pad is connected: single player is the retail game.
 */
#ifndef NUWORLD_GAMEPLAY_COOP_H
#define NUWORLD_GAMEPLAY_COOP_H

#include <stdbool.h>

#include "shim/shim.h"

/* The creature slot player 2 lives in (0 is the game's player). */
#define NW_COOP_SLOT 8

/* The port asks for a second Crash (a Wi-Fi LAN guest is a pad, or a setting). */
void nw_coop_want(bool on);
bool nw_coop_wanted(void);
/* The pad player 2's Crash is moved by this frame; NULL while nobody plays. */
const NwPadInput *nw_coop_input(void);
/* Set by the input poll: player 2's pad for this frame (NULL: no pad). */
void nw_coop_set_input(const NwPadInput *in);
/* True when the second Crash exists in the level right now. */
bool nw_coop_running(void);

/* --- Called by the game code (port/patches/90-coop) --- */
/* That Character[] slot is player 2's: no AI, no slot reuse, no removal. */
int nw_coop_slot(int slot);
/* Once per frame, after player 1 has moved. */
void nw_coop_frame(void);

#endif
