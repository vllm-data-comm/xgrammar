#include <gtest/gtest.h>
#include <xgrammar/compiler.h>
#include <xgrammar/matcher.h>
#include <xgrammar/tokenizer_info.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

xgrammar::TokenizerInfo CRTokenizerInfo() {
  return xgrammar::TokenizerInfo(
      {"\r", "\r\n", "\r\r\n", "</s>"}, xgrammar::VocabType::RAW, 4, std::vector<int32_t>{3}
  );
}

}  // namespace

TEST(XGrammarTokenizerInfoTest, NonPrefixSubstringIsOutsideTrieSubtree) {
  const auto tokenizer_info = CRTokenizerInfo();
  const auto& vocab = tokenizer_info.GetSortedDecodedVocab();
  const auto& subtree_range = tokenizer_info.GetTrieSubtreeNodesRange();
  ASSERT_EQ(vocab.size(), 3);
  ASSERT_EQ(vocab[1].second, "\r\n");
  ASSERT_EQ(vocab[2].second, "\r\r\n");
  EXPECT_EQ(subtree_range[1], 2);
}

TEST(XGrammarTokenizerInfoTest, NonPrefixSubstringStaysAcceptedInBitmask) {
  const auto tokenizer_info = CRTokenizerInfo();
  xgrammar::GrammarCompiler compiler(tokenizer_info, 1, false);
  const auto compiled = compiler.CompileGrammar(R"(root ::= "\r\r\n")");
  xgrammar::GrammarMatcher matcher(compiled, std::nullopt, true);
  std::vector<int32_t> bitmask_data(xgrammar::GetBitmaskSize(4));
  int64_t shape = bitmask_data.size();
  DLTensor bitmask{};
  bitmask.data = bitmask_data.data();
  bitmask.device = {kDLCPU, 0};
  bitmask.ndim = 1;
  bitmask.dtype = xgrammar::GetBitmaskDLType();
  bitmask.shape = &shape;
  matcher.FillNextTokenBitmask(&bitmask);

  EXPECT_TRUE(bitmask_data[0] & (1 << 0));
  EXPECT_FALSE(bitmask_data[0] & (1 << 1));
  EXPECT_TRUE(bitmask_data[0] & (1 << 2));
  EXPECT_TRUE(matcher.AcceptToken(2));
  EXPECT_TRUE(matcher.IsTerminated());
}
