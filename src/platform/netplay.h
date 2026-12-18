/* Wi-Fi LAN multiplayer (same network only, no internet). Main thread only.
 *
 * Two modes, because Wrath of Cortex is a single-player game with one Crash:
 *  - Co-op: the host phone runs the game; guests are wireless pads. Each
 *    guest streams its pad input to the host, which merges it into Crash's
 *    pad (buttons OR, sticks averaged when both move). Two players, one
 *    Crash, one screen (the host's).
 *  - Race: every phone runs its own copy. The host picks the level, all
 *    phones load it, and a shared countdown starts everyone together.
 *    Progress and finish times are shared over the LAN.
 *
 * Single player is untouched while this is off: every hook below no-ops
 * unless a host or guest session is active.
 */
#ifndef NUWORLD_PLATFORM_NETPLAY_H
#define NUWORLD_PLATFORM_NETPLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "frontend/presence.h"
#include "shim/shim.h"

#define NW_NETPLAY_PORT 47821
#define NW_NETPLAY_NAME 24
#define NW_NETPLAY_VERSION 16
#define NW_NETPLAY_MAX_PLAYERS 4 /* host + 3 guests */
#define NW_NETPLAY_MAX_HOSTS 8

typedef enum NwNetplayMode {
    NW_NETPLAY_COOP,
    NW_NETPLAY_RACE,
} NwNetplayMode;

typedef enum NwNetplayRole {
    NW_NETPLAY_OFF,
    NW_NETPLAY_HOST,
    NW_NETPLAY_GUEST,
} NwNetplayRole;

typedef enum NwNetplayRace {
    NW_NETPLAY_RACE_IDLE,
    NW_NETPLAY_RACE_LOADING,   /* levels loading, waiting for ready */
    NW_NETPLAY_RACE_COUNTDOWN, /* everyone loaded, counting down */
    NW_NETPLAY_RACE_RUNNING,   /* racing */
    NW_NETPLAY_RACE_DONE,      /* finished, standings shown */
} NwNetplayRace;

typedef struct NwNetplayHost {
    char name[NW_NETPLAY_NAME];
    char addr[16]; /* dotted quad */
    uint16_t port;
    uint32_t id;
    NwNetplayMode mode;
    int players, max;
    int race_level; /* -1 none */
    char version[NW_NETPLAY_VERSION];
    uint64_t seen_ms;
} NwNetplayHost;

typedef struct NwNetplayPlayer {
    char name[NW_NETPLAY_NAME];
    uint32_t id;
    bool is_host;
    bool connected;
    int ping_ms; /* guest: to the host; host: age of the last packet; -1 unknown */
    NwNetplayRace race;
    int level; /* -1 unknown */
    int gems, crystals;
    bool finished;
    uint32_t finish_ms; /* race time when finished */
    uint64_t last_seen_ms;
} NwNetplayPlayer;

void nw_netplay_init(void);
void nw_netplay_shutdown(void);
void nw_netplay_set_name(const char *name);

/* Host a game (opens the LAN socket, announces on the Wi-Fi broadcast). */
void nw_netplay_host(NwNetplayMode mode);
/* Join a host by dotted-quad address (from the scan list or typed in). */
void nw_netplay_join(const char *addr, uint16_t port, NwNetplayMode want);
void nw_netplay_scan(void); /* one discovery broadcast now */
void nw_netplay_leave(void);

/* Every frame, main thread. snap: the newest presence copy (may be invalid). */
void nw_netplay_poll(uint64_t now_ms, const NwPresenceSnap *snap);
/* A level to load (host's own race level, or a guest's on RACE_LOAD); true once. */
bool nw_netplay_take_level_load(int *level);

/* Host only: start a race on `level` (everyone loads it), or end it. */
void nw_netplay_race_start(int level);
void nw_netplay_race_end(void);
bool nw_netplay_race_holding(uint64_t now_ms); /* countdown: pad held neutral */
int nw_netplay_race_countdown_ms(uint64_t now_ms); /* -1 when not counting down */

bool nw_netplay_active(void);
bool nw_netplay_guest_controller(void); /* guest in co-op: local pad stays neutral */
/* Host of a co-op game: its guests are pads. */
bool nw_netplay_coop_host(void);
/* Host co-op: the guests' pads for player 2 (the second Crash), false when no
 * guest is pressing anything fresh. */
bool nw_netplay_pad2(NwPadInput *out);
/* false: the guests' pads are player 2's, so the host's own pad stays its own;
 * true: no player 2 (a vehicle, the hub), so they are merged into player 1. */
void nw_netplay_set_merge(bool merge);
/* The input seam (platform/input.c): host co-op merges the guests' fresh pads,
 * a co-op guest streams its pad and plays nothing locally, and everyone waits
 * out a race countdown. No-op while no session runs. */
void nw_netplay_input(NwPadInput *in);
/* Guest co-op: stream this frame's pad to the host. */
void nw_netplay_send_input(const NwPadInput *in, uint64_t now_ms);
/* Host co-op: merge fresh guest pads into the local one. */
void nw_netplay_merge(NwPadInput *in, uint64_t now_ms);
void nw_netplay_neutral(NwPadInput *in);

NwNetplayRole nw_netplay_role(void);
NwNetplayMode nw_netplay_mode(void);
NwNetplayRace nw_netplay_race(void);
int nw_netplay_hosts(NwNetplayHost *out, int max);
int nw_netplay_players(NwNetplayPlayer *out, int max); /* self first */
const char *nw_netplay_local_ip(void);
const char *nw_netplay_status(void);

/* --- Pure helpers (no sockets, no SDL): packet codec, pad merge, clock math. --- */

#define NW_NETPLAY_MAGIC 0x43574F43u /* "CWOC" */
#define NW_NETPLAY_WIRE_VERSION 1
#define NW_NETPLAY_HEADER 16
#define NW_NETPLAY_MAX_PACKET 512

typedef enum NwNetplayType {
    NW_NETPLAY_DISCOVER = 0x01,
    NW_NETPLAY_ANNOUNCE = 0x02,
    NW_NETPLAY_JOIN_REQ = 0x03,
    NW_NETPLAY_JOIN_ACCEPT = 0x04,
    NW_NETPLAY_JOIN_REJECT = 0x05,
    NW_NETPLAY_INPUT = 0x06,
    NW_NETPLAY_PING = 0x07,
    NW_NETPLAY_PONG = 0x08,
    NW_NETPLAY_RACE_LOAD = 0x09,
    NW_NETPLAY_RACE_READY = 0x0A,
    NW_NETPLAY_RACE_START = 0x0B,
    NW_NETPLAY_RACE_PROGRESS = 0x0C,
    NW_NETPLAY_RACE_END = 0x0D,
    NW_NETPLAY_LEAVE = 0x0E,
    NW_NETPLAY_HEARTBEAT = 0x0F,
} NwNetplayType;

/* Payload sizes, fixed per type. */
#define NW_NETPLAY_DISCOVER_SIZE 41  /* name[24], caps u8, version[16] */
#define NW_NETPLAY_ANNOUNCE_SIZE 50  /* id u32, name[24], mode, players, max, level i16, race u8, version[16] */
#define NW_NETPLAY_JOIN_REQ_SIZE 29  /* id u32, name[24], want u8 */
#define NW_NETPLAY_JOIN_ACCEPT_SIZE 33 /* host u32, guest u32, mode u8, name[24] */
#define NW_NETPLAY_INPUT_SIZE 8      /* buttons u16, lx, ly, rx, ry, l2, r2 */
#define NW_NETPLAY_PING_SIZE 8       /* t0 u64 */
#define NW_NETPLAY_PONG_SIZE 16      /* t0 u64, host_time u64 */
#define NW_NETPLAY_RACE_LOAD_SIZE 14 /* race u32, level i16, host_time u64 */
#define NW_NETPLAY_RACE_READY_SIZE 4 /* race u32 */
#define NW_NETPLAY_RACE_START_SIZE 14 /* race u32, level i16, start_host u64 */
#define NW_NETPLAY_RACE_PROGRESS_SIZE 15 /* race u32, level i16, gems u16, crystals u16, finished u8, elapsed u32 */
#define NW_NETPLAY_RACE_END_SIZE 4   /* race u32 */
#define NW_NETPLAY_HEARTBEAT_SIZE 11 /* mode u8, players u8, race level i16, race u8, race_id u32, \
                                       host level i16 */

bool nw_netplay_packet_encode(uint8_t *out, size_t cap, size_t *len, uint8_t type, uint32_t sender, uint32_t seq,
                              const void *payload, size_t plen);
bool nw_netplay_packet_decode(const uint8_t *buf, size_t len, uint8_t *type, uint32_t *sender, uint32_t *seq,
                              const uint8_t **payload, size_t *plen);
/* Buttons OR, triggers max; a stick axis: the deflected one wins, both deflected average. */
void nw_netplay_merge_pad(const NwPadInput *local, const NwPadInput *remote, NwPadInput *out);
void nw_netplay_neutral_pad(NwPadInput *out);
/* host_clock - guest_clock estimate from one ping/pong exchange. */
int64_t nw_netplay_offset_sample(uint64_t host_time, uint64_t sent_at, uint64_t now_ms);
bool nw_netplay_seq_newer(uint32_t a, uint32_t b);
void nw_netplay_sanitize_name(char *out, size_t cap, const char *in);

#endif
