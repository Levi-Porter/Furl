#include "app/core/archive_model.hpp"

#include <algorithm>
#include <cmath>
#include <execution>
#include <numeric>
#include <unordered_map>

namespace furl::app {
namespace {

constexpr std::size_t kParallelFrom = 20'000;  // below this a plain sort is quicker

template <class T, class Less>
void sort_fast(std::vector<T>& items, Less less) {
    if (items.size() < kParallelFrom) {
        std::ranges::sort(items, less);
    } else {
        std::sort(std::execution::par, items.begin(), items.end(), less);
    }
}

}  // namespace

std::shared_ptr<ArchiveModel> ArchiveModel::build(std::unique_ptr<Archive> archive, std::stop_token stop) {
    auto model = std::make_shared<ArchiveModel>();
    model->archive_ = std::move(archive);
    model->info_ = model->archive_->info();
    model->build_tree();
    if (stop.stop_requested()) return nullptr;
    model->build_totals();
    if (stop.stop_requested()) return nullptr;
    model->build_ranks();
    return stop.stop_requested() ? nullptr : model;
}

std::shared_ptr<ArchiveModel> ArchiveModel::detached() const {
    auto copy = std::make_shared<ArchiveModel>();
    copy->info_ = info_;
    copy->nodes_ = nodes_, copy->child_ids_ = child_ids_, copy->rank_ = rank_;
    copy->kinds_ = kinds_, copy->stripes_ = stripes_;
    // Folders that are only implied stand right before the entry they were found in. Their paths are the
    // beginning of its path and share its memory, which has to stay that way: there can be thousands of
    // levels.
    const auto each = [&](auto&& f) {
        const wchar_t* last = nullptr;
        for (std::size_t i = nodes_.size(); i-- > 0;) {
            f(i, nodes_[i].path.data() != last);
            last = nodes_[i].path.data();
        }
    };
    std::size_t length = 0, at = 0;
    each([&](std::size_t i, bool other) { length += other ? nodes_[i].path.size() : 0; });
    copy->paths_.reserve(length);  // never grows again, so the views stay valid
    each([&](std::size_t i, bool other) {
        const auto path = nodes_[i].path;
        if (other) at = copy->paths_.size(), copy->paths_ += path;
        copy->nodes_[i].path = std::wstring_view(copy->paths_).substr(at, path.size());
    });
    return copy;
}

void ArchiveModel::build_tree() {
    const auto entries = archive_->entries();
    nodes_.reserve(entries.size() + entries.size() / 8 + 1);
    nodes_.push_back({.folder = true});

    // By parent and name. Whole paths would have to be read again for each of their levels.
    struct Place {
        NodeId parent;
        std::wstring_view name;
        bool operator==(const Place&) const = default;
    };
    struct PlaceHash {
        std::size_t operator()(const Place& p) const noexcept {
            return std::hash<std::wstring_view>{}(p.name) ^ p.parent * std::size_t{0x9E3779B97F4A7C15};
        }
    };
    std::unordered_map<Place, NodeId, PlaceHash> folders;
    // Entries come sorted by path, so the folder of one entry is nearly always the folder of the one before
    // it.
    NodeId last_parent = kRoot;
    const auto folder_of = [&](std::wstring_view path) -> NodeId {
        const auto slash = path.rfind(L'/');
        if (slash == path.npos) return kRoot;
        const auto parent = path.substr(0, slash);
        if (nodes_[last_parent].path == parent) return last_parent;
        // Create the missing ones from the top down; an archive need not list its folders.
        NodeId at = kRoot;
        for (std::size_t from = 0; from <= parent.size();) {
            const auto end = std::min(parent.find(L'/', from), parent.size());
            const Place place{at, parent.substr(from, end - from)};
            auto [it, fresh] = folders.try_emplace(place, static_cast<NodeId>(nodes_.size()));
            if (fresh)
                nodes_.push_back({.path = parent.substr(0, end),
                                  .name_at = static_cast<std::uint32_t>(from),
                                  .parent = at,
                                  .folder = true});
            at = it->second;
            from = end + 1;
        }
        return last_parent = at;
    };

    for (std::uint32_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        const std::wstring_view path = e.path;
        if (path.empty()) continue;
        const NodeId parent = folder_of(path);
        const auto slash = path.rfind(L'/');
        const auto name_at = static_cast<std::uint32_t>(slash == path.npos ? 0 : slash + 1);
        if (e.kind == EntryKind::folder) {
            const Place place{parent, path.substr(name_at)};
            auto [it, fresh] = folders.try_emplace(place, static_cast<NodeId>(nodes_.size()));
            if (!fresh) {
                nodes_[it->second].entry = i, nodes_[it->second].modified = e.modified;
                continue;
            }
            nodes_.push_back({.path = path,
                              .name_at = name_at,
                              .entry = i,
                              .parent = parent,
                              .modified = e.modified,
                              .folder = true});
        } else {
            nodes_.push_back({.path = path,
                              .name_at = name_at,
                              .entry = i,
                              .parent = parent,
                              .size = e.size,
                              .packed = e.packed,
                              .modified = e.modified,
                              .kind = kind_of(path.substr(name_at))});
        }
    }

    // Children as ranges in one array: count, then place.
    for (std::size_t i = 1; i < nodes_.size(); ++i) ++nodes_[nodes_[i].parent].count;
    std::uint32_t at = 0;
    for (auto& n : nodes_) n.first = at, at += n.count, n.count = 0;
    child_ids_.resize(at);
    for (std::size_t i = 1; i < nodes_.size(); ++i) {
        auto& parent = nodes_[nodes_[i].parent];
        child_ids_[parent.first + parent.count++] = static_cast<NodeId>(i);
    }
}

void ArchiveModel::build_totals() {
    StripeBuilder stripes;
    for (const auto& n : nodes_) {
        if (n.folder) continue;
        kinds_[static_cast<std::size_t>(n.kind)] += n.size;
        stripes.add(n.kind, n.size);
    }
    stripes_ = stripes.finish();
    // A parent always comes before what is in it, so one pass from the back adds everything up.
    for (std::size_t i = nodes_.size(); i-- > 1;) {
        const auto& n = nodes_[i];
        auto& parent = nodes_[n.parent];
        parent.size += n.size, parent.packed += n.packed;
        parent.files += n.folder ? n.files : 1;
        if (parent.entry == kNoEntry) parent.modified = std::max(parent.modified, n.modified);
    }
}

void ArchiveModel::build_ranks() {
    struct Item {
        std::uint64_t key;
        NodeId id;
    };
    std::vector<Item> items(nodes_.size());
    for (std::size_t i = 0; i < nodes_.size(); ++i)
        items[i] = {name_key(nodes_[i].name()), static_cast<NodeId>(i)};
    sort_fast(items, [this](const Item& a, const Item& b) {
        if (a.key != b.key) return a.key < b.key;
        const int order = compare_names(nodes_[a.id].name(), nodes_[b.id].name());
        return order ? order < 0 : a.id < b.id;
    });
    rank_.resize(nodes_.size());
    for (std::size_t i = 0; i < items.size(); ++i) rank_[items[i].id] = static_cast<std::uint32_t>(i);
}

std::span<const NodeId> ArchiveModel::children(NodeId folder) const {
    const auto& n = nodes_[folder];
    return std::span(child_ids_).subspan(n.first, n.count);
}

NodeId ArchiveModel::find_folder(std::wstring_view path) const {
    NodeId at = kRoot;
    while (!path.empty()) {
        const auto slash = path.find(L'/');
        const auto part = path.substr(0, slash);
        const auto kids = children(at);
        const auto it = std::ranges::find_if(
            kids, [&](NodeId id) { return nodes_[id].folder && nodes_[id].name() == part; });
        if (it == kids.end()) break;
        at = *it;
        path = slash == path.npos ? std::wstring_view{} : path.substr(slash + 1);
    }
    return at;
}

void ArchiveModel::sort_nodes(std::vector<NodeId>& ids, Sort sort) const {
    struct Item {
        std::uint64_t key;  // folders first, then the column
        std::uint32_t rank;
        NodeId id;
    };
    std::vector<Item> items(ids.size());
    // Types compare as text: give each distinct type its place in the alphabet once.
    std::unordered_map<std::wstring_view, std::uint64_t> types;
    if (sort.column == Column::type) {
        const auto extension = [&](NodeId id) {
            const auto name = nodes_[id].name();
            const auto dot = name.rfind(L'.');
            return dot == name.npos ? std::wstring_view{} : name.substr(dot);
        };
        std::vector<std::pair<std::wstring, std::wstring_view>> names;
        for (const NodeId id : ids)
            if (!nodes_[id].folder && types.try_emplace(extension(id), 0).second)
                names.emplace_back(type_name(nodes_[id].name()), extension(id));
        std::ranges::sort(names,
                          [](const auto& a, const auto& b) { return compare_names(a.first, b.first) < 0; });
        std::uint64_t place = 0;
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (i && names[i].first != names[i - 1].first) ++place;
            types[names[i].second] = place;
        }
        for (std::size_t i = 0; i < ids.size(); ++i)
            items[i].key = nodes_[ids[i]].folder ? 0 : types[extension(ids[i])];
    }
    constexpr std::uint64_t kTop = std::uint64_t{1} << 63;
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto& n = nodes_[ids[i]];
        auto& item = items[i];
        item.id = ids[i], item.rank = rank_[ids[i]];
        switch (sort.column) {
            case Column::name:
                item.key = item.rank;
                break;
            case Column::size:
                item.key = n.size;
                break;
            case Column::packed:
                item.key = n.packed;
                break;
            case Column::saved:
                item.key = n.size && n.packed < n.size
                               ? static_cast<std::uint64_t>(
                                     (1 - static_cast<double>(n.packed) / static_cast<double>(n.size)) * 1e9)
                               : 0;
                break;
            case Column::modified:
                item.key = n.modified;
                break;
            case Column::type:
                break;
        }
        item.key &= kTop - 1;
        if (sort.descending) item.key = kTop - 1 - item.key;
        if (!n.folder) item.key |= kTop;  // folders stay on top whichever way the column runs
    }
    sort_fast(items,
              [](const Item& a, const Item& b) { return a.key != b.key ? a.key < b.key : a.rank < b.rank; });
    for (std::size_t i = 0; i < ids.size(); ++i) ids[i] = items[i].id;
}

std::vector<NodeId> ArchiveModel::list(NodeId folder, Sort sort, std::stop_token stop) const {
    const auto kids = children(folder);
    std::vector<NodeId> ids(kids.begin(), kids.end());
    if (stop.stop_requested()) return {};
    sort_nodes(ids, sort);
    return ids;
}

std::vector<NodeId> ArchiveModel::search(const Query& query, Sort sort, std::stop_token stop) const {
    // Split into chunks that several threads work through; the pieces join up in order.
    constexpr std::size_t kChunk = 32'768;
    std::vector<std::vector<NodeId>> found((nodes_.size() + kChunk - 1) / kChunk);
    const auto scan = [&](std::vector<NodeId>& out) {
        if (stop.stop_requested()) return;
        const auto from = static_cast<std::size_t>(&out - found.data()) * kChunk,
                   to = std::min(from + kChunk, nodes_.size());
        for (auto i = std::max<std::size_t>(from, 1); i < to; ++i)
            if (query.matches(nodes_[i].path, nodes_[i].name_at)) out.push_back(static_cast<NodeId>(i));
    };
    if (found.size() < 3) {
        std::ranges::for_each(found, scan);
    } else {
        std::for_each(std::execution::par, found.begin(), found.end(), scan);
    }
    if (stop.stop_requested()) return {};
    std::vector<NodeId> ids;
    for (const auto& part : found) ids.insert(ids.end(), part.begin(), part.end());
    sort_nodes(ids, sort);
    return ids;
}

std::vector<std::uint32_t> ArchiveModel::entries_of(std::span<const NodeId> nodes) const {
    std::vector<std::uint32_t> out;
    std::vector<NodeId> open(nodes.rbegin(), nodes.rend());
    while (!open.empty()) {
        const NodeId id = open.back();
        open.pop_back();
        if (nodes_[id].entry != kNoEntry) {
            out.push_back(nodes_[id].entry);
        } else {
            const auto kids = children(id);
            open.insert(open.end(), kids.rbegin(), kids.rend());
        }
    }
    return out;
}

// ---------------------------------------------------------------------------------------------
// Stripes
// ---------------------------------------------------------------------------------------------

void StripeBuilder::add(Kind kind, std::uint64_t bytes) {
    // Even an empty file is something; a folder full of them should not leave the roll blank.
    const double weight = static_cast<double>(bytes) + 1;
    if (!runs_.empty() && runs_.back().kind == kind) {
        runs_.back().bytes += weight;
        return;
    }
    runs_.push_back({kind, weight});
    if (runs_.size() >= 4096) squeeze();
}

// Joins neighbours in pairs, keeping the kind that weighs more. Loses detail far below what a roll can show.
void StripeBuilder::squeeze() {
    std::vector<Run> half;
    for (std::size_t i = 0; i < runs_.size(); i += 2) {
        Run run = runs_[i];
        if (i + 1 < runs_.size()) {
            if (runs_[i + 1].bytes > run.bytes) run.kind = runs_[i + 1].kind;
            run.bytes += runs_[i + 1].bytes;
        }
        if (!half.empty() && half.back().kind == run.kind) {
            half.back().bytes += run.bytes;
        } else {
            half.push_back(run);
        }
    }
    runs_ = std::move(half);
}

namespace {

Stripes reduce(std::vector<Stripe> runs, std::size_t most, float least) {
    while (runs.size() > 1) {
        const auto smallest = std::ranges::min_element(runs, {}, &Stripe::share);
        if (runs.size() <= most && smallest->share >= least) break;
        const auto i = static_cast<std::size_t>(smallest - runs.begin());
        const std::size_t into = i == 0                                   ? 1
                                 : i + 1 == runs.size()                   ? i - 1
                                 : runs[i - 1].share >= runs[i + 1].share ? i - 1
                                                                          : i + 1;
        runs[into].share += runs[i].share;
        runs.erase(runs.begin() + static_cast<std::ptrdiff_t>(i));
        for (std::size_t k = 1; k < runs.size();) {
            if (runs[k].kind == runs[k - 1].kind) {
                runs[k - 1].share += runs[k].share;
                runs.erase(runs.begin() + static_cast<std::ptrdiff_t>(k));
            } else {
                ++k;
            }
        }
    }
    return runs;
}

}  // namespace

Stripes StripeBuilder::finish(std::size_t most) const {
    double sum = 0;
    std::array<double, kKinds> truth{};
    for (const auto& r : runs_) sum += r.bytes, truth[static_cast<std::size_t>(r.kind)] += r.bytes;
    if (sum <= 0) return {};
    Stripes out;
    for (const auto& r : runs_) out.push_back({r.kind, static_cast<float>(r.bytes / sum)});
    out = reduce(std::move(out), most, 0.025f);
    // Joining runs shifted a little from one kind to another; stretch each kind back to its true share.
    std::array<double, kKinds> now{};
    for (const auto& s : out) now[static_cast<std::size_t>(s.kind)] += static_cast<double>(s.share);
    double total = 0;
    for (auto& s : out) {
        const auto k = static_cast<std::size_t>(s.kind);
        s.share = static_cast<float>(static_cast<double>(s.share) * (truth[k] / sum) / now[k]);
        total += static_cast<double>(s.share);
    }
    for (auto& s : out) s.share = static_cast<float>(static_cast<double>(s.share) / total);
    return out;
}

Stripes simplify(const Stripes& stripes, std::size_t most) {
    return reduce(stripes, most, 0.05f);
}

}  // namespace furl::app
