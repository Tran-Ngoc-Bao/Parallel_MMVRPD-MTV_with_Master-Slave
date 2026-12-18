#include "parallel.hpp"

#include <algorithm>
#include <numeric>
#include <cmath>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <list>
#include <string>
#include <thread>
#include <random>
#include <ctime>
#include <map>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <cstdint>
#include <optional>

#include <mpi.h>
#include <nlohmann/json.hpp>

#include "config.hpp"
#include "logger.hpp"
#include "solutions.hpp"

namespace parallel {
namespace {

constexpr int TAG_JOB    = 101;
constexpr int TAG_RESULT = 102;
constexpr int TAG_ELITE_PUSH = 104;  // worker -> master: push elite
constexpr int TAG_ELITE_PULL = 105;  // worker -> master: pull request
constexpr int TAG_ELITE_REPLY = 106; // master -> worker: reply to pull request
constexpr int TAG_STATS = 107;       // worker -> master: total evaluations and elite-push counts
constexpr int TAG_EVAL_PROGRESS = 108; // worker -> master: running evaluations count, sent every 1/128 of its budget

constexpr int MASTER = 0;

// Every message is an int size followed, if size > 0, by the payload
// (MPI_CHAR) with the same tag; size == -2 is the empty signal.
void send_string_impl(int dest, int tag, const std::string& payload)
{
    int size = static_cast<int>(payload.size());
    MPI_Send(&size, 1, MPI_INT, dest, tag, MPI_COMM_WORLD);
    if (size > 0) {
        MPI_Send(payload.data(), size, MPI_CHAR, dest, tag, MPI_COMM_WORLD);
    }
}

std::string recv_string_impl(int source, int tag)
{
    MPI_Status status{};
    int size = 0;
    MPI_Recv(&size, 1, MPI_INT, source, tag, MPI_COMM_WORLD, &status);
    std::string payload(static_cast<std::size_t>(size), '\0');
    if (size > 0) {
        MPI_Recv(payload.data(), size, MPI_CHAR, source, tag, MPI_COMM_WORLD, &status);
    }
    return payload;
}

void send_job_start(int dest, std::size_t seed, std::size_t coop_seed)
{
    nlohmann::json j;
    j["seed"]         = seed;
    j["coop_seed"]    = coop_seed;
    send_string_impl(dest, TAG_JOB, j.dump());
}

// No elite available to send, but the worker should keep running.
void send_empty_signal(int dest, int tag)
{
    int size = -2;
    MPI_Send(&size, 1, MPI_INT, dest, tag, MPI_COMM_WORLD);
}

static void randomize_worker_adaptive_hyperparams(Config& cfg)
{
    if (!cfg.randomize_worker_adaptive_hyperparams) {
        return;
    }

    std::mt19937_64 rng(cfg.seed ? *cfg.seed
                                 : static_cast<std::uint64_t>(std::random_device{}()));

    const std::size_t adaptive_iterations_base = std::max<std::size_t>(1, cfg.adaptive_iterations);
    const std::size_t adaptive_pull_segments_base = std::max<std::size_t>(1, cfg.adaptive_pull_elite_segments);

    const std::size_t iter_min = std::max<std::size_t>(1, adaptive_iterations_base - 3);
    const std::size_t iter_max = std::max<std::size_t>(iter_min, adaptive_iterations_base + 3);
    const std::size_t segment_min = std::max<std::size_t>(1, adaptive_pull_segments_base - 2);
    const std::size_t segment_max = std::max<std::size_t>(segment_min, adaptive_pull_segments_base + 2);

    std::uniform_int_distribution<std::size_t> iter_dist(iter_min, iter_max);
    std::uniform_int_distribution<std::size_t> segment_dist(segment_min, segment_max);

    cfg.adaptive_iterations = iter_dist(rng);
    cfg.adaptive_pull_elite_segments = segment_dist(rng);
}

enum class PullReply { Solution, Empty };

// Sentinel: size == -2 means Empty (see send_empty_signal).
static PullReply recv_pull_reply(int source, int tag, Solution& solution)
{
    MPI_Status status{};
    int size = 0;
    MPI_Recv(&size, 1, MPI_INT, source, tag, MPI_COMM_WORLD, &status);
    if (size == -2) return PullReply::Empty;

    std::string payload(static_cast<std::size_t>(size), '\0');
    if (size > 0) {
        MPI_Recv(payload.data(), size, MPI_CHAR, source, tag, MPI_COMM_WORLD, &status);
    }
    solution = Solution::from_json(nlohmann::json::parse(payload));
    return PullReply::Solution;
}

struct JobStart { std::size_t seed; std::size_t coop_seed; };
JobStart recv_job_start(int source)
{
    nlohmann::json j = nlohmann::json::parse(recv_string_impl(source, TAG_JOB));
    return {j.value("seed", std::size_t{0}), j.value("coop_seed", std::size_t{0})};
}

void send_solution(int dest, int tag, const Solution& solution)
{
    send_string_impl(dest, tag, solution.to_json().dump());
}

// Elite pushes are sent without blocking the worker's search: each send is
// kept (payload and requests) until it completes.
struct PendingSend {
    int size = 0;
    std::string payload;
    MPI_Request req_size    = MPI_REQUEST_NULL;
    MPI_Request req_payload = MPI_REQUEST_NULL;
};

void reap_completed_sends(std::list<PendingSend>& pending)
{
    for (auto it = pending.begin(); it != pending.end(); ) {
        int done_size = 0, done_payload = 0;
        MPI_Test(&it->req_size, &done_size, MPI_STATUS_IGNORE);
        MPI_Test(&it->req_payload, &done_payload, MPI_STATUS_IGNORE);
        if (done_size && done_payload) it = pending.erase(it);
        else ++it;
    }
}

void send_solution_async(int dest, int tag, const Solution& solution,
                          std::list<PendingSend>& pending)
{
    reap_completed_sends(pending);

    pending.emplace_back();
    PendingSend& p = pending.back();
    p.payload = solution.to_json().dump();
    p.size    = static_cast<int>(p.payload.size());
    MPI_Isend(&p.size, 1, MPI_INT, dest, tag, MPI_COMM_WORLD, &p.req_size);
    if (p.size > 0) {
        MPI_Isend(p.payload.data(), p.size, MPI_CHAR, dest, tag, MPI_COMM_WORLD, &p.req_payload);
    }
}

void wait_all_pending_sends(std::list<PendingSend>& pending)
{
    for (auto& p : pending) {
        MPI_Wait(&p.req_size, MPI_STATUS_IGNORE);
        MPI_Wait(&p.req_payload, MPI_STATUS_IGNORE);
    }
    pending.clear();
}

void send_stats(int dest, std::size_t total_evaluations, std::size_t push_count,
                 std::size_t pull_round_improved_count, std::size_t iterations)
{
    nlohmann::json j;
    j["total_evaluations"]        = total_evaluations;
    j["push_count"]               = push_count;
    j["pull_round_improved_count"] = pull_round_improved_count;
    j["iterations"]              = iterations;
    send_string_impl(dest, TAG_STATS, j.dump());
}

void recv_stats(int source, std::size_t& total_evaluations, std::size_t& push_count,
                 std::size_t& pull_round_improved_count, std::size_t& iterations)
{
    nlohmann::json j = nlohmann::json::parse(recv_string_impl(source, TAG_STATS));
    pull_round_improved_count = j.at("pull_round_improved_count").get<std::size_t>();
    total_evaluations = j.at("total_evaluations").get<std::size_t>();
    push_count        = j.at("push_count").get<std::size_t>();
    iterations        = j.at("iterations").get<std::size_t>();
}

// Cost comparison tolerance for floating-point solution costs.
static bool is_significantly_better(double fx, double fe)
{
    return fx < fe - 1e-9 * std::max(1.0, fe);
}

// Structural distance of the elite pool: edge_distance under edge-crowding,
// td_distance otherwise.
static double structural_distance(const Solution& a, const Solution& b,
                                  cli::EliteReplaceStrategy replace_strategy)
{
    return replace_strategy == cli::EliteReplaceStrategy::EdgeCrowding
        ? static_cast<double>(a.edge_distance(b)) : a.td_distance(b);
}

// offered: true iff at least one elite from a worker other than the
// requester exists in the pool. solution: non-null iff that elite was
// actually sent (offered && accepted).
struct PickResult {
    bool offered = false;
    const Solution* solution = nullptr;
};

struct ElitePool {
    explicit ElitePool(std::size_t keep_count, std::uint64_t seed = std::random_device{}())
        : keep_count(keep_count), rng(seed) {}

    bool consider(Solution candidate, int source_worker, cli::EliteReplaceStrategy replace_strategy)
    {

        if (solutions.size() < keep_count) {
            // Reject exact duplicates even while the pool still has room.
            for (const auto& e : solutions) {
                if (candidate.is_structural_duplicate(e.sol)) return false;
            }
            solutions.push_back({std::move(candidate), source_worker, 0, next_seq++, {}});
            return true;
        }

        auto find_replacement = [&](auto prefer) -> std::optional<std::size_t> {
            std::optional<std::size_t> best;
            double best_diff = std::numeric_limits<double>::infinity();

            for (std::size_t i = 0; i < solutions.size(); ++i) {
                double diff = structural_distance(candidate, solutions[i].sol, replace_strategy);
                if (!best || diff < best_diff || (diff == best_diff && prefer(i, *best))) {
                    best_diff = diff;
                    best = i;
                }
            }
            return best;
        };

        auto is_older = [&](std::size_t i, std::size_t than) {
            return solutions[i].insertion_seq < solutions[than].insertion_seq;
        };

        std::optional<std::size_t> chosen;
        switch (replace_strategy) {
            case cli::EliteReplaceStrategy::TDCrowding:
            case cli::EliteReplaceStrategy::EdgeCrowding: {
                // Replace the pool's closest match to `candidate` (tie-break:
                // worst cost, then oldest), but only if significantly better.
                std::optional<std::size_t> target = find_replacement(
                    [&](std::size_t i, std::size_t than) {
                        double ci = solutions[i].sol.cost(), ct = solutions[than].sol.cost();
                        return ci != ct ? ci > ct : is_older(i, than);
                    });
                if (target && is_significantly_better(candidate.cost(), solutions[*target].sol.cost())) {
                    chosen = target;
                }
                break;
            }

            case cli::EliteReplaceStrategy::QualityOnly: {
                // Replace the worst-cost entry (tie-break: oldest), if the candidate beats it.
                std::size_t worst = 0;
                for (std::size_t i = 1; i < solutions.size(); ++i) {
                    double ci = solutions[i].sol.cost(), cw = solutions[worst].sol.cost();
                    if (ci > cw || (ci == cw && is_older(i, worst))) worst = i;
                }
                if (is_significantly_better(candidate.cost(), solutions[worst].sol.cost())) {
                    chosen = worst;
                }
                break;
            }

            case cli::EliteReplaceStrategy::RandomTarget: {
                std::uniform_int_distribution<std::size_t> dist(0, solutions.size() - 1);
                std::size_t idx = dist(rng);
                if (is_significantly_better(candidate.cost(), solutions[idx].sol.cost())) {
                    chosen = idx;
                }
                break;
            }
        }

        // The worst dead entry, for a live candidate the strategy rejected.
        if (!chosen && dead_on_ && !dead(candidate.cost(), source_worker, {})) {
            bool duplicate = false;
            for (const auto& e : solutions) duplicate = duplicate || candidate.is_structural_duplicate(e.sol);
            for (std::size_t i = 0; i < solutions.size() && !duplicate; ++i)
                if (is_dead(solutions[i]) &&
                    (!chosen || solutions[i].sol.cost() > solutions[*chosen].sol.cost()))
                    chosen = i;
            if (chosen) ++dead_replaced_;
        }

        if (chosen) {
            solutions[*chosen] = {std::move(candidate), source_worker, 0, next_seq++, {}};
            return true;
        }
        return false;
    }

    bool empty() const
    {
        return solutions.empty();
    }

    double best_cost() const
    {
        double m = std::numeric_limits<double>::infinity();
        for (const auto& e : solutions) m = std::min(m, e.sol.cost());
        return m;
    }

    std::size_t size() const
    {
        return solutions.size();
    }

    std::size_t dead_replaced() const { return dead_replaced_; }   // dead entries replaced

    // Dead entries (Selective accept): an entry is dead once every requester it
    // may still be sent to (not its source, not sent yet) would reject it on
    // cost, i.e. cost > (1 + tolerance_pct / 100) * that requester's best.
    void enable_dead(double tolerance_pct, const std::vector<int>& requesters)
    {
        dead_on_ = true;
        dead_factor_ = 1.0 + tolerance_pct / 100.0;
        requester_best_.clear();
        for (int r : requesters) requester_best_.push_back({r, std::numeric_limits<double>::infinity()});
    }
    // A requester's personal best (from its pushes, pull requests and result).
    void note_best(int requester, double cost)
    {
        for (auto& rb : requester_best_)
            if (rb.first == requester) rb.second = std::min(rb.second, cost);
    }

    std::vector<double> costs() const
    {
        std::vector<double> result;
        result.reserve(solutions.size());
        for (const auto& e : solutions) result.push_back(e.sol.cost());
        return result;
    }

    // Average pairwise structural (td) distance across all elites currently
    // in the pool: div = 2/(m*(m-1)) * sum over all C(m,2) pairs. td_distance
    // is already normalized to [0,1], so no extra scaling is needed here.
    double diversity() const
    {
        const std::size_t m = solutions.size();
        if (m < 2) return 0.0;

        double sum = 0.0;
        for (std::size_t i = 0; i < m; ++i) {
            for (std::size_t j = i + 1; j < m; ++j) {
                sum += solutions[i].sol.td_distance(solutions[j].sol);
            }
        }
        return 2.0 * sum
             / (static_cast<double>(m) * static_cast<double>(m - 1));
    }

    // The candidates are the elites neither from the requesting worker
    // (excluded_worker) nor already sent to it (an elite is never sent twice
    // to the same worker: it already searched from it). offered = false if
    // there is none. Otherwise solution is non-null unless Selective accept
    // rejects it (quality vs. requester's personal best, diversity vs.
    // requester's current solution); only a sent elite is recorded as sent.
    PickResult pick_for_dispatch(int excluded_worker, std::mt19937& rng, cli::ElitePullStrategy strategy,
                                  cli::ElitePullAcceptStrategy accept_strategy,
                                  cli::EliteReplaceStrategy replace_strategy,
                                  const Solution* requester_personal_best,
                                  const Solution* requester_current)
    {
        std::vector<std::size_t> candidates;
        for (std::size_t i = 0; i < solutions.size(); ++i) {
            if (solutions[i].source_worker != excluded_worker && !sent_to(i, excluded_worker)
                && !is_dead(solutions[i])) {   // a dead entry is never sent
                candidates.push_back(i);
            }
        }
        if (candidates.empty()) {
            return {false, nullptr};
        }

        std::size_t picked_idx = 0;
        auto mark_and_return = [&](std::size_t idx) -> const Solution* {
            ++solutions[idx].pull_count;
            picked_idx = idx;
            return &solutions[idx].sol;
        };
        // The picked elite is sent: never offered to this requester again.
        auto send = [&]() -> PickResult {
            solutions[picked_idx].sent_to.push_back(excluded_worker);
            return {true, &solutions[picked_idx].sol};
        };

        auto pick_random = [&]() -> const Solution* {
            std::uniform_int_distribution<std::size_t> dist(0, candidates.size() - 1);
            return mark_and_return(candidates[dist(rng)]);
        };

        auto pick_topk = [&](std::size_t k) -> const Solution* {
            std::vector<std::size_t> sorted = candidates;
            std::sort(sorted.begin(), sorted.end(), [&](std::size_t lhs, std::size_t rhs) {
                return solutions[lhs].sol.cost() < solutions[rhs].sol.cost();
            });
            k = std::min(k, sorted.size());
            std::uniform_int_distribution<std::size_t> dist(0, k - 1);
            return mark_and_return(sorted[dist(rng)]);
        };

        auto pick_rank_based = [&]() -> const Solution* {
            std::vector<std::size_t> sorted = candidates;
            std::sort(sorted.begin(), sorted.end(), [&](std::size_t lhs, std::size_t rhs) {
                return solutions[lhs].sol.cost() < solutions[rhs].sol.cost();
            });
            // Rank 1 = lowest cost (best). weight(rank) = (m-rank+1) / (1+...+m).
            const std::size_t m = sorted.size();
            const double denom = static_cast<double>(m) * static_cast<double>(m + 1) / 2.0;
            std::vector<double> weights(m);
            for (std::size_t i = 0; i < m; ++i) {
                const std::size_t rank = i + 1;
                weights[i] = static_cast<double>(m - rank + 1) / denom;
            }
            std::discrete_distribution<std::size_t> dist(weights.begin(), weights.end());
            return mark_and_return(sorted[dist(rng)]);
        };

        auto pick_pullcount_based = [&]() -> const Solution* {
            std::vector<double> weights;
            weights.reserve(candidates.size());
            for (std::size_t idx : candidates) {
                weights.push_back(1.0 / (1.0 + static_cast<double>(solutions[idx].pull_count)));
            }
            const double sum = std::accumulate(weights.begin(), weights.end(), 0.0);
            for (double& w : weights) w /= sum;
            std::discrete_distribution<std::size_t> dist(weights.begin(), weights.end());
            return mark_and_return(candidates[dist(rng)]);
        };

        const Solution* picked = nullptr;
        switch (strategy) {
            case cli::ElitePullStrategy::Random:    picked = pick_random(); break;
            case cli::ElitePullStrategy::TopK: {
                // derive k from the filtered candidate count, rounded up
                std::size_t k = (candidates.size() + 1) / 2;
                picked = pick_topk(k);
                break;
            }
            case cli::ElitePullStrategy::Rank:      picked = pick_rank_based(); break;
            case cli::ElitePullStrategy::PullCount: picked = pick_pullcount_based(); break;
            case cli::ElitePullStrategy::Off:       picked = pick_random(); break;
        }

        if (accept_strategy != cli::ElitePullAcceptStrategy::Selective) {
            return send();
        }

        // Selective: pull_count above is incremented regardless of the
        // accept/reject outcome below.
        const double cost_e = picked->cost();
        const double cost_personal_best = requester_personal_best->cost();
        const double quality_tolerance = 1.0 + global_config().elite_pull_quality_tolerance_pct / 100.0;
        const bool tolerance_satisfied = cost_e <= quality_tolerance * cost_personal_best;
        if (cost_e < cost_personal_best) {
            return send();
        }
        if (!tolerance_satisfied) {
            return {true, nullptr};
        }
        std::vector<double> d_values;
        d_values.reserve(candidates.size());
        for (std::size_t idx : candidates) {
            const double d = structural_distance(*requester_current, solutions[idx].sol, replace_strategy);
            if (d > 0.0) d_values.push_back(d);
        }
        if (!d_values.empty()) {
            const double mean_d = std::accumulate(d_values.begin(), d_values.end(), 0.0)
                                 / static_cast<double>(d_values.size());
            const double d_e = structural_distance(*requester_current, *picked, replace_strategy);
            if (d_e > mean_d) {
                return send();
            }
        }
        return {true, nullptr};
    }

private:
    struct Entry {
        Solution sol;
        int source_worker;
        std::size_t pull_count = 0;
        std::size_t insertion_seq = 0;
        std::vector<int> sent_to;   // the requesters it was sent to
    };

    std::size_t keep_count;
    std::vector<Entry> solutions;

    bool sent_to(std::size_t i, int requester) const
    {
        const auto& v = solutions[i].sent_to;
        return std::find(v.begin(), v.end(), requester) != v.end();
    }
    std::size_t next_seq = 0;
    std::size_t dead_replaced_ = 0;
    bool dead_on_ = false;
    double dead_factor_ = 1.0;
    std::vector<std::pair<int, double>> requester_best_;   // unknown best: infinity

    bool is_dead(const Entry& e) const { return dead_on_ && dead(e.sol.cost(), e.source_worker, e.sent_to); }
    bool dead(double cost, int source, const std::vector<int>& sent) const
    {
        if (requester_best_.empty()) return false;
        for (const auto& [r, best] : requester_best_) {
            if (r == source || std::find(sent.begin(), sent.end(), r) != sent.end()) continue;
            if (cost <= dead_factor_ * best) return false;   // r could still take it
        }
        return true;
    }
    std::mt19937_64 rng;
};

std::size_t compute_elite_pool_size(const Config& cfg, int world_size)
{
    // Non-zero override bypasses the elite_pool_factor formula entirely.
    if (cfg.elite_pool_size != 0) return cfg.elite_pool_size;

    constexpr std::size_t kMinClamp = 2;
    constexpr std::size_t kMaxClamp = 20;

    const double scaled = cfg.elite_pool_factor * std::sqrt(static_cast<double>(cfg.customers_count)) * static_cast<double>(world_size - 1);
    const std::size_t derived = static_cast<std::size_t>(std::ceil(scaled));
    return std::clamp(derived, kMinClamp, kMaxClamp);
}

// Master (MPI rank 0): hands out the jobs, keeps the elite pool, answers
// pull requests and collects results and statistics.
static Solution master_loop(int world_size)
{
    const auto t0 = std::chrono::steady_clock::now();
    const Config base_cfg = global_config();
    // The master writes the run's files; the workers do not log.
    if (!base_cfg.outputs.empty()) std::filesystem::create_directories(base_cfg.outputs);
    const cli::EliteReplaceStrategy elite_replace_strategy = base_cfg.elite_replace_strategy;
    std::optional<Solution> best_solution;
    const std::size_t elite_keep_count = compute_elite_pool_size(base_cfg, world_size);
    const std::size_t base_seed = base_cfg.seed ? *base_cfg.seed : 1;
    ElitePool elite_pool(elite_keep_count, base_seed);
    // Dead elites (Selective, see ElitePool::enable_dead): the pool follows
    // each worker's personal best, from its pushes, pull requests and result.
    if (base_cfg.elite_pull_accept_strategy == cli::ElitePullAcceptStrategy::Selective) {
        std::vector<int> ranks;
        for (int r = 1; r < world_size; ++r) ranks.push_back(r);
        elite_pool.enable_dead(base_cfg.elite_pull_quality_tolerance_pct, ranks);
    }
    auto note_best = [&](int rank, double cost) { elite_pool.note_best(rank, cost); };
    const auto t1 = std::chrono::steady_clock::now();
    std::vector<std::size_t> worker_search_seeds(static_cast<std::size_t>(world_size - 1), 0);
    std::vector<std::size_t> worker_coop_seeds(static_cast<std::size_t>(world_size - 1), 0);
    // Lazily seeded from each worker's coop_seed on its first pull request,
    // then left to evolve across subsequent pulls (never re-seeded).
    std::unordered_map<int, std::mt19937> worker_pull_rngs;

    std::vector<bool> worker_running(static_cast<std::size_t>(world_size), false);
    std::size_t active_workers = 0;
    std::size_t total_evaluations = 0;
    std::size_t total_worker_iterations = 0;
    std::size_t total_push_count = 0;
    std::size_t accepted_push_count = 0;
    std::size_t pull_request_count = 0;
    std::size_t pull_offer_count = 0;
    std::size_t pull_accept_count = 0;
    // Per-worker request counts only -- offer/accept are tracked globally
    // above (that's the granularity exp2/c and exp2/d actually need).
    std::vector<std::size_t> worker_pull_request_counts_by_rank(static_cast<std::size_t>(world_size), 0);
    std::size_t total_pull_round_improved_count = 0;
    std::vector<std::size_t> worker_pull_round_improved_counts_by_rank(static_cast<std::size_t>(world_size), 0);

    const std::size_t evaluation_budget =
        base_cfg.max_evaluations * static_cast<std::size_t>(world_size - 1);
    std::vector<std::size_t> latest_worker_evals(static_cast<std::size_t>(world_size), 0);
    std::size_t next_checkpoint = 0;
    // Pool's own best cost (exp2/a) vs. true best solution found (exp2/d/e/f) -- can diverge under quality-only/random-target.
    std::vector<double> best_cost_by_checkpoint(9, 0.0);
    std::vector<double> best_solution_cost_by_checkpoint(9, 0.0);
    std::vector<double> diversity_by_checkpoint(9, 0.0);
    std::vector<bool> checkpoint_captured(9, false);

    // Time-based analog of the checkpoints above: an 8-way split of time_limit,
    // clocked from the last worker's first elite push (its constructed root)
    // rather than t1, so worker start-up/construction time isn't counted.
    const double time_checkpoint_limit = base_cfg.time_limit;
    std::size_t next_time_checkpoint = 0;
    std::vector<double> best_solution_cost_by_time_checkpoint(9, 0.0);
    std::vector<bool> time_checkpoint_captured(9, false);
    std::optional<double> best_initial_cost;
    std::optional<std::chrono::steady_clock::time_point> time_checkpoint_origin;
    std::vector<bool> worker_first_push_seen(static_cast<std::size_t>(world_size), false);
    std::size_t initial_push_reports = 0;

    auto current_running_total = [&]() {
        std::size_t total = 0;
        for (int r = 1; r < world_size; ++r) total += latest_worker_evals[static_cast<std::size_t>(r)];
        return total;
    };

    // Guards against an empty pool / no best_solution yet (would serialize
    // as JSON null) -- skips and retries on a later call instead.
    auto capture_checkpoint = [&](std::size_t idx) {
        if (checkpoint_captured[idx] || elite_pool.empty() || !best_solution) return;
        best_cost_by_checkpoint[idx] = elite_pool.best_cost();
        best_solution_cost_by_checkpoint[idx] = best_solution->cost();
        diversity_by_checkpoint[idx] = elite_pool.diversity();
        checkpoint_captured[idx] = true;
    };

    auto capture_due_checkpoints = [&]() {
        if (evaluation_budget == 0) return;
        std::size_t running_total = current_running_total();
        if (next_checkpoint == 0) {
            if (running_total == 0) return;
            capture_checkpoint(0);
            if (!checkpoint_captured[0]) return;  // pool still empty, retry later
            next_checkpoint = 1;
        }
        // Checkpoint 8 excluded here -- left to the post-loop catch-up so
        // it always reflects the true final best_solution.
        while (next_checkpoint <= 7 &&
               running_total >= evaluation_budget * next_checkpoint / 8) {
            capture_checkpoint(next_checkpoint);
            ++next_checkpoint;
        }
    };

    auto capture_time_checkpoint = [&](std::size_t idx) {
        if (time_checkpoint_captured[idx]) return;
        if (idx == 0) {
            // cp0 = best initial solution; only valid once every worker has
            // pushed its constructed root.
            if (initial_push_reports < static_cast<std::size_t>(world_size - 1)) return;
            best_solution_cost_by_time_checkpoint[0] = *best_initial_cost;
        } else {
            if (!best_solution) return;
            best_solution_cost_by_time_checkpoint[idx] = best_solution->cost();
        }
        time_checkpoint_captured[idx] = true;
    };

    auto capture_due_time_checkpoints = [&]() {
        if (time_checkpoint_limit <= 0.0 || !time_checkpoint_origin) return;
        const double elapsed = std::chrono::duration<double>(
            std::chrono::steady_clock::now() - *time_checkpoint_origin).count();
        if (next_time_checkpoint == 0) {
            capture_time_checkpoint(0);
            if (!time_checkpoint_captured[0]) return;
            next_time_checkpoint = 1;
        }
        // Checkpoint 8 excluded here -- left to the post-loop catch-up so it
        // always reflects the true final best_solution.
        while (next_time_checkpoint <= 7 &&
               elapsed >= time_checkpoint_limit * static_cast<double>(next_time_checkpoint) / 8.0) {
            capture_time_checkpoint(next_time_checkpoint);
            ++next_time_checkpoint;
        }
    };

    auto start_worker = [&](int worker_rank) {
        const std::size_t search_seed = base_seed + static_cast<std::size_t>(worker_rank);
        const std::size_t coop_seed   = 10000 + base_seed + static_cast<std::size_t>(worker_rank);
        worker_search_seeds[static_cast<std::size_t>(worker_rank - 1)] = search_seed;
        worker_coop_seeds[static_cast<std::size_t>(worker_rank - 1)]   = coop_seed;
        send_job_start(worker_rank, search_seed, coop_seed);
        worker_running[static_cast<std::size_t>(worker_rank)] = true;
        ++active_workers;
    };

    for (int worker_rank = 1; worker_rank < world_size; ++worker_rank) {
        start_worker(worker_rank);
    }

    while (active_workers > 0) {
        bool processed = false;
        capture_due_time_checkpoints();

        // Handle elite pushes from workers
        for (;;) {
            MPI_Status status{};
            int ready = 0;
            MPI_Iprobe(MPI_ANY_SOURCE, TAG_ELITE_PUSH, MPI_COMM_WORLD, &ready, &status);
            if (!ready) break;
            const std::string payload = recv_string_impl(status.MPI_SOURCE, TAG_ELITE_PUSH);
            processed = true;
            const int worker_rank = status.MPI_SOURCE;
            Solution elite = Solution::from_json(nlohmann::json::parse(payload));
            // Time-limit runs only: a worker's first push is its constructed
            // root -> feeds cp0, and the last one to arrive starts the
            // time-checkpoint clock. (Eval-limit runs checkpoint differently.)
            if (time_checkpoint_limit > 0.0
                && !worker_first_push_seen[static_cast<std::size_t>(worker_rank)]) {
                worker_first_push_seen[static_cast<std::size_t>(worker_rank)] = true;
                ++initial_push_reports;
                const double root_cost = elite.cost();
                if (!best_initial_cost || root_cost < *best_initial_cost) best_initial_cost = root_cost;
                if (initial_push_reports == static_cast<std::size_t>(world_size - 1)) {
                    time_checkpoint_origin = std::chrono::steady_clock::now();
                }
            }
            if (!best_solution || elite.cost() < best_solution->cost()) {
                best_solution = elite;
            }
            if (elite.feasible) note_best(worker_rank, elite.cost());
            if (elite_pool.consider(std::move(elite), worker_rank, elite_replace_strategy)) {
                ++accepted_push_count;
            }
        }

        // Handle evaluation-progress reports from workers
        for (;;) {
            MPI_Status status{};
            int ready = 0;
            MPI_Iprobe(MPI_ANY_SOURCE, TAG_EVAL_PROGRESS, MPI_COMM_WORLD, &ready, &status);
            if (!ready) break;
            const std::string payload = recv_string_impl(status.MPI_SOURCE, TAG_EVAL_PROGRESS);
            processed = true;
            const int worker_rank = status.MPI_SOURCE;
            nlohmann::json j = nlohmann::json::parse(payload);
            latest_worker_evals[static_cast<std::size_t>(worker_rank)] =
                j.at("evaluations").get<std::size_t>();
            capture_due_checkpoints();
        }

        // Handle elite pull from workers
        for (;;) {
            MPI_Status status{};
            int ready = 0;
            MPI_Iprobe(MPI_ANY_SOURCE, TAG_ELITE_PULL, MPI_COMM_WORLD, &ready, &status);
            if (!ready) break;
            const std::string payload = recv_string_impl(status.MPI_SOURCE, TAG_ELITE_PULL);
            processed = true;
            const int worker_rank = status.MPI_SOURCE;
            nlohmann::json pull_req = nlohmann::json::parse(payload);
            const std::size_t worker_coop_seed = pull_req.value("seed", std::size_t{0});
            std::optional<Solution> requester_personal_best;
            if (pull_req.contains("personal_best")) {
                requester_personal_best = Solution::from_json(pull_req.at("personal_best"));
                if (requester_personal_best->feasible) note_best(worker_rank, requester_personal_best->cost());
            }
            std::optional<Solution> requester_current;
            if (pull_req.contains("current")) {
                requester_current = Solution::from_json(pull_req.at("current"));
            }

            ++pull_request_count;
            ++worker_pull_request_counts_by_rank[static_cast<std::size_t>(worker_rank)];

            const Solution* elite_to_send = nullptr;
            if (!elite_pool.empty()) {
                auto it = worker_pull_rngs.try_emplace(
                    worker_rank, static_cast<unsigned>(worker_coop_seed)).first;
                PickResult pick = elite_pool.pick_for_dispatch(
                    worker_rank, it->second, base_cfg.elite_pull_strategy,
                    base_cfg.elite_pull_accept_strategy,
                    elite_replace_strategy,
                    requester_personal_best ? &*requester_personal_best : nullptr,
                    requester_current ? &*requester_current : nullptr);
                if (pick.offered) ++pull_offer_count;
                if (pick.solution) ++pull_accept_count;
                elite_to_send = pick.solution;
            }

            if (elite_to_send) {
                send_solution(worker_rank, TAG_ELITE_REPLY, *elite_to_send);
            } else {
                send_empty_signal(worker_rank, TAG_ELITE_REPLY);
            }
        }

        // Handle final results from workers
        for (;;) {
            MPI_Status status{};
            int ready = 0;
            MPI_Iprobe(MPI_ANY_SOURCE, TAG_RESULT, MPI_COMM_WORLD, &ready, &status);
            if (!ready) break;
            const std::string payload = recv_string_impl(status.MPI_SOURCE, TAG_RESULT);
            processed = true;
            const int worker_rank = status.MPI_SOURCE;
            Solution result = Solution::from_json(nlohmann::json::parse(payload));
            bool result_is_new_best = !best_solution || result.cost() < best_solution->cost();
            if (result_is_new_best) {
                best_solution = result;
            }
            if (result.feasible) note_best(worker_rank, result.cost());
            elite_pool.consider(std::move(result), worker_rank, elite_replace_strategy);

            std::size_t worker_evaluations = 0;
            std::size_t worker_push_count = 0;
            std::size_t worker_pull_round_improved_count = 0;
            std::size_t worker_iterations = 0;
            recv_stats(worker_rank, worker_evaluations, worker_push_count,
                       worker_pull_round_improved_count, worker_iterations);
            total_evaluations += worker_evaluations;
            total_push_count  += worker_push_count;
            total_pull_round_improved_count += worker_pull_round_improved_count;
            total_worker_iterations += worker_iterations;
            worker_pull_round_improved_counts_by_rank[static_cast<std::size_t>(worker_rank)] =
                worker_pull_round_improved_count;
            latest_worker_evals[static_cast<std::size_t>(worker_rank)] = worker_evaluations;
            capture_due_checkpoints();
            capture_due_time_checkpoints();

            worker_running[static_cast<std::size_t>(worker_rank)] = false;
            --active_workers;
        }

        if (!processed) {
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }

    if (evaluation_budget > 0) {
        for (std::size_t idx = 0; idx <= 8; ++idx) {
            capture_checkpoint(idx);
        }
    }

    if (time_checkpoint_limit > 0.0) {
        for (std::size_t idx = 0; idx <= 8; ++idx) {
            capture_time_checkpoint(idx);
        }
    }

    const auto t2 = std::chrono::steady_clock::now();

    const double init_sec = std::chrono::duration<double>(t1 - t0).count();
    const double loop_sec = std::chrono::duration<double>(t2 - t1).count();
    const double total_sec = std::chrono::duration<double>(t2 - t0).count();
    std::cerr << std::fixed << std::setprecision(6)
              << "Timing (mode=parallel-master-slave, unit=s): init="
              << init_sec << " search=" << loop_sec
              << " total=" << total_sec << "\n";

    std::cerr << "Pull accept count: " << pull_accept_count << "/" << pull_offer_count
              << " (requests: " << pull_request_count << ")\n";

    std::vector<std::size_t> worker_pull_request_counts(static_cast<std::size_t>(world_size - 1), 0);
    std::vector<std::size_t> worker_pull_round_improved_counts(static_cast<std::size_t>(world_size - 1), 0);
    for (int worker_rank = 1; worker_rank < world_size; ++worker_rank) {
        worker_pull_request_counts[static_cast<std::size_t>(worker_rank - 1)] =
            worker_pull_request_counts_by_rank[static_cast<std::size_t>(worker_rank)];
        worker_pull_round_improved_counts[static_cast<std::size_t>(worker_rank - 1)] =
            worker_pull_round_improved_counts_by_rank[static_cast<std::size_t>(worker_rank)];
    }

    Logger logger;
    logger.elite_dead_replaced = elite_pool.dead_replaced();
    logger.finalize(*best_solution, 0, 0, 0, 0, 0, 0.0, 0.0,
                     total_evaluations, total_push_count, accepted_push_count,
                     evaluation_budget,
                     evaluation_budget > 0 ? best_cost_by_checkpoint : std::vector<double>{},
                     elite_pool.size(), elite_pool.diversity(), elite_pool.costs(),
                     worker_search_seeds, worker_coop_seeds,
                     pull_offer_count, pull_accept_count,
                     pull_request_count, worker_pull_request_counts,
                     evaluation_budget > 0 ? best_solution_cost_by_checkpoint : std::vector<double>{},
                     evaluation_budget > 0 ? diversity_by_checkpoint : std::vector<double>{},
                     total_pull_round_improved_count, worker_pull_round_improved_counts,
                     time_checkpoint_limit > 0.0 ? best_solution_cost_by_time_checkpoint
                                                 : std::vector<double>{},
                     time_checkpoint_limit,
                     total_worker_iterations);
    return *best_solution;
}

// Worker (MPI rank >= 1): one tabu search with its own config (seed,
// randomized adaptive hyperparameters), talking to the master only.
static void worker_loop()
{
    const Config base_cfg = global_config();
    auto [seed, coop_seed] = recv_job_start(MASTER);

    Config worker_cfg = base_cfg;
    worker_cfg.seed = seed;
    worker_cfg.disable_logging = true;
    randomize_worker_adaptive_hyperparams(worker_cfg);
    // This process's global config from now on.
    set_global_config(std::move(worker_cfg));
    const Config& cfg = global_config();
    Solution root = Solution::initialize();

    std::list<PendingSend> pending_pushes;
    std::size_t push_count = 0;
    std::size_t pull_round_improved_count = 0;

    Solution::EliteHooks hooks;
    hooks.push_elite = [&](const Solution& elite) {
        send_solution_async(MASTER, TAG_ELITE_PUSH, elite, pending_pushes);
        ++push_count;
    };
    hooks.report_progress = [&](std::size_t total_evaluations) {
        nlohmann::json j;
        j["evaluations"] = total_evaluations;
        send_string_impl(MASTER, TAG_EVAL_PROGRESS, j.dump());
    };
    hooks.pull_round_improved = [&]() { ++pull_round_improved_count; };

    if (cfg.elite_pull_strategy != cli::ElitePullStrategy::Off) {
        hooks.pull_elite = [&](std::size_t iteration, const Solution& personal_best, const Solution& current, Solution& pulled_elite) -> bool {
            nlohmann::json j;
            j["iteration"] = iteration;
            j["seed"]      = coop_seed;
            if (cfg.elite_pull_accept_strategy == cli::ElitePullAcceptStrategy::Selective) {
                j["personal_best"] = personal_best.to_json();
                j["current"]       = current.to_json();
            }
            send_string_impl(MASTER, TAG_ELITE_PULL, j.dump());
            switch (recv_pull_reply(MASTER, TAG_ELITE_REPLY, pulled_elite)) {
                case PullReply::Solution: return true;
                case PullReply::Empty:    return false;
            }
            return false;
        };
    }

    Logger logger;
    Solution result = Solution::tabu_search(root, logger, &hooks);
    wait_all_pending_sends(pending_pushes);
    send_solution(MASTER, TAG_RESULT, result);
    send_stats(MASTER, logger.total_evaluations, push_count, pull_round_improved_count,
               logger._iteration);
}

// A failing rank cannot report to the master, which would then wait for
// its result forever; abort the whole MPI job instead.
[[noreturn]] static void abort_run(const std::string& who, const char* what)
{
    std::cerr << "Error in " << who << ": " << what << "\n";
    std::fflush(stderr);
    MPI_Abort(MPI_COMM_WORLD, EXIT_FAILURE);
    std::_Exit(EXIT_FAILURE);
}

} // namespace

Solution run_master(int world_size)
{
    try { return master_loop(world_size); }
    catch (const std::exception& e) { abort_run("master", e.what()); }
    catch (...) { abort_run("master", "unknown exception"); }
}

void run_worker(int rank)
{
    const std::string who = "worker " + std::to_string(rank);
    try { worker_loop(); }
    catch (const std::exception& e) { abort_run(who, e.what()); }
    catch (...) { abort_run(who, "unknown exception"); }
}

} // namespace parallel
