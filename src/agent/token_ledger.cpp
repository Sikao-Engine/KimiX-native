// agent/token_ledger.cpp - TokenLedger implementation (see token_ledger.h).

#include "agent/token_ledger.h"

namespace kimix::agent {

void TokenLedger::record_call(int64_t output_tokens, int64_t reasoning_tokens) noexcept {
    ++_calls;
    if (output_tokens > 0) _output_tokens += output_tokens;
    if (reasoning_tokens >= 0 && reasoning_tokens <= output_tokens) {
        _reasoning_tokens += reasoning_tokens;
        ++_reasoning_calls;
    }
}

void TokenLedger::update_token_count(int64_t recorded_usage_input) noexcept {
    // context.py:826-831: _token_count = token_count; _pending = 0; and the
    // usage record persists the snapshot.
    _token_count = recorded_usage_input;
    _pending_estimate = 0;
    _has_recorded = true;
}

void TokenLedger::add_pending_estimate(int64_t estimated_new_tokens) noexcept {
    if (estimated_new_tokens > 0) {
        _pending_estimate += estimated_new_tokens;
    }
}

void TokenLedger::reanchor(int64_t estimated_recorded) noexcept {
    _token_count = estimated_recorded < 0 ? 0 : estimated_recorded;
    _pending_estimate = 0;
    _has_recorded = true;
}

void TokenLedger::clear() noexcept {
    // context.py:852-870 (clear): history, count, pending, checkpoints and the
    // system prompt all reset together.
    _calls = _output_tokens = _reasoning_tokens = _reasoning_calls = 0;
    _token_count = 0;
    _pending_estimate = 0;
    _has_recorded = false;
}

} // namespace kimix::agent
