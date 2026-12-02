#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace xls_share::liberty_cover {

using Area = std::int64_t;
inline constexpr Area scale = 1000000;
enum class Gate { Not, And, Or, Xor, Mux };
class Library;

const Library &library(const std::string &liberty_path);
Area cell_area(const Library &, const std::string &cell_name);

class Graph {
public:
    Graph();
    ~Graph();

    int input();
    // 0 and 1 are constants. Mux selects a at s=0 and b at s=1.
    int gate(Gate, int a, int b = 0, int s = 0);
    Area measure(const std::vector<int> &roots, const Library &);

private:
    struct Data;
    std::unique_ptr<Data> data_;
};

} // namespace xls_share::liberty_cover
