/*!
 * Copyright (c) 2026 by Contributors
 * \file byte_compilation_plan.h
 * \brief Version-bound scheme-3 compiler sidecars; no inverse byte map is retained.
 */
#ifndef XGRAMMAR_BYTE_COMPILATION_PLAN_H_
#define XGRAMMAR_BYTE_COMPILATION_PLAN_H_

#include <bitset>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "earley_parser.h"
#include "grammar_functor.h"
#include "grammar_impl.h"
#include "support/json_serializer.h"
#include "xgrammar/tokenizer_info.h"

namespace xgrammar {

struct ByteIntervalPlan {
  int64_t rule_id = -1;
  int64_t state_id = -1;
  int64_t possible_token_num = 0;
  std::vector<std::pair<int64_t, int64_t>> ranges;
};

struct ByteObserverNode {
  bool completed = false;
  // target=-1 means native Advance returned false; a missing edge is a domain error.
  std::vector<std::pair<int64_t, int64_t>> edges;
};

struct ByteLookaheadObserver {
  int64_t lookahead_id = -1;
  bool initial_completed = false;
  std::vector<ByteObserverNode> nodes;
};

struct ByteLookaheadFSMPlan {
  int64_t lookahead_id = -1;
  CompactFSMWithStartEnd fsm;
};

// One physical RuleRef/RepeatRef edge. RuleRef resumes at edge.target; RepeatRef
// resumes at its source with an incremented repeat count and may then follow the
// edge target. These fields contain no byte labels and are conjugacy-invariant.
struct ByteRuleCallPlan {
  int64_t caller_rule_id = -1;
  int64_t source_state_id = -1;
  int64_t callee_rule_id = -1;
  int64_t edge_target_state_id = -1;
  int64_t return_state_id = -1;
  int64_t edge_kind = -2;
  int64_t repeat_lower = -1;
  int64_t repeat_upper = -1;
  bool nullable_callee = false;
  bool recursive = false;
  bool continuation_is_tail = false;
};

struct ByteParentLink {
  int64_t callee_rule_id = -1;
  ParserState parent_state;
};

// The exact parentless initial Earley row used by mask compilation. Non-root
// uncertainty is resolved later by GrammarMatcher's real parent stack; these
// observations prove the call/return ABI without adding a second runtime stack.
struct ByteStackObserver {
  int64_t rule_id = -1;
  int64_t state_id = -1;
  bool initial_completed = false;
  std::vector<ParserState> scanable_states;
  std::vector<ByteParentLink> parent_links;
};

struct ByteCompilationPlan {
  std::string format = "xgrammar-mixed-byte-plan-v1";
  int64_t vocab_size = 0;
  std::vector<int64_t> sorted_token_ids;
  std::vector<int64_t> trie_subtree_nodes_range;
  std::vector<int64_t> ascii_bytes;
  // Optional for legacy plans without character budgets. These are the images
  // of the 192 native non-continuation bytes, not an inverse byte permutation.
  std::vector<int64_t> utf8_start_bytes;
  std::vector<ByteIntervalPlan> intervals;
  std::vector<ByteLookaheadObserver> observers;
  std::vector<ByteLookaheadFSMPlan> lookahead_fsms;
  // Zero selects an eager plan. A positive budget marks observers for native
  // reconstruction from the receiving compiler's conjugated TokenizerInfo.
  int64_t observer_node_limit = 0;
  // In-memory plans compute both arrays eagerly. Serialization preserves the
  // legacy shape unless non-tail recursion requires this complete sidecar.
  std::vector<ByteRuleCallPlan> rule_calls;
  std::vector<ByteStackObserver> stack_observers;

  // Derived lookup data are deliberately not part of the transport representation.
  std::bitset<256> ascii_mask;
  std::optional<std::bitset<256>> utf8_start_mask;
  std::unordered_map<uint64_t, size_t> interval_index;
  std::unordered_map<int64_t, size_t> observer_index;
  std::unordered_map<uint64_t, size_t> stack_observer_index;

  void ValidateAndIndex(
      const Grammar& grammar, const TokenizerInfo& tokenizer, bool experimental_unproven = false
  );
  const ByteIntervalPlan& GetIntervals(int32_t rule_id, int32_t state_id) const;
  const ByteStackObserver& GetStackObserver(int32_t rule_id, int32_t state_id) const;
  bool HasStackContract() const { return !rule_calls.empty() || !stack_observers.empty(); }
  std::pair<bool, bool> Probe(
      int32_t lookahead_id, const std::string& token, const std::vector<bool>& end_positions
  ) const;
  picojson::value SerializeJSONValue() const;
  std::string SerializeJSON() const;
  static std::shared_ptr<ByteCompilationPlan> DeserializeJSON(const std::string& json);
};

// The explicit diagnostic mode skips only proven-scope gates. Structural safety
// and plan/tokenizer consistency remain mandatory; no semantic metadata is removed.
void ValidateOptimizedByteGrammar(const Grammar& grammar, bool experimental_unproven = false);
ByteCompilationPlan BuildByteCompilationPlan(
    const Grammar& grammar,
    const TokenizerInfo& tokenizer,
    int64_t max_observer_nodes,
    bool experimental_unproven = false,
    bool defer_observers = false
);
void BuildLookaheadObservers(
    const Grammar& grammar,
    const TokenizerInfo& tokenizer,
    int64_t max_observer_nodes,
    ByteCompilationPlan* plan,
    const std::vector<ByteLookaheadFSMPlan>* lookahead_fsms = nullptr
);
void MaterializeDeferredLookaheadObservers(
    const Grammar& grammar, const TokenizerInfo& tokenizer, ByteCompilationPlan* plan
);

// Internal exhaustive oracle for C++ tests; not part of the public XGrammar API.
void ValidateGeneralizedSuffixDomainTransitionsForTesting(const TokenizerInfo& tokenizer);
void ValidateSuffixArrayDomainTransitionsForTesting(const TokenizerInfo& tokenizer);

// Return whether a nested root can inherit a real byte continuation. Pure tail
// recursion and unrelated recursive subrules do not weaken root-only masks.
bool RootNeedsParentlessMask(const Grammar& grammar);

// Build each dependency-closed rule context once. Global rule/state numbers,
// source AST text and unrelated rules are excluded so different grammars can
// actually share an identical subrule. A state suffix adds the entry role and
// its native candidate events. Call only after ValidateAndIndex has completed.
struct ByteRuleCacheContext {
  std::shared_ptr<const std::string> bytes;
  uint64_t hash;
  std::unordered_map<int32_t, int32_t> state_ids;
};
std::vector<ByteRuleCacheContext> BuildByteRuleCacheContexts(
    const Grammar& grammar, const ByteCompilationPlan& plan
);
RuleLevelCache::ByteKey MakeByteRuleCacheKey(
    const ByteRuleCacheContext& context,
    const ByteCompilationPlan& plan,
    int32_t rule_id,
    int32_t state_id,
    bool is_root
);

XGRAMMAR_MEMBER_TABLE(
    ByteIntervalPlan,
    "rule_id",
    &ByteIntervalPlan::rule_id,
    "state_id",
    &ByteIntervalPlan::state_id,
    "possible_token_num",
    &ByteIntervalPlan::possible_token_num,
    "ranges",
    &ByteIntervalPlan::ranges
);
XGRAMMAR_MEMBER_TABLE(
    ByteObserverNode, "completed", &ByteObserverNode::completed, "edges", &ByteObserverNode::edges
);
XGRAMMAR_MEMBER_TABLE(
    ByteLookaheadObserver,
    "lookahead_id",
    &ByteLookaheadObserver::lookahead_id,
    "initial_completed",
    &ByteLookaheadObserver::initial_completed,
    "nodes",
    &ByteLookaheadObserver::nodes
);
XGRAMMAR_MEMBER_TABLE(
    ByteLookaheadFSMPlan,
    "lookahead_id",
    &ByteLookaheadFSMPlan::lookahead_id,
    "fsm",
    &ByteLookaheadFSMPlan::fsm
);
XGRAMMAR_MEMBER_TABLE(
    ByteRuleCallPlan,
    "caller_rule_id",
    &ByteRuleCallPlan::caller_rule_id,
    "source_state_id",
    &ByteRuleCallPlan::source_state_id,
    "callee_rule_id",
    &ByteRuleCallPlan::callee_rule_id,
    "edge_target_state_id",
    &ByteRuleCallPlan::edge_target_state_id,
    "return_state_id",
    &ByteRuleCallPlan::return_state_id,
    "edge_kind",
    &ByteRuleCallPlan::edge_kind,
    "repeat_lower",
    &ByteRuleCallPlan::repeat_lower,
    "repeat_upper",
    &ByteRuleCallPlan::repeat_upper,
    "nullable_callee",
    &ByteRuleCallPlan::nullable_callee,
    "recursive",
    &ByteRuleCallPlan::recursive,
    "continuation_is_tail",
    &ByteRuleCallPlan::continuation_is_tail
);
XGRAMMAR_MEMBER_TABLE(
    ByteParentLink,
    "callee_rule_id",
    &ByteParentLink::callee_rule_id,
    "parent_state",
    &ByteParentLink::parent_state
);
XGRAMMAR_MEMBER_TABLE(
    ByteStackObserver,
    "rule_id",
    &ByteStackObserver::rule_id,
    "state_id",
    &ByteStackObserver::state_id,
    "initial_completed",
    &ByteStackObserver::initial_completed,
    "scanable_states",
    &ByteStackObserver::scanable_states,
    "parent_links",
    &ByteStackObserver::parent_links
);
XGRAMMAR_MEMBER_TABLE(
    ByteCompilationPlan,
    "format",
    &ByteCompilationPlan::format,
    "vocab_size",
    &ByteCompilationPlan::vocab_size,
    "sorted_token_ids",
    &ByteCompilationPlan::sorted_token_ids,
    "trie_subtree_nodes_range",
    &ByteCompilationPlan::trie_subtree_nodes_range,
    "ascii_bytes",
    &ByteCompilationPlan::ascii_bytes,
    "utf8_start_bytes",
    &ByteCompilationPlan::utf8_start_bytes,
    "intervals",
    &ByteCompilationPlan::intervals,
    "observers",
    &ByteCompilationPlan::observers,
    "lookahead_fsms",
    &ByteCompilationPlan::lookahead_fsms,
    "observer_node_limit",
    &ByteCompilationPlan::observer_node_limit,
    "rule_calls",
    &ByteCompilationPlan::rule_calls,
    "stack_observers",
    &ByteCompilationPlan::stack_observers
);

}  // namespace xgrammar
#endif  // XGRAMMAR_BYTE_COMPILATION_PLAN_H_
