// SPDX-License-Identifier: BSD-3-Clause
/* LBC3 HAT: external two-node bus. The AMP DT owns both clocks and pin groups. */
#include <rtthread.h>
#include <rthw.h>
#include <finsh.h>
#include <stdlib.h>
#include <string.h>
#include "hal_base.h"

#define ROUNDS 1000
#define TX_DONE (1u << 1)
#define RX_WATER (1u << 17)
#define CAN_ERRORS 0x13fcu
#define WORDS 18 /* info + ID + fixed 64-byte RX storage */
#define NBT ((1u << 16) | (24u << 8) | 73u) /* 200 MHz / 4 / 100 */
#define DBT ((9u << 24) | (1u << 23) | (1u << 9) | (4u << 5) | 18u) /* /4/25 */
static struct endpoint {
    struct CAN_REG *reg;
    int irq;
    volatile uint32_t tx, rx, error, last, info, id, words, data[16];
    volatile uint64_t stamp;
} bus[] = {{.reg = CAN0, .irq = CAN0_IRQn}, {.reg = CAN1, .irq = CAN1_IRQn}};
static struct rt_event event;
static int busy;
static uint32_t latency[3][ROUNDS];
static uint64_t now(void) { return HAL_GetSysTimerCount(); }

static HAL_Status can_irq(uint32_t irq, void *arg)
{
    uint64_t t = now();
    struct endpoint *e = arg;
    struct CAN_REG *r = e->reg;
    uint32_t status = r->INT;
    (void)irq;
    rt_interrupt_enter();
    e->last = status;
    r->INT = status;
    e->error |= status & CAN_ERRORS;
    if (status & TX_DONE) ++e->tx;
    if (status & RX_WATER) {
        e->words = (r->STR_STATE >> 8) & 511;
        if (e->words == WORDS) {
            e->info = r->RX_FIFO_RDATA;
            e->id = r->RX_FIFO_RDATA;
            for (unsigned i = 0; i < 16; ++i) e->data[i] = r->RX_FIFO_RDATA;
            e->stamp = t;
            ++e->rx;
        } else {
            e->error |= RX_WATER;
            r->INT_MASK = ~0u;
        }
    }
    if (e->error) r->INT_MASK = ~0u;
    rt_event_send(&event, 1);
    rt_interrupt_leave();
    return HAL_OK;
}

static void setup(struct endpoint *e)
{
    struct CAN_REG *r = e->reg;
    rt_hw_interrupt_mask(e->irq);
    r->MODE = 0;
    r->INT_MASK = ~0u;
    r->DMA_CTRL = 0;
    r->STR_CTL = 1u << 4;
    r->STR_CTL = 2u << 2; /* FD fixed-size internal storage, including classic frames */
    r->STR_WTM = WORDS;
    for (unsigned i = 0; i < 5; ++i) { r->ATF[i] = 0; r->ATFM[i] = 0x7fff; }
    r->ATF_CTL = r->ATF_DLC = 0;
    r->FD_NOMINAL_BITTIMING = NBT;
    r->FD_DATA_BITTIMING = DBT;
    r->FD_TDC = 0;
    r->FD_BRS_CFG = 7;
    r->ERROR_MASK = 0;
    r->AUTO_RETX_CFG = 0; /* one attempt; require a real ACK */
    r->BUSOFF_RCY_CFG = 0;
    r->INT = ~0u;
    e->tx = e->rx = e->error = e->last = e->words = e->info = e->id = 0;
    HAL_INTMUX_SetIRQHandler(e->irq, can_irq, e);
    r->INT_MASK = ~(RX_WATER | TX_DONE | CAN_ERRORS);
    r->MODE = 1; /* normal work mode: no loopback, silent mode or self reception */
    rt_hw_interrupt_umask(e->irq);
}

static uint32_t pattern(unsigned dir, unsigned seq, unsigned word)
{
    return ((seq << 16) | seq) ^ (0x03020100u + word * 0x04040404u) ^
           (dir ? 0xa5a5a5a5u : 0u);
}

static int leg(unsigned dir, unsigned bytes, unsigned seq, uint64_t *start, uint64_t *end)
{
    struct endpoint *s = &bus[dir], *d = &bus[1-dir];
    unsigned dlc = bytes == 8 ? 8 : bytes == 12 ? 9 : 15;
    unsigned fd = bytes != 8, id = 0x351 + dir;
    uint32_t tx = s->tx, rx = d->rx, other_tx = d->tx, other_rx = s->rx;
    if (s->reg->CMD & 3) return -RT_EBUSY;
    s->reg->FD_TXFRAMEINFO = dlc | (fd ? 0x30 : 0);
    s->reg->FD_TXID = id;
    for (unsigned i = 0; i < bytes/4; ++i) s->reg->FD_TXDATA[i] = pattern(dir, seq, i);
    *start = now();
    s->reg->CMD = 1;
    __DSB();
    while (!s->error && !d->error && (s->tx == tx || d->rx == rx)) {
        rt_uint32_t bits;
        if (now() - *start > 2400000 ||
            rt_event_recv(&event, 1, RT_EVENT_FLAG_OR | RT_EVENT_FLAG_CLEAR,
                          RT_TICK_PER_SECOND / 10, &bits) != RT_EOK) break;
    }
    if (s->error || d->error || s->tx != tx+1 || d->rx != rx+1 || other_tx != d->tx ||
        other_rx != s->rx || (d->info & 0x0ff00000u) != ((dlc << 24) | (fd ? 3u << 20 : 0)) ||
        d->id != id || d->stamp < *start) goto fail;
    for (unsigned i = 0; i < bytes/4; ++i)
        if (d->data[i] != pattern(dir, seq, i)) goto fail;
    *end = d->stamp;
    return 0;
fail:
    rt_kprintf("FAIL CAN%u->CAN%u len=%u seq=%u\n",dir,1-dir,bytes,seq);
    return -RT_ERROR;
}

static int order(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static int fdcan(int argc, char **argv)
{
    if (argc != 2 || strcmp(argv[1], "test")) { rt_kprintf("usage: fdcan test\n"); return -RT_EINVAL; }
    if ((GPIO4_IOC->GPIO4A_IOMUX_SEL_H & 0xf0f) != 0xd0d ||
        (GPIO3_IOC->GPIO3A_IOMUX_SEL_L & 0xff00) != 0xbb00 ||
        !HAL_CRU_ClkIsEnabled(HCLK_CAN0_GATE) || !HAL_CRU_ClkIsEnabled(HCLK_CAN1_GATE) ||
        !HAL_CRU_ClkIsEnabled(CLK_CAN0_GATE) || !HAL_CRU_ClkIsEnabled(CLK_CAN1_GATE)) {
        rt_kprintf("fdcan: dual-CAN AMP pinmux/clocks required\n"); return -RT_EINVAL;
    }
    rt_base_t key = rt_hw_interrupt_disable();
    if (busy) { rt_hw_interrupt_enable(key); return -RT_EBUSY; }
    busy = 1;
    rt_hw_interrupt_enable(key);
    int rc = -RT_ERROR;
    uint64_t t0, t1, t2, t3;
    unsigned sizes[] = {8,12,64};
    if (rt_event_init(&event, "fdpair", RT_IPC_FLAG_FIFO) != RT_EOK) { busy = 0; return rc; }
    setup(&bus[0]); setup(&bus[1]);
    rt_thread_mdelay(20); /* both nodes synchronized to the idle bus */
    for (unsigned i = 0; i < 3; ++i) {
        if (leg(0,sizes[i],i,&t0,&t1) || leg(1,sizes[i],i,&t2,&t3)) goto stop;
        rt_kprintf("PASS %s %u bytes both directions\n",i ? "FD+BRS" : "classic",sizes[i]);
    }
    rt_tick_t next = rt_tick_get();
    uint64_t begin = now();
    for (unsigned i = 0; i < ROUNDS; ++i) {
        rt_thread_delay_until(&next, RT_TICK_PER_SECOND / 100);
        if (leg(0,64,i+3,&t0,&t1) || leg(1,64,i+3,&t2,&t3)) goto stop;
        latency[0][i] = t1-t0; latency[1][i] = t3-t2; latency[2][i] = t3-t0;
    }
    rt_kprintf("rounds=%u elapsed_us=%u nominal=500000 data=2000000\n",
               ROUNDS,(unsigned)((now()-begin)/24));
    rc = 0;
stop:
    for (unsigned i = 0; i < 2; ++i) {
        struct endpoint *e = &bus[i];
        struct CAN_REG *r = e->reg;
        rt_hw_interrupt_mask(e->irq);
        r->INT_MASK = ~0u;
        if (e->error || (r->INT & CAN_ERRORS) || r->TXERRORCNT || r->RXERRORCNT ||
            (!rc && (e->tx != ROUNDS+3 || e->rx != ROUNDS+3))) rc = -RT_ERROR;
        rt_kprintf("CAN%u tx=%u rx=%u TEC=%u REC=%u errors=%x int=%x pending=%x code=%x state=%x\n",
                   i,e->tx,e->rx,r->TXERRORCNT,r->RXERRORCNT,e->error,e->last,r->INT,r->ERROR_CODE,r->STATE);
        if (rc) rt_kprintf("  cmd=%x storage=%x fifo_words=%u info=%x id=%x first=%x\n",
                           r->CMD,r->STR_STATE,e->words,e->info,e->id,e->data[0]);
        r->MODE = 0;
        r->INT = ~0u;
    }
    rt_event_detach(&event);
    if (!rc) {
        const char *names[] = {"CAN0->CAN1","CAN1->CAN0","roundtrip"};
        for (unsigned i=0;i<3;++i) {
            uint32_t *v = latency[i];
            qsort(v, ROUNDS, sizeof(*v), order);
            rt_kprintf("%s ticks@24MHz p50=%u p99=%u max=%u\n",names[i],v[499],v[989],v[999]);
        }
    }
    busy = 0;
    return rc;
}
MSH_CMD_EXPORT(fdcan, test external CAN0 and CAN1 on the LBC3 HAT);
