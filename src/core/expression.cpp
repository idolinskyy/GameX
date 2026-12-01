#include "core/expression.hpp"

#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>

namespace gamex {
namespace {

const ExprNumber* lookup_var(const ExprVars* vars, std::string_view name) {
    if (vars == nullptr) {
        return nullptr;
    }
    for (const auto& entry : *vars) {
        if (entry.first.size() != name.size()) {
            continue;
        }
        bool same = true;
        for (std::size_t i = 0; i < name.size(); ++i) {
            const auto a = static_cast<unsigned char>(entry.first[i]);
            const auto b = static_cast<unsigned char>(name[i]);
            if (std::toupper(a) != std::toupper(b)) {
                same = false;
                break;
            }
        }
        if (same) {
            return &entry.second;
        }
    }
    return nullptr;
}

__extension__ typedef __int128 wide_int;
__extension__ typedef unsigned __int128 uwide_int;

wide_int as_wide(const ExprNumber& number) {
    if (!number.exact) {
        return 0;
    }
    if (number.is_signed) {
        return static_cast<wide_int>(number.signed_bits());
    }
    return static_cast<wide_int>(number.bits);
}

bool fits_signed64(wide_int value) {
    return value >= static_cast<wide_int>(std::numeric_limits<std::int64_t>::min()) &&
           value <= static_cast<wide_int>(std::numeric_limits<std::int64_t>::max());
}

bool fits_unsigned64(wide_int value) {
    return value >= 0 &&
           value <= static_cast<wide_int>(std::numeric_limits<std::uint64_t>::max());
}

ExprNumber from_wide(wide_int value) {
    if (fits_signed64(value)) {
        return ExprNumber::from_int(static_cast<std::int64_t>(value));
    }
    if (fits_unsigned64(value)) {
        return ExprNumber::from_uint(static_cast<std::uint64_t>(value));
    }
    return {};
}

bool mul_wide(wide_int left, wide_int right, wide_int& out) {
    if (left == 0 || right == 0) {
        out = 0;
        return true;
    }
    const bool negative = (left < 0) != (right < 0);
    const auto magnitude = [](wide_int value) -> uwide_int {
        if (value >= 0) {
            return static_cast<uwide_int>(value);
        }
        return static_cast<uwide_int>(-value);
    };
    const uwide_int a = magnitude(left);
    const uwide_int b = magnitude(right);
    if (b != 0 && a > (~static_cast<uwide_int>(0)) / b) {
        return false;
    }
    const uwide_int product = a * b;
    if (!negative) {
        if (!fits_unsigned64(static_cast<wide_int>(product)) &&
            !fits_signed64(static_cast<wide_int>(product))) {
            return false;
        }
        out = static_cast<wide_int>(product);
        return true;
    }
    if (product > static_cast<uwide_int>(std::numeric_limits<std::uint64_t>::max())) {
        return false;
    }
    out = -static_cast<wide_int>(product);
    return fits_signed64(out);
}

bool is_exponent_sign(std::string_view text, std::size_t index) {
    if (index >= text.size()) {
        return false;
    }
    const char sign = text[index];
    if (sign != '+' && sign != '-') {
        return false;
    }
    std::size_t cursor = index;
    while (cursor > 0 &&
           std::isspace(static_cast<unsigned char>(text[cursor - 1]))) {
        --cursor;
    }
    if (cursor == 0) {
        return false;
    }
    const char marker = text[cursor - 1];
    if (marker != 'e' && marker != 'E') {
        return false;
    }
    if (cursor < 2) {
        return false;
    }
    const unsigned char prev = static_cast<unsigned char>(text[cursor - 2]);
    return std::isdigit(prev) != 0 || text[cursor - 2] == '.' || text[cursor - 2] == ',';
}

struct Parser {
    std::string_view text;
    std::size_t pos = 0;
    const ExprVars* vars = nullptr;
    std::string* error = nullptr;
    bool real_division = false;
    bool ok = true;

    void fail(std::string_view message) {
        ok = false;
        if (error != nullptr && error->empty()) {
            *error = std::string(message);
        }
    }

    void skip() {
        while (pos < text.size() &&
               std::isspace(static_cast<unsigned char>(text[pos]))) {
            ++pos;
        }
    }

    bool match_token(std::string_view token) {
        skip();
        if (text.substr(pos, token.size()) != token) {
            return false;
        }
        pos += token.size();
        return true;
    }

    bool match_word(std::string_view word) {
        skip();
        if (pos + word.size() > text.size()) {
            return false;
        }
        for (std::size_t i = 0; i < word.size(); ++i) {
            const auto a = static_cast<unsigned char>(text[pos + i]);
            const auto b = static_cast<unsigned char>(word[i]);
            if (std::toupper(a) != std::toupper(b)) {
                return false;
            }
        }
        const std::size_t next = pos + word.size();
        if (next < text.size()) {
            const unsigned char ch = static_cast<unsigned char>(text[next]);
            if (std::isalnum(ch) != 0 || ch == '_') {
                return false;
            }
        }
        pos = next;
        return true;
    }

    bool match_char(char ch) {
        skip();
        if (pos < text.size() && text[pos] == ch) {
            ++pos;
            return true;
        }
        return false;
    }

    ExprNumber require_exact(const ExprNumber& number, std::string_view what) {
        if (!ok) {
            return {};
        }
        if (!number.exact) {
            fail(std::string(what) + " потребує цілого числа");
            return {};
        }
        return number;
    }

    ExprNumber make_bits(std::uint64_t bits, bool prefer_unsigned) {
        if (prefer_unsigned) {
            if (bits <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
                return ExprNumber::from_int(static_cast<std::int64_t>(bits));
            }
            return ExprNumber::from_uint(bits);
        }
        return ExprNumber::from_int(static_cast<std::int64_t>(bits));
    }

    ExprNumber parse_number() {
        const std::size_t begin = pos;
        if (text.substr(pos, 2) == "0x" || text.substr(pos, 2) == "0X") {
            pos += 2;
            const std::size_t digits = pos;
            while (pos < text.size() &&
                   std::isxdigit(static_cast<unsigned char>(text[pos]))) {
                ++pos;
            }
            if (pos == digits) {
                fail("Некоректне hex-число");
                return {};
            }
            return integer_token(text.substr(digits, pos - digits), 16);
        }

        while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
            ++pos;
        }
        bool fractional = false;
        if (pos < text.size() && (text[pos] == '.' || text[pos] == ',')) {
            fractional = true;
            ++pos;
            while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos]))) {
                ++pos;
            }
        }
        if (!fractional && pos < text.size() && (text[pos] == 'h' || text[pos] == 'H')) {
            const auto digits = text.substr(begin, pos - begin);
            ++pos;
            return integer_token(digits, 16);
        }
        bool exponent = false;
        if (pos < text.size() && (text[pos] == 'e' || text[pos] == 'E')) {
            const std::size_t mark = pos;
            ++pos;
            if (pos < text.size() && (text[pos] == '+' || text[pos] == '-')) {
                ++pos;
            }
            if (pos >= text.size() || std::isdigit(static_cast<unsigned char>(text[pos])) == 0) {
                pos = mark;
            } else {
                exponent = true;
                while (pos < text.size() &&
                       std::isdigit(static_cast<unsigned char>(text[pos]))) {
                    ++pos;
                }
            }
        }
        if (!fractional && !exponent) {
            return integer_token(text.substr(begin, pos - begin), 10);
        }
        std::string token(text.substr(begin, pos - begin));
        for (char& ch : token) {
            if (ch == ',') {
                ch = '.';
            }
        }
        double value = 0;
        const auto parsed = std::from_chars(token.data(), token.data() + token.size(), value);
        if (parsed.ec != std::errc{} || parsed.ptr != token.data() + token.size() ||
            !std::isfinite(value)) {
            fail("Некоректне число");
            return {};
        }
        std::int64_t as_int = 0;
        if (value >= static_cast<double>(std::numeric_limits<std::int64_t>::min()) &&
            value < 9223372036854775808.0) {
            as_int = static_cast<std::int64_t>(value);
            if (static_cast<double>(as_int) == value) {
                return ExprNumber::from_int(as_int);
            }
        }
        ExprNumber number;
        number.real = value;
        return number;
    }

    ExprNumber integer_token(std::string_view digits, int base) {
        if (digits.empty()) {
            fail("Некоректне число");
            return {};
        }
        std::int64_t signed_value = 0;
        const auto signed_parsed = std::from_chars(digits.data(), digits.data() + digits.size(),
                                                   signed_value, base);
        if (signed_parsed.ec == std::errc{} &&
            signed_parsed.ptr == digits.data() + digits.size()) {
            return ExprNumber::from_int(signed_value);
        }
        std::uint64_t unsigned_value = 0;
        const auto unsigned_parsed = std::from_chars(
            digits.data(), digits.data() + digits.size(), unsigned_value, base);
        if (unsigned_parsed.ec == std::errc{} &&
            unsigned_parsed.ptr == digits.data() + digits.size()) {
            return ExprNumber::from_uint(unsigned_value);
        }
        fail("Число поза діапазоном");
        return {};
    }

    ExprNumber parse_primary() {
        skip();
        if (!ok) {
            return {};
        }
        if (match_char('(')) {
            const ExprNumber value = parse_or();
            if (!match_char(')')) {
                fail("Очікувалась ')'");
            }
            return value;
        }
        if (match_word("NOT")) {
            const ExprNumber value = parse_primary();
            if (!ok) {
                return {};
            }
            const bool truth = value.exact ? value.bits != 0 : value.real != 0.0;
            return ExprNumber::from_int(truth ? 0 : 1);
        }
        if (match_char('~')) {
            const ExprNumber value = require_exact(parse_primary(), "Побітове NOT");
            if (!ok) {
                return {};
            }
            return make_bits(~value.bits, !value.is_signed);
        }
        if (match_char('+')) {
            return parse_primary();
        }
        if (match_char('-')) {
            const ExprNumber value = parse_primary();
            if (!ok) {
                return {};
            }
            if (value.exact) {
                const ExprNumber negated = from_wide(-as_wide(value));
                if (!negated.exact) {
                    fail("Переповнення");
                    return {};
                }
                return negated;
            }
            return ExprNumber(-value.real);
        }
        if (pos < text.size() &&
            (std::isalpha(static_cast<unsigned char>(text[pos])) != 0 || text[pos] == '_')) {
            const std::size_t begin = pos;
            while (pos < text.size()) {
                const unsigned char ch = static_cast<unsigned char>(text[pos]);
                if (std::isalnum(ch) == 0 && ch != '_') {
                    break;
                }
                ++pos;
            }
            const auto name = text.substr(begin, pos - begin);
            if (const ExprNumber* variable = lookup_var(vars, name)) {
                return *variable;
            }
            fail("Невідома змінна: " + std::string(name));
            return {};
        }
        if (pos >= text.size() ||
            (std::isdigit(static_cast<unsigned char>(text[pos])) == 0 && text[pos] != '.')) {
            fail("Очікувалось число");
            return {};
        }
        return parse_number();
    }

    ExprNumber parse_mul() {
        ExprNumber left = parse_primary();
        for (;;) {
            skip();
            if (match_char('*')) {
                left = arith(left, parse_primary(), '*');
            } else if (match_char('/')) {
                left = arith(left, parse_primary(), '/');
            } else if (match_word("MOD") || match_char('%')) {
                left = arith(left, parse_primary(), '%');
            } else {
                break;
            }
        }
        return left;
    }

    ExprNumber parse_add() {
        ExprNumber left = parse_mul();
        for (;;) {
            skip();
            if (match_char('+')) {
                left = arith(left, parse_mul(), '+');
            } else if (match_char('-')) {
                left = arith(left, parse_mul(), '-');
            } else {
                break;
            }
        }
        return left;
    }

    ExprNumber arith(const ExprNumber& left, const ExprNumber& right, char op) {
        if (!ok) {
            return {};
        }
        if (left.exact && right.exact && (op != '/' || !real_division)) {
            const wide_int a = as_wide(left);
            const wide_int b = as_wide(right);
            wide_int combined = 0;
            if (op == '+') {
                combined = a + b;
            } else if (op == '-') {
                combined = a - b;
            } else if (op == '*') {
                if (!mul_wide(a, b, combined)) {
                    fail("Переповнення");
                    return {};
                }
            } else if (op == '/' || op == '%') {
                if (b == 0) {
                    fail(op == '/' ? "Ділення на нуль" : "MOD на нуль");
                    return {};
                }
                if (op == '/' && real_division && a % b != 0) {
                    // Точне ділення лишається цілим; інакше — нижче, у double.
                } else if (op == '/') {
                    combined = a / b;
                } else {
                    combined = a % b;
                }
                if (!(op == '/' && real_division && a % b != 0)) {
                    const ExprNumber stored = from_wide(combined);
                    if (!stored.exact) {
                        fail("Переповнення");
                        return {};
                    }
                    return stored;
                }
            }
            if (op == '+' || op == '-' || op == '*') {
                const ExprNumber stored = from_wide(combined);
                if (!stored.exact) {
                    fail("Переповнення");
                    return {};
                }
                return stored;
            }
        }
        const double a = left.exact
                             ? (left.is_signed ? static_cast<double>(left.signed_bits())
                                               : static_cast<double>(left.bits))
                             : left.real;
        const double b = right.exact
                             ? (right.is_signed ? static_cast<double>(right.signed_bits())
                                                : static_cast<double>(right.bits))
                             : right.real;
        double value = 0;
        if (op == '+') {
            value = a + b;
        } else if (op == '-') {
            value = a - b;
        } else if (op == '*') {
            value = a * b;
        } else if (op == '/') {
            if (b == 0) {
                fail("Ділення на нуль");
                return {};
            }
            value = a / b;
        } else if (op == '%') {
            if (b == 0) {
                fail("MOD на нуль");
                return {};
            }
            const auto divisor = static_cast<std::int64_t>(b);
            if (divisor == 0) {
                fail("MOD на нуль");
                return {};
            }
            if (!left.exact || !right.exact) {
                value = std::fmod(a, b);
            } else {
                value = static_cast<double>(static_cast<std::int64_t>(a) % divisor);
            }
        }
        if (!std::isfinite(value)) {
            fail("Результат не є скінченним числом");
            return {};
        }
        std::int64_t as_int = 0;
        if (value >= static_cast<double>(std::numeric_limits<std::int64_t>::min()) &&
            value < 9223372036854775808.0) {
            as_int = static_cast<std::int64_t>(value);
            if (static_cast<double>(as_int) == value) {
                return ExprNumber::from_int(as_int);
            }
        }
        ExprNumber number;
        number.real = value;
        return number;
    }

    ExprNumber parse_shift() {
        ExprNumber left = parse_add();
        for (;;) {
            if (match_word("SHL") || match_token("<<")) {
                left = shift(left, parse_add(), true);
            } else if (match_word("SHR") || match_token(">>")) {
                left = shift(left, parse_add(), false);
            } else {
                break;
            }
        }
        return left;
    }

    ExprNumber shift(const ExprNumber& left, const ExprNumber& right, bool leftward) {
        if (!ok) {
            return {};
        }
        const ExprNumber value = require_exact(left, "Зсув");
        const ExprNumber count_number = require_exact(right, "Лічильник зсуву");
        if (!ok) {
            return {};
        }
        const wide_int count_wide = as_wide(count_number);
        if (count_wide < 0 || count_wide >= 64) {
            fail("Лічильник зсуву має бути від 0 до 63");
            return {};
        }
        const auto count = static_cast<unsigned>(count_wide);
        const std::uint64_t shifted =
            leftward ? (value.bits << count) : (value.bits >> count);
        return make_bits(shifted, !value.is_signed);
    }

    ExprNumber parse_compare() {
        ExprNumber left = parse_shift();
        for (;;) {
            skip();
            int kind = 0;
            if (match_token("<>") || match_token("!=")) {
                kind = 1;
            } else if (match_token("<=")) {
                kind = 2;
            } else if (match_token(">=")) {
                kind = 3;
            } else if (match_token("==") || match_char('=')) {
                kind = 4;
            } else if (match_char('<')) {
                kind = 5;
            } else if (match_char('>')) {
                kind = 6;
            } else {
                break;
            }
            const ExprNumber right = parse_shift();
            if (!ok) {
                return {};
            }
            int order = 0;
            if (left.exact && right.exact) {
                const wide_int a = as_wide(left);
                const wide_int b = as_wide(right);
                order = (a > b) - (a < b);
            } else {
                const double a = left.exact
                                     ? (left.is_signed ? static_cast<double>(left.signed_bits())
                                                       : static_cast<double>(left.bits))
                                     : left.real;
                const double b = right.exact
                                     ? (right.is_signed ? static_cast<double>(right.signed_bits())
                                                        : static_cast<double>(right.bits))
                                     : right.real;
                if (std::isnan(a) || std::isnan(b)) {
                    left = ExprNumber::from_int(kind == 1 ? 1 : 0);
                    continue;
                }
                order = (a > b) - (a < b);
            }
            bool pass = false;
            switch (kind) {
            case 1:
                pass = order != 0;
                break;
            case 2:
                pass = order <= 0;
                break;
            case 3:
                pass = order >= 0;
                break;
            case 4:
                pass = order == 0;
                break;
            case 5:
                pass = order < 0;
                break;
            case 6:
                pass = order > 0;
                break;
            default:
                break;
            }
            left = ExprNumber::from_int(pass ? 1 : 0);
        }
        return left;
    }

    ExprNumber parse_and() {
        ExprNumber left = parse_compare();
        for (;;) {
            if (match_word("AND") || match_char('&')) {
                if (match_char('&')) {
                    // && — те саме побітове І, що й один '&', для 0/1 це логічне І.
                }
                const ExprNumber right = parse_compare();
                left = bits_op(left, right, '&');
            } else {
                break;
            }
        }
        return left;
    }

    ExprNumber parse_xor() {
        ExprNumber left = parse_and();
        for (;;) {
            if (match_word("XOR") || match_char('^')) {
                const ExprNumber right = parse_and();
                left = bits_op(left, right, '^');
            } else {
                break;
            }
        }
        return left;
    }

    ExprNumber parse_or() {
        ExprNumber left = parse_xor();
        for (;;) {
            if (match_word("OR") || match_char('|')) {
                if (match_char('|')) {
                    // ||
                }
                const ExprNumber right = parse_xor();
                left = bits_op(left, right, '|');
            } else {
                break;
            }
        }
        return left;
    }

    ExprNumber bits_op(const ExprNumber& left, const ExprNumber& right, char op) {
        if (!ok) {
            return {};
        }
        const ExprNumber a = require_exact(left, "Побітова операція");
        const ExprNumber b = require_exact(right, "Побітова операція");
        if (!ok) {
            return {};
        }
        std::uint64_t bits = 0;
        if (op == '&') {
            bits = a.bits & b.bits;
        } else if (op == '|') {
            bits = a.bits | b.bits;
        } else {
            bits = a.bits ^ b.bits;
        }
        return make_bits(bits, !a.is_signed && !b.is_signed);
    }

    ExprNumber parse_all() {
        const ExprNumber value = parse_or();
        skip();
        if (ok && pos != text.size()) {
            fail("Зайві символи у виразі");
        }
        return value;
    }
};

bool has_operator(std::string_view text) {
    bool in_ident = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (std::isalpha(static_cast<unsigned char>(ch)) != 0 || ch == '_') {
            in_ident = true;
            continue;
        }
        if (in_ident && std::isdigit(static_cast<unsigned char>(ch)) != 0) {
            continue;
        }
        in_ident = false;
        if (ch == '*' || ch == '/' || ch == '%' || ch == '(' || ch == ')' || ch == '&' ||
            ch == '|' || ch == '^' || ch == '~' || ch == '<' || ch == '>' || ch == '=') {
            return true;
        }
        if ((ch == '+' || ch == '-') && is_exponent_sign(text, i)) {
            continue;
        }
        if (ch == '+') {
            return true;
        }
        if (ch == '-' && i > 0) {
            std::size_t j = i;
            while (j > 0 && std::isspace(static_cast<unsigned char>(text[j - 1]))) {
                --j;
            }
            if (j > 0) {
                const char prev = text[j - 1];
                if (std::isdigit(static_cast<unsigned char>(prev)) != 0 || prev == ')' ||
                    prev == 'h' || prev == 'H' ||
                    std::isalpha(static_cast<unsigned char>(prev)) != 0) {
                    return true;
                }
            }
        }
    }
    auto contains_word = [&](std::string_view word) {
        for (std::size_t i = 0; i + word.size() <= text.size(); ++i) {
            bool match = true;
            for (std::size_t k = 0; k < word.size(); ++k) {
                const auto a = static_cast<unsigned char>(text[i + k]);
                const auto b = static_cast<unsigned char>(word[k]);
                if (std::toupper(a) != b) {
                    match = false;
                    break;
                }
            }
            if (!match) {
                continue;
            }
            const bool left_ok =
                i == 0 || (std::isalnum(static_cast<unsigned char>(text[i - 1])) == 0 &&
                           text[i - 1] != '_');
            const std::size_t next = i + word.size();
            const bool right_ok = next == text.size() ||
                                  (std::isalnum(static_cast<unsigned char>(text[next])) == 0 &&
                                   text[next] != '_');
            if (left_ok && right_ok) {
                return true;
            }
        }
        return false;
    };
    return contains_word("AND") || contains_word("OR") || contains_word("XOR") ||
           contains_word("NOT") || contains_word("SHL") || contains_word("SHR") ||
           contains_word("MOD");
}

double as_double(const ExprNumber& number) {
    if (!number.exact) {
        return number.real;
    }
    if (number.is_signed) {
        return static_cast<double>(number.signed_bits());
    }
    return static_cast<double>(number.bits);
}

}  // namespace

ExprNumber::ExprNumber(std::int64_t value)
    : real(static_cast<double>(value)), exact(true), is_signed(true),
      bits(static_cast<std::uint64_t>(value)) {}

ExprNumber::ExprNumber(double value) : real(value), exact(false), is_signed(true), bits(0) {}

ExprNumber ExprNumber::from_int(std::int64_t value) {
    return ExprNumber(value);
}

ExprNumber ExprNumber::from_uint(std::uint64_t value) {
    ExprNumber number;
    number.real = static_cast<double>(value);
    number.exact = true;
    number.is_signed = false;
    number.bits = value;
    return number;
}

bool looks_like_expression(std::string_view text) {
    return has_operator(text);
}

std::optional<ExprNumber> eval_expr(std::string_view text, const ExprVars& vars,
                                    bool real_division, std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    Parser parser;
    parser.text = text;
    parser.vars = &vars;
    parser.error = error;
    parser.real_division = real_division;
    const ExprNumber value = parser.parse_all();
    if (!parser.ok) {
        return std::nullopt;
    }
    return value;
}

std::optional<double> eval_f64(std::string_view text, const ExprVars& vars, std::string* error) {
    const auto value = eval_expr(text, vars, true, error);
    if (!value) {
        return std::nullopt;
    }
    const double real = as_double(*value);
    if (!std::isfinite(real)) {
        if (error != nullptr) {
            *error = "Результат не є скінченним числом";
        }
        return std::nullopt;
    }
    return real;
}

std::optional<std::int64_t> eval_i64(std::string_view text, const ExprVars& vars, std::string* error) {
    const auto value = eval_expr(text, vars, false, error);
    if (!value) {
        return std::nullopt;
    }
    if (value->exact) {
        if (!value->is_signed &&
            value->bits > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            if (error != nullptr) {
                *error = "Число поза діапазоном знакового типу; для великих значень "
                         "оберіть беззнаковий тип";
            }
            return std::nullopt;
        }
        return value->signed_bits();
    }
    if (!std::isfinite(value->real) || value->real >= 9223372036854775808.0 ||
        value->real < static_cast<double>(std::numeric_limits<std::int64_t>::min())) {
        if (error != nullptr) {
            *error = "Результат поза діапазоном цілого";
        }
        return std::nullopt;
    }
    return static_cast<std::int64_t>(value->real);
}

std::optional<bool> eval_bool(std::string_view text, const ExprVars& vars, std::string* error) {
    const auto value = eval_expr(text, vars, true, error);
    if (!value) {
        return std::nullopt;
    }
    if (value->exact) {
        return value->bits != 0;
    }
    return value->real != 0.0;
}

}  // namespace gamex
