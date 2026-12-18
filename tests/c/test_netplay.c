/* The pure LAN multiplayer helpers: wire codec, pad merge, clock offset, sequence. */
#include <stdio.h>
#include <string.h>

#include "platform/netplay.h"

static int failures;

#define CHECK(cond) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++; \
        } \
    } while (0)

static const NwPadInput idle = { 0, 0x80, 0x80, 0x80, 0x80, 0, 0 };

static void test_codec(void)
{
    uint8_t buf[NW_NETPLAY_MAX_PACKET];
    size_t len = 0;
    uint8_t payload[4] = { 1, 2, 3, 4 };
    CHECK(nw_netplay_packet_encode(buf, sizeof(buf), &len, NW_NETPLAY_INPUT, 0xDEADBEEF, 42, payload,
                                  sizeof(payload)));
    CHECK(len == NW_NETPLAY_HEADER + sizeof(payload));
    uint8_t type = 0;
    uint32_t sender = 0, seq = 0;
    const uint8_t *body = NULL;
    size_t blen = 0;
    CHECK(nw_netplay_packet_decode(buf, len, &type, &sender, &seq, &body, &blen));
    CHECK(type == NW_NETPLAY_INPUT);
    CHECK(sender == 0xDEADBEEF);
    CHECK(seq == 42);
    CHECK(blen == sizeof(payload) && memcmp(body, payload, sizeof(payload)) == 0);
    /* Truncated, oversized and foreign packets are refused. */
    CHECK(!nw_netplay_packet_decode(buf, NW_NETPLAY_HEADER - 1, &type, &sender, &seq, &body, &blen));
    uint8_t copy[NW_NETPLAY_HEADER + sizeof(payload)];
    memcpy(copy, buf, sizeof(copy));
    copy[0] ^= 0xFF;
    CHECK(!nw_netplay_packet_decode(copy, sizeof(copy), &type, &sender, &seq, &body, &blen));
    /* A payload past the declared length is refused. */
    CHECK(!nw_netplay_packet_encode(buf, sizeof(buf), &len, NW_NETPLAY_INPUT, 1, 1, payload, sizeof(buf)));
}

static void test_pad_merge(void)
{
    NwPadInput a = idle, b = idle, out;
    a.buttons = NW_PAD_CROSS;
    b.buttons = NW_PAD_START;
    nw_netplay_merge_pad(&a, &b, &out);
    CHECK(out.buttons == (NW_PAD_CROSS | NW_PAD_START));
    CHECK(out.lx == 0x80 && out.ly == 0x80);
    /* Triggers: the harder press. */
    a.l2 = 40;
    b.l2 = 200;
    a.r2 = 90;
    b.r2 = 10;
    nw_netplay_merge_pad(&a, &b, &out);
    CHECK(out.l2 == 200 && out.r2 == 90);
    /* Sticks: the deflected one wins; both deflected average. */
    a.lx = 0xFF;
    b.lx = 0x80;
    nw_netplay_merge_pad(&a, &b, &out);
    CHECK(out.lx == 0xFF);
    a.lx = 0xFF;
    b.lx = 0x00;
    nw_netplay_merge_pad(&a, &b, &out);
    CHECK(out.lx == 0x7F || out.lx == 0x80);
    /* Opposite pushes cancel, not stick. */
    a.ly = 0x00;
    b.ly = 0xFF;
    nw_netplay_merge_pad(&a, &b, &out);
    CHECK(out.ly >= 0x7C && out.ly <= 0x84);
    /* Two pads that agree keep the push whole. */
    a.ly = 0x00;
    b.ly = 0x00;
    nw_netplay_merge_pad(&a, &b, &out);
    CHECK(out.ly == 0x00);
    nw_netplay_neutral_pad(&out);
    CHECK(out.buttons == 0 && out.lx == 0x80 && out.ly == 0x80 && out.rx == 0x80 && out.ry == 0x80 && !out.l2 &&
          !out.r2);
}

static void test_clock(void)
{
    /* Host 1000, sent at 900, heard back at 1100: round trip 200, offset 100 - 100 = 0. */
    CHECK(nw_netplay_offset_sample(1000, 900, 1100) >= -1 && nw_netplay_offset_sample(1000, 900, 1100) <= 1);
    /* Host clock 8 s ahead of ours (9000 at our mid-exchange 1000). */
    int64_t offset = nw_netplay_offset_sample(9000, 900, 1100);
    CHECK(offset == 8000);
    /* Host clock 900 ms behind. */
    offset = nw_netplay_offset_sample(100, 900, 1100);
    CHECK(offset == -900);
    /* A sent stamp from the future (a clock that jumped) cannot go negative. */
    CHECK(nw_netplay_offset_sample(1000, 1100, 1000) == -100);
}

static void test_seq(void)
{
    CHECK(nw_netplay_seq_newer(2, 1));
    CHECK(!nw_netplay_seq_newer(1, 2));
    /* Wraparound. */
    CHECK(nw_netplay_seq_newer(0, 0xFFFFFFFFu));
    CHECK(!nw_netplay_seq_newer(0xFFFFFFFFu, 0));
}

static void test_names(void)
{
    char out[NW_NETPLAY_NAME];
    nw_netplay_sanitize_name(out, sizeof(out), "Coco Bandicoot");
    CHECK(strcmp(out, "Coco Bandicoot") == 0);
    /* Control characters and the like are dropped, not printed. */
    nw_netplay_sanitize_name(out, sizeof(out), "a\x01\x1f" "b\tc");
    CHECK(strcmp(out, "abc") == 0);
    nw_netplay_sanitize_name(out, sizeof(out), "");
    CHECK(out[0] != '\0');
    nw_netplay_sanitize_name(out, sizeof(out), NULL);
    CHECK(out[0] != '\0');
    /* Too long is cut to the wire's width. */
    char long_name[128];
    memset(long_name, 'x', sizeof(long_name) - 1);
    long_name[sizeof(long_name) - 1] = '\0';
    nw_netplay_sanitize_name(out, sizeof(out), long_name);
    CHECK(strlen(out) < NW_NETPLAY_NAME);
}

int main(void)
{
    test_codec();
    test_pad_merge();
    test_clock();
    test_seq();
    test_names();
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("netplay: all checks passed\n");
    return 0;
}
