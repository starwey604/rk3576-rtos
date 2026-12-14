/* SPDX-License-Identifier: BSD-3-Clause */
/* RK3576 CAN0 internal loopback. Linux must release CAN0 before RUN_CAN.
 * One four-word classic frame per watermark IRQ; no DMA or external pins. */
#include <rtthread.h>
#include <rthw.h>
#include "hal_base.h"
#include "amp_can.h"
#define BASE 0x27900000u
#define PERIOD 24000u
#define RX_WATERMARK (1u << 17)
static struct amp_can_device *const can = (void *)(BASE + AMP_CAN_OFFSET);
static struct amp_can_host *const host = (void *)(BASE + AMP_HOST_OFFSET + AMP_CAN_HOST_OFFSET);
static uint32_t session, sequence;
static volatile uint32_t pending;
static uint64_t tx_tick, previous_tick;
static int active, use_rpmsg, deferred;
static struct rt_semaphore publish_sem;
static rt_thread_t publish_thread;
static volatile int publish_pending;
static uint32_t publish_errors;
static struct amp_record publish_record;
int amp_rpmsg_publish(const struct amp_record *record);

static void publish_task(void *arg)
{
    (void)arg;
    for (;;) {
        rt_sem_take(&publish_sem, RT_WAITING_FOREVER);
        uint64_t a = HAL_GetSysTimerCount();
        if (use_rpmsg) { if (amp_rpmsg_publish(&publish_record)) ++publish_errors; }
        else amp_latest_publish(&can->latest, &host->reading, &publish_record);
        amp_can_hist_add(&can->publish, (uint32_t)(HAL_GetSysTimerCount() - a), 1);
        publish_pending = 0;
    }
}
static void can_rx_irq(int vector, void *parameter)
{
    uint64_t begin = HAL_GetSysTimerCount(), a;
    uint32_t status = CAN0->INT, words, info, id, seq, check;
    struct amp_record r;
    (void)vector; (void)parameter;
    rt_interrupt_enter();
    ++can->can_irqs; can->last_int = status;
    CAN0->INT = status;
    words = (CAN0->STR_STATE >> 8) & 0x1ff;
    if ((status & RX_WATERMARK) && words >= 4) {
        info = CAN0->RX_FIFO_RDATA; id = CAN0->RX_FIFO_RDATA;
        seq = CAN0->RX_FIFO_RDATA; check = CAN0->RX_FIFO_RDATA;
        /* FIFO headers use DLC at [27:24], unlike RXFRAMEINFO. */
        if ((info & 0x0ff00000u) != 0x08000000u || id != AMP_CAN_ID || seq != sequence ||
            check != (seq ^ AMP_CAN_XOR) || !pending || words != 4)
            ++can->bad_frames;
        else {
            amp_can_hist_add(&can->roundtrip, (uint32_t)(begin - tx_tick), 24);
            amp_can_make(&r, seq, session, tx_tick, begin, check);
            a = HAL_GetSysTimerCount();
            if (deferred) {
                if (publish_pending) ++can->busy;
                else { publish_record = r; publish_pending = 1; rt_sem_release(&publish_sem); }
            } else {
                amp_latest_publish(&can->latest, &host->reading, &r);
                amp_can_hist_add(&can->publish, (uint32_t)(HAL_GetSysTimerCount() - a), 1);
            }
            ++can->received;
        }
        pending = 0;
    } else ++can->bad_frames;
    if (status & 0x13fcu) ++can->bad_frames;
    amp_can_hist_add(&can->rx_body, (uint32_t)(HAL_GetSysTimerCount() - begin), 4);
    rt_interrupt_leave();
}
static void can_tx_irq(int vector, void *parameter)
{
    uint64_t begin = HAL_GetSysTimerCount();
    uint32_t elapsed;
    (void)vector; (void)parameter;
    rt_interrupt_enter();
    HAL_TIMER_ClrInt(TIMER10);
    ++can->timer_irqs;
    if (previous_tick) {
        elapsed = (uint32_t)(begin - previous_tick);
        if (elapsed > PERIOD * 3 / 2) can->missed += (elapsed + PERIOD / 2) / PERIOD - 1;
    }
    previous_tick = begin;
    if (pending || (CAN0->CMD & 3)) ++can->busy;
    else {
        ++sequence;
        CAN0->FD_TXFRAMEINFO = 8; CAN0->FD_TXID = AMP_CAN_ID;
        CAN0->FD_TXDATA[0] = sequence; CAN0->FD_TXDATA[1] = sequence ^ AMP_CAN_XOR;
        tx_tick = HAL_GetSysTimerCount();
        if (!can->sent) can->first_tx = tx_tick;
        can->last_tx = tx_tick;
        pending = 1;
        CAN0->CMD = 1;
        ++can->sent;
    }
    amp_can_hist_add(&can->tx_body, (uint32_t)(HAL_GetSysTimerCount() - begin), 4);
    rt_interrupt_leave();
}
void amp_can_stop(void)
{
    if (!active) return; // Do not touch a Linux-owned CAN controller.
    HAL_TIMER_Stop_IT(TIMER10); rt_hw_interrupt_mask(TIMER10_IRQn); HAL_TIMER_ClrInt(TIMER10);
    /* Drain the last in-flight frame before freezing stats. */
    for (unsigned i = 0; pending && i < 3; ++i) rt_thread_mdelay(1);
    rt_hw_interrupt_mask(CAN0_IRQn);
    CAN0->INT_MASK = 0xffffffffu; CAN0->MODE = 0; CAN0->INT = 0xffffffffu;
    if (pending) ++can->bad_frames;
    while (publish_pending) rt_thread_mdelay(1);
    can->bad_frames += publish_errors;
    active = 0;
}
void amp_can_init_extension(void) {
    rt_sem_init(&publish_sem, "amp-pub", 0, RT_IPC_FLAG_FIFO);
    publish_thread = rt_thread_create("amp-pub", publish_task, RT_NULL, 2048, 18, 5);
    if (publish_thread) rt_thread_startup(publish_thread);
    amp_store(&can->magic.v, AMP_CAN_MAGIC);
}
int amp_can_deferred_ready(void) { return publish_thread != RT_NULL; }
void amp_can_start(uint32_t command)
{
    struct amp_record zero;
    memset(can, 0, sizeof(*can));
    can->magic.v = AMP_CAN_MAGIC;
    use_rpmsg = (command & 255u) == 4u;
    deferred = use_rpmsg || (command & 255u) == 5u;
    publish_errors = 0;
    session = command; sequence = pending = 0; previous_tick = 0;
    amp_can_make(&zero, 0, session, 0, 0, AMP_CAN_XOR);
    for (unsigned p = 0; p < 2; ++p) for (unsigned i = 0; i < 2; ++i)
        can->latest.data[p][i] = zero;
    rt_hw_interrupt_mask(CAN0_IRQn);
    CAN0->MODE = 0; CAN0->INT_MASK = 0xffffffffu; CAN0->DMA_CTRL = 0;
    /* FIFO reset, then fixed four-word classic frames, interrupt at one frame. */
    CAN0->STR_CTL = 1u << 4; CAN0->STR_CTL = 1u << 2; CAN0->STR_WTM = 4;
    CAN0->STR_TIMEOUT = 10000;
    for (unsigned i = 0; i < 5; ++i) { CAN0->ATF[i] = 0; CAN0->ATFM[i] = 0x7fff; }
    CAN0->ATF_CTL = 0; CAN0->ATF_DLC = 0;
    /* Same 200 MHz / BRP=2 / TSEG1=74 / TSEG2=25 / SJW=1 as Linux. */
    CAN0->FD_NOMINAL_BITTIMING = (24u << 8) | 73u;
    CAN0->FD_BRS_CFG = 7; CAN0->ERROR_MASK = 1u << 4;
    CAN0->AUTO_RETX_CFG = (300u << 3) | 3u;
    CAN0->INT = 0xffffffffu;
    rt_hw_interrupt_install(CAN0_IRQn, can_rx_irq, RT_NULL, "amp-can-rx");
    CAN0->INT_MASK = ~RX_WATERMARK;
    CAN0->MODE = (1u << 5) | (1u << 4) | 1u; // RXSTX + internal loopback + work.
    rt_hw_interrupt_umask(CAN0_IRQn);
    rt_hw_interrupt_install(TIMER10_IRQn, can_tx_irq, RT_NULL, "amp-can-tx");
    HAL_TIMER_Init(TIMER10, TIMER_FREE_RUNNING); HAL_TIMER_SetCount(TIMER10, PERIOD - 1);
    active = 1;
    rt_hw_interrupt_umask(TIMER10_IRQn); HAL_TIMER_Start_IT(TIMER10);
}
