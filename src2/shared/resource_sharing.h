#pragma once
#include "visibility.h"
#include "kernel/macc.h"
#include <cstdint>
#include <memory>
#include <optional>

namespace native_share { struct Plan; }

namespace xls_share {
using Area = std::int64_t;

struct AreaModel;
class AreaQuote {
    std::unique_ptr<AreaModel> model;
public:
    struct Region {
        Yosys::pool<Yosys::Cell *> dirty, removed;
        Yosys::pool<Yosys::SigBit> affected;
    };

    explicit AreaQuote(const Yosys::ModWalker &, const Yosys::pool<Yosys::Cell *> &boundaries = {});
    ~AreaQuote();
    Area total() const;
    Area change(const native_share::Plan &, std::optional<Region> &region);
};

class RoutingAreaQuote {
    std::unique_ptr<AreaModel> model;
    std::optional<Area> liberty_baseline;
public:
    RoutingAreaQuote(const Yosys::ModWalker &, const Yosys::pool<Yosys::Cell *> &);
    ~RoutingAreaQuote();
    bool increases(const native_share::Plan &, const AreaQuote::Region &,
                   bool require_added_constant_mux = false);
    std::pair<Area, Area> liberty_areas(const native_share::Plan &, const AreaQuote::Region &,
                                       const std::string &liberty_path);
};

struct Arithmetic {
    Yosys::Macc macc;
    int width;
};
using Operators = Yosys::dict<Yosys::Cell *, Arithmetic>;

bool arithmetic_cell(const Yosys::Cell *);
bool eligible(Yosys::Cell *, Visibility &);
Yosys::Macc operation_macc(Yosys::Cell *, const Yosys::SigMap &);
Arithmetic binding_terms(Yosys::Cell *, const Yosys::SigMap &);
struct OperandLane {
    std::vector<Yosys::SigSpec> a, b;
    bool sign, subtract;
};

struct ArithmeticBinding {
    int width;
    std::vector<OperandLane> lanes;
};
}
