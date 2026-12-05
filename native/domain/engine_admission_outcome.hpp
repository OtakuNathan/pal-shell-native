#pragma once
#include <cstdint>
#include <string_view>
namespace pal::shell::domain {
// Existing publication failures, before any operation is submitted.
enum class PostAdmission : std::uint8_t { accepted, closed, unbound, capacity, executor_closed };
[[nodiscard]] constexpr std::string_view post_diagnostic(PostAdmission result) noexcept {
  switch(result) {
  case PostAdmission::accepted:
    return {};
  case PostAdmission::closed:
    return "shell runtime is closed";
  case PostAdmission::unbound:
    return "bind a callback before submitting work";
  case PostAdmission::capacity:
    return "shell request queue capacity exceeded";
  case PostAdmission::executor_closed:
    return "shell executor admission closed";
  }
  return "unrecognized publication outcome";
}
}
