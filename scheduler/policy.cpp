// SPDX-License-Identifier: GPL-2.0
#include "scheduler.h"
#include "sched_main.skel.h"

#include <yaml-cpp/yaml.h>
#include <algorithm>

// 配置文件使用微秒，内核计时使用纳秒。
static __u64 ns(const YAML::Node &value) {
    return value.as<__u32>() * 1000ULL;
}

// 读取双类调度参数。权重和时间片必须能产生有效的运行额度。
sched_policy read_policy(const YAML::Node &config) {
    const auto latency = config["latency"];    // 响应型
    const auto batch = config["batch"];        // 常规与吞吐型
    const auto balance = config["balance"];    // 选核与迁移
    sched_policy p{};                          // 本次运行的固定策略
    p.latency_weight               = latency["weight"].as<__u32>();
    p.latency_slice_ns             = ns(latency["slice_us"]);
    p.latency_burst_budget_ns      = ns(latency["burst_us"]);
    p.class_max_debt_ns            = ns(latency["max_debt_us"]);
    p.batch_weight                 = batch["weight"].as<__u32>();
    p.batch_min_epoch_ns           = ns(batch["min_epoch_us"]);
    p.batch_max_epoch_ns           = ns(batch["max_epoch_us"]);
    p.batch_round_ns               = ns(batch["round_us"]);
    p.batch_min_run_ns             = ns(batch["min_run_us"]);
    p.batch_preempt_granularity_ns = ns(batch["preempt_granularity_us"]);
    p.scan                         = balance["scan"].as<__u32>();
    p.cooldown_ns                  = ns(balance["cooldown_us"]);
    p.same_llc_ns                  = ns(balance["same_llc_us"]);
    p.same_node_ns                 = ns(balance["same_node_us"]);
    p.remote_node_ns               = ns(balance["remote_node_us"]);

    if (!p.latency_weight || !p.batch_weight || !p.latency_slice_ns || !p.batch_min_epoch_ns ||
        p.latency_burst_budget_ns < p.latency_slice_ns || p.batch_max_epoch_ns < p.batch_min_epoch_ns ||
        p.batch_round_ns < p.batch_min_epoch_ns || p.batch_min_run_ns > p.batch_min_epoch_ns)
        throw std::runtime_error("请检查两类权重、时间片及运行额度的取值");
    if (p.scan > 32)
        throw std::runtime_error("balance.scan 的取值范围为 0 到 32");
    return p;
}

// 固定策略只在启动时应用一次，运行期间由内核结算用量。
void apply_policy(sched_main_bpf &bpf, const sched_policy &policy) {
    bpf.rodata->policy = policy;
    bpf.rodata->policy.scan = std::min(policy.scan, bpf.rodata->cpu_count - 1);
}
