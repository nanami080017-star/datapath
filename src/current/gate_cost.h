#pragma once

#include "resource_sharing.h"
#include "area_model.h"
#include <array>
#include <tuple>

USING_YOSYS_NAMESPACE
namespace native_share { struct Node; struct PlanBit; }
namespace xls_share {

// Fixed-source structural proxy: maccmap.cc and techmap.v at Yosys 28ba3cb9.
// IDs denote shared Boolean functions; only nodes reachable from observed bits
// contribute cost. Source term and port order define the proxy's compression tree.
struct BitCost {
    struct Node {
        Area area = 0;
        int op = -1, a = 0, b = 0, s = 0;
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
        int counter_peer = 0;
        Area paired_discount = 0;
#endif
    };
    using Key = std::tuple<int,int,int,int>;
    struct Mark { size_t nodes, gates, inputs; };
    dict<SigBit,SigBit> aliases;
    dict<SigBit,int> inputs;
    dict<Key,int> gates;
    std::vector<Node> nodes{{},{}};
    std::vector<Key> new_gates;
    std::vector<SigBit> new_inputs;
    bool preserve_routed_mux = false;
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
    bool protected_arithmetic = false;
    int protected_maccs = 0, protected_adders = 0, legacy_wide_products = 0;
#endif
    bool in_arithmetic = false;
    // Populated only for the post-MUX quote. Structural interning gives a
    // shared gate a single origin and a single cost on both sides of an edit.
    std::vector<bool> arithmetic_nodes;

    SigBit resolve(SigBit bit) const {
        auto found = aliases.find(bit);
        return found == aliases.end() ? bit : found->second;
    }
    int input(SigBit bit) {
        bit = resolve(bit);
        if (bit == State::S0) return 0;
        if (bit == State::S1) return 1;
        auto [it, added] = inputs.emplace(bit, GetSize(nodes));
        if (added) {
            nodes.emplace_back();
            new_inputs.push_back(bit);
            if (!arithmetic_nodes.empty()) arithmetic_nodes.push_back(false);
        }
        return it->second;
    }
    void bind(SigBit bit, int id) { if (bit.wire) inputs[bit] = id; }
    int make(int op, int a, int b, int s, Area area) {
        Key key{op,a,b,s};
        auto found = gates.find(key);
        if (found != gates.end()) return found->second;
        int id = GetSize(nodes);
        nodes.push_back({area,op,a,b,s});
        if (!arithmetic_nodes.empty()) arithmetic_nodes.push_back(in_arithmetic);
        gates.emplace(key,id); new_gates.push_back(key);
        return id;
    }
    Mark mark() const { return {nodes.size(),new_gates.size(),new_inputs.size()}; }
    void restore(Mark m) {
        while (new_gates.size() > m.gates) { gates.erase(new_gates.back()); new_gates.pop_back(); }
        while (new_inputs.size() > m.inputs) { inputs.erase(new_inputs.back()); new_inputs.pop_back(); }
        nodes.resize(m.nodes);
        if (!arithmetic_nodes.empty()) arithmetic_nodes.resize(m.nodes);
    }
    Area measure(std::vector<int> pending) const {
        std::vector<bool> counted(nodes.size());
        Area area = 0;
        while (!pending.empty()) {
            int id = pending.back(); pending.pop_back();
            if (id < 2 || counted[id]) continue;
            counted[id] = true;
            const auto &n = nodes[id];
            area += n.area;
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
            if (n.counter_peer && counted[n.counter_peer])
                area -= n.paired_discount;
#endif
            if (n.op >= 0) { pending.push_back(n.a); pending.push_back(n.b); pending.push_back(n.s); }
        }
        return area;
    }
    bool opposite(int a, int b) const {
        return (nodes[a].op == 0 && nodes[a].a == b) || (nodes[b].op == 0 && nodes[b].a == a);
    }
    int inv(int a) {
        if (a < 2) return 1-a;
        return nodes[a].op == 0 ? nodes[a].a : make(0,a,0,0,characterized::inv);
    }
    int both(int a, int b) {
        if (a > b) std::swap(a,b);
        if (a == 0 || opposite(a,b)) return 0;
        if (a == 1 || a == b) return b;
        return make(1,a,b,0,characterized::and2);
    }
    int either(int a, int b) {
        if (a > b) std::swap(a,b);
        if (a == 1 || opposite(a,b)) return 1;
        if (a == 0 || a == b) return b;
        return make(2,a,b,0,characterized::or2);
    }
    int exclusive(int a, int b) {
        if (a > b) std::swap(a,b);
        if (a == 0) return b;
        if (a == 1) return inv(b);
        if (a == b) return 0;
        if (opposite(a,b)) return 1;
        return make(4,a,b,0,characterized::xor2);
    }
    int mux(int a, int b, int s) {
        if (s < 2) return s ? b : a;
        if (a == b) return a;
        if (nodes[s].op == 0) return mux(b,a,nodes[s].a);
        if (a == 0) return both(b,s);
        if (b == 0) return both(a,inv(s));
        if (a == 1) return either(b,inv(s));
        if (b == 1) return either(a,s);
        return make(3,a,b,s,characterized::mux2);
    }
    int routed_mux(int a, int b, int s, bool opt_full_bit) {
        // Simplemap leaves one-constant-data-bit muxes for the final opt -fast.
        // The preceding opt -full folds A=0 or B=1 when this is already a scalar $mux.
        if (!preserve_routed_mux || s < 2 || a == b || (a < 2 && b < 2))
            return mux(a,b,s);
        if (nodes[s].op == 0)
            return routed_mux(b,a,nodes[s].a,opt_full_bit);
        if (opt_full_bit && (a == 0 || b == 1))
            return mux(a,b,s);
        return make(3,a,b,s,characterized::mux2);
    }
    int reduce(std::vector<int> values, bool is_and) {
        pool<int> seen;
        int result = is_and ? 1 : 0;
        for (int value : values)
            if (seen.insert(value).second)
                result = is_and ? both(result,value) : either(result,value);
        return result;
    }
    struct Sum { std::vector<int> y, p, co; };
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
    // GSCL45 FAX1/HAX1; solo majority uses OR2 plus three NAND2.
    std::pair<int, int> protected_counter(int a, int b, int c) {
        std::array<int, 3> pins{a, b, c};
        std::sort(pins.begin(), pins.end());
        std::tie(a, b, c) = std::tie(pins[0], pins[1], pins[2]);
        if (a == b) return {c, a};
        if (b == c) return {a, b};
        if (opposite(a, b)) return {inv(c), c};
        if (opposite(a, c)) return {inv(b), b};
        if (opposite(b, c)) return {inv(a), a};
        if (a == 0 && b == 1) return {inv(c), c};
        if (a == 1) return {inv(exclusive(b, c)), either(b, c)};

        constexpr Area ha = 4693000, fa = 8916700, nand2 = 1877200;
        const bool half = (a == 0);
        const int sum = make(half ? 5 : 7, a, b, c, half ? characterized::xor2 : fa);
        const int carry = make(half ? 6 : 8, a, b, c,
                               half ? characterized::and2 : characterized::or2 + 3 * nand2);
        nodes[sum].counter_peer = carry;
        nodes[carry].counter_peer = sum;
        nodes[sum].paired_discount = nodes[carry].paired_discount =
            nodes[sum].area + nodes[carry].area - (half ? ha : fa);
        return {sum, carry};
    }

    Sum protected_adder(const std::vector<int> &a, const std::vector<int> &b, int carry) {
        ++protected_adders;
        Sum out;
        for (int i=0; i<GetSize(a); ++i) {
            const int incoming = carry;
            const auto endpoints = protected_counter(a[i], b[i], carry);
            carry = endpoints.second;
            out.y.push_back(endpoints.first);
            out.p.push_back(incoming == 0 ? endpoints.first : exclusive(a[i], b[i]));
            out.co.push_back(carry);
        }
        return out;
    }
#endif
    Sum adder(const std::vector<int> &a, const std::vector<int> &b, int ci) {
        int width = GetSize(a), levels = 0;
        while ((1 << levels) < width) ++levels;
        Sum out;
        std::vector<int> p(width),g(width);
        for (int i=0; i<width; ++i) {
            p[i]=exclusive(a[i],b[i]); g[i]=both(a[i],b[i]);
            if (i == 0) g[i]=either(g[i],both(p[i],ci));
        }
        out.p=p;
        for (int i=1; i<=levels; ++i)
            for (int j=(1<<i)-1; j<width; j+=1<<i) {
                g[j]=either(g[j],both(p[j],g[j-(1<<(i-1))]));
                p[j]=both(p[j],p[j-(1<<(i-1))]);
            }
        for (int i=levels; i>0; --i)
            for (int j=(1<<i)+(1<<(i-1))-1; j<width; j+=1<<i) {
                g[j]=either(g[j],both(p[j],g[j-(1<<(i-1))]));
                p[j]=both(p[j],p[j-(1<<(i-1))]);
            }
        for (int i=0; i<width; ++i) out.y.push_back(exclusive(out.p[i],i ? g[i-1] : ci));
        out.co=std::move(g);
        return out;
    }
};

using ReadBit = std::function<int(SigBit)>;
using BindBit = std::function<void(SigBit, int)>;

bool modeled(Cell *);
bool output_port(Cell *, IdString);
void account_cell(Cell *, const SigMap &, BitCost &, const ReadBit &, const BindBit &);
std::vector<int> account_node(const native_share::Node &, BitCost &,
                              const std::function<int(const native_share::PlanBit &)> &);
Area network_area(const std::vector<Cell *> &, const SigMap &, const pool<SigBit> &, BitCost &);

} // namespace xls_share
