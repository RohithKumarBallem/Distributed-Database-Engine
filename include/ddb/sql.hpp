#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ddb {

enum class Op { Eq, Ne, Lt, Le, Gt, Ge };
enum class Agg { None, Count, Sum, Min, Max };

struct ColumnRef {
    std::string table;  // may be empty until resolved
    std::string column;
};
struct Predicate {
    ColumnRef col;
    Op op;
    int64_t value;
};
struct SelectItem {
    Agg agg = Agg::None;
    ColumnRef col;      // unused for COUNT(*)
    bool star = false;  // SELECT *
};
struct JoinCond {
    ColumnRef left, right;
};
struct Select {
    std::vector<SelectItem> items;
    std::vector<std::string> tables;
    std::vector<JoinCond> joins;
    std::vector<Predicate> where;  // conjunction
    std::optional<ColumnRef> group_by;
    std::optional<uint64_t> limit;
};
struct Insert {
    std::string table;
    std::vector<int64_t> values;
};
struct Statement {
    std::optional<Select> select;
    std::optional<Insert> insert;
};

Statement parse(const std::string& sql);  // throws std::runtime_error
const char* op_name(Op op);

}  // namespace ddb
