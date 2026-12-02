#pragma once

#include "resource_sharing.h"
#include <map>
#include <optional>

USING_YOSYS_NAMESPACE
namespace xls_share::joint {

bool arithmetic(Cell *);

// Cell indices belong to the immutable netlist at entry to this search round.
struct Dependencies {
    const ModWalker &walker;
    std::vector<Cell *> cells;
    dict<Cell *, int> index;
    std::vector<std::vector<int>> inputs, cones;
    std::vector<bool> guard_cone;

    explicit Dependencies(const ModWalker &w);

    void add_drivers(SigBit bit, pool<int> &out) const;

    const std::vector<int> &cone(int start);
};

using Family = std::vector<int>;

struct Footprint {
    std::vector<int> writes, reads;
    bool binding = false;
};

Footprint footprint(Rewrite &, Dependencies &);

struct Occupied {
    const std::vector<Footprint> &parts;
    Family atoms;
    std::vector<int> writers, binding_reads, hard_reads;

    Occupied(int cells, const std::vector<Footprint> &parts)
        : parts(parts), writers(cells, -1), binding_reads(cells), hard_reads(cells) {}

    bool closes_cycle(const Footprint &next) const;

    bool try_add(int id);

    void pop();

    bool try_add(const Family &option);
};

struct Choice {
    Family atoms;
    Area delta;
    int size;
};

struct JointSelection {
    RewriteSearch &search;
    const std::vector<QuotedRewrite> &pool;
    const Operators &ops;
    Visibility &proof;
    Dependencies deps;
    std::vector<Footprint> parts;
    std::vector<Choice> choices;
    std::map<Family, Area> quotes;
    std::map<int, Yosys::pool<Cell *>> live;
    dict<int, int> siblings;
    Family active, best_atoms;
    int dead_pairs = 0, equivalent_pairs = 0;
    static constexpr int budget = 24;
    static constexpr unsigned seed = 20261118;

    JointSelection(RewriteSearch &s, const Operators &ops, Visibility &proof)
        : search(s), pool(s.joint_pool), ops(ops), proof(proof), deps(s.walker), parts(pool.size()) {}

    const Yosys::pool<Cell *> &reachable(int id);

    bool unreachable(int id, int other);

    std::optional<Area> sibling_quote(int id, int partner);

    Area quote(Family atoms);

    Area prune(Family &atoms);

    std::vector<Family> remaining_families();

    std::vector<Family> structural_windows() const;

    std::vector<Family> spare_families() const;

    // Outside the selected window inherit the first parent. Inside inherit
    // the other parent and toggle one atom. The mutation has conflict priority.
    Family offspring(const Family &outside, const Family &inside,
                     const Family &window, int mutation) const
    {
        Occupied used(GetSize(deps.cells), parts);
        if (!std::binary_search(inside.begin(), inside.end(), mutation)) used.try_add(mutation);
        for (int id : inside)
            if (id != mutation && std::binary_search(window.begin(), window.end(), id)) used.try_add(id);
        for (int id : outside)
            if (!std::binary_search(window.begin(), window.end(), id)) used.try_add(id);
        Family child = std::move(used.atoms);
        std::sort(child.begin(), child.end());
        return child;
    }

    void compare_solvers();

    void run();
};

} // namespace xls_share::joint
