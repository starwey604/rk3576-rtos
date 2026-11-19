// SPDX-License-Identifier: BSD-3-Clause
// Copyright 2025 Dalian Nationality University C·Cone Studio; see imu_mahony.LICENSE.
// Six-axis update adapted from one-framework OF/utils/Mahony.hpp (Kp=1.5, Ki=0).
#include <math.h>
static void imu_align(float q[4], float x, float y, float z) {
    float r = 0.5f * atan2f(y, z), p = 0.5f * atan2f(-x, sqrtf(y * y + z * z));
    float cr = cosf(r), sr = sinf(r), cp = cosf(p), sp = sinf(p);
    q[0] = cr * cp;
    q[1] = sr * cp;
    q[2] = cr * sp;
    q[3] = -sr * sp;
}
static void imu_update(float q[4], const int v[6], const float bias[3], float dt) {
    float x = v[0], y = v[1], z = v[2];
    const float rad = 0.00026631611f; /* 500 * pi / (32768 * 180) */
    float gx = (v[3] - bias[0]) * rad, gy = (v[4] - bias[1]) * rad, gz = (v[5] - bias[2]) * rad;
    float a = q[0], b = q[1], c = q[2], d = q[3], n = x * x + y * y + z * z;
    if (n > 0) {
        n = 1.0f / sqrtf(n);
        x *= n;
        y *= n;
        z *= n;
        float vx = b * d - a * c, vy = a * b + c * d, vz = a * a - 0.5f + d * d;
        gx += 1.5f * (y * vz - z * vy);
        gy += 1.5f * (z * vx - x * vz);
        gz += 1.5f * (x * vy - y * vx);
    }
    gx *= 0.5f * dt;
    gy *= 0.5f * dt;
    gz *= 0.5f * dt;
    q[0] = a - b * gx - c * gy - d * gz;
    q[1] = b + a * gx + c * gz - d * gy;
    q[2] = c + a * gy - b * gz + d * gx;
    q[3] = d + a * gz + b * gy - c * gx;
    n = 1.0f / sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (unsigned i = 0; i < 4; ++i)
        q[i] *= n;
}
