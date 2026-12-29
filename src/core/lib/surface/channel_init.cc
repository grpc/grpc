//
//
// Copyright 2016 gRPC authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
//

#include "src/core/lib/surface/channel_init.h"

#include <grpc/support/port_platform.h>
#include <string.h>

#include <algorithm>
#include <map>
#include <numeric>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

#include "src/core/channelz/channelz.h"
#include "src/core/channelz/property_list.h"
#include "src/core/lib/debug/trace.h"
#include "src/core/lib/experiments/experiments.h"
#include "src/core/lib/surface/channel_stack_type.h"
#include "src/core/util/crash.h"
#include "src/core/util/grpc_check.h"
#include "src/core/util/sync.h"
#include "src/core/util/unique_type_name.h"
#include "absl/container/flat_hash_map.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"

namespace grpc_core {

UniqueTypeName (*NameFromChannelFilter)(const grpc_channel_filter*);

namespace {

struct CompareFusedChannelFiltersByName {
  bool operator()(ChannelInit::FilterRegistration* a,
                  ChannelInit::FilterRegistration* b) const {
    // Sort by descending order based on number of filters contained in the
    // FusedFilter.
    int num_filters_a =
        std::count(a->name().name().begin(), a->name().name().end(), '+') + 1;
    int num_filters_b =
        std::count(b->name().name().begin(), b->name().name().end(), '+') + 1;
    if (num_filters_a == num_filters_b) {
      return a->name().name() > b->name().name();
    }
    return num_filters_a > num_filters_b;
  }
};

struct Node {
  const grpc_channel_filter* filter;
  int next;
};

}  // namespace

ChannelInit::FilterRegistration& ChannelInit::FilterRegistration::After(
    std::initializer_list<UniqueTypeName> filters) {
  for (auto filter : filters) {
    after_.push_back(filter);
  }
  return *this;
}

ChannelInit::FilterRegistration& ChannelInit::FilterRegistration::Before(
    std::initializer_list<UniqueTypeName> filters) {
  for (auto filter : filters) {
    before_.push_back(filter);
  }
  return *this;
}

ChannelInit::FilterRegistration& ChannelInit::FilterRegistration::If(
    InclusionPredicate predicate) {
  predicates_.emplace_back(std::move(predicate));
  return *this;
}

ChannelInit::FilterRegistration& ChannelInit::FilterRegistration::IfNot(
    InclusionPredicate predicate) {
  predicates_.emplace_back(
      [predicate = std::move(predicate)](const ChannelArgs& args) {
        return !predicate(args);
      });
  return *this;
}

ChannelInit::FilterRegistration&
ChannelInit::FilterRegistration::IfHasChannelArg(absl::string_view arg) {
  return If([arg](const ChannelArgs& args) { return args.Contains(arg); });
}

ChannelInit::FilterRegistration& ChannelInit::FilterRegistration::IfChannelArg(
    absl::string_view arg, bool default_value) {
  return If([arg, default_value](const ChannelArgs& args) {
    return args.GetBool(arg).value_or(default_value);
  });
}

ChannelInit::FilterRegistration&
ChannelInit::FilterRegistration::ExcludeFromMinimalStack() {
  return If([](const ChannelArgs& args) { return !args.WantMinimalStack(); });
}
ChannelInit::Builder::Builder()
    : fix_v3_filter_stack_server_side_ordering_(
          IsFixV3FilterStackServerSideOrderingEnabled()) {}
ChannelInit::Builder::Builder(bool fix_v3_filter_stack_server_side_ordering)
    : fix_v3_filter_stack_server_side_ordering_(
          fix_v3_filter_stack_server_side_ordering) {}

ChannelInit::FilterRegistration& ChannelInit::Builder::RegisterFilter(
    grpc_channel_stack_type type, UniqueTypeName name,
    const grpc_channel_filter* filter, FilterAdder filter_adder,
    SourceLocation registration_source) {
  filters_[type].emplace_back(std::make_unique<FilterRegistration>(
      name, filter, filter_adder, registration_source));
  return *filters_[type].back();
}

void ChannelInit::Builder::RegisterFusedFilter(
    grpc_channel_stack_type type, UniqueTypeName name,
    const grpc_channel_filter* filter, FilterAdder filter_adder,
    SourceLocation registration_source) {
  fused_filters_[type].emplace_back(std::make_unique<FilterRegistration>(
      name, filter, filter_adder, registration_source));
}

class ChannelInit::DependencyTracker {
 public:
  explicit DependencyTracker(bool reverse_ordering_)
      : ready_dependencies_(ReadyDependency::Comparator{reverse_ordering_}),
        reverse_ordering_(reverse_ordering_) {}

  // Declare that a filter exists.
  void Declare(FilterRegistration* registration) {
    nodes_.emplace(registration->name_, registration);
  }
  // Insert an edge from a to b
  // Both nodes must be declared.

  void InsertEdge(UniqueTypeName a, UniqueTypeName b) {
    if (!reverse_ordering_) {
      InsertEdgeImpl(a, b);
    } else {
      InsertEdgeImpl(b, a);
    }
  }

  // Finish the dependency graph and begin iteration.
  void FinishDependencyMap() {
    for (auto& p : nodes_) {
      if (p.second.waiting_dependencies == 0) {
        ready_dependencies_.emplace(&p.second);
      }
    }
  }

  FilterRegistration* Next() {
    if (ready_dependencies_.empty()) {
      GRPC_CHECK_EQ(nodes_taken_, nodes_.size())
          << "Unresolvable graph of channel filters :\n " << GraphString();
      return nullptr;
    }
    auto next = ready_dependencies_.top();
    ready_dependencies_.pop();
    if (!ready_dependencies_.empty() &&
        next.node->ordering() != Ordering::kDefault) {
      // Constraint: if we use ordering other than default, then we must have an
      // unambiguous pick. If there is ambiguity, we must fix it by adding
      // explicit ordering constraints.
      GRPC_CHECK_NE(next.node->ordering(),
                    ready_dependencies_.top().node->ordering())
          << "Ambiguous ordering between " << next.node->name() << " and "
          << ready_dependencies_.top().node->name();
    }
    for (Node* dependent : next.node->dependents) {
      GRPC_CHECK_GT(dependent->waiting_dependencies, 0u);
      --dependent->waiting_dependencies;
      if (dependent->waiting_dependencies == 0) {
        ready_dependencies_.emplace(dependent);
      }
    }
    ++nodes_taken_;
    return next.node->registration;
  }

  // Debug helper to dump the graph
  std::string GraphString() const {
    std::string result;
    for (const auto& p : nodes_) {
      absl::StrAppend(&result, p.first, " ->");
      for (const auto& d : p.second.all_dependencies) {
        absl::StrAppend(&result, " ", d);
      }
      absl::StrAppend(&result, "\n");
    }
    return result;
  }

  absl::Span<const UniqueTypeName> DependenciesFor(UniqueTypeName name) const {
    auto it = nodes_.find(name);
    GRPC_CHECK(it != nodes_.end()) << "Filter " << name.name() << " not found";
    return it->second.all_dependencies;
  }

 private:
  struct Node {
    explicit Node(FilterRegistration* registration)
        : registration(registration) {}
    // Nodes that depend on this node
    std::vector<Node*> dependents;
    // Nodes that this node depends on - for debugging purposes only
    std::vector<UniqueTypeName> all_dependencies;
    // The registration for this node
    FilterRegistration* registration;
    // Number of nodes this node is waiting on
    size_t waiting_dependencies = 0;

    Ordering ordering() const { return registration->ordering_; }
    absl::string_view name() const { return registration->name_.name(); }
  };

  struct ReadyDependency {
    explicit ReadyDependency(Node* node) : node(node) {}
    Node* node;

    struct Comparator {
      // Sort first on ordering, and then lexically on name.
      // The lexical sort means that the ordering is stable between builds
      // (UniqueTypeName ordering is not stable between builds).
      bool operator()(const ReadyDependency& a,
                      const ReadyDependency& b) const {
        if (!reverse_ordering) {
          return a.node->ordering() > b.node->ordering() ||
                 (a.node->ordering() == b.node->ordering() &&
                  a.node->name() > b.node->name());
        } else {
          return a.node->ordering() < b.node->ordering() ||
                 (a.node->ordering() == b.node->ordering() &&
                  // Still uses GT here to preserve lexicographical order.
                  a.node->name() > b.node->name());
        }
      };
      bool reverse_ordering = false;
    };
  };

  void InsertEdgeImpl(UniqueTypeName a, UniqueTypeName b) {
    auto it_a = nodes_.find(a);
    auto it_b = nodes_.find(b);
    if (it_a == nodes_.end()) {
      GRPC_TRACE_LOG(channel_stack, INFO)
          << "gRPC Filter " << a.name()
          << " was not declared before adding an edge to " << b.name();
      return;
    }
    if (it_b == nodes_.end()) {
      GRPC_TRACE_LOG(channel_stack, INFO)
          << "gRPC Filter " << b.name()
          << " was not declared before adding an edge from " << a.name();
      return;
    }
    auto& node_a = it_a->second;
    auto& node_b = it_b->second;
    node_a.dependents.push_back(&node_b);
    node_b.all_dependencies.push_back(a);
    ++node_b.waiting_dependencies;
  }

  absl::flat_hash_map<UniqueTypeName, Node> nodes_;
  std::priority_queue<ReadyDependency, std::vector<ReadyDependency>,
                      ReadyDependency::Comparator>
      ready_dependencies_;
  size_t nodes_taken_ = 0;

  // Whether to reverse the ordering for server side filters.
  bool reverse_ordering_ = false;
};

template <bool is_terminal>
std::vector<ChannelInit::FilterNode> ChannelInit::SelectFiltersByPredicate(
    const std::vector<Filter>& filters,
    const std::vector<size_t>& filter_indices, ChannelStackBuilder* builder) {
  std::vector<FilterNode> filter_list;
  GRPC_CHECK(filter_indices.empty() || filter_indices.size() == filters.size());

  // Create an in-place linked list of individual filters
  int node_idx = 0;
  for (size_t i = 0; i < filters.size(); ++i) {
    const Filter& filter =
        filter_indices.empty() ? filters[i] : filters[filter_indices[i]];
    if (!is_terminal && SkipV2(filter.version)) continue;
    if (!filter.CheckPredicates(builder->channel_args())) continue;
    filter_list.push_back(FilterNode{&filter, ++node_idx});
  }
  if (!filter_list.empty()) {
    filter_list.back().next = -1;
  }
  return filter_list;
}

void ChannelInit::MergeFusedFilters(ChannelStackBuilder* builder,
                                    const std::vector<Filter>& fused_filters) {
  int i = 0;
  int j = 0;
  auto& stack = *builder->mutable_stack();
  std::vector<Node> filter_list;
  for (const auto& [filter, _] : stack) {
    filter_list.push_back({filter, ++i});
  }
  filter_list.back().next = -1;
  // Iterate through fused filters (by size) and check if a given fused filter
  // can replace one of the existing sequence of filters.
  for (auto& curr_fused_filter : fused_filters) {
    i = 0;
    while (i != -1 && filter_list[i].next != -1) {
      std::string fused_prefix(
          NameFromChannelFilter(filter_list[i].filter).name());
      j = filter_list[i].next;
      do {
        absl::StrAppend(&fused_prefix, "+",
                        NameFromChannelFilter(filter_list[j].filter).name());
        if (fused_prefix == curr_fused_filter.name.name()) {
          filter_list[i].filter = curr_fused_filter.filter;
          filter_list[i].next = filter_list[j].next;
        }
        j = filter_list[j].next;
      } while (j != -1);
      i = filter_list[i].next;
    }
  }
  // Replace the stack with the new filter list.
  stack.clear();
  i = 0;
  while (i != -1 && !filter_list.empty()) {
    builder->AppendFilter(filter_list[i].filter);
    i = filter_list[i].next;
  };
}

void ChannelInit::AppendFiltersToBuilder(
    const std::vector<FilterNode>& filter_list, ChannelStackBuilder* builder) {
  int i = 0;
  while (i != -1 && !filter_list.empty()) {
    builder->AppendFilter(filter_list[i].curr->filter);
    i = filter_list[i].next;
  };
}

void ChannelInit::BuildDependencyTracker(
    const std::vector<std::unique_ptr<ChannelInit::FilterRegistration>>&
        filter_registrations,
    DependencyTracker& dependencies) {
  for (const auto& registration : filter_registrations) {
    if (!registration->terminal_) {
      dependencies.Declare(registration.get());
    }
  }
  for (const auto& registration : filter_registrations) {
    if (registration->terminal_) continue;
    for (UniqueTypeName after : registration->after_) {
      dependencies.InsertEdge(after, registration->name_);
    }
    for (UniqueTypeName before : registration->before_) {
      dependencies.InsertEdge(registration->name_, before);
    }
    if (registration->before_all_) {
      for (const auto& other : filter_registrations) {
        if (other.get() == registration.get()) continue;
        if (other->terminal_) continue;
        dependencies.InsertEdge(registration->name_, other->name_);
      }
    }
  }
  dependencies.FinishDependencyMap();
}

void ChannelInit::SortFilterRegistrationsByDependencies(
    StackConfig& stack_config,
    const std::vector<std::unique_ptr<ChannelInit::FilterRegistration>>&
        filter_registrations,
    grpc_channel_stack_type type,
    bool fix_v3_filter_stack_server_side_ordering) {
  // Phase 1: Build a map from filter to the set of filters that must be
  // initialized before it.
  // We order this map (and the set of dependent filters) by filter name to
  // ensure algorithm ordering stability is deterministic for a given build.
  // We should not require this, but at the time of writing it's expected that
  // this will help overall stability.
  std::vector<Filter> terminal_filters;
  for (const auto& registration : filter_registrations) {
    if (registration->terminal_) {
      GRPC_CHECK(registration->after_.empty());
      GRPC_CHECK(registration->before_.empty());
      GRPC_CHECK(!registration->before_all_);
      GRPC_CHECK_EQ(registration->ordering_, Ordering::kDefault);
      terminal_filters.emplace_back(
          registration->name_, registration->filter_, nullptr,
          std::move(registration->predicates_), registration->version_,
          registration->ordering_, registration->registration_source_);
    }
  }

  DependencyTracker dependencies{/*reverse_ordering=*/false};
  BuildDependencyTracker(filter_registrations, dependencies);

  std::vector<Filter> filters;
  absl::flat_hash_map<const FilterRegistration*, size_t> idx_map;
  while (auto* registration = dependencies.Next()) {
    idx_map[registration] = filters.size();
    filters.emplace_back(
        registration->name_, registration->filter_, registration->filter_adder_,
        std::move(registration->predicates_), registration->version_,
        registration->ordering_, registration->registration_source_);
  }

  channelz::PropertyTable filter_ordering;

  auto populate_channelz_properties =
      [type](absl::string_view label, channelz::PropertyTable& table,
             const DependencyTracker& dependencies,
             const std::vector<Filter>& filters,
             absl::Span<const size_t> filter_indices = {}) {
        GRPC_TRACE_LOG(channel_stack, INFO)
            << "Channelz " << label << " "
            << grpc_channel_stack_type_string(type) << ":";
        for (size_t i = 0; i < filters.size(); ++i) {
          const auto& filter =
              filters[filter_indices.empty() ? i : filter_indices[i]];
          auto after = dependencies.DependenciesFor(filter.name);
          std::string ordering_str;
          if (!after.empty()) {
            ordering_str = absl::StrCat("after ", absl::StrJoin(after, ", "));
          }
          absl::StrAppend(&ordering_str, " [", filter.ordering, "/",
                          filter.version, "]");
          GRPC_TRACE_LOG(channel_stack, INFO)
              << "  " << filter.name << " " << ordering_str;
          table.AppendRow(channelz::PropertyList()
                              .Set("name", filter.name.name())
                              .Set("ordering", ordering_str));
        }
      };

  populate_channelz_properties("channel_stack_filters", filter_ordering,
                               dependencies, filters);

  const bool need_v1_compat_order = !grpc_channel_stack_type_is_client(type) &&
                                    fix_v3_filter_stack_server_side_ordering;
  if (need_v1_compat_order) {
    // Rerun the same topological sort algorithm but invert the ordering.
    // Adds an override "v1_filter_indices" on top for backward compatibility.

    std::vector<size_t> v1_filter_indices;
    channelz::PropertyTable v1_filter_ordering;
    DependencyTracker v1_dependencies{/*reverse_ordering=*/true};
    BuildDependencyTracker(filter_registrations, v1_dependencies);
    while (auto* registration = v1_dependencies.Next()) {
      v1_filter_indices.push_back(idx_map.at(registration));
    }
    if (GRPC_TRACE_FLAG_ENABLED(channel_stack)) {
      PrintChannelStackTrace("V1 COMPAT ", type, filter_registrations,
                             v1_dependencies, filters, v1_filter_indices,
                             terminal_filters);
    }
    populate_channelz_properties("v1_channel_stack_filters", v1_filter_ordering,
                                 v1_dependencies, filters, v1_filter_indices);
    stack_config.v1_filter_indices = std::move(v1_filter_indices);
    stack_config.v1_filter_ordering = std::move(v1_filter_ordering);
  }

  // Log out the graph we built if that's been requested.
  if (GRPC_TRACE_FLAG_ENABLED(channel_stack)) {
    std::vector<size_t> default_indices(filters.size());
    std::iota(default_indices.begin(), default_indices.end(), 0);
    PrintChannelStackTrace("", type, filter_registrations, dependencies,
                           filters, default_indices, terminal_filters);
  }
  stack_config.filters = std::move(filters);
  stack_config.terminators = std::move(terminal_filters);
  stack_config.filter_ordering = std::move(filter_ordering);
}

std::vector<ChannelInit::Filter> ChannelInit::SortFusedFilterRegistrations(
    const std::vector<std::unique_ptr<FilterRegistration>>&
        filter_registrations) {
  std::vector<FilterRegistration*> fused_filter_registrations;
  std::vector<Filter> filters;
  for (const auto& registration : filter_registrations) {
    GRPC_CHECK(!registration->terminal_);
    fused_filter_registrations.push_back(registration.get());
  }
  std::sort(fused_filter_registrations.begin(),
            fused_filter_registrations.end(),
            CompareFusedChannelFiltersByName());

  for (auto registration : fused_filter_registrations) {
    filters.emplace_back(
        registration->name_, registration->filter_, registration->filter_adder_,
        std::move(registration->predicates_), registration->version_,
        registration->ordering_, registration->registration_source_);
  }
  return filters;
}

ChannelInit::StackConfig ChannelInit::BuildStackConfig(
    const std::vector<std::unique_ptr<ChannelInit::FilterRegistration>>&
        filter_registrations,
    const std::vector<std::unique_ptr<ChannelInit::FilterRegistration>>&
        fused_filter_registrations,
    PostProcessor* post_processors, grpc_channel_stack_type type,
    bool fix_v3_filter_stack_server_side_ordering) {
  // Collect post processors that need to be applied.
  // We've already ensured the one-per-slot constraint, so now we can just
  // collect everything up into a vector and run it in order.
  std::vector<PostProcessor> post_processor_functions;
  for (int i = 0; i < static_cast<int>(PostProcessorSlot::kCount); i++) {
    if (post_processors[i] == nullptr) continue;
    post_processor_functions.emplace_back(std::move(post_processors[i]));
  }

  StackConfig stack_config;
  SortFilterRegistrationsByDependencies(
      stack_config, filter_registrations, type,
      fix_v3_filter_stack_server_side_ordering);

  std::vector<Filter> fused_filters =
      SortFusedFilterRegistrations(fused_filter_registrations);

  // Check if there are no terminal filters: this would be an error.
  // GRPC_CLIENT_DYNAMIC stacks don't use this mechanism, so we don't check
  // that condition here. Right now we only log: many tests end up with a
  // core configuration that is invalid.
  // TODO(ctiller): evaluate if we can turn this into a crash one day.
  // Right now it forces too many tests to know about channel
  // initialization, either by supplying a valid configuration or by
  // including an opt-out flag.
  if (stack_config.terminators.empty() && type != GRPC_CLIENT_DYNAMIC) {
    VLOG(2) << "No terminal filters registered for channel stack type "
            << grpc_channel_stack_type_string(type)
            << "; this is common for unit tests messing with "
               "CoreConfiguration, but will result in a "
               "ChannelInit::CreateStack that never completes successfully.";
  }
  stack_config.fused_filters = std::move(fused_filters);
  stack_config.post_processors = std::move(post_processor_functions);

  return stack_config;
};

void ChannelInit::PrintChannelStackTrace(
    absl::string_view label, grpc_channel_stack_type type,
    const std::vector<std::unique_ptr<ChannelInit::FilterRegistration>>&
        registrations,
    const DependencyTracker& dependencies, const std::vector<Filter>& filters,
    const std::vector<size_t>& filter_indices,
    const std::vector<Filter>& terminal_filters) {
  // It can happen that multiple threads attempt to construct a core config at
  // once.
  // This is benign - the first one wins and others are discarded.
  // However, it messes up our logging and makes it harder to reason about the
  // graph, so we add some protection here.
  static Mutex* const m = new Mutex();
  MutexLock lock(*m);
  // List the channel stack type (since we'll be repeatedly printing graphs in
  // this loop).

  LOG(INFO) << "ORDERED " << label << "CHANNEL STACK "
            << grpc_channel_stack_type_string(type) << ":";
  // First build up a map of filter -> file:line: strings, because it helps
  // the readability of this log to get later fields aligned vertically.
  absl::flat_hash_map<UniqueTypeName, std::string> loc_strs;
  size_t max_loc_str_len = 0;
  size_t max_filter_name_len = 0;
  auto add_loc_str = [&max_loc_str_len, &loc_strs, &registrations,
                      &max_filter_name_len](UniqueTypeName name) {
    max_filter_name_len = std::max(name.name().length(), max_filter_name_len);
    for (const auto& registration : registrations) {
      if (registration->name_ == name) {
        auto source = registration->registration_source_;
        absl::string_view file = source.file();
        auto slash_pos = file.rfind('/');
        if (slash_pos != file.npos) {
          file = file.substr(slash_pos + 1);
        }
        auto loc_str = absl::StrCat(file, ":", source.line(), ":");
        max_loc_str_len = std::max(max_loc_str_len, loc_str.length());
        loc_strs.emplace(name, std::move(loc_str));
        break;
      }
    }
  };
  for (const auto& filter : filters) {
    add_loc_str(filter.name);
  }
  for (const auto& terminal : terminal_filters) {
    add_loc_str(terminal.name);
  }
  for (auto& loc_str : loc_strs) {
    loc_str.second = absl::StrCat(
        loc_str.second,
        std::string(max_loc_str_len + 2 - loc_str.second.length(), ' '));
  }
  // For each regular filter, print the location registered, the name of the
  // filter, and if it needed to occur after some other filters list those
  // filters too.
  // Note that we use the processed after list here - earlier we turned Before
  // registrations into After registrations and we used those converted
  // registrations to build the final ordering.
  // If you're trying to track down why 'A' is listed as after 'B', look at
  // the following:
  //  - If A is registered with .After({B}), then A will be 'after' B here.
  //  - If B is registered with .Before({A}), then A will be 'after' B here.
  //  - If B is registered as BeforeAll, then A will be 'after' B here.
  for (size_t idx : filter_indices) {
    const auto& filter = filters[idx];
    auto after = dependencies.DependenciesFor(filter.name);
    std::string after_str;
    if (!after.empty()) {
      after_str = absl::StrCat(
          std::string(max_filter_name_len + 1 - filter.name.name().length(),
                      ' '),
          "after ", absl::StrJoin(after, ", "));
    } else {
      after_str =
          std::string(max_filter_name_len - filter.name.name().length(), ' ');
    }
    LOG(INFO) << "  " << loc_strs[filter.name] << filter.name << after_str
              << " [" << filter.ordering << "/" << filter.version << "]";
  }
  // Finally list out the terminal filters and where they were registered
  // from.
  for (const auto& terminal : terminal_filters) {
    const auto filter_str = absl::StrCat(
        "  ", loc_strs[terminal.name], terminal.name,
        std::string(max_filter_name_len + 1 - terminal.name.name().length(),
                    ' '),
        "[terminal]");
    LOG(INFO) << filter_str;
  }
}

ChannelInit ChannelInit::Builder::Build() {
  ChannelInit result;
  result.fix_v3_filter_stack_server_side_ordering_ =
      fix_v3_filter_stack_server_side_ordering_;
  for (int i = 0; i < GRPC_NUM_CHANNEL_STACK_TYPES; i++) {
    result.stack_configs_[i] =
        BuildStackConfig(filters_[i], fused_filters_[i], post_processors_[i],
                         static_cast<grpc_channel_stack_type>(i),
                         fix_v3_filter_stack_server_side_ordering_);
  }
  return result;
}

bool ChannelInit::Filter::CheckPredicates(const ChannelArgs& args) const {
  for (const auto& predicate : predicates) {
    if (!predicate(args)) return false;
  }
  return true;
}

bool ChannelInit::CreateStack(ChannelStackBuilder* builder) const {
  const auto& stack_config = stack_configs_[builder->channel_stack_type()];
  auto filter_list = SelectFiltersByPredicate<false>(
      stack_config.filters, stack_config.v1_filter_indices, builder);
  auto terminal_filter_list =
      SelectFiltersByPredicate<true>(stack_config.terminators, {}, builder);

  if (terminal_filter_list.size() != 1) {
    int filter_count = terminal_filter_list.size();
    std::string error = absl::StrCat(
        filter_count, " terminating filters found creating a channel of type ",
        grpc_channel_stack_type_string(builder->channel_stack_type()),
        " with arguments ", builder->channel_args().ToString(),
        " (we insist upon one and only one terminating "
        "filter)\n");
    if (terminal_filter_list.empty()) {
      absl::StrAppend(&error, "  No terminal filters were registered");
    } else {
      for (const auto& terminator : terminal_filter_list) {
        absl::StrAppend(
            &error, "  ", terminator.curr->name, " registered @ ",
            terminator.curr->registration_source.file(), ":",
            terminator.curr->registration_source.line(), ": enabled = ",
            terminator.curr->CheckPredicates(builder->channel_args()) ? "true"
                                                                      : "false",
            "\n");
      }
    }
    LOG(ERROR) << error;
    return false;
  }

  AppendFiltersToBuilder(filter_list, builder);
  AppendFiltersToBuilder(terminal_filter_list, builder);

  for (const auto& post_processor : stack_config.post_processors) {
    post_processor(*builder);
  }

  // Only perform the merge with fused filters operation after running
  // through all the post processors. This ensures that modifications made by
  // post processors are taken into account before finding fusions to match.
  MergeFusedFilters(builder, stack_config.fused_filters);
  return true;
}

void ChannelInit::AddToInterceptionChainBuilder(
    grpc_channel_stack_type type, InterceptionChainBuilder& builder) const {
  const auto& stack_config = stack_configs_[type];
  GRPC_TRACE_LOG(channel_stack, INFO)
      << "AddToInterceptionChainBuilder "
      << grpc_channel_stack_type_string(type) << ":";
  // Based on predicates build a list of filters to include in this segment.
  for (const auto& filter : stack_config.filters) {
    if (SkipV3(filter.version)) continue;
    if (!filter.CheckPredicates(builder.channel_args())) continue;
    if (filter.filter_adder == nullptr) {
      builder.Fail(absl::InvalidArgumentError(
          absl::StrCat("Filter ", filter.name, " has no v3-callstack vtable")));
      return;
    }
    GRPC_TRACE_LOG(channel_stack, INFO) << "  Adding filter: " << filter.name;
    filter.filter_adder(builder);
  }
}

void ChannelInit::AddData(channelz::DataSink sink,
                          grpc_channel_stack_type type) const {
  const auto& stack_config = stack_configs_[type];

  sink.AddData(
      "channel_stack_filters",
      channelz::PropertyList().Set("elements", stack_config.filter_ordering));
  if (stack_config.v1_filter_ordering.has_value()) {
    sink.AddData("v1_channel_stack_filters",
                 channelz::PropertyList().Set(
                     "elements", *stack_config.v1_filter_ordering));
  }

  sink.AddData("fused_filters",
               channelz::PropertyList().Set("elements", [&stack_config]() {
                 channelz::PropertyTable elements;
                 for (const auto& filter : stack_config.fused_filters) {
                   elements.AppendRow(channelz::PropertyList().Set(
                       "name", filter.name.name()));
                 }
                 return elements;
               }()));
}

}  // namespace grpc_core
