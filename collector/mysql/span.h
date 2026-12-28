#pragma once

#include <linux/types.h>

// 同一请求下某一类函数的累计耗时。递归或同类嵌套只结算最外层。
struct span {
    __u64 start;    // 最外层进入时刻
    __u64 total;    // 累计耗时
    __u64 max;      // 最长单次耗时
    __u32 count;    // 完整调用次数
    __u32 depth;    // 尚未返回的同类调用层数
};

// 函数入口标记外层起点。
static inline void enter_span(struct span *s, __u64 now)
{
    if (!s->depth++)
        s->start = now;
}

// 对最外层函数返回时刻进行结算。
static inline void leave_span(struct span *s, __u64 now)
{
    if (s->depth && !--s->depth) {
        __u64 ns = now - s->start;    // 本轮路径耗时
        s->total += ns;
        ++s->count;
        if (ns > s->max)
            s->max = ns;
    }
}
