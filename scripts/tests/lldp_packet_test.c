/**
 * @file   lldp_packet_test.c
 * @brief  LLDP NVIDIA 不可达前缀的报文解析回归测试
 * @author Codex
 * @date   2026/12/28
 */
#ifdef NDEBUG
#    undef NDEBUG
#endif
#include <assert.h>
#include <string.h>

#include "errcode.h"
#include "lldp_packet.h"

/* 使用独立的线格式样本，避免依赖本地发送端编码。 */
#define IDS "\x02\x07\x04\x00\x1a\x2b\x3c\x4d\x5e\x04\x07\x03\x00\x1a\x2b\x3c\x4d\x5e"
#define MANDATORY IDS "\x06\x02\x00\x78"
#define END "\x00\x00"
#define PDU "\xfe\x05\x48\xb0\x2d\x00"
#define IMMEDIATE PDU "\x80"
#define PERIODIC PDU "\x81"
#define IPV4 "\xfe\x0b\x48\xb0\x2d\x01"
#define IPV6 "\xfe\x17\x48\xb0\x2d\x02"
#define NET10 IPV4 "\x08\x00\x00\x0a\x00\x00\x00"
#define NET6 "\x20\x01\x0d\xb8\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x03"
#define UNKNOWN "\xfe\x04\x48\xb0\x2d\xff\xfe\x05\x12\x34\x56\x00\x81"
#define BAD_PDU "\xfe\x04\x48\xb0\x2d\x00"
#define PARSE(data) lldp_packet_parse((const uint8_t *)(data), sizeof(data) - 1u, &pkt)
#define VALID(tlvs) assert(PARSE(MANDATORY tlvs END) == ERRCODE_SUCCESS)

static void check_standard(void)
{
    lldp_packet_build_info_t info = {
        .chassis_id = {.subtype = LLDP_CHASSIS_SUBTYPE_MAC_ADDRESS, .len = 6, .data = {2, 1, 2, 3, 4, 5}},
        .port_id = {.subtype = LLDP_PORT_SUBTYPE_INTERFACE_NAME, .len = 4, .data = "GE-1"},
        .ttl = 120,
        .system_name = "CNetNexus",
        .port_desc = "uplink",
        .caps_supported = 16,
        .caps_enabled = 16,
    };
    uint8_t buf[1500];
    size_t len;
    lldp_packet_t pkt;
    assert(lldp_packet_build_basic(buf, sizeof(buf), &info, &len) == ERRCODE_SUCCESS);
    assert(lldp_packet_parse(buf, len, &pkt) == ERRCODE_SUCCESS);
    assert(!pkt.update.present && !pkt.update.notice && !pkt.update.error && !pkt.update.count);
    assert(pkt.ttl == info.ttl && pkt.has_end && pkt.caps_enabled == info.caps_enabled);
    assert(!strcmp(pkt.system_name, info.system_name) && !strcmp(pkt.port_desc, info.port_desc));
    VALID("\x0a\x05"
          "a\r\n\x1b"
          "b");
    assert(!strcmp(pkt.system_name, "a   b"));
}

static void check_updates(void)
{
    lldp_packet_t pkt;
    const lldp_prefix_update_t *u = &pkt.update;
    VALID(IMMEDIATE NET10 IPV4 "\x0c\x00\x00\xac\x10\x00\x00" IPV6
                               "\x20\x00\x00\x20\x01\x0d\xb8\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00");
    assert(pkt.ttl == 120 && u->present && u->start && !u->more && !u->periodic && u->count == 3);
    assert(!u->error && !u->notice);
    assert(u->entries[0].family == 4 && u->entries[0].length == 8 && u->entries[0].addr[0] == 10);
    assert(u->entries[1].length == 12 && u->entries[1].addr[0] == 172 && u->entries[1].addr[1] == 16);
    assert(u->entries[2].family == 6 && u->entries[2].length == 32 && !memcmp(u->entries[2].addr, NET6, 4));

    VALID(UNKNOWN);
    assert(!u->present && !u->count && !u->error && !u->notice);
    VALID(IMMEDIATE);
    assert(u->present && !u->periodic && !u->count);
    VALID(PERIODIC);
    assert(u->present && u->periodic && !u->count);
    VALID(BAD_PDU PDU "\x82");
    assert(!u->present && u->notice);
    VALID(BAD_PDU NET10 IMMEDIATE UNKNOWN NET10);
    assert(u->present && u->notice && u->count == 2);
    assert(!memcmp(&u->entries[0], &u->entries[1], sizeof(u->entries[0])));
    VALID(PDU "\xc1");
    assert(u->periodic && u->start && u->more);
    VALID(PDU "\x41");
    assert(u->periodic && !u->start && u->more);
    VALID(PDU "\x01");
    assert(u->periodic && !u->start && !u->more);
    assert(PARSE(IDS "\x06\x02\x00\x00" END UNKNOWN) == ERRCODE_SUCCESS);
    assert(!pkt.ttl && !u->present && !u->count);
}

static void check_masks(void)
{
    lldp_packet_t pkt;
    const lldp_prefix_entry_t *entries = pkt.update.entries;
    const uint8_t zero[16] = {0};
    VALID(PDU "\xb1" IPV4 "\x00\x00\x00\xff\xff\xff\xff" IPV4 "\x19\xff\xff\xc0\x00\x02\xff" IPV4
              "\x20\x00\x00\xc0\x00\x02\xff" IPV6 "\x00\x00\x00" NET6 IPV6 "\x7f\x00\x00" NET6 IPV6
              "\x80\x00\x00" NET6);
    assert(pkt.update.periodic && pkt.update.start && !pkt.update.more && pkt.update.notice && pkt.update.count == 6);
    assert(!entries[0].length && !memcmp(entries[0].addr, zero, 16));
    assert(entries[1].withdraw && !memcmp(entries[1].addr, "\xc0\x00\x02\x80", 4));
    assert(!entries[2].withdraw && !memcmp(entries[2].addr, "\xc0\x00\x02\xff", 4));
    assert(!entries[3].length && !memcmp(entries[3].addr, zero, 16));
    assert(!memcmp(entries[4].addr, NET6, 15) && entries[4].addr[15] == 2);
    assert(!memcmp(entries[5].addr, NET6, 16));
}

static void check_invalid(void)
{
    lldp_packet_t pkt;
#define INVALID(tlvs)                                                                                                  \
    {                                                                                                                  \
        (const uint8_t *)(MANDATORY tlvs END), sizeof(MANDATORY tlvs END) - 1u                                         \
    }
    static const struct
    {
        const uint8_t *data;
        size_t len;
    } cases[] = {
        INVALID(NET10),
        INVALID(BAD_PDU NET10),
        INVALID(IMMEDIATE PERIODIC),
        INVALID(IMMEDIATE "\xfe\x04\x48\xb0\x2d\x01"),
        INVALID(PERIODIC NET10 "\xfe\x04\x48\xb0\x2d\x02"),
        INVALID(IMMEDIATE IPV4 "\x21\x00\x00\x0a\x00\x00\x00"),
        INVALID(PERIODIC IPV6 "\x81\x00\x00" NET6),
        INVALID(IMMEDIATE NET10 IPV4 "\x08\x00\x80\x0a\x01\x02\x03"),
        INVALID(IMMEDIATE "\x06\x02\x00\x00"),
        INVALID(IPV6),
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        assert(lldp_packet_parse(cases[i].data, cases[i].len, &pkt) == ERRCODE_FAIL);
        assert(pkt.update.error && pkt.chassis_id.len == 6 && pkt.port_id.len == 6 && pkt.ttl == 120);
    }
    assert(PARSE(MANDATORY IMMEDIATE NET10) == ERRCODE_FAIL && pkt.update.error);
    assert(PARSE(IDS IMMEDIATE END) == ERRCODE_FAIL);
    assert(PARSE(MANDATORY IDS END) == ERRCODE_FAIL);
    assert(PARSE("\x02\x02\x04\x01\x04\x02\x05\x01\x06\x02\x00\x78" END) == ERRCODE_FAIL);
}

static void check_length(void)
{
    lldp_packet_t pkt;
    uint8_t buf[1513] = MANDATORY PERIODIC;
    size_t pos = sizeof(MANDATORY PERIODIC) - 1u;
    for (size_t i = 0; i < 113u; ++i)
    {
        memcpy(buf + pos, NET10, sizeof(NET10) - 1u);
        pos += sizeof(NET10) - 1u;
    }
    assert(pos + 2u == 1500u);
    for (size_t n = 0; n < 1500u; ++n)
    {
        assert(lldp_packet_parse(buf, n, &pkt) == ERRCODE_FAIL);
    }
    assert(lldp_packet_parse(buf, 1500u, &pkt) == ERRCODE_SUCCESS && pkt.update.count == 113);
    assert(lldp_packet_parse(buf, 1504u, &pkt) == ERRCODE_SUCCESS && pkt.update.count == 113);
    assert(lldp_packet_parse(buf, 1501u, &pkt) == ERRCODE_FAIL);
    memcpy(buf + pos, NET10, sizeof(NET10) - 1u);
    assert(lldp_packet_parse(buf, sizeof(buf), &pkt) == ERRCODE_FAIL);
}

int main(void)
{
    check_standard();
    check_updates();
    check_masks();
    check_invalid();
    check_length();
    return 0;
}
