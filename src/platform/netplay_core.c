/* Pure LAN multiplayer helpers: wire codec, pad merge, clock math. No sockets, no SDL. */
#include "platform/netplay.h"

#include <string.h>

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

static uint32_t nw_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool nw_netplay_packet_encode(uint8_t *out, size_t cap, size_t *len, uint8_t type, uint32_t sender, uint32_t seq,
                              const void *payload, size_t plen)
{
    if (!out || !len || plen > NW_NETPLAY_MAX_PACKET - NW_NETPLAY_HEADER || cap < NW_NETPLAY_HEADER + plen) {
        return false;
    }
    if (plen && !payload) {
        return false;
    }
    nw_put_u32(out, NW_NETPLAY_MAGIC);
    out[4] = NW_NETPLAY_WIRE_VERSION;
    out[5] = type;
    nw_put_u16(out + 6, 0);
    nw_put_u32(out + 8, sender);
    nw_put_u32(out + 12, seq);
    if (plen) {
        memcpy(out + NW_NETPLAY_HEADER, payload, plen);
    }
    *len = NW_NETPLAY_HEADER + plen;
    return true;
}

bool nw_netplay_packet_decode(const uint8_t *buf, size_t len, uint8_t *type, uint32_t *sender, uint32_t *seq,
                              const uint8_t **payload, size_t *plen)
{
    if (!buf || !type || !sender || !seq || !payload || !plen) {
        return false;
    }
    if (len < NW_NETPLAY_HEADER || len > NW_NETPLAY_MAX_PACKET) {
        return false;
    }
    if (nw_get_u32(buf) != NW_NETPLAY_MAGIC || buf[4] != NW_NETPLAY_WIRE_VERSION) {
        return false;
    }
    *type = buf[5];
    *sender = nw_get_u32(buf + 8);
    *seq = nw_get_u32(buf + 12);
    *payload = buf + NW_NETPLAY_HEADER;
    *plen = len - NW_NETPLAY_HEADER;
    return true;
}

void nw_netplay_neutral_pad(NwPadInput *out)
{
    if (!out) {
        return;
    }
    out->buttons = 0;
    out->lx = out->ly = out->rx = out->ry = 0x80;
    out->l2 = out->r2 = 0;
}

/* A stick axis off centre by more than this counts as moved (of 128). */
#define NW_NETPLAY_STICK_DEAD 24

static uint8_t nw_merge_axis(uint8_t local, uint8_t remote)
{
    int dl = (int)local - 0x80, dr = (int)remote - 0x80;
    int al = dl < 0 ? -dl : dl, ar = dr < 0 ? -dr : dr;
    if (ar <= NW_NETPLAY_STICK_DEAD) {
        return local;
    }
    if (al <= NW_NETPLAY_STICK_DEAD) {
        return remote;
    }
    return (uint8_t)((local + remote) / 2);
}

void nw_netplay_merge_pad(const NwPadInput *local, const NwPadInput *remote, NwPadInput *out)
{
    if (!local || !remote || !out) {
        return;
    }
    out->buttons = (uint16_t)(local->buttons | remote->buttons);
    out->lx = nw_merge_axis(local->lx, remote->lx);
    out->ly = nw_merge_axis(local->ly, remote->ly);
    out->rx = nw_merge_axis(local->rx, remote->rx);
    out->ry = nw_merge_axis(local->ry, remote->ry);
    out->l2 = local->l2 > remote->l2 ? local->l2 : remote->l2;
    out->r2 = local->r2 > remote->r2 ? local->r2 : remote->r2;
}

int64_t nw_netplay_offset_sample(uint64_t host_time, uint64_t sent_at, uint64_t now_ms)
{
    uint64_t rtt = now_ms >= sent_at ? now_ms - sent_at : 0;
    return (int64_t)host_time - (int64_t)sent_at - (int64_t)(rtt / 2);
}

bool nw_netplay_seq_newer(uint32_t a, uint32_t b)
{
    return (int32_t)(a - b) > 0;
}

void nw_netplay_sanitize_name(char *out, size_t cap, const char *in)
{
    if (!out || cap == 0) {
        return;
    }
    size_t n = 0;
    if (in) {
        for (const char *p = in; *p && n + 1 < cap && n + 1 < NW_NETPLAY_NAME; p++) {
            unsigned char c = (unsigned char)*p;
            if (c >= 0x20 && c < 0x7F) {
                out[n++] = (char)c;
            }
        }
    }
    out[n] = '\0';
    if (n == 0) {
        const char *fallback = "Player";
        size_t i = 0;
        while (fallback[i] && i + 1 < cap) {
            out[i] = fallback[i];
            i++;
        }
        out[i] = '\0';
    }
}
