/**
 * @file   lldp_prefix_test.c
 * @brief  NVIDIA LLDP 不可达前缀重组与邻居状态回归测试
 * @author Codex
 * @date   2026/12/28
 */
#ifdef NDEBUG
#    undef NDEBUG
#endif
#include <assert.h>
#include <string.h>

#include "lldp_worker.h"
#include "log.h"

enum
{
    START = 0x80,
    MORE = 0x40,
    PERIODIC = 0x01,
};

static const lldp_prefix_entry_t a = {.family = 4, .length = 24, .addr = {192, 0, 2}};
static const lldp_prefix_entry_t b = {.family = 4, .length = 24, .addr = {198, 51, 100}};
static const lldp_prefix_entry_t v6 = {.family = 6, .length = 32, .addr = {0x20, 1, 0x0d, 0xb8}};

static lldp_prefix_state_t state;
static lldp_neighbor_t first, second;

static lldp_prefix_entry_t withdraw(lldp_prefix_entry_t p)
{
    p.withdraw = 1;
    return p;
}

static guint references(lldp_prefix_entry_t p)
{
    return GPOINTER_TO_UINT(g_hash_table_lookup(state.references, &p));
}

static const lldp_prefix_record_t *latest(const char *outcome)
{
    const lldp_prefix_record_t *r = g_queue_peek_head(&state.history);
    assert(r && r->seq == state.sequence && !strcmp(r->outcome, outcome));
    return r;
}

static void receive(lldp_neighbor_t *n, uint64_t now, unsigned flags, const lldp_prefix_entry_t *entries, size_t count)
{
    lldp_prefix_update_t update = {
        .present = 1,
        .start = !!(flags & START),
        .more = !!(flags & MORE),
        .periodic = !!(flags & PERIODIC),
        .count = count,
    };
    assert(count <= LLDP_PREFIX_MAX_ENTRIES);
    if (count)
    {
        memcpy(update.entries, entries, count * sizeof(*entries));
    }
    lldp_prefix_receive(&state, n, &update, now, 30, NULL);
}

#define SEND(peer, now, flags, ...)                                                                                    \
    do                                                                                                                 \
    {                                                                                                                  \
        const lldp_prefix_entry_t entries[] = {__VA_ARGS__};                                                           \
        receive(peer, now, flags, entries, G_N_ELEMENTS(entries));                                                     \
    } while (0)

static void check_updates(void)
{
    lldp_prefix_port_t *p = &first.prefixes;
    const lldp_prefix_entry_t broader = {.family = 4, .length = 16, .addr = {192, 0}};
    SEND(&first, 0, START, withdraw(a));
    assert(!p->active->len && !references(a));
    SEND(&first, 1, START | PERIODIC, a, broader, v6, a);
    assert(p->active->len == 3 && references(a) == 1 && references(broader) == 1);
    assert(latest("applied")->entries->len == 4 && p->last->entries->len == 3);
    char cidr[LLDP_PREFIX_TEXT_LEN];
    lldp_prefix_format(&g_array_index(p->active, lldp_prefix_entry_t, 0), cidr);
    assert(!strcmp(cidr, "192.0.2.0/24"));
    lldp_prefix_format(&g_array_index(p->active, lldp_prefix_entry_t, 2), cidr);
    assert(!strcmp(cidr, "2001:db8::/32"));
    SEND(&first, 2, START, b);
    SEND(&first, 3, START, b, withdraw(a));
    assert(p->active->len == 3 && !references(a) && references(broader) && references(b));
    /* 周期通告仅核对涉及的地址族，W=1 的前缀也指定了地址族。 */
    SEND(&first, 4, START | PERIODIC, a);
    assert(p->active->len == 2 && references(a) && references(v6));
    assert(!references(broader) && !references(b));
    SEND(&first, 5, START | PERIODIC, withdraw(a));
    assert(p->active->len == 1 && references(v6));
    assert(g_array_index(p->last->entries, lldp_prefix_entry_t, 0).withdraw);

    SEND(&first, 6, START, a);
    const lldp_prefix_update_t ordinary = {0};
    uint32_t committed = p->last->seq;
    lldp_prefix_receive(&state, &first, &ordinary, 7, 30, NULL);
    assert(state.sequence == committed && p->active->len == 2);
    receive(&first, 8, START | MORE, NULL, 0);
    receive(&first, 9, 0, NULL, 0);
    assert(latest("discarded")->frames == 2 && p->last->seq == committed && p->active->len == 2);
    receive(&first, 10, START | MORE | PERIODIC, NULL, 0);
    receive(&first, 11, PERIODIC, NULL, 0);
    assert(p->last->periodic && p->last->frames == 2 && !g_hash_table_size(state.references));
    for (unsigned type = 0; type <= 1; type++)
    {
        SEND(&first, 12 + 2 * type, START, a, v6);
        receive(&first, 13 + 2 * type, START | type, NULL, 0);
        assert(!p->active->len && p->last->periodic == type && latest("applied")->lost->len == 2);
    }
}

static void check_reassembly(void)
{
    lldp_prefix_port_t *p = &first.prefixes;
    SEND(&first, 0, START, a, v6);
    uint32_t committed = p->last->seq;
    SEND(&first, 1, PERIODIC, b);
    assert(p->warning && latest("discarded")->frames == 0);
    SEND(&first, 2, START | MORE, withdraw(a));
    assert(p->pending_frames == 1 && references(a));
    SEND(&first, 3, 0, a);
    assert(!p->pending_frames && latest("discarded")->frames == 2);
    SEND(&first, 4, START | MORE | PERIODIC, b);
    SEND(&first, 5, 0, b);
    assert(!p->pending_frames && state.discarded == 3);

    /* 超时从首帧开始计算，后续分片和普通 LLDP 均不延长截止时间。 */
    SEND(&first, 1000, START | MORE | PERIODIC, b);
    SEND(&first, 30999, MORE | PERIODIC, b);
    assert(p->pending_frames == 2 && p->deadline_msec == 31000);
    lldp_prefix_expire(&state, &first, 31000);
    assert(!p->pending_frames && state.timeouts == 1 && latest("timeout")->frames == 2);
    SEND(&first, 31000, PERIODIC, b);
    assert(p->last->seq == committed && references(a) && !references(b));
    SEND(&first, 31001, START | MORE, withdraw(a));
    SEND(&first, 61001, 0, b);
    assert(state.timeouts == 2 && !p->pending_frames && p->last->seq == committed);

    /* 第五帧仍要求续传时丢弃，五帧恰好收齐时允许提交。 */
    for (unsigned i = 0; i < 5; i++)
    {
        SEND(&first, 62000 + i, (i == 0 ? START : 0) | MORE | PERIODIC, b);
    }
    assert(latest("discarded")->frames == 5 && !p->pending_frames && p->last->seq == committed);
    SEND(&first, 63000, START | MORE | PERIODIC, a);
    SEND(&first, 63001, START | MORE | PERIODIC, b);
    assert(latest("pending")->frames == 1);
    for (unsigned i = 0; i < 3; i++)
    {
        SEND(&first, 63002 + i, MORE | PERIODIC, b);
    }
    assert(p->pending_frames == 4 && references(a) && !references(b));
    SEND(&first, 93000, PERIODIC, b);
    assert(!p->pending_frames && !p->warning && !state.warning);
    assert(p->last->frames == 5 && p->last->entries->len == 1);
    assert(!references(a) && references(b) && references(v6));

    /* 收发模式可使用配置的发送间隔，只有异常提示的通告也必须中止重组。 */
    const lldp_prefix_update_t head = {.present = 1, .start = 1, .more = 1};
    const lldp_prefix_update_t malformed = {.notice = "Ignored invalid NVIDIA PDU type TLV"};
    lldp_prefix_receive(&state, &first, &head, 100000, 5, NULL);
    assert(p->deadline_msec == 105000);
    lldp_prefix_receive(&state, &first, &malformed, 100001, 5, NULL);
    assert(!p->pending_frames && latest("discarded")->notice && references(b) && references(v6));
}

static void check_neighbors(void)
{
    SEND(&first, 0, START, a, v6);
    SEND(&second, 1, START, a, b);
    assert(references(a) == 2 && g_hash_table_size(state.references) == 3);
    assert(latest("applied")->gained->len == 2 && latest("applied")->added->len == 1);
    SEND(&first, 2, START, withdraw(a));
    assert(references(a) == 1 && latest("applied")->lost->len == 1 && !latest("applied")->removed->len);
    SEND(&first, 3, START, a);
    SEND(&first, 4, START | MORE, withdraw(a));
    SEND(&second, 5, START | MORE, v6);
    const lldp_prefix_update_t invalid = {.error = "Malformed prefix"};
    lldp_prefix_invalid(&state, &second, &invalid, NULL);
    assert(!second.prefixes.pending_frames && second.prefixes.warning && first.prefixes.pending_frames == 1);
    assert(latest("discarded")->neighbor_id == second.id);
    SEND(&second, 6, START | MORE, withdraw(b));

    /* 删除邻居后保留本地和全局的变化记录，原始帧必须独立于接收缓冲区。 */
    lldp_rx_frame_t raw = {.len = 60, .data = {[6] = 2, [11] = 10}, .timestamp = 123456789};
    lldp_prefix_reset(&state, &first, "TTL=0", &raw);
    memset(&raw, 0, sizeof(raw));
    const lldp_prefix_record_t *reset = latest("reset");
    assert(!first.prefixes.last && !first.prefixes.pending_frames && !first.prefixes.active);
    assert(reset->lost->len == 2 && reset->removed->len == 1 && !references(v6) && references(a) == 1);
    assert(reset->source_mac[5] == 10 && g_bytes_get_size(reset->raw) == 60 && reset->timestamp == 123456789);
    assert(((const uint8_t *)g_bytes_get_data(reset->raw, NULL))[11] == 10);
    assert(reset->port_id.len == 1 && reset->port_id.data[0] == '1');
    assert(second.prefixes.pending_frames == 1);
    SEND(&second, 7, 0, v6);
    assert(!references(b) && references(a) && references(v6) && second.prefixes.last->frames == 2);
    lldp_prefix_reset(&state, &second, "TTL expired", NULL);
    assert(state.resets == 2 && !latest("reset")->raw && !g_hash_table_size(state.references));
}

static lldp_prefix_entry_t host(unsigned id)
{
    return (lldp_prefix_entry_t){.family = 4, .length = 32, .addr = {10, 0, id >> 8, id & 0xff}};
}

static void check_capacity(void)
{
    SEND(&second, 0, START, host(0));
    lldp_prefix_entry_t batch[100];
    for (unsigned i = 0; i < 4096; i += G_N_ELEMENTS(batch))
    {
        unsigned count = MIN(G_N_ELEMENTS(batch), 4096u - i);
        for (unsigned j = 0; j < count; j++)
        {
            batch[j] = host(i + j);
        }
        receive(&first, i, START, batch, count);
    }
    assert(state.history.length == 32 && first.prefixes.active->len == 4096);
    assert(second.prefixes.last->seq == 1 && second.prefixes.last->entries->len == 1);
    assert(g_hash_table_size(state.references) == 4096 && references(host(0)) == 2);
    uint32_t committed = first.prefixes.last->seq;

    /* 共享项撤销后并集不减。超容量时拒绝整次操作，包括已经收到的撤销。 */
    SEND(&first, 5000, START | MORE, withdraw(host(0)));
    SEND(&first, 5001, 0, a);
    assert(first.prefixes.warning && latest("discarded")->frames == 2 && first.prefixes.last->seq == committed);
    assert(!references(a) && references(host(0)) == 2 && first.prefixes.active->len == 4096);
    for (unsigned i = 1; i < 4096; i++)
    {
        assert(references(host(i)) == 1);
    }
    SEND(&first, 5002, START, a, withdraw(host(1)));
    assert(!first.prefixes.warning && references(a) && !references(host(1)) &&
           g_hash_table_size(state.references) == 4096);
    SEND(&first, 5003, START | PERIODIC, b);
    assert(first.prefixes.active->len == 1 && references(b) && references(host(0)) == 1);
    assert(latest("applied")->lost->len == 4096 && latest("applied")->removed->len == 4095);
}

static void run(void (*test)(void))
{
    state = (lldp_prefix_state_t){0};
    first = (lldp_neighbor_t){.id = 1, .ifname = "GE-1", .port_subtype = 5, .port_len = 1, .port_id = "1"};
    second = first;
    second.id = 2;
    second.port_id[0] = '2';
    lldp_prefix_init(&state);
    test();
    lldp_prefix_port_cleanup(&first.prefixes);
    lldp_prefix_port_cleanup(&second.prefixes);
    lldp_prefix_cleanup(&state);
}

int main(void)
{
    log_set_level(LOG_LEVEL_ERROR);
    run(check_updates);
    run(check_reassembly);
    run(check_neighbors);
    run(check_capacity);
    return 0;
}
