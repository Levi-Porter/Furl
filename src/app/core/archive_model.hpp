// An open archive as the app sees it: a tree over the engine's flat, path-sorted entry list, with folder
// totals, a global name order, sorting and searching. Built once on a worker thread, then only read.
#pragma once

#include <memory>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

#include "app/base/kinds.hpp"
#include "app/core/names.hpp"
#include "app/gfx/roll.hpp"
#include "furl/furl.hpp"

namespace furl::app {

using NodeId = std::uint32_t;
inline constexpr NodeId kRoot = 0;
inline constexpr std::uint32_t kNoEntry = ~std::uint32_t{0};

struct Node {
    std::wstring_view path{};        // points into the archive's entries
    std::uint32_t name_at = 0;       // where the last part of the path starts
    std::uint32_t entry = kNoEntry;  // kNoEntry: a folder that is only implied by what is inside it
    NodeId parent = kRoot;
    std::uint32_t first = 0, count = 0;  // children, as a range in child_ids_
    std::uint32_t files = 0;             // files below a folder
    std::uint64_t size = 0, packed = 0;  // for folders: everything below
    std::uint64_t modified = 0;          // for folders: their own time, or the newest below
    Kind kind = Kind::other;
    bool folder = false;

    [[nodiscard]] std::wstring_view name() const { return path.substr(name_at); }
};

enum class Column : std::uint8_t { name, size, packed, saved, modified, type };
struct Sort {
    Column column = Column::name;
    bool descending = false;
    friend bool operator==(const Sort&, const Sort&) = default;
};

class ArchiveModel {
  public:
    // Takes over the archive. Returns null when stopped.
    [[nodiscard]] static std::shared_ptr<ArchiveModel> build(std::unique_ptr<Archive> archive,
                                                             std::stop_token stop = {});

    // The same contents without the archive behind them. Lets the view stay up while the file is replaced.
    [[nodiscard]] std::shared_ptr<ArchiveModel> detached() const;

    [[nodiscard]] bool attached() const { return archive_ != nullptr; }
    [[nodiscard]] Archive& archive() const { return *archive_; }
    [[nodiscard]] const ArchiveInfo& info() const { return info_; }
    [[nodiscard]] const Node& node(NodeId id) const { return nodes_[id]; }
    [[nodiscard]] std::size_t size() const { return nodes_.size(); }
    [[nodiscard]] std::span<const NodeId> children(NodeId folder) const;
    [[nodiscard]] NodeId find_folder(std::wstring_view path) const;  // the deepest part of it that exists

    [[nodiscard]] const KindTotals& kinds() const { return kinds_; }
    [[nodiscard]] const Stripes& stripes() const { return stripes_; }

    // One folder, sorted, folders first. Empty when stopped.
    [[nodiscard]] std::vector<NodeId> list(NodeId folder, Sort sort, std::stop_token stop = {}) const;
    // Everything in the archive that matches, sorted the same way.
    [[nodiscard]] std::vector<NodeId> search(const Query& query, Sort sort, std::stop_token stop = {}) const;

    // Entry indexes for the engine: a folder stands for everything below it.
    [[nodiscard]] std::vector<std::uint32_t> entries_of(std::span<const NodeId> nodes) const;

  private:
    void build_tree();
    void build_totals();
    void build_ranks();
    void sort_nodes(std::vector<NodeId>& ids, Sort sort) const;

    std::unique_ptr<Archive> archive_;
    ArchiveInfo info_;
    std::wstring paths_;  // detached: what the nodes' paths point into
    std::vector<Node> nodes_;
    std::vector<NodeId> child_ids_;
    std::vector<std::uint32_t> rank_;  // position of each node in the order of all names
    KindTotals kinds_{};
    Stripes stripes_;
};

// The pattern of a roll: contents in the order given, boiled down to a handful of stretches, in true
// proportion.
class StripeBuilder {
  public:
    void add(Kind kind, std::uint64_t bytes);
    [[nodiscard]] Stripes finish(std::size_t most = 16) const;

  private:
    struct Run {
        Kind kind;
        double bytes;
    };
    void squeeze();
    std::vector<Run> runs_;
};
[[nodiscard]] Stripes simplify(const Stripes& stripes, std::size_t most);

}  // namespace furl::app
