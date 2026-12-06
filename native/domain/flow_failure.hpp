#pragma once
#include <flow/flow_def.h>
namespace pal::shell::domain {
struct FlowFailure {
  flux_foundry::flow_error_code code;
  int submission_code = 0;
};
}
namespace flux_foundry {
template<> struct cancel_error<pal::shell::domain::FlowFailure> {
  static pal::shell::domain::FlowFailure make(cancel_kind kind) noexcept {
    return {kind == cancel_kind::hard ? flow_error_code::cancel_hard : flow_error_code::cancel_soft};
  }
};
template<> struct awaitable_creating_error<pal::shell::domain::FlowFailure> {
  static pal::shell::domain::FlowFailure make() noexcept { return {flow_error_code::awaitable_create_failed}; }
};
template<> struct async_submission_failed_error<pal::shell::domain::FlowFailure> {
  static pal::shell::domain::FlowFailure make(int code) noexcept { return {flow_error_code::async_submission_failed, code}; }
};
}
