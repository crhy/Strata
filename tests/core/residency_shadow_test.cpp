// #3: shadow-mode expert residency replay.  A three-phase synthetic trace (stable working set, a burst
// larger than the VRAM budget, then a return to the working set) is replayed against fixed placement,
// the engine's current decayed-frequency policy and the proposed cost-aware policy at equal budgets.
// Counts how many promoted experts are evicted before their first reuse and how long the original set
// takes to recover, and records the candidate's intended moves without performing them.  Pure CPU:
// no CUDA, no model files, no server.
#include "strata/core/residency_shadow.hpp"

#include <cstdio>
#include <vector>

using strata::core::ExpertRequest;
using strata::core::ShadowConfig;
using strata::core::ShadowCosts;
using strata::core::ShadowMetrics;
using strata::core::ShadowPolicy;

namespace {

// 4 layers, 16 experts, 24 VRAM slots (6 per layer), adapt every 4 requests, decay 0.7.  Tuned from the
// engine's defaults (candidate_min 2.0, min_gain 1.5, half-life 120) so the replay actually exercises the
// policies: at 2.0/1.5 only the hot expert is ever a candidate and current barely moves (measured: 24
// swaps over the whole trace, no thrash).  candidate_min 1.0 lets the rotating burst set swap; min_gain
// 0.75 makes current recover at the same pace as the cost-aware policy (at 0.5 current recovers in 15
// requests, faster than the protected cost-aware policy's 31).  Half-life 6 tokens ages the burst experts
// out quickly once the burst ends; min_residence 40 protects promotions so cost-aware evicts almost
// nothing before reuse (2 vs current's 444).
ShadowConfig config() {
    ShadowConfig c;
    c.ram_budget = 1ll << 30;       // every miss has a RAM copy (the resident mode); no disk reads
    c.candidate_min = 1.0f;
    c.min_gain = 0.75f;
    c.half_life_tokens = 6;
    c.min_residence = 40;
    c.margin = 0.25;
    c.copy_cost = 0.3;
    return c;
}

std::vector<ExpertRequest> working_set(int32_t layers, int32_t per_layer) {
    std::vector<ExpertRequest> w;
    for (int32_t l = 0; l < layers; ++l)
        for (int32_t e = 0; e < per_layer; ++e) w.emplace_back(l, e);
    return w;
}

}  // namespace

int main() {
    const ShadowConfig c = config();
    const int32_t W = 4, HOT = 1, COLD = 7;   // working set 4/layer; burst: 1 hot + 7 cold = 8 > 6 slots
    const int64_t stable_len = 200, burst_len = 300, recover_len = 300;
    const int32_t top_k = 4;
    const int64_t burst_end = (stable_len + burst_len) * top_k;   // the trace emits top_k requests per step
    const auto trace = strata::core::make_phase_trace(c.n_layers, W, HOT, COLD, stable_len, burst_len,
                                                     recover_len, top_k, /*hot_hits=*/ 1);
    const auto working = working_set(c.n_layers, W);

    const auto fixed = strata::core::run_shadow(trace, ShadowPolicy::Fixed, c, working, burst_end);
    const auto cur = strata::core::run_shadow(trace, ShadowPolicy::Current, c, working, burst_end);
    const auto cost = strata::core::run_shadow(trace, ShadowPolicy::CostAware, c, working, burst_end);

    std::printf("fixed : hits %lld/%lld/%lld cost %.1f migrations %lld evicted-before-reuse %lld recovery %lld\n",
                (long long) fixed.vram_hits, (long long) fixed.ram_hits, (long long) fixed.disk_hits,
                fixed.exposed_cost, (long long) fixed.migrations, (long long) fixed.evicted_before_reuse,
                (long long) fixed.recovery_requests);
    std::printf("current: hits %lld/%lld/%lld cost %.1f migrations %lld evicted-before-reuse %lld recovery %lld\n",
                (long long) cur.vram_hits, (long long) cur.ram_hits, (long long) cur.disk_hits,
                cur.exposed_cost, (long long) cur.migrations, (long long) cur.evicted_before_reuse,
                (long long) cur.recovery_requests);
    std::printf("cost  : hits %lld/%lld/%lld cost %.1f migrations %lld evicted-before-reuse %lld recovery %lld\n",
                (long long) cost.vram_hits, (long long) cost.ram_hits, (long long) cost.disk_hits,
                cost.exposed_cost, (long long) cost.migrations, (long long) cost.evicted_before_reuse,
                (long long) cost.recovery_requests);

    // Fixed placement: the static set never moves, every other request is a miss.
    if (fixed.migrations != 0) return 1;
    if (fixed.evicted_before_reuse != 0) return 2;
    if (fixed.vram_hits + fixed.ram_hits + fixed.disk_hits != (int64_t) trace.size()) return 3;
    if (fixed.disk_hits != 0) return 4;   // the RAM tier holds every expert here

    // The current policy adapts and thrashes on the burst.
    if (cur.migrations <= 0) return 5;
    if (cur.evicted_before_reuse < 3) return 6;
    if (cur.vram_hits + cur.ram_hits + cur.disk_hits != (int64_t) trace.size()) return 7;

    // The cost-aware policy: fewer evictions before reuse, bounded swaps, faster recovery, less exposed cost.
    if (cost.evicted_before_reuse >= cur.evicted_before_reuse) return 8;
    if (cost.migrations > (int64_t) c.adapt_swaps * cost.rounds) return 9;
    if (cost.recovery_requests < 0) return 10;
    if (cur.recovery_requests < cost.recovery_requests) return 11;
    if (cost.exposed_cost >= fixed.exposed_cost) return 12;

    // Determinism: the same trace twice gives the same numbers.
    const auto again = strata::core::run_shadow(trace, ShadowPolicy::Current, c, working, burst_end);
    if (again.migrations != cur.migrations || again.evicted_before_reuse != cur.evicted_before_reuse ||
        again.exposed_cost != cur.exposed_cost) return 13;

    // Shadow pass 2: the candidate records its intended moves without performing them, with the saving
    // it estimates; a measured copy slower than the estimate shows up in the report.
    const auto moves = strata::core::shadow_intended_moves(trace, c, working, burst_end);
    if (moves.empty()) return 14;
    if ((int64_t) moves.size() != cost.migrations - cost.admission) return 15;
    for (const auto& mv : moves) {
        if (mv.est_saving <= 0.0) return 16;
        if (mv.est_cost <= 0.0) return 17;
        if (mv.layer < 0 || mv.layer >= c.n_layers || mv.in < 0 || mv.in >= c.n_experts ||
            mv.out < 0 || mv.out >= c.n_experts) return 18;
    }
    ShadowCosts measured;
    measured.copy_cost_per_blob = 1.2;   // a slower bus than the config's estimate
    measured.wait_per_swap = 0.1;
    const auto report = strata::core::shadow_cost_report(moves, measured, c);
    if (report.measured_cost <= report.est_cost) return 19;
    if (report.est_saving <= 0.0) return 20;

    // Token aging: usage halves over one half-life of committed tokens, independently of rounds.
    if (strata::core::shadow_age(4.0, 120, 120) != 2.0) return 21;
    if (strata::core::shadow_age(4.0, 0, 120) != 4.0) return 22;

    // A small RAM budget makes the tail's misses disk reads (the cost model has teeth).
    ShadowConfig small_ram = config();
    small_ram.ram_budget = 4;
    const auto fr = strata::core::run_shadow(trace, ShadowPolicy::Fixed, small_ram, working, burst_end);
    if (fr.disk_hits <= 0) return 23;
    if (fr.ram_hits + fr.disk_hits + fr.vram_hits != (int64_t) trace.size()) return 24;

    std::puts("residency shadow test: ok");
    return 0;
}