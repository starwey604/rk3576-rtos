/* SPDX-License-Identifier: BSD-3-Clause */
/* RPMsg transport bring-up. Dedicated endpoint; no CAN/timer ownership. */
#include <rtthread.h>
#include "rpmsg_lite.h"
#include "rpmsg_ns.h"
#include "rpmsg_platform.h"
#include "amp_shm.h"

extern uint32_t __linux_share_rpmsg_start__[];
static struct rpmsg_lite_instance *instance;
static struct rpmsg_lite_endpoint *endpoint;
static struct rt_semaphore received;
static uint32_t source, length;
static unsigned char message[496];
static volatile int pending;
static volatile uint32_t destination;
int amp_rpmsg_ready(void) { return endpoint && destination; }
int amp_rpmsg_publish(const struct amp_record *record)
{
    if (!amp_rpmsg_ready()) return -1;
    return rpmsg_lite_send(instance, endpoint, destination, (char *)record, sizeof(*record), RL_DONT_BLOCK);
}

static int32_t receive(void *payload, uint32_t len, uint32_t src, void *priv)
{
    (void)priv;
    if (pending || len > sizeof(message)) return RL_RELEASE;
    rt_memcpy(message, payload, len);
    source = src; destination = src; length = len; pending = 1;
    rt_sem_release(&received);
    return RL_RELEASE;
}
static void run(void *arg)
{
    (void)arg;
    /* Match live Linux DT: mailbox0 RX / mailbox3 TX, link-id 0x03. */
    instance = rpmsg_lite_remote_init(__linux_share_rpmsg_start__, 3, RL_NO_FLAGS);
    if (!instance) { rt_kprintf("amp-rpmsg: init failed\n"); return; }
    rpmsg_lite_wait_for_link_up(instance, 10);
    endpoint = rpmsg_lite_create_ept(instance, 0x3004, receive, RT_NULL);
    if (!endpoint) { rt_kprintf("amp-rpmsg: endpoint failed\n"); return; }
    int rc = rpmsg_ns_announce(instance, endpoint, "zenith-rpmsg-bench", RL_NS_CREATE);
    rt_kprintf("amp-rpmsg: announce %d\n", rc);
    while (1) {
        rt_sem_take(&received, RT_WAITING_FOREVER);
        rc = rpmsg_lite_send(instance, endpoint, source, message, length, RL_DONT_BLOCK);
        if (rc) rt_kprintf("amp-rpmsg: echo failed %d\n", rc);
        pending = 0;
    }
}
static int init(void)
{
    rt_sem_init(&received, "amp-rx", 0, RT_IPC_FLAG_FIFO);
    rt_thread_t thread = rt_thread_create("amp-rpmsg", run, RT_NULL, 2048, 19, 5);
    return thread ? rt_thread_startup(thread) : -RT_ENOMEM;
}
INIT_APP_EXPORT(init);
