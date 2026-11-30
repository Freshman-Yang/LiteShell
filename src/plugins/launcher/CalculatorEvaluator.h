#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace liteshell::plugins::launcher {

struct CalculatorEvalResult {
    std::wstring formatted_value;
    std::wstring normalized_expr;
};

class CalculatorEvaluator {
public:
    // Returns true when query starts with '=' or fullwidth '＝' (after leading whitespace).
    [[nodiscard]] static bool IsCalculatorQuery(std::wstring_view query) noexcept;

    // Evaluates a '='-prefixed math expression via strict zero-ambiguity preprocessing + TinyExpr.
    // Returns std::nullopt when the expression is incomplete, invalid, ambiguous, bare, or non-finite.
    [[nodiscard]] static std::optional<CalculatorEvalResult> TryEvaluate(
        std::wstring_view query);
};

} // namespace liteshell::plugins::launcher
