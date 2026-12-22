#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "models/basic_types.hpp"

namespace stockex::book {

using models::Price;

template <std::int64_t MaxUsd = 200'000> struct NasdaqGrid {
  static_assert(MaxUsd >= 1, "the grid must reach at least $1");
  static constexpr Price kDollar = 1'000'000'000;
  static constexpr Price kSubDollarStep = 100'000;
  static constexpr Price kPennyStep = 10'000'000;
  static constexpr std::size_t kSubDollarTicks = kDollar / kSubDollarStep;
  static constexpr Price kMaxPrice = Price{MaxUsd} * kDollar;
  static constexpr std::size_t kTicks =
      kSubDollarTicks + static_cast<std::size_t>((kMaxPrice - kDollar) / kPennyStep) + 1;
  static constexpr std::size_t npos = ~std::size_t{0}; 

  [[nodiscard]] static constexpr auto onGrid(Price p) noexcept -> bool {
    if (p < 0 || p > kMaxPrice)
      return false;
    return p < kDollar ? p % kSubDollarStep == 0 : (p - kDollar) % kPennyStep == 0;
  }

  [[nodiscard]] static constexpr auto tick(Price p) noexcept -> std::size_t {
    return p < kDollar ? static_cast<std::size_t>(p / kSubDollarStep)
                       : kSubDollarTicks + static_cast<std::size_t>((p - kDollar) / kPennyStep);
  }
  [[nodiscard]] static constexpr auto price(std::size_t t) noexcept -> Price {
    return t < kSubDollarTicks ? static_cast<Price>(t) * kSubDollarStep
                               : kDollar + static_cast<Price>(t - kSubDollarTicks) * kPennyStep;
  }
  [[nodiscard]] static constexpr auto floorTick(Price p) noexcept -> std::size_t {
    if (p >= kMaxPrice)
      return kTicks - 1;
    return p < kDollar ? static_cast<std::size_t>(p / kSubDollarStep)
                       : kSubDollarTicks + static_cast<std::size_t>((p - kDollar) / kPennyStep);
  }

  [[nodiscard]] static constexpr auto firstTickAbove(Price p) noexcept -> std::size_t {
    if (p < 0)
      return 0;
    const std::size_t t = floorTick(p) + 1;
    return t < kTicks && p < kMaxPrice ? t : npos;
  }

  [[nodiscard]] static constexpr auto lastTickBelow(Price p) noexcept -> std::size_t {
    if (p <= 0)
      return npos;
    const std::size_t t = floorTick(p);
    if (price(t) < p)
      return t;
    return t == 0 ? npos : t - 1;
  }
};


class TickBitmap {
public:
  static constexpr std::size_t npos = ~std::size_t{0};

  explicit TickBitmap(std::size_t bits) : bits_{bits} {
    std::size_t n = bits;
    std::size_t total = 0;
    do {
      n = (n + 63) / 64;
      words_[levels_++] = n;
      total += n;
    } while (n > 1);
    storage_.assign(total, 0);
    std::size_t off = 0;
    for (int l = 0; l < levels_; ++l) {
      level_[l] = storage_.data() + off;
      off += words_[l];
    }
  }

  TickBitmap(const TickBitmap&) = delete;
  TickBitmap& operator=(const TickBitmap&) = delete;
  TickBitmap(TickBitmap&&) = default;     
  TickBitmap& operator=(TickBitmap&&) = default;

  [[nodiscard]] auto size() const noexcept -> std::size_t { return bits_; }
  [[nodiscard]] auto test(std::size_t i) const noexcept -> bool { return (level_[0][i >> 6] >> (i & 63)) & 1; }

  auto set(std::size_t i) noexcept -> void {
    for (int l = 0; l < levels_; ++l) {
      std::uint64_t &w = level_[l][i >> 6];
      const bool wasEmpty = w == 0;
      w |= std::uint64_t{1} << (i & 63);
      if (!wasEmpty)
        return;
      i >>= 6; 
    }
  }

  auto clear(std::size_t i) noexcept -> void {
    for (int l = 0; l < levels_; ++l) {
      std::uint64_t &w = level_[l][i >> 6];
      w &= ~(std::uint64_t{1} << (i & 63));
      if (w != 0)
        return;
      i >>= 6;
    }
  }

  [[nodiscard]] auto nextAtOrAbove(std::size_t i) const noexcept -> std::size_t {
    if (i >= bits_)
      return npos;
    int l = 0;
    for (;;) {
      const std::size_t w = i >> 6;
      const std::uint64_t word = level_[l][w] & (~std::uint64_t{0} << (i & 63));
      if (word) {
        i = (w << 6) | static_cast<std::size_t>(std::countr_zero(word));
        break;
      }
      if (++l == levels_)
        return npos;
      i = w + 1;
      if (i >= words_[l - 1])
        return npos;
    }
    while (l > 0) {
      --l;
      i = (i << 6) | static_cast<std::size_t>(std::countr_zero(level_[l][i]));
    }
    return i;
  }

  [[nodiscard]] auto prevAtOrBelow(std::size_t i) const noexcept -> std::size_t {
    if (bits_ == 0)
      return npos;
    if (i >= bits_)
      i = bits_ - 1;
    int l = 0;
    for (;;) {
      const std::size_t w = i >> 6;
      const unsigned b = static_cast<unsigned>(i & 63);
      const std::uint64_t mask = b == 63 ? ~std::uint64_t{0} : (std::uint64_t{2} << b) - 1;
      const std::uint64_t word = level_[l][w] & mask;
      if (word) {
        i = (w << 6) | static_cast<std::size_t>(63 - std::countl_zero(word));
        break;
      }
      if (w == 0 || ++l == levels_)
        return npos;
      i = w - 1;
    }
    while (l > 0) {
      --l;
      i = (i << 6) | static_cast<std::size_t>(63 - std::countl_zero(level_[l][i]));
    }
    return i;
  }

private:
  static constexpr int kMaxLevels = 8;
  std::size_t bits_;
  int levels_{0};
  std::array<std::size_t, kMaxLevels> words_{};
  std::array<std::uint64_t *, kMaxLevels> level_{};
  std::vector<std::uint64_t> storage_;
};

} // namespace stockex::book
