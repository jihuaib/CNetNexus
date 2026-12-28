#include "fib_worker.h"

#include <errno.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include "errcode.h"
#include "fib.h"
#include "fib_main.h"
#include "fib_os.h"
#include "fib_show.h"
#include "log.h"
#include "mpls_config.h"
#include "vrf.h"

#define FIB_MAX_EPOLL_EVENTS 8

fib_work_local_t *g_fib_work_local = NULL;

static char g_fib_cmd_tag;

/* IPC 线程的生命周期长于 worker，投递锁不能随 worker 一起销毁。 */
static GMutex g_fib_post_lock;
static gboolean g_fib_accepting;

typedef struct fib_worker_cmd
{
    fib_worker_cmd_type_t type;
    dev_ipc_message_t *msg;
} fib_worker_cmd_t;

void fib_worker_send_ack(const dev_ipc_message_t *req, int32_t result)
{
    if (!req || req->request_id == 0)
    {
        return;
    }

    fib_msg_ack_t *ack = g_malloc0(sizeof(*ack));
    if (!ack)
    {
        return;
    }
    ack->result = result;

    dev_ipc_message_t *resp = dev_ipc_message_create(FIB_MSG_TYPE_ACK, DEV_MODULE_ID_FIB, req->src_module_id,
                                                     req->request_id, ack, sizeof(*ack), g_free);
    if (!resp)
    {
        g_free(ack);
        return;
    }
    dev_ipc_send_response(fib_local_ipc_ctx(), resp);
    dev_ipc_message_free(resp);
}

static void fib_worker_send_route_result(const dev_ipc_message_t *req, const fib_route_entry_t *entry, int32_t result,
                                         uint32_t op_msg_type)
{
    if (!req || !entry || req->src_module_id != DEV_MODULE_ID_ROUTE)
    {
        return;
    }

    fib_route_result_t *payload = g_malloc0(sizeof(*payload));
    if (!payload)
    {
        return;
    }
    payload->entry = *entry;
    payload->result = result;
    payload->op_msg_type = op_msg_type;

    dev_ipc_message_t *msg = dev_ipc_message_create(FIB_MSG_TYPE_ROUTE_RESULT, DEV_MODULE_ID_FIB, req->src_module_id, 0,
                                                    payload, sizeof(*payload), g_free);
    if (!msg)
    {
        g_free(payload);
        return;
    }
    (void)dev_ipc_send(fib_local_ipc_ctx(), req->src_module_id, msg);
    dev_ipc_message_free(msg);
}

static void fib_worker_cmd_destroy(fib_worker_cmd_t *cmd)
{
    if (!cmd)
    {
        return;
    }
    if (cmd->msg)
    {
        dev_ipc_message_free(cmd->msg);
    }
    g_free(cmd);
}

static void fib_signal_cmd_event(void)
{
    if (!g_fib_work_local || g_fib_work_local->cmd_eventfd < 0)
    {
        return;
    }

    uint64_t one = 1;
    if (write(g_fib_work_local->cmd_eventfd, &one, sizeof(one)) != (ssize_t)sizeof(one))
    {
        if (errno != EAGAIN && errno != EWOULDBLOCK)
        {
            LOG_PERROR("FIB: cmd eventfd write failed");
        }
    }
}

/* 仅供持有投递锁的生产者或已停止接收新消息的关停线程调用。 */
static void fib_worker_cmd_enqueue(fib_worker_cmd_type_t type, dev_ipc_message_t *msg)
{
    fib_worker_cmd_t *cmd = g_new0(fib_worker_cmd_t, 1);
    cmd->type = type;
    cmd->msg = msg;
    g_async_queue_push(g_fib_work_local->cmd_queue, cmd);
    fib_signal_cmd_event();
}

static int fib_worker_prepare_os(void)
{
    nn_mpls_config_t cfg;
    if (nn_mpls_config_load(&cfg) != ERRCODE_SUCCESS)
    {
        LOG_ERROR("FIB: failed to load MPLS config for kernel programming");
        return ERRCODE_FAIL;
    }

    if (fib_os_mpls_configure(cfg.linux_platform_labels, cfg.linux_mpls_input) != ERRCODE_SUCCESS)
    {
        LOG_WARN("FIB: MPLS kernel setup failed; continuing startup without MPLS forwarding");
    }

    if (fib_os_srv6_configure() != ERRCODE_SUCCESS)
    {
        LOG_WARN("FIB: SRv6 kernel setup failed; LocalSID programming will remain fail-closed");
    }

    return ERRCODE_SUCCESS;
}

static int tunnel_ready(const fib_tunnel_entry_t *tunnel)
{
    /* 隧道就绪 = 状态 up + relay 地址有效。不再要求 label_count>0：
     * inter-AS Option A 的 BGP 邻接假隧道（label-less）以纯 IP 转发到直连 PE，无 MPLS 标签栈，
     * 同样可下刷 OS（见 fib_os_route_install_tunnel 的 label_count==0 分支）。 */
    return tunnel && tunnel->state && (tunnel->relay_addr.family == AF_INET || tunnel->relay_addr.family == AF_INET6);
}

static int nexthop_ready(const fib_nexthop_entry_t *nh)
{
    if (!nh || !nh->state)
    {
        return 0;
    }
    if (nh->nh_type == FIB_NH_TYPE_BLACKHOLE)
    {
        return 1;
    }
    return nh->gateway_addr.family == AF_INET || nh->gateway_addr.family == AF_INET6 || nh->out_ifindex != 0;
}

static int fib_reconcile_route(fib_route_state_t *route_state)
{
    if (!route_state || !g_fib_work_local || !g_fib_work_local->rib)
    {
        return ERRCODE_FAIL;
    }

    const fib_route_entry_t *route = &route_state->entry;
    if ((route->flags & FIB_ROUTE_FLAG_SKIP_OS) != 0)
    {
        route_state->installed = 0u;
        return ERRCODE_SUCCESS;
    }

    int rc = ERRCODE_FAIL;
    if (route->nh_type == FIB_NH_TYPE_IP || route->nh_type == FIB_NH_TYPE_BLACKHOLE ||
        route->nh_type == FIB_NH_TYPE_SRV6)
    {
        /* nexthop 对象化：路由必须等 ROUTE 下刷对应 nexthop 对象就绪后才下 OS。
         * nexthop_id==0 时退回内联 nexthop（兼容/防御路径）。 */
        if (route->nexthop_id != 0)
        {
            fib_nexthop_state_t *nh = fib_rib_nexthop_lookup(g_fib_work_local->rib, route->nexthop_id);
            if (!nh || !nexthop_ready(&nh->entry))
            {
                if (route_state->installed)
                {
                    int withdraw_rc = fib_os_route_withdraw(route);
                    if (withdraw_rc != ERRCODE_SUCCESS)
                    {
                        return withdraw_rc;
                    }
                    route_state->installed = 0u;
                }
                LOG_DEBUG("FIB: route pending nexthop=%u", route->nexthop_id);
                return ERRCODE_SUCCESS;
            }

            /* 用 nexthop 对象的网关/出接口/类型构造一份临时条目下发 OS */
            fib_route_entry_t resolved = *route;
            if (route->nh_type != FIB_NH_TYPE_SRV6)
            {
                resolved.nh_type = nh->entry.nh_type;
            }
            resolved.out_ifindex = nh->entry.out_ifindex;
            resolved.nexthop_addr = nh->entry.gateway_addr;
            rc = (route->nh_type == FIB_NH_TYPE_SRV6) ? fib_os_route_install_srv6(&resolved)
                                                      : fib_os_route_install_ip(&resolved);
        }
        else
        {
            rc = (route->nh_type == FIB_NH_TYPE_SRV6) ? fib_os_route_install_srv6(route)
                                                      : fib_os_route_install_ip(route);
        }
    }
    else if (route->nh_type == FIB_NH_TYPE_TUNNEL)
    {
        fib_tunnel_state_t *tun = fib_rib_tunnel_lookup(g_fib_work_local->rib, route->tunnel_id);
        if (!tun || !tunnel_ready(&tun->entry))
        {
            if (route_state->installed)
            {
                int withdraw_rc = fib_os_route_withdraw(route);
                if (withdraw_rc != ERRCODE_SUCCESS)
                {
                    return withdraw_rc;
                }
                route_state->installed = 0u;
            }
            LOG_DEBUG("FIB: route pending tunnel=%u", route->tunnel_id);
            return ERRCODE_SUCCESS;
        }
        rc = fib_os_route_install_tunnel(route, &tun->entry);
    }

    route_state->installed = (rc == ERRCODE_SUCCESS) ? 1u : 0u;
    return rc;
}

typedef struct fib_reconcile_tunnel_ctx
{
    uint32_t tunnel_id;
} fib_reconcile_tunnel_ctx_t;

static void fib_reconcile_tunnel_route_cb(gpointer key, gpointer value, gpointer user_data)
{
    (void)key;
    fib_route_state_t *route = (fib_route_state_t *)value;
    const fib_reconcile_tunnel_ctx_t *ctx = (const fib_reconcile_tunnel_ctx_t *)user_data;
    if (!route || !ctx || route->entry.nh_type != FIB_NH_TYPE_TUNNEL || route->entry.tunnel_id != ctx->tunnel_id)
    {
        return;
    }
    (void)fib_reconcile_route(route);
}

static void fib_reconcile_tunnel(uint32_t tunnel_id)
{
    fib_reconcile_tunnel_ctx_t ctx = {.tunnel_id = tunnel_id};
    fib_rib_foreach_route(g_fib_work_local ? g_fib_work_local->rib : NULL, fib_reconcile_tunnel_route_cb, &ctx);
}

typedef struct fib_reconcile_nexthop_ctx
{
    uint32_t nexthop_id;
} fib_reconcile_nexthop_ctx_t;

static void fib_reconcile_nexthop_route_cb(gpointer key, gpointer value, gpointer user_data)
{
    (void)key;
    fib_route_state_t *route = (fib_route_state_t *)value;
    const fib_reconcile_nexthop_ctx_t *ctx = (const fib_reconcile_nexthop_ctx_t *)user_data;
    if (!route || !ctx || route->entry.nexthop_id != ctx->nexthop_id)
    {
        return;
    }
    if (route->entry.nh_type != FIB_NH_TYPE_IP && route->entry.nh_type != FIB_NH_TYPE_BLACKHOLE &&
        route->entry.nh_type != FIB_NH_TYPE_SRV6)
    {
        return;
    }
    (void)fib_reconcile_route(route);
}

static void fib_reconcile_nexthop(uint32_t nexthop_id)
{
    fib_reconcile_nexthop_ctx_t ctx = {.nexthop_id = nexthop_id};
    fib_rib_foreach_route(g_fib_work_local ? g_fib_work_local->rib : NULL, fib_reconcile_nexthop_route_cb, &ctx);
}

static int fib_handle_route_upsert(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_route_entry_t))
    {
        fib_worker_send_ack(cmd ? cmd->msg : NULL, ERRCODE_FAIL);
        return ERRCODE_FAIL;
    }

    const fib_route_entry_t *entry = (const fib_route_entry_t *)cmd->msg->payload;
    fib_route_entry_t old_entry;
    uint8_t old_installed = 0u;
    fib_route_state_t *old_state = fib_rib_route_lookup(g_fib_work_local->rib, entry);
    gboolean had_old = old_state ? TRUE : FALSE;
    if (old_state)
    {
        old_entry = old_state->entry;
        old_installed = old_state->installed;
    }

    fib_route_state_t *state = fib_rib_route_upsert(g_fib_work_local->rib, entry);
    if (state && (entry->flags & FIB_ROUTE_FLAG_SKIP_OS) != 0)
    {
        if (old_state && old_installed)
        {
            int rc = fib_os_route_withdraw(&old_entry);
            if (rc != ERRCODE_SUCCESS)
            {
                /* 新 desired state 要求内核不再持有该路由；撤销失败时恢复
                 * 旧内存态并显式失败，不能把 stale kernel route 当作成功。 */
                state->entry = old_entry;
                state->installed = old_installed;
                fib_worker_send_route_result(cmd->msg, entry, rc, FIB_MSG_TYPE_ROUTE_UPSERT);
                fib_worker_send_ack(cmd->msg, rc);
                return rc;
            }
        }
        state->installed = 0u;
        fib_worker_send_ack(cmd->msg, ERRCODE_SUCCESS);
        return ERRCODE_SUCCESS;
    }

    int rc = state ? fib_reconcile_route(state) : ERRCODE_FAIL;
    if (rc != ERRCODE_SUCCESS)
    {
        if (had_old && state)
        {
            /* RTM_NEWROUTE CREATE|REPLACE 失败时，kernel 仍可能保留旧
             * incarnation。恢复旧 desired state，并按旧依赖重新 reconcile；
             * 后续 delete/replay 才会携带旧 OIF/NH identity，能够清理或
             * 重放实际仍在 kernel 中的路由。 */
            state->entry = old_entry;
            state->installed = old_installed;
            if (old_installed)
            {
                int restore_rc = fib_reconcile_route(state);
                if (restore_rc != ERRCODE_SUCCESS || !state->installed)
                {
                    LOG_ERROR("FIB: failed to restore previous route vrf=%u afi=%u safi=%u prefix-len=%u rc=%d",
                              old_entry.vrf_id, (unsigned)old_entry.afi, (unsigned)old_entry.safi,
                              (unsigned)old_entry.prefix_len, restore_rc);
                }
            }
        }
        fib_worker_send_route_result(cmd->msg, entry, rc, FIB_MSG_TYPE_ROUTE_UPSERT);
    }
    fib_worker_send_ack(cmd->msg, rc);
    return rc;
}

static int fib_handle_route_delete(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_route_entry_t))
    {
        fib_worker_send_ack(cmd ? cmd->msg : NULL, ERRCODE_FAIL);
        return ERRCODE_FAIL;
    }

    const fib_route_entry_t *entry = (const fib_route_entry_t *)cmd->msg->payload;
    fib_route_state_t *state = fib_rib_route_lookup(g_fib_work_local->rib, entry);
    const fib_route_entry_t *withdraw_entry = state ? &state->entry : entry;

    /* 先确认内核撤销，再删除 RIB state。即使 FIB 重启后 state 不存在，
     * 也发送幂等 DEL，防止内核仍留有旧 SRv6 encap/IP 路由。 */
    if ((withdraw_entry->flags & FIB_ROUTE_FLAG_SKIP_OS) == 0u)
    {
        int rc = fib_os_route_withdraw(withdraw_entry);
        if (rc != ERRCODE_SUCCESS)
        {
            fib_worker_send_ack(cmd->msg, rc);
            return rc;
        }
    }
    (void)fib_rib_route_delete(g_fib_work_local->rib, entry, NULL, NULL);
    fib_worker_send_ack(cmd->msg, ERRCODE_SUCCESS);
    return ERRCODE_SUCCESS;
}

static int fib_handle_tunnel_upsert(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_tunnel_entry_t))
    {
        return ERRCODE_FAIL;
    }

    const fib_tunnel_entry_t *entry = (const fib_tunnel_entry_t *)cmd->msg->payload;
    fib_tunnel_state_t *state = fib_rib_tunnel_upsert(g_fib_work_local->rib, entry);
    int rc = state ? ERRCODE_SUCCESS : ERRCODE_FAIL;
    if (rc == ERRCODE_SUCCESS)
    {
        fib_reconcile_tunnel(entry->tunnel_id);
    }
    fib_worker_send_ack(cmd->msg, rc);
    return rc;
}

static int fib_handle_tunnel_delete(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_tunnel_entry_t))
    {
        return ERRCODE_FAIL;
    }

    const fib_tunnel_entry_t *entry = (const fib_tunnel_entry_t *)cmd->msg->payload;
    (void)fib_rib_tunnel_delete(g_fib_work_local->rib, entry->tunnel_id);
    fib_reconcile_tunnel(entry->tunnel_id);
    fib_worker_send_ack(cmd->msg, ERRCODE_SUCCESS);
    return ERRCODE_SUCCESS;
}

static int fib_handle_nexthop_upsert(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_nexthop_entry_t))
    {
        return ERRCODE_FAIL;
    }

    const fib_nexthop_entry_t *entry = (const fib_nexthop_entry_t *)cmd->msg->payload;
    fib_nexthop_state_t *state = fib_rib_nexthop_upsert(g_fib_work_local->rib, entry);
    int rc = state ? ERRCODE_SUCCESS : ERRCODE_FAIL;
    if (rc == ERRCODE_SUCCESS)
    {
        fib_reconcile_nexthop(entry->nexthop_id);
    }
    fib_worker_send_ack(cmd->msg, rc);
    return rc;
}

static int fib_handle_nexthop_delete(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_nexthop_entry_t))
    {
        return ERRCODE_FAIL;
    }

    const fib_nexthop_entry_t *entry = (const fib_nexthop_entry_t *)cmd->msg->payload;
    (void)fib_rib_nexthop_delete(g_fib_work_local->rib, entry->nexthop_id);
    fib_reconcile_nexthop(entry->nexthop_id);
    fib_worker_send_ack(cmd->msg, ERRCODE_SUCCESS);
    return ERRCODE_SUCCESS;
}

static int fib_handle_ilm_upsert(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_ilm_entry_t))
    {
        return ERRCODE_FAIL;
    }

    const fib_ilm_entry_t *entry = (const fib_ilm_entry_t *)cmd->msg->payload;
    fib_ilm_entry_t old_entry;
    uint8_t old_installed = 0u;
    fib_ilm_state_t *old_state = fib_rib_ilm_lookup(g_fib_work_local->rib, entry->vrf_id, entry->in_label);
    if (old_state)
    {
        old_entry = old_state->entry;
        old_installed = old_state->installed;
    }

    fib_ilm_state_t *state = fib_rib_ilm_upsert(g_fib_work_local->rib, entry);
    int rc = state ? ERRCODE_SUCCESS : ERRCODE_FAIL;
    if (rc == ERRCODE_SUCCESS && old_state && old_installed)
    {
        (void)fib_os_ilm_withdraw(&old_entry);
        state->installed = 0u;
    }
    if (rc == ERRCODE_SUCCESS && entry->state)
    {
        rc = fib_os_ilm_install(entry);
        state->installed = (rc == ERRCODE_SUCCESS) ? 1u : 0u;
    }
    fib_worker_send_ack(cmd->msg, rc);
    return rc;
}

static int fib_handle_ilm_delete(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_ilm_entry_t))
    {
        return ERRCODE_FAIL;
    }

    fib_ilm_entry_t old_entry;
    uint8_t installed = 0u;
    const fib_ilm_entry_t *entry = (const fib_ilm_entry_t *)cmd->msg->payload;
    gboolean removed = fib_rib_ilm_delete(g_fib_work_local->rib, entry, &old_entry, &installed);
    if (removed && installed)
    {
        (void)fib_os_ilm_withdraw(&old_entry);
    }
    fib_worker_send_ack(cmd->msg, ERRCODE_SUCCESS);
    return ERRCODE_SUCCESS;
}

static int fib_reconcile_srv6_localsid(fib_srv6_localsid_state_t *state)
{
    if (!state)
    {
        return ERRCODE_FAIL;
    }
    const vrf_api_cache_entry_t *vrf = vrf_api_cache_lookup(state->entry.vrf_id);
    if (!vrf || vrf->os_state != VRF_OS_STATE_UP)
    {
        if (state->installed)
        {
            int withdraw_rc = fib_os_srv6_localsid_withdraw(&state->entry);
            if (withdraw_rc != ERRCODE_SUCCESS)
            {
                return withdraw_rc;
            }
            state->installed = 0u;
        }
        /* 保留 desired state 等 VRF 事件 reconcile，但显式 UPSERT 必须
         * 向 SRV6 返回依赖缺失；否则 BGP 会广告一个尚未安装的 SID。 */
        return ERRCODE_DEP_MISSING;
    }

    /* RTM_NEWROUTE 使用 CREATE|REPLACE，本身就是幂等重放。失败时保留
     * 先前 installed 认知，显式 delete 仍会无条件发送幂等 DEL。 */
    uint8_t was_installed = state->installed;
    int rc = fib_os_srv6_localsid_install(&state->entry);
    state->installed = (rc == ERRCODE_SUCCESS) ? 1u : was_installed;
    return rc;
}

static int fib_handle_srv6_localsid_upsert(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_srv6_localsid_entry_t))
    {
        fib_worker_send_ack(cmd ? cmd->msg : NULL, ERRCODE_FAIL);
        return ERRCODE_FAIL;
    }
    const fib_srv6_localsid_entry_t *entry = (const fib_srv6_localsid_entry_t *)cmd->msg->payload;
    /* LocalSID install 使用 RTM_NEWROUTE CREATE|REPLACE，同 SID 重放或变更
     * 都直接原子替换，不先 DEL，避免 DEL 成功而 NEW 失败的空窗。 */
    fib_srv6_localsid_state_t *old = fib_rib_srv6_localsid_lookup(g_fib_work_local->rib, &entry->sid);
    fib_srv6_localsid_entry_t old_entry;
    uint8_t old_installed = 0u;
    gboolean had_old = old ? TRUE : FALSE;
    if (old)
    {
        old_entry = old->entry;
        old_installed = old->installed;
    }
    fib_srv6_localsid_state_t *state = fib_rib_srv6_localsid_upsert(g_fib_work_local->rib, entry);
    int rc = state ? fib_reconcile_srv6_localsid(state) : ERRCODE_FAIL;
    if (rc != ERRCODE_SUCCESS && had_old && state)
    {
        /* REPLACE 失败时恢复旧 desired/installed 认知，并幂等重装旧项。
         * 这样下次 delete/replay 仍使用正确的 VRF/behavior。 */
        state->entry = old_entry;
        state->installed = 0u;
        if (old_installed)
        {
            int restore_rc = fib_os_srv6_localsid_install(&old_entry);
            state->installed = (restore_rc == ERRCODE_SUCCESS) ? 1u : 0u;
            if (restore_rc != ERRCODE_SUCCESS)
            {
                LOG_ERROR("FIB: failed to restore previous SRv6 LocalSID vrf=%u rc=%d", old_entry.vrf_id, restore_rc);
            }
        }
    }
    fib_worker_send_ack(cmd->msg, rc);
    return rc;
}

static int fib_handle_srv6_localsid_delete(fib_worker_cmd_t *cmd)
{
    if (!cmd || !cmd->msg || !cmd->msg->payload || cmd->msg->payload_len < sizeof(fib_srv6_localsid_entry_t))
    {
        fib_worker_send_ack(cmd ? cmd->msg : NULL, ERRCODE_FAIL);
        return ERRCODE_FAIL;
    }
    const fib_srv6_localsid_entry_t *entry = (const fib_srv6_localsid_entry_t *)cmd->msg->payload;
    fib_srv6_localsid_state_t *state = fib_rib_srv6_localsid_lookup(g_fib_work_local->rib, &entry->sid);
    /* 即使本地 state 不存在或 installed=false，也发送幂等 DEL：进程重启、
     * VRF 事件或早先 ACK 丢失都可能让内存状态落后于内核。 */
    const fib_srv6_localsid_entry_t *installed_entry = state ? &state->entry : entry;
    int rc = fib_os_srv6_localsid_withdraw(installed_entry);
    if (rc != ERRCODE_SUCCESS)
    {
        /* 保留内存 state，使调用方重试仍会真正撤销 kernel route。 */
        fib_worker_send_ack(cmd->msg, rc);
        return rc;
    }
    if (state)
    {
        state->installed = 0u;
    }
    (void)fib_rib_srv6_localsid_delete(g_fib_work_local->rib, entry, NULL, NULL);
    fib_worker_send_ack(cmd->msg, ERRCODE_SUCCESS);
    return ERRCODE_SUCCESS;
}

static void fib_reconcile_srv6_localsid_cb(gpointer key, gpointer value, gpointer user_data)
{
    (void)key;
    (void)user_data;
    (void)fib_reconcile_srv6_localsid((fib_srv6_localsid_state_t *)value);
}

static int fib_worker_dispatch_cmd(fib_worker_cmd_t *cmd)
{
    int stop = 0;

    switch (cmd->type)
    {
        case FIB_WORKER_CMD_ROUTE_UPSERT:
            (void)fib_handle_route_upsert(cmd);
            break;
        case FIB_WORKER_CMD_ROUTE_DELETE:
            (void)fib_handle_route_delete(cmd);
            break;
        case FIB_WORKER_CMD_TUNNEL_UPSERT:
            (void)fib_handle_tunnel_upsert(cmd);
            break;
        case FIB_WORKER_CMD_TUNNEL_DELETE:
            (void)fib_handle_tunnel_delete(cmd);
            break;
        case FIB_WORKER_CMD_ILM_UPSERT:
            (void)fib_handle_ilm_upsert(cmd);
            break;
        case FIB_WORKER_CMD_ILM_DELETE:
            (void)fib_handle_ilm_delete(cmd);
            break;
        case FIB_WORKER_CMD_NEXTHOP_UPSERT:
            (void)fib_handle_nexthop_upsert(cmd);
            break;
        case FIB_WORKER_CMD_NEXTHOP_DELETE:
            (void)fib_handle_nexthop_delete(cmd);
            break;
        case FIB_WORKER_CMD_SRV6_LOCALSID_UPSERT:
            (void)fib_handle_srv6_localsid_upsert(cmd);
            break;
        case FIB_WORKER_CMD_SRV6_LOCALSID_DELETE:
            (void)fib_handle_srv6_localsid_delete(cmd);
            break;
        case FIB_WORKER_CMD_SHOW_CLI:
            (void)fib_show_dispatch(cmd->msg);
            break;
        case FIB_WORKER_CMD_VRF_EVENT:
            vrf_api_cache_on_event(cmd->msg);
            fib_rib_foreach_srv6_localsid(g_fib_work_local->rib, fib_reconcile_srv6_localsid_cb, NULL);
            break;
        case FIB_WORKER_CMD_SHUTDOWN:
            g_fib_work_local->running = 0;
            stop = 1;
            break;
        default:
            LOG_WARN("FIB: unknown worker command %d", (int)cmd->type);
            break;
    }

    fib_worker_cmd_destroy(cmd);
    return stop;
}

static int fib_worker_drain_cmd_queue(void)
{
    uint64_t v;
    while (read(g_fib_work_local->cmd_eventfd, &v, sizeof(v)) > 0)
    {
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK)
    {
        LOG_PERROR("FIB: cmd eventfd read failed");
    }

    fib_worker_cmd_t *cmd = NULL;
    while ((cmd = g_async_queue_try_pop(g_fib_work_local->cmd_queue)) != NULL)
    {
        if (fib_worker_dispatch_cmd(cmd))
        {
            return 1;
        }
    }
    return 0;
}

static void *fib_worker_thread_fn(void *arg)
{
    (void)arg;
    pthread_setname_np(pthread_self(), "fib-worker");
    log_set_tag("fib");
    vrf_api_cache_init();

    struct epoll_event events[FIB_MAX_EPOLL_EVENTS];
    LOG_INFO("FIB: worker thread started");
    while (g_fib_work_local->running)
    {
        int n = epoll_wait(g_fib_work_local->epoll_fd, events, FIB_MAX_EPOLL_EVENTS, 1000);
        if (n < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            LOG_PERROR("FIB: epoll_wait failed");
            break;
        }

        for (int i = 0; i < n; ++i)
        {
            if (events[i].data.ptr == &g_fib_cmd_tag && fib_worker_drain_cmd_queue())
            {
                break;
            }
        }
    }

    LOG_INFO("FIB: worker thread stopped");
    vrf_api_cache_cleanup();
    return NULL;
}

int fib_worker_prepare(void)
{
    if (g_fib_work_local)
    {
        return ERRCODE_SUCCESS;
    }

    g_fib_work_local = g_malloc0(sizeof(*g_fib_work_local));
    if (!g_fib_work_local)
    {
        return ERRCODE_FAIL;
    }

    g_fib_work_local->epoll_fd = -1;
    g_fib_work_local->cmd_eventfd = -1;
    g_fib_work_local->rib = fib_rib_create();
    g_fib_work_local->cmd_queue = g_async_queue_new();
    g_fib_work_local->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    g_fib_work_local->cmd_eventfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (!g_fib_work_local->rib || !g_fib_work_local->cmd_queue || g_fib_work_local->epoll_fd < 0 ||
        g_fib_work_local->cmd_eventfd < 0)
    {
        fib_worker_shutdown();
        return ERRCODE_FAIL;
    }

    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = EPOLLIN;
    ev.data.ptr = &g_fib_cmd_tag;
    if (epoll_ctl(g_fib_work_local->epoll_fd, EPOLL_CTL_ADD, g_fib_work_local->cmd_eventfd, &ev) != 0)
    {
        fib_worker_shutdown();
        return ERRCODE_FAIL;
    }
    if (fib_worker_prepare_os() != ERRCODE_SUCCESS)
    {
        fib_worker_shutdown();
        return ERRCODE_FAIL;
    }

    /* IPC listener 启动后就可能收到路由，不能等到 launch 才允许入队。 */
    g_mutex_lock(&g_fib_post_lock);
    g_fib_accepting = TRUE;
    g_mutex_unlock(&g_fib_post_lock);
    return ERRCODE_SUCCESS;
}

int fib_worker_launch(void)
{
    if (!g_fib_work_local)
    {
        return ERRCODE_FAIL;
    }
    if (g_fib_work_local->running)
    {
        return ERRCODE_SUCCESS;
    }

    g_fib_work_local->running = 1;
    if (pthread_create(&g_fib_work_local->thread, NULL, fib_worker_thread_fn, NULL) != 0)
    {
        g_fib_work_local->running = 0;
        return ERRCODE_FAIL;
    }
    return ERRCODE_SUCCESS;
}

int fib_worker_post(fib_worker_cmd_type_t type, dev_ipc_message_t *msg)
{
    g_mutex_lock(&g_fib_post_lock);
    if (!g_fib_accepting)
    {
        g_mutex_unlock(&g_fib_post_lock);
        /* 失败时消息仍由调用方负责应答和释放。 */
        return ERRCODE_FAIL;
    }
    fib_worker_cmd_enqueue(type, msg);
    g_mutex_unlock(&g_fib_post_lock);
    return ERRCODE_SUCCESS;
}

void fib_worker_shutdown(void)
{
    if (!g_fib_work_local)
    {
        return;
    }

    /* 等待在途入队和 eventfd 唤醒完成，保证停止命令之后不再有新消息。 */
    g_mutex_lock(&g_fib_post_lock);
    g_fib_accepting = FALSE;
    g_mutex_unlock(&g_fib_post_lock);

    if (g_fib_work_local->running)
    {
        fib_worker_cmd_enqueue(FIB_WORKER_CMD_SHUTDOWN, NULL);
        pthread_join(g_fib_work_local->thread, NULL);
        g_fib_work_local->running = 0;
    }

    if (g_fib_work_local->cmd_queue)
    {
        fib_worker_cmd_t *cmd = NULL;
        while ((cmd = g_async_queue_try_pop(g_fib_work_local->cmd_queue)) != NULL)
        {
            fib_worker_cmd_destroy(cmd);
        }
        g_async_queue_unref(g_fib_work_local->cmd_queue);
    }
    if (g_fib_work_local->cmd_eventfd >= 0)
    {
        close(g_fib_work_local->cmd_eventfd);
    }
    if (g_fib_work_local->epoll_fd >= 0)
    {
        close(g_fib_work_local->epoll_fd);
    }
    fib_rib_destroy(g_fib_work_local->rib);
    fib_show_cleanup();
    g_free(g_fib_work_local);
    g_fib_work_local = NULL;
}
