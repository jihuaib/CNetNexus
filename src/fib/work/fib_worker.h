/**
 * @file   fib_worker.h
 * @brief  FIB worker 线程：epoll 事件循环与业务命令队列
 */
#ifndef FIB_WORKER_H
#define FIB_WORKER_H

#include <glib.h>
#include <pthread.h>

#include "dev.h"
#include "fib_rib.h"

typedef enum fib_worker_cmd_type
{
    FIB_WORKER_CMD_ROUTE_UPSERT = 1,
    FIB_WORKER_CMD_ROUTE_DELETE = 2,
    FIB_WORKER_CMD_TUNNEL_UPSERT = 3,
    FIB_WORKER_CMD_TUNNEL_DELETE = 4,
    FIB_WORKER_CMD_ILM_UPSERT = 5,
    FIB_WORKER_CMD_ILM_DELETE = 6,
    FIB_WORKER_CMD_SHOW_CLI = 7,
    FIB_WORKER_CMD_SHUTDOWN = 8,
    FIB_WORKER_CMD_VRF_EVENT = 9,
    FIB_WORKER_CMD_NEXTHOP_UPSERT = 10,
    FIB_WORKER_CMD_NEXTHOP_DELETE = 11,
    FIB_WORKER_CMD_SRV6_LOCALSID_UPSERT = 12,
    FIB_WORKER_CMD_SRV6_LOCALSID_DELETE = 13,
} fib_worker_cmd_type_t;

typedef struct fib_work_local
{
    fib_rib_t *rib;
    int epoll_fd;
    volatile int running;
    pthread_t thread;
    int cmd_eventfd;
    GAsyncQueue *cmd_queue;
} fib_work_local_t;

extern fib_work_local_t *g_fib_work_local;

int fib_worker_prepare(void);
int fib_worker_launch(void);
/** prepare 成功后即可投递。成功时 worker 接管消息，失败时调用方仍负责释放。 */
int fib_worker_post(fib_worker_cmd_type_t type, dev_ipc_message_t *msg);
/** 向带 request_id 的 FIB 请求返回 ACK；request_id=0 时无操作。 */
void fib_worker_send_ack(const dev_ipc_message_t *req, int32_t result);
void fib_worker_shutdown(void);

#endif /* FIB_WORKER_H */
