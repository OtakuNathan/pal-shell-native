#include "native/domain/launch_admission.hpp"
#include <string_view>
using namespace pal::shell::domain;
using namespace std::literals;
// Compile-time checks also run in Release and require no exception runtime.
static_assert(admit_launch("/bin/sh", "true", "", false, false, 0, 0, -1, true) == LaunchAdmission::accepted);
static_assert(admit_launch("/bin/sh", "true", "", false, true, 0, 0, 0, true) == LaunchAdmission::accepted);
static_assert(admit_launch("", "", "", true, true, -1, -1, -2, false) == LaunchAdmission::stdin_pty_conflict);
static_assert(admit_launch("", "", "", false, false, -1, -1, -2, false) == LaunchAdmission::output_budget);
static_assert(admit_launch("", "", "", false, false, -1, 0, -1, false) == LaunchAdmission::negative_timeout);
static_assert(admit_launch("/bin/sh", "a\0b"sv, "", false, false, 0, 0, -1, true) == LaunchAdmission::embedded_nul);
static_assert(admit_launch("/bin/sh", "true", "a\0b"sv, false, false, 0, 0, -1, true) == LaunchAdmission::embedded_nul);
static_assert(admit_launch("a\0b"sv, "true", "", false, false, 0, 0, -1, false) == LaunchAdmission::embedded_nul);
static_assert(admit_launch("sh", "true", "", false, false, 0, 0, -1, false) == LaunchAdmission::command_path);
static_assert(admit_launch("/bin/sh", "", "", false, false, 0, 0, -1, true) == LaunchAdmission::command_path);
static_assert(launch_diagnostic(LaunchAdmission::accepted).empty());
int main() {}
