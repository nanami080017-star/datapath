#include "kernel/sigtools.h"

#include <chrono>
#include <map>
#include <sys/resource.h>

USING_YOSYS_NAMESPACE
PRIVATE_NAMESPACE_BEGIN

struct HeldCells {
    std::vector<std::pair<Cell *, IdString>> types;

    void add(Cell *cell)
    {
        types.emplace_back(cell, cell->type);
        cell->type = ID(auto_route_word_held);
    }

    ~HeldCells()
    {
        for (const auto &[cell, type] : types)
            cell->type = type;
    }
};

struct Route {
    Cell *cell;
    SigSpec a, b, s, y;
    pool<int> ports;

    bool retained() const { return cell->type == ID($mux); }
};

struct Endpoint {
    IdString owner, port;
    SigSpec bits;

    bool primary() const { return port.empty(); }
};

struct Counts {
    int mux = 0, pmux_local = 0, bits = 0, nested = 0, broadcast = 0;
    int shared_select_groups = 0, joint_groups = 0, joint_cells = 0;
    int joint_primary = 0, joint_arithmetic = 0;
};

std::vector<Endpoint> endpoints(Module *module, SigMap &sigmap)
{
    std::vector<Endpoint> ports;
    for (auto wire : module->wires())
        if (wire->port_output)
            ports.push_back({wire->name, IdString(), sigmap(wire)});
    for (auto cell : module->cells())
        if (cell->type.in(ID($alu), ID($macc), ID($macc_v2), ID($mul), ID($add), ID($sub), ID($neg)))
            for (const auto &[port, bits] : cell->connections())
                if (port.in(ID::A, ID::B, ID::C) && !bits.empty())
                    ports.push_back({cell->name, port, sigmap(bits)});
    return ports;
}

void collect(Module *module, HeldCells &held, Counts &counts)
{
    SigMap sigmap(module);
    std::vector<Route> routes;
    dict<SigBit, std::vector<std::pair<int, int>>> drivers;
    std::map<std::pair<IdString, SigSpec>, std::vector<int>> controls;
    for (auto cell : module->cells()) {
        if (!cell->type.in(ID($mux), ID($pmux)))
            continue;
        int index = GetSize(routes);
        auto y = sigmap(cell->getPort(ID::Y));
        auto s = sigmap(cell->getPort(ID::S));
        for (int lane = 0; lane < GetSize(y); ++lane)
            if (y[lane].wire)
                drivers[y[lane]].emplace_back(index, lane);
        if (cell->type == ID($mux)) {
            controls[{cell->type, s}].push_back(index);
            ++counts.mux;
            counts.bits += GetSize(y);
        } else {
            ++counts.pmux_local;
        }
        routes.push_back({cell, sigmap(cell->getPort(ID::A)), sigmap(cell->getPort(ID::B)),
                          std::move(s), std::move(y), {}});
    }

    if (routes.empty())
        return;

    const auto ports = endpoints(module, sigmap);
    for (int i = 0; i < GetSize(ports); ++i) {
        // Demand follows only the lane read by this port, through the
        // existing data branches. Select-wire fanout is counted by controls.
        pool<SigBit> seen;
        std::vector<SigBit> pending;
        auto enqueue = [&](SigBit bit) {
            if (drivers.count(bit) && seen.insert(bit).second)
                pending.push_back(bit);
        };
        for (SigBit bit : ports[i].bits)
            enqueue(bit);
        for (int cursor = 0; cursor < GetSize(pending); ++cursor)
            for (const auto &[index, lane] : drivers.at(pending[cursor])) {
                auto &route = routes[index];
                route.ports.insert(i);
                enqueue(route.a[lane]);
                for (int branch = 0; branch < GetSize(route.s); ++branch)
                    enqueue(route.b[branch * GetSize(route.y) + lane]);
            }
    }

    for (auto &route : routes) {
        if (!route.retained())
            continue;
        auto is_nested = [&](const SigSpec &data) {
            for (SigBit bit : data)
                if (drivers.count(bit))
                    return true;
            return false;
        };
        counts.nested += is_nested(route.a) || is_nested(route.b);
        counts.broadcast += route.ports.size() > 1;
    }

    for (const auto &[key, members] : controls) {
        if (members.size() < 2)
            continue;
        ++counts.shared_select_groups;
        std::vector<int> used;
        pool<int> reached;
        for (int i : members) {
            if (routes[i].ports.empty())
                continue;
            used.push_back(i);
            reached.insert(routes[i].ports.begin(), routes[i].ports.end());
        }
        if (used.size() < 2 || reached.size() < 2)
            continue;
        // Two separate routing cells and two separate endpoint ports. The
        // ordered select vector and operator type identify the arm policy.
        ++counts.joint_groups;
        counts.joint_cells += GetSize(used);
        log("AUTO_ROUTE_WORD_GROUP module=%s type=%s select=%s cells=", log_id(module),
            log_id(key.first), log_signal(key.second));
        for (int i : used)
            log("%s,", log_id(routes[i].cell));
        log(" ports=");
        for (int i : reached) {
            const auto &port = ports[i];
            counts.joint_primary += port.primary();
            counts.joint_arithmetic += !port.primary();
            log("%s", log_id(port.owner));
            if (!port.primary())
                log(".%s", log_id(port.port));
            log(",");
        }
        log("\n");
    }

    for (const auto &route : routes)
        if (route.retained())
            held.add(route.cell);
}

struct AutoRouteWordPass : Pass {
    AutoRouteWordPass() : Pass("auto_route_word", "retain current binary word MUXes through auto_partition") {}

    void help() override
    {
        log("    auto_route_word\n");
        log("\n");
        log("Run after product and Booth lowering in place of auto_partition. The\n");
        log("loaded auto_partition pass runs once with $mux cells masked. The\n");
        log("original types are restored before returning. Parallel MUXes pass\n");
        log("through the normal technology mapping.\n");
    }

    void execute(std::vector<std::string> args, Design *design) override
    {
        extra_args(args, 1, design, false);
        const auto start = std::chrono::steady_clock::now();
        Counts counts;
        double collect_s;
        {
            HeldCells held;
            for (auto module : design->modules())
                if (!module->get_blackbox_attribute())
                    collect(module, held, counts);
            collect_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
            RTLIL::Selection whole(true, false, design);
            Pass::call_on_selection(design, whole, "auto_partition");
        }
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        rusage usage{};
        getrusage(RUSAGE_SELF, &usage);
        log("AUTO_ROUTE_WORD mux=%d pmux_local=%d bits=%d nested=%d broadcast=%d shared_select_groups=%d "
            "joint_groups=%d joint_cells=%d joint_primary=%d joint_arithmetic=%d "
            "collect_s=%.9f runtime_s=%.9f peak_kib=%ld\n",
            counts.mux, counts.pmux_local, counts.bits, counts.nested, counts.broadcast,
            counts.shared_select_groups, counts.joint_groups, counts.joint_cells,
            counts.joint_primary, counts.joint_arithmetic, collect_s, elapsed, usage.ru_maxrss);
    }
} AutoRouteWordPass;

PRIVATE_NAMESPACE_END
