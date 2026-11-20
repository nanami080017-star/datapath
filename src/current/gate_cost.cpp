#include "gate_cost.h"

namespace xls_share {

static void extend(std::vector<int> &bits, int width, bool sign) {
    int fill = sign && !bits.empty() ? bits.back() : 0;
    bits.resize(width,fill);
}

// Same row compression and low-bit packing rules as upstream maccmap.cc.
// The arithmetic is in Z/(2^width); the highest carry is not an observed root.
static std::vector<int> arithmetic_bits(Cell *cell, const SigMap &map, BitCost &cost, const ReadBit &read) {
    int width = GetSize(cell->getPort(ID::Y));
    // Column order follows normalized term insertion and erasure.
    std::vector<pool<int>> columns(width);
    auto add_bit = [&](int bit,int position) {
        while (position < width && bit != 0) {
            if (columns[position].insert(bit).second) break;
            columns[position++].erase(bit);
        }
    };
    auto add_row = [&](std::vector<int> row,bool sign,bool subtract) {
        extend(row,width,sign);
        if (subtract) add_bit(1,0);
        for (int i=0;i<width;++i) add_bit(subtract ? cost.inv(row[i]) : row[i],i);
    };
    auto macc=operation_macc(cell,map);
    for (auto &term : macc.terms)
        if (GetSize(term.in_a)<GetSize(term.in_b))
            std::swap(term.in_a,term.in_b);
    for (const auto &term : macc.terms) {
        std::vector<int> a,b;
        for (auto bit : term.in_a) a.push_back(read(bit));
        for (auto bit : term.in_b) b.push_back(read(bit));
        if (b.empty()) { add_row(a,term.is_signed,term.do_subtract); continue; }
        extend(a,width,term.is_signed);
        if (GetSize(b)>width) b.resize(width);
        for (int i=0;i<GetSize(b);++i) {
            bool negative = term.is_signed && i+1==GetSize(b);
            std::vector<int> row(width,0);
            for (int j=i;j<width;++j)
                row[j]=cost.both(negative ? cost.inv(a[j]) : a[j],b[i]);
            add_row(row,false,term.do_subtract);
            if (negative) {
                std::vector<int> correction(width,0); correction[i]=b[i];
                add_row(correction,false,term.do_subtract);
            }
            for (int j=width-1;j>0;--j) a[j]=a[j-1];
            if (width) a[0]=0;
        }
    }
    std::vector<std::vector<int>> rows;
    std::vector<int> slots;
    for (;;) {
        std::vector<int> row(width,0);
        bool nonzero=false;
        for (int i=0;i<width;++i)
            if (!columns[i].empty()) {
                row[i]=*columns[i].begin(); columns[i].erase(columns[i].begin()); nonzero=true;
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
                    int bit=*columns[i].begin(); columns[i].erase(columns[i].begin());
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
    return cell->type.in(ID($add),ID($sub),ID($mul),ID($macc_v2),ID($alu),
        ID($mux),ID($pmux),ID($_MUX_),ID($not),ID($reduce_and),ID($reduce_or),
        ID($and),ID($or),ID($xor),ID($xnor),ID($logic_not),ID($logic_and),
        ID($logic_or),ID($reduce_bool),ID($reduce_xor),ID($reduce_xnor),ID($eq),ID($ne));
}
bool output_port(Cell *cell,IdString port) {
    return port==ID::Y || (cell->type==ID($alu) && port.in(ID::X,ID::CO));
}
void account_cell(Cell *cell,const SigMap &map,BitCost &cost,const ReadBit &read,const BindBit &bind) {
    auto port=[&](IdString name) {
        std::vector<int> value;
        for (auto bit : map(cell->getPort(name))) value.push_back(read(bit));
        return value;
    };
    auto output=[&](IdString name,const std::vector<int> &value) {
        auto bits=map(cell->getPort(name));
        for (int i=0;i<GetSize(bits);++i) if (bits[i].wire) bind(bits[i],value[i]);
    };
    if (cell->type.in(ID($mul),ID($macc_v2))) {
        output(ID::Y,arithmetic_bits(cell,map,cost,read)); return;
    }
    auto a=port(ID::A);
    int width=GetSize(cell->getPort(ID::Y));
    if (cell->type.in(ID($add),ID($sub))) {
        auto b=port(ID::B);
        bool sign=cell->getParam(ID::A_SIGNED).as_bool()&&cell->getParam(ID::B_SIGNED).as_bool();
        extend(a,width,sign);extend(b,width,sign);
        bool subtract=cell->type==ID($sub);
        if(subtract) for(int &bit:b) bit=cost.inv(bit);
        output(ID::Y,cost.adder(a,b,subtract?1:0).y);return;
    }
    if (cell->type==ID($alu)) {
        auto b=port(ID::B);
        extend(a,width,cell->getParam(ID::A_SIGNED).as_bool());
        extend(b,width,cell->getParam(ID::B_SIGNED).as_bool());
        int bi=port(ID::BI)[0],ci=port(ID::CI)[0];
        for (int &bit : b) bit=cost.mux(bit,cost.inv(bit),bi);
        auto sum=cost.adder(a,b,ci);
        output(ID::Y,sum.y); output(ID::X,sum.p); output(ID::CO,sum.co); return;
    }
    if (cell->type.in(ID($mux),ID($pmux),ID($_MUX_))) {
        auto b=port(ID::B),s=port(ID::S);
        std::vector<int> result(width);
        for (int i=0;i<width;++i) {
            if (cell->type!=ID($pmux)) { result[i]=cost.mux(a[i],b[i],s[0]); continue; }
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
    if (cell->type==ID($not)) {
        extend(a,width,cell->getParam(ID::A_SIGNED).as_bool());
        for (int i=0;i<width;++i) y[i]=cost.inv(a[i]);
    } else if (cell->type.in(ID($reduce_and),ID($reduce_or),ID($reduce_bool),ID($logic_not))) {
        y[0]=cost.reduce(a,cell->type==ID($reduce_and));
        if (cell->type==ID($logic_not)) y[0]=cost.inv(y[0]);
    } else if (cell->type.in(ID($reduce_xor),ID($reduce_xnor))) {
        for (int bit:a) y[0]=cost.exclusive(y[0],bit);
        if (cell->type==ID($reduce_xnor)) y[0]=cost.inv(y[0]);
    } else {
        auto b=port(ID::B);
        if (cell->type.in(ID($logic_and),ID($logic_or))) {
            int aa=cost.reduce(a,false),bb=cost.reduce(b,false);
            y[0]=cell->type==ID($logic_and)?cost.both(aa,bb):cost.either(aa,bb);
        } else {
            int n=cell->type.in(ID($eq),ID($ne))?std::max(GetSize(a),GetSize(b)):width;
            bool sign=cell->getParam(ID::A_SIGNED).as_bool()&&cell->getParam(ID::B_SIGNED).as_bool();
            extend(a,n,sign); extend(b,n,sign);
            std::vector<int> compare;
            for (int i=0;i<n;++i) {
                int bit=cell->type==ID($and)?cost.both(a[i],b[i]):
                    cell->type==ID($or)?cost.either(a[i],b[i]):cost.exclusive(a[i],b[i]);
                if (cell->type.in(ID($eq),ID($ne))) compare.push_back(bit);
                else y[i]=cell->type==ID($xnor)?cost.inv(bit):bit;
            }
            if (cell->type.in(ID($eq),ID($ne))) {
                y[0]=cost.reduce(compare,false);
                if (cell->type==ID($eq)) y[0]=cost.inv(y[0]);
            }
        }
    }
    output(ID::Y,y);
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
