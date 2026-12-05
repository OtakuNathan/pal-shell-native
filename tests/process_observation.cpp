#include "native/domain/process_observation.hpp"
#include <cstdlib>
using namespace pal::shell;
constexpr bool facts_match() {
  using contract::ProcessState;
  using domain::StopCause;
  for(bool error : {false, true}) {
    if(domain::process_state({false, error, StopCause::none}) != ProcessState::running) return false;
    if(domain::process_state({false, error, StopCause::cancelled}) != ProcessState::terminating) return false;
    if(domain::process_state({false, error, StopCause::deadline}) != ProcessState::terminating) return false;
    if(domain::process_state({true, error, StopCause::none}) != (error ? ProcessState::failed : ProcessState::exited)) return false;
    if(domain::process_state({true, error, StopCause::cancelled}) != (error ? ProcessState::failed : ProcessState::cancelled)) return false;
    if(domain::process_state({true, error, StopCause::deadline}) != (error ? ProcessState::failed : ProcessState::timed_out)) return false;
  }
  for(auto original : {StopCause::none, StopCause::cancelled, StopCause::deadline}) {
    for(auto candidate : {StopCause::none, StopCause::cancelled, StopCause::deadline}) {
      if(domain::first_stop_cause(original, candidate) != (original == StopCause::none ? candidate : original)) return false;
    }
  }
  for(auto name : contract::process_state_names)
    if(contract::process_state_name(name.first) != name.second || contract::parse_process_status(name.second) != name.first) return false;
  if(domain::next_event_sequence(contract::EventSequence{}) != contract::EventSequence{1}) return false;
  if(domain::next_event_sequence(contract::EventSequence{std::numeric_limits<std::uint64_t>::max()})) return false;
  return !contract::parse_process_status("rejected") && !contract::parse_process_status("");
}
static_assert(facts_match());
int main() {
  if(!facts_match()) std::abort();
}
