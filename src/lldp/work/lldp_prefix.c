/**
 * @file   lldp_prefix.c
 * @brief  接收 NVIDIA LLDP 不可达前缀通告，仅维护 LLDP 运行态
 * @author Codex
 * @date   2026/12/28
 */
#include "lldp_prefix.h"

#include <arpa/inet.h>
#include <string.h>

#include "lldp_worker.h"
#include "log.h"

void lldp_prefix_format(const lldp_prefix_entry_t *entry, char text[LLDP_PREFIX_TEXT_LEN])
{
    char addr[INET6_ADDRSTRLEN];
    inet_ntop(entry->family == 4 ? AF_INET : AF_INET6, entry->addr, addr, sizeof(addr));
    g_snprintf(text, LLDP_PREFIX_TEXT_LEN, "%s/%u", addr, entry->length);
}

/* W 是操作，不是 CIDR 键的一部分。解码器已归零主机位和 IPv4 地址后的字节。 */
static guint prefix_hash(gconstpointer key)
{
    const lldp_prefix_entry_t *p = key;
    guint hash = p->family * 131u + p->length;
    for (size_t i = 0; i < sizeof(p->addr); i++)
    {
        hash = hash * 33u + p->addr[i];
    }
    return hash;
}

static gboolean prefix_equal(gconstpointer a, gconstpointer b)
{
    const lldp_prefix_entry_t *x = a;
    const lldp_prefix_entry_t *y = b;
    return x->family == y->family && x->length == y->length && !memcmp(x->addr, y->addr, sizeof(x->addr));
}

static GArray *prefix_array(void)
{
    return g_array_new(FALSE, FALSE, sizeof(lldp_prefix_entry_t));
}

static void free_record(gpointer data)
{
    lldp_prefix_record_t *r = data;
    g_clear_pointer(&r->raw, g_bytes_unref);
    g_clear_pointer(&r->entries, g_array_unref);
    g_clear_pointer(&r->added, g_array_unref);
    g_clear_pointer(&r->removed, g_array_unref);
    g_clear_pointer(&r->gained, g_array_unref);
    g_clear_pointer(&r->lost, g_array_unref);
    g_free(r);
}

void lldp_prefix_init(lldp_prefix_state_t *state)
{
    *state = (lldp_prefix_state_t){0};
    state->references = g_hash_table_new_full(prefix_hash, prefix_equal, g_free, NULL);
    g_queue_init(&state->history);
}

void lldp_prefix_cleanup(lldp_prefix_state_t *state)
{
    g_queue_clear_full(&state->history, free_record);
    g_clear_pointer(&state->references, g_hash_table_destroy);
}

static void finish_pending(lldp_prefix_port_t *port)
{
    g_clear_pointer(&port->changes, g_array_unref);
    port->pending_frames = 0;
    port->deadline_msec = 0;
}

void lldp_prefix_port_cleanup(lldp_prefix_port_t *port)
{
    finish_pending(port);
    g_clear_pointer(&port->active, g_array_unref);
    g_clear_pointer(&port->last, free_record);
    port->warning = NULL;
}

static lldp_prefix_record_t *record_event(lldp_prefix_state_t *state, const lldp_neighbor_t *n,
                                          const lldp_prefix_update_t *update, const lldp_rx_frame_t *frame)
{
    lldp_prefix_record_t *r = g_new0(lldp_prefix_record_t, 1);
    if (++state->sequence == 0)
    {
        ++state->sequence;
    }
    r->seq = state->sequence;
    r->timestamp = frame && frame->timestamp ? frame->timestamp : g_get_real_time();
    r->neighbor_id = n->id;
    g_strlcpy(r->ifname, n->ifname, sizeof(r->ifname));
    r->chassis_id.subtype = n->chassis_subtype;
    r->chassis_id.len = n->chassis_len;
    memcpy(r->chassis_id.data, n->chassis_id, n->chassis_len);
    r->port_id.subtype = n->port_subtype;
    r->port_id.len = n->port_len;
    memcpy(r->port_id.data, n->port_id, n->port_len);
    memcpy(r->source_mac, frame && frame->len >= 12 ? frame->data + 6 : n->source_mac, sizeof(r->source_mac));
    r->frames = n->prefixes.pending_frames;
    if (frame)
    {
        r->raw = g_bytes_new(frame->data, frame->len);
    }
    if (update)
    {
        r->notice = update->notice;
        r->present = update->present;
        r->periodic = update->periodic;
        r->start = update->start;
        r->more = update->more;
        r->entries = g_array_append_vals(prefix_array(), update->entries, update->count);
        if (g_log_level == LOG_LEVEL_DEBUG)
        {
            for (size_t i = 0; i < update->count; i++)
            {
                char cidr[LLDP_PREFIX_TEXT_LEN];
                lldp_prefix_format(&update->entries[i], cidr);
                LOG_DEBUG("LLDP NVIDIA: %s neighbor=%u seq=%u prefix=%s W=%u", n->ifname, n->id, r->seq, cidr,
                          update->entries[i].withdraw);
            }
        }
    }
    g_queue_push_head(&state->history, r);
    if (state->history.length > LLDP_PREFIX_HISTORY_LIMIT)
    {
        free_record(g_queue_pop_tail(&state->history));
    }
    return r;
}

static void discard(lldp_prefix_state_t *state, lldp_neighbor_t *n, lldp_prefix_record_t *r, const char *reason,
                    gboolean timeout)
{
    r->outcome = timeout ? "timeout" : "discarded";
    r->reason = reason;
    state->discarded++;
    state->timeouts += timeout;
    n->prefixes.warning = state->warning = reason;
    LOG_WARN("LLDP NVIDIA: %s neighbor=%u frames=%u: %s", n->ifname, n->id, r->frames, reason);
    finish_pending(&n->prefixes);
}

void lldp_prefix_expire(lldp_prefix_state_t *state, lldp_neighbor_t *n, uint64_t now)
{
    if (n->prefixes.pending_frames && now >= n->prefixes.deadline_msec)
    {
        discard(state, n, record_event(state, n, NULL, NULL), "Reassembly timeout", TRUE);
    }
}

void lldp_prefix_invalid(lldp_prefix_state_t *state, lldp_neighbor_t *n, const lldp_prefix_update_t *update,
                         const lldp_rx_frame_t *frame)
{
    if (n->prefixes.pending_frames || update->error)
    {
        discard(state, n, record_event(state, n, update, frame),
                update->error ? update->error : "Malformed LLDPDU during reassembly", FALSE);
    }
}

static guint refs(const lldp_prefix_state_t *state, const lldp_prefix_entry_t *p)
{
    return GPOINTER_TO_UINT(g_hash_table_lookup(state->references, p));
}

static void adjust_refs(lldp_prefix_state_t *state, const GArray *entries, gboolean add)
{
    for (guint i = 0; i < entries->len; i++)
    {
        const lldp_prefix_entry_t *p = &g_array_index(entries, lldp_prefix_entry_t, i);
        guint count = refs(state, p);
        if (!add && count == 1)
        {
            g_hash_table_remove(state->references, p);
        }
        else
        {
            g_hash_table_replace(state->references, g_memdup2(p, sizeof(*p)),
                                 GUINT_TO_POINTER(add ? count + 1 : count - 1));
        }
        if (g_log_level == LOG_LEVEL_DEBUG)
        {
            char text[LLDP_PREFIX_TEXT_LEN];
            lldp_prefix_format(p, text);
            LOG_DEBUG("LLDP NVIDIA: %s %s", add ? "added" : "removed", text);
        }
    }
}

/* 先计算本邻居和所有邻居并集的差量。容量检查成功前不修改任何已生效的前缀。 */
static gboolean replace_prefixes(lldp_prefix_state_t *state, lldp_prefix_port_t *port, GHashTable *index,
                                 lldp_prefix_record_t *r)
{
    GArray *changes = port->changes;
    gboolean reconcile4 = !changes || !changes->len;
    gboolean reconcile6 = reconcile4;
    for (guint i = 0; port->periodic && changes && i < changes->len; i++)
    {
        const lldp_prefix_entry_t *p = &g_array_index(changes, lldp_prefix_entry_t, i);
        reconcile4 |= p->family == 4;
        reconcile6 |= p->family == 6;
    }

    GArray *next = prefix_array();
    GArray *gained = prefix_array();
    GArray *lost = prefix_array();
    GArray *added = prefix_array();
    GArray *removed = prefix_array();
    for (guint i = 0; port->active && i < port->active->len; i++)
    {
        const lldp_prefix_entry_t *p = &g_array_index(port->active, lldp_prefix_entry_t, i);
        const lldp_prefix_entry_t *change = index ? g_hash_table_lookup(index, p) : NULL;
        gboolean drop = change ? change->withdraw : (p->family == 4 ? reconcile4 : reconcile6);
        if (change)
        {
            g_hash_table_remove(index, p);
        }
        if (drop)
        {
            g_array_append_val(lost, *p);
            if (refs(state, p) == 1)
            {
                g_array_append_val(removed, *p);
            }
        }
        else
        {
            g_array_append_val(next, *p);
        }
    }
    /* 索引中剩下的条目都不在原表里。 */
    for (guint i = 0; changes && i < changes->len; i++)
    {
        const lldp_prefix_entry_t *p = &g_array_index(changes, lldp_prefix_entry_t, i);
        if (!p->withdraw && g_hash_table_contains(index, p))
        {
            g_array_append_val(next, *p);
            g_array_append_val(gained, *p);
            if (!refs(state, p))
            {
                g_array_append_val(added, *p);
            }
        }
    }
    if (g_hash_table_size(state->references) - removed->len + added->len > LLDP_PREFIX_LIMIT)
    {
        g_array_unref(next);
        g_array_unref(gained);
        g_array_unref(lost);
        g_array_unref(added);
        g_array_unref(removed);
        return FALSE;
    }
    r->gained = gained;
    r->lost = lost;
    r->added = added;
    r->removed = removed;
    adjust_refs(state, lost, FALSE);
    adjust_refs(state, gained, TRUE);
    g_clear_pointer(&port->active, g_array_unref);
    port->active = next;
    state->warning = port->warning = NULL;

    if (gained->len || lost->len || !r->periodic)
    {
        LOG_INFO("LLDP NVIDIA: %s neighbor=%u frames=%u added=%u removed=%u total=%u", r->ifname, r->neighbor_id,
                 r->frames, gained->len, lost->len, next->len);
    }
    return TRUE;
}

void lldp_prefix_reset(lldp_prefix_state_t *state, lldp_neighbor_t *n, const char *reason, const lldp_rx_frame_t *frame)
{
    lldp_prefix_port_t *port = &n->prefixes;
    if (!port->last && !port->pending_frames && !port->warning)
    {
        return;
    }
    lldp_prefix_record_t *r = record_event(state, n, NULL, frame);
    r->outcome = "reset";
    r->reason = reason;
    state->resets++;
    finish_pending(port);
    replace_prefixes(state, port, NULL, r);
    lldp_prefix_port_cleanup(port);
}

/* 合并分片时按首次出现顺序去重。先追加再建索引，避免 GArray 扩容使键指针失效。 */
static gboolean merge_changes(GArray *changes, const lldp_prefix_update_t *update, GHashTable *index)
{
    g_array_append_vals(changes, update->entries, update->count);
    guint unique = 0;
    for (guint i = 0; i < changes->len; i++)
    {
        lldp_prefix_entry_t *p = &g_array_index(changes, lldp_prefix_entry_t, i);
        const lldp_prefix_entry_t *prev = g_hash_table_lookup(index, p);
        if (prev)
        {
            if (prev->withdraw != p->withdraw)
            {
                return FALSE;
            }
            continue;
        }
        lldp_prefix_entry_t *dest = &g_array_index(changes, lldp_prefix_entry_t, unique);
        *dest = *p;
        g_hash_table_insert(index, dest, dest);
        unique++;
    }
    g_array_set_size(changes, unique);
    return TRUE;
}

void lldp_prefix_receive(lldp_prefix_state_t *state, lldp_neighbor_t *n, const lldp_prefix_update_t *update,
                         uint64_t now, uint32_t timeout_sec, const lldp_rx_frame_t *frame)
{
    lldp_prefix_port_t *port = &n->prefixes;
    lldp_prefix_expire(state, n, now);
    if (!update->present && !update->notice)
    {
        return;
    }
    if (update->notice)
    {
        LOG_WARN("LLDP NVIDIA: %s neighbor=%u: %s", n->ifname, n->id, update->notice);
    }
    if (update->start)
    {
        if (port->pending_frames)
        {
            discard(state, n, record_event(state, n, NULL, NULL), "New start supersedes incomplete update", FALSE);
        }
        port->changes = prefix_array();
        port->periodic = update->periodic;
        port->deadline_msec = now + (uint64_t)timeout_sec * 1000;
    }

    lldp_prefix_record_t *r = record_event(state, n, update, frame);
    if (!update->present || !port->changes || port->periodic != update->periodic)
    {
        const char *reason = !update->present ? "No valid NVIDIA update"
                             : !port->changes ? "Missing start fragment"
                                              : "Inconsistent update type";
        discard(state, n, r, reason, FALSE);
        return;
    }
    r->frames = ++port->pending_frames;
    if (update->more && r->frames >= LLDP_PREFIX_MAX_FRAMES)
    {
        discard(state, n, r, "Reassembly exceeds 5 frames", FALSE);
        return;
    }

    GHashTable *index = g_hash_table_new(prefix_hash, prefix_equal);
    LOG_DEBUG("LLDP NVIDIA: %s neighbor=%u frame=%u periodic=%u S=%u M=%u prefixes=%zu deadline=%" G_GUINT64_FORMAT,
              n->ifname, n->id, r->frames, r->periodic, r->start, r->more, update->count, port->deadline_msec);
    if (!merge_changes(port->changes, update, index))
    {
        discard(state, n, r, "Conflicting W flags across fragments", FALSE);
    }
    else if (update->more)
    {
        r->outcome = "pending";
        r->reason = "Waiting for next fragment";
    }
    else if (!port->periodic && !port->changes->len && port->pending_frames != 1)
    {
        discard(state, n, r, "Empty immediate update must be a single frame", FALSE);
    }
    else if (!replace_prefixes(state, port, index, r))
    {
        discard(state, n, r, "Unreachable prefix capacity exceeded (4096)", FALSE);
    }
    else
    {
        r->outcome = "applied";
        r->reason = port->periodic ? "Periodic reconciliation" : port->changes->len ? "Immediate update" : "Flush";
        state->applied++;
        /* 最近完整更新独立于历史队列，历史滚动时也要保留。 */
        g_clear_pointer(&port->last, free_record);
        port->last = g_memdup2(r, sizeof(*r));
        port->last->entries = g_steal_pointer(&port->changes);
        port->last->raw = NULL;
        port->last->gained = port->last->lost = NULL;
        port->last->added = port->last->removed = NULL;
        finish_pending(port);
    }
    g_hash_table_destroy(index);
}
