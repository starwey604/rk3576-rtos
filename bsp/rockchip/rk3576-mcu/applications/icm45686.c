// SPDX-License-Identifier: BSD-3-Clause
/* LBC3 HAT U5, TDK DS-000577: short polling transactions on SPI1_M0 CS0. */
#include <rtthread.h>
#include <rtdevice.h>
#include <finsh.h>
#include <stdint.h>
#include <string.h>
#include "hal_base.h"
#include <stdlib.h>
#include "imu_pose.h"
#include "imu_mahony.h"
#include "imu_drdy_irq.h"

#ifdef LBC_AMP_BENCH
#include "research-layout.h"
AMP_ASSERT(RESEARCH_PEER_OFFSET + sizeof(struct research_result) <= IMU_POSE_OFFSET,
           "research/pose overlap");
AMP_ASSERT(RESEARCH_HOST_OFFSET + sizeof(struct research_config) <= IMU_READER_OFFSET,
           "research/reader overlap");
#endif

#define WHO_AM_I 0x72
#define INTF_CONFIG1_OVRD 0x2d
#define SPI_4_WIRE 0x0c
#define DATA_START 0x00
#define POWER 0x10
#define ACCEL_CONFIG 0x1b
#define GYRO_CONFIG 0x1c
#define SAMPLE_CFG 0x39 /* 100 Hz; +/-4 g or +/-500 degrees/s */
#define IMU_ID 0xe9
#define INT1_CONFIG0 0x16
#define INT1_CONFIG1 0x17
#define INT1_CONFIG2 0x18

static int read_regs(struct rt_spi_device *spi, uint8_t reg, uint8_t *out, size_t n) {
    uint8_t tx[13] = {(uint8_t)(reg | 0x80)}, rx[13];
    if (n > sizeof(tx) - 1 || rt_spi_transfer(spi, tx, rx, n + 1) != n + 1)
        return -RT_EIO;
    memcpy(out, rx + 1, n);
    return 0;
}

static int write_reg(struct rt_spi_device *spi, uint8_t reg, uint8_t value) {
    uint8_t tx[] = {reg, value};
    return rt_spi_send(spi, tx, sizeof(tx)) == sizeof(tx) ? 0 : -RT_EIO;
}

static int axis(const uint8_t *p) {
    /* Sensor UI registers are little endian at power-on. */
    return (int16_t)((uint16_t)p[1] << 8 | p[0]);
}

static int sample(struct rt_spi_device *spi) {
    uint8_t data[12], saved[2], power, check[2];
    int rc = -RT_EIO;
    if (read_regs(spi, POWER, &power, 1) || read_regs(spi, ACCEL_CONFIG, saved, 2))
        return rc;
    if (power & 0x0f) {
        rt_kprintf("IMU already active (PWR_MGMT0=0x%02x)\n", power);
        return -RT_EBUSY;
    }
    if (write_reg(spi, ACCEL_CONFIG, SAMPLE_CFG) || write_reg(spi, GYRO_CONFIG, SAMPLE_CFG) ||
        read_regs(spi, ACCEL_CONFIG, check, 2) || check[0] != SAMPLE_CFG || check[1] != SAMPLE_CFG ||
        write_reg(spi, POWER, power | 0x0f))
        goto done;
    rt_thread_mdelay(60);
    for (unsigned i = 0; i < 5; ++i) {
        if (read_regs(spi, DATA_START, data, sizeof(data)))
            goto done;
        int v[6];
        for (unsigned j = 0; j < 6; ++j) {
            v[j] = axis(data + 2 * j);
            if (v[j] == -32768) {
                rt_kprintf("IMU returned invalid sample\n");
                goto done;
            }
        }
        rt_kprintf("acc_mg=%d,%d,%d gyro_mdps=%d,%d,%d\n", v[0] * 1000 / 8192, v[1] * 1000 / 8192,
                   v[2] * 1000 / 8192, v[3] * 15625 / 1024, v[4] * 15625 / 1024, v[5] * 15625 / 1024);
        rt_thread_mdelay(20);
    }
    rc = 0;
done:
    if (write_reg(spi, POWER, power))
        rc = -RT_EIO;
    rt_thread_mdelay(10);
    if (write_reg(spi, ACCEL_CONFIG, saved[0]))
        rc = -RT_EIO;
    if (write_reg(spi, GYRO_CONFIG, saved[1]))
        rc = -RT_EIO;
    if (rc)
        rt_kprintf("IMU sample/configuration failed\n");
    return rc;
}

static uint64_t pose_time(void) { return HAL_GetSysTimerCount(); }
static int imu_stream(struct rt_spi_device *spi, unsigned hz, unsigned seconds, uint32_t session,
                      int live) {
    struct imu_channel *ch = (void *)(0x27900000u + IMU_POSE_OFFSET);
    const uint32_t *reading = (void *)(0x27900000u + AMP_HOST_OFFSET + IMU_READER_OFFSET);
    const struct imu_reader *control = (const void *)reading;
    struct rpshm_latest_tx tx = {
        &ch->latest.v, {&ch->index[0].v, &ch->index[1].v}, reading, ch->slots, sizeof(ch->slots[0])};
    uint8_t power, cfg[2], irq[3], status, raw[12], rate = 0x36 /* 800 Hz */;
    if (hz != 800 ||
        (live ? (seconds != 0 || amp_load(&control->live_session) != session)
              : (seconds < 1 || seconds > 180)) ||
        !session || amp_load(reading) > 1 || (GPIO4_IOC->GPIO4A_IOMUX_SEL_L & 15) ||
        (GPIO4->SWPORT_DDR_L & 1))
        return -RT_EINVAL;
    if (read_regs(spi, POWER, &power, 1) || read_regs(spi, ACCEL_CONFIG, cfg, 2) ||
        read_regs(spi, INT1_CONFIG0, irq, 3))
        return -RT_EIO;
    if (power & 15)
        return -RT_EBUSY;
    struct imu_pose f = {0};
    int rc = -RT_EIO, armed = 0;
    uint32_t delivered = 0, blank = 0, timeouts = 0, irq_start = 0, wake_max = 0;
    uint64_t wait_ticks = 0, wake_ticks = 0, run_start = 0, run_end = 0;
    amp_store(&ch->ready.v, 0);
    memset(ch, 0, sizeof(*ch));
    if (write_reg(spi, INT1_CONFIG0, 0) || write_reg(spi, INT1_CONFIG1, 0) ||
        write_reg(spi, INT1_CONFIG2, 3) || write_reg(spi, ACCEL_CONFIG, rate) ||
        write_reg(spi, GYRO_CONFIG, rate) || write_reg(spi, POWER, power | 15))
        goto done;
    rt_thread_mdelay(60);
    if (read_regs(spi, 0x19, &status, 1))
        goto done;
    if (drdy_irq_open()) {
        rt_kprintf("GPIO4_A0 IRQ route busy\n");
        goto done;
    }
    armed = 1;
    if (write_reg(spi, INT1_CONFIG0, 4))
        goto done;
    int32_t sum[6] = {0};
    unsigned cal = 0;
    float bias[3];
    uint64_t prev = 0, begin = 0, deadline = pose_time() + 4u * IMU_CLOCK_HZ;
    uint32_t period = IMU_CLOCK_HZ / hz;
    f.session = session;
    uint32_t beat = 0;
    uint64_t lease_end = pose_time() + 3u * IMU_CLOCK_HZ;
    for (;;) {
        uint64_t t;
        uint64_t before = pose_time();
        if (rt_sem_take(&drdy.event, RT_TICK_PER_SECOND / 4) != RT_EOK) {
            timeouts++;
            goto done;
        }
        rt_base_t level = rt_hw_interrupt_disable();
        t = drdy.stamp;
        rt_hw_interrupt_enable(level);
        uint64_t now = pose_time();
        if (begin) {
            uint32_t wake = (uint32_t)(now - t);
            wake_ticks += wake;
            if (wake > wake_max)
                wake_max = wake;
            wait_ticks += now - before;
            delivered++;
            run_end = now;
        }
        if (live) {
            if (amp_load(&control->live_session) != session)
                break;
            uint32_t next = amp_load(&control->heartbeat);
            if (next != beat) {
                beat = next;
                lease_end = t + 3u * IMU_CLOCK_HZ;
            }
            if (t > lease_end)
                break;
        }
        if (t > deadline)
            goto done;
        if (!live && begin && t - begin >= (uint64_t)seconds * IMU_CLOCK_HZ)
            break;
        if (read_regs(spi, 0x19, &status, 1))
            goto done;
        if (!(status & 4)) {
            ++blank;
            continue;
        }
        if (read_regs(spi, DATA_START, raw, 12))
            goto done;
        uint64_t tr = pose_time();
        int v[6], bad = 0;
        for (unsigned i = 0; i < 6; i++) {
            v[i] = axis(raw + 2 * i);
            bad |= v[i] == -32768;
        }
        if (bad) {
            ++f.invalid;
            continue;
        }
        if (cal < hz) {
            /* Reject a moving start rather than learning motion as gyro bias. */
            int64_t g2 = (int64_t)v[0] * v[0] + (int64_t)v[1] * v[1] + (int64_t)v[2] * v[2];
            if (g2 > 9000LL * 9000 || g2 < 7400 * 7400 || abs(v[3]) > 197 || abs(v[4]) > 197 ||
                abs(v[5]) > 197) {
                cal = 0;
                memset(sum, 0, sizeof(sum));
                continue;
            }
            for (unsigned i = 0; i < 6; i++)
                sum[i] += v[i];
            if (++cal == hz) {
                imu_align(f.q, sum[0], sum[1], sum[2]);
                for (unsigned i = 0; i < 3; i++)
                    bias[i] = (float)sum[3 + i] / hz;
                prev = t;
                begin = t;
                irq_start = drdy.count;
                run_start = pose_time();
                f.valid = 1;
                amp_store(&ch->ready.v, session);
            }
            continue;
        }
        uint32_t delta = (uint32_t)(t - prev);
        prev = t;
        if (delta > period * 3 / 2)
            f.missed_est += (delta + period / 2) / period - 1;
        for (unsigned i = 0; i < 3; i++)
            f.accel[i] = v[i];
        imu_update(f.q, v, bias, (float)delta * (1.f / IMU_CLOCK_HZ));
        uint64_t tf = pose_time();
        f.observed = t;
        f.spi_ticks = tr - t;
        f.fusion_ticks = tf - tr;
        ++f.seq;
        uint64_t tp = pose_time();
        f.pub_offset = tp - t;
        rpshm_latest_publish(&tx, &f);
        deadline = t + IMU_CLOCK_HZ / 2;
    }
    rc = 0;
done:
    /* Stop routing before changing polarity; restore previously read settings. */
    if (write_reg(spi, INT1_CONFIG0, 0))
        rc = -RT_EIO;
    if (armed) {
        drdy_irq_close();
        uint64_t elapsed = (run_end >= run_start) ? run_end - run_start : 0;
        rt_kprintf("DRDY IRQ total=%u after_cal=%u wakes=%u no_drdy=%u timeout=%u wait_permille=%u "
                   "wake_avg_ticks=%u wake_max_ticks=%u\n",
                   drdy.count, drdy.count - irq_start, delivered, blank, timeouts,
                   elapsed ? (unsigned)(wait_ticks * 1000 / elapsed) : 0,
                   delivered ? (unsigned)(wake_ticks / delivered) : 0, wake_max);
    }
    if (write_reg(spi, POWER, power))
        rc = -RT_EIO;
    rt_thread_mdelay(10);
    if (write_reg(spi, ACCEL_CONFIG, cfg[0]))
        rc = -RT_EIO;
    if (write_reg(spi, GYRO_CONFIG, cfg[1]))
        rc = -RT_EIO;
    if (write_reg(spi, INT1_CONFIG2, irq[2]))
        rc = -RT_EIO;
    if (write_reg(spi, INT1_CONFIG1, irq[1]))
        rc = -RT_EIO;
    if (write_reg(spi, INT1_CONFIG0, irq[0]))
        rc = -RT_EIO;
    rt_kprintf("pose session=%u published=%u missed_est=%u invalid=%u rc=%d\n", session, f.seq,
               f.missed_est, f.invalid, rc);
    return rc;
}

static int icm45686(int argc, char **argv) {
    int sampling = argc == 2 && !strcmp(argv[1], "read");
    int live = argc == 5 && !strcmp(argv[1], "live_irq");
    int stream = live || (argc == 5 && !strcmp(argv[1], "stream_irq"));
    if (!stream && !sampling && !(argc == 2 && !strcmp(argv[1], "id"))) {
        rt_kprintf("usage: icm45686 id|read (pose acquisition is started by Linux)\n");
        return -RT_EINVAL;
    }
    struct rt_spi_device *dev = (struct rt_spi_device *)rt_device_find("spi1_0");
    struct rt_spi_configuration cfg = {
        .data_width = 8, .mode = RT_SPI_MASTER | RT_SPI_MSB | RT_SPI_MODE_0, .max_hz = 1000000};
    uint8_t id;
    /* TDK transport bring-up: drive SDO on the separate MISO pin,
     * independently of the part's OTP 3/4-wire setting. */
    if (!dev || rt_spi_configure(dev, &cfg) || write_reg(dev, INTF_CONFIG1_OVRD, SPI_4_WIRE)) {
        rt_kprintf("spi1_0: setup failed\n");
        return -RT_EIO;
    }
    if (read_regs(dev, WHO_AM_I, &id, 1)) {
        rt_kprintf("spi1_0: register read failed\n");
        return -RT_EIO;
    }
    rt_kprintf("spi1_0 WHO_AM_I[0x72]=0x%02x (expected 0xe9)\n", id);
    if (id != IMU_ID)
        return -RT_EIO;
    if (stream)
        return imu_stream(dev, atoi(argv[2]), atoi(argv[3]), strtoul(argv[4], 0, 10), live);
    return sampling ? sample(dev) : 0;
}
MSH_CMD_EXPORT(icm45686, read HAT IMU identity or five six - axis samples);
