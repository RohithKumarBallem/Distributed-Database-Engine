#pragma once
#include <string>
#include <vector>

#include "ddb/sql.hpp"
#include "ddb/table.hpp"

namespace ddb {

struct BoundPredicate {
    size_t col;
    Op op;
    int64_t value;
    double selectivity;
};

struct ScanPlan {
    std::string table;
    std::vector<BoundPredicate> predicates;  // most selective first
    int index_predicate = -1;                // >=0: use a hash index for this predicate
    double est_rows = 0;
    double cost = 0;
};

// One step of a left-deep join pipeline: join the intermediate result with `scan`.
struct JoinStep {
    size_t scan;                      // index into Plan::scans
    size_t left_table, left_col;      // already joined side (index into Plan::scans)
    size_t right_col;                 // column of `scan`
    double est_rows = 0;
};

struct Plan {
    std::vector<ScanPlan> scans;
    size_t first = 0;  // scan that drives the pipeline
    std::vector<JoinStep> joins;
    double cost = 0;
    std::string explain() const;
};

double selectivity(const Table& t, size_t col, Op op, int64_t value);
Plan optimize(const Catalog& cat, const Select& q);

}  // namespace ddb
