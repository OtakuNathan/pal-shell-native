#include "native/contract/v3_observation_adapter.hpp"
#include <cstdlib>
#include <iostream>
#include <string_view>
using namespace pal::shell::contract;
using Json = nlohmann::json;
#define CHECK(x)                                                                                                                                               \
  do {                                                                                                                                                         \
    if(!(x)) std::abort();                                                                                                                                     \
  } while(false)
int main(int argc, char** argv) {
  if(argc == 2 && std::string_view(argv[1]) == "fixture") {
    auto epoch = WorkerEpoch::parse("fixture-epoch");
    CHECK(epoch);
    std::string line;
    while(std::getline(std::cin, line)) {
      auto value = Json::parse(line, nullptr, false);
      auto result = project_v3_observation(*epoch, std::move(value));
      CHECK(std::holds_alternative<PassiveSnapshot>(result));
      auto snapshot = std::get<PassiveSnapshot>(std::move(result));
      auto semantic = snapshot.semantic;
      Json row = {{"session_id", snapshot.session ? snapshot.session->value() : 0},
                  {"stdout_total", snapshot.captured.stdout_bytes.value()},
                  {"stderr_total", snapshot.captured.stderr_bytes.value()},
                  {"event_sequence", snapshot.sequence.value()},
                  {"watch_generation", snapshot.watch.value()},
                  {"returncode", semantic.returncode ? Json(*semantic.returncode) : Json(nullptr)},
                  {"signal", semantic.signal},
                  {"watching", semantic.watching},
                  {"has_deadline", semantic.has_deadline},
                  {"has_wake", semantic.has_wake},
                  {"truncated", semantic.truncated}};
      row["output_id"] = std::holds_alternative<OutputToken>(snapshot.output) ? Json(std::get<OutputToken>(snapshot.output).value()) : Json(0);
      if(semantic.deadline.state == pal::shell::domain::ClockState::scheduled) row["deadline_elapsed_ms"] = semantic.deadline.elapsed_deadline.value();
      else if(semantic.deadline.state == pal::shell::domain::ClockState::due) row["deadline_expired"] = true;
      if(semantic.wake.state == pal::shell::domain::ClockState::scheduled) row["wake_elapsed_ms"] = semantic.wake.elapsed_deadline.value();
      else if(semantic.wake.state == pal::shell::domain::ClockState::due) row["wake_due"] = true;
      if(semantic.error) row["error"] = *semantic.error;
      std::cout << row.dump() << '\n';
    }
    return 0;
  }
  auto epoch = WorkerEpoch::parse("fixture-epoch");
  CHECK(epoch);
  Json input = {{"runtime_epoch", "fixture-epoch"},
                {"session_id", 12},
                {"output_id", "opaque-output"},
                {"status", "running"},
                {"watch_generation", 2},
                {"event_sequence", 3},
                {"stdout_total", 10},
                {"stderr_total", 11},
                {"returncode", nullptr},
                {"signal", 0},
                {"watching", true},
                {"elapsed_ms", 5},
                {"has_deadline", true},
                {"remaining_ms", 7},
                {"has_wake", false},
                {"wake_remaining_ms", nullptr},
                {"truncated", false},
                {"error", ""}};
  auto result = project_v3_observation(*epoch, input);
  CHECK(std::holds_alternative<PassiveSnapshot>(result));
  auto snapshot = std::get<PassiveSnapshot>(std::move(result));
  CHECK(snapshot.session == SessionId{12});
  CHECK(std::get<OutputToken>(snapshot.output) == *OutputToken::parse("opaque-output"));
  CHECK(snapshot.semantic.deadline.elapsed_deadline == Duration{12});
  CHECK(snapshot.captured.stderr_bytes == ByteCursor{11});
  auto reject = [&](Json patch, SnapshotDecodeCode code = SnapshotDecodeCode::invalid_legacy_field) {
    auto candidate = input;
    candidate.update(patch);
    auto result = project_v3_observation(*epoch, std::move(candidate));
    CHECK(std::holds_alternative<SnapshotDecodeCode>(result) && std::get<SnapshotDecodeCode>(result) == code);
  };
  reject({{"runtime_epoch", "other"}}, SnapshotDecodeCode::stale_epoch);
  reject({{"output_id", 15}});
  reject({{"session_id", true}});
  reject({{"watch_generation", -1}});
  reject({{"stderr_total", 1.5}});
  reject({{"watching", "false"}});
  reject({{"remaining_ms", false}});
  reject({{"remaining_ms", nullptr}});
  reject({{"event_sequence", nullptr}});
  reject({{"status", "acknowledged"}}, SnapshotDecodeCode::invalid_status);
  reject({{"returncode", 7}}, SnapshotDecodeCode::invalid_exit_status);
  reject({{"session_id", 0}}, SnapshotDecodeCode::invalid_identity);
  input["session_id"] = 0;
  input["status"] = "exited";
  input["returncode"] = 7;
  result = project_v3_observation(*epoch, input);
  CHECK(std::holds_alternative<PassiveSnapshot>(result));
  snapshot = std::get<PassiveSnapshot>(std::move(result));
  CHECK(!snapshot.session && snapshot.semantic.returncode == 7);
  input["status"] = "failed";
  input["output_id"] = 0;
  input["returncode"] = nullptr;
  result = project_v3_observation(*epoch, input);
  CHECK(std::holds_alternative<PassiveSnapshot>(result));
}
