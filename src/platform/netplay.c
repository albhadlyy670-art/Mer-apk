/* Wi-Fi LAN multiplayer state machine. Main thread only: every call comes from
 * the game's frame loop, the input poll or the F1 panel, so no locks. */
#include "platform/netplay.h"

#include <string.h>

#include <SDL3/SDL.h>

#ifndef _WIN32
#include <unistd.h>
#endif

#include "app.h"
#include "platform/buildid.h"
#include "platform/lan.h"
#include "platform/log.h"

#define NW_NETPLAY_ANNOUNCE_MS 1000
#define NW_NETPLAY_DISCOVER_MS 1000
#define NW_NETPLAY_PING_MS 1000
#define NW_NETPLAY_PROGRESS_MS 1000
#define NW_NETPLAY_JOIN_REQ_MS 500
#define NW_NETPLAY_TIMEOUT_MS 4000 /* no packet from a peer for this long: gone */
#define NW_NETPLAY_INPUT_FRESH_MS 250
#define NW_NETPLAY_HOST_SEEN_MS 5000
#define NW_NETPLAY_SCAN_IDLE_MS 60000 /* no lobby asking for a scan: close the socket */
#define NW_NETPLAY_READY_TIMEOUT_MS 20000
#define NW_NETPLAY_COUNTDOWN_MS 3000
#define NW_NETPLAY_HUB 0x25 /* port/level.h NW_LEVEL_HUB: finishing a level returns here */

static void nw_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void nw_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)(v >> 24);
}

static void nw_put_u64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        p[i] = (uint8_t)((v >> (8 * i)) & 0xFF);
    }
}

static uint16_t nw_get_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (uint16_t)(p[1] << 8));
}

static uint32_t nw_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t nw_get_u64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) {
        v = (v << 8) | p[i];
    }
    return v;
}

typedef struct NwNetplayGuest {
    uint32_t id;
    char name[NW_NETPLAY_NAME];
    char addr[16];
    uint16_t port;
    NwPadInput pad;
    uint32_t seq;
    bool has_pad;
    uint64_t pad_ms; /* when its pad last arrived (heartbeats do not count) */
    uint64_t last_ms;
    int level, gems, crystals;
    bool finished;
    uint32_t finish_ms;
    bool ready;
} NwNetplayGuest;

static struct {
    NwLanSocket sock;
    bool open;
    NwNetplayRole role;
    NwNetplayMode mode;
    char name[NW_NETPLAY_NAME];
    uint32_t id;
    uint32_t seq;
    uint64_t now;
    NwPresenceSnap snap;
    NwNetplayGuest guests[NW_NETPLAY_MAX_PLAYERS - 1];
    int ng;
    char host_addr[16];
    uint16_t host_port;
    uint32_t host_id;
    char host_name[NW_NETPLAY_NAME];
    bool joining;
    uint64_t last_host_ms, last_scan_ms, last_announce_ms, last_ping_ms, last_progress_ms, last_join_req_ms,
        last_ip_ms, last_scan_request_ms, last_open_try_ms;
    bool tried_socket;
    bool merge_guests; /* host co-op without a player 2: guests drive player 1 */
    NwPadInput host_pad; /* guest: the host's pad, for the host's Crash in this copy */
    bool host_pad_seen;
    uint64_t host_pad_ms;
    int64_t offset;
    bool have_offset;
    uint64_t ping_sent;
    int ping_ms;
    NwNetplayHost hosts[NW_NETPLAY_MAX_HOSTS];
    int nhosts;
    NwNetplayRace race;
    uint32_t race_id;
    int race_level;
    uint64_t race_start_host;
    bool race_start_set;
    int pending_load;
    int coop_level_sent; /* host: the level this phone told its guests to load */
    bool coop_level_dirty; /* a guest joined: send the level again */

    bool has_pending_load, load_taken, ready_sent, in_race_level, self_finished;
    uint32_t self_finish_ms;
    uint64_t race_loading_since;
    int host_level; /* guest: the level the host is in, from its heartbeat */
    char local_ip[16];
    char status[96];
} nw_np;

static void nw_netplay_close_socket(void)
{
    if (nw_np.open) {
        nw_lan_close(&nw_np.sock);
        nw_np.open = false;
    }
    nw_np.nhosts = 0;
    nw_np.tried_socket = false; /* a new session may open at once */
}

static uint64_t nw_netplay_host_time(uint64_t now_ms)
{
    if (nw_np.role == NW_NETPLAY_GUEST && nw_np.have_offset) {
        return (uint64_t)((int64_t)now_ms + nw_np.offset);
    }
    return now_ms;
}

static bool nw_netplay_send(uint8_t type, const char *addr, uint16_t port, const void *payload, size_t plen)
{
    uint8_t buf[NW_NETPLAY_MAX_PACKET];
    size_t len = 0;
    if (!nw_np.open || !nw_netplay_packet_encode(buf, sizeof(buf), &len, type, nw_np.id, ++nw_np.seq, payload, plen)) {
        return false;
    }
    return nw_lan_send(&nw_np.sock, addr, port, buf, len);
}

static bool nw_netplay_send_host(uint8_t type, const void *payload, size_t plen)
{
    return nw_netplay_send(type, nw_np.host_addr, nw_np.host_port, payload, plen);
}

static bool nw_netplay_send_guest(int i, uint8_t type, const void *payload, size_t plen)
{
    return nw_netplay_send(type, nw_np.guests[i].addr, nw_np.guests[i].port, payload, plen);
}

static void nw_netplay_broadcast(uint8_t type, const void *payload, size_t plen)
{
    nw_netplay_send(type, NULL, NW_NETPLAY_PORT, payload, plen);
}

static void nw_netplay_put_name(uint8_t *p, const char *name)
{
    memset(p, 0, NW_NETPLAY_NAME);
    nw_netplay_sanitize_name((char *)p, NW_NETPLAY_NAME, name);
}

static void nw_netplay_put_version(uint8_t *p)
{
    memset(p, 0, NW_NETPLAY_VERSION);
    SDL_strlcpy((char *)p, nw_build_version, NW_NETPLAY_VERSION);
}

static void nw_netplay_send_announce(const char *addr, uint16_t port)
{
    uint8_t p[NW_NETPLAY_ANNOUNCE_SIZE];
    nw_put_u32(p, nw_np.id);
    nw_netplay_put_name(p + 4, nw_np.name);
    p[28] = (uint8_t)nw_np.mode;
    p[29] = (uint8_t)(nw_np.ng + 1);
    p[30] = NW_NETPLAY_MAX_PLAYERS;
    nw_put_u16(p + 31, (uint16_t)nw_np.race_level);
    p[33] = (uint8_t)nw_np.race;
    nw_netplay_put_version(p + 34);
    if (addr) {
        nw_netplay_send(NW_NETPLAY_ANNOUNCE, addr, port, p, sizeof(p));
    } else {
        nw_netplay_broadcast(NW_NETPLAY_ANNOUNCE, p, sizeof(p));
    }
}

static void nw_netplay_send_discover(void)
{
    uint8_t p[NW_NETPLAY_DISCOVER_SIZE];
    nw_netplay_put_name(p, nw_np.name);
    p[24] = 3; /* co-op + race */
    nw_netplay_put_version(p + 25);
    nw_netplay_broadcast(NW_NETPLAY_DISCOVER, p, sizeof(p));
}

static void nw_netplay_send_join_req(void)
{
    uint8_t p[NW_NETPLAY_JOIN_REQ_SIZE];
    nw_put_u32(p, nw_np.id);
    nw_netplay_put_name(p + 4, nw_np.name);
    p[28] = (uint8_t)nw_np.mode;
    nw_netplay_send_host(NW_NETPLAY_JOIN_REQ, p, sizeof(p));
}

static void nw_netplay_send_heartbeat(void)
{
    uint8_t p[NW_NETPLAY_HEARTBEAT_SIZE];
    p[0] = (uint8_t)nw_np.mode;
    p[1] = (uint8_t)(nw_np.ng + 1);
    nw_put_u16(p + 2, (uint16_t)nw_np.race_level);
    p[4] = (uint8_t)nw_np.race;
    nw_put_u32(p + 5, nw_np.race_id);
    nw_put_u16(p + 9, (uint16_t)(nw_np.snap.valid ? nw_np.snap.level : -1));
    nw_netplay_broadcast(NW_NETPLAY_HEARTBEAT, p, sizeof(p));
}

static void nw_netplay_send_progress(bool immediate)
{
    if (nw_np.role != NW_NETPLAY_GUEST || nw_np.joining) {
        return;
    }
    if (!immediate && nw_np.now - nw_np.last_progress_ms < NW_NETPLAY_PROGRESS_MS) {
        return;
    }
    nw_np.last_progress_ms = nw_np.now;
    uint8_t p[NW_NETPLAY_RACE_PROGRESS_SIZE];
    nw_put_u32(p, nw_np.race_id);
    int level = nw_np.snap.valid ? nw_np.snap.level : -1;
    nw_put_u16(p + 4, (uint16_t)level);
    nw_put_u16(p + 6, (uint16_t)(nw_np.snap.valid ? nw_np.snap.gems : 0));
    nw_put_u16(p + 8, (uint16_t)(nw_np.snap.valid ? nw_np.snap.crystals : 0));
    p[10] = nw_np.self_finished ? 1 : 0;
    uint32_t elapsed = 0;
    if (nw_np.self_finished) {
        elapsed = nw_np.self_finish_ms;
    } else if (nw_np.race_start_set) {
        uint64_t t = nw_netplay_host_time(nw_np.now);
        elapsed = t > nw_np.race_start_host ? (uint32_t)(t - nw_np.race_start_host) : 0;
    }
    nw_put_u32(p + 11, elapsed);
    nw_netplay_send_host(NW_NETPLAY_RACE_PROGRESS, p, sizeof(p));
}

static int nw_netplay_guest_index(uint32_t id)
{
    for (int i = 0; i < nw_np.ng; i++) {
        if (nw_np.guests[i].id == id) {
            return i;
        }
    }
    return -1;
}

static void nw_netplay_drop_guest(int i)
{
    nw_log_info(NW_LOG_NET, "multiplayer: %s left", nw_np.guests[i].name);
    for (int j = i; j + 1 < nw_np.ng; j++) {
        nw_np.guests[j] = nw_np.guests[j + 1];
    }
    nw_np.ng--;
}

static void nw_netplay_go_off(const char *status)
{
    nw_np.role = NW_NETPLAY_OFF;
    nw_np.joining = false;
    nw_np.ng = 0;
    nw_np.race = NW_NETPLAY_RACE_IDLE;
    nw_np.race_level = -1;
    nw_np.race_start_set = false;
    nw_np.has_pending_load = false;
    nw_np.self_finished = false;
    nw_np.coop_level_sent = -1;
    nw_np.coop_level_dirty = false;
    nw_np.host_pad_seen = false;
    SDL_strlcpy(nw_np.status, status, sizeof(nw_np.status));
}

static void nw_netplay_on_announce(const uint8_t *p, size_t plen, const char *addr, uint16_t port, uint64_t now)
{
    if (plen != NW_NETPLAY_ANNOUNCE_SIZE) {
        return;
    }
    uint32_t id = nw_get_u32(p);
    if (id == nw_np.id) {
        return; /* our own broadcast */
    }
    if (nw_np.role == NW_NETPLAY_GUEST && id == nw_np.host_id) {
        nw_np.last_host_ms = now;
        return;
    }
    if (nw_np.role != NW_NETPLAY_OFF) {
        return;
    }
    int slot = -1;
    for (int i = 0; i < nw_np.nhosts; i++) {
        if (nw_np.hosts[i].id == id) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        if (nw_np.nhosts >= NW_NETPLAY_MAX_HOSTS) {
            return;
        }
        slot = nw_np.nhosts++;
        memset(&nw_np.hosts[slot], 0, sizeof(nw_np.hosts[slot]));
        nw_np.hosts[slot].id = id;
    }
    NwNetplayHost *h = &nw_np.hosts[slot];
    nw_netplay_sanitize_name(h->name, sizeof(h->name), (const char *)p + 4);
    SDL_strlcpy(h->addr, addr, sizeof(h->addr));
    h->port = port;
    h->mode = p[28] ? NW_NETPLAY_RACE : NW_NETPLAY_COOP;
    h->players = p[29];
    h->max = p[30];
    h->race_level = (int16_t)nw_get_u16(p + 31);
    memcpy(h->version, p + 34, NW_NETPLAY_VERSION);
    h->version[NW_NETPLAY_VERSION - 1] = '\0';
    h->seen_ms = now;
}

static void nw_netplay_on_join_req(const uint8_t *p, size_t plen, const char *addr, uint16_t port, uint64_t now)
{
    if (plen != NW_NETPLAY_JOIN_REQ_SIZE || nw_np.role != NW_NETPLAY_HOST) {
        return;
    }
    uint32_t id = nw_get_u32(p);
    if (id == nw_np.id) {
        return;
    }
    uint8_t want = p[28];
    int i = nw_netplay_guest_index(id);
    if (i < 0 && nw_np.ng >= NW_NETPLAY_MAX_PLAYERS - 1) {
        uint8_t reason = 1; /* full */
        nw_netplay_send(NW_NETPLAY_JOIN_REJECT, addr, port, &reason, 1);
        return;
    }
    if (want != (uint8_t)nw_np.mode) {
        uint8_t reason = 2; /* mode mismatch */
        nw_netplay_send(NW_NETPLAY_JOIN_REJECT, addr, port, &reason, 1);
        return;
    }
    if (i < 0) {
        i = nw_np.ng++;
        memset(&nw_np.guests[i], 0, sizeof(nw_np.guests[i]));
        nw_np.guests[i].id = id;
        nw_np.guests[i].level = -1;
        nw_log_info(NW_LOG_NET, "multiplayer: %s joined (%s)", (const char *)p + 4,
                    nw_np.mode == NW_NETPLAY_COOP ? "co-op" : "race");
        if (nw_np.mode == NW_NETPLAY_COOP) {
            nw_np.coop_level_dirty = true; /* they load this phone's level */
        }
    }
    NwNetplayGuest *g = &nw_np.guests[i];
    nw_netplay_sanitize_name(g->name, sizeof(g->name), (const char *)p + 4);
    SDL_strlcpy(g->addr, addr, sizeof(g->addr));
    g->port = port;
    g->last_ms = now;
    uint8_t accept[NW_NETPLAY_JOIN_ACCEPT_SIZE];
    nw_put_u32(accept, nw_np.id);
    nw_put_u32(accept + 4, id);
    accept[8] = (uint8_t)nw_np.mode;
    nw_netplay_put_name(accept + 9, nw_np.name);
    nw_netplay_send(NW_NETPLAY_JOIN_ACCEPT, addr, port, accept, sizeof(accept));
}

static void nw_netplay_on_packet(uint8_t type, uint32_t sender, uint32_t seq, const uint8_t *p, size_t plen,
                                 const char *addr, uint16_t port, uint64_t now)
{
    switch (type) {
    case NW_NETPLAY_DISCOVER:
        if (nw_np.role == NW_NETPLAY_HOST && plen == NW_NETPLAY_DISCOVER_SIZE && sender != nw_np.id) {
            nw_netplay_send_announce(addr, port);
        }
        break;
    case NW_NETPLAY_ANNOUNCE:
        nw_netplay_on_announce(p, plen, addr, port, now);
        break;
    case NW_NETPLAY_JOIN_REQ:
        nw_netplay_on_join_req(p, plen, addr, port, now);
        break;
    case NW_NETPLAY_JOIN_ACCEPT:
        if (nw_np.role == NW_NETPLAY_GUEST && nw_np.joining && plen == NW_NETPLAY_JOIN_ACCEPT_SIZE &&
            nw_get_u32(p + 4) == nw_np.id) {
            nw_np.host_id = nw_get_u32(p);
            nw_np.joining = false;
            nw_np.last_host_ms = now;
            nw_netplay_sanitize_name(nw_np.host_name, sizeof(nw_np.host_name), (const char *)p + 9);
            SDL_snprintf(nw_np.status, sizeof(nw_np.status), "connected to %s", nw_np.host_name);
            nw_log_info(NW_LOG_NET, "multiplayer: connected to %s", nw_np.host_name);
        }
        break;
    case NW_NETPLAY_JOIN_REJECT:
        if (nw_np.role == NW_NETPLAY_GUEST && nw_np.joining && plen == 1) {
            nw_netplay_go_off(p[0] == 1 ? "host is full" : "host runs the other mode");
            nw_log_warn(NW_LOG_NET, "multiplayer: join rejected (%d)", p[0]);
        }
        break;
    case NW_NETPLAY_INPUT:
        if (nw_np.role == NW_NETPLAY_GUEST && !nw_np.joining && sender == nw_np.host_id &&
            plen == NW_NETPLAY_INPUT_SIZE) {
            NwPadInput *pad = &nw_np.host_pad;
            pad->buttons = nw_get_u16(p);
            pad->lx = p[2];
            pad->ly = p[3];
            pad->rx = p[4];
            pad->ry = p[5];
            pad->l2 = p[6];
            pad->r2 = p[7];
            nw_np.host_pad_seen = true;
            nw_np.host_pad_ms = now;
        } else if (nw_np.role == NW_NETPLAY_HOST && plen == NW_NETPLAY_INPUT_SIZE) {
            int i = nw_netplay_guest_index(sender);
            if (i >= 0 && (!nw_np.guests[i].has_pad || nw_netplay_seq_newer(seq, nw_np.guests[i].seq))) {
                NwPadInput *pad = &nw_np.guests[i].pad;
                pad->buttons = nw_get_u16(p);
                pad->lx = p[2];
                pad->ly = p[3];
                pad->rx = p[4];
                pad->ry = p[5];
                pad->l2 = p[6];
                pad->r2 = p[7];
                nw_np.guests[i].seq = seq;
                nw_np.guests[i].has_pad = true;
                nw_np.guests[i].pad_ms = now;
                nw_np.guests[i].last_ms = now;
            }
        }
        break;
    case NW_NETPLAY_PING:
        if (nw_np.role == NW_NETPLAY_HOST && plen == NW_NETPLAY_PING_SIZE) {
            uint8_t pong[NW_NETPLAY_PONG_SIZE];
            memcpy(pong, p, 8);
            nw_put_u64(pong + 8, now);
            int i = nw_netplay_guest_index(sender);
            if (i >= 0) {
                nw_np.guests[i].last_ms = now;
                nw_netplay_send_guest(i, NW_NETPLAY_PONG, pong, sizeof(pong));
            }
        }
        break;
    case NW_NETPLAY_PONG:
        if (nw_np.role == NW_NETPLAY_GUEST && plen == NW_NETPLAY_PONG_SIZE && nw_get_u64(p) == nw_np.ping_sent) {
            int64_t sample = nw_netplay_offset_sample(nw_get_u64(p + 8), nw_np.ping_sent, now);
            nw_np.offset = nw_np.have_offset ? (nw_np.offset * 3 + sample) / 4 : sample;
            nw_np.have_offset = true;
            nw_np.ping_ms = (int)(now - nw_np.ping_sent);
            nw_np.last_host_ms = now;
        }
        break;
    case NW_NETPLAY_RACE_LOAD:
        if (nw_np.role == NW_NETPLAY_GUEST && plen == NW_NETPLAY_RACE_LOAD_SIZE) {
            uint32_t race = nw_get_u32(p);
            if (nw_np.race != NW_NETPLAY_RACE_LOADING || race != nw_np.race_id) {
                nw_np.race = NW_NETPLAY_RACE_LOADING;
                nw_np.race_id = race;
                nw_np.race_level = (int16_t)nw_get_u16(p + 4);
                nw_np.pending_load = nw_np.race_level;
                nw_np.has_pending_load = true;
                nw_np.load_taken = false;
                nw_np.ready_sent = false;
                nw_np.in_race_level = false;
                nw_np.self_finished = false;
                nw_np.race_start_set = false;
                nw_np.race_loading_since = now;
                SDL_snprintf(nw_np.status, sizeof(nw_np.status), "loading race level");
            }
        }
        break;
    case NW_NETPLAY_RACE_READY:
        if (nw_np.role == NW_NETPLAY_HOST && plen == NW_NETPLAY_RACE_READY_SIZE && nw_get_u32(p) == nw_np.race_id) {
            int i = nw_netplay_guest_index(sender);
            if (i >= 0) {
                nw_np.guests[i].ready = true;
                nw_np.guests[i].last_ms = now;
            }
        }
        break;
    case NW_NETPLAY_RACE_START:
        if (nw_np.role == NW_NETPLAY_GUEST && plen == NW_NETPLAY_RACE_START_SIZE && nw_get_u32(p) == nw_np.race_id) {
            nw_np.race_start_host = nw_get_u64(p + 6);
            nw_np.race_start_set = true;
            nw_np.race = NW_NETPLAY_RACE_COUNTDOWN;
            SDL_snprintf(nw_np.status, sizeof(nw_np.status), "race starting");
        }
        break;
    case NW_NETPLAY_RACE_PROGRESS:
        if (nw_np.role == NW_NETPLAY_HOST && plen == NW_NETPLAY_RACE_PROGRESS_SIZE && nw_get_u32(p) == nw_np.race_id) {
            int i = nw_netplay_guest_index(sender);
            if (i >= 0) {
                NwNetplayGuest *g = &nw_np.guests[i];
                g->level = (int16_t)nw_get_u16(p + 4);
                g->gems = nw_get_u16(p + 6);
                g->crystals = nw_get_u16(p + 8);
                g->finished = p[10] != 0;
                g->finish_ms = nw_get_u32(p + 11);
                g->last_ms = now;
            }
        }
        break;
    case NW_NETPLAY_RACE_END:
        if (nw_np.role == NW_NETPLAY_GUEST && plen == NW_NETPLAY_RACE_END_SIZE && nw_get_u32(p) == nw_np.race_id) {
            nw_np.race = NW_NETPLAY_RACE_IDLE;
            nw_np.race_level = -1;
            nw_np.race_start_set = false;
            SDL_snprintf(nw_np.status, sizeof(nw_np.status), "race ended");
        }
        break;
    case NW_NETPLAY_COOP_LEVEL:
        if (nw_np.role == NW_NETPLAY_GUEST && !nw_np.joining && plen == NW_NETPLAY_COOP_LEVEL_SIZE &&
            nw_np.mode == NW_NETPLAY_COOP) {
            int level = (int16_t)nw_get_u16(p);
            if (level >= 0) {
                nw_np.pending_load = level;
                nw_np.has_pending_load = true;
            }
        }
        break;
    case NW_NETPLAY_LEAVE:
        if (nw_np.role == NW_NETPLAY_HOST) {
            int i = nw_netplay_guest_index(sender);
            if (i >= 0) {
                nw_netplay_drop_guest(i);
            }
        } else if (nw_np.role == NW_NETPLAY_GUEST && sender == nw_np.host_id) {
            nw_netplay_go_off("host left");
        }
        break;
    case NW_NETPLAY_HEARTBEAT:
        if (nw_np.role == NW_NETPLAY_GUEST && sender == nw_np.host_id && plen == NW_NETPLAY_HEARTBEAT_SIZE) {
            nw_np.last_host_ms = now;
            nw_np.host_level = (int16_t)nw_get_u16(p + 9);
        }
        break;
    default:
        break;
    }
}

static void nw_netplay_drain(uint64_t now)
{
    for (int n = 0; n < 64; n++) {
        uint8_t buf[NW_NETPLAY_MAX_PACKET];
        char addr[16] = { 0 };
        uint16_t port = 0;
        int got = nw_lan_recv(&nw_np.sock, buf, sizeof(buf), addr, sizeof(addr), &port);
        if (got < 0) {
            return;
        }
        uint8_t type;
        uint32_t sender, seq;
        const uint8_t *payload;
        size_t plen;
        if (nw_netplay_packet_decode(buf, (size_t)got, &type, &sender, &seq, &payload, &plen)) {
            nw_netplay_on_packet(type, sender, seq, payload, plen, addr, port, now);
        }
    }
}

static bool nw_netplay_self_loaded(void)
{
    return nw_np.snap.valid && nw_np.snap.level == nw_np.race_level && !nw_np.snap.loading;
}

static void nw_netplay_race_tick(uint64_t now)
{
    if (nw_np.race == NW_NETPLAY_RACE_IDLE || nw_np.race == NW_NETPLAY_RACE_DONE) {
        return;
    }
    uint64_t host_time = nw_netplay_host_time(now);
    /* Guest: tell the host we loaded. */
    if (nw_np.role == NW_NETPLAY_GUEST && nw_np.race == NW_NETPLAY_RACE_LOADING && nw_np.load_taken &&
        !nw_np.ready_sent && nw_netplay_self_loaded()) {
        uint8_t p[NW_NETPLAY_RACE_READY_SIZE];
        nw_put_u32(p, nw_np.race_id);
        nw_netplay_send_host(NW_NETPLAY_RACE_READY, p, sizeof(p));
        nw_np.ready_sent = true;
    }
    /* Host: everyone loaded (or timed out) -> start the countdown. */
    if (nw_np.role == NW_NETPLAY_HOST && nw_np.race == NW_NETPLAY_RACE_LOADING) {
        bool all = nw_netplay_self_loaded();
        for (int i = 0; i < nw_np.ng && all; i++) {
            all = nw_np.guests[i].ready;
        }
        bool timed_out = now - nw_np.race_loading_since > NW_NETPLAY_READY_TIMEOUT_MS;
        if (all || timed_out) {
            uint8_t p[NW_NETPLAY_RACE_START_SIZE];
            nw_put_u32(p, nw_np.race_id);
            nw_put_u16(p + 4, (uint16_t)nw_np.race_level);
            nw_np.race_start_host = now + NW_NETPLAY_COUNTDOWN_MS;
            nw_np.race_start_set = true;
            nw_put_u64(p + 6, nw_np.race_start_host);
            nw_netplay_broadcast(NW_NETPLAY_RACE_START, p, sizeof(p));
            nw_np.race = NW_NETPLAY_RACE_COUNTDOWN;
            SDL_snprintf(nw_np.status, sizeof(nw_np.status), "race starting");
            nw_log_info(NW_LOG_NET, "multiplayer: race %u starting", nw_np.race_id);
        }
    }
    if (nw_np.race == NW_NETPLAY_RACE_COUNTDOWN && nw_np.race_start_set && host_time >= nw_np.race_start_host) {
        nw_np.race = NW_NETPLAY_RACE_RUNNING;
        SDL_snprintf(nw_np.status, sizeof(nw_np.status), "racing");
    }
    /* Finish: back in the hub after racing the level. */
    if (nw_np.race == NW_NETPLAY_RACE_RUNNING && nw_np.snap.valid && !nw_np.self_finished) {
        if (nw_np.snap.level == nw_np.race_level) {
            nw_np.in_race_level = true;
        } else if (nw_np.in_race_level && nw_np.snap.level == NW_NETPLAY_HUB) {
            nw_np.self_finished = true;
            nw_np.self_finish_ms = nw_np.race_start_set && host_time > nw_np.race_start_host
                                       ? (uint32_t)(host_time - nw_np.race_start_host)
                                       : 0;
            nw_log_info(NW_LOG_NET, "multiplayer: finished in %u ms", nw_np.self_finish_ms);
            nw_netplay_send_progress(true);
        }
    }
    if (nw_np.race == NW_NETPLAY_RACE_RUNNING || nw_np.race == NW_NETPLAY_RACE_COUNTDOWN) {
        nw_netplay_send_progress(false);
    }
    /* Host: everyone finished -> done. */
    if (nw_np.role == NW_NETPLAY_HOST && nw_np.race == NW_NETPLAY_RACE_RUNNING && nw_np.self_finished) {
        bool all = true;
        for (int i = 0; i < nw_np.ng; i++) {
            all = all && nw_np.guests[i].finished;
        }
        if (all) {
            nw_np.race = NW_NETPLAY_RACE_DONE;
            SDL_snprintf(nw_np.status, sizeof(nw_np.status), "race finished");
        }
    }
}

void nw_netplay_init(void)
{
    memset(&nw_np, 0, sizeof(nw_np));
    nw_np.sock.fd = NW_LAN_INVALID;
    nw_np.role = NW_NETPLAY_OFF;
    nw_np.race = NW_NETPLAY_RACE_IDLE;
    nw_np.race_level = -1;
    nw_np.host_level = -1;
    nw_np.ping_ms = -1;
    nw_np.merge_guests = true; /* until the game says a player 2 exists */
    nw_netplay_sanitize_name(nw_np.name, sizeof(nw_np.name), "Player");
    SDL_strlcpy(nw_np.status, "not connected", sizeof(nw_np.status));
}

void nw_netplay_shutdown(void)
{
    if (nw_np.open) {
        if (nw_np.role == NW_NETPLAY_HOST) {
            uint8_t reason = 0;
            nw_netplay_broadcast(NW_NETPLAY_LEAVE, &reason, 1);
        } else if (nw_np.role == NW_NETPLAY_GUEST) {
            uint8_t reason = 0;
            nw_netplay_send_host(NW_NETPLAY_LEAVE, &reason, 1);
        }
        nw_netplay_close_socket();
    }
    nw_netplay_go_off("not connected");
}

/* No name typed in the settings: the phone's or computer's own name, worked out once. */
static const char *nw_netplay_default_name(void)
{
    static char name[NW_NETPLAY_NAME];
    if (!name[0]) {
        char host[64] = { 0 };
#ifdef _WIN32
        DWORD size = (DWORD)sizeof(host);
        if (!GetComputerNameA(host, &size)) {
            host[0] = '\0';
        }
#else
        if (gethostname(host, sizeof(host)) != 0) {
            host[0] = '\0';
        }
#endif
        nw_netplay_sanitize_name(name, sizeof(name), host[0] ? host : "Player");
    }
    return name;
}

void nw_netplay_set_name(const char *name)
{
    if (!name || !name[0]) {
        name = nw_netplay_default_name();
    }
    nw_netplay_sanitize_name(nw_np.name, sizeof(nw_np.name), name);
}

static bool nw_netplay_ensure_socket(void)
{
    if (nw_np.open) {
        return true;
    }
    /* The lobby asks every frame: try again twice a second, not sixty times. */
    uint64_t now = SDL_GetTicks();
    if (nw_np.tried_socket && now - nw_np.last_open_try_ms < 2000) {
        return false;
    }
    nw_np.tried_socket = true;
    nw_np.last_open_try_ms = now;
    if (!nw_lan_open(&nw_np.sock, NW_NETPLAY_PORT)) {
        SDL_strlcpy(nw_np.status, "could not open the LAN socket", sizeof(nw_np.status));
        nw_log_warn(NW_LOG_NET, "multiplayer: %s", SDL_GetError());
        return false;
    }
    nw_np.open = true;
    return true;
}

void nw_netplay_host(NwNetplayMode mode)
{
    nw_netplay_leave();
    if (!nw_netplay_ensure_socket()) {
        return;
    }
    nw_np.role = NW_NETPLAY_HOST;
    nw_np.mode = mode;
    nw_np.ng = 0;
    nw_np.race = NW_NETPLAY_RACE_IDLE;
    nw_np.race_level = -1;
    nw_np.race_start_set = false;
    nw_np.has_pending_load = false;
    nw_np.self_finished = false;
    nw_np.last_announce_ms = 0;
    SDL_snprintf(nw_np.status, sizeof(nw_np.status), "hosting %s", mode == NW_NETPLAY_COOP ? "co-op" : "race");
    nw_log_info(NW_LOG_NET, "multiplayer: hosting %s", mode == NW_NETPLAY_COOP ? "co-op" : "race");
}

void nw_netplay_join(const char *addr, uint16_t port, NwNetplayMode want)
{
    char clean[16];
    if (!addr || !nw_lan_parse_addr(addr, clean, sizeof(clean))) {
        SDL_strlcpy(nw_np.status, "bad host address", sizeof(nw_np.status));
        return;
    }
    nw_netplay_leave();
    if (!nw_netplay_ensure_socket()) {
        return;
    }
    nw_np.role = NW_NETPLAY_GUEST;
    nw_np.mode = want;
    nw_np.joining = true;
    nw_np.have_offset = false;
    nw_np.ping_ms = -1;
    nw_np.race = NW_NETPLAY_RACE_IDLE;
    nw_np.race_level = -1;
    nw_np.race_start_set = false;
    nw_np.has_pending_load = false;
    nw_np.self_finished = false;
    SDL_strlcpy(nw_np.host_addr, clean, sizeof(nw_np.host_addr));
    nw_np.host_port = port ? port : NW_NETPLAY_PORT;
    nw_np.host_id = 0;
    nw_np.last_host_ms = nw_np.now;
    nw_np.last_join_req_ms = 0;
    SDL_snprintf(nw_np.status, sizeof(nw_np.status), "joining %s", clean);
    nw_log_info(NW_LOG_NET, "multiplayer: joining %s", clean);
}

void nw_netplay_scan(void)
{
    if (!nw_netplay_ensure_socket()) {
        return;
    }
    nw_np.last_scan_request_ms = SDL_GetTicks();
    nw_np.last_scan_ms = 0; /* poll sends at once */
}

void nw_netplay_leave(void)
{
    if (nw_np.open) {
        if (nw_np.role == NW_NETPLAY_HOST) {
            uint8_t reason = 0;
            nw_netplay_broadcast(NW_NETPLAY_LEAVE, &reason, 1);
        } else if (nw_np.role == NW_NETPLAY_GUEST && !nw_np.joining) {
            uint8_t reason = 0;
            nw_netplay_send_host(NW_NETPLAY_LEAVE, &reason, 1);
        }
        nw_netplay_close_socket();
    }
    nw_netplay_go_off("not connected");
}

void nw_netplay_poll(uint64_t now_ms, const NwPresenceSnap *snap)
{
    nw_np.now = now_ms;
    if (snap) {
        nw_np.snap = *snap;
    }
    if (!nw_np.id) {
        nw_np.id = (uint32_t)(now_ms ^ (now_ms >> 16) ^ 0x9E3779B9u) | 1u;
    }
    if (now_ms - nw_np.last_ip_ms > 5000 || !nw_np.local_ip[0]) {
        nw_np.last_ip_ms = now_ms;
        nw_lan_local_ip(nw_np.local_ip, sizeof(nw_np.local_ip));
    }
    if (!nw_np.open) {
        return;
    }
    nw_netplay_drain(now_ms);
    if (nw_np.role == NW_NETPLAY_HOST) {
        if (now_ms - nw_np.last_announce_ms >= NW_NETPLAY_ANNOUNCE_MS) {
            nw_np.last_announce_ms = now_ms;
            nw_netplay_send_announce(NULL, 0);
            nw_netplay_send_heartbeat();
        }
        for (int i = nw_np.ng - 1; i >= 0; i--) {
            if (now_ms - nw_np.guests[i].last_ms > NW_NETPLAY_TIMEOUT_MS) {
                nw_netplay_drop_guest(i);
            }
        }
    } else if (nw_np.role == NW_NETPLAY_GUEST) {
        if (nw_np.joining && now_ms - nw_np.last_join_req_ms >= NW_NETPLAY_JOIN_REQ_MS) {
            nw_np.last_join_req_ms = now_ms;
            nw_netplay_send_join_req();
        }
        if (!nw_np.joining && now_ms - nw_np.last_ping_ms >= NW_NETPLAY_PING_MS) {
            nw_np.last_ping_ms = now_ms;
            nw_np.ping_sent = now_ms;
            uint8_t p[NW_NETPLAY_PING_SIZE];
            nw_put_u64(p, now_ms);
            nw_netplay_send_host(NW_NETPLAY_PING, p, sizeof(p));
        }
        if (!nw_np.joining && now_ms - nw_np.last_host_ms > NW_NETPLAY_TIMEOUT_MS) {
            nw_netplay_go_off("host left");
            nw_log_warn(NW_LOG_NET, "multiplayer: host left");
        }
    } else {
        if (now_ms - nw_np.last_scan_request_ms > NW_NETPLAY_SCAN_IDLE_MS) {
            /* The lobby was closed: stop announcing ourselves on the Wi-Fi. */
            nw_netplay_close_socket();
            return;
        }
        if (now_ms - nw_np.last_scan_ms >= NW_NETPLAY_DISCOVER_MS) {
            nw_np.last_scan_ms = now_ms;
            nw_netplay_send_discover();
        }
        /* Forget hosts that stopped announcing. */
        for (int i = nw_np.nhosts - 1; i >= 0; i--) {
            if (now_ms - nw_np.hosts[i].seen_ms > NW_NETPLAY_HOST_SEEN_MS) {
                nw_np.hosts[i] = nw_np.hosts[--nw_np.nhosts];
            }
        }
    }
    nw_netplay_race_tick(now_ms);
}

bool nw_netplay_take_level_load(int *level)
{
    if (!nw_np.has_pending_load) {
        return false;
    }
    nw_np.has_pending_load = false;
    nw_np.load_taken = true;
    if (level) {
        *level = nw_np.pending_load;
    }
    return true;
}

void nw_netplay_race_start(int level)
{
    if (nw_np.role != NW_NETPLAY_HOST || nw_np.mode != NW_NETPLAY_RACE || level < 0) {
        return;
    }
    nw_np.race_id++;
    nw_np.race_level = level;
    nw_np.race = NW_NETPLAY_RACE_LOADING;
    nw_np.race_loading_since = nw_np.now;
    nw_np.race_start_set = false;
    nw_np.pending_load = level;
    nw_np.has_pending_load = true;
    nw_np.load_taken = false;
    nw_np.in_race_level = false;
    nw_np.self_finished = false;
    for (int i = 0; i < nw_np.ng; i++) {
        nw_np.guests[i].ready = false;
        nw_np.guests[i].finished = false;
        nw_np.guests[i].level = -1;
    }
    uint8_t p[NW_NETPLAY_RACE_LOAD_SIZE];
    nw_put_u32(p, nw_np.race_id);
    nw_put_u16(p + 4, (uint16_t)level);
    nw_put_u64(p + 6, nw_np.now);
    nw_netplay_broadcast(NW_NETPLAY_RACE_LOAD, p, sizeof(p));
    SDL_snprintf(nw_np.status, sizeof(nw_np.status), "loading race level");
    nw_log_info(NW_LOG_NET, "multiplayer: race %u on level %d", nw_np.race_id, level);
}

void nw_netplay_race_end(void)
{
    if (nw_np.role != NW_NETPLAY_HOST) {
        return;
    }
    uint8_t p[NW_NETPLAY_RACE_END_SIZE];
    nw_put_u32(p, nw_np.race_id);
    nw_netplay_broadcast(NW_NETPLAY_RACE_END, p, sizeof(p));
    nw_np.race = NW_NETPLAY_RACE_IDLE;
    nw_np.race_level = -1;
    nw_np.race_start_set = false;
    nw_np.self_finished = false;
    SDL_snprintf(nw_np.status, sizeof(nw_np.status), "hosting race");
}

void nw_netplay_coop_sync(int level)
{
    if (nw_np.role != NW_NETPLAY_HOST || nw_np.mode != NW_NETPLAY_COOP) {
        return;
    }
    if (nw_np.ng == 0) {
        nw_np.coop_level_sent = -1; /* a guest joining later gets it again */
        nw_np.coop_level_dirty = false;
        return;
    }
    if (level < 0) {
        return;
    }
    if (level == nw_np.coop_level_sent && !nw_np.coop_level_dirty) {
        return;
    }
    uint8_t p[NW_NETPLAY_COOP_LEVEL_SIZE];
    nw_put_u16(p, (uint16_t)level);
    nw_netplay_broadcast(NW_NETPLAY_COOP_LEVEL, p, sizeof(p));
    nw_np.coop_level_sent = level;
    nw_np.coop_level_dirty = false;
    nw_log_info(NW_LOG_NET, "multiplayer: co-op level %d sent to the guests", level);
}

bool nw_netplay_race_holding(uint64_t now_ms)
{
    if (nw_np.race != NW_NETPLAY_RACE_LOADING && nw_np.race != NW_NETPLAY_RACE_COUNTDOWN) {
        return false;
    }
    if (nw_np.race == NW_NETPLAY_RACE_LOADING) {
        return true;
    }
    return nw_netplay_host_time(now_ms) < nw_np.race_start_host;
}

int nw_netplay_race_countdown_ms(uint64_t now_ms)
{
    if (nw_np.race != NW_NETPLAY_RACE_COUNTDOWN || !nw_np.race_start_set) {
        return -1;
    }
    uint64_t t = nw_netplay_host_time(now_ms);
    return t < nw_np.race_start_host ? (int)(nw_np.race_start_host - t) : 0;
}

bool nw_netplay_active(void)
{
    return nw_np.role != NW_NETPLAY_OFF;
}

bool nw_netplay_coop_host(void)
{
    return nw_np.role == NW_NETPLAY_HOST && nw_np.mode == NW_NETPLAY_COOP;
}

bool nw_netplay_other_pad(NwPadInput *out)
{
    if (!out || nw_np.role == NW_NETPLAY_OFF || nw_np.joining) {
        return false;
    }
    NwPadInput acc;
    nw_netplay_neutral_pad(&acc);
    bool any = false;
    if (nw_np.role == NW_NETPLAY_HOST) {
        /* Every guest's pad, merged: they share player 2. */
        for (int i = 0; i < nw_np.ng; i++) {
            NwNetplayGuest *g = &nw_np.guests[i];
            if (!g->has_pad || nw_np.now - g->pad_ms > NW_NETPLAY_TIMEOUT_MS) {
                continue;
            }
            any = true;
            /* A pad that stopped arriving lets go rather than sticking. */
            if (nw_np.now - g->pad_ms <= NW_NETPLAY_INPUT_FRESH_MS) {
                nw_netplay_merge_pad(&acc, &g->pad, &acc);
            }
        }
    } else if (nw_np.host_pad_seen && nw_np.now - nw_np.host_pad_ms <= NW_NETPLAY_TIMEOUT_MS) {
        any = true;
        if (nw_np.now - nw_np.host_pad_ms <= NW_NETPLAY_INPUT_FRESH_MS) {
            acc = nw_np.host_pad;
        }
    }
    if (any) {
        *out = acc;
    }
    return any;
}

const char *nw_netplay_other_name(void)
{
    if (nw_np.role == NW_NETPLAY_HOST) {
        return nw_np.ng > 0 ? nw_np.guests[0].name : "";
    }
    if (nw_np.role == NW_NETPLAY_GUEST && !nw_np.joining) {
        return nw_np.host_name;
    }
    return "";
}

void nw_netplay_set_merge(bool merge)
{
    nw_np.merge_guests = merge;
}

/* The host's own pad goes to its guests, who drive it as their player 2. */
static void nw_netplay_send_input_host(const NwPadInput *in)
{
    if (!in || nw_np.ng == 0) {
        return;
    }
    uint8_t p[NW_NETPLAY_INPUT_SIZE];
    nw_put_u16(p, in->buttons);
    p[2] = in->lx;
    p[3] = in->ly;
    p[4] = in->rx;
    p[5] = in->ry;
    p[6] = in->l2;
    p[7] = in->r2;
    nw_netplay_broadcast(NW_NETPLAY_INPUT, p, sizeof(p));
}

void nw_netplay_input(NwPadInput *in)
{
    if (!in || nw_np.role == NW_NETPLAY_OFF) {
        return;
    }
    if (nw_netplay_race_countdown_ms(nw_np.now) >= 0) {
        nw_netplay_neutral_pad(in); /* nobody jumps the start */
        return;
    }
    if (nw_np.role == NW_NETPLAY_HOST) {
        nw_netplay_send_input_host(in);
        nw_netplay_merge(in, nw_np.now);
    } else if (!nw_np.joining) {
        nw_netplay_send_input(in, nw_np.now);
    }
}

void nw_netplay_send_input(const NwPadInput *in, uint64_t now_ms)
{
    if (nw_np.role != NW_NETPLAY_GUEST || nw_np.joining || !in) {
        return;
    }
    (void)now_ms;
    uint8_t p[NW_NETPLAY_INPUT_SIZE];
    nw_put_u16(p, in->buttons);
    p[2] = in->lx;
    p[3] = in->ly;
    p[4] = in->rx;
    p[5] = in->ry;
    p[6] = in->l2;
    p[7] = in->r2;
    nw_netplay_send_host(NW_NETPLAY_INPUT, p, sizeof(p));
}

void nw_netplay_merge(NwPadInput *in, uint64_t now_ms)
{
    if (!in || nw_np.role != NW_NETPLAY_HOST || nw_np.mode != NW_NETPLAY_COOP || !nw_np.merge_guests) {
        return;
    }
    for (int i = 0; i < nw_np.ng; i++) {
        if (nw_np.guests[i].has_pad && now_ms - nw_np.guests[i].pad_ms <= NW_NETPLAY_INPUT_FRESH_MS) {
            nw_netplay_merge_pad(in, &nw_np.guests[i].pad, in);
        }
    }
}

void nw_netplay_neutral(NwPadInput *in)
{
    nw_netplay_neutral_pad(in);
}

NwNetplayRole nw_netplay_role(void)
{
    return nw_np.role;
}

NwNetplayMode nw_netplay_mode(void)
{
    return nw_np.mode;
}

NwNetplayRace nw_netplay_race(void)
{
    return nw_np.race;
}

int nw_netplay_hosts(NwNetplayHost *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }
    int n = 0;
    for (int i = 0; i < nw_np.nhosts && n < max; i++) {
        if (nw_np.now - nw_np.hosts[i].seen_ms <= NW_NETPLAY_HOST_SEEN_MS) {
            out[n++] = nw_np.hosts[i];
        }
    }
    return n;
}

int nw_netplay_players(NwNetplayPlayer *out, int max)
{
    if (!out || max <= 0) {
        return 0;
    }
    NwNetplayPlayer self;
    memset(&self, 0, sizeof(self));
    nw_netplay_sanitize_name(self.name, sizeof(self.name), nw_np.name);
    self.id = nw_np.id;
    self.is_host = nw_np.role == NW_NETPLAY_HOST;
    self.connected = nw_np.role != NW_NETPLAY_OFF;
    self.ping_ms = nw_np.role == NW_NETPLAY_GUEST ? nw_np.ping_ms : -1;
    self.race = nw_np.race;
    self.level = nw_np.snap.valid ? nw_np.snap.level : -1;
    self.gems = nw_np.snap.valid ? nw_np.snap.gems : 0;
    self.crystals = nw_np.snap.valid ? nw_np.snap.crystals : 0;
    self.finished = nw_np.self_finished;
    self.finish_ms = nw_np.self_finish_ms;
    self.last_seen_ms = nw_np.now;
    out[0] = self;
    int n = 1;
    if (nw_np.role == NW_NETPLAY_HOST) {
        for (int i = 0; i < nw_np.ng && n < max; i++) {
            NwNetplayPlayer *p = &out[n++];
            memset(p, 0, sizeof(*p));
            nw_netplay_sanitize_name(p->name, sizeof(p->name), nw_np.guests[i].name);
            p->id = nw_np.guests[i].id;
            p->is_host = false;
            p->connected = true;
            p->ping_ms = (int)(nw_np.now - nw_np.guests[i].last_ms);
            p->race = nw_np.race;
            p->level = nw_np.guests[i].level;
            p->gems = nw_np.guests[i].gems;
            p->crystals = nw_np.guests[i].crystals;
            p->finished = nw_np.guests[i].finished;
            p->finish_ms = nw_np.guests[i].finish_ms;
            p->last_seen_ms = nw_np.guests[i].last_ms;
        }
    } else if (nw_np.role == NW_NETPLAY_GUEST && !nw_np.joining) {
        if (n < max) {
            NwNetplayPlayer *p = &out[n++];
            memset(p, 0, sizeof(*p));
            nw_netplay_sanitize_name(p->name, sizeof(p->name), nw_np.host_name);
            p->id = nw_np.host_id;
            p->is_host = true;
            p->connected = true;
            p->ping_ms = nw_np.ping_ms;
            p->race = nw_np.race;
            p->level = nw_np.host_level;
            p->finished = false;
            p->last_seen_ms = nw_np.last_host_ms;
        }
    }
    return n;
}

const char *nw_netplay_local_ip(void)
{
    return nw_np.local_ip;
}

const char *nw_netplay_status(void)
{
    return nw_np.status;
}
