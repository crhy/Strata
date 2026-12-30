#pragma once

// #3: a shared adaptive expert residency manager.  The engine's adaptive tier (generate.cpp's adapt
// lambda) decides, every adaptation round, which missing experts take the slots of which residents;
// this header holds that decision as a pure function of a request trace, so a policy can be replayed
// and compared offline - in shadow mode - before it moves bytes on a live server.  No CUDA, no files,
// no server: the same code is what Strata and Hot Rod would share.
//
// Three placements over the same budget:
//   Fixed     - the static profile's set, never moved.
//   Current   - the engine's rule: a miss with a decayed count >= candidate_min takes the slot of the
//               resident with the lowest count when it beats it by min_gain; every round multiplies all
//               counts by decay (Plan v0.3 P6, generate.cpp).
//   CostAware - the issue's proposal: counts age by committed tokens (half-life), a promoted expert is
//               protected for min_residence requests, and a swap happens only when the incoming
//               expert's expected value (expected requests x the time residency saves) beats the
//               victim's by more than the migration costs, by a margin.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>
#include <vector>

namespace strata::core {

using ExpertRequest = std::pair<int32_t, int32_t>;   ///< (layer, expert): one routed expert

struct ShadowConfig {
    int32_t n_layers = 4;
    int32_t n_experts = 16;
    int64_t vram_slots = 24;        ///< the VRAM budget: expert blobs that fit at once
    int64_t ram_budget = 1ll << 30; ///< experts kept in RAM (the resident mode); the tail's misses read the file
    int adapt_every = 4;            ///< requests between adaptation rounds (the engine: verify windows)
    int adapt_swaps = 8;            ///< ceiling on the swaps of one round
    float decay = 0.7f;             ///< Current: every count is multiplied by this each round (--adapt-decay)
    float candidate_min = 2.0f;     ///< Current: a miss needs this count to be a candidate
    float min_gain = 1.5f;          ///< Current: the candidate must beat the victim by this (--adapt-min-gain)
    int64_t tokens_per_request = 1; ///< committed tokens one trace request stands for
    int64_t half_life_tokens = 120; ///< CostAware: counts age by committed tokens, not by rounds
    int64_t min_residence = 40;     ///< CostAware: requests a promoted expert is protected from eviction
    double vram_cost = 0.0;         ///< relative time of a VRAM hit (the baseline compute)
    double ram_cost = 1.0;          ///< relative time of a RAM hit (CPU compute + upload)
    double disk_cost = 4.0;         ///< relative time of a file read + upload
    double copy_cost = 0.5;         ///< relative time to move one blob into VRAM
    double margin = 0.75;           ///< CostAware: the net gain must exceed this
    int64_t blob_bytes = 1ll << 20;
};

enum class ShadowPolicy { Fixed, Current, CostAware };

struct ShadowMove {   ///< one intended move of a CostAware round, recorded without being performed
    int32_t layer = -1, in = -1, out = -1;
    double gain = 0.0;       ///< the incoming expert's value minus the victim's
    double est_saving = 0.0; ///< the time the move is estimated to save
    double est_cost = 0.0;   ///< the migration cost it is estimated to take
};

struct ShadowMetrics {
    int64_t requests = 0, vram_hits = 0, ram_hits = 0, disk_hits = 0;
    double exposed_cost = 0.0;
    int64_t migrations = 0, admission = 0, migration_bytes = 0;
    int64_t evicted_before_reuse = 0; ///< promoted experts evicted before a single resident hit
    int64_t recovery_requests = -1;    ///< requests from the burst's end to the working set fully resident
    int64_t rounds = 0;
};

struct ShadowCosts {   ///< measured copy and wait times, to compare against the estimates
    double copy_cost_per_blob = 0.0;   ///< 0: use the config's copy_cost
    double wait_per_swap = 0.0;
};

struct ShadowCostReport {
    double est_saving = 0.0, est_cost = 0.0, measured_cost = 0.0;
};

/// Age one count by committed tokens: it halves over one half-life.  Independent of adaptation rounds.
inline double shadow_age(double usage, int64_t tokens, int64_t half_life_tokens) {
    if (half_life_tokens <= 0 || tokens <= 0) return usage;
    return usage * std::pow(0.5, (double) tokens / (double) half_life_tokens);
}

/// The three-phase trace of the issue: `stable_len` requests through the working set (experts
/// 0..W-1 of every layer), then `burst_len` through a larger set - `hot` experts hit `hot_hits`
/// times per request plus `cold` ones - then `recover_len` back through the working set.
/// Deterministic: no random numbers, the same arguments give the same trace.
inline std::vector<ExpertRequest> make_phase_trace(int32_t n_layers, int32_t working_per_layer,
                                                  int32_t hot, int32_t cold, int64_t stable_len,
                                                  int64_t burst_len, int64_t recover_len,
                                                  int32_t top_k = 2, int32_t hot_hits = 1) {
    const int32_t burst_set = hot + cold;
    std::vector<ExpertRequest> trace;
    trace.reserve((size_t) (stable_len + burst_len + recover_len) * (size_t) top_k * (size_t) n_layers);
    auto phase = [&](int64_t len, int32_t base, int32_t set, int32_t h, int32_t hh) {
        for (int64_t s = 0; s < len; ++s) {
            const int32_t l = (int32_t) (s % n_layers);
            const int64_t steps = s / n_layers;
            for (int32_t j = 0; j < top_k; ++j) {
                const int32_t e = j < hh ? base + (int32_t) ((steps * top_k + j) % h)
                                         : base + h + (int32_t) ((steps * top_k + j - hh) % (set - h));
                trace.emplace_back(l, e);
            }
        }
    };
    // The working set [0, W) is stable, then the burst moves to a disjoint set [W, W+HOT+COLD) larger
    // than the VRAM budget, then back: the working set is evicted during the burst and must recover.
    phase(stable_len, 0, working_per_layer, working_per_layer, top_k);
    phase(burst_len, working_per_layer, burst_set, hot, hot_hits);
    phase(recover_len, 0, working_per_layer, working_per_layer, top_k);
    return trace;
}

namespace shadow_detail {

struct Swap { float gain; int32_t layer, in, out; };

struct Runner {
    const ShadowConfig* c = nullptr;
    std::vector<float> usage;
    std::vector<int32_t> res;          ///< slot per (layer, expert), -1 = not resident
    std::vector<int64_t> promoted_at;   ///< request of the promotion, -1 = never
    std::vector<int64_t> hits_since_promotion;
    std::vector<int64_t> resident_since;
    std::vector<char> in_ram;
    std::vector<int32_t> ram_order;     ///< most recent first
    std::vector<int32_t> free_slots;
    ShadowMetrics* m = nullptr;
    std::vector<ShadowMove>* moves = nullptr;
    int64_t request = 0;

    void init(int64_t slots) {
        const size_t n = (size_t) c->n_layers * (size_t) c->n_experts;
        usage.assign(n, 0.0f);
        res.assign(n, -1);
        promoted_at.assign(n, -1);
        hits_since_promotion.assign(n, 0);
        resident_since.assign(n, 0);
        in_ram.assign(n, 0);
        free_slots.clear();
        for (int64_t s = slots - 1; s >= 0; --s) free_slots.push_back((int32_t) s);
    }

    size_t idx(int32_t l, int32_t e) const { return (size_t) l * (size_t) c->n_experts + (size_t) e; }

    void do_swap(const Swap& s) {
        const size_t v = idx(s.layer, s.out), i = idx(s.layer, s.in);
        if (promoted_at[v] >= 0 && hits_since_promotion[v] == 0) ++m->evicted_before_reuse;
        const int32_t slot = res[v];
        res[v] = -1;
        res[i] = slot;
        promoted_at[i] = request;
        hits_since_promotion[i] = 0;
        resident_since[i] = request;
        ++m->migrations;
        m->migration_bytes += c->blob_bytes;
    }

    /// A miss takes a free slot (the cache's admission); with none free it stays a miss.
    void admit() {
        if (free_slots.empty()) return;
        const size_t x = idx(trace_l, trace_e);
        res[x] = free_slots.back();
        free_slots.pop_back();
        promoted_at[x] = request;
        hits_since_promotion[x] = 0;
        resident_since[x] = request;
        ++m->migrations;
        ++m->admission;
        m->migration_bytes += c->blob_bytes;
    }

    int32_t trace_l = 0, trace_e = 0;

    // The engine's rule, generate.cpp's adapt lambda: per layer, the most-routed misses take the
    // least-routed residents' slots when they beat them by min_gain; then every count decays.
    void adapt_current() {
        std::vector<Swap> swaps;
        std::vector<std::pair<float, int32_t>> cand, vict;
        for (int32_t l = 0; l < c->n_layers; ++l) {
            cand.clear();
            vict.clear();
            for (int32_t e = 0; e < c->n_experts; ++e) {
                const size_t x = idx(l, e);
                if (res[x] < 0) {
                    if (usage[x] >= c->candidate_min) cand.emplace_back(usage[x], e);
                } else {
                    vict.emplace_back(usage[x], e);
                }
            }
            if (cand.empty() || vict.empty()) continue;
            std::sort(cand.begin(), cand.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            const size_t nc = std::min(cand.size(), vict.size());
            std::partial_sort(vict.begin(), vict.begin() + (ptrdiff_t) nc, vict.end(),
                              [](const auto& a, const auto& b) { return a.first < b.first; });
            for (size_t k = 0; k < nc; ++k) {
                if (cand[k].first < vict[k].first + c->min_gain) break;
                swaps.push_back({cand[k].first - vict[k].first, l, cand[k].second, vict[k].second});
            }
        }
        std::sort(swaps.begin(), swaps.end(), [](const Swap& a, const Swap& b) { return a.gain > b.gain; });
        if ((int) swaps.size() > c->adapt_swaps) swaps.resize((size_t) c->adapt_swaps);
        for (const Swap& s : swaps) do_swap(s);
        for (float& v : usage) v *= c->decay;
    }

    double value_of(size_t x) const {
        const double saved = in_ram[x] ? (c->ram_cost - c->vram_cost) : (c->disk_cost - c->vram_cost);
        return (double) usage[x] * saved;
    }

    // The issue's proposal: token-based aging, a residence period, and a swap only when the incoming
    // expert's expected value beats the victim's by more than the migration cost, by a margin.
    void adapt_cost_aware() {
        const int64_t tokens = (int64_t) c->adapt_every * c->tokens_per_request;
        for (float& v : usage) v = (float) shadow_age(v, tokens, c->half_life_tokens);
        struct CMove { double net; int32_t layer, in, out; };
        std::vector<CMove> picks;
        std::vector<std::pair<double, int32_t>> cand, vict;
        for (int32_t l = 0; l < c->n_layers; ++l) {
            cand.clear();
            vict.clear();
            for (int32_t e = 0; e < c->n_experts; ++e) {
                const size_t x = idx(l, e);
                if (res[x] < 0) {
                    if (usage[x] > 0.0f) cand.emplace_back(value_of(x), e);
                } else if (request - resident_since[x] >= c->min_residence) {
                    vict.emplace_back(value_of(x), e);
                }
            }
            if (cand.empty() || vict.empty()) continue;
            std::sort(cand.begin(), cand.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            std::sort(vict.begin(), vict.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            const size_t nc = std::min(cand.size(), vict.size());
            for (size_t k = 0; k < nc; ++k) {
                const double net = cand[k].first - vict[k].first - c->copy_cost;
                if (net <= c->margin) break;
                picks.push_back({net, l, cand[k].second, vict[k].second});
            }
        }
        std::sort(picks.begin(), picks.end(), [](const CMove& a, const CMove& b) { return a.net > b.net; });
        if ((int) picks.size() > c->adapt_swaps) picks.resize((size_t) c->adapt_swaps);
        for (const CMove& p : picks) {
            do_swap({(float) p.net, p.layer, p.in, p.out});
            if (moves != nullptr)
                moves->push_back({p.layer, p.in, p.out, p.net, p.net, c->copy_cost});
        }
    }
};

}  // namespace shadow_detail

/// Replay `trace` under `policy` and measure it.  `working_set` is the original set whose recovery is
/// timed; `burst_end` is the request index where the burst ended (-1: no recovery timing).  Fixed
/// starts with the working set resident (the static profile); the adaptive policies start cold and
/// admit experts into free slots as they miss.  `moves` (when given) receives the CostAware policy's
/// intended moves, recorded without being performed.
inline ShadowMetrics run_shadow(const std::vector<ExpertRequest>& trace, ShadowPolicy policy,
                                const ShadowConfig& c, const std::vector<ExpertRequest>& working_set,
                                int64_t burst_end, std::vector<ShadowMove>* moves = nullptr) {
    ShadowMetrics m;
    shadow_detail::Runner r;
    r.c = &c;
    r.m = &m;
    r.moves = moves;
    r.init(c.vram_slots);
    const size_t n = (size_t) c.n_layers * (size_t) c.n_experts;

    if (policy == ShadowPolicy::Fixed) {
        for (const auto& [l, e] : working_set) {
            if (r.free_slots.empty()) break;
            r.res[r.idx(l, e)] = r.free_slots.back();
            r.free_slots.pop_back();
        }
    }

    int64_t recovery_done_at = -1;
    for (size_t i = 0; i < trace.size(); ++i) {
        r.request = (int64_t) i;
        r.trace_l = trace[i].first;
        r.trace_e = trace[i].second;
        const size_t x = r.idx(r.trace_l, r.trace_e);
        r.usage[x] += 1.0f;
        if (!r.in_ram[x]) {
            r.in_ram[x] = 1;
            r.ram_order.push_back((int32_t) x);
        } else if (c.ram_budget < (int64_t) n) {   // recency only matters when the RAM budget binds
            r.ram_order.erase(std::remove(r.ram_order.begin(), r.ram_order.end(), (int32_t) x),
                              r.ram_order.end());
            r.ram_order.insert(r.ram_order.begin(), (int32_t) x);
        }
        while ((int64_t) r.ram_order.size() > c.ram_budget) {
            r.in_ram[(size_t) r.ram_order.back()] = 0;
            r.ram_order.pop_back();
        }
        if (r.res[x] >= 0) {
            ++m.vram_hits;
            m.exposed_cost += c.vram_cost;
            ++r.hits_since_promotion[x];
        } else if (r.in_ram[x]) {
            ++m.ram_hits;
            m.exposed_cost += c.ram_cost;
            if (policy != ShadowPolicy::Fixed) r.admit();   // the static placement never moves
        } else {
            ++m.disk_hits;
            m.exposed_cost += c.disk_cost;
        }
        if (policy != ShadowPolicy::Fixed && c.adapt_every > 0 && (int64_t) (i + 1) % c.adapt_every == 0) {
            ++m.rounds;
            if (policy == ShadowPolicy::Current) r.adapt_current();
            else r.adapt_cost_aware();
        }
        if (policy != ShadowPolicy::Fixed && burst_end >= 0 && (int64_t) i >= burst_end && recovery_done_at < 0) {
            bool all = true;
            for (const auto& [wl, we] : working_set)
                if (r.res[r.idx(wl, we)] < 0) { all = false; break; }
            if (all) recovery_done_at = (int64_t) i;
        }
    }
    m.requests = (int64_t) trace.size();
    if (policy != ShadowPolicy::Fixed && burst_end >= 0 && burst_end <= (int64_t) trace.size())
        m.recovery_requests = recovery_done_at >= 0 ? recovery_done_at - burst_end : -1;
    return m;
}

/// The candidate's intended moves for one CostAware replay, recorded without being performed: the
/// issue's shadow pass 2.  The same moves run_shadow performs are the ones recorded here.
inline std::vector<ShadowMove> shadow_intended_moves(const std::vector<ExpertRequest>& trace,
                                                     const ShadowConfig& c,
                                                     const std::vector<ExpertRequest>& working_set,
                                                     int64_t burst_end) {
    std::vector<ShadowMove> moves;
    run_shadow(trace, ShadowPolicy::CostAware, c, working_set, burst_end, &moves);
    return moves;
}

/// Estimated saving and cost of the intended moves against measured copy and wait times.
inline ShadowCostReport shadow_cost_report(const std::vector<ShadowMove>& moves, const ShadowCosts& s,
                                           const ShadowConfig& c) {
    ShadowCostReport r;
    for (const auto& mv : moves) {
        r.est_saving += mv.est_saving;
        r.est_cost += mv.est_cost;
        r.measured_cost += (s.copy_cost_per_blob > 0.0 ? s.copy_cost_per_blob : c.copy_cost) + s.wait_per_swap;
    }
    return r;
}

}  // namespace strata::core
