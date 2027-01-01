// SPDX-License-Identifier: GPL-2.0
#pragma once

#include <linux/types.h>
#include <stdbool.h>

#define SERVICE_SCALE 10000U

// 每个 CPU 单独维护差额。正值表示响应类已经多用 CPU，单位为纳秒乘以一万。
struct service_account {
    __s64 excess;                 // 已给服务与应给服务之差
    __u64 arrival;                // 运行中首次看到对方等待的时刻，段首已有竞争时为零
    __u64 begin;                  // 确认另一类等待时，当前线程的累计执行时间
    __u64 served[CLASS_NR];       // 包含独占时间的实际服务
    __u64 contested[CLASS_NR];    // 对方在起止边界均可运行的实际服务
    __u64 uncertain[CLASS_NR];    // 结算前竞争消失，无法区分对方何时迁出
    __u64 choices[CLASS_NR];      // 本核两类同时就绪时各类胜出次数，不代表切入次数
    bool shared;                  // 上次观察到另一类也在本 CPU 排队
};

// 一次运行开始或第一次遇到对方入队，从此处开始计算共同竞争的时长。
static __always_inline void service_begin(struct service_account *s, __u64 total, bool shared)
{
    s->arrival = 0;
    s->shared = shared;
    s->begin = total;
}

// 独占时只抵消该类尚未拿到的服务，不因独占产生可供未来使用的信用。
static __always_inline __s64 repay_service(__s64 excess, __u32 cls, __u64 ns)
{
    __s64 paid = (__s64)ns * SERVICE_SCALE;    // 按实际得到的处理器时间归还
    if (cls == CLASS_BATCH && excess > 0)
        return excess > paid ? excess - paid : 0;
    if (cls == CLASS_LATENCY && excess < 0)
        return excess < -paid ? excess + paid : 0;
    return excess;
}

// 正值表示响应类消耗超过目标份额。试算和结算使用同一种单位。
static __always_inline __s64 service_change(__u32 cls, __u64 shared, __u32 share)
{
    __s64 factor = cls == CLASS_LATENCY ? SERVICE_SCALE - share : -(__s64)share;    // 实际得到减去目标
    return (__s64)shared * factor;
}

// 新任务入队时内核可能还没有更新累计执行时间。竞争服务不能长于两类相遇后的实际时长。
static __always_inline __u64 shared_runtime(const struct service_account *s, __u64 total, __u64 now)
{
    __u64 used = total - s->begin;    // 内核已记录的 CPU 时间增量
    if (s->arrival && used > now - s->arrival)
        used = now - s->arrival;
    return used;
}

// 只对已确认的竞争区间结算份额。原线程的运行起点由 charge_runtime 统一推进。
static __always_inline void account_service(struct service_account *s, __u32 cls, __u64 total,
                                            __u64 delta, bool other, __u32 share, __u64 cap_ns, __u64 now)
{
    __u64 shared = s->shared ? shared_runtime(s, total, now) : 0;    // 当前段中双方有执行需求的部分
    if (shared > delta)
        shared = delta;
    s->served[cls] += delta;
    s->excess = repay_service(s->excess, cls, delta - shared);
    if (!other) {
        s->uncertain[cls] += shared;
    } else {
        s->contested[cls] += shared;
        __s64 value = s->excess + service_change(cls, shared, share);    // 本次服务后的差额
        __s64 cap = (__s64)cap_ns * SERVICE_SCALE;    // 限制跨段累计
        s->excess = value > cap ? cap : value < -cap ? -cap : value;
    }
    service_begin(s, total, other);
}

// 只在竞争时比较已用服务与短时偏好，决策不把差额换算成新的线程时间片。
static __always_inline bool batch_due(__s64 excess, __s64 bias_ns)
{
    return excess > bias_ns * SERVICE_SCALE;
}
