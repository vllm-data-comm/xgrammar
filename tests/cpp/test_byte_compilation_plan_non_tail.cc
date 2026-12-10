#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "byte_compilation_plan.h"
#include "compiled_grammar_impl.h"
#include "grammar_functor.h"
#include "test_utils.h"
#include "xgrammar/grammar.h"
#include "xgrammar/tokenizer_info.h"

namespace xgrammar {
namespace {

TokenizerInfo NonTailTokenizer() {
  return TokenizerInfo(
      std::vector<std::string>{"a", "b", "c", "cb", "cbb", "cdx", "<eos>"},
      VocabType::RAW,
      std::nullopt,
      std::vector<int32_t>{6}
  );
}

TEST(ByteCompilationPlanNonTail, ContractTransportAndCacheABI) {
  const auto tokenizer = NonTailTokenizer();
  const auto grammar = GrammarOptimizer::Apply(
      Grammar::FromEBNF("root ::= \"a\" root \"b\" | \"c\"")
  );
  const auto plan = BuildByteCompilationPlan(grammar, tokenizer, 100000, false);
  ASSERT_TRUE(plan.HasStackContract());
  EXPECT_TRUE(RootNeedsParentlessMask(grammar));
  const auto tail_root = GrammarOptimizer::Apply(
      Grammar::FromEBNF("root ::= \"a\" root | \"a\"")
  );
  EXPECT_FALSE(RootNeedsParentlessMask(tail_root));
  const auto unrelated_non_tail = GrammarOptimizer::Apply(Grammar::FromEBNF(
      "root ::= \"a\" root | other\nother ::= \"b\" other \"c\" | \"d\""
  ));
  EXPECT_FALSE(RootNeedsParentlessMask(unrelated_non_tail));
  ASSERT_EQ(plan.rule_calls.size(), 1);
  EXPECT_TRUE(plan.rule_calls[0].recursive);
  EXPECT_FALSE(plan.rule_calls[0].continuation_is_tail);
  EXPECT_EQ(plan.rule_calls[0].return_state_id, plan.rule_calls[0].edge_target_state_id);
  ASSERT_FALSE(plan.stack_observers.empty());
  EXPECT_NE(plan.SerializeJSON().find("rule_calls"), std::string::npos);
  EXPECT_NE(plan.SerializeJSON().find("stack_observers"), std::string::npos);

  auto restored = ByteCompilationPlan::DeserializeJSON(plan.SerializeJSON());
  ASSERT_NO_THROW(restored->ValidateAndIndex(grammar, tokenizer, false));

  auto missing = ByteCompilationPlan::DeserializeJSON(plan.SerializeJSON());
  missing->rule_calls.clear();
  missing->stack_observers.clear();
  XGRAMMAR_EXPECT_THROW(
      missing->ValidateAndIndex(grammar, tokenizer, false),
      std::invalid_argument,
      "non-tail recursion requires complete"
  );

  auto wrong_continuation = ByteCompilationPlan::DeserializeJSON(plan.SerializeJSON());
  ++wrong_continuation->rule_calls[0].return_state_id;
  XGRAMMAR_EXPECT_THROW(
      wrong_continuation->ValidateAndIndex(grammar, tokenizer, false),
      std::invalid_argument,
      "rule-call/return contract mismatch"
  );

  auto wrong_observer = ByteCompilationPlan::DeserializeJSON(plan.SerializeJSON());
  ++wrong_observer->stack_observers[0].scanable_states[0].element_id;
  XGRAMMAR_EXPECT_THROW(
      wrong_observer->ValidateAndIndex(grammar, tokenizer, false),
      std::invalid_argument,
      "initial-stack/return-link mismatch"
  );

  // Existing strict regular artifacts retain their old v1 shape: the new
  // fields are emitted only for the newly admitted non-tail CFG scope.
  const auto regular = GrammarOptimizer::Apply(Grammar::FromEBNF("root ::= [a-c]+"));
  const auto regular_plan = BuildByteCompilationPlan(regular, tokenizer, 100000, false);
  // In-memory observers may be computed eagerly; legacy transport omits them.
  EXPECT_EQ(regular_plan.SerializeJSON().find("rule_calls"), std::string::npos);
  EXPECT_EQ(regular_plan.SerializeJSON().find("stack_observers"), std::string::npos);
  auto legacy_regular = ByteCompilationPlan::DeserializeJSON(regular_plan.SerializeJSON());
  ASSERT_NO_THROW(legacy_regular->ValidateAndIndex(regular, tokenizer, false));

  const auto contexts = BuildByteRuleCacheContexts(grammar, plan);
  const auto& interval = plan.intervals.front();
  const auto nested_key = MakeByteRuleCacheKey(
      contexts[interval.rule_id], plan, interval.rule_id, interval.state_id, false
  );
  const auto root_key = MakeByteRuleCacheKey(
      contexts[interval.rule_id], plan, interval.rule_id, interval.state_id, true
  );
  EXPECT_NE(nested_key.state, root_key.state);
  ASSERT_NE(nested_key.context->find("scheme3-final-state-cache-v2"), std::string::npos);

  // Emulate the old context ABI with the identical grammar/state/interval. A
  // live cache must not return a v2 mask through the old key or vice versa.
  auto legacy_context = contexts[interval.rule_id];
  std::string legacy_bytes = *nested_key.context;
  const auto abi_pos = legacy_bytes.find("scheme3-final-state-cache-v2");
  legacy_bytes.replace(
      abi_pos,
      std::string("scheme3-final-state-cache-v2").size(),
      "scheme3-final-state-cache-v1"
  );
  legacy_context.bytes = std::make_shared<const std::string>(legacy_bytes);
  legacy_context.hash = std::hash<std::string>{}(legacy_bytes);
  const auto legacy_key = MakeByteRuleCacheKey(
      legacy_context, plan, interval.rule_id, interval.state_id, false
  );
  EXPECT_EQ(nested_key.state, legacy_key.state);
  EXPECT_NE(*nested_key.context, *legacy_key.context);

  RuleLevelCache cache;
  AdaptiveTokenMask mask(
      tokenizer.GetVocabSize(), tokenizer.GetSortedDecodedVocab(), {0}, {}, {}
  );
  ASSERT_TRUE(cache.AddByteCache(nested_key, mask));
  EXPECT_TRUE(cache.GetByteCache(nested_key).has_value());
  EXPECT_FALSE(cache.GetByteCache(legacy_key).has_value());
}

}  // namespace
}  // namespace xgrammar
