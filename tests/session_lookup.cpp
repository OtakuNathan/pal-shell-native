#include "native/domain/session_lookup.hpp"
#include <cstdlib>
using namespace pal::shell::domain;
constexpr bool parity() {
  for(bool exists : {false, true})
    for(bool exposed : {false, true})
      for(bool pending : {false, true})
        for(auto intent : {SessionLookupIntent::observation, SessionLookupIntent::cleanup_retry}) {
          auto actual = lookup_failure({exists, exposed, pending, intent});
          if(!exists || !exposed) {
            if(actual != SessionLookupFailure::unknown_or_retired) return false;
          } else if(pending && intent != SessionLookupIntent::cleanup_retry) {
            if(actual != SessionLookupFailure::output_cleanup_pending) return false;
          } else if(actual) return false;
        }
  return lookup_diagnostic(SessionLookupFailure::unknown_or_retired) == "invalid_session: unknown or retired runtime/session" &&
         lookup_diagnostic(SessionLookupFailure::output_cleanup_pending) == "invalid_session: output cleanup pending";
}
static_assert(parity());
int main() {
  if(!parity()) std::abort();
}
