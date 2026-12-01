#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace gamex {

// Точне ціле (до 64 біт) або дійсне. Формули M1..M4 і вирази пошуку
// тримають цілі поза 2^53 без округлення до double.
struct ExprNumber {
  double real = 0;
  bool exact = false;
  bool is_signed = true;
  std::uint64_t bits = 0;

  ExprNumber() = default;
  ExprNumber(std::int64_t value);
  explicit ExprNumber(double value);

  static ExprNumber from_int(std::int64_t value);
  static ExprNumber from_uint(std::uint64_t value);

  std::int64_t signed_bits() const { return static_cast<std::int64_t>(bits); }
};

using ExprVars = std::unordered_map<std::string, ExprNumber>;

bool looks_like_expression(std::string_view text);

// real_division: true — 5/2 = 2.5; false — цілочисельне ділення 5/2 = 2.
std::optional<ExprNumber> eval_expr(std::string_view text, const ExprVars &vars,
                                    bool real_division, std::string *error);

// Цілий результат. Ділення цілих — до нуля. NOT — логічне, ~ — побітове.
std::optional<std::int64_t> eval_i64(std::string_view text,
                                     const ExprVars &vars, std::string *error);

// Дробовий результат; для чисто цілих виразів теж працює.
std::optional<double> eval_f64(std::string_view text, const ExprVars &vars,
                               std::string *error);

// Логічний вираз для відсіву по знімках: (M1<>M2)and(M1=M3). 0 = false, інакше
// true.
std::optional<bool> eval_bool(std::string_view text, const ExprVars &vars,
                              std::string *error);

} // namespace gamex
