/*!
 * Copyright (c) 2026 by Contributors
 * \file byte_compilation_plan.cc
 * \brief Preserve native compiler observations across an arbitrary byte bijection.
 */
#include "byte_compilation_plan.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_set>

#include "earley_parser.h"
#include "grammar_builder.h"
#include "p3d_suffix_array_domain.h"
#include "support/json_parse.h"

namespace xgrammar {

// Reuse the actual native interval implementation, including its empty ranges and ordering.
int GetPossibleTokenIntervals(
    const std::vector<std::pair<int32_t, std::string>>& vocab,
    const std::bitset<256>& first_chars,
    std::vector<std::pair<int32_t, int32_t>>& intervals
);

namespace {
constexpr int64_t kMaxPlanBytes = 64 * 1024 * 1024;
constexpr int64_t kMaxObserverNodes = 10000000;

void Require(bool condition, const char* message) {
  if (!condition) throw std::invalid_argument(std::string("mixed byte plan: ") + message);
}

uint64_t StateKey(int64_t rule, int64_t state) {
  return (static_cast<uint64_t>(rule) << 32) | static_cast<uint32_t>(state);
}

std::set<std::pair<int32_t, int32_t>> ScanableStates(const Grammar& grammar) {
  std::set<std::pair<int32_t, int32_t>> states;
  for (int32_t rule = 0; rule < grammar->NumRules(); ++rule) {
    const auto& fsm = grammar->per_rule_fsms[rule]->GetFsm();
    std::unordered_set<int> reachable;
    fsm.GetReachableStates(&reachable);
    for (int state : reachable) {
      if (fsm.IsScanableState(state)) states.emplace(rule, state);
    }
  }
  return states;
}

bool IsTailContinuation(const CompactFSMWithStartEnd& fsm, int32_t continuation) {
  std::vector<int32_t> pending{continuation};
  std::unordered_set<int32_t> visited;
  bool reaches_end = false;
  while (!pending.empty()) {
    int32_t state = pending.back();
    pending.pop_back();
    if (!visited.insert(state).second) continue;
    reaches_end |= fsm.IsEndState(state);
    for (const auto& edge : fsm.GetFsm().GetEdges(state)) {
      if (!edge.IsEpsilon()) return false;
      pending.push_back(edge.target);
    }
  }
  return reaches_end;
}

std::vector<ByteRuleCallPlan> BuildRuleCalls(const Grammar& grammar) {
  std::vector<ByteRuleCallPlan> result;
  std::vector<std::vector<int32_t>> dependencies(grammar->NumRules());
  std::unordered_set<int32_t> nullable(
      grammar->allow_empty_rule_ids.begin(), grammar->allow_empty_rule_ids.end()
  );
  for (int32_t caller = 0; caller < grammar->NumRules(); ++caller) {
    const auto& fsm_info = grammar->per_rule_fsms[caller]->GetFsm();
    const auto& fsm = fsm_info.GetFsm();
    std::unordered_set<int32_t> reachable;
    fsm_info.GetReachableStates(&reachable);
    for (int32_t source = 0; source < fsm.NumStates(); ++source) {
      if (!reachable.count(source)) continue;
      const auto edges = fsm.GetEdges(source);
      for (int32_t edge_index = 0; edge_index < edges.size(); ++edge_index) {
        const auto& edge = edges[edge_index];
        if (!edge.IsRuleRef() && !edge.IsRepeatRef()) continue;
        ByteRuleCallPlan call;
        call.caller_rule_id = caller;
        call.source_state_id = source;
        call.edge_kind = edge.min;
        call.edge_target_state_id = edge.target;
        call.return_state_id = edge.IsRepeatRef() ? source : edge.target;
        call.continuation_is_tail = IsTailContinuation(fsm_info, edge.target);
        int32_t callee;
        if (edge.IsRuleRef()) {
          callee = edge.GetRefRuleId();
        } else {
          auto repeat = fsm.GetRepeatEdgeInfo(edge.GetAuxIndex());
          callee = repeat.RuleId();
          call.repeat_lower = repeat.Lower();
          call.repeat_upper = repeat.Upper();
        }
        call.callee_rule_id = callee;
        call.nullable_callee = nullable.count(callee) != 0;
        dependencies[caller].push_back(callee);
        result.push_back(call);
      }
    }
  }

  // Tarjan SCC makes recursive direct/mutual calls explicit without a costly
  // reachability search per edge. A self-edge is a cycle by construction.
  std::vector<int32_t> index(grammar->NumRules(), -1), low = index, component = index;
  std::vector<bool> on_stack(grammar->NumRules(), false);
  std::vector<int32_t> stack;
  int32_t next_index = 0, next_component = 0;
  std::function<void(int32_t)> connect = [&](int32_t rule) {
    index[rule] = low[rule] = next_index++;
    stack.push_back(rule);
    on_stack[rule] = true;
    for (int32_t callee : dependencies[rule]) {
      if (index[callee] == -1) {
        connect(callee);
        low[rule] = std::min(low[rule], low[callee]);
      } else if (on_stack[callee]) {
        low[rule] = std::min(low[rule], index[callee]);
      }
    }
    if (low[rule] != index[rule]) return;
    while (true) {
      int32_t member = stack.back();
      stack.pop_back();
      on_stack[member] = false;
      component[member] = next_component;
      if (member == rule) break;
    }
    ++next_component;
  };
  for (int32_t rule = 0; rule < grammar->NumRules(); ++rule) {
    if (index[rule] == -1) connect(rule);
  }
  for (auto& call : result) {
    call.recursive = component[call.caller_rule_id] == component[call.callee_rule_id];
  }
  return result;
}

bool RequiresStackContract(const std::vector<ByteRuleCallPlan>& calls) {
  return std::any_of(calls.begin(), calls.end(), [](const ByteRuleCallPlan& call) {
    return call.recursive && !call.continuation_is_tail;
  });
}

void ValidateRecursiveRuleScope(
    const std::vector<ByteRuleCallPlan>& calls, bool experimental_unproven
) {
  for (const auto& call : calls) {
    Require(
        experimental_unproven || !call.recursive || call.edge_kind == -2,
        "recursive RepeatRef remains outside the strict CFG proof"
    );
  }
}

std::vector<ByteStackObserver> BuildStackObservers(const Grammar& grammar) {
  std::vector<ByteStackObserver> result;
  int64_t observed = 0;
  for (const auto& [rule, state] : ScanableStates(grammar)) {
    ParserState initial(
        rule, grammar->GetRule(rule).body_expr_id, state, ParserState::kNoPrevInputPos, 0
    );
    EarleyParser parser(grammar, initial);
    ByteStackObserver observer;
    observer.rule_id = rule;
    observer.state_id = state;
    observer.initial_completed = parser.IsCompleted();
    observer.scanable_states = parser.GetLatestScanableStates();
    for (const auto& [callee, parent] : parser.GetLatestCompletableStates()) {
      observer.parent_links.push_back({callee, parent});
    }
    observed += observer.scanable_states.size() + observer.parent_links.size();
    Require(observed <= kMaxObserverNodes, "initial stack observer limit exceeded");
    result.push_back(std::move(observer));
  }
  return result;
}

bool SameParserState(const ParserState& left, const ParserState& right) {
  return !(left < right) && !(right < left);
}

bool SameRuleCall(const ByteRuleCallPlan& left, const ByteRuleCallPlan& right) {
  return left.caller_rule_id == right.caller_rule_id &&
         left.source_state_id == right.source_state_id &&
         left.callee_rule_id == right.callee_rule_id &&
         left.edge_target_state_id == right.edge_target_state_id &&
         left.return_state_id == right.return_state_id && left.edge_kind == right.edge_kind &&
         left.repeat_lower == right.repeat_lower && left.repeat_upper == right.repeat_upper &&
         left.nullable_callee == right.nullable_callee && left.recursive == right.recursive &&
         left.continuation_is_tail == right.continuation_is_tail;
}

bool SameStackObserver(const ByteStackObserver& left, const ByteStackObserver& right) {
  if (left.rule_id != right.rule_id || left.state_id != right.state_id ||
      left.initial_completed != right.initial_completed ||
      left.scanable_states.size() != right.scanable_states.size() ||
      left.parent_links.size() != right.parent_links.size()) {
    return false;
  }
  for (size_t i = 0; i < left.scanable_states.size(); ++i) {
    if (!SameParserState(left.scanable_states[i], right.scanable_states[i])) return false;
  }
  for (size_t i = 0; i < left.parent_links.size(); ++i) {
    if (left.parent_links[i].callee_rule_id != right.parent_links[i].callee_rule_id ||
        !SameParserState(left.parent_links[i].parent_state, right.parent_links[i].parent_state)) {
      return false;
    }
  }
  return true;
}

std::set<int32_t> LookaheadIds(const Grammar& grammar) {
  std::set<int32_t> result;
  for (int32_t rule = 0; rule < grammar->NumRules(); ++rule) {
    int32_t id = grammar->GetRule(rule).lookahead_assertion_id;
    if (id != -1) result.insert(id);
  }
  return result;
}

struct QueryNode {
  std::map<uint8_t, int32_t> edges;
};

std::vector<QueryNode> BuildSuffixDomain(const TokenizerInfo& tokenizer, int64_t limit) {
  std::vector<QueryNode> domain(1);
  for (const auto& entry : tokenizer.GetSortedDecodedVocab()) {
    const auto& token = entry.second;
    // Every native lookahead query is a suffix of a fixed vocabulary token.
    Require(token.size() <= 4096, "token exceeds the observer recursion depth limit");
    for (size_t start = 0; start < token.size(); ++start) {
      int32_t node = 0;
      for (size_t i = start; i < token.size(); ++i) {
        uint8_t byte = static_cast<uint8_t>(token[i]);
        auto found = domain[node].edges.find(byte);
        if (found == domain[node].edges.end()) {
          Require(static_cast<int64_t>(domain.size()) < limit, "suffix domain node limit exceeded");
          int32_t child = static_cast<int32_t>(domain.size());
          domain[node].edges.emplace(byte, child);
          domain.emplace_back();
          node = child;
        } else {
          node = found->second;
        }
      }
    }
  }
  return domain;
}

class EagerSuffixDomain {
 public:
  EagerSuffixDomain(const TokenizerInfo& tokenizer, int64_t limit)
      : nodes_(BuildSuffixDomain(tokenizer, limit)) {}

  std::vector<std::pair<uint8_t, int32_t>> Edges(int32_t node) const {
    return {nodes_[node].edges.begin(), nodes_[node].edges.end()};
  }
  size_t Size() const { return nodes_.size(); }

 private:
  std::vector<QueryNode> nodes_;
};

// A generalized suffix automaton is an exact compressed oracle for every
// substring of every non-stop vocabulary token. It proves the legacy eager
// domain budget and serves the same right-extension transitions without
// enumerating every token suffix. Parser state remains path-specific in
// BuildObserver; only the vocabulary transition oracle is shared.
class GeneralizedSuffixDomain {
 public:
  static bool Supports(const TokenizerInfo& tokenizer) {
    int64_t total_bytes = 0;
    for (const auto& entry : tokenizer.GetSortedDecodedVocab()) {
      const auto& token = entry.second;
      Require(token.size() <= 4096, "token exceeds the observer recursion depth limit");
      total_bytes += static_cast<int64_t>(token.size());
    }
    // Four million input bytes keep state IDs and the diagnostic table below
    // conservative limits. Larger vocabularies retain the exact eager path.
    return total_bytes <= 4000000;
  }

  explicit GeneralizedSuffixDomain(const TokenizerInfo& tokenizer) {
    const auto profile_start = std::chrono::steady_clock::now();
    const auto& vocab = tokenizer.GetSortedDecodedVocab();
    int64_t total_bytes = 0;
    for (const auto& entry : vocab) {
      const auto& token = entry.second;
      Require(token.size() <= 4096, "token exceeds the observer recursion depth limit");
      total_bytes += static_cast<int64_t>(token.size());
    }
    Require(total_bytes <= 4000000, "suffix automaton input exceeds the lazy-domain limit");
    size_t table_size = 16;
    const size_t target = std::max<size_t>(16, static_cast<size_t>(total_bytes) * 2);
    while (table_size < target) table_size <<= 1;
    table_.assign(table_size, Slot{});
    mask_ = table_size - 1;
    states_.reserve(static_cast<size_t>(total_bytes) * 2 + 1);
    transitions_.reserve(static_cast<size_t>(total_bytes) * 2);
    states_.push_back(State{});  // root: link=-1, length=0, first_edge=-1
    for (const auto& entry : vocab) {
      const auto& token = entry.second;
      int32_t last = 0;
      for (uint8_t byte : token) Extend(last, byte);
      // No separators: resetting last=root prevents cross-token substrings.
    }
    int64_t distinct = 0;
    for (size_t index = 1; index < states_.size(); ++index) {
      const auto& state = states_[index];
      Require(state.link >= 0, "suffix automaton suffix link is invalid");
      distinct += state.length - states_[state.link].length;
    }
    domain_nodes_ = distinct + 1;
    if (std::getenv("XGRAMMAR_P3D_PROFILE") != nullptr) {
      const double ms = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - profile_start
      ).count();
      std::fprintf(
          stderr, "P3D_GSAM states=%zu transitions=%zu slots=%zu domain_nodes=%lld constructor_ms=%.6f\n",
          states_.size(), transitions_.size(), table_.size(),
          static_cast<long long>(domain_nodes_), ms
      );
    }
  }

  int64_t DomainNodes() const { return domain_nodes_; }
  size_t AutomatonStates() const { return states_.size(); }
  size_t AutomatonTransitions() const { return transitions_.size(); }
  size_t TransitionSlots() const { return table_.size(); }

  std::vector<std::pair<uint8_t, int32_t>> Edges(int32_t state) const {
    std::vector<std::pair<uint8_t, int32_t>> result;
    for (int32_t edge = states_[state].first_edge; edge != -1; edge = transitions_[edge].next) {
      result.emplace_back(transitions_[edge].byte, transitions_[edge].target);
    }
    std::sort(result.begin(), result.end(), [](const auto& left, const auto& right) {
      return left.first < right.first;
    });
    return result;
  }

 private:
  struct State {
    int32_t link = -1;
    int32_t length = 0;
    int32_t first_edge = -1;
  };
  struct Transition {
    int32_t target;
    int32_t next;
    uint8_t byte;
  };
  struct Slot {
    uint32_t key = std::numeric_limits<uint32_t>::max();
    int32_t transition = -1;
  };

  static uint32_t Hash(uint32_t value) {
    value ^= value >> 16;
    value *= 0x7feb352dU;
    value ^= value >> 15;
    value *= 0x846ca68bU;
    value ^= value >> 16;
    return value;
  }

  static uint32_t Key(int32_t from, uint8_t byte) {
    return (static_cast<uint32_t>(from) << 8) | byte;
  }

  void Rehash(size_t requested_size) {
    std::vector<Slot> old = std::move(table_);
    table_.assign(requested_size, Slot{});
    mask_ = requested_size - 1;
    for (const auto& entry : old) {
      if (entry.key == std::numeric_limits<uint32_t>::max()) continue;
      size_t slot = Hash(entry.key) & mask_;
      while (table_[slot].key != std::numeric_limits<uint32_t>::max()) {
        slot = (slot + 1) & mask_;
      }
      table_[slot] = entry;
    }
  }

  bool Insert(int32_t from, uint8_t byte, int32_t target, int32_t* existing) {
    const uint32_t key = Key(from, byte);
    if ((transitions_.size() + 1) * 10 >= table_.size() * 7) Rehash(table_.size() * 2);
    size_t slot = Hash(key) & mask_;
    while (true) {
      auto& entry = table_[slot];
      if (entry.key == key) {
        *existing = transitions_[entry.transition].target;
        return false;
      }
      if (entry.key == std::numeric_limits<uint32_t>::max()) {
        const int32_t index = static_cast<int32_t>(transitions_.size());
        transitions_.push_back(Transition{target, states_[from].first_edge, byte});
        states_[from].first_edge = index;
        entry.key = key;
        entry.transition = index;
        return true;
      }
      slot = (slot + 1) & mask_;
    }
  }

  bool Redirect(int32_t from, uint8_t byte, int32_t expected, int32_t target) {
    const uint32_t key = Key(from, byte);
    size_t slot = Hash(key) & mask_;
    while (table_[slot].key != std::numeric_limits<uint32_t>::max()) {
      const auto& entry = table_[slot];
      if (entry.key == key) {
        auto& transition = transitions_[entry.transition];
        if (transition.target != expected) return false;
        transition.target = target;
        return true;
      }
      slot = (slot + 1) & mask_;
    }
    return false;
  }

  void Extend(int32_t& last, uint8_t byte) {
    const int32_t current = static_cast<int32_t>(states_.size());
    states_.push_back(State{});
    states_[current].length = states_[last].length + 1;
    states_[current].link = 0;
    int32_t parent = last;
    int32_t next = -1;
    while (parent != -1 && Insert(parent, byte, current, &next)) {
      parent = states_[parent].link;
    }
    if (parent == -1) {
      last = current;
      return;
    }
    if (states_[parent].length + 1 == states_[next].length) {
      states_[current].link = next;
      last = current;
      return;
    }
    const int32_t clone = static_cast<int32_t>(states_.size());
    State clone_state = states_[next];
    clone_state.length = states_[parent].length + 1;
    clone_state.first_edge = -1;
    states_.push_back(std::move(clone_state));
    for (int32_t edge = states_[next].first_edge; edge != -1;) {
      const int32_t following = transitions_[edge].next;
      const uint8_t edge_byte = transitions_[edge].byte;
      const int32_t edge_target = transitions_[edge].target;
      int32_t ignored = -1;
      Insert(clone, edge_byte, edge_target, &ignored);
      edge = following;
    }
    states_[next].link = clone;
    states_[current].link = clone;
    while (parent != -1 && Redirect(parent, byte, next, clone)) {
      parent = states_[parent].link;
    }
    last = current;
  }

  std::vector<State> states_;
  std::vector<Transition> transitions_;
  std::vector<Slot> table_;
  size_t mask_ = 0;
  int64_t domain_nodes_ = 1;
};

enum class DomainMode { kSuffixArray, kGSAM, kEager };

DomainMode SelectedDomainMode() {
  const char* mode = std::getenv("XGRAMMAR_P3D_DOMAIN_MODE");
  if (mode == nullptr || std::string(mode) == "lazy" || std::string(mode) == "sa") {
    return DomainMode::kSuffixArray;
  }
  if (std::string(mode) == "gsam") return DomainMode::kGSAM;
  if (std::string(mode) == "eager") return DomainMode::kEager;
  throw std::invalid_argument(
      "mixed byte plan: XGRAMMAR_P3D_DOMAIN_MODE must be lazy/sa/gsam/eager"
  );
}

template <typename Domain>
ByteLookaheadObserver BuildObserver(
    const Grammar& grammar,
    int32_t lookahead_id,
    const Domain& domain,
    int64_t limit,
    int64_t* total_nodes,
    const ByteLookaheadFSMPlan* source
) {
  // Without a sidecar, use the native AST helper, including its observed UTF-8
  // behaviour. A deferred sidecar supplies the equivalent compact byte FSM;
  // both are queried against the receiving compiler's token suffix domain.
  Grammar observer_grammar = grammar;
  int32_t observer_rule_id = -1;
  int32_t sequence_id = lookahead_id;
  int32_t element_id = 0;
  if (source != nullptr) {
    GrammarBuilder builder(grammar);
    int32_t empty = builder.AddEmptyStr();
    observer_rule_id = builder.AddRule("__byte_lookahead", empty);
    observer_grammar = builder.Get(grammar->GetRootRuleId());
    observer_grammar->per_rule_fsms.resize(observer_rule_id + 1);
    observer_grammar->per_rule_fsm_hashes.resize(observer_rule_id + 1);
    observer_grammar->per_rule_fsm_new_state_ids.resize(observer_rule_id + 1);
    observer_grammar->per_rule_fsms[observer_rule_id] = CompactFSMWithStartEndWithSize(
        source->fsm,
        static_cast<int32_t>(source->fsm.GetFsm().GetNumEdges()),
        source->fsm.NumStates()
    );
    sequence_id = observer_grammar->GetRule(observer_rule_id).body_expr_id;
    element_id = source->fsm.GetStart();
  }
  EarleyParser parser(
      observer_grammar,
      ParserState(observer_rule_id, sequence_id, element_id, ParserState::kNoPrevInputPos, 0)
  );
  ByteLookaheadObserver result;
  result.lookahead_id = lookahead_id;
  result.initial_completed = parser.IsCompleted();
  Require(++*total_nodes <= limit, "observer node limit exceeded");
  result.nodes.push_back({result.initial_completed, {}});
  std::function<void(int32_t, int32_t)> visit = [&](int32_t query_node, int32_t output_node) {
    // The native probe returns at the first completion; later bytes are never queried.
    if (result.nodes[output_node].completed) return;
    const auto edges = domain.Edges(query_node);
    for (const auto& [byte, query_child] : edges) {
      if (!parser.Advance(byte)) {
        result.nodes[output_node].edges.emplace_back(byte, -1);
        continue;
      }
      Require(++*total_nodes <= limit, "observer node limit exceeded");
      int32_t output_child = static_cast<int32_t>(result.nodes.size());
      result.nodes[output_node].edges.emplace_back(byte, output_child);
      result.nodes.push_back({parser.IsCompleted(), {}});
      visit(query_child, output_child);
      parser.PopLastStates(1);
    }
  };
  visit(0, 0);
  return result;
}

template <typename Domain>
void AppendObservers(
    const Grammar& grammar,
    const std::set<int32_t>& ids,
    const Domain& domain,
    int64_t limit,
    ByteCompilationPlan* plan,
    const std::vector<ByteLookaheadFSMPlan>* sources
) {
  int64_t total_nodes = 0;
  size_t index = 0;
  for (int32_t id : ids) {
    const ByteLookaheadFSMPlan* source = nullptr;
    if (sources != nullptr) {
      Require(index < sources->size(), "lookahead FSM coverage mismatch");
      Require((*sources)[index].lookahead_id == id, "lookahead FSM coverage mismatch");
      source = &(*sources)[index];
    }
    plan->observers.push_back(BuildObserver(grammar, id, domain, limit, &total_nodes, source));
    ++index;
  }
  Require(sources == nullptr || index == sources->size(), "lookahead FSM coverage mismatch");
}

std::vector<ByteLookaheadFSMPlan> BuildLookaheadFSMs(const Grammar& grammar) {
  std::vector<ByteLookaheadFSMPlan> result;
  for (int32_t id : LookaheadIds(grammar)) {
    auto fsm = GrammarFSMBuilder::Sequence(grammar->GetGrammarExpr(id), grammar);
    Require(fsm.has_value(), "lookahead cannot be compiled to a byte FSM");
    result.push_back({id, fsm->ToCompact()});
  }
  return result;
}
}  // namespace

void ValidateGeneralizedSuffixDomainTransitionsForTesting(const TokenizerInfo& tokenizer) {
  EagerSuffixDomain eager(tokenizer, kMaxObserverNodes);
  GeneralizedSuffixDomain compressed(tokenizer);
  Require(compressed.DomainNodes() == static_cast<int64_t>(eager.Size()),
          "generalized suffix automaton node-count mismatch");
  std::vector<std::pair<int32_t, int32_t>> pending{{0, 0}};
  size_t visited = 0;
  while (!pending.empty()) {
    const auto [eager_node, compressed_node] = pending.back();
    pending.pop_back();
    ++visited;
    const auto eager_edges = eager.Edges(eager_node);
    const auto compressed_edges = compressed.Edges(compressed_node);
    Require(eager_edges.size() == compressed_edges.size(),
            "generalized suffix automaton transition-count mismatch");
    for (size_t index = 0; index < eager_edges.size(); ++index) {
      Require(eager_edges[index].first == compressed_edges[index].first,
              "generalized suffix automaton transition-label mismatch");
      pending.emplace_back(eager_edges[index].second, compressed_edges[index].second);
    }
  }
  Require(visited == eager.Size(), "generalized suffix automaton traversal mismatch");
}

void ValidateSuffixArrayDomainTransitionsForTesting(const TokenizerInfo& tokenizer) {
  EagerSuffixDomain eager(tokenizer, kMaxObserverNodes);
  suffix_array_detail::SuffixArrayDomain compressed(tokenizer);
  Require(compressed.DomainNodes() == static_cast<int64_t>(eager.Size()),
          "suffix array domain node-count mismatch");
  std::vector<std::pair<int32_t, int32_t>> pending{{0, 0}};
  size_t visited = 0;
  while (!pending.empty()) {
    const auto [eager_node, compressed_node] = pending.back();
    pending.pop_back();
    ++visited;
    const auto eager_edges = eager.Edges(eager_node);
    const auto compressed_edges = compressed.Edges(compressed_node);
    Require(eager_edges.size() == compressed_edges.size(),
            "suffix array domain transition-count mismatch");
    for (size_t index = 0; index < eager_edges.size(); ++index) {
      Require(eager_edges[index].first == compressed_edges[index].first,
              "suffix array domain transition-label mismatch");
      pending.emplace_back(eager_edges[index].second, compressed_edges[index].second);
    }
  }
  Require(visited == eager.Size(), "suffix array domain traversal mismatch");
}

void ValidateOptimizedByteGrammar(const Grammar& grammar, bool experimental_unproven) {
  Require(!grammar.IsNull(), "missing grammar");
  if (auto error = grammar->Validate()) throw std::invalid_argument(*error);
  Require(grammar->optimized, "an already optimized grammar is required");
  for (int32_t rule_id = 0; rule_id < grammar->NumRules(); ++rule_id) {
    // Dynamic dispatch, ID-domain edges, suffix/lazy and budgets use the same
    // native matcher implementation after byte conjugation. Capture bytes and
    // per-rule sampling temperature are a different public side-channel and
    // deliberately remain outside the strict language/mask contract.
    if (experimental_unproven) continue;
    const auto& rule = grammar->GetRule(rule_id);
    const auto* suffix = grammar->GetSuffixStopInfo(rule_id);
    Require(
        suffix == nullptr || suffix->stop_capture_name.empty(),
        "capture metadata is unsupported"
    );
    Require(
        rule.capture_name.empty() && !rule.temperature.has_value(),
        "capture and temperature rules are unsupported"
    );
  }
  auto check_edges = [&](const CompactFSM& fsm) {
    for (int32_t state = 0; state < fsm.NumStates(); ++state) {
      for (const auto& edge : fsm.GetEdges(state)) {
        Require(
            edge.IsCharRange() || edge.IsEpsilon() || edge.IsRuleRef() || edge.IsRepeatRef() ||
                edge.IsEOS() || edge.IsToken() || edge.IsExcludeToken(),
            "unknown FSM edge type"
        );
        Require(
            !edge.IsCharRange() || (edge.min <= edge.max && edge.max <= 255),
            "invalid byte FSM edge"
        );
      }
    }
  };
  check_edges(grammar->complete_fsm);
  for (const auto& fsm : grammar->per_rule_fsms) check_edges(fsm->GetFsm().GetFsm());
}

void BuildLookaheadObservers(
    const Grammar& grammar,
    const TokenizerInfo& tokenizer,
    int64_t max_observer_nodes,
    ByteCompilationPlan* plan,
    const std::vector<ByteLookaheadFSMPlan>* sources
) {
  auto ids = LookaheadIds(grammar);
  if (ids.empty()) return;
  const DomainMode mode = SelectedDomainMode();
  if (mode == DomainMode::kEager) {
    EagerSuffixDomain domain(tokenizer, max_observer_nodes);
    AppendObservers(grammar, ids, domain, max_observer_nodes, plan, sources);
  } else if (mode == DomainMode::kGSAM) {
    if (!GeneralizedSuffixDomain::Supports(tokenizer)) {
      EagerSuffixDomain domain(tokenizer, max_observer_nodes);
      AppendObservers(grammar, ids, domain, max_observer_nodes, plan, sources);
    } else {
      GeneralizedSuffixDomain domain(tokenizer);
      Require(domain.DomainNodes() <= max_observer_nodes, "suffix domain node limit exceeded");
      AppendObservers(grammar, ids, domain, max_observer_nodes, plan, sources);
    }
  } else if (!suffix_array_detail::SuffixArrayDomain::Supports(tokenizer)) {
    EagerSuffixDomain domain(tokenizer, max_observer_nodes);
    AppendObservers(grammar, ids, domain, max_observer_nodes, plan, sources);
  } else {
    const auto profile_start = std::chrono::steady_clock::now();
    {
      suffix_array_detail::SuffixArrayDomain domain(tokenizer);
      Require(domain.DomainNodes() <= max_observer_nodes, "suffix domain node limit exceeded");
      AppendObservers(grammar, ids, domain, max_observer_nodes, plan, sources);
    }
    if (std::getenv("XGRAMMAR_P3D_PROFILE") != nullptr) {
      const double ms = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - profile_start
      ).count();
      std::fprintf(stderr, "P3D_SA total_domain_observer_destroy_ms=%.6f\n", ms);
    }
  }
}

void MaterializeDeferredLookaheadObservers(
    const Grammar& grammar, const TokenizerInfo& tokenizer, ByteCompilationPlan* plan
) {
  if (plan->observer_node_limit == 0) return;
  Require(plan->observers.empty(), "deferred observer plan must not contain observers");
  const int64_t limit = plan->observer_node_limit;
  BuildLookaheadObservers(grammar, tokenizer, limit, plan, &plan->lookahead_fsms);
  plan->observer_node_limit = 0;
}

ByteCompilationPlan BuildByteCompilationPlan(
    const Grammar& grammar,
    const TokenizerInfo& tokenizer,
    int64_t max_observer_nodes,
    bool experimental_unproven,
    bool defer_observers
) {
  ValidateOptimizedByteGrammar(grammar, experimental_unproven);
  Require(
      max_observer_nodes > 0 && max_observer_nodes <= kMaxObserverNodes,
      "observer node budget must be in [1, 10000000]"
  );
  ByteCompilationPlan plan;
  plan.vocab_size = tokenizer.GetVocabSize();
  for (const auto& entry : tokenizer.GetSortedDecodedVocab())
    plan.sorted_token_ids.push_back(entry.first);
  const auto& trie = tokenizer.GetTrieSubtreeNodesRange();
  plan.trie_subtree_nodes_range.assign(trie.begin(), trie.end());
  for (int64_t i = 0; i < 128; ++i) plan.ascii_bytes.push_back(i);
  for (int32_t rule_id = 0; rule_id < grammar->NumRules(); ++rule_id) {
    if (grammar->GetRule(rule_id).max_chars < 0) continue;
    for (int64_t byte = 0; byte < 256; ++byte) {
      if ((byte & 0xC0) != 0x80) plan.utf8_start_bytes.push_back(byte);
    }
    break;
  }
  for (const auto& [rule, state] : ScanableStates(grammar)) {
    std::bitset<256> first_chars;
    const auto& fsm = grammar->per_rule_fsms[rule]->GetFsm().GetFsm();
    for (const auto& edge : fsm.GetEdges(state)) {
      if (edge.IsCharRange())
        for (int byte = edge.min; byte <= edge.max; ++byte) first_chars.set(byte);
    }
    std::vector<std::pair<int32_t, int32_t>> ranges;
    int count = GetPossibleTokenIntervals(tokenizer.GetSortedDecodedVocab(), first_chars, ranges);
    ByteIntervalPlan interval;
    interval.rule_id = rule;
    interval.state_id = state;
    interval.possible_token_num = count;
    interval.ranges.assign(ranges.begin(), ranges.end());
    plan.intervals.push_back(std::move(interval));
  }
  plan.rule_calls = BuildRuleCalls(grammar);
  ValidateRecursiveRuleScope(plan.rule_calls, experimental_unproven);
  plan.stack_observers = BuildStackObservers(grammar);
  if (defer_observers && !LookaheadIds(grammar).empty()) {
    plan.observer_node_limit = max_observer_nodes;
    plan.lookahead_fsms = BuildLookaheadFSMs(grammar);
  } else {
    BuildLookaheadObservers(grammar, tokenizer, max_observer_nodes, &plan, nullptr);
  }
  plan.ValidateAndIndex(grammar, tokenizer, experimental_unproven);
  return plan;
}

bool RootNeedsParentlessMask(const Grammar& grammar) {
  const auto calls = BuildRuleCalls(grammar);
  const int32_t root = grammar->GetRootRuleId();
  std::vector<std::vector<int32_t>> forward(grammar->NumRules());
  std::vector<std::vector<int32_t>> reverse(grammar->NumRules());
  for (const auto& call : calls) {
    forward[call.caller_rule_id].push_back(call.callee_rule_id);
    reverse[call.callee_rule_id].push_back(call.caller_rule_id);
  }
  auto reachable_from = [&](int32_t source, const auto& edges) {
    std::vector<bool> reached(grammar->NumRules(), false);
    std::vector<int32_t> pending{source};
    reached[source] = true;
    while (!pending.empty()) {
      int32_t rule = pending.back();
      pending.pop_back();
      for (int32_t next : edges[rule]) {
        if (!reached[next]) {
          reached[next] = true;
          pending.push_back(next);
        }
      }
    }
    return reached;
  };
  const auto forward_reachable = reachable_from(root, forward);
  const auto can_reach_root = reachable_from(root, reverse);
  for (const auto& call : calls) {
    // RepeatRef returns to its source with a dynamic repeat count, so only a
    // RuleRef's explicit edge-target continuation can be classified as tail.
    const bool can_return_with_continuation =
        call.edge_kind == -4 || !call.continuation_is_tail;
    if (can_return_with_continuation && forward_reachable[call.caller_rule_id] &&
        can_reach_root[call.callee_rule_id]) {
      return true;
    }
  }
  return false;
}

void ByteCompilationPlan::ValidateAndIndex(
    const Grammar& grammar, const TokenizerInfo& tokenizer, bool experimental_unproven
) {
  ValidateOptimizedByteGrammar(grammar, experimental_unproven);
  Require(format == "xgrammar-mixed-byte-plan-v1", "unsupported plan ABI");
  Require(vocab_size == tokenizer.GetVocabSize(), "vocabulary width mismatch");
  const auto& vocab = tokenizer.GetSortedDecodedVocab();
  Require(sorted_token_ids.size() == vocab.size(), "reference index size mismatch");
  Require(trie_subtree_nodes_range.size() == vocab.size(), "reference trie size mismatch");
  const auto& trie = tokenizer.GetTrieSubtreeNodesRange();
  for (size_t i = 0; i < vocab.size(); ++i) {
    Require(sorted_token_ids[i] == vocab[i].first, "reference token index order mismatch");
    Require(
        trie_subtree_nodes_range[i] == trie[i] && trie[i] > static_cast<int64_t>(i) &&
            trie[i] <= static_cast<int64_t>(vocab.size()),
        "reference trie range mismatch"
    );
  }
  Require(ascii_bytes.size() == 128, "mapped ASCII predicate must have 128 bytes");
  ascii_mask.reset();
  for (int64_t byte : ascii_bytes) {
    Require(byte >= 0 && byte <= 255 && !ascii_mask[byte], "invalid or duplicate ASCII byte");
    ascii_mask.set(byte);
  }
  bool has_character_budget = false;
  for (int32_t rule_id = 0; rule_id < grammar->NumRules(); ++rule_id) {
    has_character_budget |= grammar->GetRule(rule_id).max_chars >= 0;
  }
  // A legacy mixed budget artifact is known to count the wrong alphabet. Do
  // not silently treat a missing predicate as the native UTF-8 predicate.
  Require(
      !has_character_budget || !utf8_start_bytes.empty(),
      "character budget requires utf8_start_bytes; rebuild the mixed artifact"
  );
  utf8_start_mask.reset();
  if (!utf8_start_bytes.empty()) {
    Require(utf8_start_bytes.size() == 192, "mapped UTF-8 start predicate must have 192 bytes");
    utf8_start_mask.emplace();
    for (int64_t byte : utf8_start_bytes) {
      Require(
          byte >= 0 && byte <= 255 && !(*utf8_start_mask)[byte],
          "invalid or duplicate UTF-8 start byte"
      );
      utf8_start_mask->set(byte);
    }
    Require(
        std::equal(ascii_bytes.begin(), ascii_bytes.end(), utf8_start_bytes.begin()),
        "UTF-8 start predicate prefix must match the mapped ASCII bytes"
    );
  }
  auto expected_states = ScanableStates(grammar);
  Require(intervals.size() == expected_states.size(), "interval state coverage mismatch");
  interval_index.clear();
  for (size_t index = 0; index < intervals.size(); ++index) {
    const auto& interval = intervals[index];
    Require(
        interval.rule_id >= 0 && interval.rule_id < grammar->NumRules() && interval.state_id >= 0 &&
            interval.state_id <= std::numeric_limits<int32_t>::max(),
        "interval state out of range"
    );
    Require(
        expected_states.count(
            {static_cast<int32_t>(interval.rule_id), static_cast<int32_t>(interval.state_id)}
        ) != 0,
        "interval refers to an uncompiled state"
    );
    Require(
        interval_index.emplace(StateKey(interval.rule_id, interval.state_id), index).second,
        "duplicate interval state"
    );
    if (interval.ranges.empty()) {
      // Token-only scan states legitimately have no byte candidate interval.
      // Do not synthesize an interval or erase the explicit Token/ExcludeToken
      // edge. A state containing any byte edge still needs its native plan.
      const auto edges = grammar->per_rule_fsms[interval.rule_id]->GetFsm().GetFsm().GetEdges(
          interval.state_id
      );
      const bool no_byte_edges = std::none_of(edges.begin(), edges.end(), [](const auto& edge) {
        return edge.IsCharRange();
      });
      Require(
          interval.possible_token_num == 0 && no_byte_edges,
          "missing byte candidate intervals"
      );
    }
    int64_t count = 0;
    int64_t previous_end = 0;
    for (const auto& range : interval.ranges) {
      Require(
          range.first >= previous_end && range.second >= range.first &&
              range.second <= static_cast<int64_t>(vocab.size()),
          "invalid candidate interval"
      );
      count += range.second - range.first;
      previous_end = range.second;
    }
    Require(count == interval.possible_token_num, "possible token count mismatch");
  }

  const auto expected_calls = BuildRuleCalls(grammar);
  ValidateRecursiveRuleScope(expected_calls, experimental_unproven);
  const bool requires_stack_contract = RequiresStackContract(expected_calls);
  stack_observer_index.clear();
  if (!HasStackContract()) {
    // Legacy regular plans remain valid. An old diagnostic non-tail plan must
    // never become strict merely because these optional fields defaulted empty.
    Require(
        !requires_stack_contract || experimental_unproven,
        "non-tail recursion requires complete rule-call and initial-stack observers; rebuild"
    );
  } else {
    Require(rule_calls.size() == expected_calls.size(), "rule-call contract coverage mismatch");
    for (size_t i = 0; i < rule_calls.size(); ++i) {
      Require(SameRuleCall(rule_calls[i], expected_calls[i]), "rule-call/return contract mismatch");
    }
    const auto expected_observers = BuildStackObservers(grammar);
    Require(
        stack_observers.size() == expected_observers.size(),
        "initial-stack observer coverage mismatch"
    );
    int64_t observed = 0;
    for (size_t i = 0; i < stack_observers.size(); ++i) {
      const auto& observer = stack_observers[i];
      Require(
          observer.rule_id >= 0 && observer.rule_id < grammar->NumRules() &&
              observer.state_id >= 0 && observer.state_id <= std::numeric_limits<int32_t>::max(),
          "initial-stack observer state out of range"
      );
      Require(
          stack_observer_index.emplace(StateKey(observer.rule_id, observer.state_id), i).second,
          "duplicate initial-stack observer state"
      );
      Require(
          expected_states.count(
              {static_cast<int32_t>(observer.rule_id), static_cast<int32_t>(observer.state_id)}
          ) != 0,
          "initial-stack observer refers to an uncompiled state"
      );
      Require(
          SameStackObserver(observer, expected_observers[i]), "initial-stack/return-link mismatch"
      );
      observed += observer.scanable_states.size() + observer.parent_links.size();
      Require(observed <= kMaxObserverNodes, "initial stack observer limit exceeded");
    }
  }
  auto ids = LookaheadIds(grammar);
  Require(
      observer_node_limit >= 0 && observer_node_limit <= kMaxObserverNodes,
      "invalid deferred observer node budget"
  );
  const bool deferred_observers = observer_node_limit > 0;
  if (deferred_observers || !lookahead_fsms.empty()) {
    Require(lookahead_fsms.size() == ids.size(), "lookahead FSM coverage mismatch");
    size_t index = 0;
    for (int32_t id : ids) {
      Require(lookahead_fsms[index].lookahead_id == id, "lookahead FSM coverage mismatch");
      ++index;
    }
  }
  Require(
      !deferred_observers || observers.empty(),
      "deferred observer plan must not contain observers"
  );
  Require(
      deferred_observers || observers.size() == ids.size(),
      "lookahead observer coverage mismatch"
  );
  observer_index.clear();
  int64_t total_nodes = 0;
  for (size_t index = 0; index < observers.size(); ++index) {
    const auto& observer = observers[index];
    Require(
        observer.lookahead_id >= 0 && observer.lookahead_id < grammar->NumGrammarExprs() &&
            ids.count(static_cast<int32_t>(observer.lookahead_id)) != 0,
        "unknown observer id"
    );
    Require(observer_index.emplace(observer.lookahead_id, index).second, "duplicate observer id");
    Require(
        !observer.nodes.empty() && observer.nodes[0].completed == observer.initial_completed,
        "invalid observer initial state"
    );
    total_nodes += observer.nodes.size();
    Require(total_nodes <= kMaxObserverNodes, "observer node limit exceeded");
    std::vector<int32_t> parents(observer.nodes.size(), 0);
    for (size_t node_id = 0; node_id < observer.nodes.size(); ++node_id) {
      const auto& node = observer.nodes[node_id];
      Require(!node.completed || node.edges.empty(), "observer continues after native completion");
      std::bitset<256> labels;
      for (const auto& [byte, child] : node.edges) {
        Require(byte >= 0 && byte <= 255 && !labels[byte], "invalid or duplicate observer byte");
        labels.set(byte);
        Require(
            child == -1 || (child > static_cast<int64_t>(node_id) &&
                            child < static_cast<int64_t>(observer.nodes.size())),
            "observer target must be a later node or failure"
        );
        if (child >= 0) Require(++parents[child] == 1, "observer node has multiple parents");
      }
    }
    for (size_t i = 1; i < parents.size(); ++i)
      Require(parents[i] == 1, "unreachable observer node");
  }
}

const ByteIntervalPlan& ByteCompilationPlan::GetIntervals(int32_t rule_id, int32_t state_id) const {
  auto found = interval_index.find(StateKey(rule_id, state_id));
  Require(found != interval_index.end(), "missing candidate plan for current state");
  return intervals[found->second];
}

const ByteStackObserver& ByteCompilationPlan::GetStackObserver(
    int32_t rule_id, int32_t state_id
) const {
  auto found = stack_observer_index.find(StateKey(rule_id, state_id));
  Require(found != stack_observer_index.end(), "missing initial-stack observer");
  return stack_observers[found->second];
}

std::pair<bool, bool> ByteCompilationPlan::Probe(
    int32_t lookahead_id, const std::string& token, const std::vector<bool>& end_positions
) const {
  auto found = observer_index.find(lookahead_id);
  Require(found != observer_index.end(), "missing native-helper observer");
  const auto& observer = observers[found->second];
  if (observer.initial_completed) return {true, true};
  Require(end_positions.size() <= token.size() + 1, "lookahead suffix position is outside token");
  for (int i = static_cast<int>(end_positions.size()) - 1; i >= 0; --i) {
    if (!end_positions[i]) continue;
    int64_t node = 0;
    int last_accepted = i - 1;
    for (int pos = i; pos < static_cast<int>(token.size()); ++pos) {
      uint8_t byte = static_cast<uint8_t>(token[pos]);
      const auto& edges = observer.nodes[node].edges;
      auto edge = std::find_if(edges.begin(), edges.end(), [&](const auto& item) {
        return item.first == byte;
      });
      Require(edge != edges.end(), "lookahead query is outside the exported suffix domain");
      if (edge->second == -1) break;
      node = edge->second;
      last_accepted = pos;
      if (observer.nodes[node].completed) return {true, true};
    }
    if (last_accepted == static_cast<int>(token.size()) - 1) return {true, false};
  }
  return {false, false};
}

namespace {
// Fixed-width encoding is unambiguous even for embedded NUL/permuted bytes.
void CacheInteger(std::string* output, int64_t value) {
  uint64_t bits = static_cast<uint64_t>(value);
  for (int i = 0; i < 8; ++i) output->push_back(static_cast<char>(bits >> (i * 8)));
}
}  // namespace

std::vector<ByteRuleCacheContext> BuildByteRuleCacheContexts(
    const Grammar& grammar, const ByteCompilationPlan& plan
) {
  std::unordered_set<int32_t> nullable(
      grammar->allow_empty_rule_ids.begin(), grammar->allow_empty_rule_ids.end()
  );
  std::vector<ByteRuleCacheContext> result(grammar->NumRules());
  for (int32_t entry = 0; entry < grammar->NumRules(); ++entry) {
    // v2 admits non-tail recursion after validating its complete call/return
    // and initial-stack contract. Never mix entries with legacy plans that did
    // not carry that proof. The actual runtime parent stack is deliberately not
    // serialized: continuation-dependent candidates remain uncertain and are
    // resolved by GrammarMatcher against its concrete Earley stack.
    std::string context = "scheme3-final-state-cache-v2";
    for (int byte = 0; byte < 256; ++byte) context.push_back(plan.ascii_mask[byte] ? 1 : 0);
    std::vector<int32_t> rules{entry};
    std::unordered_map<int32_t, int32_t> rule_ids{{entry, 0}};
    auto local_rule = [&](int32_t id) {
      auto [found, added] = rule_ids.emplace(id, static_cast<int32_t>(rules.size()));
      if (added) rules.push_back(id);
      return found->second;
    };
    for (size_t rule_index = 0; rule_index < rules.size(); ++rule_index) {
      int32_t rule_id = rules[rule_index];
      const auto& rule = grammar->GetRule(rule_id);
      const auto& fsm = grammar->per_rule_fsms[rule_id]->GetFsm();
      std::vector<int32_t> states{fsm.GetStart()};
      std::unordered_map<int32_t, int32_t> state_ids{{fsm.GetStart(), 0}};
      CacheInteger(&context, nullable.count(rule_id));
      CacheInteger(&context, rule.is_exact_lookahead);
      CacheInteger(&context, rule.max_tokens);
      CacheInteger(&context, rule.max_chars);
      CacheInteger(&context, rule.is_lazy);
      const auto* suffix = grammar->GetSuffixStopInfo(rule_id);
      CacheInteger(&context, suffix != nullptr);
      if (suffix != nullptr) {
        CacheInteger(&context, suffix->hidden_suffix_bytes);
        CacheInteger(&context, suffix->hidden_stop_bytes);
        CacheInteger(&context, suffix->body_rule_id >= 0 ? local_rule(suffix->body_rule_id) : -1);
        CacheInteger(&context, suffix->marker_rule_id >= 0 ? local_rule(suffix->marker_rule_id) : -1);
      }
      // Dynamic string dispatch affects both the second-byte definite-accept
      // optimization and the fallback parser. Cache canonical transported
      // bytes, not grammar-global expression IDs. Token triggers and excludes
      // stay in the token-ID domain and are part of the same semantic key.
      const auto body = grammar->GetGrammarExpr(rule.body_expr_id);
      CacheInteger(&context, static_cast<int32_t>(body.type));
      if (body.type == Grammar::Impl::GrammarExprType::kTagDispatch) {
        const auto dispatch = grammar->GetTagDispatch(body);
        CacheInteger(&context, dispatch.loop_after_dispatch);
        CacheInteger(&context, dispatch.tag_rule_pairs.size());
        for (const auto& [tag, callee] : dispatch.tag_rule_pairs) {
          CacheInteger(&context, tag.size());
          context += tag;
          CacheInteger(&context, local_rule(callee));
        }
        CacheInteger(&context, dispatch.excludes.size());
        for (const auto& exclude : dispatch.excludes) {
          CacheInteger(&context, exclude.size());
          context += exclude;
        }
      } else if (body.type == Grammar::Impl::GrammarExprType::kTokenTagDispatch) {
        const auto dispatch = grammar->GetTokenTagDispatch(body);
        CacheInteger(&context, dispatch.loop_after_dispatch);
        CacheInteger(&context, dispatch.trigger_rule_pairs.size());
        for (const auto& [token_id, callee] : dispatch.trigger_rule_pairs) {
          CacheInteger(&context, token_id);
          CacheInteger(&context, local_rule(callee));
        }
        CacheInteger(&context, dispatch.excludes.size());
        for (int32_t token_id : dispatch.excludes) CacheInteger(&context, token_id);
      }
      // A missing lookahead differs from an initially completed observer.
      CacheInteger(&context, rule.lookahead_assertion_id != -1);
      if (rule.lookahead_assertion_id != -1) {
        const auto& observer =
            plan.observers.at(plan.observer_index.at(rule.lookahead_assertion_id));
        CacheInteger(&context, observer.initial_completed);
        CacheInteger(&context, observer.nodes.size());
        for (const auto& node : observer.nodes) {
          CacheInteger(&context, node.completed);
          CacheInteger(&context, node.edges.size());
          for (const auto& [byte, child] : node.edges) {
            CacheInteger(&context, byte);
            CacheInteger(&context, child);
          }
        }
      }
      std::string graph;
      // Ordered BFS renumbers states without sorting edges: native ordering
      // and known native observations are part of the consistency contract.
      for (size_t state_index = 0; state_index < states.size(); ++state_index) {
        int32_t state = states[state_index];
        CacheInteger(&graph, fsm.IsEndState(state));
        const auto edges = fsm.GetFsm().GetEdges(state);
        CacheInteger(&graph, edges.size());
        for (const auto& edge : edges) {
          auto [target, added] =
              state_ids.emplace(edge.target, static_cast<int32_t>(states.size()));
          if (added) states.push_back(edge.target);
          CacheInteger(&graph, edge.min);
          if (edge.IsRuleRef()) {
            CacheInteger(&graph, local_rule(edge.GetRefRuleId()));
          } else if (edge.IsRepeatRef()) {
            auto repeat = fsm.GetFsm().GetRepeatEdgeInfo(edge.GetAuxIndex());
            CacheInteger(&graph, local_rule(repeat.RuleId()));
            CacheInteger(&graph, repeat.Lower());
            CacheInteger(&graph, repeat.Upper());
          } else if (edge.IsToken() || edge.IsExcludeToken()) {
            const auto tokens = fsm.GetFsm().GetTokenEdgeInfo(edge.GetAuxIndex());
            CacheInteger(&graph, tokens.Count());
            for (int32_t i = 0; i < tokens.Count(); ++i) {
              CacheInteger(&graph, tokens.TokenIds()[i]);
            }
          } else {
            CacheInteger(&graph, edge.max);
          }
          CacheInteger(&graph, target->second);
        }
      }
      CacheInteger(&context, states.size());
      context += graph;
      if (rule_id == entry) result[entry].state_ids = std::move(state_ids);
    }
    // Contexts are immutable and shared by states. Neither a complete Grammar
    // digest nor unrelated plan intervals enter the key, allowing real reuse
    // across different schemas and arbitrary global rule/state numbering.
    result[entry].hash = std::hash<std::string>{}(context);
    result[entry].bytes = std::make_shared<const std::string>(std::move(context));
  }
  return result;
}

RuleLevelCache::ByteKey MakeByteRuleCacheKey(
    const ByteRuleCacheContext& context,
    const ByteCompilationPlan& plan,
    int32_t rule_id,
    int32_t state_id,
    bool is_root
) {
  std::string state;
  CacheInteger(&state, context.state_ids.at(state_id));
  CacheInteger(&state, is_root);
  // Remaining initial ParserState fields are fixed by the compilation entry
  // (no parent, zero token/string/repeat positions, and no budgets).
  const auto& interval = plan.GetIntervals(rule_id, state_id);
  CacheInteger(&state, interval.possible_token_num);
  CacheInteger(&state, interval.ranges.size());
  for (const auto& [begin, end] : interval.ranges) {
    CacheInteger(&state, begin);
    CacheInteger(&state, end);
  }
  return {context.bytes, context.hash, std::move(state)};
}

picojson::value ByteCompilationPlan::SerializeJSONValue() const {
  auto value = AutoSerializeJSONValue(*this);
  // Keep legacy plans byte-compatible when the corresponding feature is absent.
  if (utf8_start_bytes.empty()) value.get<picojson::object>().erase("utf8_start_bytes");
  if (lookahead_fsms.empty()) value.get<picojson::object>().erase("lookahead_fsms");
  if (observer_node_limit == 0) value.get<picojson::object>().erase("observer_node_limit");
  // Preserve the legacy transport byte-for-byte unless the newly admitted CFG
  // scope actually needs the sidecar. Old readers can still import every grammar
  // they previously supported; old non-tail diagnostics cannot enter strict mode.
  if (!RequiresStackContract(rule_calls)) {
    value.get<picojson::object>().erase("rule_calls");
    value.get<picojson::object>().erase("stack_observers");
  }
  return value;
}

std::string ByteCompilationPlan::SerializeJSON() const { return SerializeJSONValue().serialize(); }

std::shared_ptr<ByteCompilationPlan> ByteCompilationPlan::DeserializeJSON(const std::string& json) {
  Require(json.size() <= kMaxPlanBytes, "serialized plan exceeds 64 MiB");
  picojson::value value;
  if (auto error = ParseJSON(value, json); !error.empty()) {
    throw InvalidJSONError("Failed to parse mixed byte plan: " + error);
  }
  Require(value.is<picojson::object>(), "serialized plan must be an object");
  auto& object = value.get<picojson::object>();
  if (!object.count("utf8_start_bytes")) {
    object["utf8_start_bytes"] = picojson::value(picojson::array{});
  }
  if (!object.count("rule_calls")) {
    object["rule_calls"] = picojson::value(picojson::array{});
  }
  if (!object.count("stack_observers")) {
    object["stack_observers"] = picojson::value(picojson::array{});
  }
  if (!object.count("observer_node_limit")) {
    object["observer_node_limit"] = picojson::value(static_cast<int64_t>(0));
  }
  if (!object.count("lookahead_fsms")) {
    object["lookahead_fsms"] = picojson::value(picojson::array{});
  }
  auto result = std::make_shared<ByteCompilationPlan>();
  if (auto error = AutoDeserializeJSONValue(result.get(), value, "ByteCompilationPlan")) {
    std::visit([](const auto& value) { throw value; }, *error);
  }
  return result;
}
}  // namespace xgrammar
