#pragma once
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ddb {

struct ColumnStats {
    int64_t min = 0, max = 0;
    uint64_t ndv = 0;
};

// Column-oriented in-memory table of 64-bit integers.
class Table {
public:
    Table() = default;
    Table(std::string name, std::vector<std::string> cols) : name_(std::move(name)), cols_(std::move(cols)), data_(cols_.size()) {}

    const std::string& name() const { return name_; }
    const std::vector<std::string>& columns() const { return cols_; }
    size_t rows() const { return data_.empty() ? 0 : data_[0].size(); }
    const std::vector<int64_t>& column(size_t i) const { return data_[i]; }

    int find_column(const std::string& c) const {
        auto it = std::find(cols_.begin(), cols_.end(), c);
        return it == cols_.end() ? -1 : static_cast<int>(it - cols_.begin());
    }

    void append(const std::vector<int64_t>& row) {
        if (row.size() != cols_.size()) throw std::runtime_error("row width mismatch for table " + name_);
        const auto id = static_cast<uint32_t>(rows());
        for (size_t i = 0; i < row.size(); ++i) data_[i].push_back(row[i]);
        for (auto& [col, index] : indexes_) index[row[col]].push_back(id);
        stats_.clear();
    }

    void create_index(const std::string& col) {
        const int c = find_column(col);
        if (c < 0) throw std::runtime_error("no such column " + col);
        auto& index = indexes_[static_cast<size_t>(c)];
        index.clear();
        for (uint32_t r = 0; r < rows(); ++r) index[data_[c][r]].push_back(r);
    }
    bool has_index(size_t col) const { return indexes_.count(col) != 0; }
    const std::vector<uint32_t>* lookup(size_t col, int64_t key) const {
        const auto& index = indexes_.at(col);
        auto it = index.find(key);
        return it == index.end() ? nullptr : &it->second;
    }

    // Recompute optimizer statistics. Call after loading, before planning concurrently.
    void analyze() {
        stats_.assign(cols_.size(), {});
        for (size_t c = 0; c < cols_.size(); ++c) {
            const auto& v = data_[c];
            if (v.empty()) continue;
            auto [mn, mx] = std::minmax_element(v.begin(), v.end());
            std::unordered_set<int64_t> distinct(v.begin(), v.end());
            stats_[c] = {*mn, *mx, distinct.size()};
        }
    }
    ColumnStats stats(size_t col) const {
        if (col < stats_.size()) return stats_[col];
        return {0, 0, std::max<uint64_t>(1, rows() / 10)};  // not analyzed: rough guess
    }

private:
    std::string name_;
    std::vector<std::string> cols_;
    std::vector<std::vector<int64_t>> data_;
    std::unordered_map<size_t, std::unordered_map<int64_t, std::vector<uint32_t>>> indexes_;
    std::vector<ColumnStats> stats_;
};

using Catalog = std::unordered_map<std::string, Table>;

}  // namespace ddb
