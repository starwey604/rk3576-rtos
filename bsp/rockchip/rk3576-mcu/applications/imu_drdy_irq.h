// SPDX-License-Identifier: BSD-3-Clause
/* RK3576 bus MCU: GPIO4_EXP3 has a dedicated NVIC input (4). Route only
 * A0; the other 31 pins continue through the Linux group's original view. */
#include <rthw.h>
static struct {
    struct rt_semaphore event;
    NVIC_IRQHandler old_handler;
    volatile uint64_t stamp;
    volatile uint32_t count;
    uint32_t en, mask, edge, polarity, both;
} drdy;

static void drdy_isr(void) {
    uint64_t t = HAL_GetSysTimerCount();
    rt_interrupt_enter();
    GPIO4_EXP3->PORT_EOI_L = 0x10001;
    __DSB();
    drdy.stamp = t;
    ++drdy.count;
    rt_sem_release(&drdy.event);
    rt_interrupt_leave();
}

static int drdy_irq_open(void) {
    /* This fixture leases the default unsplit bank only, never an existing
     * virtual assignment or another user's live interrupt. */
    if ((GPIO4->GPIO_VIRTUAL_EN & 1) || (GPIO4->GPIO_REG_GROUP_L & 0xffff) != 0xffff ||
        (GPIO4->GPIO_REG_GROUP_H & 0xffff) != 0xffff ||
        (GPIO4->GPIO_REG_GROUP1_L | GPIO4->GPIO_REG_GROUP1_H | GPIO4->GPIO_REG_GROUP2_L |
         GPIO4->GPIO_REG_GROUP2_H | GPIO4->GPIO_REG_GROUP3_L | GPIO4->GPIO_REG_GROUP3_H) ||
        !(GPIO4->INT_MASK_L & 1) || NVIC_GetEnableIRQ(GPIO4_EXP3_IRQn) ||
        NVIC_GetPendingIRQ(GPIO4_EXP3_IRQn))
        return -RT_EBUSY;
    if (rt_sem_init(&drdy.event, "imu-rdy", 0, RT_IPC_FLAG_FIFO) != RT_EOK)
        return -RT_ERROR;
    drdy.en = GPIO4->INT_EN_L & 1;
    drdy.mask = GPIO4->INT_MASK_L & 1;
    drdy.edge = GPIO4->INT_TYPE_L & 1;
    drdy.polarity = GPIO4->INT_POLARITY_L & 1;
    drdy.both = GPIO4->INT_BOTHEDGE_L & 1;
    drdy.count = 0;
    drdy.stamp = 0;
    drdy.old_handler = HAL_NVIC_GetIRQHandler(GPIO4_EXP3_IRQn);
    GPIO4->GPIO_REG_GROUP3_L = 0x10001;
    GPIO4->GPIO_REG_GROUP_L = 0x10000;
    GPIO4->GPIO_VIRTUAL_EN = 0x10001;
    __DSB();
    HAL_GPIO_SetIntType(GPIO4_EXP3, GPIO_PIN_A0, GPIO_INT_TYPE_EDGE_RISING);
    GPIO4_EXP3->PORT_EOI_L = 0x10001;
    HAL_NVIC_SetIRQHandler(GPIO4_EXP3_IRQn, drdy_isr);
    HAL_NVIC_ClearPendingIRQ(GPIO4_EXP3_IRQn);
    HAL_NVIC_EnableIRQ(GPIO4_EXP3_IRQn);
    HAL_GPIO_EnableIRQ(GPIO4_EXP3, GPIO_PIN_A0);
    __DSB();
    __ISB();
    return 0;
}

static void drdy_irq_close(void) {
    HAL_NVIC_DisableIRQ(GPIO4_EXP3_IRQn);
    HAL_GPIO_DisableIRQ(GPIO4_EXP3, GPIO_PIN_A0);
    GPIO4_EXP3->PORT_EOI_L = 0x10001;
    GPIO4_EXP3->INT_TYPE_L = 0x10000 | drdy.edge;
    GPIO4_EXP3->INT_POLARITY_L = 0x10000 | drdy.polarity;
    GPIO4_EXP3->INT_BOTHEDGE_L = 0x10000 | drdy.both;
    GPIO4_EXP3->INT_MASK_L = 0x10000 | drdy.mask;
    GPIO4_EXP3->INT_EN_L = 0x10000 | drdy.en;
    GPIO4->GPIO_VIRTUAL_EN = 0x10000;
    GPIO4->GPIO_REG_GROUP_L = 0x10001;
    GPIO4->GPIO_REG_GROUP3_L = 0x10000;
    __DSB();
    __ISB();
    HAL_NVIC_ClearPendingIRQ(GPIO4_EXP3_IRQn);
    HAL_NVIC_SetIRQHandler(GPIO4_EXP3_IRQn, drdy.old_handler);
    rt_sem_detach(&drdy.event);
}
