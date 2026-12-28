/**
 * @file   lldp_prefix.h
 * @brief  NVIDIA LLDP 不可达前缀、分片重组与诊断记录
 * @author Codex
 * @date   2026/12/28
 */
#ifndef LLDP_PREFIX_H
#define LLDP_PREFIX_H

#include <glib.h>

#include "if.h"
#include "lldp_packet.h"

#define LLDP_PREFIX_LIMIT 4096u
#define LLDP_PREFIX_MAX_FRAMES 5u
#define LLDP_PREFIX_HISTORY_LIMIT 32u
#define LLDP_PREFIX_TEXT_LEN 51u

typedef struct lldp_rx_frame
{
    uint8_t data[2048];
    size_t len;
    gint64 timestamp; /* 内核收包时间，Unix 微秒 */
} lldp_rx_frame_t;

/* 各 GArray 均以 lldp_prefix_entry_t 为元素，NULL 表示空。 */
typedef struct lldp_prefix_record
{
    uint32_t seq;
    uint32_t neighbor_id;
    char ifname[IF_LOGICAL_NAME_MAX];
    lldp_id_t chassis_id;
    lldp_id_t port_id;
    uint8_t source_mac[6];
    gint64 timestamp;    /* Unix 微秒 */
    const char *outcome; /* applied, pending, discarded, timeout, reset */
    const char *reason;
    const char *notice;
    uint8_t present;
    uint8_t periodic;
    uint8_t start;
    uint8_t more;
    unsigned frames;
    GBytes *raw;
    GArray *entries; /* 本帧原始顺序，last 中为重组后的完整更新 */
    GArray *added;   /* 全局新增 */
    GArray *removed; /* 全局删除 */
    GArray *gained;  /* 邻居新增 */
    GArray *lost;    /* 邻居删除 */
} lldp_prefix_record_t;

typedef struct lldp_prefix_port
{
    GArray *active;
    unsigned pending_frames;
    uint8_t periodic;
    uint64_t deadline_msec;
    GArray *changes;
    lldp_prefix_record_t *last;
    const char *warning;
} lldp_prefix_port_t;

typedef struct lldp_prefix_state
{
    GHashTable *references; /* 键为 lldp_prefix_entry_t *，值为 GUINT_TO_POINTER(引用计数) */
    GQueue history;         /* lldp_prefix_record_t *，最新在队首 */
    uint32_t sequence;
    uint64_t applied;
    uint64_t discarded;
    uint64_t timeouts;
    uint64_t resets;
    const char *warning;
} lldp_prefix_state_t;

struct lldp_neighbor;

void lldp_prefix_format(const lldp_prefix_entry_t *entry, char text[LLDP_PREFIX_TEXT_LEN]);
void lldp_prefix_init(lldp_prefix_state_t *state);
void lldp_prefix_cleanup(lldp_prefix_state_t *state);
void lldp_prefix_port_cleanup(lldp_prefix_port_t *port);
void lldp_prefix_receive(lldp_prefix_state_t *state, struct lldp_neighbor *neighbor, const lldp_prefix_update_t *update,
                         uint64_t now, uint32_t timeout_sec, const lldp_rx_frame_t *frame);
void lldp_prefix_expire(lldp_prefix_state_t *state, struct lldp_neighbor *neighbor, uint64_t now);
void lldp_prefix_reset(lldp_prefix_state_t *state, struct lldp_neighbor *neighbor, const char *reason,
                       const lldp_rx_frame_t *frame);
void lldp_prefix_invalid(lldp_prefix_state_t *state, struct lldp_neighbor *neighbor, const lldp_prefix_update_t *update,
                         const lldp_rx_frame_t *frame);

#endif /* LLDP_PREFIX_H */
