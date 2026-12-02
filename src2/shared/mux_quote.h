#pragma once

#include "resource_sharing.h"

namespace xls_share {
namespace liberty_cover { class Library; }

struct PostMuxCost {
    Area before = 0;
    Area structural_delta = 0, route_delta = 0;
    std::optional<std::pair<Area, Area>> liberty;

    Area delta() const;
    bool better_than(const PostMuxCost &) const;
    void log_region(const char *pass, int proposal) const;
};

class PostMuxQuote {
    const Yosys::ModWalker &walker;
    std::string liberty_path;
    const liberty_cover::Library *library = nullptr;
    std::unique_ptr<AreaModel> model;
    std::optional<AreaQuote::Region> region;
    std::vector<Yosys::Cell *> removed;
    Yosys::SigSpec original;

public:
    PostMuxQuote(const Yosys::ModWalker &, std::string liberty_path);
    ~PostMuxQuote();
    PostMuxCost quote(const native_share::Plan &);
};

} // namespace xls_share
