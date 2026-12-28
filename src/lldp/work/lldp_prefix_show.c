/**
 * @file   lldp_prefix_show.c
 * @brief  LLDP 不可达前缀查询、最近完整更新及接收历史
 * @author Codex
 * @date   2026/12/28
 */
#include <string.h>

#include "lldp_show.h"
#include "lldp_worker.h"
#include "net_addr.h"

typedef struct prefix_query
{
    uint32_t neighbor;
    uint32_t sequence;
    gboolean export;
    gboolean history;
    gboolean last;
    uint8_t family;
    int length;
    net_addr_t address;
} prefix_query_t;

typedef struct prefix_view
{
    uint32_t id;
    char *heading;
    GArray *active;
} prefix_view_t;

static gboolean parse_query(prefix_query_t *q, cli_tlv_parser_t *parser)
{
    gboolean valid = TRUE;
    cli_tlv_entry_t entry;
    while (cli_tlv_next(parser, &entry) == 1)
    {
        if (!CLI_TLV_IS_CTX(&entry))
        {
            switch (entry.cfg_id)
            {
                case 6:
                    cli_tlv_entry_get_u32(&entry, &q->neighbor);
                    break;
                case 7:
                case 8:
                    q->family = entry.cfg_id == 7 ? 4 : 6;
                    break;
                case 9:
                    valid = net_addr_from_str(cli_tlv_entry_get_text(&entry), &q->address) == 0;
                    break;
                case 10:
                    q->length = (int)cli_tlv_entry_get_int(&entry);
                    break;
                case 11:
                    q->export = TRUE;
                    break;
                case 12:
                    q->history = TRUE;
                    break;
                case 13:
                    cli_tlv_entry_get_u32(&entry, &q->sequence);
                    break;
                case 14:
                    q->last = TRUE;
                    break;
            }
        }
        cli_tlv_entry_free(&entry);
    }
    return valid && (q->length < 0 || q->length <= (q->address.family == AF_INET ? 32 : 128));
}

/* 单个 IP 匹配所有覆盖它的前缀，指定长度时只保留该长度的网络。 */
static gboolean matches(const prefix_query_t *q, const lldp_prefix_entry_t *e)
{
    if ((q->family && e->family != q->family) || (q->length >= 0 && q->length != e->length))
    {
        return FALSE;
    }
    net_addr_t addr = q->address;
    if (addr.family)
    {
        return addr.family == (e->family == 4 ? AF_INET : AF_INET6) &&
               net_addr_prefix_normalize(&addr, e->length) == 0 &&
               memcmp(&addr.u, e->addr, e->family == 4 ? 4u : 16u) == 0;
    }
    return TRUE;
}

static gint compare_prefix(gconstpointer a, gconstpointer b)
{
    const lldp_prefix_entry_t *left = a;
    const lldp_prefix_entry_t *right = b;
    if (left->family != right->family)
    {
        return left->family - right->family;
    }
    int cmp = memcmp(left->addr, right->addr, sizeof(left->addr));
    return cmp ? cmp : left->length - right->length;
}

static gint compare_neighbor(gconstpointer a, gconstpointer b)
{
    const prefix_view_t *left = a;
    const prefix_view_t *right = b;
    return (left->id > right->id) - (left->id < right->id);
}

static void show_table(GString *out, const prefix_query_t *q, GArray *views)
{
    g_array_sort(views, compare_neighbor);
    guint total = 0;
    guint ipv4 = 0;
    guint matched = 0;
    gsize header = out->len;
    GArray *rows = g_array_new(FALSE, FALSE, sizeof(lldp_prefix_entry_t));
    for (guint i = 0; i < views->len; ++i)
    {
        prefix_view_t *view = &g_array_index(views, prefix_view_t, i);
        g_array_set_size(rows, 0);
        for (guint j = 0; view->active && j < view->active->len; ++j)
        {
            const lldp_prefix_entry_t *e = &g_array_index(view->active, lldp_prefix_entry_t, j);
            total++;
            ipv4 += e->family == 4;
            if (matches(q, e))
            {
                g_array_append_val(rows, *e);
            }
        }
        g_clear_pointer(&view->active, g_array_unref);
        if (view->heading && (rows->len || q->neighbor))
        {
            g_string_append(out, view->heading);
        }
        g_free(view->heading);
        g_array_sort(rows, compare_prefix);
        matched += rows->len;
        for (guint j = 0; j < rows->len; j++)
        {
            char cidr[LLDP_PREFIX_TEXT_LEN];
            lldp_prefix_format(&g_array_index(rows, lldp_prefix_entry_t, j), cidr);
            g_string_append_printf(out, "%s\r\n", cidr);
        }
    }
    g_array_unref(rows);
    if (!q->export)
    {
        char summary[128];
        g_snprintf(summary, sizeof(summary), "Unreachable prefixes: %u (IPv4: %u, IPv6: %u)\r\nMatched: %u\r\n", total,
                   ipv4, total - ipv4, matched);
        g_string_insert(out, header, summary);
    }
}

static void show_identity(GString *out, const char *ifname, uint32_t id, const uint8_t *mac, const uint8_t *chassis,
                          uint16_t chassis_len, const uint8_t *port, uint16_t port_len)
{
    char chassis_text[3 * LLDP_ID_MAX_LEN + 1];
    char port_text[3 * LLDP_ID_MAX_LEN + 1];
    lldp_neighbor_id_text(chassis, chassis_len, chassis_text, sizeof(chassis_text));
    lldp_neighbor_id_text(port, port_len, port_text, sizeof(port_text));
    g_string_append_printf(out, "Neighbor ID: %u  Interface: %s\r\nChassis ID: %s  Port ID: %s\r\n", id, ifname,
                           chassis_text, port_text);
    g_string_append_printf(out, "Source MAC: %02x:%02x:%02x:%02x:%02x:%02x\r\n", mac[0], mac[1], mac[2], mac[3], mac[4],
                           mac[5]);
}

static void show_entries(GString *out, const char *label, const GArray *entries, gboolean flags)
{
    guint count = entries ? entries->len : 0u;
    g_string_append_printf(out, "%s: %u\r\n", label, count);
    for (guint i = 0; i < count; ++i)
    {
        const lldp_prefix_entry_t *e = &g_array_index(entries, lldp_prefix_entry_t, i);
        char cidr[LLDP_PREFIX_TEXT_LEN];
        lldp_prefix_format(e, cidr);
        g_string_append_printf(out, "  %s", cidr);
        if (flags)
        {
            g_string_append_printf(out, " W=%u", e->withdraw);
        }
        g_string_append(out, "\r\n");
    }
}

static void show_time(GString *out, gint64 timestamp)
{
    GDateTime *dt = g_date_time_new_from_unix_utc(timestamp / G_USEC_PER_SEC);
    char *time = g_date_time_format(dt, "%Y-%m-%d %H:%M:%S");
    g_string_append_printf(out, "%s.%03d UTC", time, (int)(timestamp / 1000 % 1000));
    g_free(time);
    g_date_time_unref(dt);
}

static void show_record(GString *out, const prefix_query_t *q, const lldp_prefix_record_t *r)
{
    g_string_append_printf(out, "Sequence: %u  Outcome: %s\r\nReceived: ", r->seq, r->outcome);
    show_time(out, r->timestamp);
    g_string_append(out, "\r\n");
    show_identity(out, r->ifname, r->neighbor_id, r->source_mac, r->chassis_id.data, r->chassis_id.len, r->port_id.data,
                  r->port_id.len);
    if (r->reason)
    {
        g_string_append_printf(out, "Reason: %s\r\n", r->reason);
    }
    if (r->notice)
    {
        g_string_append_printf(out, "Notice: %s\r\n", r->notice);
    }
    if (r->present || q->last)
    {
        g_string_append_printf(out, "Type: %s  ", r->periodic ? "periodic" : "immediate");
        if (!q->last)
        {
            g_string_append_printf(out, "S=%u M=%u  ", r->start, r->more);
        }
    }
    g_string_append_printf(out, "Frames: %u\r\n", r->frames);
    show_entries(out, "Prefixes", r->entries, TRUE);
    if (!q->last)
    {
        show_entries(out, "Added", q->neighbor ? r->gained : r->added, FALSE);
        show_entries(out, "Removed", q->neighbor ? r->lost : r->removed, FALSE);
        if (r->raw)
        {
            gsize len;
            const uint8_t *frame = g_bytes_get_data(r->raw, &len);
            g_string_append(out, "Raw HEX: ");
            for (gsize i = 0; i < len; ++i)
            {
                g_string_append_printf(out, "%02x", frame[i]);
            }
            g_string_append(out, "\r\n");
        }
    }
}

static void show_history(GString *out, const prefix_query_t *q, const GQueue *history)
{
    for (const GList *link = history->head; link; link = link->next)
    {
        const lldp_prefix_record_t *r = link->data;
        if ((q->neighbor && q->neighbor != r->neighbor_id) || (q->sequence && q->sequence != r->seq))
        {
            continue;
        }
        if (q->sequence)
        {
            show_record(out, q, r);
            return;
        }
        if (!out->len)
        {
            g_string_append(out, "Seq    ID     Outcome    Received                     Interface  Detail\r\n");
        }
        g_string_append_printf(out, "%-6u %-6u %-10s ", r->seq, r->neighbor_id, r->outcome);
        show_time(out, r->timestamp);
        const GArray *added = q->neighbor ? r->gained : r->added;
        const GArray *removed = q->neighbor ? r->lost : r->removed;
        g_string_append_printf(out, " %-10s +%u -%u %s%s%s\r\n", r->ifname, added ? added->len : 0u,
                               removed ? removed->len : 0u, r->reason ? r->reason : "", r->notice ? " " : "",
                               r->notice ? r->notice : "");
    }
    if (!out->len)
    {
        g_string_append(out, q->sequence ? "Record not found\r\n" : "No prefix history\r\n");
    }
}

void lldp_prefix_show(GString *out, cli_tlv_parser_t *parser)
{
    if (!g_lldp_work_local)
    {
        g_string_append(out, "LLDP not running\r\n");
        return;
    }
    prefix_query_t q = {.length = -1};
    if (!parse_query(&q, parser))
    {
        g_string_append(out, "LLDP Error: Invalid address or prefix length\r\n");
        return;
    }
    lldp_worker_lock();
    const lldp_prefix_state_t *state = &g_lldp_work_local->prefixes;
    if (q.history)
    {
        show_history(out, &q, &state->history);
        lldp_worker_unlock();
        return;
    }

    GArray *views = g_array_new(FALSE, FALSE, sizeof(prefix_view_t));
    const lldp_neighbor_t *peer = NULL;
    const lldp_prefix_record_t *last = NULL;
    guint pending = 0;
    GHashTableIter it;
    gpointer value;
    g_hash_table_iter_init(&it, g_lldp_work_local->neighbors);
    while (g_hash_table_iter_next(&it, NULL, &value))
    {
        const lldp_neighbor_t *n = value;
        if (q.neighbor && q.neighbor != n->id)
        {
            continue;
        }
        pending += n->prefixes.pending_frames;
        if (n->prefixes.last && (!last || state->sequence - n->prefixes.last->seq < state->sequence - last->seq))
        {
            last = n->prefixes.last;
        }
        /* 生效数组以整表替换，持有引用后可在锁外筛选。不同邻居的相同 CIDR 分别保留。 */
        if (!q.last && (q.neighbor || (n->prefixes.active && n->prefixes.active->len)))
        {
            prefix_view_t view = {.id = n->id};
            if (n->prefixes.active)
            {
                view.active = g_array_ref(n->prefixes.active);
            }
            if (!q.export)
            {
                GString *heading = g_string_new("\r\n");
                show_identity(heading, n->ifname, n->id, n->source_mac, n->chassis_id, n->chassis_len, n->port_id,
                              n->port_len);
                g_string_append_printf(heading, "System name: %s\r\n", n->system_name[0] ? n->system_name : "-");
                view.heading = g_string_free(heading, FALSE);
            }
            g_array_append_val(views, view);
        }
        if (q.neighbor)
        {
            peer = n;
            break;
        }
    }

    if (!q.export)
    {
        if (q.neighbor && !peer)
        {
            g_string_append_printf(out, "Neighbor %u offline\r\n", q.neighbor);
        }
        else if (!last)
        {
            g_string_append(out, "Waiting for a complete update\r\n");
        }
        if (last && !q.last)
        {
            g_string_append_printf(out, "Last complete update: #%u from neighbor %u at ", last->seq, last->neighbor_id);
            show_time(out, last->timestamp);
            g_string_append(out, "\r\n");
        }
        g_string_append_printf(out, "Pending frames: %u\r\n", pending);
        const char *warning = q.neighbor ? (peer ? peer->prefixes.warning : NULL) : state->warning;
        if (warning)
        {
            g_string_append_printf(out, "Warning: %s\r\n", warning);
        }
    }
    if (q.last && last)
    {
        show_record(out, &q, last);
    }
    lldp_worker_unlock();
    if (!q.last)
    {
        show_table(out, &q, views);
    }
    g_array_unref(views);
}
