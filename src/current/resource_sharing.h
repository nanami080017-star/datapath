#pragma once
#include "visibility.h"
#include "kernel/macc.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <functional>

namespace native_share { struct Plan; }

namespace xls_share {
using Group = std::vector<Yosys::IdString>;
using Area = std::int64_t;

struct Rewrite {
    const char *kind;
    Yosys::Module patch;
    std::vector<Yosys::Cell *> removed;
    Yosys::SigSpec original, replacement;

    bool has_expression;

    explicit Rewrite(const char *kind, bool has_expression = false)
        : kind(kind), has_expression(has_expression) {}
    Yosys::SigSpec copy_to(Yosys::Module *);
    void append(Rewrite &);
    void apply(Yosys::Design *, Yosys::Module *, const char *label = "XLS");
};

using QuotedRewrite = std::pair<Area, std::unique_ptr<Rewrite>>;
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
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
    void log_protected_activity(int candidates) const;
#endif
    Area change(std::span<const Rewrite *const>);
    Area change(const native_share::Plan &, std::optional<Region> *region = nullptr);
    Yosys::pool<Yosys::Cell *> live_after(const Rewrite &) const;
    bool same_binding_outputs(const Rewrite &, const Rewrite &, const Rewrite &);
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

bool routing_area_increases(const Yosys::ModWalker &, const Yosys::pool<Yosys::Cell *> &,
                            const native_share::Plan &);

struct Arithmetic {
    Yosys::Macc macc;
    int width;
};
using Operators = Yosys::dict<Yosys::Cell *, Arithmetic>;

struct RewriteSearch {
    const Yosys::ModWalker &walker;
    std::unique_ptr<Rewrite> best;
    AreaQuote area_model;
    bool combine;
    std::vector<QuotedRewrite> joint_pool;
    Area delta = 0;
    int count = 0, best_index = 0;

    explicit RewriteSearch(const Yosys::ModWalker &, bool combine = false);
    ~RewriteSearch();
    Area area_change(std::span<const Rewrite *const>);
    Yosys::pool<Yosys::Cell *> live_after(const Rewrite &) const;
    bool same_binding_outputs(const Rewrite &, const Rewrite &, const Rewrite &);
    void offer(std::unique_ptr<Rewrite>, std::unique_ptr<Rewrite> sibling = nullptr);
    bool apply(Yosys::Design *, Yosys::Module *, const Operators &, Visibility &,
               bool track_expression = false);

private:
    void select(const Operators &, Visibility &);
    void record_candidate(std::unique_ptr<Rewrite>, Area change);
};

bool arithmetic_cell(const Yosys::Cell *);
bool eligible(Yosys::Cell *, Visibility &);
std::vector<Group> candidates(const Operators &, Visibility &, bool report);
std::vector<Group> linkage_groups(const std::vector<QuotedRewrite> &, const std::vector<Group> &);
std::unique_ptr<Rewrite> make_share(Yosys::Module *, const Operators &, Visibility &, const Group &,
                                    std::unique_ptr<Rewrite> *lifted = nullptr);
Yosys::SigSpec emit_guards(Yosys::Module *, Visibility &, const std::vector<int> &);
Yosys::SigSpec resource_guards(Yosys::Module *, Visibility &, const std::vector<Yosys::Cell *> &);
Yosys::Macc operation_macc(Yosys::Cell *, const Yosys::SigMap &);
Arithmetic binding_terms(Yosys::Cell *, const Yosys::SigMap &);
Yosys::IdString patch_id(Yosys::Module *);
Yosys::SigSpec select_words(Yosys::Module *, const std::vector<Yosys::SigSpec> &, const Yosys::SigSpec &);
using OperandRoute = std::function<Yosys::SigSpec(const std::vector<Yosys::SigSpec> &)>;

struct OperandLane {
    std::vector<Yosys::SigSpec> a, b;
    bool sign, subtract;
};

Yosys::Macc::term_t select_lane(Yosys::Module *, const OperandLane &, const Yosys::SigSpec &);
Yosys::SigSpec emit_macc(Yosys::Module *, Yosys::Macc, int width);

struct ArithmeticBinding {
    int width;
    std::vector<OperandLane> lanes;
    Yosys::SigSpec emit(Yosys::Module *, const Yosys::SigSpec &, const OperandRoute &route = {}) const;
};

ArithmeticBinding plan_arithmetic(const std::vector<Arithmetic> &, const Yosys::SigSpec &);
Yosys::SigSpec bind_with_lifting(Yosys::Module *, const ArithmeticBinding &, const Yosys::SigSpec &,
                                const Operators &, Visibility &, int &lift_depth,
                                const OperandRoute &route = {},
                                const std::vector<Yosys::Cell *> &bound = {});
Yosys::SigSpec bind_arithmetic(Yosys::Module *, std::vector<Arithmetic>, const Yosys::SigSpec &,
                               const OperandRoute &route = {});
Area patch_area(Yosys::Module &, const Yosys::SigSpec &);
Area local_area_change(Rewrite &, const Yosys::ModWalker &);
Area local_operator_area(Yosys::Cell *, const Yosys::ModWalker &);
void joint_candidates(RewriteSearch &, const Operators &, Visibility &);
void output_network_candidates(Yosys::Module *, const Operators &, Visibility &, RewriteSearch &, bool coupled = false);
void expression_choices(Yosys::Module *, const Operators &, Visibility &, RewriteSearch &, bool refine_group);
void expression_extract_candidates(Yosys::Module *, const Operators &, Visibility &, RewriteSearch &);
void lift_candidates(Yosys::Module *, const Operators &, Visibility &, RewriteSearch &);
}
