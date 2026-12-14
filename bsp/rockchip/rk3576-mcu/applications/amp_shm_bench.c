/* SPDX-License-Identifier: BSD-3-Clause */
/* AMP control owner: synthetic and optional CAN loopback modes share TIMER10.
 * TIMER11 remains the free-running HAL clock. Optional RPMsg comparison uses
 * mailbox; CAN remains internal loopback without external devices. */
#include <rtthread.h>
#include <rthw.h>
#include "hal_base.h"
#include "timer-publisher.h"
#include "copy-m0.h"
#include "amp_can.h"
void amp_can_start(uint32_t command);
int amp_rpmsg_ready(void);
int amp_can_deferred_ready(void);
void amp_can_stop(void);
void amp_can_init_extension(void);

#define SHARED_BASE 0x27900000u
#define PUBLISH_HZ 500u
static struct amp_device *const dev = (struct amp_device *)SHARED_BASE;
static struct amp_host *const host = (struct amp_host *)(SHARED_BASE + AMP_HOST_OFFSET);
static uint32_t publish_period = PLL_INPUT_OSC_RATE / PUBLISH_HZ;
static uint32_t sequence, session, latest_ticks, fifo_ticks;
static uint64_t previous_tick;
static rt_thread_t control_thread;
/* Code-window diagnostic survives a broken shared-memory mapping: signature,
 * startup stage, thread-create success, first observed host command. */
volatile uint32_t amp_boot_diagnostic[4] = {0x41504d44u, 0, 0, 0};

static uint64_t ticks(void) { return HAL_GetSysTimerCount(); }
#include "research-m0.h"
static void publish_irq(int vector, void *parameter)
{
    struct amp_record r;
    uint64_t begin = ticks(), t0, t1;
    uint32_t probe, elapsed;
    (void)vector; (void)parameter;
    rt_interrupt_enter();
    HAL_TIMER_ClrInt(TIMER10);
    if (previous_tick) {
        elapsed = (uint32_t)(begin - previous_tick);
        if (elapsed > (publish_period) * 3u / 2u)
            dev->timer_missed.v += (elapsed + publish_period / 2u) /
                                    (publish_period) - 1u;
    }
    previous_tick = begin;
    t0 = ticks(); t1 = ticks(); probe = (uint32_t)(t1 - t0);
    amp_record_make(&r, ++sequence, session, begin, latest_ticks, fifo_ticks, probe);
    t0 = ticks();
    research_publish_latest(&r);
    t1 = ticks(); latest_ticks = (uint32_t)(t1 - t0);
    amp_hist_add(&dev->latest_cost, latest_ticks);
    t0 = ticks();
    if (!research_publish_fifo(&r)) ++dev->fifo_drops.v;
    t1 = ticks(); fifo_ticks = (uint32_t)(t1 - t0);
    amp_hist_add(&dev->fifo_cost, fifo_ticks);
    amp_hist_add(&dev->probe_cost, probe);
    amp_store(&dev->final_seq.v, sequence);
    amp_hist_add(&dev->irq_cost, (uint32_t)(ticks() - begin));
    rt_interrupt_leave();
}

static void disable_producer(void)
{
    rpshm_rk3576_timer_disable(TIMER10,TIMER10_IRQn);
    amp_can_stop(); /* Existing CAN/deferred-owner drain; never touch Linux CAN. */
}
static void stop_producer(void)
{
    disable_producer();
    while(!rpshm_rk3576_timer_clear(TIMER10,TIMER10_IRQn))rt_thread_mdelay(1);
}
static int prepare_synthetic(uint32_t command, uint32_t hz, int research)
{
    publish_period = PLL_INPUT_OSC_RATE / hz;
    struct amp_record zero;
    unsigned p, i;
    memset(&dev->latest, 0, sizeof(dev->latest));
    memset(&dev->fifo, 0, sizeof(dev->fifo));
    memset(&dev->latest_cost, 0, sizeof(dev->latest_cost));
    memset(&dev->fifo_cost, 0, sizeof(dev->fifo_cost));
    memset(&dev->probe_cost, 0, sizeof(dev->probe_cost));
    memset(&dev->irq_cost, 0, sizeof(dev->irq_cost));
    amp_store(&dev->fifo_drops.v, 0);
    amp_store(&dev->timer_missed.v, 0);
    amp_store(&dev->final_seq.v, 0);
    sequence = 0; session = command; latest_ticks = fifo_ticks = 0; previous_tick = 0;
    amp_record_make(&zero, 0, session, ticks(), 0, 0, 0);
    for (p = 0; p < 2; ++p) for (i = 0; i < 2; ++i) dev->latest.data[p][i] = zero;
    dev->session.v = session; dev->timer_hz.v = PLL_INPUT_OSC_RATE;
    dev->publish_hz.v = hz;
    if (!research_begin(command, research)) return 0;
    rt_hw_interrupt_install(TIMER10_IRQn, publish_irq, RT_NULL, "amp-publish");
    if (HAL_TIMER_Init(TIMER10, TIMER_FREE_RUNNING)!=HAL_OK ||
        HAL_TIMER_SetCount(TIMER10, publish_period - 1u)!=HAL_OK) return 0;
    return 1;
}
static int enable_synthetic(void)
{
    if (!rpshm_rk3576_timer_enable(TIMER10,TIMER10_IRQn)) return 0;
    amp_store(&dev->state.v,AMP_RUNNING);return 1;
}
/* Original STOP/RUN callers retain their entry point and 500 Hz defaults. */
static int start_synthetic(uint32_t command,uint32_t hz,int research)
{
    if (!prepare_synthetic(command,hz,research) ||
        !rpshm_rk3576_timer_clear(TIMER10,TIMER10_IRQn) || !enable_synthetic()) {
        stop_producer();amp_store(&dev->state.v,AMP_ERROR);return 0;
    }
    return 1;
}
#define RPSHM_PUBLISHER_M0 1
#include "m0-recovery.h"
static void control_entry(void *parameter)
{
    amp_boot_diagnostic[1] = 3;
    uint32_t previous_command = amp_load(&host->command.v);
    amp_boot_diagnostic[3] = previous_command;
    amp_boot_diagnostic[1] = 4;
    (void)parameter;
    /* Never zero live slots on boot: an old Linux reader may still be copying.
     * A new RUN follows STOP acknowledgement and host-side consumer reset. */
    if (!recovery_boot()) return;
    amp_can_init_extension();
    amp_store(&dev->state.v, AMP_IDLE);
    amp_store(&dev->version.v, AMP_VERSION);
    amp_store(&dev->ack.v, 0);
    amp_store(&dev->magic.v, AMP_MAGIC);
    amp_boot_diagnostic[1] = 5;
    for (;;) {
        rpshm_publisher_poll(&recovery);
        uint32_t command = amp_load(&host->command.v);
        if (command != previous_command) {
            uint32_t op = command & 255u;
            previous_command = command;
            if (op == AMP_CMD_STOP) {
                stop_producer();
                amp_store(&dev->state.v, AMP_STOPPED);
            } else if ((op == AMP_CMD_CAN_RUN || (op == 4u && amp_rpmsg_ready() && amp_can_deferred_ready()) || (op == 5u && amp_can_deferred_ready())) && amp_load(&dev->state.v) == AMP_STOPPED) {
                dev->session.v = command; dev->timer_hz.v = PLL_INPUT_OSC_RATE;
                dev->publish_hz.v = 1000;
                amp_can_start(command);
                amp_store(&dev->state.v, AMP_RUNNING);
            } else if (op == AMP_CMD_RUN && amp_load(&dev->state.v) == AMP_STOPPED) {
                start_synthetic(command, PUBLISH_HZ, 0);
            } else {
                stop_producer(); amp_store(&dev->state.v, AMP_ERROR);
            }
            /* STOP freezes all statistics before this acknowledgement. */
            amp_store(&dev->ack.v, command);
        }
        rt_thread_mdelay(20);
    }
}
static int amp_shm_bench_init(void)
{
    amp_boot_diagnostic[1] = 1;
    control_thread = rt_thread_create("amp-shm", control_entry, RT_NULL, 2048, 20, 5);
    amp_boot_diagnostic[2] = control_thread != RT_NULL;
    amp_boot_diagnostic[1] = 2;
    if (!control_thread) return -RT_ENOMEM;
    return rt_thread_startup(control_thread);
}
INIT_APP_EXPORT(amp_shm_bench_init);
