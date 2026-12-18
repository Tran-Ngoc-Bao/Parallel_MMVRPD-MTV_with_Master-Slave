#pragma once

struct Solution;

namespace parallel {

// The master-slave tabu search, one MPI process per rank (MPI already
// initialized, the global config set): rank 0 runs run_master, which
// returns the best solution, ranks 1..world_size-1 run run_worker.
Solution run_master(int world_size);
void run_worker(int rank);

} // namespace parallel
