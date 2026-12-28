/** 验证 FIB 停止接收后，晚到的撤路消息仍能由 IPC 线程释放。 */
#include <glib.h>

#include "errcode.h"
#include "fib.h"
#include "fib_main.h"
#include "fib_worker.h"
#include "mpls_config.h"

/* 使用真实的 worker、队列和 IPC 消息，跳过宿主机内核配置。 */
int __wrap_nn_mpls_config_load(nn_mpls_config_t *cfg)
{
    *cfg = (nn_mpls_config_t){0};
    return ERRCODE_SUCCESS;
}

int __wrap_fib_os_mpls_configure(uint32_t labels, gboolean input)
{
    (void)labels;
    (void)input;
    return ERRCODE_SUCCESS;
}

int __wrap_fib_os_srv6_configure(void)
{
    return ERRCODE_SUCCESS;
}

static GAsyncQueue *watched_queue;
static int released;

static void release_route(void *data)
{
    g_free(data);
    ++released;
}

static dev_ipc_message_t *route_delete(void)
{
    fib_route_entry_t *route = g_new0(fib_route_entry_t, 1);
    route->flags = FIB_ROUTE_FLAG_SKIP_OS;
    return dev_ipc_message_create(FIB_MSG_TYPE_ROUTE_DELETE, DEV_MODULE_ID_ROUTE, DEV_MODULE_ID_FIB, 0, route,
                                  sizeof(*route), release_route);
}

void __real_g_async_queue_unref(GAsyncQueue *queue);

void __wrap_g_async_queue_unref(GAsyncQueue *queue)
{
    if (queue == watched_queue)
    {
        /* 精确模拟最后一次排空后、释放队列前到达的 ROUTE_DELETE。 */
        watched_queue = NULL;
        g_assert_cmpint(released, ==, 1);
        fib_ipc_msg_handler(NULL, route_delete());
        g_assert_cmpint(released, ==, 2);
        g_assert_cmpint(g_async_queue_length(queue), ==, 0);
    }
    __real_g_async_queue_unref(queue);
}

static void check_shutdown(gboolean launch)
{
    released = 0;
    g_assert_cmpint(fib_worker_prepare(), ==, ERRCODE_SUCCESS);
    watched_queue = g_fib_work_local->cmd_queue;
    /* READY 之前的消息必须能先入队。 */
    g_assert_cmpint(fib_worker_post(FIB_WORKER_CMD_ROUTE_DELETE, route_delete()), ==, ERRCODE_SUCCESS);
    if (launch)
    {
        g_assert_cmpint(fib_worker_launch(), ==, ERRCODE_SUCCESS);
    }
    fib_worker_shutdown();
    g_assert_null(watched_queue);
    g_assert_null(g_fib_work_local);
    fib_ipc_msg_handler(NULL, route_delete());
    g_assert_cmpint(released, ==, 3);
}

int main(void)
{
    check_shutdown(TRUE);
    check_shutdown(FALSE);
    return 0;
}
