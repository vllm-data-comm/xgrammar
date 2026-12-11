#ifndef XGRAMMAR_SUFFIX_ARRAY_DOMAIN_H_
#define XGRAMMAR_SUFFIX_ARRAY_DOMAIN_H_

// Internal P3d candidate. Not a public XGrammar API.

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "xgrammar/tokenizer_info.h"

namespace xgrammar {
namespace suffix_array_detail {

inline std::vector<int32_t> SuffixArrayIS(const std::vector<int32_t>& symbols, int32_t upper) {
  const int32_t n = static_cast<int32_t>(symbols.size());
  if (n == 0) return {};
  if (n == 1) return {0};
  if (n == 2) return symbols[0] < symbols[1] ? std::vector<int32_t>{0, 1}
                                             : std::vector<int32_t>{1, 0};
  std::vector<bool> is_s(n, false);
  for (int32_t i = n - 2; i >= 0; --i) {
    is_s[i] = symbols[i] == symbols[i + 1] ? is_s[i + 1] : symbols[i] < symbols[i + 1];
  }
  std::vector<int32_t> sum_l(static_cast<size_t>(upper) + 1, 0);
  std::vector<int32_t> sum_s(static_cast<size_t>(upper) + 1, 0);
  for (int32_t i = 0; i < n; ++i) {
    if (is_s[i]) {
      ++sum_l[static_cast<size_t>(symbols[i]) + 1];
    } else {
      ++sum_s[symbols[i]];
    }
  }
  for (int32_t byte = 0; byte <= upper; ++byte) {
    sum_s[byte] += sum_l[byte];
    if (byte < upper) sum_l[static_cast<size_t>(byte) + 1] += sum_s[byte];
  }
  std::vector<int32_t> sa(n);
  std::vector<int32_t> bucket(static_cast<size_t>(upper) + 1);
  auto induce = [&](const std::vector<int32_t>& ordered_lms) {
    std::fill(sa.begin(), sa.end(), -1);
    std::copy(sum_s.begin(), sum_s.end(), bucket.begin());
    for (int32_t pos : ordered_lms) sa[bucket[symbols[pos]]++] = pos;
    std::copy(sum_l.begin(), sum_l.end(), bucket.begin());
    sa[bucket[symbols[n - 1]]++] = n - 1;
    for (int32_t i = 0; i < n; ++i) {
      const int32_t pos = sa[i];
      if (pos > 0 && !is_s[pos - 1]) sa[bucket[symbols[pos - 1]]++] = pos - 1;
    }
    std::copy(sum_l.begin(), sum_l.end(), bucket.begin());
    for (int32_t i = n - 1; i >= 0; --i) {
      const int32_t pos = sa[i];
      if (pos > 0 && is_s[pos - 1]) sa[--bucket[static_cast<size_t>(symbols[pos - 1]) + 1]] = pos - 1;
    }
  };
  std::vector<int32_t> lms_map(static_cast<size_t>(n) + 1, -1);
  std::vector<int32_t> lms;
  for (int32_t i = 1; i < n; ++i) {
    if (!is_s[i - 1] && is_s[i]) {
      lms_map[i] = static_cast<int32_t>(lms.size());
      lms.push_back(i);
    }
  }
  induce(lms);
  const int32_t m = static_cast<int32_t>(lms.size());
  if (m == 0) return sa;
  std::vector<int32_t> sorted_lms;
  sorted_lms.reserve(static_cast<size_t>(m));
  for (int32_t pos : sa) {
    if (pos >= 0 && lms_map[pos] >= 0) sorted_lms.push_back(pos);
  }
  std::vector<int32_t> reduced(static_cast<size_t>(m), 0);
  int32_t reduced_upper = 0;
  auto segment_end = [&](int32_t pos) {
    const int32_t index = lms_map[pos];
    return index + 1 < m ? lms[static_cast<size_t>(index) + 1] : n - 1;
  };
  for (int32_t i = 1; i < m; ++i) {
    const int32_t left = sorted_lms[static_cast<size_t>(i) - 1];
    const int32_t right = sorted_lms[static_cast<size_t>(i)];
    const int32_t left_end = segment_end(left);
    const int32_t right_end = segment_end(right);
    bool same = left_end - left == right_end - right;
    if (same) {
      const int32_t length = left_end - left;
      for (int32_t j = 0; j <= length; ++j) {
        if (symbols[left + j] != symbols[right + j] || is_s[left + j] != is_s[right + j]) {
          same = false;
          break;
        }
      }
    }
    if (!same) ++reduced_upper;
    reduced[lms_map[right]] = reduced_upper;
  }
  const std::vector<int32_t> reduced_sa = SuffixArrayIS(reduced, reduced_upper);
  for (int32_t i = 0; i < m; ++i) sorted_lms[i] = lms[reduced_sa[i]];
  induce(sorted_lms);
  return sa;
}

class SuffixArrayDomain {
 public:
  static bool Supports(const TokenizerInfo& tokenizer) {
    int64_t total_bytes = 0;
    for (const auto& entry : tokenizer.GetSortedDecodedVocab()) {
      RequireInput(entry.second.size() <= 4096, "token exceeds the observer recursion depth limit");
      total_bytes += static_cast<int64_t>(entry.second.size());
    }
    return total_bytes <= 4000000;
  }

  explicit SuffixArrayDomain(const TokenizerInfo& tokenizer) {
    const auto profile_start = std::chrono::steady_clock::now();
    const auto& vocab = tokenizer.GetSortedDecodedVocab();
    size_t text_size = 1;
    total_bytes_ = 0;
    for (const auto& entry : vocab) {
      RequireInput(entry.second.size() <= 4096, "token exceeds the observer recursion depth limit");
      total_bytes_ += entry.second.size();
      text_size += entry.second.size() + 1;
    }
    RequireInput(total_bytes_ <= 4000000, "suffix array input exceeds the lazy-domain limit");
    RequireInput(text_size <= static_cast<size_t>(std::numeric_limits<int32_t>::max()),
                 "generalized suffix array exceeds integer indexing");
    text_.reserve(text_size);
    remaining_.reserve(text_size);
    for (const auto& entry : vocab) {
      const auto& token = entry.second;
      for (size_t index = 0; index < token.size(); ++index) {
        text_.push_back(static_cast<uint8_t>(token[index]) + 2);
        remaining_.push_back(static_cast<int32_t>(token.size() - index));
      }
      // A shared low-valued terminator keeps the integer alphabet compact.
      // remaining_ still caps every substring at its original token boundary.
      text_.push_back(1);
      remaining_.push_back(0);
    }
    text_.push_back(0);
    remaining_.push_back(0);
    suffix_positions_ = SuffixArrayIS(text_, 257);
    const int32_t n = static_cast<int32_t>(text_.size());
    std::vector<int32_t> rank(text_.size());
    for (int32_t i = 0; i < n; ++i) rank[suffix_positions_[i]] = i;
    std::vector<int32_t> lcp(text_.size(), 0);
    int32_t common = 0;
    for (int32_t i = 0; i < n; ++i) {
      const int32_t current_rank = rank[i];
      if (current_rank == 0) continue;
      const int32_t other = suffix_positions_[current_rank - 1];
      while (common < n - i && common < n - other && text_[i + common] == text_[other + common]) {
        ++common;
      }
      lcp[current_rank] = common;
      if (common > 0) --common;
    }
    int32_t output = 0;
    int64_t distinct = 0;
    for (int32_t r = 0; r < n; ++r) {
      const int32_t pos = suffix_positions_[r];
      const int32_t length = remaining_[pos];
      if (length == 0) continue;
      const int32_t shared = std::min(lcp[r], length);
      distinct += length - shared;
      suffix_positions_[output++] = pos;
    }
    RequireInput(static_cast<size_t>(output) == total_bytes_, "byte suffix count mismatch");
    suffix_positions_.resize(output);
    domain_nodes_ = distinct + 1;
    nodes_.push_back(Node{0, output, 0, false, {}});
    if (std::getenv("XGRAMMAR_P3D_PROFILE") != nullptr) {
      const double ms = std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - profile_start).count();
      std::fprintf(stderr,
                   "P3D_SA input_bytes=%zu text=%zu suffixes=%zu domain_nodes=%lld constructor_ms=%.6f\n",
                   total_bytes_, text_.size(), suffix_positions_.size(),
                   static_cast<long long>(domain_nodes_), ms);
    }
  }

  int64_t DomainNodes() const { return domain_nodes_; }
  size_t LazyNodes() const { return nodes_.size(); }

  std::vector<std::pair<uint8_t, int32_t>> Edges(int32_t state) const {
    const Node node = nodes_.at(state);
    if (node.expanded) return node.edges;
    std::vector<std::pair<uint8_t, int32_t>> result;
    int32_t cursor = node.begin;
    for (int32_t symbol = 2; symbol <= 257 && cursor < node.end; ++symbol) {
      auto begin = suffix_positions_.begin() + cursor;
      auto end = suffix_positions_.begin() + node.end;
      auto first = std::lower_bound(begin, end, symbol, [&](int32_t pos, int32_t value) {
        return text_[pos + node.depth] < value;
      });
      if (first == end) break;
      const int32_t actual = text_[*first + node.depth];
      if (actual > 257) break;
      cursor = static_cast<int32_t>(first - suffix_positions_.begin());
      if (actual != symbol) continue;
      auto last = std::upper_bound(first, end, symbol, [&](int32_t value, int32_t pos) {
        return value < text_[pos + node.depth];
      });
      const int32_t child_begin = cursor;
      const int32_t child_end = static_cast<int32_t>(last - suffix_positions_.begin());
      const int32_t child = static_cast<int32_t>(nodes_.size());
      nodes_.push_back(Node{child_begin, child_end, node.depth + 1, false, {}});
      RequireInput(nodes_.size() <= static_cast<size_t>(domain_nodes_),
                   "lazy suffix-array node expansion exceeds the exact domain count");
      result.emplace_back(static_cast<uint8_t>(symbol - 2), child);
      cursor = child_end;
    }
    nodes_[state].edges = result;
    nodes_[state].expanded = true;
    return result;
  }

 private:
  struct Node {
    int32_t begin;
    int32_t end;
    int32_t depth;
    bool expanded = false;
    std::vector<std::pair<uint8_t, int32_t>> edges;
  };

  static void RequireInput(bool condition, const char* message) {
    if (!condition) throw std::invalid_argument(std::string("mixed byte plan: ") + message);
  }

  std::vector<int32_t> text_;
  std::vector<int32_t> remaining_;
  std::vector<int32_t> suffix_positions_;
  size_t total_bytes_ = 0;
  int64_t domain_nodes_ = 1;
  mutable std::vector<Node> nodes_;
};

}  // namespace suffix_array_detail
}  // namespace xgrammar

#endif  // XGRAMMAR_SUFFIX_ARRAY_DOMAIN_H_
