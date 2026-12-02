#include "kernel/macc.h"
#include "kernel/modtools.h"
#include "../current/area_model.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <sys/resource.h>
#include <tuple>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

using Area = int64_t;
namespace gates = xls_share::characterized;

struct Term {
    int value;
    bool negative;
    auto operator<=>(const Term &) const = default;
};

using Row = std::vector<Term>;
using Profile = std::vector<uint8_t>;

struct Control {
    IdString type;
    int select;
    bool operator<(const Control &other) const
    {
        return std::tie(type, select) < std::tie(other.type, other.select);
    }
};

struct Node {
    enum Kind { Leaf, Sum, Select } kind;
    std::vector<int> bits;
    Area area;
    SigSpec signal;
    Row terms;
    Control control{};
    std::vector<int> arms, drivers;
};

using Bits = std::vector<int>;

// Estimate the carry counters in the same modulo columns for the old
// operators and the proposed MACCs. The high carry is unobservable.
Area sum_area(const std::vector<const Bits *> &words, const Row &terms, int width)
{
    Area area = 0;
    int carry = 0, constant = 0;
    for (int column = 0; column < width; ++column) {
        int height = 0;
        for (int i = 0; i < GetSize(terms); ++i) {
            int bit = words[i]->at(column);
            if (bit == State::S0)
                continue;
            const bool negative = terms[i].negative && column + 1 < width;
            if (bit == State::S1) {
                constant += negative ? -1 : 1;
            } else {
                ++height;
                if (negative) {
                    area += gates::inv;
                    --constant;
                }
            }
        }
        const int parity = constant & 1;
        constant = (constant - parity) / 2;
        const int dots = height + parity + carry;
        const int full = std::max(0, (dots - 1) / 2);
        const int half = dots > 0 && dots % 2 == 0;
        if (column + 1 < width) {
            // Both outputs of a counter are useful before the modulo edge.
            area += full * (2 * gates::xor2) + half * gates::xor2;
        } else {
            area += (2 * full + half) * gates::xor2;
        }
        carry = full + half;
    }
    return area;
}

bool unknown_bit(int bit)
{
    return bit >= State::Sx && bit <= State::Sm;
}

Area mux_column(int a, int b)
{
    if (a == b || unknown_bit(a) || unknown_bit(b))
        return 0;
    if (a == State::S0 && b == State::S1)
        return 0;
    if (a == State::S1 && b == State::S0)
        return gates::inv;
    return a <= State::S1 || b <= State::S1 ? gates::and2 : gates::mux2;
}

// A pmux lowers to guarded data and an OR, with a final choice of the
// default when present. Identical bit columns need the same circuit.
Area select_area(IdString type, const std::vector<const Bits *> &arms)
{
    Area area = 0;
    bool needs_default = false;
    std::set<Bits> seen;
    for (int bit = 0; bit < GetSize(*arms.front()); ++bit) {
        Bits column;
        for (auto arm : arms)
            column.push_back(arm->at(bit));
        if (!seen.insert(column).second ||
            std::all_of(column.begin(), column.end(), [&](int source) { return source == column.front(); }))
            continue;
        if (type == ID($mux)) {
            area += mux_column(column[0], column[1]);
            continue;
        }
        std::set<int> active;
        for (int source : std::span(column).subspan(1))
            if (source != State::S0 && !unknown_bit(source))
                active.insert(source);
        for (int source : active)
            if (source > State::S1)
                area += gates::and2;
        if (!active.empty())
            area += (GetSize(active) - 1) * gates::or2;
        if (column[0] != State::S0 && !unknown_bit(column[0])) {
            needs_default = true;
            area += active.empty() ? gates::and2 : gates::mux2;
        }
    }
    if (needs_default)
        area += std::max(0, GetSize(arms) - 2) * gates::or2;
    return area;
}

class Expressions {
public:
    explicit Expressions(const ModWalker &walker, const dict<Cell *, int> &cell_ids)
        : walker(walker), cell_ids(cell_ids) {}

    const Node &operator[](int id) const { return nodes[id]; }

    int size() const { return GetSize(nodes); }

    int leaf(SigSpec word)
    {
        auto [it, fresh] = leaves.emplace(word, size());
        if (!fresh)
            return it->second;
        Node n{Node::Leaf, {}, 0};
        for (SigBit bit : word) {
            if (bit.wire) {
                auto [index, new_bit] = bit_ids.emplace(bit, next_bit);
                next_bit += new_bit;
                n.bits.push_back(index->second);
                auto driver = walker.signal_drivers.find(bit);
                if (driver != walker.signal_drivers.end())
                    for (const auto &port : driver->second)
                        n.drivers.push_back(cell_ids.at(port.cell));
            } else {
                n.bits.push_back(bit.data);
            }
        }
        std::sort(n.drivers.begin(), n.drivers.end());
        n.drivers.erase(std::unique(n.drivers.begin(), n.drivers.end()), n.drivers.end());
        n.signal = std::move(word);
        nodes.push_back(std::move(n));
        return it->second;
    }

    int zero(int width) { return leaf(SigSpec(State::S0, width)); }

    Area arithmetic_area(const Row &terms, int width) const
    {
        std::vector<const Bits *> words;
        for (Term term : terms)
            words.push_back(&nodes[term.value].bits);
        return sum_area(words, terms, width);
    }

    int sum(Row terms, int width)
    {
        std::erase_if(terms, [&](Term term) {
            const auto &n = nodes[term.value];
            return n.kind == Node::Leaf && n.signal.is_fully_zero();
        });
        if (terms.empty())
            return zero(width);
        if (terms.size() == 1 && !terms.front().negative)
            return terms.front().value;

        std::sort(terms.begin(), terms.end());
        auto [it, fresh] = sums.emplace(std::make_pair(width, terms), size());
        if (!fresh)
            return it->second;
        Node n{Node::Sum, {}, arithmetic_area(terms, width)};
        n.bits.resize(width);
        for (int &bit : n.bits)
            bit = next_bit++;
        n.terms = std::move(terms);
        nodes.push_back(std::move(n));
        return it->second;
    }

    Area routing_area(IdString type, const std::vector<int> &arms) const
    {
        std::vector<const Bits *> words;
        for (int arm : arms)
            words.push_back(&nodes[arm].bits);
        return select_area(type, words);
    }

    int route(Control control, std::vector<int> arms)
    {
        if (std::all_of(arms.begin(), arms.end(), [&](int arm) { return arm == arms.front(); }))
            return arms.front();
        // A one-source zero-based lane can use a one-bit profile guard.
        // Intern the guard so every output with that profile uses it.
        if (control.type == ID($pmux) && GetSize(nodes[arms.front()].bits) > 1) {
            int nil = zero(GetSize(nodes[arms.front()].bits));
            std::set<int> values(arms.begin(), arms.end());
            if (values.size() == 2 && values.erase(nil)) {
                int value = *values.begin();
                const auto &n = nodes[value];
                if (n.kind != Node::Leaf || !n.signal.is_fully_const()) {
                    int one = leaf(SigSpec(State::S1));
                    int off = zero(1);
                    std::vector<int> enable;
                    for (int arm : arms)
                        enable.push_back(arm == nil ? off : one);
                    int mask = route_core(control, std::move(enable));
                    return route_core({ID($mux), mask}, {nil, value});
                }
            }
        }
        return route_core(control, std::move(arms));
    }

private:
    int route_core(Control control, std::vector<int> arms)
    {
        auto [it, fresh] = routes.emplace(std::make_pair(control, arms), size());
        if (!fresh)
            return it->second;
        Node n{Node::Select, {}, routing_area(control.type, arms)};
        std::map<Bits, int> produced;
        for (int bit = 0; bit < GetSize(nodes[arms.front()].bits); ++bit) {
            Bits column;
            for (int arm : arms)
                column.push_back(nodes[arm].bits[bit]);
            if (std::all_of(column.begin(), column.end(), [&](int source) { return source == column.front(); })) {
                n.bits.push_back(column.front());
                continue;
            }
            auto [output, fresh_bit] = produced.emplace(std::move(column), next_bit);
            next_bit += fresh_bit;
            n.bits.push_back(output->second);
        }
        n.control = control;
        n.arms = std::move(arms);
        nodes.push_back(std::move(n));
        return it->second;
    }

    const ModWalker &walker;
    const dict<Cell *, int> &cell_ids;
    int next_bit = State::Sm + 1;
    dict<SigBit, int> bit_ids;
    dict<SigSpec, int> leaves;
    std::map<std::pair<int, Row>, int> sums;
    std::map<std::pair<Control, std::vector<int>>, int> routes;
    std::vector<Node> nodes;
};

struct CellInfo {
    Cell *cell;
    SigSpec y;
    std::optional<std::vector<Macc::term_t>> addends;
    std::vector<int> inputs;
    Area area = 0;
};

struct Choice {
    int cell, width;
    Control control;
    std::vector<Row> rows;
    std::vector<bool> undefined;
    std::vector<int> alternatives;
};

using Choices = std::vector<Choice>;

class WordGraph {
public:
    WordGraph(Design *design, Module *module)
        : walker(design, module), expr(walker, cell_ids), observed(walker.signal_outputs)
    {
        std::vector<Cell *> cells;
        for (Cell *cell : module->cells())
            cells.push_back(cell);
        std::sort(cells.begin(), cells.end(), [](Cell *a, Cell *b) { return a->name < b->name; });
        for (Cell *cell : cells) {
            cell_ids.emplace(cell, GetSize(info));
            info.push_back({cell});
        }
        for (Wire *wire : module->wires())
            if (wire->get_bool_attribute(ID::keep))
                for (SigBit bit : walker.sigmap(SigSpec(wire)))
                    observed.insert(bit);

        for (auto &entry : info) {
            Cell *cell = entry.cell;
            int id = cell_ids.at(cell);
            if (const auto uses = walker.cell_inputs.find(cell); uses != walker.cell_inputs.end())
                for (SigBit bit : uses->second)
                    append_drivers(entry.inputs, bit);
            std::sort(entry.inputs.begin(), entry.inputs.end());
            entry.inputs.erase(std::unique(entry.inputs.begin(), entry.inputs.end()), entry.inputs.end());

            if (!cell->has_keep_attr() && cell->hasPort(ID::Y))
                entry.y = walker.sigmap(cell->getPort(ID::Y));
            if (!entry.y.empty() && !owns_y(entry)) {
                entry.y = {};
            }
            if (!entry.y.empty() && cell->type.in(ID($mux), ID($pmux))) {
                std::vector<int> values;
                for (const auto &arm : data_arms(cell))
                    values.push_back(expr.leaf(arm));
                entry.area = expr.routing_area(cell->type, values);
            } else {
                if (!entry.y.empty())
                    entry.addends = addends(cell);
                if (entry.addends) {
                    Row row;
                    for (const auto &term : *entry.addends)
                        row.push_back({expr.leaf(resize(term.in_a, GetSize(entry.y), term.is_signed)), term.do_subtract});
                    entry.area = expr.arithmetic_area(row, GetSize(entry.y));
                } else {
                    roots.push_back(id);
                }
            }
        }
        for (SigBit bit : observed)
            append_drivers(roots, bit);
        std::sort(roots.begin(), roots.end());
        roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
    }

    Choices extract()
    {
        Choices choices;
        for (const auto &entry : info) {
            Cell *cell = entry.cell;
            if (entry.y.empty() || !cell->type.in(ID($mux), ID($pmux)))
                continue;
            int width = GetSize(entry.y);
            int id = cell_ids.at(cell);
            auto select = walker.sigmap(cell->getPort(ID::S));
            if (select.is_fully_const() || has_undefined(select))
                continue;
            auto arms = data_arms(cell);
            if (std::any_of(arms.begin(), arms.end(), [&](const SigSpec &arm) {
                    return has_undefined(arm) && !is_x(arm);
                }))
                continue;

            Choice choice{id, width, {cell->type, expr.leaf(select)}, {}, {}, {}};
            bool expanded = false;
            for (const auto &arm : arms) {
                Row row;
                expanded |= expand(arm, width, false, id, true, row);
                std::sort(row.begin(), row.end());
                choice.rows.push_back(std::move(row));
                choice.undefined.push_back(is_x(arm));
            }
            if (expanded)
                choices.push_back(std::move(choice));
        }
        return choices;
    }

    ModWalker walker;
    dict<Cell *, int> cell_ids;
    Expressions expr;
    std::vector<CellInfo> info;
    std::vector<int> roots;
    int expanded_edges = 0;

private:
    pool<SigBit> observed;

    static SigSpec resize(SigSpec value, int width, bool sign)
    {
        value.extend_u0(width, sign);
        return value;
    }

    static bool has_undefined(const SigSpec &word)
    {
        for (SigBit bit : word)
            if (!bit.wire && bit.data != State::S0 && bit.data != State::S1)
                return true;
        return false;
    }

    static bool is_x(const SigSpec &word)
    {
        return word == SigSpec(State::Sx, GetSize(word));
    }

    void append_drivers(std::vector<int> &into, SigBit bit) const
    {
        if (const auto driver = walker.signal_drivers.find(bit); driver != walker.signal_drivers.end())
            for (const auto &port : driver->second)
                into.push_back(cell_ids.at(port.cell));
    }

    bool owns_y(const CellInfo &entry) const
    {
        for (int i = 0; i < GetSize(entry.y); ++i) {
            auto bit = entry.y[i];
            if (!bit.wire || walker.signal_inputs.count(bit))
                return false;
            auto driver = walker.signal_drivers.find(bit);
            if (driver == walker.signal_drivers.end() || driver->second.size() != 1)
                return false;
            const auto &port = *driver->second.begin();
            if (port.cell != entry.cell || port.port != ID::Y || port.offset != i)
                return false;
        }
        return true;
    }

    std::vector<SigSpec> data_arms(Cell *cell) const
    {
        std::vector<SigSpec> arms{walker.sigmap(cell->getPort(ID::A))};
        if (arms.front().empty())
            return arms;
        int width = GetSize(arms.front());
        auto b = walker.sigmap(cell->getPort(ID::B));
        for (int i = 0; i < GetSize(b); i += width)
            arms.push_back(b.extract(i, width));
        return arms;
    }

    std::optional<std::vector<Macc::term_t>> addends(Cell *cell) const
    {
        auto port = [&](IdString name) { return walker.sigmap(cell->getPort(name)); };
        auto in_sign = [&](IdString param) { return cell->getParam(param).as_bool(); };

        if (cell->type.in(ID($macc), ID($macc_v2))) {
            Macc macc(cell);
            for (auto &term : macc.terms) {
                if (!term.in_b.empty())
                    return std::nullopt; // Keep a fused multiply-accumulate intact.
                term.in_a = walker.sigmap(term.in_a);
            }
            return std::move(macc.terms);
        }
        if (cell->type.in(ID($pos), ID($neg)))
            return std::vector<Macc::term_t>{{port(ID::A), {}, in_sign(ID::A_SIGNED), cell->type == ID($neg)}};
        if (!cell->type.in(ID($add), ID($sub), ID($alu)))
            return std::nullopt;

        const bool a_signed = in_sign(ID::A_SIGNED), b_signed = in_sign(ID::B_SIGNED);
        const bool sign = a_signed && b_signed;
        bool subtract = cell->type == ID($sub);
        SigSpec carry;
        if (cell->type == ID($alu)) {
            if (a_signed != b_signed)
                return std::nullopt;
            auto invert = port(ID::BI);
            if (!invert.is_fully_def() || !invert.is_fully_const())
                return std::nullopt;
            subtract = invert.as_bool();
            carry = port(ID::CI);
            if (subtract) {
                if (carry != SigSpec(State::S1))
                    return std::nullopt; // A - B - 1 is outside the add/sub ALU form.
                carry = {};
            }
        }
        std::vector<Macc::term_t> terms{{port(ID::A), {}, sign, false}, {port(ID::B), {}, sign, subtract}};
        if (!carry.empty())
            terms.push_back({std::move(carry), {}, false, false});
        return terms;
    }

    std::optional<int> producer(const SigSpec &word) const
    {
        if (word.empty())
            return std::nullopt;
        auto driver = walker.signal_drivers.find(word[0]);
        if (driver == walker.signal_drivers.end() || driver->second.size() != 1)
            return std::nullopt;
        const auto &port = *driver->second.begin();
        int id = cell_ids.at(port.cell);
        const auto &entry = info[id];
        if (port.port != ID::Y || port.offset != 0 || !entry.addends ||
            GetSize(entry.y) < GetSize(word) || entry.y.extract(0, GetSize(word)) != word)
            return std::nullopt;
        return id;
    }

    bool closed_use(int id, int consumer, bool frontier) const
    {
        Cell *source = info[id].cell;
        Cell *user = info[consumer].cell;
        const auto y = info[id].y.to_sigbit_pool();
        const auto outs = walker.cell_outputs.find(source);
        log_assert(outs != walker.cell_outputs.end());
        for (SigBit bit : outs->second) {
            if (observed.count(bit))
                return false;
            auto uses = walker.signal_consumers.find(bit);
            if (uses == walker.signal_consumers.end())
                continue;
            if (!y.count(bit))
                return false; // An ALU X or CO consumer keeps its arithmetic boundary.
            if (!frontier && (uses->second.size() != 1 || uses->second.begin()->cell != user))
                return false;
            if (frontier)
                for (const auto &use : uses->second) {
                    const auto &entry = info[cell_ids.at(use.cell)];
                    if (entry.y.empty() || !entry.cell->type.in(ID($mux), ID($pmux)) ||
                        !use.port.in(ID::A, ID::B))
                        return false;
                }
        }
        return true;
    }

    bool expand(SigSpec word, int width, bool negative, int consumer, bool frontier, Row &out)
    {
        // A low prefix of an equal-or-wider sum is a ring homomorphism.
        // Extending an already reduced narrower sum would cross its carry cut.
        const auto source = producer(word);
        if (!source || !closed_use(*source, consumer, frontier) || !active.insert(*source).second) {
            if (!word.is_fully_zero())
                out.push_back({expr.leaf(std::move(word)), negative});
            return false;
        }
        ++expanded_edges;
        for (const auto &term : *info[*source].addends)
            expand(resize(term.in_a, width, term.is_signed), width, negative != term.do_subtract,
                   *source, false, out);
        active.erase(*source);
        return true;
    }

    pool<int> active;
};

struct Bucket {
    Profile profile;
    Row terms;
};

struct Cuts {
    Row common;
    std::vector<Row> residual;
    std::vector<Bucket> buckets;
};

Cuts cut(const Choice &choice)
{
    Cuts result;
    std::map<Term, std::vector<int>> counts;
    for (int i = 0; i < GetSize(choice.rows); ++i)
        if (!choice.undefined[i])
            for (Term term : choice.rows[i]) {
                auto [it, fresh] = counts.try_emplace(term, choice.rows.size(), 0);
                ++it->second[i];
            }

    std::map<Profile, Row> profiles;
    for (const auto &[term, count] : counts) {
        const int levels = *std::max_element(count.begin(), count.end());
        for (int k = 0; k < levels; ++k) {
            Profile profile(choice.rows.size(), 0);
            bool all = true;
            for (int i = 0; i < GetSize(count); ++i) {
                profile[i] = count[i] > k;
                all &= profile[i] || choice.undefined[i];
            }
            // Positive and negative occurrences use separate columns.
            // Multiplicity is represented by one profile for each level.
            if (all)
                result.common.push_back(term);
            else
                profiles[std::move(profile)].push_back(term);
        }
    }

    for (int i = 0; i < GetSize(choice.rows); ++i) {
        auto &residual = result.residual.emplace_back();
        if (choice.undefined[i]) {
            residual = choice.rows[i];
        } else {
            std::set_difference(choice.rows[i].begin(), choice.rows[i].end(),
                                result.common.begin(), result.common.end(), std::back_inserter(residual));
        }
    }
    for (auto &[profile, row] : profiles)
        result.buckets.push_back({profile, std::move(row)});
    return result;
}

int quotient(Expressions &expr, const Choice &choice, const Cuts &cuts)
{
    std::vector<int> arms;
    for (const auto &row : cuts.residual)
        arms.push_back(expr.sum(row, choice.width));
    auto out = cuts.common;
    out.push_back({expr.route(choice.control, std::move(arms)), false});
    return expr.sum(std::move(out), choice.width);
}

struct Part {
    Profile profile;
    Term term;
    int occupancy;
};

int lanes(Expressions &expr, const Choice &choice, const Cuts &cuts, bool grouped)
{
    std::vector<Part> parts;
    for (const auto &bucket : cuts.buckets) {
        const int occupancy = std::count(bucket.profile.begin(), bucket.profile.end(), 1);
        if (grouped) {
            // Canonicalize a block up to a global sign so a second output
            // can reuse an opposite-signed use of the same partial sum.
            Row row = bucket.terms;
            const bool negative = row.front().negative;
            for (auto &term : row)
                term.negative ^= negative;
            parts.push_back({bucket.profile, {expr.sum(std::move(row), choice.width), negative}, occupancy});
        } else {
            for (Term term : bucket.terms)
                parts.push_back({bucket.profile, term, occupancy});
        }
    }

    std::sort(parts.begin(), parts.end(), [](const Part &a, const Part &b) {
        if (a.occupancy != b.occupancy)
            return a.occupancy > b.occupancy;
        return std::tie(a.profile, a.term) < std::tie(b.profile, b.term);
    });
    struct Lane {
        bool negative;
        Profile active;
        std::vector<int> arms;
    };
    std::vector<Lane> lanes;
    const int zero = expr.zero(choice.width);
    const std::vector<int> zero_arms(choice.rows.size(), zero);
    for (const auto &part : parts) {
        auto dest = std::find_if(lanes.begin(), lanes.end(), [&](const Lane &lane) {
            if (lane.negative != part.term.negative)
                return false;
            for (int i = 0; i < GetSize(lane.active); ++i)
                if (lane.active[i] && part.profile[i])
                    return false;
            return true;
        });
        if (dest == lanes.end()) {
            lanes.push_back({part.term.negative, Profile(choice.rows.size(), 0), zero_arms});
            dest = std::prev(lanes.end());
        }
        for (int i = 0; i < GetSize(dest->active); ++i)
            if (part.profile[i]) {
                dest->arms[i] = part.term.value;
                dest->active[i] = 1;
            }
    }
    if (std::any_of(choice.undefined.begin(), choice.undefined.end(), [](bool value) { return value; })) {
        if (lanes.empty())
            lanes.push_back({false, Profile(choice.rows.size(), 0), zero_arms});
        const int x = expr.leaf(SigSpec(State::Sx, choice.width));
        for (int i = 0; i < GetSize(choice.undefined); ++i)
            if (choice.undefined[i])
                lanes.front().arms[i] = x;
    }
    auto out = cuts.common;
    for (auto &lane : lanes)
        out.push_back({expr.route(choice.control, std::move(lane.arms)), lane.negative});
    return expr.sum(std::move(out), choice.width);
}

// Extract signed two-term intersections across all candidate contexts of the
// module. Larger common parts are already quotiented by their profile. Only
// original co-occurrences are seeded, and a term occurrence is consumed once.
void share_intersections(Expressions &expr, std::vector<Cuts> &all_cuts)
{
    using Pair = std::pair<Term, Term>;
    struct Context {
        Row *row;
        int width;
    };
    struct Use {
        int context;
        Term a, b;
    };
    std::vector<Context> contexts;
    auto append = [&](Row &row) {
        if (row.size() >= 2)
            contexts.push_back({&row, GetSize(expr[row.front().value].bits)});
    };
    for (auto &cuts : all_cuts) {
        append(cuts.common);
        for (auto &row : cuts.residual)
            append(row);
        for (auto &bucket : cuts.buckets)
            append(bucket.terms);
    }
    std::map<Pair, std::vector<Use>> uses;
    for (int i = 0; i < GetSize(contexts); ++i) {
        const auto &row = *contexts[i].row;
        for (int a = 0; a < GetSize(row); ++a) {
            if (a && row[a] == row[a - 1])
                continue;
            for (int b = a + 1; b < GetSize(row); ++b) {
                if (b > a + 1 && row[b] == row[b - 1])
                    continue;
                const bool flip = row[a].negative;
                auto &locations = uses[{{row[a].value, false}, {row[b].value, row[b].negative != flip}}];
                if (locations.empty() || locations.back().context != i)
                    locations.push_back({i, row[a], row[b]});
            }
        }
    }
    using Occurrences = decltype(uses)::value_type;
    std::vector<const Occurrences *> ordered;
    for (const auto &entry : uses)
        if (entry.second.size() >= 2)
            ordered.push_back(&entry);
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto *a, const auto *b) {
        return a->second.size() > b->second.size();
    });

    auto locate = [](Row &row, const Use &use) {
        auto a = std::lower_bound(row.begin(), row.end(), use.a);
        if (a == row.end() || *a != use.a)
            return std::pair(row.end(), row.end());
        auto b = std::lower_bound(std::next(a), row.end(), use.b);
        return std::pair(a, b != row.end() && *b == use.b ? b : row.end());
    };

    for (const auto *entry : ordered) {
        std::vector<Use> live;
        for (const auto &use : entry->second) {
            auto &row = *contexts[use.context].row;
            if (locate(row, use).second != row.end())
                live.push_back(use);
        }
        if (live.size() < 2)
            continue;

        const auto &[a, b] = entry->first;
        const int common = expr.sum({a, b}, contexts[live.front().context].width);
        for (const auto &use : live) {
            auto &row = *contexts[use.context].row;
            auto [first, second] = locate(row, use);
            row.erase(second);
            row.erase(first);
            const Term factor{common, use.a.negative};
            row.insert(std::upper_bound(row.begin(), row.end(), factor), factor);
        }
    }
}

void build_alternatives(Expressions &expr, Choices &choices)
{
    std::vector<Cuts> cuts;
    for (auto &choice : choices) {
        const auto &layout = cuts.emplace_back(cut(choice));
        choice.alternatives = {
            quotient(expr, choice, layout),
            lanes(expr, choice, layout, false),
            lanes(expr, choice, layout, true),
        };
    }
    share_intersections(expr, cuts);
    for (int i = 0; i < GetSize(choices); ++i) {
        auto &choice = choices[i];
        choice.alternatives.push_back(quotient(expr, choice, cuts[i]));
        choice.alternatives.push_back(lanes(expr, choice, cuts[i], true));
    }
}

using Selection = std::vector<std::optional<int>>;

class LiveArea {
public:
    explicit LiveArea(const WordGraph &graph)
        : graph(graph), old_stamp(graph.info.size()), new_stamp(graph.expr.size()) {}

    Area measure(const Selection &replacements)
    {
        ++stamp;
        old_pending.clear();
        new_pending.clear();
        Area area = 0;

        auto visit_new = [&](int node) {
            if (new_stamp[node] == stamp)
                return;
            new_stamp[node] = stamp;
            new_pending.push_back(node);
        };
        auto visit_old = [&](int cell) {
            if (old_stamp[cell] == stamp)
                return;
            old_stamp[cell] = stamp;
            if (replacements[cell])
                visit_new(*replacements[cell]);
            else
                old_pending.push_back(cell);
        };
        for (int root : graph.roots)
            visit_old(root);

        // Every retained old driver and every interned new expression is
        // charged once, even when several outputs read it.
        for (int oi = 0, ni = 0; oi < GetSize(old_pending) || ni < GetSize(new_pending);) {
            if (oi < GetSize(old_pending)) {
                const auto &entry = graph.info[old_pending[oi++]];
                area += entry.area;
                for (int input : entry.inputs)
                    visit_old(input);
            } else {
                const auto &node = graph.expr[new_pending[ni++]];
                area += node.area;
                for (int cell : node.drivers)
                    visit_old(cell);
                if (node.kind == Node::Sum)
                    for (Term term : node.terms)
                        visit_new(term.value);
                if (node.kind == Node::Select) {
                    visit_new(node.control.select);
                    for (int arm : node.arms)
                        visit_new(arm);
                }
            }
        }
        return area;
    }

private:
    const WordGraph &graph;
    std::vector<std::size_t> old_stamp, new_stamp;
    std::size_t stamp = 0;
    std::vector<int> old_pending, new_pending;
};

struct RegionPlan {
    Selection replacements;
    Area area;
};

void improve(LiveArea &quote, const Choices &choices, RegionPlan &plan)
{
    bool changed;
    do {
        changed = false;
        for (const auto &choice : choices) {
            auto &current = plan.replacements[choice.cell];
            std::optional<int> best = current;
            Area area = plan.area;
            auto offer = [&](std::optional<int> candidate) {
                if (candidate == best)
                    return;
                current = candidate;
                auto trial = quote.measure(plan.replacements);
                if (trial < area) {
                    best = candidate;
                    area = trial;
                }
            };
            offer(std::nullopt);
            std::set<int> seen;
            for (int candidate : choice.alternatives)
                if (seen.insert(candidate).second)
                    offer(candidate);
            current = best;
            changed |= area < plan.area;
            plan.area = area;
        }
    } while (changed);
}

RegionPlan choose(const WordGraph &graph, const Choices &choices, Area &baseline)
{
    LiveArea quote(graph);
    Selection direct(graph.info.size());
    baseline = quote.measure(direct);
    RegionPlan best{direct, baseline};
    improve(quote, choices, best);
    if (choices.empty())
        return best;

    // Start both from the direct circuit and from module-wide policies.
    // The latter can retire a shared source only after all its consumers move.
    std::set<Selection> seen;
    for (int k = 0; k < GetSize(choices.front().alternatives); ++k) {
        Selection choices_at_k = direct;
        for (const auto &choice : choices)
            choices_at_k[choice.cell] = choice.alternatives[k];
        if (!seen.insert(choices_at_k).second)
            continue;
        auto area = quote.measure(choices_at_k);
        RegionPlan trial{std::move(choices_at_k), area};
        improve(quote, choices, trial);
        if (trial.area < best.area)
            best = std::move(trial);
    }
    return best;
}

class Emit {
public:
    Emit(Module *module, const Expressions &expr) : module(module), expr(expr), output(expr.size()) {}

    SigSpec value(int id)
    {
        const auto &node = expr[id];
        if (node.kind == Node::Leaf)
            return node.signal;
        if (!output[id].empty())
            return output[id];

        const int width = GetSize(node.bits);
        auto y = module->addWire(NEW_ID, width);
        if (node.kind == Node::Sum) {
            emit_sum(node, y, width);
        } else {
            auto a = value(node.arms.front());
            auto s = value(node.control.select);
            SigSpec b;
            for (int input : std::span(node.arms).subspan(1))
                b.append(value(input));
            if (node.control.type == ID($mux))
                module->addMux(NEW_ID, a, b, s, y);
            else
                module->addPmux(NEW_ID, a, b, s, y);
        }
        ++cells;
        output[id] = y;
        return output[id];
    }

    int cells = 0;

private:
    void emit_sum(const Node &node, Wire *y, int width)
    {
        Macc macc;
        for (Term term : node.terms) {
            auto word = value(term.value);
            bool sign = GetSize(word) > 1 && word[GetSize(word) - 1] != State::S0 &&
                word[GetSize(word) - 1] == word[GetSize(word) - 2];
            macc.terms.push_back({std::move(word), {}, sign, term.negative});
        }
        if (std::none_of(macc.terms.begin(), macc.terms.end(), [](const auto &term) {
                return term.in_a.is_fully_const() && !term.in_a.is_fully_def();
            }))
            macc.optimize(width);
        if (macc.terms.empty()) {
            module->connect(y, SigSpec(State::S0, width));
            return;
        }
        if (std::all_of(macc.terms.begin(), macc.terms.end(), [](const auto &term) {
                return GetSize(term.in_a) <= std::numeric_limits<uint16_t>::max();
            })) {
            auto cell = module->addCell(NEW_ID, ID($macc_v2));
            macc.to_cell(cell);
            cell->setPort(ID::Y, y);
            cell->fixup_parameters();
            return;
        }

        // MACC_V2 stores individual term widths in 16-bit fields.
        SigSpec result(State::S0, width);
        for (int i = 0; i < GetSize(macc.terms); ++i) {
            const auto &term = macc.terms[i];
            auto input = term.in_a;
            input.extend_u0(width, term.is_signed);
            auto next = i + 1 == GetSize(macc.terms) ? y : module->addWire(NEW_ID, width);
            if (term.do_subtract)
                module->addSub(NEW_ID, result, input, next);
            else
                module->addAdd(NEW_ID, result, input, next);
            result = next;
        }
    }

    Module *module;
    const Expressions &expr;
    std::vector<SigSpec> output;
};

void optimize(Design *design, Module *module)
{
    const auto start = std::chrono::steady_clock::now();
    WordGraph graph(design, module);
    auto choices = graph.extract();
    build_alternatives(graph.expr, choices);
    Area baseline;
    auto plan = choose(graph, choices, baseline);

    int commits = 0;
    Emit emit(module, graph.expr);
    for (const auto &choice : choices) {
        auto output = plan.replacements[choice.cell];
        if (!output)
            continue;
        auto cell = graph.info[choice.cell].cell;
        auto sink = cell->getPort(ID::Y);
        auto value = emit.value(*output);
        module->remove(cell);
        module->connect(sink, value);
        ++commits;
    }
    if (commits)
        Pass::call_on_module(design, module, "opt_clean");

    const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    log("CONDITIONAL_ROWS module=%s roots=%d expanded_edges=%d commits=%d emitted=%d "
        "area_before=%.6f area_after=%.6f runtime_s=%.6f peak_kib=%ld\n",
        log_id(module), GetSize(choices), graph.expanded_edges, commits, emit.cells,
        double(baseline) / gates::scale, double(plan.area) / gates::scale, elapsed, usage.ru_maxrss);
}

struct ConditionalRowsPass : Pass {
    ConditionalRowsPass() : Pass("conditional_rows", "factor signed modular sums across selector rows") {}

    void help() override
    {
        log("\n    conditional_rows [selection]\n\n");
        log("Factor modular add/subtract and pure MACC rows at mux/pmux consumers.\n");
        log("Call after alumacc on whole modules with processes lowered.\n\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design);
        log_header(design, "Executing CONDITIONAL_ROWS pass.\n");
        for (auto module : design->selected_modules()) {
            if (!design->selected_whole_module(module) || !module->processes.empty())
                log_cmd_error("conditional_rows requires a whole module with processes lowered: %s\n", log_id(module));
        }
        for (auto module : design->selected_modules())
            optimize(design, module);
    }
} ConditionalRowsPass;

PRIVATE_NAMESPACE_END
