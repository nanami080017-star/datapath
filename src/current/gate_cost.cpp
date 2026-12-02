#include "gate_cost.h"
#include "../native_share/plan.h"
#include <map>
#include <utility>

#ifdef AUTO_NATIVE_PROTECTED_QUOTE
#include "../auto_research/native_protected_quote/column_quote.h"
#endif

namespace xls_share {

static void extend(std::vector<int> &bits, int width, bool sign) {
    int fill = sign && !bits.empty() ? bits.back() : 0;
    bits.resize(width,fill);
}

// Column keys track physical bits; the paired integer tracks their Boolean functions.
// maccmap generates wires after the selected plan, so those NEW_IDs sort first.
// The plan creates its Y wires in reverse node order, fixing their SigBit order.
struct BitKey {
    enum Kind { Constant, Generated, Planned, Signal } kind;
    int index, offset;
    const Wire *source = nullptr;
    auto operator<=>(const BitKey &) const = default;
};
using Entry = std::pair<BitKey, int>;

static Entry physical_bit(SigBit bit, int value) {
    if (bit.wire)
        return {{BitKey::Signal, bit.wire->name.index_, bit.offset, bit.wire}, value};
    return {{BitKey::Constant, int(bit.data), 0}, value};
}

// Both RTLIL and candidate terms feed the same maccmap column compressor.
template<class VisitTerms, class Input>
static std::vector<int> arithmetic_bits(int width, BitCost &cost, VisitTerms visit, Input input) {
    const Entry zero = physical_bit(State::S0, 0);
    const Entry one = physical_bit(State::S1, 1);
    std::vector<std::map<BitKey, int>> columns(width);
    int generated = 0;
    auto add_bit = [&](const Entry &bit, int position) {
        if (bit.first.kind == BitKey::Constant && bit.first.index == State::S0) return;
        for (; position < width; ++position) {
            auto &column = columns[position];
            auto [it, added] = column.insert(bit);
            if (added) break;
            column.erase(it);
        }
    };
    auto add_row = [&](auto bit_at, bool subtract) {
        int complement = 0;
        if (subtract) {
            complement = --generated;
            add_bit(one, 0);
        }
        for (int j = 0; j < width; ++j) {
            auto bit = bit_at(j);
            if (subtract)
                bit = {{BitKey::Generated, complement, j}, cost.inv(bit.second)};
            add_bit(bit, j);
        }
    };
    auto add_term = [&](const auto &a, const auto &b, bool sign, bool subtract) {
        auto left = [&](int j) -> Entry {
            if (j < GetSize(a)) return input(a[j]);
            if (!sign) return zero;
            if (!a.empty()) return input(a[GetSize(a)-1]);
            return physical_bit(State::Sx, cost.input(State::Sx));
        };
        if (b.empty()) {
            add_row(left, subtract);
            return;
        }
        int b_width = std::min(width, GetSize(b));
        for (int i = 0; i < b_width; ++i) {
            const bool negative = sign && i + 1 == b_width;
            const int product_row = --generated;
            const auto factor = input(b[i]);
            add_row([&](int j) -> Entry {
                int value = 0;
                if (j >= i) {
                    int bit = left(j-i).second;
                    value = cost.both(negative ? cost.inv(bit) : bit, factor.second);
                }
                return {{BitKey::Generated, product_row, j}, value};
            }, subtract);
            if (negative)
                add_row([&](int j) { return j == i ? factor : zero; }, subtract);
        }
    };
    visit([&](const auto &a, const auto &b, bool sign, bool subtract) {
        if (GetSize(a) < GetSize(b)) add_term(b, a, sign, subtract);
        else add_term(a, b, sign, subtract);
    });
    auto take_first = [&](int i) {
        auto &column = columns[i];
        auto it = column.begin();
        int value = it->second;
        column.erase(it);
        return value;
    };
    std::vector<std::vector<int>> rows;
    std::vector<int> slots;
    for (;;) {
        std::vector<int> row(width,0);
        bool nonzero=false;
        for (int i=0;i<width;++i)
            if (!columns[i].empty()) {
                row[i]=take_first(i); nonzero=true;
            }
        if (!nonzero) break;
        rows.push_back(std::move(row));
        for (;;) {
            int free=GetSize(rows)-1-GetSize(slots), depth=0, position=0;
            for (int i=0;i<width;++i)
                if (depth <= GetSize(columns[i])) { depth=GetSize(columns[i]); position=i; }
            if (!depth || position>4) break;
            int required=0;
            for (int i=0;i<=position;++i)
                if (GetSize(columns[i])==depth) required+=1<<i;
            if (required>free) break;
            for (int i=0;i<=position;++i)
                if (GetSize(columns[i])==depth) {
                    int bit=take_first(i);
                    for (int j=0;j<(1<<i);++j) slots.push_back(bit);
                }
        }
    }
    if (rows.empty()) return std::vector<int>(width,0);
    if (rows.size()==1) return rows.front();
    while (rows.size()>2) {
        std::vector<std::vector<int>> next;
        for (int i=0;i<GetSize(rows);) {
            if (i+2>=GetSize(rows)) { next.push_back(std::move(rows[i++])); continue; }
            std::vector<int> sum(width),carry(width);
            for (int j=0;j<width;++j) {
                int p=cost.exclusive(rows[i][j],rows[i+1][j]);
                sum[j]=cost.exclusive(p,rows[i+2][j]);
                carry[j]=cost.either(cost.both(rows[i][j],rows[i+1][j]),cost.both(rows[i+2][j],p));
            }
            int extra=0;
            if (!slots.empty()) { extra=slots.back(); slots.pop_back(); }
            for (int j=width-1;j>0;--j) carry[j]=carry[j-1];
            if (width) carry[0]=extra;
            next.push_back(std::move(sum)); next.push_back(std::move(carry)); i+=3;
        }
        rows=std::move(next);
    }
    int ci=slots.empty()?0:slots.back();
    return cost.adder(rows[0],rows[1],ci).y;
}

bool modeled(Cell *cell) {
    return cell->type.in(ID($add),ID($sub),ID($mul),ID($macc),ID($macc_v2),ID($alu),
        ID($mux),ID($pmux),ID($_MUX_),ID($not),ID($reduce_and),ID($reduce_or),
        ID($and),ID($or),ID($xor),ID($xnor),ID($logic_not),ID($logic_and),
        ID($logic_or),ID($reduce_bool),ID($reduce_xor),ID($reduce_xnor),ID($eq),ID($ne));
}
bool output_port(Cell *cell,IdString port) {
    return port==ID::Y || (cell->type==ID($alu) && port.in(ID::X,ID::CO));
}
template<class Port, class Output, class SignedPort>
static void account_logic(IdString type, int width, BitCost &cost, Port port, Output output, SignedPort signed_port) {
    auto a=port(ID::A);
    if (type.in(ID($add),ID($sub))) {
        auto b=port(ID::B);
        bool sign=signed_port(ID::A_SIGNED) && signed_port(ID::B_SIGNED);
        extend(a,width,sign);extend(b,width,sign);
        bool subtract=type==ID($sub);
        if(subtract) for(int &bit:b) bit=cost.inv(bit);
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
        if (cost.protected_arithmetic) {
            output(ID::Y, cost.protected_adder(a, b, subtract ? 1 : 0).y);
            return;
        }
#endif
        output(ID::Y,cost.adder(a,b,subtract?1:0).y);return;
    }
    if (type==ID($alu)) {
        auto b=port(ID::B);
        bool sign=signed_port(ID::A_SIGNED) && signed_port(ID::B_SIGNED);
        int bi=port(ID::BI)[0],ci=port(ID::CI)[0];
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
        if (cost.protected_arithmetic) {
            extend(a, width, signed_port(ID::A_SIGNED));
            extend(b, width, signed_port(ID::B_SIGNED));
            for (int &bit : b) bit = cost.exclusive(bit, bi);
            auto sum = cost.protected_adder(a, b, ci);
            output(ID::Y, sum.y); output(ID::X, sum.p); output(ID::CO, sum.co);
            return;
        }
#endif
        extend(a,width,sign);extend(b,width,sign);
        for (int &bit : b) bit=cost.mux(bit,cost.inv(bit),bi);
        auto sum=cost.adder(a,b,ci);
        output(ID::Y,sum.y); output(ID::X,sum.p); output(ID::CO,sum.co); return;
    }
    if (type.in(ID($mux),ID($pmux),ID($_MUX_))) {
        auto b=port(ID::B),s=port(ID::S);
        std::vector<int> result(width);
        for (int i=0;i<width;++i) {
            if (type!=ID($pmux)) {
                result[i]=cost.routed_mux(a[i],b[i],s[0],type == ID($mux) && width == 1);
                continue;
            }
            dict<int,std::vector<int>> groups;
            std::vector<int> enabled;
            for (int j=0;j<GetSize(s);++j) {
                int data=b[j*width+i];
                if (data==a[i] || s[j]==0) continue;
                groups[data].push_back(s[j]);
                if (a[i]!=0) enabled.push_back(s[j]);
            }
            result[i]=a[i];
            if (groups.size()==1) {
                const auto &g=*groups.begin();
                result[i]=cost.mux(a[i],g.first,cost.reduce(g.second,false));
            } else if (!groups.empty()) {
                std::vector<int> terms;
                for (const auto &g:groups) terms.push_back(cost.both(g.first,cost.reduce(g.second,false)));
                int value=cost.reduce(std::move(terms),false);
                result[i]=a[i]==0?value:cost.mux(a[i],value,cost.reduce(std::move(enabled),false));
            }
        }
        output(ID::Y,result); return;
    }
    std::vector<int> y(width,0);
    if (type==ID($not)) {
        extend(a,width,signed_port(ID::A_SIGNED));
        for (int i=0;i<width;++i) y[i]=cost.inv(a[i]);
    } else if (type.in(ID($reduce_and),ID($reduce_or),ID($reduce_bool),ID($logic_not))) {
        y[0]=cost.reduce(a,type==ID($reduce_and));
        if (type==ID($logic_not)) y[0]=cost.inv(y[0]);
    } else if (type.in(ID($reduce_xor),ID($reduce_xnor))) {
        for (int bit:a) y[0]=cost.exclusive(y[0],bit);
        if (type==ID($reduce_xnor)) y[0]=cost.inv(y[0]);
    } else {
        auto b=port(ID::B);
        if (type.in(ID($logic_and),ID($logic_or))) {
            int aa=cost.reduce(a,false),bb=cost.reduce(b,false);
            y[0]=type==ID($logic_and)?cost.both(aa,bb):cost.either(aa,bb);
        } else {
            int n=type.in(ID($eq),ID($ne))?std::max(GetSize(a),GetSize(b)):width;
            bool sign=signed_port(ID::A_SIGNED) && signed_port(ID::B_SIGNED);
            extend(a,n,sign); extend(b,n,sign);
            std::vector<int> compare;
            for (int i=0;i<n;++i) {
                int bit=type==ID($and)?cost.both(a[i],b[i]):
                    type==ID($or)?cost.either(a[i],b[i]):cost.exclusive(a[i],b[i]);
                if (type.in(ID($eq),ID($ne))) compare.push_back(bit);
                else y[i]=type==ID($xnor)?cost.inv(bit):bit;
            }
            if (type.in(ID($eq),ID($ne))) {
                y[0]=cost.reduce(compare,false);
                if (type==ID($eq)) y[0]=cost.inv(y[0]);
            }
        }
    }
    output(ID::Y,y);
}

struct ArithmeticScope {
    BitCost &cost;
    bool previous;

    ArithmeticScope(BitCost &cost, bool arithmetic)
        : cost(cost), previous(std::exchange(cost.in_arithmetic, arithmetic)) {}
    ~ArithmeticScope() { cost.in_arithmetic = previous; }
};

void account_cell(Cell *cell,const SigMap &map,BitCost &cost,const ReadBit &read,const BindBit &bind) {
    ArithmeticScope scope(cost, arithmetic_cell(cell));
    auto port=[&](IdString name) {
        std::vector<int> value;
        for (auto bit : map(cell->getPort(name))) value.push_back(read(bit));
        return value;
    };
    auto output=[&](IdString name,const std::vector<int> &value) {
        auto bits=map(cell->getPort(name));
        for (int i=0;i<GetSize(bits);++i) if (bits[i].wire) bind(bits[i],value[i]);
    };
    const int width = GetSize(cell->getPort(ID::Y));
    if (cell->type.in(ID($mul), ID($macc), ID($macc_v2))) {
        const auto macc = cell->type == ID($mul) ? operation_macc(cell, map) : Macc(cell);
        auto visit = [&](auto add) {
            for (const auto &t : macc.terms) add(t.in_a, t.in_b, t.is_signed, t.do_subtract);
        };
        auto input = [&](SigBit bit) { return physical_bit(bit, read(map(bit))); };
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
        if (cost.protected_arithmetic) {
            auto dedicated = product_arithmetic::standalone_product(cell);
            if (!dedicated || !dedicated->is_wide_booth()) {
                output(ID::Y, protected_columns(width, cost, visit, input));
                return;
            }
            ++cost.legacy_wide_products;
        }
#endif
        output(ID::Y, arithmetic_bits(width, cost, visit, input));
    } else {
        account_logic(cell->type, width, cost, port, output,
                      [&](IdString key) { return cell->getParam(key).as_bool(); });
    }
}

std::vector<int> account_node(const native_share::Node &node, BitCost &cost,
                              const std::function<int(const native_share::PlanBit &)> &read) {
    ArithmeticScope scope(cost, node.type.in(ID($macc_v2), ID($alu)));
    if (node.type == ID($macc_v2)) {
        auto visit = [&](auto add) {
            for (const auto &t : node.terms) add(t.a, t.b, t.sign, t.subtract);
        };
        auto input = [&](const native_share::PlanBit &bit) -> Entry {
            int value = read(bit);
            if (bit.node < 0) return physical_bit(bit.external, value);
            return {{BitKey::Planned, bit.node, bit.offset}, value};
        };
#ifdef AUTO_NATIVE_PROTECTED_QUOTE
        if (cost.protected_arithmetic) {
            if (node.terms.size() != 1 ||
                !keep_wide_booth_quote(GetSize(node.terms.front().a), GetSize(node.terms.front().b),
                                      node.width, node.terms.front().sign, node.terms.front().subtract))
                return protected_columns(node.width, cost, visit, input);
            ++cost.legacy_wide_products;
        }
#endif
        return arithmetic_bits(node.width, cost, visit, input);
    }
    auto port = [&](IdString name) {
        const auto &bits = name == ID::A ? node.a : name == ID::B ? node.b : node.s;
        std::vector<int> values;
        values.reserve(bits.size());
        for (const auto &bit : bits) values.push_back(read(bit));
        return values;
    };
    std::vector<int> y;
    account_logic(node.type, node.width, cost, port,
                  [&](IdString name, const std::vector<int> &v) { if (name == ID::Y) y = v; },
                  [&](IdString) { return node.sign; });
    return y;
}

Area network_area(const std::vector<Cell *> &cells,const SigMap &map,const pool<SigBit> &outputs,BitCost &cost) {
    dict<SigBit,Cell *> drivers;
    for (auto cell:cells)
        for (const auto &port:cell->connections())
            if (output_port(cell,port.first))
                for (auto bit:map(port.second))
                    if (bit.wire) drivers[bit]=cell;
    pool<Cell *> emitted;
    std::function<int(SigBit)> value=[&](SigBit bit) {
        bit=cost.resolve(bit);
        auto driver=drivers.find(bit);
        if (driver!=drivers.end() && emitted.insert(driver->second).second)
            account_cell(driver->second,map,cost,value,[&](SigBit b,int id){cost.bind(b,id);});
        return cost.input(bit);
    };
    std::vector<int> roots;
    for (auto bit:outputs) roots.push_back(value(bit));
    return cost.measure(std::move(roots));
}

Area patch_area(Module &module,const SigSpec &outputs) {
    SigMap map(&module); BitCost cost;
    std::vector<Cell *> cells;
    for (auto cell:module.cells()) cells.push_back(cell);
    return network_area(cells,map,pool<SigBit>(outputs.begin(),outputs.end()),cost);
}

} // namespace xls_share
