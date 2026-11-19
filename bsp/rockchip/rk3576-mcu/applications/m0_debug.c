// SPDX-License-Identifier: BSD-3-Clause
#include <rtthread.h>
#include <rthw.h>
#include <msh.h>
#include "amp_shm.h"
#include "m0_debug.h"

#define BASE 0x27900000u
static struct m0dbg_info *const info = (void *)(BASE + M0DBG_INFO);
static const struct m0dbg_cmd *const cmd = (void *)(BASE + AMP_HOST_OFFSET + M0DBG_CMD);
static char *const ring = (void *)(BASE + AMP_HOST_OFFSET + M0DBG_LOG);
AMP_ASSERT(M0DBG_INFO + sizeof(*info) <= AMP_HOST_OFFSET, "info overflow");
AMP_ASSERT(M0DBG_CMD + sizeof(*cmd) <= M0DBG_LOG, "log overlap");
AMP_ASSERT(AMP_HOST_OFFSET + M0DBG_LOG + M0DBG_BYTES <= AMP_WINDOW_SIZE, "log overflow");
AMP_ASSERT(M0DBG_LINE <= FINSH_CMD_SIZE, "MSH command size");
static console_hook previous_hook;

/* Single-core M0: serialize thread and IRQ writers only for the bounded copy.
 * Odd revision means a chunk is in flight; publish the even revision last. */
static int mirror(const char *s, int flush)
{
    if (s && *s) {
        uint32_t n = rt_strlen(s);
        rt_base_t irq = rt_hw_interrupt_disable();
        uint32_t rev = info->revision, pos = info->end % M0DBG_BYTES;
        uint32_t first = M0DBG_BYTES - pos;
        uint32_t lost = info->kept + n > M0DBG_BYTES ? info->kept + n - M0DBG_BYTES : 0;
        if (first > n) first = n;
        rpshm_store(&info->revision, rev + 1);
        rt_memcpy(ring + pos, s, first);
        if (n > first) rt_memcpy(ring, s + first, n - first);
        info->kept += n - lost;
        if (UINT32_MAX - info->evicted < lost) info->evicted = UINT32_MAX;
        else info->evicted += lost;
        info->end += n;
        rpshm_store(&info->revision, rev + 2);
        rt_hw_interrupt_enable(irq);
    }
    return previous_hook ? previous_hook(s, flush) : 0; /* retain UART5 */
}
static int log_init(void)
{
    uint32_t boot = info->magic == M0DBG_MAGIC ? info->boot + 1 : 1;
    rpshm_store(&info->magic, 0);
    info->boot = boot;
    info->revision = info->end = info->kept = info->evicted = info->ready = 0;
    info->ack = rpshm_load(&cmd->request); /* never replay retained commands */
    info->result = 0;
    rpshm_store(&info->magic, M0DBG_MAGIC);
    previous_hook = rt_console_set_output_hook(mirror);
    return RT_EOK;
}
INIT_BOARD_EXPORT(log_init);

static void worker(void *unused)
{
    (void)unused;
#ifdef LBC_AMP_BENCH
    rpshm_store(&info->ready, 1u); /* independent producer must also be idle */
#else
    rpshm_store(&info->ready, M0DBG_READY_CONSOLE_ONLY);
#endif
    for (;;) {
        uint32_t req = rpshm_load(&cmd->request);
        if (req != info->ack) {
            char line[M0DBG_LINE];
            int rc = -RT_EINVAL;
            if (rpshm_load(&cmd->boot) == info->boot) {
                rt_memcpy(line, cmd->line, sizeof(line));
                line[sizeof(line)-1] = '\0';
                rc = msh_exec(line, rt_strlen(line));
            }
            info->result = rc;
            rpshm_store(&info->ack, req);
        }
        rt_thread_mdelay(20);
    }
}
static int command_init(void)
{
    rt_thread_t t = rt_thread_create("m0ctl", worker, RT_NULL, FINSH_THREAD_STACK_SIZE,
                                     FINSH_THREAD_PRIORITY, 5);
    return t ? rt_thread_startup(t) : -RT_ENOMEM;
}
INIT_APP_EXPORT(command_init);
