/* The other player: a second Crash in this phone's copy of the level.
 *
 * The retail game drives one Crash: Character[0], moved by MovePlayer with
 * Pad[0]. That one is always the pad under this phone's thumbs - the local
 * player - and the game's camera stays on it. This adds a second one in a free
 * creature slot, moved by the same MovePlayer with a pad the port fills from
 * the LAN, so the game's own movement, jumping, spinning, collisions and
 * animations all apply to it too. Both players are leashed together, and the
 * remote one is warped back when it falls too far behind or is knocked out,
 * like Tails, since nothing here can pan the camera.
 *
 * Off while nobody else is connected: single player is the retail game.
 */
#ifndef NUWORLD_GAMEPLAY_COOP_H
#define NUWORLD_GAMEPLAY_COOP_H

#include <stdbool.h>

#include "shim/shim.h"

/* The creature slot player 2 lives in (0 is the game's player). */
#define NW_COOP_SLOT 8

/* The port asks for the other player's Crash (a Wi-Fi LAN co-op session). */
void nw_coop_want(bool on);
bool nw_coop_wanted(void);
/* The pad the other player's Crash is moved by this frame; NULL while nobody plays. */
const NwPadInput *nw_coop_input(void);
/* Set by the input poll: the other player's pad for this frame (NULL: no pad). */
void nw_coop_set_input(const NwPadInput *in);
/* True when the other player's Crash exists in the level right now. */
bool nw_coop_running(void);

/* --- Called by the game code (port/patches/90-coop) --- */
/* That Character[] slot is player 2's: no AI, no slot reuse, no removal. */
int nw_coop_slot(int slot);
/* Once per frame, after player 1 has moved. */
void nw_coop_frame(void);

#endif
