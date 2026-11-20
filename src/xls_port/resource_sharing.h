#pragma once
#include "visibility.h"
#include "kernel/macc.h"
#include <cstdint>
#include <memory>

namespace xls_share {
using Group = std::vector<Yosys::IdString>;
using Area = std::int64_t;

struct Rewrite {
    const char *kind;
    Yosys::Module patch;
    std::vector<Yosys::Cell *> removed;
    Yosys::SigSpec original, replacement;

    explicit Rewrite(const char *kind) : kind(kind) {}
    Yosys::SigSpec copy_to(Yosys::Module *);
    void append(Rewrite &);
    void apply(Yosys::Design *, Yosys::Module *);
};

struct AreaModel;

struct RewriteSearch {
    const Yosys::ModWalker &walker;
    std::unique_ptr<Rewrite> best;
    std::unique_ptr<AreaModel> area_model;
    Area delta = 0;
    int count = 0, best_index = 0;

    explicit RewriteSearch(const Yosys::ModWalker &);
    ~RewriteSearch();
    Area area_change(Rewrite &);
    void offer(std::unique_ptr<Rewrite>);
    bool apply(Yosys::Design *, Yosys::Module *);
};

struct Arithmetic {
    Yosys::Macc macc;
    int width;
};
using Operators = Yosys::dict<Yosys::Cell *, Arithmetic>;

bool eligible(Yosys::Cell *, Visibility &);
std::vector<Group> candidates(const Operators &, Visibility &, bool report);
std::unique_ptr<Rewrite> make_share(Yosys::Module *, const Operators &, Visibility &, const Group &);
Yosys::Macc operation_macc(Yosys::Cell *, const Yosys::SigMap &);
Arithmetic binding_terms(Yosys::Cell *, const Yosys::SigMap &);
Yosys::IdString patch_id(Yosys::Module *);
Yosys::SigSpec select_words(Yosys::Module *, const std::vector<Yosys::SigSpec> &, const Yosys::SigSpec &);
Yosys::SigSpec bind_arithmetic(Yosys::Module *, std::vector<Arithmetic>, const Yosys::SigSpec &);
Area patch_area(Yosys::Module &, const Yosys::SigSpec &);
Area local_area_change(Rewrite &, const Yosys::ModWalker &);
Area local_operator_area(Yosys::Cell *, const Yosys::ModWalker &);
void lift_candidates(Yosys::Module *, const Operators &, Visibility &, RewriteSearch &);
}
