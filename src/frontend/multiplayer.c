/* F1 panel for Wi-Fi LAN multiplayer. Same Wi-Fi network only, no internet. */
#include "frontend/multiplayer.h"

#include <SDL3/SDL.h>

#include "frontend/debug.h"
#include "frontend/settings.h"
#include "gameplay/coop.h"
#include "platform/netplay.h"
#include "port/level.h"

#define NW_MULTIPLAYER_HUB 0x25 /* port/level.h NW_LEVEL_HUB */

static char nw_multiplayer_ip[16];
static int nw_multiplayer_selected = -1;
static int nw_multiplayer_want; /* join as: 0 co-op, 1 race (typed IP only) */

static void nw_multiplayer_time(uint32_t ms, char *out, size_t size)
{
    unsigned secs = ms / 1000;
    SDL_snprintf(out, size, "%u:%02u.%u", secs / 60, secs % 60, (ms % 1000) / 100);
}

static void nw_multiplayer_players(void)
{
    NwNetplayPlayer players[NW_NETPLAY_MAX_PLAYERS];
    int n = nw_netplay_players(players, NW_NETPLAY_MAX_PLAYERS);
    nw_debug_list_begin("players", NW_NETPLAY_MAX_PLAYERS);
    for (int i = 0; i < n; i++) {
        char label[96], time[16];
        if (players[i].finished) {
            nw_multiplayer_time(players[i].finish_ms, time, sizeof(time));
            SDL_snprintf(label, sizeof(label), "%s%s - finished %s", players[i].name,
                         players[i].is_host ? " (host)" : "", time);
        } else if (players[i].level >= 0) {
            const char *level = nw_level_name(players[i].level);
            SDL_snprintf(label, sizeof(label), "%s%s - %s, %d gems", players[i].name,
                         players[i].is_host ? " (host)" : "", level ? level : "?", players[i].gems);
        } else {
            SDL_snprintf(label, sizeof(label), "%s%s", players[i].name, players[i].is_host ? " (host)" : "");
        }
        nw_debug_selectable(label, false);
    }
    nw_debug_list_end();
}

static void nw_multiplayer_race(void)
{
    int countdown = nw_netplay_race_countdown_ms(SDL_GetTicks());
    if (countdown >= 0) {
        char time[16];
        nw_multiplayer_time((uint32_t)countdown, time, sizeof(time));
        nw_debug_text("starting in %s - pads held", time);
    }
    nw_debug_heading("Standings");
    nw_multiplayer_players();
}

void nw_multiplayer_panel(void *user)
{
    NwSettings *s = user;
    NwNetplayRole role = nw_netplay_role();
    if (role == NW_NETPLAY_OFF) {
        nw_netplay_scan(); /* while the lobby is open, listen for games; stopped when it closes */
    }
    nw_debug_input("Your name", s->player_name, sizeof(s->player_name));
    nw_netplay_set_name(s->player_name);
    const char *ip = nw_netplay_local_ip();
    nw_debug_text("Your Wi-Fi IP: %s (everyone must be on the same Wi-Fi)", ip[0] ? ip : "...");
    nw_debug_text("Status: %s", nw_netplay_status());

    if (role == NW_NETPLAY_OFF) {
        if (nw_debug_button("Host Co-op (two Crash)")) {
            nw_netplay_host(NW_NETPLAY_COOP);
        }
        if (nw_debug_button("Host Race (own Crash)")) {
            nw_netplay_host(NW_NETPLAY_RACE);
        }
        if (nw_debug_button("Scan for games")) {
            nw_netplay_scan();
        }
        nw_debug_heading("Games on this Wi-Fi");
        NwNetplayHost hosts[NW_NETPLAY_MAX_HOSTS];
        int n = nw_netplay_hosts(hosts, NW_NETPLAY_MAX_HOSTS);
        nw_debug_list_begin("hosts", 6);
        for (int i = 0; i < n; i++) {
            char label[96];
            SDL_snprintf(label, sizeof(label), "%s - %s, %d/%d, v%s", hosts[i].name,
                         hosts[i].mode == NW_NETPLAY_COOP ? "co-op" : "race", hosts[i].players, hosts[i].max,
                         hosts[i].version);
            if (nw_debug_selectable(label, i == nw_multiplayer_selected)) {
                nw_multiplayer_selected = i;
                SDL_strlcpy(nw_multiplayer_ip, hosts[i].addr, sizeof(nw_multiplayer_ip));
                nw_multiplayer_want = hosts[i].mode;
            }
        }
        nw_debug_list_end();
        if (!n) {
            nw_debug_text("none yet - tap Scan, or type the host's IP below");
        }
        nw_debug_input("Host IP", nw_multiplayer_ip, sizeof(nw_multiplayer_ip));
        const char *const wants[] = { "Co-op", "Race" };
        nw_debug_combo("Join as", &nw_multiplayer_want, wants, 2);
        if (nw_debug_button("Join")) {
            nw_netplay_join(nw_multiplayer_ip, NW_NETPLAY_PORT, (NwNetplayMode)nw_multiplayer_want);
        }
    } else if (role == NW_NETPLAY_HOST) {
        NwNetplayPlayer count[NW_NETPLAY_MAX_PLAYERS];
        nw_debug_text("Hosting %s for %d player(s)", nw_netplay_mode() == NW_NETPLAY_COOP ? "co-op" : "race",
                      nw_netplay_players(count, NW_NETPLAY_MAX_PLAYERS));
        nw_debug_heading("Players");
        nw_multiplayer_players();
        if (nw_netplay_mode() == NW_NETPLAY_RACE) {
            int level = nw_level_current();
            const char *name = nw_level_name(level);
            nw_debug_text("Race level: %s", name ? name : "(none)");
            bool ready = level >= 0 && level != NW_MULTIPLAYER_HUB && name != NULL;
            if (!ready) {
                nw_debug_warning("Enter a level first, then start the race.");
            }
            nw_debug_enable_begin(ready);
            if (nw_debug_button("Start Race")) {
                nw_netplay_race_start(level);
            }
            nw_debug_enable_end();
            if (nw_debug_button("End Race")) {
                nw_netplay_race_end();
            }
            nw_multiplayer_race();
        } else {
            NwNetplayPlayer who[NW_NETPLAY_MAX_PLAYERS];
            int players = nw_netplay_players(who, NW_NETPLAY_MAX_PLAYERS);
            if (players > 1) {
                nw_debug_text("Player 2: %s - their own phone, their own Crash, your level.", who[1].name);
                if (nw_coop_running()) {
                    nw_debug_text("Two Crash: yours is the one the camera follows, theirs is the second "
                                  "Crash beside you, moved by their phone. It stands up again beside you "
                                  "when knocked out or left behind.");
                } else {
                    nw_debug_text("Two Crash starts on foot in a level (not in the hub or a vehicle). "
                                  "Until then their pad moves your Crash.");
                }
            } else {
                nw_debug_text("Waiting for a player 2: they join Co-op from their lobby, and their phone "
                              "loads this level.");
            }
        }
        if (nw_debug_button("Stop Hosting")) {
            nw_netplay_leave();
        }
    } else {
        nw_debug_text("Connected (%s)", nw_netplay_mode() == NW_NETPLAY_COOP ? "co-op" : "race");
        if (nw_netplay_mode() == NW_NETPLAY_RACE) {
            nw_multiplayer_race();
        } else {
            nw_debug_text("You are player 2: %s runs this level on your phone too, and your Crash is "
                          "the one your camera follows - the host's Crash rides along on their pad.",
                          nw_netplay_other_name());
        }
        if (nw_debug_button("Leave")) {
            nw_netplay_leave();
        }
    }
    nw_debug_warning("Same Wi-Fi only. Anyone on your Wi-Fi can join; if no games appear, turn off "
                     "router client isolation.");
}
